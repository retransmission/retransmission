// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef>
#include <cstdint> // uint64_t
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libtransmission/file.h"
#include "libtransmission/macros.h"
#include "libtransmission/types.h"

struct tr_error;

/**
 * A simple collection of files & utils for finding them, moving them, etc.
 */
struct tr_torrent_files {
public:
    [[nodiscard]] static std::shared_ptr<tr_torrent_files const> const& empty_shared();

    [[nodiscard]] constexpr bool empty() const noexcept
    {
        return std::empty(sizes_);
    }

    [[nodiscard]] constexpr size_t file_count() const noexcept
    {
        return std::size(sizes_);
    }

    [[nodiscard]] constexpr uint64_t file_size(tr_file_index_t const file_index) const
    {
        return sizes_.at(file_index);
    }

    [[nodiscard]] constexpr std::span<uint64_t const> file_sizes() const noexcept TR_LIFETIMEBOUND
    {
        return sizes_;
    }

    [[nodiscard]] constexpr auto total_size() const noexcept
    {
        return total_size_;
    }

    [[nodiscard]] constexpr std::string const& path(tr_file_index_t const file_index) const
    {
        return paths_.at(file_index);
    }

    void set_path(tr_file_index_t const file_index, std::string_view const path)
    {
        auto& current = paths_.at(file_index);
        if (current != path) {
            current = path;
            current.shrink_to_fit();
        }
    }

    void insert_subpath_prefix(std::string_view const path)
    {
        auto prefix = std::string{ path };
        prefix += '/';

        for (auto& current : paths_) {
            current.insert(0, prefix);
            current.shrink_to_fit();
        }
    }

    constexpr void reserve(size_t const n_files)
    {
        paths_.reserve(n_files);
        sizes_.reserve(n_files);
    }

    constexpr void shrink_to_fit()
    {
        paths_.shrink_to_fit();
        sizes_.shrink_to_fit();
    }

    constexpr void clear() noexcept
    {
        paths_.clear();
        sizes_.clear();
        total_size_ = uint64_t{};
    }

    // Returned views refer to `*this` and are invalidated by destruction or mutation.
    [[nodiscard]] std::vector<std::pair<std::string_view /*path*/, uint64_t /*size*/>> sorted_by_path() const TR_LIFETIMEBOUND;

    // Returned view refers to `*this` and is invalidated by destruction or mutation.
    [[nodiscard]] std::optional<std::string_view> find_duplicate_path() const TR_LIFETIMEBOUND;

    constexpr tr_file_index_t add(std::string_view const path, uint64_t const file_size)
    {
        auto const ret = static_cast<tr_file_index_t>(std::size(paths_));
        paths_.emplace_back(path);
        sizes_.push_back(file_size);
        total_size_ = file_size > std::numeric_limits<uint64_t>::max() - total_size_ ? std::numeric_limits<uint64_t>::max() :
                                                                                       total_size_ + file_size;
        return ret;
    }

    // What a move leaves at the old location.
    // It owns its paths, so it stays valid however the torrent changes.
    struct MoveLeftovers {
        // Removes `sources`, then sweeps junk and empty dirs out of `trees`.
        // Nothing in `roots` is swept.
        void remove() const;

        std::set<std::string> sources;
        std::set<std::string> trees;
        std::vector<std::string> roots;
        std::string parent_name;
    };

    // Where a move is: the file it's on, and the bytes placed so far.
    struct MoveProgress {
        std::string_view subpath;
        size_t file_index = 0U; // counting only the files that move
        size_t file_count = 0U;
        uint64_t bytes_done = 0U;
        uint64_t bytes_total = 0U;
    };

    using OnMoveProgress = std::function<void(MoveProgress const&)>;

    // Called with how many of a removal's files are gone so far.
    using OnRemoveProgress = std::function<void(size_t n_removed, size_t n_files)>;

    // Puts every file under `parent_in`, or puts back what moved and returns nothing.
    // Call remove() on the result once the new location is saved.
    // A kill before that leaves the saved location usable.
    //
    // With `needs_copy`, the move may only rename. If a file would have to
    // be copied from another filesystem, no file moves: this sets
    // `*needs_copy` and returns nothing, without an error. Finding that
    // out takes a few stats, where the copy can take minutes.
    [[nodiscard]] std::optional<MoveLeftovers> move(
        std::span<std::string_view const> old_parents,
        std::string_view parent_in,
        std::string_view parent_name = "",
        tr_error* error = nullptr,
        bool* needs_copy = nullptr,
        OnMoveProgress const& on_progress = {}) const;

    // Adds same-sized copies of the files under `parent_in` to `leftovers`.
    // Only for a move known to have been interrupted, which leaves whole copies behind.
    // Otherwise a same-named file under an old parent may be another torrent's.
    void add_copies_left_by_killed_move(
        MoveLeftovers& leftovers,
        std::span<std::string_view const> old_parents,
        std::string_view parent_in) const;

    void remove(
        std::string_view parent_in,
        tr_torrent_remove_func const& func,
        tr_error* error = nullptr,
        OnRemoveProgress const& on_progress = {}) const;

    // Remove a matching copy from each root using the single-root deletion path and its callback.
    // Roots without matching files are left alone.
    void remove(
        std::span<std::string_view const> parents,
        tr_torrent_remove_func const& func,
        tr_error* error = nullptr,
        OnRemoveProgress const& on_progress = {}) const;

    static constexpr std::string_view PartialFileSuffix = ".part";

    /**
     * A file located on disk.
     *
     * `base` views the same storage as the matching entry of the `paths` span
     * passed into `find()`; `subpath` views the `tr_torrent_files`.
     * A FoundFile is valid only as long as both of those outlive it.
     *
     * filename() builds the name in whichever buffer the caller names, so
     * callers on hot paths can use a stack buffer, e.g. filename<tr_pathbuf>().
     */
    struct FoundFile : public tr_sys_path_info {
        // "/home/foo/Downloads"
        std::string_view base;

        // "torrent/01-file-one.txt"
        std::string_view subpath;

        // whether the file is an incomplete download
        bool is_partial = false;

        // what `subpath` needs appended to name the file on disk
        [[nodiscard]] constexpr std::string_view suffix() const noexcept
        {
            return is_partial ? PartialFileSuffix : std::string_view{};
        }

        // "/home/foo/Downloads/torrent/01-file-one.txt"
        template<typename Buf = std::string>
        [[nodiscard]] Buf filename() const
        {
            return filename_under<Buf>(base);
        }

        // what this file would be named if it lived under `parent` instead of `base`
        template<typename Buf = std::string>
        [[nodiscard]] Buf filename_under(std::string_view parent) const
        {
            auto buf = Buf{};
            buf += parent;
            buf += '/';
            buf += subpath;
            buf += suffix();
            return buf;
        }
    };

    [[nodiscard]] std::optional<FoundFile> find(tr_file_index_t file_index, std::span<std::string_view const> paths) const;
    [[nodiscard]] bool has_any_local_data(std::span<std::string_view const> paths) const;
    [[nodiscard]] std::string_view primary_mime_type() const;

    [[nodiscard]] static bool is_valid_subpath_component(std::string_view path, bool os_specific = true) noexcept;

    static void sanitize_subpath(std::string_view path, std::string& append_me, bool os_specific = true);

    [[nodiscard]] static std::string sanitize_subpath(std::string_view path, bool os_specific = true)
    {
        auto ret = std::string{};
        ret.reserve(std::size(path));
        sanitize_subpath(path, ret, os_specific);
        return ret;
    }

private:
    std::vector<std::string> paths_;
    std::vector<uint64_t> sizes_;
    uint64_t total_size_ = 0;
};
