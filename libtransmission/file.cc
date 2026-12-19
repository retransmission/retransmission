// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/tr-assert.h"

namespace
{

void maybe_set_error(tr_error* error, std::error_code const& ec)
{
    if (error != nullptr && ec) {
        error->set(ec.value(), ec.message());
    }
}

// Construct std::filesystem::path from UTF-8 char sequence.
// https://stackoverflow.com/a/57635139/11390656
template<typename InputIt>
[[nodiscard]] std::filesystem::path tr_u8path(InputIt begin, InputIt end)
{
    auto const view = std::ranges::subrange(begin, end) | std::views::transform([](char const c) -> char8_t { return c; });
    return { view.begin(), view.end() };
}
[[nodiscard]] std::filesystem::path tr_u8path(std::string_view const path)
{
    return tr_u8path(path.begin(), path.end());
}

// Inverse of tr_u8path(): a UTF-8 std::string holding `path`'s native representation.
[[nodiscard]] std::string tr_u8string(std::filesystem::path const& path)
{
    auto const u8_path = path.u8string();
    return { std::begin(u8_path), std::end(u8_path) };
}

} // namespace

std::string tr_sys_path_resolve(std::string_view path, tr_error* error)
{
    auto ec = std::error_code{};
    auto const canonical_path = std::filesystem::canonical(tr_u8path(path), ec);

    if (ec) {
        maybe_set_error(error, ec);
        return {};
    }

    return tr_u8string(canonical_path);
}

bool tr_sys_path_is_relative(std::string_view path)
{
#ifdef _WIN32
    auto const is_slash = [](char ch) {
        return ch == '/' || ch == '\\';
    };

    if (std::size(path) >= 2 && is_slash(path[0]) && path[1] == path[0]) {
        return false;
    }

    if (std::size(path) == 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':') {
        return false;
    }

    if (std::size(path) > 2 && std::isalpha(static_cast<unsigned char>(path[0])) != 0 && path[1] == ':' && is_slash(path[2])) {
        return false;
    }

    return true;
#else
    return std::empty(path) || path.front() != '/';
#endif
}

bool tr_sys_path_exists(std::string_view const path)
{
    return tr_sys_path_get_info(path).has_value();
}

bool tr_sys_path_is_same(std::string_view path1, std::string_view path2, tr_error* error)
{
    auto const u8path1 = tr_u8path(path1);
    auto const u8path2 = tr_u8path(path2);

    // std::filesystem::equivalent() returns an unspecified error
    // when either path doesn't exist. libstdc++ and libc++ chose
    // different errors. So let's check `exists` here for consistency.
    auto ec = std::error_code{};
    if (!std::filesystem::exists(u8path1, ec) || !std::filesystem::exists(u8path2, ec)) {
        maybe_set_error(error, ec);
        return false;
    }

    auto const same = std::filesystem::equivalent(u8path1, u8path2, ec);
    maybe_set_error(error, ec);
    return same;
}

bool tr_sys_dir_create(std::string_view path, int flags, [[maybe_unused]] int permissions, tr_error* error)
{
    auto const filesystem_path = tr_u8path(path);
    auto const parents = (flags & TR_SYS_DIR_CREATE_PARENTS) != 0;

#ifndef _WIN32
    auto const umask = ::umask(0);
    ::umask(umask);
    auto const final_perms = static_cast<std::filesystem::perms>(permissions & ~umask);

    auto missing = std::vector<std::filesystem::path>{};
    if (parents && final_perms != std::filesystem::perms::none) {
        auto current = std::filesystem::path{};
        for (auto const& part : filesystem_path) {
            current /= part;
            auto check_ec = std::error_code{};
            if (std::filesystem::is_directory(current, check_ec)) {
                continue;
            }

            if (check_ec && check_ec != std::errc::no_such_file_or_directory) {
                maybe_set_error(error, check_ec);
                return false;
            }

            missing.emplace_back(current);
        }
    }
#endif

    auto ec = std::error_code{};
    if (std::filesystem::is_directory(filesystem_path, ec)) {
        return true;
    }

    if (ec && ec != std::errc::no_such_file_or_directory) {
        maybe_set_error(error, ec);
        return false;
    }

    ec = {};
    if (parents) {
        std::filesystem::create_directories(filesystem_path, ec);
    } else {
        std::filesystem::create_directory(filesystem_path, ec);
    }

    if (ec) {
        maybe_set_error(error, ec);
        return false;
    }

#ifndef _WIN32
    if (final_perms != std::filesystem::perms::none) {
        auto const apply_permissions = [&](std::filesystem::path const& target) {
            auto perm_ec = std::error_code{};
            std::filesystem::permissions(target, final_perms, std::filesystem::perm_options::replace, perm_ec);
            if (perm_ec) {
                maybe_set_error(error, perm_ec);
                return false;
            }

            return true;
        };

        if (parents) {
            for (auto const& created_path : missing) {
                if (!apply_permissions(created_path)) {
                    return false;
                }
            }
        } else if (!apply_permissions(filesystem_path)) {
            return false;
        }
    }
#endif

    return true;
}

std::vector<std::string> tr_sys_dir_get_files(
    std::string_view folder,
    std::function<bool(std::string_view)> const& test,
    tr_error* error)
{
    // Callers point this at folders that may legitimately not exist yet,
    // e.g. a config folder before its first write, and read that as "no files".
    if (auto const info = tr_sys_path_get_info(folder); !info || !info->isFolder()) {
        return {};
    }

    auto ec = std::error_code{};
    auto iter = std::filesystem::directory_iterator{ tr_u8path(folder), ec };
    if (ec) {
        maybe_set_error(error, ec);
        return {};
    }

    auto filenames = std::vector<std::string>{};
    for (auto const end = std::filesystem::directory_iterator{}; iter != end;) {
        if (auto name = tr_u8string(iter->path().filename()); test(name)) {
            filenames.emplace_back(std::move(name));
        }

        // operator++() reports failure by throwing; this API reports it in `error`
        if (iter.increment(ec); ec) {
            maybe_set_error(error, ec);
            break;
        }
    }

    return filenames;
}

std::optional<tr_sys_path_capacity> tr_sys_path_get_capacity(std::string_view const path, tr_error* error)
{
    auto ec = std::error_code{};
    auto const space = std::filesystem::space(tr_u8path(path), ec);
    if (!ec) {
        return tr_sys_path_capacity{ .available = space.available, .capacity = space.capacity };
    }

    maybe_set_error(error, ec);
    return {};
}

std::string tr_sys_dir_get_current(tr_error* error)
{
    auto ec = std::error_code{};
    auto const current_path = std::filesystem::current_path(ec);
    if (!ec) {
        return tr_u8string(current_path);
    }

    maybe_set_error(error, ec);
    return {};
}

bool tr_sys_file_write_at_v_by_copy(
    tr_sys_file_t const handle,
    std::span<std::span<uint8_t const> const> const bufs,
    uint64_t const offset,
    uint64_t* const bytes_written,
    tr_error* const error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    auto const first = std::ranges::find_if_not(bufs, [](auto const buf) { return std::empty(buf); });
    auto const nonempty = bufs.subspan(first - std::begin(bufs));
    if (std::empty(nonempty)) {
        if (bytes_written != nullptr) {
            *bytes_written = 0U;
        }
        return true;
    }

    // Copying keeps the writes few while the buffer stays small.
    static auto constexpr MaxCopyBytes = size_t{ 1024U * 1024U };
    auto n_bufs = size_t{ 1U };
    auto n_bytes = std::size(nonempty.front());
    while (n_bufs < std::size(nonempty) && n_bytes <= MaxCopyBytes && std::size(nonempty[n_bufs]) <= MaxCopyBytes - n_bytes) {
        n_bytes += std::size(nonempty[n_bufs]);
        ++n_bufs;
    }

    if (n_bytes == std::size(nonempty.front())) {
        return tr_sys_file_write_at(handle, std::data(nonempty.front()), n_bytes, offset, bytes_written, error);
    }

    // Disk workers make most of these calls, so each keeps its buffer.
    thread_local auto scratch = std::vector<uint8_t>{};
    scratch.resize(n_bytes);
    auto* out = std::data(scratch);
    for (auto const buf : nonempty.first(n_bufs)) {
        out = std::ranges::copy(buf, out).out;
    }

    return tr_sys_file_write_at(handle, std::data(scratch), n_bytes, offset, bytes_written, error);
}
