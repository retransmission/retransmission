// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstdint> // uint8_t, uint64_t
#include <span>
#include <vector>

#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/file.h" // tr_sys_file_t
#include "libtransmission/types.h"

class tr_open_files;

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
 * Recalculates a piece's hash from the data on disk.
 *
 * Reads the piece in chunks into `scratch`, which grows to hold one and
 * never shrinks. Safe to call from any thread.
 */
[[nodiscard]] tr_error tr_ioRecalculateHash(
    tr::StorageDescriptor const& desc,
    tr_open_files& open_files,
    tr_piece_index_t piece,
    tr_sha1_digest_t& setme,
    std::vector<uint8_t>& scratch);
