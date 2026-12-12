// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cerrno> // EINVAL
#include <cstdint> // uint64_t
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple> // std::tuple_size_v
#include <vector>

#include <fmt/format.h>

#include <small/vector.hpp>

#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

namespace tr
{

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
    return files.find(file_index, search_paths());
}

std::optional<tr_sha1_digest_t> StorageDescriptor::piece_hash(tr_piece_index_t const piece, tr_error* const error) const
{
    TR_ASSERT(piece < block_info.piece_count());

    if (piece_hashes) {
        return (*piece_hashes)[piece];
    }

    auto read_error = tr_error{};
    if (auto const fd = tr_sys_file_open(torrent_file, TR_SYS_FILE_READ, 0, &read_error); fd != TR_BAD_SYS_FILE) {
        // The 'pieces' key and the length of its hashes come just before them,
        // which shows that the file still has its hashes at this offset.
        static auto constexpr HashLen = std::tuple_size_v<tr_sha1_digest_t>;
        auto const expected_prefix = tr_torrent_metainfo::pieces_prefix(uint64_t{ block_info.piece_count() } * HashLen);
        auto const prefix_len = std::size(expected_prefix);
        auto prefix = std::string(prefix_len, '\0');
        auto hash = tr_sha1_digest_t{};
        auto n_read = uint64_t{};
        auto const ok = piece_hashes_offset >= prefix_len &&
            tr_sys_file_read_at(fd, std::data(prefix), prefix_len, piece_hashes_offset - prefix_len, &n_read, &read_error) &&
            n_read == prefix_len && prefix == expected_prefix &&
            tr_sys_file_read_at(
                            fd,
                            std::data(hash),
                            HashLen,
                            piece_hashes_offset + (uint64_t{ piece } * HashLen),
                            &n_read,
                            &read_error) &&
            n_read == HashLen;
        tr_sys_file_close(fd);

        if (ok) {
            return hash;
        }
    }

    // A file that reads fine but lacks the hashes there may still have them
    // elsewhere: a tracker edit moves them, and a read set up before the edit
    // looks where they were.
    if (!read_error) {
        if (auto const hashes = read_piece_hashes(&read_error); hashes) {
            return (*hashes)[piece];
        }
    }

    if (error != nullptr) {
        *error = std::move(read_error);
    }
    return {};
}

std::shared_ptr<std::vector<tr_sha1_digest_t> const> StorageDescriptor::read_piece_hashes(tr_error* const error) const
{
    auto metainfo = tr_torrent_metainfo{};
    if (!metainfo.parse_torrent_file(torrent_file, nullptr, error)) {
        return {};
    }

    if (metainfo.info_hash() != info_hash || metainfo.piece_count() != block_info.piece_count()) {
        if (error != nullptr) {
            error->set(EINVAL, "torrent file has changed");
        }
        return {};
    }

    return metainfo.piece_hashes();
}

} // namespace tr
