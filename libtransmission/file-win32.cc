// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cctype> // for isalpha()
#include <climits> // INT_MAX
#include <cstddef> // std::ptrdiff_t
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <iterator> // for std::distance
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>

#include <shlobj.h> /* SHCreateDirectoryEx() */
#include <winioctl.h> /* FSCTL_SET_SPARSE */

#include <fmt/format.h>

#include "libtransmission/crypto-utils.h" /* tr_rand_int() */
#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"

using namespace std::literals;

namespace
{
auto constexpr NativeLocalPathPrefix = L"\\\\?\\"sv;
auto constexpr Utf8LocalPathPrefix = R"(\\?\)"sv;
auto constexpr NativeUncPathPrefix = L"\\\\?\\UNC\\"sv;
auto constexpr Utf8UncPathPrefix = R"(\\?\UNC\)"sv;
auto constexpr NativeDeviceNamespacePathPrefix = L"\\\\.\\"sv;
auto constexpr Utf8DeviceNamespacePathPrefix = R"(\\.\)"sv;
auto constexpr DeltaEpochInSecs = INT64_C(11644473600);

void set_system_error(tr_error* error, DWORD code)
{
    if (error != nullptr) {
        auto const message = tr_win32_format_message(code);
        error->set(code, !std::empty(message) ? message : fmt::format("Unknown error: {:#08x}", code));
    }
}

[[nodiscard]] constexpr time_t filetime_to_unix_time(FILETIME const& t) noexcept
{
    // FILETIME counts 100 ns ticks since 1601, so pre-1970 times are negative
    auto const ticks = static_cast<int64_t>((uint64_t{ t.dwHighDateTime } << 32U) | t.dwLowDateTime);
    return (ticks / 10'000'000) - DeltaEpochInSecs;
}

constexpr bool to_bool(BOOL value) noexcept
{
    return value != FALSE;
}

[[nodiscard]] constexpr auto stat_to_sys_path_info(
    DWORD const attributes,
    DWORD const size_low,
    DWORD const size_high,
    FILETIME const& mtime) noexcept
{
    auto info = tr_sys_path_info{};

    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        info.type = TR_SYS_PATH_IS_DIRECTORY;
    } else if ((attributes & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_VIRTUAL)) == 0) {
        info.type = TR_SYS_PATH_IS_FILE;
    } else {
        info.type = TR_SYS_PATH_IS_OTHER;
    }

    info.size = size_high;
    info.size <<= 32;
    info.size |= size_low;

    info.last_modified_at = filetime_to_unix_time(mtime);
    info.last_changed_at = info.last_modified_at;

    return info;
}

auto constexpr Slashes = R"(\/)"sv;

constexpr bool is_slash(char c)
{
    return Slashes.contains(c);
}

// https://devblogs.microsoft.com/oldnewthing/20160324-00/?p=93194/
// There was a bug in the Windows XP version of the `PathIsUNC` function where it reported that
// anything that began with two backslashes was a UNC, even if it wasn’t. In particular, paths that
// begin with `\\?\` are not UNCs, unless they happen to begin with `\\?\UNC\`.
[[nodiscard]] constexpr std::optional<std::string_view> is_utf8_unc_path(std::string_view const path)
{
    if (auto const prefix = path.substr(0U, Utf8UncPathPrefix.size()); std::ranges::equal(
            std::views::transform(prefix, [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); }),
            Utf8UncPathPrefix)) {
        return prefix;
    }

    if (path.starts_with(Utf8LocalPathPrefix) || path.starts_with(Utf8DeviceNamespacePathPrefix)) {
        return {};
    }

    if (std::size(path) >= 2U && is_slash(path[0]) && path[0] == path[1]) {
        return path.substr(0U, 2U);
    }

    return {};
}

bool is_valid_path(std::string_view path)
{
    if (auto const unc_prefix = is_utf8_unc_path(path)) {
        if (std::size(path) <= unc_prefix->size() || isalnum(static_cast<unsigned char>(path[unc_prefix->size()])) == 0) {
            return false;
        }

        path.remove_prefix(unc_prefix->size());
    } else if (auto const pos = path.find(':'); pos != std::string_view::npos) {
        if (pos != 1 || isalpha(static_cast<unsigned char>(path[0])) == 0) {
            return false;
        }

        path.remove_prefix(2);
    }

    return path.find_first_of(R"(<>:"|?*)"sv) == std::string_view::npos;
}

using wide_pathbuf = tr_strbuf<wchar_t, 1024>;

/* Extending maximum path length limit up to ~32K. See "Naming Files, Paths, and Namespaces"
   https://msdn.microsoft.com/en-us/library/windows/desktop/aa365247.aspx for more info */
// A path with no native form comes back empty. Callers pass that on
// unchecked: the Win32 file calls fail on an empty name.
[[nodiscard]] wide_pathbuf path_to_native_path(std::string_view path)
{
    auto wide_path = wide_pathbuf{};

    auto prefix = std::wstring_view{};
    auto is_bare_drive = false;
    if (auto const unc_prefix = is_utf8_unc_path(path)) {
        // UNC path: "\\server\share" -> "\\?\UNC\server\share"
        path.remove_prefix(unc_prefix->size());
        prefix = NativeUncPathPrefix;
    } else if (path.starts_with(Utf8LocalPathPrefix)) {
        // already native: "\\?\C:\dir" keeps its prefix
        path.remove_prefix(std::size(Utf8LocalPathPrefix));
        prefix = NativeLocalPathPrefix;
    } else if (path.starts_with(Utf8DeviceNamespacePathPrefix)) {
        // device path: "\\.\C:\dir" keeps its prefix
        path.remove_prefix(std::size(Utf8DeviceNamespacePathPrefix));
        prefix = NativeDeviceNamespacePathPrefix;
    } else if (!tr_sys_path_is_relative(path)) {
        // local path: "C:\dir" -> "\\?\C:\dir"
        prefix = NativeLocalPathPrefix;
        is_bare_drive = std::size(path) == 2U && path[1] == ':';
    }

    // MultiByteToWideChar() takes an int length and rejects an empty string
    if (std::empty(path) || std::size(path) > static_cast<size_t>(INT_MAX)) {
        return wide_path;
    }

    auto const prefix_len = std::size(prefix);
    auto const path_len = static_cast<int>(std::size(path));
    wide_path.resize(prefix_len + std::size(path));
    std::ranges::copy(prefix, std::begin(wide_path));

    // A UTF-8 byte sequence of length N always decodes to at most N UTF-16 code units.
    auto const
        wide_len = MultiByteToWideChar(CP_UTF8, 0, std::data(path), path_len, std::data(wide_path) + prefix_len, path_len);
    if (wide_len <= 0) {
        wide_path.clear();
        return wide_path;
    }

    // convert '/' to '\' and squash consecutive separators to avoid ERROR_INVALID_NAME
    auto const body_begin = std::begin(wide_path) + static_cast<std::ptrdiff_t>(prefix_len);
    auto const body_end = body_begin + wide_len;
    std::ranges::replace(body_begin, body_end, L'/', L'\\');
    auto const unique_end = std::ranges::unique(body_begin, body_end, [](wchar_t const a, wchar_t const b) {
                                return a == L'\\' && b == L'\\';
                            }).begin();
    wide_path.resize(static_cast<size_t>(std::distance(std::begin(wide_path), unique_end)));

    // "C:" is the drive's root. Under the prefix it would name the volume
    // device instead, which has no file attributes: "C:" -> "\\?\C:\"
    if (is_bare_drive) {
        wide_path.append(L'\\');
    }

    return wide_path;
}

[[nodiscard]] tr_sys_file_t open_file(
    wide_pathbuf const& wide_path,
    DWORD const access,
    DWORD const disposition,
    DWORD const flags,
    tr_error* const error)
{
    auto const ret = CreateFileW(
        wide_path.c_str(),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        disposition,
        flags,
        nullptr);

    if (ret == TR_BAD_SYS_FILE) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

[[nodiscard]] tr_sys_file_t open_file(
    std::string_view const path,
    DWORD const access,
    DWORD const disposition,
    DWORD const flags,
    tr_error* const error)
{
    return open_file(path_to_native_path(path), access, disposition, flags, error);
}

[[nodiscard]] bool create_dir(
    std::string_view const path,
    int const flags,
    int /*permissions*/,
    bool const okay_if_exists,
    tr_error* error)
{
    bool ret = false;
    DWORD error_code = ERROR_SUCCESS;
    auto const wide_path = path_to_native_path(path);

    // already exists (no-op)
    if (auto const info = tr_sys_path_get_info(path); info && info->isFolder()) {
        return true;
    }

    if ((flags & TR_SYS_DIR_CREATE_PARENTS) != 0) {
        error_code = SHCreateDirectoryExW(nullptr, wide_path.c_str(), nullptr);
        ret = error_code == ERROR_SUCCESS;
    } else {
        ret = to_bool(CreateDirectoryW(wide_path.c_str(), nullptr));

        if (!ret) {
            error_code = GetLastError();
        }
    }

    if (!ret && error_code == ERROR_ALREADY_EXISTS && okay_if_exists) {
        DWORD const attributes = GetFileAttributesW(wide_path.c_str());

        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            ret = true;
        }
    }

    if (!ret) {
        set_system_error(error, error_code);
    }

    return ret;
}

template<typename CallbackT>
void create_temp_path(char* path_template, CallbackT const& callback, tr_error* error)
{
    TR_ASSERT(path_template != nullptr);

    auto path = std::string{ path_template };
    auto const path_size = std::size(path);

    TR_ASSERT(path_size > 0);

    auto local_error = tr_error{};

    for (int attempt = 0; attempt < 100; ++attempt) {
        size_t i = path_size;

        while (i > 0 && path_template[i - 1] == 'X') {
            static auto constexpr Chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"sv;
            path[i - 1] = Chars[tr_rand_int(std::size(Chars))];
            --i;
        }

        TR_ASSERT(path_size >= i + 6);

        local_error = {};

        callback(path.c_str(), &local_error);

        if (!local_error) {
            break;
        }
    }

    if (!local_error) {
        std::copy_n(std::begin(path), path_size, path_template);
    } else if (error != nullptr) {
        *error = std::move(local_error);
    }
}

[[nodiscard]] std::optional<tr_sys_path_info> tr_sys_file_get_info_(tr_sys_file_t const handle, tr_error* const error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    auto attributes = BY_HANDLE_FILE_INFORMATION{};
    if (to_bool(GetFileInformationByHandle(handle, &attributes))) {
        return stat_to_sys_path_info(
            attributes.dwFileAttributes,
            attributes.nFileSizeLow,
            attributes.nFileSizeHigh,
            attributes.ftLastWriteTime);
    }

    set_system_error(error, GetLastError());
    return {};
}

// Symlinks and junctions are links; other reparse points, such as
// cloud-file placeholders, are not. An unreadable tag counts as a link,
// so a junction is never followed.
//
// Trims `wide_path`'s trailing separators in place.
[[nodiscard]] bool is_link_reparse_point(wide_pathbuf& wide_path)
{
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findfirstfilew
    // "An attempt to open a search with a trailing backslash always fails."
    if (auto const pos = wide_path.sv().find_last_not_of(L'\\'); pos != std::wstring_view::npos) {
        wide_path.resize(pos + 1);
    }

    auto data = WIN32_FIND_DATAW{};
    auto const find = FindFirstFileW(wide_path.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return true;
    }

    FindClose(find);

    // dwReserved0 holds the reparse tag
    return data.dwReserved0 == IO_REPARSE_TAG_SYMLINK || data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT;
}
} // namespace

std::optional<tr_sys_path_info> tr_sys_path_get_info(std::string_view const path, int const flags, tr_error* const error)
{
    auto wide_path = path_to_native_path(path);

    auto attributes = WIN32_FILE_ATTRIBUTE_DATA{};
    if (!to_bool(GetFileAttributesExW(wide_path.c_str(), GetFileExInfoStandard, &attributes))) {
        set_system_error(error, GetLastError());
        return {};
    }

    auto const is_reparse_point = (attributes.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

    if (!is_reparse_point || (flags & TR_SYS_PATH_NO_FOLLOW) != 0) {
        auto info = stat_to_sys_path_info(
            attributes.dwFileAttributes,
            attributes.nFileSizeLow,
            attributes.nFileSizeHigh,
            attributes.ftLastWriteTime);

        // A link reads as OTHER, as lstat() reports a symlink,
        // so a junction never reads as a folder.
        if (is_reparse_point && is_link_reparse_point(wide_path)) {
            info.type = TR_SYS_PATH_IS_OTHER;
        }

        return info;
    }

    // Opening a link opens its target.
    if (auto const handle = open_file(wide_path, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, error);
        handle != TR_BAD_SYS_FILE) {
        auto ret = tr_sys_file_get_info_(handle, error);
        CloseHandle(handle);
        return ret;
    }

    return {};
}

std::string_view tr_sys_path_basename(std::string_view path, tr_error* error)
{
    if (std::empty(path)) {
        return "."sv;
    }

    if (!is_valid_path(path)) {
        set_system_error(error, ERROR_PATH_NOT_FOUND);
        return {};
    }

    // Remove all trailing slashes.
    // If nothing is left, return "/"
    if (auto const pos = path.find_last_not_of(Slashes); pos != std::string_view::npos) {
        path = path.substr(0, pos + 1);
    } else // all slashes
    {
        return "/"sv;
    }

    if (auto const pos = path.find_last_of("\\/:"); pos != std::string_view::npos) {
        path.remove_prefix(pos + 1);
    }

    return !std::empty(path) ? path : "/"sv;
}

namespace
{
[[nodiscard]] bool isWindowsDeviceRoot(char ch) noexcept
{
    return isalpha(static_cast<unsigned char>(ch)) != 0;
}

[[nodiscard]] constexpr bool isPathSeparator(char ch) noexcept
{
    return ch == '/' || ch == '\\';
}
} // namespace

// This function is adapted from Node.js's path.win32.dirname() function,
// which is copyrighted by Joyent, Inc. and other Node contributors
// and is distributed under MIT (SPDX:MIT) license.
std::string_view tr_sys_path_dirname(std::string_view path)
{
    auto const len = std::size(path);

    if (len == 0) {
        return "."sv;
    }

    if (len == 1) {
        return isPathSeparator(path[0]) ? path : "."sv;
    }

    auto root_end = std::string_view::npos;
    auto offset = std::string_view::size_type{ 0 };

    // Try to match a root
    if (isPathSeparator(path[0])) {
        // Possible UNC root

        root_end = offset = 1;

        if (isPathSeparator(path[1])) {
            // Matched double path separator at beginning
            std::string_view::size_type j = 2;
            std::string_view::size_type last = j;
            // Match 1 or more non-path separators
            while (j < len && !isPathSeparator(path[j])) {
                j++;
            }
            if (j < len && j != last) {
                // Matched!
                last = j;
                // Match 1 or more path separators
                while (j < len && isPathSeparator(path[j])) {
                    j++;
                }
                if (j < len && j != last) {
                    // Matched!
                    last = j;
                    // Match 1 or more non-path separators
                    while (j < len && !isPathSeparator(path[j])) {
                        j++;
                    }
                    if (j == len) {
                        // We matched a UNC root only
                        return path;
                    }
                    if (j != last) {
                        // We matched a UNC root with leftovers

                        // Offset by 1 to include the separator after the UNC root to
                        // treat it as a "normal root" on top of a (UNC) root
                        root_end = offset = j + 1;
                    }
                }
            }
        }
        // Possible device root
    } else if (isWindowsDeviceRoot(path[0]) && path[1] == ':') {
        root_end = len > 2 && isPathSeparator(path[2]) ? 3 : 2;
        offset = root_end;
    }

    auto end = std::string_view::npos;
    auto matched_slash = true;
    for (std::string_view::size_type i = len - 1; i >= offset; --i) {
        if (isPathSeparator(path[i])) {
            if (!matched_slash) {
                end = i;
                break;
            }
        } else {
            // We saw the first non-path separator
            matched_slash = false;
        }
        if (i <= offset) {
            break;
        }
    }

    if (end == std::string_view::npos) {
        if (root_end == std::string_view::npos) {
            return "."sv;
        }

        end = root_end;
    }
    return path.substr(0, end);
}

namespace
{
[[nodiscard]] std::optional<DWORD> volume_serial_number(std::string_view const path)
{
    // FILE_FLAG_BACKUP_SEMANTICS is what lets this open a directory.
    auto const handle = open_file(path, 0, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == TR_BAD_SYS_FILE) {
        return {};
    }

    auto info = BY_HANDLE_FILE_INFORMATION{};
    auto const ok = to_bool(GetFileInformationByHandle(handle, &info));
    CloseHandle(handle);
    if (!ok) {
        return {};
    }

    return info.dwVolumeSerialNumber;
}
} // namespace

bool tr_sys_path_is_same_filesystem(std::string_view const path1, std::string_view const path2)
{
    auto const serial = volume_serial_number(path1);
    return serial && serial == volume_serial_number(path2);
}

namespace
{
// Windows refuses to delete or replace a read-only file, while POSIX only asks about the dir.
// After `op` fails on `path`, this retries it with the attribute cleared and restores it on failure.
template<typename Op>
[[nodiscard]] bool retry_without_read_only(wchar_t const* const path, DWORD const attributes, Op const& op)
{
    if (GetLastError() != ERROR_ACCESS_DENIED || attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_READONLY) == 0 ||
        !to_bool(SetFileAttributesW(path, attributes & ~FILE_ATTRIBUTE_READONLY))) {
        return false;
    }

    if (op()) {
        return true;
    }

    auto const op_error = GetLastError();
    SetFileAttributesW(path, attributes);
    SetLastError(op_error);
    return false;
}
} // namespace

bool tr_sys_path_rename(std::string_view const src_path, std::string_view const dst_path, tr_error* error)
{
    auto const wide_src_path = path_to_native_path(src_path);
    auto const wide_dst_path = path_to_native_path(dst_path);

    DWORD flags = MOVEFILE_REPLACE_EXISTING;
    auto const dst_attributes = GetFileAttributesW(wide_dst_path.c_str());

    if (auto const src_attributes = GetFileAttributesW(wide_src_path.c_str());
        src_attributes != INVALID_FILE_ATTRIBUTES && (src_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        flags = 0;
    } else if (dst_attributes != INVALID_FILE_ATTRIBUTES && (dst_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        flags = 0;
    }

    auto const move_file = [&wide_src_path, &wide_dst_path, flags] {
        return to_bool(MoveFileExW(wide_src_path.c_str(), wide_dst_path.c_str(), flags));
    };
    auto const ret = move_file() || retry_without_read_only(wide_dst_path.c_str(), dst_attributes, move_file);

    if (!ret) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

namespace
{
DWORD CALLBACK report_copy_progress(
    LARGE_INTEGER /*total_file_size*/,
    LARGE_INTEGER const total_bytes_transferred,
    LARGE_INTEGER /*stream_size*/,
    LARGE_INTEGER /*stream_bytes_transferred*/,
    DWORD /*stream_number*/,
    DWORD /*callback_reason*/,
    HANDLE /*source_file*/,
    HANDLE /*destination_file*/,
    void* const data)
{
    (*static_cast<std::function<void(uint64_t)> const*>(data))(static_cast<uint64_t>(total_bytes_transferred.QuadPart));
    return PROGRESS_CONTINUE;
}
} // namespace

bool tr_sys_path_copy(
    std::string_view const src_path,
    std::string_view const dst_path,
    tr_error* error,
    std::function<void(uint64_t bytes_copied)> const& on_copied)
{
    auto const wide_src_path = path_to_native_path(src_path);
    auto const wide_dst_path = path_to_native_path(dst_path);

    auto cancel = BOOL{ FALSE };
    DWORD const flags = COPY_FILE_ALLOW_DECRYPTED_DESTINATION | COPY_FILE_FAIL_IF_EXISTS;
    auto* const routine = on_copied ? &report_copy_progress : nullptr;
    auto* const data = on_copied ? const_cast<std::function<void(uint64_t)>*>(&on_copied) : nullptr;
    if (!to_bool(CopyFileExW(wide_src_path.c_str(), wide_dst_path.c_str(), routine, data, &cancel, flags))) {
        set_system_error(error, GetLastError());
        return false;
    }

    return true;
}

bool tr_sys_path_remove(std::string_view const path, tr_error* error)
{
    bool ret = false;

    auto const wide_path = path_to_native_path(path);

    if (DWORD const attributes = GetFileAttributesW(wide_path.c_str()); attributes != INVALID_FILE_ATTRIBUTES) {
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            ret = to_bool(RemoveDirectoryW(wide_path.c_str()));
        } else {
            auto const delete_file = [&wide_path] {
                return to_bool(DeleteFileW(wide_path.c_str()));
            };
            ret = delete_file() || retry_without_read_only(wide_path.c_str(), attributes, delete_file);
        }
    }

    if (!ret) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

char* tr_sys_path_native_separators(char* path)
{
    if (path == nullptr) {
        return nullptr;
    }

    for (char* slash = strchr(path, '/'); slash != nullptr; slash = strchr(slash, '/')) {
        *slash = '\\';
    }

    return path;
}

tr_sys_file_t tr_sys_file_open(std::string_view const path, int const flags, int /*permissions*/, tr_error* error)
{
    TR_ASSERT((flags & (TR_SYS_FILE_READ | TR_SYS_FILE_WRITE)) != 0);

    DWORD native_access = 0;
    DWORD native_disposition = OPEN_EXISTING;
    DWORD native_flags = FILE_ATTRIBUTE_NORMAL;

    if ((flags & TR_SYS_FILE_READ) != 0) {
        native_access |= GENERIC_READ;
    }

    if ((flags & TR_SYS_FILE_WRITE) != 0) {
        native_access |= GENERIC_WRITE;
    }

    if ((flags & TR_SYS_FILE_CREATE) != 0) {
        native_disposition = (flags & TR_SYS_FILE_TRUNCATE) != 0 ? CREATE_ALWAYS : OPEN_ALWAYS;
    } else if ((flags & TR_SYS_FILE_TRUNCATE) != 0) {
        native_disposition = TRUNCATE_EXISTING;
    }

    if ((flags & TR_SYS_FILE_SEQUENTIAL) != 0) {
        native_flags |= FILE_FLAG_SEQUENTIAL_SCAN;
    }

    return open_file(path, native_access, native_disposition, native_flags, error);
}

tr_sys_file_t tr_sys_file_open_temp(char* path_template, tr_error* error)
{
    TR_ASSERT(path_template != nullptr);

    tr_sys_file_t ret = TR_BAD_SYS_FILE;

    create_temp_path(
        path_template,
        [&ret](char const* path, tr_error* error) {
            ret = open_file(path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, error);
        },
        error);

    return ret;
}

bool tr_sys_file_close(tr_sys_file_t handle, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    bool const ret = to_bool(CloseHandle(handle));

    if (!ret) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

bool tr_sys_file_read(tr_sys_file_t handle, void* buffer, uint64_t size, uint64_t* bytes_read, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    if (size > MAXDWORD) {
        set_system_error(error, ERROR_INVALID_PARAMETER);
        return false;
    }

    bool ret = false;
    DWORD my_bytes_read = 0;

    if (to_bool(ReadFile(handle, buffer, static_cast<DWORD>(size), &my_bytes_read, nullptr))) {
        if (bytes_read != nullptr) {
            *bytes_read = my_bytes_read;
        }

        ret = true;
    } else {
        set_system_error(error, GetLastError());
    }

    return ret;
}

bool tr_sys_file_read_at(
    tr_sys_file_t handle,
    void* buffer,
    uint64_t size,
    uint64_t offset,
    uint64_t* bytes_read,
    tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    if (size > MAXDWORD) {
        set_system_error(error, ERROR_INVALID_PARAMETER);
        return false;
    }

    bool ret = false;
    auto overlapped = OVERLAPPED{};
    DWORD my_bytes_read = 0;

    overlapped.Offset = static_cast<DWORD>(offset);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
    overlapped.hEvent = nullptr;

    if (to_bool(ReadFile(handle, buffer, static_cast<DWORD>(size), &my_bytes_read, &overlapped))) {
        if (bytes_read != nullptr) {
            *bytes_read = my_bytes_read;
        }

        ret = true;
    } else {
        set_system_error(error, GetLastError());
    }

    return ret;
}

bool tr_sys_file_write(tr_sys_file_t handle, void const* buffer, uint64_t size, uint64_t* bytes_written, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    if (size > MAXDWORD) {
        set_system_error(error, ERROR_INVALID_PARAMETER);
        return false;
    }

    bool ret = false;
    DWORD my_bytes_written = 0;

    if (auto const ok = to_bool(WriteFile(handle, buffer, static_cast<DWORD>(size), &my_bytes_written, nullptr));
        ok && (size == 0U || my_bytes_written > 0U)) {
        if (bytes_written != nullptr) {
            *bytes_written = my_bytes_written;
        }

        ret = true;
    } else {
        set_system_error(error, ok ? ERROR_WRITE_FAULT : GetLastError());
    }

    return ret;
}

bool tr_sys_file_write_at(
    tr_sys_file_t handle,
    void const* buffer,
    uint64_t size,
    uint64_t offset,
    uint64_t* bytes_written,
    tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    if (size > MAXDWORD) {
        set_system_error(error, ERROR_INVALID_PARAMETER);
        return false;
    }

    bool ret = false;
    auto overlapped = OVERLAPPED{};
    DWORD my_bytes_written = 0;

    overlapped.Offset = static_cast<DWORD>(offset);
    overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);
    overlapped.hEvent = nullptr;

    if (auto const ok = to_bool(WriteFile(handle, buffer, static_cast<DWORD>(size), &my_bytes_written, &overlapped));
        ok && (size == 0U || my_bytes_written > 0U)) {
        if (bytes_written != nullptr) {
            *bytes_written = my_bytes_written;
        }

        ret = true;
    } else {
        set_system_error(error, ok ? ERROR_WRITE_FAULT : GetLastError());
    }

    return ret;
}

bool tr_sys_file_write_at_v(
    tr_sys_file_t const handle,
    std::span<std::span<uint8_t const> const> const bufs,
    uint64_t const offset,
    uint64_t* const bytes_written,
    tr_error* const error)
{
    // WriteFileGather() takes only whole, aligned pages to an unbuffered file.
    return tr_sys_file_write_at_v_by_copy(handle, bufs, offset, bytes_written, error);
}

bool tr_sys_file_truncate(tr_sys_file_t handle, uint64_t size, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    FILE_END_OF_FILE_INFO info;
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);

    bool const ret = to_bool(SetFileInformationByHandle(handle, FileEndOfFileInfo, &info, sizeof(info)));

    if (!ret) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

bool tr_sys_file_preallocate(tr_sys_file_t const handle, uint64_t const size, int const flags, tr_error* const error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    if (size == 0U) {
        return true;
    }

    if ((flags & TR_SYS_FILE_PREALLOC_FAST) != 0) {
        // best effort: FAT32, exFAT, and some SMB shares refuse
        DWORD tmp = 0;
        (void)DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &tmp, nullptr);
    }

    return tr_sys_file_truncate(handle, size, error);
}

bool tr_sys_file_lock(tr_sys_file_t handle, int operation, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT((operation & ~(TR_SYS_FILE_LOCK_SH | TR_SYS_FILE_LOCK_EX | TR_SYS_FILE_LOCK_NB)) == 0);
    TR_ASSERT(!!(operation & TR_SYS_FILE_LOCK_SH) + !!(operation & TR_SYS_FILE_LOCK_EX) == 1);

    auto overlapped = OVERLAPPED{};

    DWORD native_flags = 0;

    if ((operation & TR_SYS_FILE_LOCK_EX) != 0) {
        native_flags |= LOCKFILE_EXCLUSIVE_LOCK;
    }

    if ((operation & TR_SYS_FILE_LOCK_NB) != 0) {
        native_flags |= LOCKFILE_FAIL_IMMEDIATELY;
    }

    bool const ret = LockFileEx(handle, native_flags, 0, MAXDWORD, MAXDWORD, &overlapped) != FALSE;

    if (!ret) {
        set_system_error(error, GetLastError());
    }

    return ret;
}

bool tr_sys_file_lock_error_is_contended(tr_error const& error) noexcept
{
    return error.code() == ERROR_LOCK_VIOLATION;
}

bool tr_sys_dir_create_temp(char* path_template, tr_error* error)
{
    TR_ASSERT(path_template != nullptr);

    bool ret = false;

    create_temp_path(
        path_template,
        [&ret](char const* path, tr_error* error) { ret = create_dir(path, 0, 0, false, error); },
        error);

    return ret;
}
