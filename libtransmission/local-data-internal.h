// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <cstddef> // size_t
#include <cstdint> // uint8_t, uint32_t
#include <ctime> // time_t
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtransmission/local-data.h"
#include "libtransmission/torrent-files.h"

class tr_open_files;
class tr_sha1;

namespace tr
{

class DiskActivityBoard;
struct StorageDescriptor;

namespace detail
{

// Interface for the threaded backend, implemented in local-data-workers.cc.
class ThreadedLocalData
{
public:
    virtual ~ThreadedLocalData() = default;

    [[nodiscard]] static std::shared_ptr<ThreadedLocalData> create(
        tr_open_files& open_files,
        DiskActivityBoard& board,
        LocalData::DescriptorProvider provider,
        LocalData::Marshal marshal,
        size_t n_workers,
        size_t retained_bytes,
        LocalData::WriteHold write_hold,
        std::optional<uint32_t> threadless_seed = {},
        TimerMaker* threadless_timers = nullptr);

    virtual void read(tr_torrent_id_t id, tr_byte_span_t span, LocalData::OnRead on_read) = 0;
    virtual void test_piece(tr_torrent_id_t id, tr_piece_index_t piece, LocalData::OnTest on_test) = 0;
    virtual void hash_span(
        tr_torrent_id_t id,
        tr_byte_span_t span,
        std::unique_ptr<tr_sha1> sha,
        LocalData::OnHashSpan on_hashed) = 0;
    virtual void write(
        tr_torrent_id_t id,
        tr_byte_span_t span,
        std::unique_ptr<BlockData> data,
        LocalData::OnWrite on_write) = 0;
    virtual void move(tr_torrent_id_t id, LocalData::MoveRequest request) = 0;
    virtual void remove(tr_torrent_id_t id, tr_torrent_remove_func remove_func, LocalData::OnRemove on_remove) = 0;
    virtual void rename(tr_torrent_id_t id, LocalData::RenameRequest request) = 0;
    virtual void close_torrent(tr_torrent_id_t id, LocalData::OnClose on_close, std::optional<tr_bitfield> sync_complete) = 0;
    virtual void close_file(tr_torrent_id_t id, tr_file_index_t file, LocalData::OnClose on_close) = 0;
    virtual void close_completed_file(tr_torrent_id_t id, tr_file_index_t file, LocalData::OnCompletedFileClosed on_closed) = 0;
    virtual void create_empty_files(tr_torrent_id_t id) = 0;
    virtual void find_files(tr_torrent_id_t id, bool stop_at_first, LocalData::OnFound on_found) = 0;
    virtual void read_piece_hashes(
        tr_torrent_id_t id,
        std::string torrent_file,
        tr_sha1_digest_t const& info_hash,
        tr_piece_index_t piece_count,
        LocalData::OnPieceHashes on_read) = 0;

    [[nodiscard]] virtual bool admin_op_pending(tr_torrent_id_t id) const = 0;
    virtual void begin_shutdown() = 0;
    [[nodiscard]] virtual bool is_quiet() = 0;
    [[nodiscard]] virtual LocalData::Stats stats() const noexcept = 0;
    virtual void set_paused(bool paused, bool lanes_too) = 0;
    virtual void set_retained_bytes(size_t max_bytes) = 0;
    virtual void set_write_hold(LocalData::WriteHold hold) = 0;
    virtual void end_write_hold() = 0;
    virtual void release_unused_memory() = 0;
    [[nodiscard]] virtual bool has_unheld_writes() const = 0;
    [[nodiscard]] virtual bool has_held_writes() const = 0;
    virtual bool step(DiskThread which) = 0;
    virtual void deliver() = 0;
};

[[nodiscard]] bool is_valid_read(StorageDescriptor const* desc, tr_byte_span_t span) noexcept;
[[nodiscard]] bool is_valid_hash_span(StorageDescriptor const* desc, tr_byte_span_t span) noexcept;
[[nodiscard]] bool is_valid_write(tr_byte_span_t span, BlockData const* data) noexcept;
[[nodiscard]] std::span<uint8_t> scratch_bytes(std::vector<uint8_t>& scratch, size_t n);

[[nodiscard]] tr_error hash_span_from_disk(
    StorageDescriptor const& desc,
    tr_open_files& open_files,
    tr_byte_span_t span,
    std::vector<uint8_t>& scratch,
    tr_sha1& sha,
    std::vector<tr_sha1_digest_t>& setme_hashes);

[[nodiscard]] std::optional<tr_torrent_files::MoveLeftovers> place_files(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    LocalData::MoveTarget const& target,
    tr_error& error,
    bool* needs_copy = nullptr);

void remove_leftovers(
    DiskActivityBoard& board,
    tr_torrent_files::MoveLeftovers const& leftovers,
    LocalData::MoveTarget const& target);

[[nodiscard]] tr_error remove_files(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    tr_torrent_remove_func remove_func);

[[nodiscard]] tr_error rename_on_disk(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    std::string_view oldpath,
    std::string_view newname);

time_t sync_partial_suffix_on_disk(StorageDescriptor const& desc, tr_file_index_t file, bool is_complete);

// sync_partial_suffix_on_disk() for a complete file. Returns its mtime,
// or 0 if it isn't on disk.
[[nodiscard]] time_t sync_completed_file_on_disk(StorageDescriptor const& desc, tr_file_index_t file);

// sync_partial_suffix_on_disk() for every file, complete or not as `complete` says.
void sync_partial_suffixes_on_disk(StorageDescriptor const& desc, tr_bitfield const& complete);

void create_empty_files_on_disk(StorageDescriptor const& desc);

[[nodiscard]] std::vector<std::optional<tr_torrent_files::FoundFile>> find_files(
    StorageDescriptor const& desc,
    bool stop_at_first);

} // namespace detail

} // namespace tr
