// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::min
#include <cstdint> // uint8_t, uint64_t
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/open-files.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

namespace
{

[[nodiscard]] auto is_open(tr_sys_file_t fd) noexcept
{
    return fd != TR_BAD_SYS_FILE;
}

[[nodiscard]] bool preallocate_file_fast(
    tr_open_files::Preallocate const& preallocate,
    tr_sys_file_t const fd,
    uint64_t const length,
    tr_error* const error)
{
    auto local_error = tr_error{};

    if (preallocate(fd, length, TR_SYS_FILE_PREALLOC_FAST, &local_error)) {
        return true;
    }

    tr_logAddDebug(fmt::format("Fast preallocation failed: {} ({})", local_error.message(), local_error.code()));

    if (!local_error.is_out_of_space()) {
        static char constexpr Zero = '\0';

        local_error = {};

        // for filesystems that refuse to grow a file by truncating
        if (tr_sys_file_write_at(fd, &Zero, 1, length - 1, nullptr, &local_error)) {
            return true;
        }

        tr_logAddDebug(fmt::format("Fast preallocation fallback failed: {} ({})", local_error.message(), local_error.code()));
    }

    if (error != nullptr) {
        *error = std::move(local_error);
    }

    return false;
}

[[nodiscard]] bool preallocate_file_full(
    tr_open_files::Preallocate const& preallocate,
    tr_sys_file_t const fd,
    uint64_t length,
    tr_error* const error)
{
    auto local_error = tr_error{};

    if (preallocate(fd, length, 0, &local_error)) {
        return true;
    }

    tr_logAddDebug(fmt::format("Full preallocation failed: {} ({})", local_error.message(), local_error.code()));

    if (!local_error.is_out_of_space()) {
        // This fallback writes out the whole file.
        // It runs on FAT and exFAT, which are usually slow external
        // drives, so write in big chunks.
        static auto constexpr ChunkSize = size_t{ 1024U * 1024U };
        auto const buf = std::vector<uint8_t>(static_cast<size_t>(std::min<uint64_t>(length, ChunkSize)));
        bool success = true;

        local_error = {};

        /* fallback: the old-fashioned way */
        while (success && length > 0) {
            uint64_t const this_pass = std::min(length, uint64_t{ std::size(buf) });
            uint64_t bytes_written = 0;
            auto const bytes = std::as_bytes(std::span{ buf }.first(static_cast<size_t>(this_pass)));
            success = tr_sys_file_write(fd, bytes.data(), bytes.size_bytes(), &bytes_written, &local_error);
            length -= bytes_written;
        }

        if (success) {
            return true;
        }

        tr_logAddDebug(fmt::format("Full preallocation fallback failed: {} ({})", local_error.message(), local_error.code()));
    }

    if (error != nullptr) {
        *error = std::move(local_error);
    }

    return false;
}

} // unnamed namespace

// ---

tr_open_files::Handle tr_open_files::get(tr_torrent_id_t const tor_id, tr_file_index_t const file_num, bool const writable)
{
    auto const lock = std::scoped_lock{ mutex_ };

    if (auto const* const found = pool_.get(make_key(tor_id, file_num)); found != nullptr) {
        if (writable && !(*found)->is_writable()) {
            return {};
        }

        return *found;
    }

    return {};
}

tr_open_files::Handle tr_open_files::get(
    tr_torrent_id_t const tor_id,
    tr_file_index_t const file_num,
    bool const writable,
    std::string_view const filename,
    tr_file_preallocation const allocation,
    uint64_t const file_size,
    tr_error& error,
    bool const sequential)
{
    // is there already an entry
    auto const key = make_key(tor_id, file_num);
    auto path = Paths::iterator{};
    auto replaced = Handle{}; // outlives the lock; see mutex_
    {
        auto lock = std::unique_lock{ mutex_ };
        if (opening_.contains(filename)) {
            ++opening_waiters_;
            opening_cv_.wait(lock, [this, filename] { return !opening_.contains(filename); });
            --opening_waiters_;
        }
        if (auto const* const found = pool_.get(key); found != nullptr) {
            if (!writable || (*found)->is_writable()) {
                return *found;
            }

            // Drop it so we can re-open as writable. Anyone still reading
            // through the old descriptor keeps it open until they're done.
            replaced = pool_.erase(key);
        }
        path = opening_.emplace(filename).first;
    }
    replaced.reset();
    auto opening = Opening{ *this, path };

    // Opens of the same path wait for initialization, including preallocation.
    // Other paths can be opened while this one waits on disk.

    auto const create_parent = [filename, &error] {
        auto const dir = tr_sys_path_dirname(filename);
        if (tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777, &error)) {
            return true;
        }

        tr_logAddError(
            fmt::format(
                "Couldn't create '{path}': {error} ({error_code})",
                fmt::arg("path", dir),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return false;
    };

    auto const info = tr_sys_path_get_info(filename);
    bool const already_existed = info && info->isFile();

    // Only an open that may write cuts a too-large file to size. A read,
    // such as a verify of files the torrent may not own, changes nothing.
    bool const resize_needed = writable && already_existed && (file_size < info->size);

    // open the file
    int flags = writable ? (TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE) : 0;
    flags |= TR_SYS_FILE_READ;
    if (sequential) {
        flags |= TR_SYS_FILE_SEQUENTIAL;
    }
    auto fd = tr_sys_file_open(filename, flags, 0666, &error);

    // Create missing parent subfolders lazily on ENOENT, retrying once in case
    // clearing another torrent's old location pruned an empty folder mid-open.
    for (auto attempt = 0; attempt < 2 && !is_open(fd) && writable && error.is_enoent(); ++attempt) {
        error = {};
        if (!create_parent()) {
            return {};
        }
        fd = tr_sys_file_open(filename, flags, 0666, &error);
    }

    if (!is_open(fd)) {
        // A reader logs its own failures, or doesn't: a verify expects some.
        if (writable) {
            tr_logAddError(
                fmt::format(
                    "Couldn't open '{path}': {error} ({error_code})",
                    fmt::arg("path", filename),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));
        }
        return {};
    }

    // The descriptor is owned from here on, so returning early closes it.
    auto file = std::make_shared<OpenFile const>(fd, writable, sequential);

    if (writable && !already_existed && file_size > 0U && allocation != tr_file_preallocation::None) {
        bool success = false;
        char const* type = nullptr;

        if (allocation == tr_file_preallocation::Full) {
            success = preallocate_file_full(preallocate_, fd, file_size, &error);
            type = "full";
        } else if (allocation == tr_file_preallocation::Fast) {
            success = preallocate_file_fast(preallocate_, fd, file_size, &error);
            type = "fast";
        }

        TR_ASSERT(type != nullptr);

        if (!success) {
            tr_logAddError(
                fmt::format(
                    "Couldn't preallocate '{path}': {error} ({error_code})",
                    fmt::arg("path", filename),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));

            // Free what the failed attempt reserved. The empty file
            // stays, so the next open skips preallocation.
            (void)tr_sys_file_truncate(fd, 0U);
            return {};
        }

        tr_logAddDebug(fmt::format("Preallocated file '{}' ({}, size: {})", filename, type, file_size));
    }

    // If the file already exists and it's too large, truncate it.
    // This is a fringe case that happens if a torrent's been updated
    // and one of the updated torrent's files is smaller.
    // https://bugs.launchpad.net/ubuntu/+source/transmission/+bug/318249
    if (resize_needed && !tr_sys_file_truncate(fd, file_size, &error)) {
        tr_logAddError(
            fmt::format(
                "Couldn't truncate '{path}': {error} ({error_code})",
                fmt::arg("path", filename),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return {};
    }

    if (!already_existed) {
        n_files_created_.fetch_add(1U, std::memory_order_relaxed);
    }

    // cache it and wake waiters before dropping any evicted handle
    auto evicted = Handle{}; // outlives the lock; see mutex_
    {
        auto lock = std::unique_lock{ mutex_ };
        evicted = pool_.add(Key{ key }, Handle{ file });
        opening.release(std::move(lock));
    }
    return file;
}

void tr_open_files::Opening::release(std::unique_lock<std::mutex> lock) noexcept
{
    TR_ASSERT(lock.owns_lock() && lock.mutex() == &owner_.mutex_);
    TR_ASSERT(active_);
    active_ = false;

    auto notify = false;
    {
        // Scope-exit unlocks noexcept; lock.unlock() can throw std::system_error and ~Opening() calls this.
        auto const held = std::move(lock);
        owner_.opening_.erase(path_);
        notify = owner_.opening_waiters_ != 0U;
    }
    if (notify) {
        owner_.opening_cv_.notify_all();
    }
}

tr_open_files::Opening::~Opening()
{
    if (!active_) {
        return;
    }

    release(std::unique_lock{ owner_.mutex_ });
}

std::vector<tr_open_files::Handle> tr_open_files::close_all()
{
    auto const lock = std::scoped_lock{ mutex_ };
    return pool_.clear();
}

std::vector<tr_open_files::Handle> tr_open_files::close_torrent(tr_torrent_id_t const tor_id)
{
    auto const lock = std::scoped_lock{ mutex_ };
    return pool_.erase_if([tor_id](Key const& key, Handle const& /*unused*/) { return key.first == tor_id; });
}

tr_open_files::Handle tr_open_files::close_file(tr_torrent_id_t const tor_id, tr_file_index_t const file_num)
{
    auto const lock = std::scoped_lock{ mutex_ };
    return pool_.erase(make_key(tor_id, file_num));
}

tr_open_files::OpenFile::~OpenFile()
{
    if (is_open(fd_)) {
        tr_sys_file_close(fd_);
    }
}
