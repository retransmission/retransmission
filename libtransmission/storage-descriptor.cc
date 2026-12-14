// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <small/vector.hpp>

#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"

using namespace std::literals;

namespace tr
{

namespace
{
[[nodiscard]] tr_pathbuf torrent_file_path(tr::shared_string const& torrent_dir, tr_sha1_digest_t const& info_hash)
{
    return tr_pathbuf{ torrent_dir.sv(), '/', tr_sha1_string{ info_hash }.sv(), ".torrent"sv };
}
} // namespace

small::max_size_vector<std::string_view, 2> search_paths(
    std::string_view const download_dir,
    std::string_view const incomplete_dir)
{
    auto paths = small::max_size_vector<std::string_view, 2>{};

    if (!std::empty(download_dir)) {
        paths.push_back(download_dir);
    }

    if (!std::empty(incomplete_dir) && incomplete_dir != download_dir) {
        paths.push_back(incomplete_dir);
    }

    return paths;
}

std::optional<tr_torrent_files::FoundFile> StorageDescriptor::find(tr_file_index_t const file_index) const
{
    return files->find(file_index, search_paths());
}

std::optional<tr_sha1_digest_t> StorageDescriptor::piece_hash(tr_piece_index_t const piece, tr_error* const error) const
{
    TR_ASSERT(piece < block_info.piece_count());

    if (piece_hashes) {
        return (*piece_hashes)[piece];
    }

    if (torrent_dir.empty()) {
        if (error != nullptr) {
            error->set_from_errno(ENOENT);
        }
        return {};
    }

    auto const path = torrent_file_path(torrent_dir, info_hash);
    return tr_torrent_metainfo::read_piece_hash(
        path.sv(),
        info_hash,
        block_info.piece_count(),
        piece_hashes_offset,
        piece,
        error);
}

std::shared_ptr<std::vector<tr_sha1_digest_t> const> StorageDescriptor::read_piece_hashes(tr_error* const error) const
{
    if (torrent_dir.empty()) {
        if (error != nullptr) {
            error->set_from_errno(ENOENT);
        }
        return {};
    }

    auto const path = torrent_file_path(torrent_dir, info_hash);
    return tr_torrent_metainfo::read_piece_hashes(path.sv(), info_hash, block_info.piece_count(), error);
}

} // namespace tr
