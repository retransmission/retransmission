// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <atomic>
#include <condition_variable>
#include <cstddef> // for size_t
#include <cstdint> // for uintX_t
#include <functional>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libtransmission/file.h" // tr_sys_file_t
#include "libtransmission/lru-cache.h"
#include "libtransmission/types.h"

// A pool of open files that are cached while reading / writing torrents' data
class tr_open_files
{
public:
    // An open descriptor, shared by everyone using the file.
    //
    // The pool holds one reference and hands out more. Evicting the entry
    // or closing the file drops the pool's reference only: the descriptor
    // survives until its last user is done with it. That is what lets a
    // caller keep reading through a descriptor that close_torrent() or an
    // LRU eviction has already removed from the pool, without the read
    // landing on a descriptor the kernel has since reassigned.
    class OpenFile
    {
    public:
        OpenFile(tr_sys_file_t fd, bool writable, bool sequential) noexcept
            : fd_{ fd }
            , writable_{ writable }
            , sequential_{ sequential }
        {
        }

        OpenFile(OpenFile const&) = delete;
        OpenFile(OpenFile&&) = delete;
        OpenFile& operator=(OpenFile const&) = delete;
        OpenFile& operator=(OpenFile&&) = delete;
        ~OpenFile();

        [[nodiscard]] constexpr auto fd() const noexcept
        {
            return fd_;
        }

        [[nodiscard]] constexpr auto is_writable() const noexcept
        {
            return writable_;
        }

        // For tests. True if the file was opened for one pass, front to back.
        [[nodiscard]] constexpr auto is_sequential() const noexcept
        {
            return sequential_;
        }

        // Hold this around positioned reads and writes.
        //
        // Everyone using a file shares one descriptor, and on Windows
        // positioned IO moves that descriptor's file pointer, so two
        // threads issuing it at once read or write through each other.
        // POSIX pread and pwrite take the offset per call and don't, so
        // the lock is absent there and reads stay parallel.
        // NOLINTNEXTLINE(readability-convert-member-functions-to-static): locks io_mutex_ on Windows
        [[nodiscard]] std::unique_lock<std::mutex> io_lock() const
        {
#ifdef _WIN32
            return std::unique_lock{ io_mutex_ };
#else
            return {};
#endif
        }

    private:
        tr_sys_file_t fd_ = TR_BAD_SYS_FILE;
        bool writable_ = false;
        bool sequential_ = false;

#ifdef _WIN32
        mutable std::mutex io_mutex_;
#endif
    };

    // A reference to a pooled descriptor. Empty if the file isn't available.
    using Handle = std::shared_ptr<OpenFile const>;

    using Preallocate = std::function<bool(tr_sys_file_t, uint64_t, int, tr_error*)>;

    explicit tr_open_files(Preallocate preallocate = tr_sys_file_preallocate)
        : preallocate_{ std::move(preallocate) }
    {
    }

    [[nodiscard]] Handle get(tr_torrent_id_t tor_id, tr_file_index_t file_num, bool writable);

    // Opens the file if it isn't open yet. With `sequential`, the OS is
    // told that it will be read once, front to back: see
    // TR_SYS_FILE_SEQUENTIAL. A file that's already open is shared as is.
    [[nodiscard]] Handle get(
        tr_torrent_id_t tor_id,
        tr_file_index_t file_num,
        bool writable,
        std::string_view filename,
        tr_file_preallocation allocation,
        uint64_t file_size,
        tr_error& error,
        bool sequential = false);

    // These take the files out of the pool and return the pool's reference
    // to each. A file is closed when its last reference goes, which can
    // wait on the disk, so the caller chooses where: dropping the result
    // right away closes every file that nobody else is using.
    std::vector<Handle> close_all();
    std::vector<Handle> close_torrent(tr_torrent_id_t tor_id);
    Handle close_file(tr_torrent_id_t tor_id, tr_file_index_t file_num);

    // How many files get() has created on disk since the last call.
    [[nodiscard]] size_t take_files_created() noexcept
    {
        return n_files_created_.exchange(0U, std::memory_order_relaxed);
    }

private:
    using Key = std::pair<tr_torrent_id_t, tr_file_index_t>;
    using Paths = std::set<std::string, std::less<>>;

    // Marks a path as being opened for as long as it lives.
    // Opens of that path wait until it's gone, whichever torrent
    // they're for, so none of them sees a half-initialized file.
    class Opening
    {
    public:
        Opening(tr_open_files& owner, Paths::iterator const path) noexcept
            : owner_{ owner }
            , path_{ path }
        {
        }

        Opening(Opening const&) = delete;
        Opening(Opening&&) = delete;
        Opening& operator=(Opening const&) = delete;
        Opening& operator=(Opening&&) = delete;
        ~Opening();

        // Takes ownership of a lock on `owner_.mutex_`. Removes the entry,
        // unlocks it, and wakes any thread waiting on this path.
        void release(std::unique_lock<std::mutex> lock) noexcept;

    private:
        tr_open_files& owner_;
        Paths::iterator path_;
        bool active_ = true;
    };

    [[nodiscard]] static Key make_key(tr_torrent_id_t tor_id, tr_file_index_t file_num) noexcept
    {
        return std::make_pair(tor_id, file_num);
    }

    static constexpr size_t MaxOpenFiles = 64U;

    Preallocate const preallocate_;

    // Guards pool_ and opening_. File initialization and close run outside
    // the lock: a close can flush dirty pages to a slow disk, and the
    // session thread takes this lock to detach files on close. Nothing
    // drops what may be the last reference to a file while holding the lock.
    std::mutex mutex_;
    std::condition_variable opening_cv_;
    Paths opening_;
    size_t opening_waiters_ = 0U;
    tr_lru_cache<Key, Handle, MaxOpenFiles> pool_;

    std::atomic<size_t> n_files_created_ = 0U;
};
