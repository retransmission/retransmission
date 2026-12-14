// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstdint> // uint64_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <small/vector.hpp>

#include "libtransmission/bitfield.h"
#include "libtransmission/block-info.h"
#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/file-piece-map.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/types.h"

namespace tr
{

// Where a torrent's files may live, in search order: the download dir,
// then the incomplete dir. A dir that is unset or repeats the first is skipped.
// The views refer to the arguments, not to the returned container.
[[nodiscard]] small::max_size_vector<std::string_view, 2> search_paths(
    std::string_view download_dir,
    std::string_view incomplete_dir);

/**
 * An immutable snapshot of everything disk IO needs to know about one
 * torrent's data on disk.
 *
 * Disk ops resolve paths against a descriptor instead of touching
 * `tr_torrent` or `tr_session`, so they can run on any thread and
 * nothing changes under them. `tr_torrent::storage_descriptor()` takes
 * a fresh snapshot whenever the torrent's storage state changes.
 */
struct StorageDescriptor {
    tr_torrent_id_t id = {};

    tr_block_info block_info;
    std::shared_ptr<tr_torrent_files const> files = tr_torrent_files::empty_shared();
    std::shared_ptr<tr_file_piece_map const> fpm = tr_file_piece_map::empty_shared();

    // Only wanted files get preallocated when they're created.
    tr_bitfield files_wanted{ 0 };

    // The torrent name, for log messages.
    std::string name;

    tr::shared_string download_dir;
    tr::shared_string incomplete_dir;

    // Where new files are created. One of the two dirs above.
    tr::shared_string current_dir;

    tr_file_preallocation preallocation = tr_file_preallocation::None;

    // Whether new files get tr_torrent_files::PartialFileSuffix.
    bool partial_file_naming = false;

    // The pieces' hashes, while they're in memory.
    std::shared_ptr<std::vector<tr_sha1_digest_t> const> piece_hashes;

    // Where the .torrent file lives (named `<info_hash>.torrent`), which always has the hashes.
    tr::shared_string torrent_dir;
    tr_sha1_digest_t info_hash = {};
    uint64_t piece_hashes_offset = 0;

    // Where the files may live. The views refer to this descriptor.
    [[nodiscard]] auto search_paths() const
    {
        return tr::search_paths(download_dir.sv(), incomplete_dir.sv());
    }

    // Where the file lives on disk. Looks under search_paths(), with and
    // without the partial-file suffix.
    [[nodiscard]] std::optional<tr_torrent_files::FoundFile> find(tr_file_index_t file_index) const;

    // The hash `piece` should have. Reads it from the .torrent file in `torrent_dir`
    // if the hashes aren't in memory. Sets `error` only if it returns nothing.
    [[nodiscard]] std::optional<tr_sha1_digest_t> piece_hash(tr_piece_index_t piece, tr_error* error = nullptr) const;

    // Every piece's hash, read from the .torrent file in `torrent_dir` and checked against `info_hash`.
    [[nodiscard]] std::shared_ptr<std::vector<tr_sha1_digest_t> const> read_piece_hashes(tr_error* error = nullptr) const;
};

} // namespace tr
