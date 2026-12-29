// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cerrno>
#include <cstddef> // size_t
#include <cstdint> // uintX_t
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/local-data.h"
#include "libtransmission/local-data-internal.h"

#include "libtransmission/block-data.h"
#include "libtransmission/block-info.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/disk-activity-board.h"
#include "libtransmission/error.h"
#include "libtransmission/file.h"
#include "libtransmission/inout.h"
#include "libtransmission/log.h"
#include "libtransmission/open-files.h"
#include "libtransmission/profile.h"
#include "libtransmission/shared-string.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"

using namespace std::literals;

namespace tr
{

namespace detail
{
namespace
{
// True if `span` is inside the torrent and at most `max_bytes` long.
// `desc` is null when the torrent is gone.
[[nodiscard]] bool is_span_in_torrent(
    StorageDescriptor const* const desc,
    tr_byte_span_t const span,
    uint64_t const max_bytes) noexcept
{
    return desc != nullptr && span.is_valid() && span.size() <= max_bytes && span.end <= desc->block_info.total_size();
}

} // namespace

// A read is at most one block.
[[nodiscard]] bool is_valid_read(StorageDescriptor const* const desc, tr_byte_span_t const span) noexcept
{
    return is_span_in_torrent(desc, span, TrBlockSize);
}

// A verify's span is at most what a worker reads in one go.
[[nodiscard]] bool is_valid_hash_span(StorageDescriptor const* const desc, tr_byte_span_t const span) noexcept
{
    return is_span_in_torrent(desc, span, LocalData::max_hash_span_bytes());
}

// A write's span fits in its buffer.
[[nodiscard]] bool is_valid_write(tr_byte_span_t const span, BlockData const* const data) noexcept
{
    return data != nullptr && span.is_valid() && span.size() <= std::size(*data);
}

// The first `n` bytes of `scratch`, which grows to hold them and never
// shrinks. A read overwrites them, so zeroing them first would
// waste a pass over up to MaxRunBytes.
[[nodiscard]] std::span<uint8_t> scratch_bytes(std::vector<uint8_t>& scratch, size_t const n)
{
    if (std::size(scratch) < n) {
        scratch.resize(n);
    }
    return std::span{ scratch }.first(n);
}

// Adds `span`'s bytes, as they are on the disk, to `sha`, and finishes each
// piece that ends in `span` into `setme_hashes`. See LocalData::hash_span().
[[nodiscard]] tr_error hash_span_from_disk(
    StorageDescriptor const& desc,
    tr_open_files& open_files,
    tr_byte_span_t const span,
    std::vector<uint8_t>& scratch,
    tr_sha1& sha,
    std::vector<tr_sha1_digest_t>& setme_hashes)
{
    auto const buf = scratch_bytes(scratch, static_cast<size_t>(span.size()));
    if (auto error = tr_ioRead(desc, open_files, span.begin, buf, true /*verify*/); error) {
        return error;
    }

    auto const& block_info = desc.block_info;
    for (auto begin = span.begin; begin < span.end;) {
        auto const piece_end = block_info.byte_span_for_piece(block_info.byte_loc(begin).piece).end;
        auto const end = std::min(piece_end, span.end);
        sha.add(buf.subspan(static_cast<size_t>(begin - span.begin), static_cast<size_t>(end - begin)));
        if (end == piece_end) {
            setme_hashes.emplace_back(sha.finish()); // which clears `sha` for the next piece
        }
        begin = end;
    }

    return {};
}

namespace
{
[[nodiscard]] tr_error read_block(
    StorageDescriptor const* const desc,
    tr_open_files& open_files,
    tr_byte_span_t const span,
    BlockData& setme)
{
    if (!is_valid_read(desc, span)) {
        return tr_error::from_errno(EINVAL);
    }

    auto const len = static_cast<size_t>(span.size());
    setme.resize(len);
    return tr_ioRead(*desc, open_files, span.begin, std::span{ std::data(setme), len });
}
} // namespace

// Puts the torrent's files under `target.parent`. Returns what's left to
// clean up at the old location, or nothing with `error` set.
// With `needs_copy`, a move that would have to copy files moves nothing
// and sets that instead of `error`. See tr_torrent_files::move().
[[nodiscard]] std::optional<tr_torrent_files::MoveLeftovers> place_files(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    LocalData::MoveTarget const& target,
    tr_error& error,
    bool* const needs_copy)
{
    auto posting = DiskActivityBoard::Posting{
        board,
        detail::make_disk_op(tr_disk_activity::Op::Kind::Move, desc->name, target.parent)
    };
    auto const on_progress = [&posting](tr_torrent_files::MoveProgress const& progress) {
        posting.update([&progress](tr_disk_activity::Op& op) {
            op.file_name = progress.subpath;
            op.file_index = progress.file_index;
            op.file_count = progress.file_count;
            op.done = progress.bytes_done;
            op.total = progress.bytes_total;
        });
    };

    auto const paths = desc->search_paths();
    auto leftovers = desc->files->move(paths, target.parent, desc->name, &error, needs_copy, on_progress);
    if (!leftovers) {
        if (!error && (needs_copy == nullptr || !*needs_copy)) {
            error.set_from_errno(EIO);
        }
        return {};
    }

    if (target.clear_killed_move) {
        desc->files->add_copies_left_by_killed_move(*leftovers, paths, target.parent);
    }

    return leftovers;
}

// Clears what a move left at the old location, once the new one is saved.
void remove_leftovers(
    DiskActivityBoard& board,
    tr_torrent_files::MoveLeftovers const& leftovers,
    LocalData::MoveTarget const& target)
{
    auto const posting = DiskActivityBoard::Posting{
        board,
        detail::make_disk_op(tr_disk_activity::Op::Kind::Move, leftovers.parent_name, target.parent)
    };
    leftovers.remove();
}

[[nodiscard]] tr_error remove_files(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    tr_torrent_remove_func remove_func)
{
    if (!remove_func) {
        remove_func = tr_sys_path_remove;
    }

    auto posting = DiskActivityBoard::Posting{ board, detail::make_disk_op(tr_disk_activity::Op::Kind::Remove, desc->name) };
    auto const on_progress = [&posting](size_t const n_removed, size_t const n_files) {
        posting.update([n_removed, n_files](tr_disk_activity::Op& op) {
            op.done = n_removed;
            op.total = n_files;
        });
    };

    auto error = tr_error{};
    desc->files->remove(desc->search_paths(), desc->name, remove_func, &error, on_progress);
    return error;
}

// Renames `oldpath`, or its partial file, wherever `desc` looks for files.
// A path that isn't there, or a new name already taken, is not an error.
// A failure undoes the renames before it, since the torrent then keeps the old name.
[[nodiscard]] tr_error rename_on_disk(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    std::string_view const oldpath,
    std::string_view const newname)
{
    auto op = detail::make_disk_op(tr_disk_activity::Op::Kind::Rename, desc->name, newname);
    op.file_name = oldpath;
    auto const posting = DiskActivityBoard::Posting{ board, std::move(op) };

    auto renamed = std::vector<std::pair<std::string, std::string>>{}; // src, tgt
    for (auto const parent : desc->search_paths()) {
        auto src = tr_pathbuf{ parent, '/', oldpath };
        if (!tr_sys_path_exists(src)) {
            src += tr_torrent_files::PartialFileSuffix;
            if (!tr_sys_path_exists(src)) {
                continue;
            }
        }

        auto const dir = tr_sys_path_dirname(src);
        auto const tgt = src.sv().ends_with(tr_torrent_files::PartialFileSuffix) ?
            tr_pathbuf{ dir, '/', newname, tr_torrent_files::PartialFileSuffix } :
            tr_pathbuf{ dir, '/', newname };

        if (tr_sys_path_exists(tgt)) {
            continue;
        }

        if (auto error = tr_error{}; !tr_sys_path_rename(src, tgt, &error)) {
            for (auto const& [from, to] : renamed) {
                if (auto undo_error = tr_error{}; !tr_sys_path_rename(to, from, &undo_error)) {
                    tr_logAddError(
                        fmt::format(
                            "Couldn't move '{path}' back to '{old_path}': {error} ({error_code})",
                            fmt::arg("path", to),
                            fmt::arg("old_path", from),
                            fmt::arg("error", undo_error.message()),
                            fmt::arg("error_code", undo_error.code())),
                        desc->name);
                }
            }
            return error;
        }

        renamed.emplace_back(src.sv(), tgt.sv());
    }

    return {};
}

// Renames `file` on disk to add or strip `.part` so it matches `is_complete`
// and `desc.partial_file_naming`. Returns the file's mtime, which a rename
// keeps, or 0 if the file isn't on disk.
time_t sync_partial_suffix_on_disk(StorageDescriptor const& desc, tr_file_index_t const file, bool const is_complete)
{
    auto const found = desc.find(file);
    if (!found) {
        return {};
    }

    auto const needs_suffix = desc.partial_file_naming && !is_complete;
    if (found->is_partial == needs_suffix) {
        return found->last_modified_at;
    }

    auto const oldpath = found->filename<tr_pathbuf>();
    auto const newpath = tr_pathbuf{ found->base,
                                     '/',
                                     found->subpath,
                                     needs_suffix ? tr_torrent_files::PartialFileSuffix : ""sv };

    if (tr_sys_path_is_same(oldpath, newpath)) {
        return found->last_modified_at;
    }

    if (auto error = tr_error{}; !tr_sys_path_rename(oldpath, newpath, &error)) {
        tr_logAddError(
            fmt::format(
                "Couldn't move '{old_path}' to '{path}': {error} ({error_code})",
                fmt::arg("old_path", oldpath),
                fmt::arg("path", newpath),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())),
            desc.name);
    }

    return found->last_modified_at;
}

time_t sync_completed_file_on_disk(StorageDescriptor const& desc, tr_file_index_t const file)
{
    return file < desc.files->file_count() ? sync_partial_suffix_on_disk(desc, file, true) : time_t{};
}

void sync_partial_suffixes_on_disk(StorageDescriptor const& desc, tr_bitfield const& complete)
{
    for (tr_file_index_t file = 0, n_files = desc.files->file_count(); file < n_files; ++file) {
        sync_partial_suffix_on_disk(desc, file, complete.test(file));
    }
}

// Creates each wanted zero-length file that isn't on disk under the current dir.
void create_empty_files_on_disk(StorageDescriptor const& desc)
{
    if (std::empty(desc.current_dir)) {
        return;
    }

    for (tr_file_index_t file = 0, n_files = desc.files->file_count(); file < n_files; ++file) {
        if (desc.files->file_size(file) != 0U || !desc.files_wanted.test(file) || desc.find(file)) {
            continue;
        }

        auto const filename = tr_pathbuf{ desc.current_dir.sv(), '/', desc.files->path(file) };
        tr_sys_dir_create(tr_sys_path_dirname(filename), TR_SYS_DIR_CREATE_PARENTS, 0777);
        if (auto const fd = tr_sys_file_open(filename, TR_SYS_FILE_WRITE | TR_SYS_FILE_CREATE | TR_SYS_FILE_SEQUENTIAL, 0666);
            fd != TR_BAD_SYS_FILE) {
            tr_sys_file_close(fd);
        }
    }
}

// See LocalData::find_files().
std::vector<std::optional<tr_torrent_files::FoundFile>> find_files(StorageDescriptor const& desc, bool const stop_at_first)
{
    auto found = std::vector<std::optional<tr_torrent_files::FoundFile>>{};
    auto const n_files = desc.files->file_count();
    found.reserve(n_files);
    for (tr_file_index_t file = 0; file < n_files; ++file) {
        found.emplace_back(desc.find(file));
        if (stop_at_first && found.back()) {
            break;
        }
    }
    return found;
}

} // namespace detail

LocalData::LocalData(tr_open_files& open_files, DescriptorProvider provider)
    : board_{ std::make_unique<DiskActivityBoard>() }
    , open_files_{ open_files }
    , provider_{ std::move(provider) }
{
}

LocalData::~LocalData() = default;

void LocalData::start_workers(size_t worker_count, Marshal marshal)
{
    TR_ASSERT(!threaded_);

    if (worker_count == 0U) {
        return;
    }

    // The setting is an arbitrary number from a config file. More
    // workers than this can't help any disk, and an absurd value
    // would exhaust threads or fds.
    static auto constexpr MaxWorkerCount = size_t{ 64U };
    worker_count = std::min(worker_count, MaxWorkerCount);

    threaded_ = detail::ThreadedLocalData::create(
        open_files_,
        *board_,
        provider_,
        std::move(marshal),
        worker_count,
        retained_bytes(),
        write_hold_);
}

void LocalData::read(tr_torrent_id_t const id, tr_byte_span_t const byte_span, OnRead on_read)
{
    TR_ASSERT(on_read);

    if (threaded_) {
        threaded_->read(id, byte_span, std::move(on_read));
        return;
    }

    auto data = BlockData{};
    auto const error = detail::read_block(provider_(id).get(), open_files_, byte_span, data);
    auto const bytes = error ? std::span<uint8_t const>{} : std::span<uint8_t const>{ data.data(), data.size() };

    std::move(on_read)(id, byte_span, error, bytes);
}

void LocalData::test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, OnTest on_test)
{
    TR_ASSERT(on_test);

    if (threaded_) {
        threaded_->test_piece(id, piece, std::move(on_test));
        return;
    }

    auto hash = tr_sha1_digest_t{};
    auto const desc = provider_(id);
    auto const error = desc ? tr_ioRecalculateHash(*desc, open_files_, piece, hash, scratch_) : tr_error::from_errno(EINVAL);

    std::move(on_test)(id, piece, error, !error ? std::optional<tr_sha1_digest_t>{ hash } : std::nullopt);
}

void LocalData::hash_span(
    tr_torrent_id_t const id,
    tr_byte_span_t const span,
    std::unique_ptr<tr_sha1> sha,
    OnHashSpan on_hashed)
{
    TR_ASSERT(sha != nullptr);
    TR_ASSERT(on_hashed);

    if (threaded_) {
        threaded_->hash_span(id, span, std::move(sha), std::move(on_hashed));
        return;
    }

    TR_PROFILE_SCOPE("storage.hash_span");
    auto hashes = std::vector<tr_sha1_digest_t>{};
    auto const desc = provider_(id);
    auto const error = detail::is_valid_hash_span(desc.get(), span) ?
        detail::hash_span_from_disk(*desc, open_files_, span, scratch_, *sha, hashes) :
        tr_error::from_errno(EINVAL);
    std::move(on_hashed)(id, span, error, std::move(hashes), std::move(sha));
}

void LocalData::write(
    tr_torrent_id_t const id,
    tr_byte_span_t const byte_span,
    std::unique_ptr<BlockData> data,
    OnWrite on_write) // NOLINT(performance-unnecessary-value-param)
{
    TR_ASSERT(on_write);

    if (threaded_) {
        threaded_->write(id, byte_span, std::move(data), std::move(on_write));
        return;
    }

    auto error = tr_error{};
    if (!detail::is_valid_write(byte_span, data.get())) {
        error = tr_error::from_errno(EINVAL);
    } else if (byte_span.size() == 0U) {
        error = {};
    } else if (auto const desc = provider_(id); desc) {
        error = tr_ioWrite(
            *desc,
            open_files_,
            byte_span.begin,
            std::span{ std::data(*data), static_cast<size_t>(byte_span.size()) });
    } else {
        error = tr_error::from_errno(EINVAL);
    }

    std::move(on_write)(id, byte_span, error);
}

void LocalData::close_torrent(
    tr_torrent_id_t const tor_id,
    OnClose on_close, // NOLINT(performance-unnecessary-value-param)
    std::optional<tr_bitfield> sync_complete) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->close_torrent(tor_id, std::move(on_close), std::move(sync_complete));
        return;
    }

    open_files_.close_torrent(tor_id);
    if (sync_complete) {
        if (auto const desc = provider_(tor_id); desc) {
            detail::sync_partial_suffixes_on_disk(*desc, *sync_complete);
        }
    }
    if (on_close) {
        on_close(tor_id);
    }
}

void LocalData::close_file(
    tr_torrent_id_t const tor_id,
    tr_file_index_t const file_num,
    OnClose on_close) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->close_file(tor_id, file_num, std::move(on_close));
        return;
    }

    open_files_.close_file(tor_id, file_num);
    if (on_close) {
        on_close(tor_id);
    }
}

void LocalData::close_completed_file(
    tr_torrent_id_t const tor_id,
    tr_file_index_t const file_num,
    OnCompletedFileClosed on_closed) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->close_completed_file(tor_id, file_num, std::move(on_closed));
        return;
    }

    open_files_.close_file(tor_id, file_num);
    auto const desc = provider_(tor_id);
    on_closed(tor_id, desc ? detail::sync_completed_file_on_disk(*desc, file_num) : time_t{});
}

void LocalData::create_empty_files(tr_torrent_id_t const id)
{
    if (threaded_) {
        threaded_->create_empty_files(id);
        return;
    }

    if (auto const desc = provider_(id); desc) {
        detail::create_empty_files_on_disk(*desc);
    }
}

void LocalData::find_files(
    tr_torrent_id_t const id,
    bool const stop_at_first,
    OnFound on_found) // NOLINT(performance-unnecessary-value-param)
{
    TR_ASSERT(on_found);

    if (threaded_) {
        threaded_->find_files(id, stop_at_first, std::move(on_found));
        return;
    }

    if (auto const desc = provider_(id); desc) {
        on_found(id, detail::find_files(*desc, stop_at_first));
    } else {
        on_found(id, {});
    }
}

void LocalData::read_piece_hashes(
    tr_torrent_id_t const id,
    std::string torrent_file, // NOLINT(performance-unnecessary-value-param)
    tr_sha1_digest_t const& info_hash,
    tr_piece_index_t const piece_count,
    OnPieceHashes on_read) // NOLINT(performance-unnecessary-value-param)
{
    TR_ASSERT(on_read);

    if (threaded_) {
        threaded_->read_piece_hashes(id, std::move(torrent_file), info_hash, piece_count, std::move(on_read));
        return;
    }

    auto error = tr_error{};
    auto hashes = tr_torrent_metainfo::read_piece_hashes(torrent_file, info_hash, piece_count, &error);
    on_read(id, error, std::move(hashes));
}

void LocalData::move(tr_torrent_id_t const id, MoveRequest request) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->move(id, std::move(request));
        return;
    }

    // See ThreadedImpl::submit_disk_work().
    open_files_.close_torrent(id);

    auto const target = request.parent();
    auto error = tr_error{};
    if (!std::empty(target.parent)) {
        if (auto const desc = provider_(id); !desc) {
            error = tr_error::from_errno(EINVAL);
        } else if (auto const leftovers = detail::place_files(*board_, desc, target, error); leftovers) {
            if (request.on_placed) {
                request.on_placed(id, target.parent);
            }
            detail::remove_leftovers(*board_, *leftovers, target);
        }
    }

    if (request.on_done) {
        request.on_done(id, target.parent, error);
    }
}

void LocalData::remove(
    tr_torrent_id_t const id,
    tr_torrent_remove_func remove_func,
    OnRemove on_remove) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->remove(id, std::move(remove_func), std::move(on_remove));
        return;
    }

    open_files_.close_torrent(id);
    auto const desc = provider_(id);
    auto const error = desc ? detail::remove_files(*board_, desc, std::move(remove_func)) : tr_error::from_errno(EINVAL);
    if (on_remove) {
        on_remove(id, error);
    }
}

void LocalData::rename(tr_torrent_id_t const id, RenameRequest request) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->rename(id, std::move(request));
        return;
    }

    auto error = request.check();
    if (!error) {
        open_files_.close_torrent(id);
        auto const desc = provider_(id);
        error = desc ? detail::rename_on_disk(*board_, desc, request.oldpath, request.newname) : tr_error::from_errno(EINVAL);
    }
    request.on_done(id, error);
}

void LocalData::begin_shutdown()
{
    if (threaded_) {
        threaded_->begin_shutdown();
    }
}

bool LocalData::try_finish_shutdown()
{
    if (threaded_ && !threaded_->is_quiet()) {
        return false;
    }

    // The threads have nothing left to do, so stopping them doesn't wait.
    threaded_.reset();
    return true;
}

bool LocalData::admin_op_pending(tr_torrent_id_t const id) const
{
    return threaded_ && threaded_->admin_op_pending(id);
}

uint64_t LocalData::enqueued_write_bytes() const noexcept
{
    return board_->queued_write_bytes.load(std::memory_order_relaxed);
}

void LocalData::release_memory_sometimes()
{
    static auto constexpr IntervalSeconds = size_t{ 10U };
    // Fewer blocks than this can't leave enough behind to be worth it.
    static auto constexpr MinBlocks = uint64_t{ 8U * 1024U * 1024U / TrBlockSize };

    if (!threaded_ || ++seconds_ < IntervalSeconds) {
        return;
    }
    seconds_ = 0U;

    if (auto const written = stats().blocks_written; written - written_at_release_ >= MinBlocks) {
        written_at_release_ = written;
        threaded_->release_unused_memory();
    }
}

bool LocalData::has_unheld_writes() const
{
    return threaded_ && threaded_->has_unheld_writes();
}

bool LocalData::has_held_writes() const
{
    return threaded_ && threaded_->has_held_writes();
}

LocalData::Stats LocalData::stats() const noexcept
{
    return threaded_ ? threaded_->stats() : Stats{};
}

tr_disk_activity LocalData::activity() const
{
    auto activity = tr_disk_activity{};
    activity.in_flight = board_->snapshot();
    activity.queued_write_bytes = board_->queued_write_bytes.load(std::memory_order_relaxed);
    activity.queued_admin_count = board_->queued_admin_count.load(std::memory_order_relaxed);
    return activity;
}

void LocalData::set_retained_bytes(uint64_t const bytes)
{
    retained_bytes_ = static_cast<size_t>(std::min<uint64_t>(bytes, MaxRetainedBytes));
    if (threaded_) {
        threaded_->set_retained_bytes(retained_bytes_);
    }
}

void LocalData::set_write_hold(WriteHold const hold)
{
    write_hold_ = hold;
    if (threaded_) {
        threaded_->set_write_hold(hold);
    }
}

void LocalData::end_write_hold()
{
    if (threaded_) {
        threaded_->end_write_hold();
    }
}

struct detail::LocalDataTestAccess {
    static void start_threadless(
        LocalData& local_data,
        size_t const worker_count,
        uint32_t const seed,
        LocalData::Marshal marshal,
        TimerMaker* const timers)
    {
        TR_ASSERT(!local_data.threaded_);
        TR_ASSERT(worker_count != 0U);

        local_data.threaded_ = detail::ThreadedLocalData::create(
            local_data.open_files_,
            *local_data.board_,
            local_data.provider_,
            std::move(marshal),
            worker_count,
            local_data.retained_bytes(),
            local_data.write_hold_,
            seed,
            timers);
    }

    static void set_workers_paused(LocalData& local_data, bool const paused, bool const lanes_too)
    {
        if (local_data.threaded_) {
            local_data.threaded_->set_paused(paused, lanes_too);
        }
    }

    [[nodiscard]] static detail::ThreadedLocalData* threaded(LocalData& local_data) noexcept
    {
        return local_data.threaded_.get();
    }
};

void detail::start_threadless(
    LocalData& local_data,
    size_t const worker_count,
    uint32_t const seed,
    LocalData::Marshal marshal,
    TimerMaker* const timers)
{
    LocalDataTestAccess::start_threadless(local_data, worker_count, seed, std::move(marshal), timers);
}

bool detail::step(LocalData& local_data, DiskThread const which)
{
    auto* const threaded = LocalDataTestAccess::threaded(local_data);
    return threaded != nullptr && threaded->step(which);
}

void detail::deliver(LocalData& local_data)
{
    if (auto* const threaded = LocalDataTestAccess::threaded(local_data); threaded != nullptr) {
        threaded->deliver();
    }
}

void detail::set_workers_paused(LocalData& local_data, bool const paused, bool const lanes_too)
{
    LocalDataTestAccess::set_workers_paused(local_data, paused, lanes_too);
}

} // namespace tr
