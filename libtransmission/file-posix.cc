// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#undef _GNU_SOURCE
#define _GNU_SOURCE // NOLINT

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits> // SSIZE_MAX
#include <cstdint> /* SIZE_MAX */
#include <cstdio> // remove, rename
#include <cstdlib> // mkdtemp, mkstemp, realpath
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <string>

#include <fcntl.h> /* O_LARGEFILE, posix_fadvise(), [posix_]fallocate(), fcntl() */
#include <sys/stat.h>
#include <unistd.h> /* lseek(), write(), ftruncate(), pread(), pwrite(), pathconf(), etc */

#ifdef HAVE_FLOCK
#include <sys/file.h> /* flock() */
#endif

#include <sys/uio.h> /* pwritev() */

/* OS-specific file copy (copy_file_range, sendfile64, or copyfile). */
#if defined(__linux__)
#include <linux/version.h>
/* Linux's copy_file_range(2) is buggy prior to 5.3. */
#if defined(HAVE_COPY_FILE_RANGE) && LINUX_VERSION_CODE >= KERNEL_VERSION(5, 3, 0)
#define USE_COPY_FILE_RANGE
#elif defined(HAVE_SENDFILE64)
#include <sys/sendfile.h>
#define USE_SENDFILE64
#endif
#elif defined(__APPLE__) && defined(HAVE_COPYFILE)
#include <copyfile.h>
#ifndef COPYFILE_CLONE /* macos < 10.12 */
#define COPYFILE_CLONE 0
#endif
#define USE_COPYFILE
#elif defined(HAVE_COPY_FILE_RANGE)
/* Presently this is only FreeBSD 13+. */
#define USE_COPY_FILE_RANGE
#endif /* __linux__ */

#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"

#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif
#ifndef O_SEQUENTIAL
#define O_SEQUENTIAL 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

using namespace std::literals;

namespace
{
void set_file_for_single_pass(tr_sys_file_t handle)
{
    /* Set hints about the lookahead buffer and caching. It's okay
       for these to fail silently, so don't let them affect errno */

    int const err = errno;

    if (handle == TR_BAD_SYS_FILE) {
        return;
    }

#ifdef HAVE_POSIX_FADVISE

    (void)posix_fadvise(handle, 0, 0, POSIX_FADV_SEQUENTIAL);

#endif

#ifdef __APPLE__

    (void)fcntl(handle, F_RDAHEAD, 1);
    (void)fcntl(handle, F_NOCACHE, 1);

#endif

    errno = err;
}

[[nodiscard]] auto stat_sv(std::string_view const path, struct stat* const sb)
{
    auto const sz_path = tr_pathbuf{ path };
    return stat(sz_path.c_str(), sb);
}

[[nodiscard]] auto lstat_sv(std::string_view const path, struct stat* const sb)
{
    auto const sz_path = tr_pathbuf{ path };
    return lstat(sz_path.c_str(), sb);
}

template<typename Fn>
[[nodiscard]] auto retry_eintr(Fn const& fn) noexcept
{
    for (;;) {
        auto const ret = fn();
        if (ret != -1 || errno != EINTR) {
            return ret;
        }
    }
}
} // namespace

std::optional<tr_sys_path_info> tr_sys_path_get_info(std::string_view const path, int const flags, tr_error* const error)
{
    struct stat sb = {};

    bool ok = false;

    if ((flags & TR_SYS_PATH_NO_FOLLOW) == 0) {
        ok = stat_sv(path, &sb) != -1;
    } else {
        ok = lstat_sv(path, &sb) != -1;
    }

    if (!ok) {
        if (error != nullptr) {
            error->set_from_errno(errno);
        }

        return {};
    }

    auto info = tr_sys_path_info{};

    // Only a regular file has a size: a folder's st_size varies by
    // filesystem, and a symlink's is the length of its target's path.
    if (S_ISREG(sb.st_mode)) {
        info.type = TR_SYS_PATH_IS_FILE;
        info.size = static_cast<uint64_t>(sb.st_size);
    } else if (S_ISDIR(sb.st_mode)) {
        info.type = TR_SYS_PATH_IS_DIRECTORY;
    } else {
        info.type = TR_SYS_PATH_IS_OTHER;
    }

    info.last_modified_at = sb.st_mtime;
    info.last_changed_at = sb.st_ctime;

    return info;
}

std::string_view tr_sys_path_basename(std::string_view path, tr_error* /*error*/)
{
    // As per the basename() manpage:
    // If path [is] an empty string, then basename() return[s] the string "."
    if (std::empty(path)) {
        return "."sv;
    }

    // Remove all trailing slashes.
    // If nothing is left, return "/"
    if (auto const pos = path.find_last_not_of('/'); pos != std::string_view::npos) {
        path = path.substr(0, pos + 1);
    } else // all slashes
    {
        return "/"sv;
    }

    if (auto const pos = path.find_last_of('/'); pos != std::string_view::npos) {
        path.remove_prefix(pos + 1);
    }

    return std::empty(path) ? "/"sv : path;
}

// This function is adapted from Node.js's path.posix.dirname() function,
// which is copyrighted by Joyent, Inc. and other Node contributors
// and is distributed under MIT (SPDX:MIT) license.
std::string_view tr_sys_path_dirname(std::string_view path)
{
    auto const len = std::size(path);

    if (len == 0U) {
        return "."sv;
    }

    auto const has_root = path[0] == '/';
    auto end = std::string_view::npos;
    auto matched_slash = true;

    for (auto i = len - 1; i >= 1U; --i) {
        if (path[i] == '/') {
            if (!matched_slash) {
                end = i;
                break;
            }
        } else {
            // We saw the first non-path separator
            matched_slash = false;
        }
    }

    if (end == std::string_view::npos) {
        return has_root ? "/"sv : "."sv;
    }

    if (has_root && end == 1) {
        return "//"sv;
    }

    return path.substr(0, end);
}

bool tr_sys_path_is_same_filesystem(std::string_view const path1, std::string_view const path2)
{
    struct stat sb1 = {};
    struct stat sb2 = {};
    return stat(tr_pathbuf{ path1 }.c_str(), &sb1) == 0 && stat(tr_pathbuf{ path2 }.c_str(), &sb2) == 0 &&
        sb1.st_dev == sb2.st_dev;
}

bool tr_sys_path_rename(std::string_view const src_path, std::string_view const dst_path, tr_error* error)
{
    auto const sz_src_path = tr_pathbuf{ src_path };
    auto const sz_dst_path = tr_pathbuf{ dst_path };
    bool const ret = rename(sz_src_path.c_str(), sz_dst_path.c_str()) != -1;

    if (error != nullptr && !ret) {
        error->set_from_errno(errno);
    }

    return ret;
}

/* We try to do a fast (in-kernel) copy using a variety of non-portable system
 * calls. If the current implementation does not support in-kernel copying, we
 * use a user-space fallback instead. */
bool tr_sys_path_copy(
    std::string_view const src_path,
    std::string_view const dst_path,
    tr_error* error,
    std::function<void(uint64_t bytes_copied)> const& on_copied)
{
    auto local_error = tr_error{};
    if (error == nullptr) {
        error = &local_error;
    }

#if defined(USE_COPYFILE)
    auto* const state = on_copied ? copyfile_state_alloc() : nullptr;
    if (state != nullptr) {
        static auto constexpr Report =
            [](int const what, int const stage, copyfile_state_t const st, char const*, char const*, void* const ctx) -> int {
            if (auto copied = off_t{}; what == COPYFILE_COPY_DATA && stage == COPYFILE_PROGRESS &&
                copyfile_state_get(st, COPYFILE_STATE_COPIED, &copied) == 0) {
                (*static_cast<std::function<void(uint64_t)> const*>(ctx))(static_cast<uint64_t>(copied));
            }
            return COPYFILE_CONTINUE;
        };
        auto const callback = copyfile_callback_t{ Report };
        copyfile_state_set(state, COPYFILE_STATE_STATUS_CB, reinterpret_cast<void const*>(callback));
        copyfile_state_set(state, COPYFILE_STATE_STATUS_CTX, &on_copied);
    }

    auto const sz_src_path = tr_pathbuf{ src_path };
    auto const sz_dst_path = tr_pathbuf{ dst_path };
    auto const copied = copyfile(sz_src_path.c_str(), sz_dst_path.c_str(), state, COPYFILE_CLONE | COPYFILE_ALL) >= 0;
    auto const err = errno;
    if (state != nullptr) {
        copyfile_state_free(state);
    }

    if (!copied) {
        error->set_from_errno(err);
        return false;
    }

    return true;

#else /* USE_COPYFILE */

    // Each chunk is copied with one call, so smaller ones report more often.
    static auto constexpr MaxChunk = uint64_t{ 64U * 1024U * 1024U };
    auto const report = [&on_copied](uint64_t const n_copied) {
        if (on_copied) {
            on_copied(n_copied);
        }
    };

    auto const info = tr_sys_path_get_info(src_path, 0, error);
    if (!info) {
        error->prefix_message("Unable to get information on source file: ");
        return false;
    }

    /* Other OSes require us to copy between file descriptors, so open them. */
    tr_sys_file_t const in = tr_sys_file_open(src_path, TR_SYS_FILE_READ | TR_SYS_FILE_SEQUENTIAL, 0, error);
    if (in == TR_BAD_SYS_FILE) {
        error->prefix_message("Unable to open source file: ");
        return false;
    }

    tr_sys_file_t const out = tr_sys_file_open(
        dst_path,
        TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE | TR_SYS_FILE_TRUNCATE,
        0666,
        error);
    if (out == TR_BAD_SYS_FILE) {
        tr_sys_file_close(in);
        error->prefix_message("Unable to open destination file: ");
        return false;
    }

    uint64_t file_size = info->size;
    bool use_fallback = true;

#if defined(USE_COPY_FILE_RANGE) || defined(USE_SENDFILE64)

    auto constexpr IsFallbackErrno = [](int const err) noexcept {
        return err == EXDEV || err == EINVAL || err == ENOSYS || err == EOPNOTSUPP;
    };

    while (file_size > 0U) {
        size_t const chunk_size = std::min({ file_size, uint64_t{ SSIZE_MAX }, MaxChunk });
#if defined(USE_COPY_FILE_RANGE)
        auto const copied = retry_eintr([&] { return copy_file_range(in, nullptr, out, nullptr, chunk_size, 0); });
#else
        auto const copied = retry_eintr([&] { return sendfile64(out, in, nullptr, chunk_size); });
#endif

        if (copied == -1) {
            if (int const err = errno; IsFallbackErrno(err)) {
                file_size = info->size; /* restore file_size for user-space fallback */
            } else {
                error->set_from_errno(err);
                use_fallback = false;
            }
            break;
        }

        if (copied == 0) {
            // Source was truncated before EOF; stop instead of spinning.
            error->set_from_errno(EIO);
            use_fallback = false;
            break;
        }

        auto const n_copied = static_cast<uint64_t>(copied);
        TR_ASSERT(n_copied <= file_size);
        TR_ASSERT(n_copied <= chunk_size);
        file_size -= n_copied;
        report(info->size - file_size);
    }

#endif /* USE_COPY_FILE_RANGE || USE_SENDFILE64 */

    /* Fallback to user-space copy. */
    if (file_size > 0U && use_fallback) {
        static auto constexpr Buflen = size_t{ 1024U * 1024U }; /* 1024 KiB buffer */

        if (lseek(in, 0, SEEK_SET) == -1 || lseek(out, 0, SEEK_SET) == -1) {
            error->set_from_errno(errno);
        } else {
            auto const buf = std::make_unique_for_overwrite<char[]>(Buflen); // NOLINT(modernize-avoid-c-arrays)
            while (file_size > 0U) {
                uint64_t const chunk_size = std::min(file_size, uint64_t{ Buflen });
                uint64_t bytes_read = 0;

                if (!tr_sys_file_read(in, buf.get(), chunk_size, &bytes_read, error)) {
                    break;
                }

                if (bytes_read == 0U) {
                    error->set_from_errno(EIO);
                    break;
                }

                uint64_t written = 0;
                while (written < bytes_read) {
                    uint64_t chunk_written = 0;
                    if (!tr_sys_file_write(out, buf.get() + written, bytes_read - written, &chunk_written, error)) {
                        break;
                    }
                    written += chunk_written;
                }

                if (written < bytes_read) {
                    break;
                }

                TR_ASSERT(written <= file_size);
                file_size -= written;
                report(info->size - file_size);
            }
        }
    }

    /* all copy paths will end here, file_size>0 signifies error */

    /* cleanup */
    bool const close_ok = tr_sys_file_close(out, file_size == 0U ? error : nullptr);
    tr_sys_file_close(in);

    if (file_size != 0U || !close_ok) {
        error->prefix_message("Unable to read/write: ");
        return false;
    }

    return true;

#endif /* USE_COPYFILE */
}

bool tr_sys_path_remove(std::string_view const path, tr_error* error)
{
    auto const sz_path = tr_pathbuf{ path };

    bool const ret = remove(sz_path.c_str()) != -1;

    if (error != nullptr && !ret) {
        error->set_from_errno(errno);
    }

    return ret;
}

char* tr_sys_path_native_separators(char* path)
{
    return path;
}

tr_sys_file_t tr_sys_file_open(std::string_view path, int const flags, int const permissions, tr_error* error)
{
    TR_ASSERT((flags & (TR_SYS_FILE_READ | TR_SYS_FILE_WRITE)) != 0);

    struct native_map_item {
        int symbolic_mask;
        int symbolic_value;
        int native_value;
    };

    auto constexpr NativeMap = std::to_array<native_map_item>({
        {
            .symbolic_mask = TR_SYS_FILE_READ | TR_SYS_FILE_WRITE,
            .symbolic_value = TR_SYS_FILE_READ | TR_SYS_FILE_WRITE,
            .native_value = O_RDWR,
        },
        {
            .symbolic_mask = TR_SYS_FILE_READ | TR_SYS_FILE_WRITE,
            .symbolic_value = TR_SYS_FILE_READ,
            .native_value = O_RDONLY,
        },
        {
            .symbolic_mask = TR_SYS_FILE_READ | TR_SYS_FILE_WRITE,
            .symbolic_value = TR_SYS_FILE_WRITE,
            .native_value = O_WRONLY,
        },
        {
            .symbolic_mask = TR_SYS_FILE_CREATE,
            .symbolic_value = TR_SYS_FILE_CREATE,
            .native_value = O_CREAT,
        },
        {
            .symbolic_mask = TR_SYS_FILE_TRUNCATE,
            .symbolic_value = TR_SYS_FILE_TRUNCATE,
            .native_value = O_TRUNC,
        },
        {
            .symbolic_mask = TR_SYS_FILE_SEQUENTIAL,
            .symbolic_value = TR_SYS_FILE_SEQUENTIAL,
            .native_value = O_SEQUENTIAL,
        },
    });

    int native_flags = O_BINARY | O_LARGEFILE | O_CLOEXEC; // NOLINT(misc-redundant-expression)

    for (auto const& item : NativeMap) {
        if ((flags & item.symbolic_mask) == item.symbolic_value) {
            native_flags |= item.native_value;
        }
    }

    auto const sz_path = tr_pathbuf{ path };
    tr_sys_file_t const ret = retry_eintr([&] { return open(sz_path.c_str(), native_flags, permissions); });

    if (ret != TR_BAD_SYS_FILE) {
        if ((flags & TR_SYS_FILE_SEQUENTIAL) != 0) {
            set_file_for_single_pass(ret);
        }
    } else if (error != nullptr) {
        error->set_from_errno(errno);
    }

    return ret;
}

tr_sys_file_t tr_sys_file_open_temp(char* path_template, tr_error* error)
{
    TR_ASSERT(path_template != nullptr);

    tr_sys_file_t const ret = mkstemp(path_template);

    if (error != nullptr && ret == TR_BAD_SYS_FILE) {
        error->set_from_errno(errno);
    }

    set_file_for_single_pass(ret);

    return ret;
}

bool tr_sys_file_close(tr_sys_file_t handle, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    bool const ret = close(handle) != -1;

    if (error != nullptr && !ret) {
        error->set_from_errno(errno);
    }

    return ret;
}

bool tr_sys_file_read(tr_sys_file_t handle, void* buffer, uint64_t size, uint64_t* bytes_read, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    bool ret = false;

    auto const my_bytes_read = retry_eintr([&] { return read(handle, buffer, size); });
    static_assert(sizeof(*bytes_read) >= sizeof(my_bytes_read));

    if (my_bytes_read != -1) {
        if (bytes_read != nullptr) {
            *bytes_read = my_bytes_read;
        }

        ret = true;
    } else if (error != nullptr) {
        error->set_from_errno(errno);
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
    /* seek requires signed offset, so it should be in mod range */
    TR_ASSERT(offset < UINT64_MAX / 2);

    bool ret = false;

    auto const my_bytes_read = retry_eintr([&] { return pread(handle, buffer, size, static_cast<off_t>(offset)); });
    static_assert(sizeof(*bytes_read) >= sizeof(my_bytes_read));

    if (my_bytes_read != -1 && (size == 0U || my_bytes_read > 0)) {
        if (bytes_read != nullptr) {
            *bytes_read = my_bytes_read;
        }

        ret = true;
    } else if (error != nullptr && my_bytes_read == -1) {
        error->set_from_errno(errno);
    }

    return ret;
}

bool tr_sys_file_write(tr_sys_file_t handle, void const* buffer, uint64_t size, uint64_t* bytes_written, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(buffer != nullptr || size == 0);

    bool ret = false;

    auto const my_bytes_written = retry_eintr([&] { return write(handle, buffer, size); });
    static_assert(sizeof(*bytes_written) >= sizeof(my_bytes_written));

    if (my_bytes_written != -1 && (size == 0U || my_bytes_written > 0)) {
        if (bytes_written != nullptr) {
            *bytes_written = my_bytes_written;
        }

        ret = true;
    } else if (error != nullptr) {
        error->set_from_errno(my_bytes_written == -1 ? errno : EIO);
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
    /* seek requires signed offset, so it should be in mod range */
    TR_ASSERT(offset < UINT64_MAX / 2);

    bool ret = false;

    auto const my_bytes_written = retry_eintr([&] { return pwrite(handle, buffer, size, static_cast<off_t>(offset)); });

    static_assert(sizeof(*bytes_written) >= sizeof(my_bytes_written));

    if (my_bytes_written != -1 && (size == 0U || my_bytes_written > 0)) {
        if (bytes_written != nullptr) {
            *bytes_written = my_bytes_written;
        }

        ret = true;
    } else if (error != nullptr) {
        error->set_from_errno(my_bytes_written == -1 ? errno : EIO);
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
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT(offset < UINT64_MAX / 2);

#ifdef HAVE_PWRITEV
    if (std::size(bufs) > 1U) {
        // POSIX lets a system leave IOV_MAX undefined; _XOPEN_IOV_MAX is the least it must allow.
#if defined(IOV_MAX)
        static auto constexpr MaxIov = std::min(IOV_MAX, 1024);
#else
        static auto constexpr MaxIov = 16; // _XOPEN_IOV_MAX
#endif
        // Not zeroed: the loop below fills every entry the call reads.
        std::array<iovec, MaxIov> iov; // NOLINT(cppcoreguidelines-pro-type-member-init)
        auto const n_iov = std::min(std::size(bufs), std::size(iov));
        for (size_t i = 0U; i < n_iov; ++i) {
            // iovec is shared with readv(), so its pointer isn't const.
            iov[i] = { .iov_base = const_cast<uint8_t*>(std::data(bufs[i])), .iov_len = std::size(bufs[i]) };
        }

        auto const n_written = retry_eintr(
            [&] { return pwritev(handle, std::data(iov), static_cast<int>(n_iov), static_cast<off_t>(offset)); });
        if (n_written == -1) {
            if (error != nullptr) {
                error->set_from_errno(errno);
            }
            return false;
        }

        if (bytes_written != nullptr) {
            *bytes_written = static_cast<uint64_t>(n_written);
        }
        return true;
    }
#endif

    return tr_sys_file_write_at_v_by_copy(handle, bufs, offset, bytes_written, error);
}

bool tr_sys_file_truncate(tr_sys_file_t handle, uint64_t size, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    auto const ret = retry_eintr([&] { return ftruncate(handle, static_cast<off_t>(size)); }) != -1;

    if (error != nullptr && !ret) {
        error->set_from_errno(errno);
    }

    return ret;
}

namespace
{
namespace preallocate_helpers
{
// Returns 0 or an errno value.
// errno can't carry the result: posix_fallocate() returns its error and leaves errno alone.
[[nodiscard]] int reserve_blocks(
    [[maybe_unused]] tr_sys_file_t const handle,
    [[maybe_unused]] uint64_t const size,
    [[maybe_unused]] bool const fast) noexcept
{
#if defined(HAVE_FALLOCATE)
    return retry_eintr([&] { return fallocate(handle, 0, 0, static_cast<off_t>(size)); }) == 0 ? 0 : errno;
#elif defined(__APPLE__)
    // F_ALLOCATEALL alone: trying F_ALLOCATECONTIG first can report partial success on APFS (rustix #1682).
    // F_ALLOCATEPERSIST isn't needed: the ftruncate() below puts the blocks inside EOF.
    auto fst = fstore_t{};
    fst.fst_flags = F_ALLOCATEALL;
    fst.fst_posmode = F_PEOFPOSMODE;
    fst.fst_length = static_cast<off_t>(size);

    if (retry_eintr([&] { return fcntl(handle, F_PREALLOCATE, &fst); }) == -1) {
        return errno;
    }

    // FAT reports success with nothing allocated for an oversize request
    if (fst.fst_bytesalloc < fst.fst_length) {
        return ENOSPC;
    }

    return retry_eintr([&] { return ftruncate(handle, fst.fst_length); }) == 0 ? 0 : errno;
#elif defined(HAVE_POSIX_FALLOCATE)
    // Below fallocate() on purpose: on Linux this is the same syscall,
    // and glibc's fallback writes one byte per 4 KiB block.
    if (fast) {
        return ENOSYS;
    }

    auto err = int{};
    do {
        err = posix_fallocate(handle, 0, static_cast<off_t>(size));
    } while (err == EINTR);
    return err;
#else
    return ENOSYS;
#endif
}
} // namespace preallocate_helpers
} // unnamed namespace

bool tr_sys_file_preallocate(tr_sys_file_t const handle, uint64_t const size, int const flags, tr_error* const error)
{
    using namespace preallocate_helpers;

    TR_ASSERT(handle != TR_BAD_SYS_FILE);

    // fallocate() and posix_fallocate() reject a zero length
    if (size == 0U) {
        return true;
    }

    auto const fast = (flags & TR_SYS_FILE_PREALLOC_FAST) != 0;
    auto const err = reserve_blocks(handle, size, fast);

    if (err == 0) {
        return true;
    }

    // No reservation? Fast mode can still set the size,
    // unless there's no room or the handle isn't writable.
    if (fast && err != EBADF && !tr_error::is_out_of_space(err)) {
        return tr_sys_file_truncate(handle, size, error);
    }

    if (error != nullptr) {
        error->set_from_errno(err);
    }

    return false;
}

bool tr_sys_file_lock([[maybe_unused]] tr_sys_file_t handle, [[maybe_unused]] int operation, tr_error* error)
{
    TR_ASSERT(handle != TR_BAD_SYS_FILE);
    TR_ASSERT((operation & ~(TR_SYS_FILE_LOCK_SH | TR_SYS_FILE_LOCK_EX | TR_SYS_FILE_LOCK_NB)) == 0);
    TR_ASSERT(!!(operation & TR_SYS_FILE_LOCK_SH) + !!(operation & TR_SYS_FILE_LOCK_EX) == 1);

#if defined(F_OFD_SETLK)

    struct flock fl = {};

    switch (operation & (TR_SYS_FILE_LOCK_SH | TR_SYS_FILE_LOCK_EX)) {
    case TR_SYS_FILE_LOCK_SH:
        fl.l_type = F_RDLCK;
        break;

    case TR_SYS_FILE_LOCK_EX:
        fl.l_type = F_WRLCK;
        break;

    default:
        errno = EINVAL;
        if (error != nullptr) {
            error->set_from_errno(EINVAL);
        }
        return false;
    }

    fl.l_whence = SEEK_SET;

    int const native_operation = (operation & TR_SYS_FILE_LOCK_NB) != 0 ? F_OFD_SETLK : F_OFD_SETLKW;
    bool const result = retry_eintr([&] { return fcntl(handle, native_operation, &fl); }) != -1;

#elif defined(HAVE_FLOCK)

    int const native_operation = //
        (((operation & TR_SYS_FILE_LOCK_SH) != 0) ? LOCK_SH : 0) | //
        (((operation & TR_SYS_FILE_LOCK_EX) != 0) ? LOCK_EX : 0) | //
        (((operation & TR_SYS_FILE_LOCK_NB) != 0) ? LOCK_NB : 0);

    bool const result = retry_eintr([&] { return flock(handle, native_operation); }) != -1;

#else

    errno = ENOSYS;
    bool const result = false;

#endif

    if (!result && errno == EAGAIN) {
        errno = EWOULDBLOCK;
    }

    if (error != nullptr && !result) {
        error->set_from_errno(errno);
    }

    return result;
}

bool tr_sys_file_lock_error_is_contended(tr_error const& error) noexcept
{
    return error.code() == EWOULDBLOCK || error.code() == EACCES;
}

bool tr_sys_dir_create_temp(char* path_template, tr_error* error)
{
    TR_ASSERT(path_template != nullptr);

    bool const ret = mkdtemp(path_template) != nullptr;

    if (error != nullptr && !ret) {
        error->set_from_errno(errno);
    }

    return ret;
}
