// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint64_t
#include <optional>
#include <span>

#include "libtransmission/block-info.h"
#include "libtransmission/crypto-utils.h" // tr_sha1
#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/file.h" // tr_sys_file_t
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

class tr_open_files;
struct tr_torrent;

namespace tr
{
struct StorageDescriptor;
}

/**
 * Reads `std::size(setme)` bytes of torrent data, starting at byte `begin`.
 *
 * `verify` says a verify is reading. A verify reads each file once, front
 * to back, so the files it opens are opened for one pass. And it expects
 * to find data missing, so a failed read isn't logged: the verify reports
 * it as missing pieces.
 *
 * Safe to call from any thread.
 */
[[nodiscard]] tr_error tr_ioRead(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    uint64_t begin,
    std::span<uint8_t> setme,
    bool verify = false);

/**
 * Like tr_ioRead(), but succeeds only if it never waits for the disk:
 * every file it touches is already open in `open_files`, and every byte
 * is already in the page cache. False means call tr_ioRead() instead.
 *
 * Safe to call from any thread.
 */
[[nodiscard]] bool tr_ioReadCached(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    uint64_t begin,
    std::span<uint8_t> setme);

/**
 * Writes torrent data starting at byte `begin`.
 *
 * Creates, preallocates, and truncates files as needed.
 * Safe to call from any thread.
 *
 * Does no error handling of its own. The caller decides what to do with
 * the returned error.
 */
[[nodiscard]] tr_error tr_ioWrite(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    uint64_t begin,
    std::span<uint8_t const> writeme);

/**
 * Writes `writeme`'s buffers back to back, starting at byte `begin`.
 *
 * Behaves like the single-buffer `tr_ioWrite()`, but hands the buffers to
 * the OS together, so they reach a file in few calls without being
 * copied. See `tr_sys_file_write_at_v()`.
 */
[[nodiscard]] tr_error tr_ioWrite(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    uint64_t begin,
    std::span<std::span<uint8_t const> const> writeme);

namespace tr::detail
{
using WriteAtV = bool (*)(tr_sys_file_t, std::span<std::span<uint8_t const> const>, uint64_t, uint64_t*, tr_error*);

// Writes one file's `bufs` back to back from `file_offset`, calling
// `write_at_v` until they are all written. tr_ioWrite() passes
// tr_sys_file_write_at_v(); tests pass one that stops short.
bool write_entire_bufs(
    tr_sys_file_t fd,
    uint64_t file_offset,
    std::span<std::span<uint8_t const> const> bufs,
    tr_error& error,
    WriteAtV write_at_v);
} // namespace tr::detail

/**
 * Hashes one piece from whatever `get_block` returns for each of its blocks.
 *
 * `get_block(block)` returns the block's bytes, or an empty span if they
 * can't be had. Blocks at the piece's edges are sliced down to the piece.
 *
 * @return the hash, or no value if any block couldn't be had.
 */
template<typename GetBlock> // std::span<uint8_t const>(tr_block_index_t)
[[nodiscard]] std::optional<tr_sha1_digest_t> tr_ioHashPiece(
    tr_block_info const& block_info,
    tr_piece_index_t const piece,
    GetBlock get_block)
{
    TR_ASSERT(piece < block_info.piece_count());

    auto sha = tr_sha1{};

    auto const [begin_byte, end_byte] = block_info.byte_span_for_piece(piece);
    auto const [begin_block, end_block] = block_info.block_span_for_piece(piece);
    [[maybe_unused]] auto n_bytes_checked = size_t{};
    for (auto block = begin_block; block < end_block; ++block) {
        auto span = std::span<uint8_t const>{ get_block(block) };
        if (std::empty(span)) {
            return {};
        }

        auto const byte_span = block_info.byte_span_for_block(block);
        TR_ASSERT(std::size(span) == byte_span.size());

        if (block + 1U == end_block) {
            span = span.first(static_cast<size_t>(end_byte - byte_span.begin));
        }
        if (block == begin_block) {
            span = span.subspan(static_cast<size_t>(begin_byte - byte_span.begin));
        }

        sha.add(span);
        n_bytes_checked += std::size(span);
    }

    TR_ASSERT(block_info.piece_size(piece) == n_bytes_checked);
    return sha.finish();
}

/**
 * Recalculates a piece's hash from the data on disk.
 *
 * Safe to call from any thread.
 */
[[nodiscard]] tr_error tr_ioRecalculateHash(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    tr_piece_index_t piece,
    tr_sha1_digest_t& setme);

/**
 * @brief Test to see if the piece matches its metainfo's SHA1 checksum.
 */
[[nodiscard]] bool tr_ioTestPiece(tr_torrent const& tor, tr_piece_index_t piece);
