// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t
#include <cstdint> // uintX_t
#include <cstdio> // stderr
#include <cstdlib> // std::abort
#include <deque>
#include <functional>
#include <iterator> // std::prev
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/local-data.h"

#include "libtransmission/block-info.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/error.h"
#include "libtransmission/inout.h"
#include "libtransmission/log.h"
#include "libtransmission/open-files.h"
#include "libtransmission/profile.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/torrent.h"
#include "libtransmission/torrents.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

namespace tr
{

// The disk ops in progress, for tr_disk_activity. Any thread may post
// an op or read them all.
class DiskActivityBoard
{
public:
    using Op = tr_disk_activity::Op;

    // Shows an op on the board while it's in scope. The op is named after
    // `desc`'s torrent when the board is read, so that a write, which runs
    // all session long, posts without allocating.
    class Posting
    {
    public:
        Posting(DiskActivityBoard& board, std::shared_ptr<StorageDescriptor const> desc, Op op)
            : board_{ board }
            , desc_{ std::move(desc) }
            , op_{ std::move(op) }
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            board_.postings_.emplace_back(this);
        }

        Posting(Posting const&) = delete;
        Posting(Posting&&) = delete;
        Posting& operator=(Posting const&) = delete;
        Posting& operator=(Posting&&) = delete;

        ~Posting()
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            std::erase(board_.postings_, this);
        }

        template<typename Fn>
        void update(Fn const& fn)
        {
            auto const lock = std::scoped_lock{ board_.mutex_ };
            fn(op_);
        }

    private:
        friend class DiskActivityBoard;

        DiskActivityBoard& board_;
        std::shared_ptr<StorageDescriptor const> const desc_;
        Op op_;
    };

    // The write one disk worker is doing. Writes run all session long,
    // so each worker shows its own here: a write locks no mutex that
    // another worker takes.
    class WriteSlot
    {
    public:
        // Shows the write while it's in scope. `desc` must outlive it.
        class Showing
        {
        public:
            Showing(WriteSlot& slot, StorageDescriptor const& desc, uint64_t const n_bytes)
                : slot_{ slot }
            {
                auto const lock = std::scoped_lock{ slot_.mutex_ };
                slot_.desc_ = &desc;
                slot_.n_bytes_ = n_bytes;
            }

            Showing(Showing const&) = delete;
            Showing(Showing&&) = delete;
            Showing& operator=(Showing const&) = delete;
            Showing& operator=(Showing&&) = delete;

            ~Showing()
            {
                auto const lock = std::scoped_lock{ slot_.mutex_ };
                slot_.desc_ = nullptr;
            }

        private:
            WriteSlot& slot_;
        };

    private:
        friend class DiskActivityBoard;

        mutable std::mutex mutex_;
        StorageDescriptor const* desc_ = nullptr;
        uint64_t n_bytes_ = 0U;
    };

    // A slot for one disk worker. It lasts as long as the board.
    [[nodiscard]] WriteSlot& add_write_slot()
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return *write_slots_.emplace_back(std::make_unique<WriteSlot>());
    }

    [[nodiscard]] std::vector<Op> snapshot() const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        auto ops = std::vector<Op>{};
        ops.reserve(std::size(postings_) + std::size(write_slots_));
        for (auto const* const posting : postings_) {
            auto& op = ops.emplace_back(posting->op_);
            if (posting->desc_) {
                op.torrent_name = posting->desc_->name;
            }
        }
        for (auto const& slot : write_slots_) {
            auto const slot_lock = std::scoped_lock{ slot->mutex_ };
            if (slot->desc_ != nullptr) {
                auto& op = ops.emplace_back();
                op.kind = Op::Kind::Write;
                op.torrent_name = slot->desc_->name;
                op.total = slot->n_bytes_;
            }
        }
        return ops;
    }

    std::atomic<uint64_t> queued_write_bytes = 0U;
    std::atomic<size_t> queued_admin_count = 0U;

private:
    mutable std::mutex mutex_;
    std::vector<Posting const*> postings_;
    std::vector<std::unique_ptr<WriteSlot>> write_slots_;
};

namespace
{
using DiskOpKind = tr_disk_activity::Op::Kind;

[[nodiscard]] tr_disk_activity::Op make_op(DiskOpKind const kind, std::string_view const destination = {})
{
    auto op = tr_disk_activity::Op{};
    op.kind = kind;
    op.destination = destination;
    return op;
}

// True if `span` is inside the torrent and at most `max_bytes` long.
// `desc` is null when the torrent is gone.
[[nodiscard]] bool is_span_in_torrent(
    StorageDescriptor const* const desc,
    tr_byte_span_t const span,
    uint64_t const max_bytes) noexcept
{
    return desc != nullptr && span.is_valid() && span.size() <= max_bytes && span.end <= desc->block_info.total_size();
}

// A read is at most one block.
[[nodiscard]] bool is_valid_read(StorageDescriptor const* const desc, tr_byte_span_t const span) noexcept
{
    return is_span_in_torrent(desc, span, TrBlockSize);
}

// A verify's span is short enough for the session thread to hash.
[[nodiscard]] bool is_valid_hash_span(StorageDescriptor const* const desc, tr_byte_span_t const span) noexcept
{
    return is_span_in_torrent(desc, span, LocalData::max_hash_span_bytes());
}

// The first `n` bytes of `scratch`, which grows to hold them and never
// shrinks. A read overwrites them, so zeroing them first would
// waste a pass over up to MaxReadRunBytes.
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

[[nodiscard]] tr_error read_block(
    StorageDescriptor const* const desc,
    tr_open_files& open_files,
    tr_byte_span_t const span,
    LocalData::BlockData& setme)
{
    if (!is_valid_read(desc, span)) {
        return tr_error::from_errno(EINVAL);
    }

    auto const len = static_cast<size_t>(span.size());
    setme.resize(len);
    return tr_ioRead(*desc, open_files, span.begin, std::span{ std::data(setme), len });
}

// Puts the torrent's files under `target.parent`. Returns what's left to
// clean up at the old location, or nothing with `error` set.
// With `needs_copy`, a move that would have to copy files moves nothing
// and sets that instead of `error`. See tr_torrent_files::move().
[[nodiscard]] std::optional<tr_torrent_files::MoveLeftovers> place_files(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    LocalData::MoveTarget const& target,
    tr_error& error,
    bool* const needs_copy = nullptr)
{
    auto posting = DiskActivityBoard::Posting{ board, desc, make_op(DiskOpKind::Move, target.parent) };
    auto const on_progress = [&posting](tr_torrent_files::MoveProgress const& progress) {
        posting.update([&progress](tr_disk_activity::Op& op) {
            op.file_name = progress.subpath;
            op.file_index = progress.file_index;
            op.file_count = progress.file_count;
            op.done = progress.bytes_done;
            op.total = progress.bytes_total;
        });
    };

    auto const paths = search_paths(desc->download_dir, desc->incomplete_dir);
    auto leftovers = desc->files.move(paths, target.parent, desc->name, &error, needs_copy, on_progress);
    if (!leftovers) {
        if (!error && (needs_copy == nullptr || !*needs_copy)) {
            error.set_from_errno(EIO);
        }
        return {};
    }

    if (target.clear_killed_move) {
        desc->files.add_copies_left_by_killed_move(*leftovers, paths, target.parent);
    }

    return leftovers;
}

// Clears what a move left at the old location, once the new one is saved.
void remove_leftovers(
    DiskActivityBoard& board,
    tr_torrent_files::MoveLeftovers const& leftovers,
    LocalData::MoveTarget const& target)
{
    auto op = make_op(DiskOpKind::Move, target.parent);
    op.torrent_name = leftovers.parent_name;
    auto const posting = DiskActivityBoard::Posting{ board, {}, std::move(op) };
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

    auto posting = DiskActivityBoard::Posting{ board, desc, make_op(DiskOpKind::Remove) };
    auto const on_progress = [&posting](size_t const n_removed, size_t const n_files) {
        posting.update([n_removed, n_files](tr_disk_activity::Op& op) {
            op.done = n_removed;
            op.total = n_files;
        });
    };

    auto error = tr_error{};
    desc->files.remove(search_paths(desc->download_dir, desc->incomplete_dir), desc->name, remove_func, &error, on_progress);
    return error;
}

// Renames `oldpath`, or its partial file, wherever `desc` looks for files.
// A path that isn't there, or a new name already taken, is not an error.
[[nodiscard]] tr_error rename_on_disk(
    DiskActivityBoard& board,
    std::shared_ptr<StorageDescriptor const> const& desc,
    std::string_view const oldpath,
    std::string_view const newname)
{
    auto op = make_op(DiskOpKind::Rename, newname);
    op.file_name = oldpath;
    auto const posting = DiskActivityBoard::Posting{ board, desc, std::move(op) };

    for (auto const parent : search_paths(desc->download_dir, desc->incomplete_dir)) {
        auto src = tr_pathbuf{ parent, '/', oldpath };
        if (!tr_sys_path_exists(src)) {
            src += tr_torrent_files::PartialFileSuffix;
        }

        if (!tr_sys_path_exists(src)) {
            continue;
        }

        auto const dir = tr_sys_path_dirname(src);
        auto const tgt = src.sv().ends_with(tr_torrent_files::PartialFileSuffix) ?
            tr_pathbuf{ dir, '/', newname, tr_torrent_files::PartialFileSuffix } :
            tr_pathbuf{ dir, '/', newname };

        auto error = tr_error{};
        if (!tr_sys_path_exists(tgt)) {
            tr_sys_path_rename(src, tgt, &error);
        }
        return error;
    }

    return {};
}

class DefaultBackend final : public LocalData::Backend
{
public:
    DefaultBackend(tr_torrents const& torrents, tr_open_files& open_files, DiskActivityBoard& board)
        : open_files_{ open_files }
        , torrents_{ torrents }
        , board_{ board }
    {
    }

    [[nodiscard]] tr_error read(tr_torrent_id_t const id, tr_byte_span_t const byte_span, LocalData::BlockData& setme) override
    {
        auto const* const tor = torrents_.get(id);
        auto const desc = tor != nullptr ? tor->storage_descriptor() : nullptr;
        return read_block(desc.get(), open_files_, byte_span, setme);
    }

    [[nodiscard]] tr_error test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, tr_sha1_digest_t& setme_hash)
        override
    {
        auto const* const tor = torrents_.get(id);
        if (tor == nullptr) {
            return tr_error::from_errno(EINVAL);
        }

        return tr_ioRecalculateHash(*tor->storage_descriptor(), open_files_, piece, setme_hash);
    }

    [[nodiscard]] tr_error write(tr_torrent_id_t const id, tr_byte_span_t const byte_span, LocalData::BlockData const& data)
        override
    {
        if (!byte_span.is_valid()) {
            return tr_error::from_errno(EINVAL);
        }

        auto const len = byte_span.size();
        if (len > std::size(data)) {
            return tr_error::from_errno(EINVAL);
        }
        auto const span_size = static_cast<size_t>(len);

        auto const* const tor = torrents_.get(id);
        if (tor == nullptr) {
            return tr_error::from_errno(EINVAL);
        }

        return tr_ioWrite(*tor->storage_descriptor(), open_files_, byte_span.begin, std::span{ std::data(data), span_size });
    }

    [[nodiscard]] tr_error hash_span(
        tr_torrent_id_t const id,
        tr_byte_span_t const span,
        tr_sha1& sha,
        std::vector<tr_sha1_digest_t>& setme_hashes) override
    {
        TR_PROFILE_SCOPE("storage.hash_span");
        auto const* const tor = torrents_.get(id);
        auto const desc = tor != nullptr ? tor->storage_descriptor() : nullptr;
        if (!is_valid_hash_span(desc.get(), span)) {
            return tr_error::from_errno(EINVAL);
        }

        return hash_span_from_disk(*desc, open_files_, span, scratch_, sha, setme_hashes);
    }

    [[nodiscard]] tr_error move(
        tr_torrent_id_t const id,
        LocalData::MoveTarget const& target,
        std::function<void()> const& on_placed) override
    {
        auto const* const tor = torrents_.get(id);
        if (tor == nullptr) {
            return tr_error::from_errno(EINVAL);
        }

        auto error = tr_error{};
        auto const leftovers = place_files(board_, tor->storage_descriptor(), target, error);
        if (!leftovers) {
            return error;
        }

        on_placed();
        remove_leftovers(board_, *leftovers, target);
        return {};
    }

    [[nodiscard]] tr_error remove(tr_torrent_id_t const id, tr_torrent_remove_func remove_func) override
    {
        auto const* const tor = torrents_.get(id);
        return tor != nullptr ? remove_files(board_, tor->storage_descriptor(), std::move(remove_func)) :
                                tr_error::from_errno(EINVAL);
    }

    [[nodiscard]] tr_error rename(tr_torrent_id_t const id, std::string_view const oldpath, std::string_view const newname)
        override
    {
        auto const* const tor = torrents_.get(id);
        return tor != nullptr ? rename_on_disk(board_, tor->storage_descriptor(), oldpath, newname) :
                                tr_error::from_errno(EINVAL);
    }

    void close_all() override
    {
        open_files_.close_all();
    }

    void close_torrent(tr_torrent_id_t const tor_id) override
    {
        open_files_.close_torrent(tor_id);
    }

    void close_file(tr_torrent_id_t const tor_id, tr_file_index_t const file_num) override
    {
        open_files_.close_file(tor_id, file_num);
    }

private:
    tr_open_files& open_files_;
    tr_torrents const& torrents_;
    std::vector<uint8_t> scratch_;
    DiskActivityBoard& board_;
};

/**
 * Block buffers kept after their writes finish, so that a piece can be
 * hashed from memory instead of being read back from disk.
 *
 * Entries are per piece. Once the entries exceed the cap, the piece
 * written to least recently is dropped first. A hash takes its piece's
 * entry and can use it only if every block is still here; a block that
 * was dropped means the hash reads the piece from disk instead.
 *
 * Thread-safe.
 */
class RetainedBlocks
{
public:
    using Block = std::shared_ptr<LocalData::BlockData const>;

    explicit RetainedBlocks(size_t const max_bytes)
        : max_bytes_{ max_bytes }
    {
    }

    void stash(tr_torrent_id_t const id, tr_block_info const& block_info, tr_block_index_t const block, Block const& data)
    {
        auto const first_piece = block_info.block_loc(block).piece;
        auto const last_piece = block_info.block_last_loc(block).piece;
        auto const n_bytes = std::size(*data);

        auto const lock = std::scoped_lock{ mutex_ };

        // A block that straddles two pieces belongs to both entries.
        for (auto piece = first_piece; piece <= last_piece; ++piece) {
            // An entry pays off only once the whole piece is here. One
            // that can never fit would only evict entries that can.
            if (block_info.piece_size(piece) > max_bytes_) {
                continue;
            }

            auto const key = Key{ .tor_id = id, .piece = piece };
            auto& entry = entries_[key];
            if (std::empty(entry.blocks)) {
                auto const [begin_block, end_block] = block_info.block_span_for_piece(piece);
                entry.first_block = begin_block;
                entry.blocks.resize(end_block - begin_block);
                entry.lru = lru_.insert(std::end(lru_), key);
            } else {
                lru_.splice(std::end(lru_), lru_, entry.lru);
            }

            auto& slot = entry.blocks[block - entry.first_block];
            if (!slot) {
                ++entry.n_have;
                entry.bytes += n_bytes;
                bytes_ += n_bytes;
            }
            slot = data;
        }

        trim();
    }

    void set_capacity(size_t const max_bytes)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        max_bytes_ = max_bytes;
        trim();
    }

    // Takes the piece's blocks. Empty unless every one of them is here.
    [[nodiscard]] std::vector<Block> take(tr_torrent_id_t const id, tr_piece_index_t const piece)
    {
        auto const lock = std::scoped_lock{ mutex_ };

        auto const it = entries_.find(Key{ .tor_id = id, .piece = piece });
        if (it == std::end(entries_)) {
            return {};
        }

        auto blocks = std::vector<Block>{};
        if (auto& entry = it->second; entry.n_have == std::size(entry.blocks)) {
            blocks = std::move(entry.blocks);
        }

        erase(it);
        return blocks;
    }

    void forget(tr_torrent_id_t const id)
    {
        auto const lock = std::scoped_lock{ mutex_ };

        auto it = entries_.lower_bound(Key{ .tor_id = id, .piece = 0U });
        while (it != std::end(entries_) && it->first.tor_id == id) {
            it = erase(it);
        }
    }

private:
    struct Key {
        tr_torrent_id_t tor_id;
        tr_piece_index_t piece;

        [[nodiscard]] auto operator<=>(Key const&) const noexcept = default;
    };

    struct Entry {
        std::vector<Block> blocks;
        tr_block_index_t first_block = 0U;
        size_t n_have = 0U;
        size_t bytes = 0U;
        std::list<Key>::iterator lru;
    };

    using Entries = std::map<Key, Entry>;

    void trim()
    {
        while (bytes_ > max_bytes_ && !std::empty(lru_)) {
            erase(entries_.find(lru_.front()));
        }
    }

    Entries::iterator erase(Entries::iterator const& it)
    {
        bytes_ -= it->second.bytes;
        lru_.erase(it->second.lru);
        return entries_.erase(it);
    }

    std::mutex mutex_;
    Entries entries_;
    std::list<Key> lru_;
    size_t bytes_ = 0U;
    size_t max_bytes_;
};

} // namespace

/**
 * The threaded backend.
 *
 * Threading model:
 *
 * - Every public method runs on the session thread. Only the session
 *   thread touches the gate state (`gates_`), so it needs no lock.
 * - The pending ops and the finished completions are the two
 *   structures shared with the workers, each behind its own mutex.
 *   Workers pull pending ops, run them, and post completion closures
 *   to `done_`. The session thread delivers those from pump_done().
 * - `retained_` is shared too and locks itself.
 * - Tests can start the backend with no threads. The session thread
 *   then does the workers' and the lanes' work too, a step at a time,
 *   through the same queues and locks. See `Threadless`.
 *
 * The admission gate implements rule 3 of the ordering contract in
 * local-data.h. Data ops on a torrent are admitted freely and run
 * concurrently. An admin op waits in the torrent's queue until every
 * admitted op's completion has been delivered, and then runs
 * exclusively. A close takes its files out of the pool on the session
 * thread and is done; the files themselves are closed on an admin lane.
 * A move, rename, or remove does its disk work on an admin lane and its
 * callbacks on the session thread. Ops enqueued behind it wait in the
 * queue until it finishes. This gate is what makes move, rename, remove, and close
 * safe against in-flight reads and writes. A file close is a barrier on
 * its file alone: it waits only for the ops that touch the file, and
 * holds back only those.
 *
 * Reads: once admitted, a read first tries the page cache from the
 * session thread, through files already open, without waiting for the
 * disk. A hit completes before the enqueue call returns. A miss is
 * staged, and the staged reads go to the workers together once the
 * session thread finishes its current event, so that the requests one
 * pass issued can be merged before any worker takes one.
 *
 * Scheduling: pending reads and pending writes are each indexed by
 * (torrent, offset). The workers drain a snapshot of the index in key
 * order, one sweep of an elevator, and take the next snapshot when that
 * one is empty. An op that arrives during a sweep waits for the next
 * one, so a requester that keeps asking for the bytes just ahead of the
 * workers can't hold them there, and no op waits more than two sweeps.
 * One exception: once no write left in a sweep can be taken, because
 * other workers are writing its files, writes to the other files join it.
 * A worker takes the sweep's first op along with the ops that continue
 * it and does the whole run with one call. That turns the swarm's
 * scattered block requests into sequential disk IO: reads of up to
 * MaxReadRunBytes, and writes of up to MaxWriteRunBytes.
 * A worker takes a piece hash, a run of reads, and a run of writes in
 * turn, skipping the kinds that have nothing waiting, so that a flood
 * of one kind can't starve the others. A hash can read a whole piece
 * from the disk, which is why it gets no more than its turn. A span of
 * a verify goes when none of those waits, or after a few turns of them.
 *
 * Blocks that trickle in one at a time would each cost a write call and
 * a worker wakeup, so workers hold pending writes until enough have
 * gathered or the oldest has waited for `hold_time_`, and only then
 * take them as the next write sweep. Fast traffic fills the hold
 * quickly, and slow traffic has few blocks to delay.
 *
 * One worker at a time writes a given file. Buffered writes to one file
 * serialize on its inode lock in the kernel, so a second writer adds no
 * throughput and burns CPU spinning on that lock. It takes other work.
 *
 * A written block's buffer is kept in `retained_` so that the piece
 * hash can consume it instead of reading the piece back from disk.
 */
class LocalData::Threaded final : public std::enable_shared_from_this<LocalData::Threaded>
{
public:
    // Settings the owner made before the workers started. Unset ones
    // keep their defaults.
    struct WriteSettings {
        std::optional<uint64_t> budget;
        std::optional<uint64_t> hold_bytes;
        std::optional<std::chrono::milliseconds> hold_time;
    };

    Threaded(
        tr_open_files& open_files,
        DiskActivityBoard& board,
        DescriptorProvider provider,
        Marshal marshal,
        size_t const n_workers,
        size_t const retained_bytes,
        WriteSettings const& write_settings,
        std::optional<uint32_t> const threadless_seed = {})
        : open_files_{ open_files }
        , board_{ board }
        , provider_{ std::move(provider) }
        , marshal_{ std::move(marshal) }
        , hold_time_{ write_settings.hold_time.value_or(DefaultHoldTime) }
        , hold_bytes_{ write_settings.hold_bytes.value_or(DefaultHoldBytes) }
        , write_budget_{ write_settings.budget }
        , retained_{ retained_bytes }
    {
        if (threadless_seed) {
            // The session thread runs one write at a time.
            threadless_.emplace(n_workers, *threadless_seed, board_.add_write_slot());
            return;
        }

        workers_.reserve(n_workers);

        // If a spawn fails partway, join the workers that did start.
        // Letting the exception destroy joinable threads would call
        // std::terminate.
        try {
            for (auto i = size_t{}; i < n_workers; ++i) {
                workers_.emplace_back([this] { worker_main(); });
            }

            workers_.emplace_back([this] { admin_main(long_lane_); });
            workers_.emplace_back([this] { admin_main(short_lane_); });
        } catch (...) {
            stop_workers();
            throw;
        }
    }

    Threaded(Threaded const&) = delete;
    Threaded(Threaded&&) = delete;
    Threaded& operator=(Threaded const&) = delete;
    Threaded& operator=(Threaded&&) = delete;

    // NOLINTNEXTLINE(bugprone-exception-escape): stop_workers() allocates
    ~Threaded()
    {
        stop_workers();
    }

    void read(tr_torrent_id_t const id, tr_byte_span_t const span, OnRead on_read)
    {
        auto op = ReadOp{ .span = span, .on_read = std::move(on_read) };

        // A torrent with nothing in flight has no gate and no barrier to
        // wait for. Skip creating a gate for a read the page cache answers,
        // or for one that cancel_reads() fails.
        if (!gates_.contains(id) || cancel_reads_) {
            admit_read(id, std::move(op));
            return;
        }

        submit(id, std::move(op));
    }

    void test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, OnTest on_test)
    {
        submit(id, TestOp{ .piece = piece, .on_test = std::move(on_test) });
    }

    void hash_span(tr_torrent_id_t const id, tr_byte_span_t const span, std::unique_ptr<tr_sha1> sha, OnHashSpan on_hashed)
    {
        submit(id, HashSpanOp{ .span = span, .sha = std::move(sha), .on_hashed = std::move(on_hashed) });
    }

    void write(tr_torrent_id_t const id, tr_byte_span_t const span, std::unique_ptr<BlockData> data, OnWrite on_write)
    {
        if (!span.is_valid() || data == nullptr || span.size() > std::size(*data)) {
            if (on_write) {
                std::move(on_write)(id, span, tr_error::from_errno(EINVAL));
            }
            return;
        }

        // Nothing to write, which succeeds as it does on the synchronous
        // backend. The gate keys a write by its first byte, so an empty
        // span would collide with the write that starts there.
        if (span.size() == 0U) {
            if (on_write) {
                std::move(on_write)(id, span, tr_error{});
            }
            return;
        }

        board_.queued_write_bytes.fetch_add(span.size(), std::memory_order_relaxed);
        submit(id, WriteOp{ .span = span, .data = std::move(data), .on_write = std::move(on_write) });
    }

    // Enqueue an admin op. `body` runs exclusively on the session
    // thread once the ops in flight have drained: every op on the
    // torrent, or with `file`, every op that touches that file. It
    // must deliver its own completion.
    void barrier(tr_torrent_id_t const id, std::function<void()> body, std::optional<tr_file_index_t> const file = {})
    {
        auto span = std::optional<tr_byte_span_t>{};
        if (file) {
            if (auto const desc = provider_(id); desc && *file < desc->files.file_count()) {
                span = desc->fpm.byte_span_for_file(*file);
            }
        }

        submit(
            id,
            BarrierOp{ .body =
                           [body = std::move(body)] {
                               body();
                               return false;
                           },
                       .span = span });
    }

    // The ops below are barriers on the whole torrent whose disk work runs
    // on an admin lane. They resolve paths through the descriptor, as the
    // data ops do, and touch torrent state only through their callbacks.

    void move(tr_torrent_id_t const id, MoveParent parent, OnMove on_move, OnPlaced on_placed)
    {
        auto body =
            [this, id, parent = std::move(parent), on_move = std::move(on_move), on_placed = std::move(on_placed)] mutable {
                auto target = parent();
                auto desc = provider_(id);
                if (std::empty(target.parent) || !desc) {
                    if (on_move) {
                        on_move(id, target.parent, std::empty(target.parent) ? tr_error{} : tr_error::from_errno(EINVAL));
                    }
                    return false;
                }

                post_disk_work(
                    short_lane_,
                    [this,
                     desc = std::move(desc),
                     job = MoveJob{ .id = id,
                                    .target = std::move(target),
                                    .on_move = std::move(on_move),
                                    .on_placed = std::move(on_placed) }] mutable {
                        exec_place(std::move(desc), std::move(job), false);
                    });
                return true;
            };

        submit_disk_work(id, std::move(body));
    }

    void remove(tr_torrent_id_t const id, tr_torrent_remove_func remove_func, OnRemove on_remove)
    {
        auto body = [this, id, remove_func = std::move(remove_func), on_remove = std::move(on_remove)] mutable {
            auto desc = provider_(id);
            if (!desc) {
                finish_remove(id, tr_error::from_errno(EINVAL), on_remove);
                return false;
            }

            run_on_short_lane(
                id,
                [this, desc = std::move(desc), remove_func = std::move(remove_func)] {
                    return remove_files(board_, desc, remove_func);
                },
                [this, id, on_remove = std::move(on_remove)](tr_error const& error) { finish_remove(id, error, on_remove); });
            return true;
        };

        submit_disk_work(id, std::move(body));
    }

    void rename(tr_torrent_id_t const id, std::string oldpath, std::string newname, RenameCheck check, OnRename on_rename)
    {
        auto body = [this,
                     id,
                     oldpath = std::move(oldpath),
                     newname = std::move(newname),
                     check = std::move(check),
                     on_rename = std::move(on_rename)] mutable {
            auto desc = provider_(id);
            if (auto const rejected = desc ? check() : tr_error::from_errno(EINVAL); rejected) {
                on_rename(id, rejected);
                return false;
            }

            run_on_short_lane(
                id,
                [this, desc = std::move(desc), oldpath = std::move(oldpath), newname = std::move(newname)] {
                    return rename_on_disk(board_, desc, oldpath, newname);
                },
                [id, on_rename = std::move(on_rename)](tr_error const& error) { on_rename(id, error); });
            return true;
        };

        submit_disk_work(id, std::move(body));
    }

    // The two closes below run inside a barrier. They take the files out
    // of the pool, so that the next op opens them afresh, and leave the
    // closing itself to the short lane: close() can wait on the disk.
    // The lane works in order, so the files are closed before any removal,
    // rename, move, or cleanup that is enqueued afterwards gets to run.

    void close_torrent(tr_torrent_id_t const id)
    {
        close_on_short_lane(open_files_.close_torrent(id));
        forget(id);
    }

    void close_file(tr_torrent_id_t const id, tr_file_index_t const file)
    {
        auto files = std::vector<tr_open_files::Handle>{};
        if (auto handle = open_files_.close_file(id, file); handle) {
            files.emplace_back(std::move(handle));
        }
        close_on_short_lane(std::move(files));
    }

    [[nodiscard]] bool admin_op_pending(tr_torrent_id_t const id) const
    {
        auto const it = gates_.find(id);
        if (it == std::end(gates_)) {
            return false;
        }

        auto const& gate = it->second;
        return (gate.running_barrier && !gate.running_barrier->span) || std::ranges::any_of(gate.queue, [](auto const& queued) {
                   auto const* const barrier = std::get_if<BarrierOp>(&queued);
                   return barrier != nullptr && !barrier->span;
               });
    }

    // Drop the buffers kept for a torrent whose files are closed.
    void forget(tr_torrent_id_t const id)
    {
        retained_.forget(id);
    }

    // Block until every op in flight, and every op those completions
    // enqueue, has been delivered. On return the gates are idle.
    void drain_all()
    {
        // A lost callback would hang this forever. Say what is still busy.
        static auto constexpr WarnInterval = std::chrono::seconds{ 10 };
        auto next_warning = std::chrono::steady_clock::now() + WarnInterval;

        // The caller is blocked on these writes, so nothing is gained by holding them.
        // After begin_shutdown() nothing is held either, so return to what was set.
        auto const was_draining = [this] {
            auto const lock = std::scoped_lock{ work_mutex_ };
            return draining_;
        }();
        set_draining(true);

        for (;;) {
            // The marshaled flush can't run while this blocks the session
            // thread, and the completions just delivered may have staged
            // reads of their own.
            pump_done();
            flush_reads();

            if (idle()) {
                set_draining(was_draining);
                return;
            }

            if (threadless_) {
                // No thread will finish anything, so do the work here.
                if (!step(detail::DiskThread::Any)) {
                    // Nothing is left to run or deliver, so an op was lost.
                    // Only tests get here. Fail them in every build type:
                    // on real threads, the same bug hangs.
                    log_busy_gates();
                    fmt::print(stderr, "Lost a disk IO op: the gates are busy, and no work is left to run or deliver\n");
                    std::abort();
                }
                continue;
            }

            if (auto const now = std::chrono::steady_clock::now(); now >= next_warning) {
                log_busy_gates();
                next_warning = now + WarnInterval;
            }

            auto lock = std::unique_lock{ done_mutex_ };
            done_cv_.wait_until(lock, next_warning, [this] { return !std::empty(done_); });
        }
    }

    void log_busy_gates() const
    {
        for (auto const& [id, gate] : gates_) {
            tr_logAddWarn(
                fmt::format(
                    "Still waiting for disk IO on torrent {id}: {running} running, {queued} queued",
                    fmt::arg("id", id),
                    fmt::arg("running", gate.n_running + (gate.running_barrier ? 1U : 0U)),
                    fmt::arg("queued", std::size(gate.queue))));
        }
    }

    void shutdown()
    {
        drain_all();
        stop_workers();
    }

    // Cancel the reads that no worker has taken, then let the workers
    // finish the rest. Nothing holds a closing session's workers back:
    // neither a pause nor a write hold.
    void begin_shutdown()
    {
        cancel_reads();
        set_paused(false);
        set_draining(true);
    }

    void cancel_reads()
    {
        cancel_reads_ = true;

        auto reads = std::exchange(staged_reads_, {});
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            reads.merge(pending_reads_);
            reads.merge(read_sweep_);
        }

        for (auto& [key, read] : reads) {
            auto const id = read.tor_id;
            unregister_running_read(gate_of(id), read.span);
            if (read.on_read) {
                std::move(read.on_read)(id, read.span, tr_error::from_errno(ECANCELED), nullptr);
            }
            release(id);
        }
    }

    // True once no op is queued, running, or waiting to be delivered.
    // A file close holds no gate, so the lanes are checked too.
    [[nodiscard]] bool is_quiet()
    {
        if (!idle()) {
            return false;
        }

        auto const lock = std::scoped_lock{ work_mutex_ };
        return n_admin_jobs_ == 0U;
    }

    [[nodiscard]] Stats stats() const noexcept
    {
        return {
            .write_runs = write_runs_.load(std::memory_order_relaxed),
            .blocks_written = blocks_written_.load(std::memory_order_relaxed),
            .hashes_from_buffers = hashes_from_buffers_.load(std::memory_order_relaxed),
            .hashes_from_disk = hashes_from_disk_.load(std::memory_order_relaxed),
            .cached_reads = cached_reads_.load(std::memory_order_relaxed),
            .read_runs = read_runs_.load(std::memory_order_relaxed),
            .blocks_read = blocks_read_.load(std::memory_order_relaxed),
        };
    }

    void set_paused(bool const paused)
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            paused_ = paused;
        }
        wake_all_workers();
        wake_lanes();
    }

    void set_draining(bool const draining)
    {
        set_and_wake(draining_, draining);
    }

    void set_write_budget(uint64_t const budget)
    {
        set_and_wake(write_budget_, std::optional{ budget });
    }

    void set_write_hold_bytes(uint64_t const hold_bytes)
    {
        set_and_wake(hold_bytes_, hold_bytes);
    }

    void set_write_hold_time(std::chrono::milliseconds const hold_time)
    {
        set_and_wake(hold_time_, hold_time);
    }

    void set_retained_bytes(size_t const max_bytes)
    {
        retained_.set_capacity(max_bytes);
    }

    // One thread does the next thing it would do. A worker takes a turn,
    // or runs the turn it took earlier. A lane runs its next job. The
    // thread is picked at random from those of `which` that have
    // something to do. False if none has, or if the threads are real.
    bool step(detail::DiskThread const which)
    {
        using enum detail::DiskThread;

        if (!threadless_) {
            return false;
        }

        auto& threads = *threadless_;
        auto const n_workers = std::size(threads.workers);

        // the workers by index, then the long lane, then the short one
        auto ready = std::vector<size_t>{};
        {
            auto const lock = std::scoped_lock{ work_mutex_ };

            if (which == Any || which == Worker) {
                auto const waiting = has_waiting_work();
                for (auto i = size_t{}; i < n_workers; ++i) {
                    if (waiting || !threads.workers[i].turn.empty()) {
                        ready.emplace_back(i);
                    }
                }
            }

            if ((which == Any || which == LongLane) && !std::empty(long_lane_)) {
                ready.emplace_back(n_workers);
            }

            if ((which == Any || which == ShortLane) && !std::empty(short_lane_)) {
                ready.emplace_back(n_workers + 1U);
            }
        }

        if (std::empty(ready)) {
            return false;
        }

        auto const pick = ready[threads.rng() % std::size(ready)];
        if (pick >= n_workers) {
            auto job = AdminLane::value_type{};
            {
                auto const lock = std::scoped_lock{ work_mutex_ };
                job = take_job(pick == n_workers ? long_lane_ : short_lane_);
            }
            job();
            finish_admin_job();
        } else if (auto& worker = threads.workers[pick]; worker.turn.empty()) {
            auto const lock = std::scoped_lock{ work_mutex_ };
            worker.turn = take_turn(worker.next);
        } else {
            run_turn(std::exchange(worker.turn, {}), threads.scratch, threads.writeme, threads.write_slot);
        }

        return true;
    }

    // Do now what was left for the session thread to do later.
    void deliver()
    {
        pump_done();
        flush_reads();
    }

private:
    // A completion waiting to be delivered.
    // A read completion owns the buffer it read into and can't be copied,
    // so std::function can't hold one.
    class Parked
    {
    public:
        virtual ~Parked() = default;
        virtual void deliver() = 0;
    };

    template<typename Fn>
    class ParkedFn final : public Parked
    {
    public:
        explicit ParkedFn(Fn fn)
            : fn_{ std::move(fn) }
        {
        }

        void deliver() override
        {
            fn_();
        }

    private:
        Fn fn_;
    };

    struct ReadOp {
        tr_byte_span_t span;
        OnRead on_read;
    };

    struct TestOp {
        tr_piece_index_t piece;
        OnTest on_test;
    };

    struct WriteOp {
        tr_byte_span_t span;
        std::unique_ptr<BlockData> data;
        OnWrite on_write;
    };

    struct HashSpanOp {
        tr_byte_span_t span;
        std::unique_ptr<tr_sha1> sha;
        OnHashSpan on_hashed;
    };

    struct BarrierOp {
        // Runs exclusively on the session thread. True means it handed
        // disk work to an admin lane, and the barrier stays up until
        // that work calls finish_barrier().
        std::function<bool()> body;
        // The bytes the op touches. Absent, it touches the whole torrent.
        std::optional<tr_byte_span_t> span;
    };

    struct MoveJob {
        tr_torrent_id_t id;
        MoveTarget target;
        OnMove on_move;
        OnPlaced on_placed;
    };

    // Admin disk work, one job at a time per lane.
    using AdminLane = std::deque<std::function<void()>>;

    using Queued = std::variant<ReadOp, TestOp, WriteOp, HashSpanOp, BarrierOp>;

    struct Gate {
        size_t n_running = 0U;
        std::optional<BarrierOp> running_barrier;
        std::deque<Queued> queue;
        // The data ops in flight. Writes never overlap one another, so
        // an ordered map keyed by begin finds an overlap in two lookups.
        // Hashes are few, and may overlap writes. Reads may duplicate
        // one another when two peers ask for the same block.
        std::map<uint64_t, uint64_t> running_writes; // begin -> end
        std::vector<tr_byte_span_t> running_hashes;
        std::multiset<std::pair<uint64_t, uint64_t>> running_reads; // (begin, end)
    };

    // A read the page cache couldn't answer, waiting for a worker.
    struct PendingRead {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_byte_span_t span;
        std::unique_ptr<BlockData> data; // already sized to `span`
        OnRead on_read;
    };

    // A write the gate admitted, waiting for a worker.
    struct PendingWrite {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_byte_span_t span;
        std::unique_ptr<BlockData> data;
        OnWrite on_write;
        tr::profile::Stamp admitted = {};
#ifdef TR_ENABLE_BLOCK_PROFILING
        int64_t queue_ns = 0;
#endif
    };

    // A piece hash the gate admitted, waiting for a worker.
    struct PendingTest {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_piece_index_t piece;
        OnTest on_test;
    };

    // A span of a verify the gate admitted, waiting for a worker.
    struct PendingHashSpan {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        HashSpanOp op;
    };

    using FileSpan = tr_file_piece_map::file_span_t;

    // Adjacent writes that one worker takes together, and the files it
    // claimed for them.
    struct WriteRun {
        std::vector<PendingWrite> ops;
        tr_torrent_id_t tor_id = {};
        FileSpan files = {};
        // Another worker could take a write. See has_write_to_take().
        bool more = false;
    };

    // What a worker takes in one go: a piece hash, a run of reads, a run
    // of writes, or a span of a verify.
    struct Turn {
        std::optional<PendingTest> test;
        std::vector<PendingRead> reads;
        WriteRun writes;
        std::optional<PendingHashSpan> hash_span;

        [[nodiscard]] bool empty() const noexcept
        {
            return !test && std::empty(reads) && std::empty(writes.ops) && !hash_span;
        }
    };

    // For tests: the threads that were never started. The session thread
    // does their work a step at a time. See detail::start_threadless().
    struct Threadless {
        struct Worker {
            size_t next = 0U; // its place in the rotation. See take_turn().
            Turn turn; // taken, and not yet run
        };

        Threadless(size_t const n_workers, uint32_t const seed, DiskActivityBoard::WriteSlot& slot)
            : rng{ seed }
            , workers(n_workers)
            , write_slot{ slot }
        {
        }

        // picks the thread that takes the next step
        std::mt19937 rng;
        std::vector<Worker> workers;
        std::vector<uint8_t> scratch;
        std::vector<std::span<uint8_t const>> writeme;
        DiskActivityBoard::WriteSlot& write_slot;
        // guarded by work_mutex_
        bool pump_scheduled = false;
    };

    // Where a pending op sits in its worker queue: disk order, more or less.
    struct OpKey {
        tr_torrent_id_t tor_id;
        uint64_t begin;

        [[nodiscard]] auto operator<=>(OpKey const&) const noexcept = default;
    };

    struct FileKey {
        tr_torrent_id_t tor_id;
        tr_file_index_t file;

        [[nodiscard]] auto operator<=>(FileKey const&) const noexcept = default;
    };

    // How many bytes of pending writes, and for how long, workers wait
    // to gather before writing. LocalData's owner may change both.
    static auto constexpr DefaultHoldBytes = uint64_t{ 16U * 1024U * 1024U };
    static auto constexpr DefaultHoldTime = std::chrono::milliseconds{ 1000 };

    [[nodiscard]] static FileSpan files_touched(StorageDescriptor const& desc, tr_byte_span_t const span)
    {
        return { .begin = desc.fpm.file_offset(span.begin).index, .end = desc.fpm.file_offset(span.end - 1U).index + 1U };
    }

    // --- the admission gate. Session thread only.

    [[nodiscard]] static constexpr bool overlaps(tr_byte_span_t const a, tr_byte_span_t const b) noexcept
    {
        return a.begin < b.end && b.begin < a.end;
    }

    // True if the barrier's span covers any byte of `span`. A barrier
    // without a span covers the whole torrent.
    [[nodiscard]] static bool touches(std::optional<tr_byte_span_t> const& barrier, tr_byte_span_t const span) noexcept
    {
        return !barrier || overlaps(*barrier, span);
    }

    // True if a write in flight covers any byte of `span`.
    [[nodiscard]] static bool overlaps_running_write(Gate const& gate, tr_byte_span_t const span) noexcept
    {
        auto const& writes = gate.running_writes;
        auto const it = writes.lower_bound(span.begin);
        return (it != std::end(writes) && it->first < span.end) ||
            (it != std::begin(writes) && std::prev(it)->second > span.begin);
    }

    // True if a hash in flight covers any byte of `span`.
    [[nodiscard]] static bool overlaps_running_hash(Gate const& gate, tr_byte_span_t const span) noexcept
    {
        return std::ranges::any_of(gate.running_hashes, [span](auto const& hash) { return overlaps(hash, span); });
    }

    // True if a read in flight covers any byte of `span`. A read is at
    // most a block long, so only reads starting less than a block before
    // `span` can reach into it.
    [[nodiscard]] static bool overlaps_running_read(Gate const& gate, tr_byte_span_t const span) noexcept
    {
        auto const& reads = gate.running_reads;
        auto const from = span.begin - std::min(span.begin, uint64_t{ TrBlockSize });
        return std::any_of(reads.lower_bound({ from, 0U }), reads.lower_bound({ span.end, 0U }), [span](auto const& read) {
            return read.second > span.begin;
        });
    }

    // True if a running or queued barrier holds back an op on `span`.
    [[nodiscard]] static bool is_blocked(Gate const& gate, tr_byte_span_t const span) noexcept
    {
        if (gate.running_barrier && touches(gate.running_barrier->span, span)) {
            return true;
        }

        return std::ranges::any_of(gate.queue, [span](auto const& queued) {
            auto const* const barrier = std::get_if<BarrierOp>(&queued);
            return barrier != nullptr && touches(barrier->span, span);
        });
    }

    // True if `op` is a read or a hash that must wait for a write in flight.
    // We read and hash only what we have, and never write that, with one
    // exception: a piece loses the block it shares with a neighbor that
    // fails its hash, and a read or hash of it that queued behind a barrier
    // earlier can come up while that block is downloaded again.
    [[nodiscard]] static bool waits_for_write(Gate const& gate, Queued const& op, tr_byte_span_t const span) noexcept
    {
        return !std::holds_alternative<WriteOp>(op) && overlaps_running_write(gate, span);
    }

    // True if no op in flight touches the barrier's span.
    [[nodiscard]] static bool can_run(Gate const& gate, BarrierOp const& barrier) noexcept
    {
        if (!barrier.span) {
            return gate.n_running == 0U;
        }

        return !overlaps_running_write(gate, *barrier.span) && !overlaps_running_hash(gate, *barrier.span) &&
            !overlaps_running_read(gate, *barrier.span);
    }

    // The bytes a data op touches. Nothing for a barrier, or for a hash
    // whose torrent is gone.
    [[nodiscard]] std::optional<tr_byte_span_t> span_of(tr_torrent_id_t const id, Queued const& op) const
    {
        if (auto const* const read = std::get_if<ReadOp>(&op); read != nullptr) {
            return read->span;
        }

        if (auto const* const write = std::get_if<WriteOp>(&op); write != nullptr) {
            return write->span;
        }

        if (auto const* const hash = std::get_if<HashSpanOp>(&op); hash != nullptr) {
            return hash->span;
        }

        if (auto const* const test = std::get_if<TestOp>(&op); test != nullptr) {
            if (auto const desc = provider_(id); desc && test->piece < desc->block_info.piece_count()) {
                return desc->block_info.byte_span_for_piece(test->piece);
            }
        }

        return {};
    }

    // Every pending or running op holds its gate's n_running, and
    // advance() erases a gate once nothing is in flight or queued, so
    // an empty map means idle.
    [[nodiscard]] bool idle() const noexcept
    {
        return std::empty(gates_);
    }

    // A move, removal, or rename counts as queued admin work while it
    // waits for its barrier. `body` hands the disk work to a lane with
    // post_disk_work(), which counts it again before this count is
    // dropped, so a reader never misses it.
    //
    // It takes the torrent's files out of the pool first, and the lane
    // closes them before the disk work: Windows won't move, rename, or
    // remove an open file, or a folder that holds one, and a moved file's
    // old fd writes to the old copy. Unlike close_torrent(), it keeps the
    // blocks retained for piece hashes, which a move or rename leaves
    // valid. finish_remove() drops a removed torrent's.
    void submit_disk_work(tr_torrent_id_t const id, std::function<bool()> body)
    {
        board_.queued_admin_count.fetch_add(1U, std::memory_order_relaxed);
        submit(
            id,
            BarrierOp{ .body =
                           [this, id, body = std::move(body)] {
                               close_on_short_lane(open_files_.close_torrent(id));
                               auto const handed_off = body();
                               board_.queued_admin_count.fetch_sub(1U, std::memory_order_relaxed);
                               return handed_off;
                           },
                       .span = {} });
    }

    // Queue the op if a barrier blocks it or it must wait for a write,
    // else run it, then run whatever the gate allows next. Barriers
    // always queue; advance() is what grants them.
    void submit(tr_torrent_id_t const id, Queued&& op)
    {
        auto& gate = gates_[id];
        auto const span = span_of(id, op);
        if (std::holds_alternative<BarrierOp>(op) || (span && (is_blocked(gate, *span) || waits_for_write(gate, op, *span)))) {
            gate.queue.emplace_back(std::move(op));
        } else {
            dispatch(id, gate, std::move(op));
        }

        advance(id);
    }

    void dispatch(tr_torrent_id_t const id, Gate& gate, Queued&& op)
    {
        if (auto* const read = std::get_if<ReadOp>(&op); read != nullptr) {
            // See waits_for_write().
            TR_ASSERT(!overlaps_running_write(gate, read->span));
            admit_read(id, std::move(*read));
        } else if (auto* const test = std::get_if<TestOp>(&op); test != nullptr) {
            admit_test(id, gate, std::move(*test));
        } else if (auto* const hash = std::get_if<HashSpanOp>(&op); hash != nullptr) {
            admit_hash_span(id, gate, std::move(*hash));
        } else {
            admit_write(id, gate, std::get<WriteOp>(std::move(op)));
        }
    }

    // Run queued ops that the gate now allows, and erase the gate once
    // nothing references it.
    void advance(tr_torrent_id_t const id)
    {
        for (;;) {
            auto const it = gates_.find(id);
            if (it == std::end(gates_)) {
                return;
            }

            auto& gate = it->second;
            if (gate.running_barrier) {
                return;
            }

            if (std::empty(gate.queue)) {
                if (gate.n_running == 0U) {
                    gates_.erase(it);
                }
                return;
            }

            if (auto* const barrier = std::get_if<BarrierOp>(&gate.queue.front()); barrier != nullptr) {
                if (!can_run(gate, *barrier)) {
                    // Held writes in its way would make it wait out the hold. A file
                    // barrier waits only for the writes to its file.
                    if (!barrier->span || overlaps_running_write(gate, *barrier->span)) {
                        cut_hold(id, barrier->span);
                    }
                    return; // still draining
                }

                // Ops the body submits queue behind it and run once it
                // returns, so nothing erases `gate` under it.
                gate.running_barrier = std::move(*barrier);
                gate.queue.pop_front();
                if (gate.running_barrier->body()) {
                    return; // finish_barrier() calls advance() again
                }
                gate.running_barrier.reset();
                continue;
            }

            if (auto const span = span_of(id, gate.queue.front()); span && waits_for_write(gate, gate.queue.front(), *span)) {
                // Held, that write would make the op, and any barrier behind it, wait out the hold.
                cut_hold(id, span);
                return; // that write's completion calls advance() again
            }

            auto op = std::move(gate.queue.front());
            gate.queue.pop_front();
            dispatch(id, gate, std::move(op));
        }
    }

    // An admin op's last callback has run. Let the ops behind it go.
    void finish_barrier(tr_torrent_id_t const id)
    {
        gate_of(id).running_barrier.reset();
        advance(id);
    }

    void finish_remove(tr_torrent_id_t const id, tr_error const& error, OnRemove const& on_remove)
    {
        forget(id);
        if (on_remove) {
            on_remove(id, error);
        }
    }

    void release(tr_torrent_id_t const id, size_t const n_ops = 1U)
    {
        auto& gate = gate_of(id);
        TR_ASSERT(gate.n_running >= n_ops);
        gate.n_running -= n_ops;
        advance(id);
    }

    [[nodiscard]] Gate& gate_of(tr_torrent_id_t const id)
    {
        auto const it = gates_.find(id);
        TR_ASSERT(it != std::end(gates_));
        return it->second;
    }

    static void register_running_write(Gate& gate, tr_byte_span_t const span)
    {
        gate.running_writes.emplace(span.begin, span.end);
    }

    static void unregister_running_write(Gate& gate, tr_byte_span_t const span)
    {
        [[maybe_unused]] auto const n_erased = gate.running_writes.erase(span.begin);
        TR_ASSERT(n_erased == 1U);
    }

    // A hash never overlaps a write in flight: a download hash starts only
    // after its piece's writes complete, and waits_for_write() holds back
    // any other. A write may overlap a hash in flight. When a piece
    // fails its hash, a block it shares with a neighbor is downloaded
    // again while the neighbor's hash may still be running. The torrent
    // drops that hash's result, since the neighbor no longer has the
    // block, and hashes the neighbor again once the new block lands.
    static void register_running_hash(Gate& gate, tr_byte_span_t const span)
    {
        TR_ASSERT(!overlaps_running_write(gate, span));
        gate.running_hashes.emplace_back(span);
    }

    static void unregister_running_hash(Gate& gate, tr_byte_span_t const span)
    {
        auto& hashes = gate.running_hashes;
        // find_if rather than find to avoid STL vectorized find bug in MSVC
        auto const it = std::ranges::find_if(hashes, [span](tr_byte_span_t const& hash) { return hash == span; });
        TR_ASSERT(it != std::end(hashes));
        hashes.erase(it);
    }

    static void unregister_running_read(Gate& gate, tr_byte_span_t const span)
    {
        auto& reads = gate.running_reads;
        auto const it = reads.find({ span.begin, span.end });
        TR_ASSERT(it != std::end(reads));
        if (it != std::end(reads)) {
            reads.erase(it);
        }
    }

    // Answer the read from the page cache if that needs no disk access.
    // Otherwise stage it for the workers.
    void admit_read(tr_torrent_id_t const id, ReadOp op)
    {
        auto const span = op.span;
        if (cancel_reads_) {
            if (op.on_read) {
                std::move(op.on_read)(id, span, tr_error::from_errno(ECANCELED), nullptr);
            }
            return;
        }

        auto desc = provider_(id);
        if (!is_valid_read(desc.get(), span)) {
            if (op.on_read) {
                std::move(op.on_read)(id, span, tr_error::from_errno(EINVAL), nullptr);
            }
            return;
        }

        auto data = std::make_unique<BlockData>();
        data->resize(static_cast<size_t>(span.size()));
        if (tr_ioReadCached(*desc, open_files_, span.begin, std::span{ data->data(), data->size() })) {
            cached_reads_.fetch_add(1U, std::memory_order_relaxed);
            if (op.on_read) {
                std::move(op.on_read)(id, span, tr_error{}, std::move(data));
            }
            return;
        }

        auto& gate = gates_[id];
        ++gate.n_running;
        gate.running_reads.emplace(span.begin, span.end);

        auto const flush_scheduled = !std::empty(staged_reads_);
        staged_reads_.emplace(
            OpKey{ .tor_id = id, .begin = span.begin },
            PendingRead{
                .tor_id = id,
                .desc = std::move(desc),
                .span = span,
                .data = std::move(data),
                .on_read = std::move(op.on_read),
            });

        if (!flush_scheduled) {
            marshal_([weak = weak_from_this()] {
                if (auto const self = weak.lock(); self) {
                    self->flush_reads();
                }
            });
        }
    }

    // Hand the staged reads to the workers. They wait until the session
    // thread is done with its current event so that the requests it
    // issued in one pass, from one peer or several, can be merged.
    void flush_reads()
    {
        if (std::empty(staged_reads_)) {
            return;
        }

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            pending_reads_.merge(staged_reads_);
        }
        wake_all_workers();
    }

    void admit_test(tr_torrent_id_t const id, Gate& gate, TestOp op)
    {
        auto desc = provider_(id);
        if (!desc || op.piece >= desc->block_info.piece_count()) {
            if (op.on_test) {
                std::move(op.on_test)(id, op.piece, tr_error::from_errno(EINVAL), {});
            }
            return;
        }

        auto const span = desc->block_info.byte_span_for_piece(op.piece);
        admit_hash(
            gate,
            span,
            pending_tests_,
            PendingTest{ .tor_id = id, .desc = std::move(desc), .piece = op.piece, .on_test = std::move(op.on_test) });
    }

    void admit_hash_span(tr_torrent_id_t const id, Gate& gate, HashSpanOp op)
    {
        auto desc = provider_(id);
        if (!is_valid_hash_span(desc.get(), op.span)) {
            std::move(op.on_hashed)(id, op.span, tr_error::from_errno(EINVAL), {}, std::move(op.sha));
            return;
        }

        auto const span = op.span;
        admit_hash(
            gate,
            span,
            pending_hash_spans_,
            PendingHashSpan{ .tor_id = id, .desc = std::move(desc), .op = std::move(op) });
    }

    // Counts a hash of `span` as running on `gate`, and hands it to the
    // workers. Its completion unregisters it and calls release().
    template<typename Pending>
    void admit_hash(Gate& gate, tr_byte_span_t const span, std::deque<Pending>& queue, Pending pending)
    {
        ++gate.n_running;
        register_running_hash(gate, span);

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            queue.push_back(std::move(pending));
        }
        wake_one_worker();
    }

    void admit_write(tr_torrent_id_t const id, Gate& gate, WriteOp op)
    {
        auto const span = op.span;
        auto desc = provider_(id);

        // A write for a block still being written fails rather than
        // queuing under the same key: a dropped op would hold the gate
        // open forever.
        if (!desc || span.end > desc->block_info.total_size() || overlaps_running_write(gate, span)) {
            board_.queued_write_bytes.fetch_sub(span.size(), std::memory_order_relaxed);
            if (op.on_write) {
                std::move(op.on_write)(id, span, tr_error::from_errno(EINVAL));
            }
            return;
        }

        ++gate.n_running;
        register_running_write(gate, span);

        auto const files = files_touched(*desc, span);
        auto wake = true;
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            auto const was_empty = std::empty(pending_writes_);
            auto const was_held = !was_empty && hold_deadline();
            if (was_empty) {
                pending_since_ = std::chrono::steady_clock::now();
            }

            pending_writes_.emplace(
                OpKey{ .tor_id = id, .begin = span.begin },
                PendingWrite{
                    .tor_id = id,
                    .desc = std::move(desc),
                    .span = span,
                    .data = std::move(op.data),
                    .on_write = std::move(op.on_write),
                });

            // During a hold, a worker needs waking only to start the
            // timer. Later writes just join, unless one fills the hold:
            // then the held writes can go, whichever file this one is
            // for. After the hold, a worker needs waking only if it
            // could take the write: when the sweep still holds writes a
            // worker can take, a worker is already woken for them, and the
            // one that takes the last of them wakes another for this write.
            // A write to a file being written waits for that file's worker.
            auto const held = hold_deadline().has_value();
            wake = held ? was_empty : was_held || (!has_unclaimed_write(write_sweep_) && !file_being_written(id, files));
        }
        if (wake) {
            work_cv_.notify_one();
        }
        schedule_pump();
    }

    // The completion closures own move-only state, so they can't live
    // in a std::function. Park them instead.
    template<typename Fn>
    void post_completion(Fn&& fn)
    {
        // Measures how long the session thread takes to get to a finished op.
        // NOLINTNEXTLINE(bugprone-exception-escape): falsely reports on MSVC STL's std::set move constructor
        auto timed = [posted = tr::profile::Stamp{}, fn = std::forward<Fn>(fn)] mutable {
            posted.record_since("storage.completion_wait");
            fn();
        };
        auto completion = std::make_unique<ParkedFn<decltype(timed)>>(std::move(timed));

        auto need_wake = bool{};
        {
            auto const lock = std::scoped_lock{ done_mutex_ };
            need_wake = std::empty(done_);
            done_.emplace_back(std::move(completion));
        }

        done_cv_.notify_all();

        if (need_wake) {
            marshal_([weak = weak_from_this()] {
                if (auto const self = weak.lock(); self) {
                    self->pump_done();
                }
            });
        }
    }

    void pump_done()
    {
        auto done = std::deque<std::unique_ptr<Parked>>{};
        {
            auto const lock = std::scoped_lock{ done_mutex_ };
            std::swap(done, done_);
        }

        TR_PROFILE_SCOPE("storage.deliver_completions");
        for (auto const& completion : done) {
            completion->deliver();
        }
    }

    // --- worker-side code

    // Takes a worker's next piece of work, or nothing if none is waiting.
    // `next` is the worker's place in the rotation of hashes, reads, and
    // writes. Call with work_mutex_ held.
    [[nodiscard]] Turn take_turn(size_t& next)
    {
        enum class Kind : uint8_t { Hash, Reads, Writes };
        static auto constexpr Kinds = std::array{ Kind::Hash, Kind::Reads, Kind::Writes };

        // A verify span goes when nothing else is waiting, or after this many
        // turns of other work. Busy disks can't hold it, or the barriers
        // queued behind it, forever.
        static auto constexpr MaxTurnsAheadOfAVerify = size_t{ 8U };

        auto turn = Turn{};
        for (auto i = size_t{}; i < std::size(Kinds) && turns_ahead_of_verify_ < MaxTurnsAheadOfAVerify; ++i) {
            auto const kind = (next + i) % std::size(Kinds);
            switch (Kinds[kind]) {
            case Kind::Hash:
                if (!std::empty(pending_tests_)) {
                    turn.test = std::move(pending_tests_.front());
                    pending_tests_.pop_front();
                }
                break;

            case Kind::Reads:
                turn.reads = take_run(read_sweep_, pending_reads_);
                break;

            case Kind::Writes:
                turn.writes = take_write_run();
                // Writes to other files can go in parallel.
                if (turn.writes.more) {
                    work_cv_.notify_one();
                }
                break;
            }

            if (!turn.empty()) {
                // the next turn starts with the kind after this one
                next = (kind + 1U) % std::size(Kinds);
                break;
            }
        }

        // only counted while a verify span waits, so zero when none does
        if (!std::empty(pending_hash_spans_)) {
            if (!turn.empty()) {
                ++turns_ahead_of_verify_;
            } else {
                turns_ahead_of_verify_ = 0U;
                turn.hash_span = std::move(pending_hash_spans_.front());
                pending_hash_spans_.pop_front();
            }
        }

        return turn;
    }

    // True if take_turn() has something to give. Call with work_mutex_ held.
    [[nodiscard]] bool has_waiting_work()
    {
        return !std::empty(pending_tests_) || !std::empty(pending_reads_) || !std::empty(read_sweep_) || has_write_to_take() ||
            !std::empty(pending_hash_spans_);
    }

    void run_turn(
        Turn turn,
        std::vector<uint8_t>& scratch,
        std::vector<std::span<uint8_t const>>& writeme,
        DiskActivityBoard::WriteSlot& write_slot)
    {
        if (turn.test) {
            exec_test(std::move(*turn.test));
        } else if (!std::empty(turn.reads)) {
            exec_read_run(std::move(turn.reads), scratch);
        } else if (!std::empty(turn.writes.ops)) {
            exec_write_run(std::move(turn.writes.ops), writeme, write_slot);
            release_files(turn.writes.tor_id, turn.writes.files);
        } else if (turn.hash_span) {
            exec_hash_span(std::move(*turn.hash_span), scratch);
        }
    }

    void worker_main()
    {
        auto scratch = std::vector<uint8_t>{};
        auto writeme = std::vector<std::span<uint8_t const>>{};
        auto& write_slot = board_.add_write_slot();
        auto next = size_t{};

        for (;;) {
            auto turn = Turn{};

            {
                auto lock = std::unique_lock{ work_mutex_ };
                for (;;) {
                    if (!paused_) {
                        turn = take_turn(next);
                    }

                    if (!turn.empty() || (!paused_ && stopping_)) {
                        // Only an idle worker times a hold. If none is
                        // timing it, wake one to take over.
                        if (n_timing_hold_ == 0U && hold_deadline()) {
                            work_cv_.notify_one();
                        }
                        break;
                    }

                    // Held writes wait for this worker to end their hold,
                    // unless another worker is timing it already.
                    if (auto const deadline = paused_ || n_timing_hold_ != 0U ? std::nullopt : hold_deadline(); deadline) {
                        ++n_timing_hold_;
                        work_cv_.wait_until(lock, *deadline);
                        --n_timing_hold_;
                    } else {
                        work_cv_.wait(lock);
                    }
                }
            }

            if (turn.empty()) {
                return;
            }

            run_turn(std::move(turn), scratch, writeme, write_slot);
        }
    }

    // Takes a lane's next job, or nothing if none is waiting.
    // Call with work_mutex_ held.
    [[nodiscard]] static AdminLane::value_type take_job(AdminLane& lane)
    {
        auto job = AdminLane::value_type{};
        if (!std::empty(lane)) {
            job = std::move(lane.front());
            lane.pop_front();
        }
        return job;
    }

    void admin_main(AdminLane& lane)
    {
        for (;;) {
            auto job = AdminLane::value_type{};

            {
                auto lock = std::unique_lock{ work_mutex_ };
                admin_cv_.wait(lock, [this, &lane, &job] {
                    if (paused_) {
                        return false;
                    }

                    job = take_job(lane);
                    return job || stopping_;
                });
            }

            if (!job) {
                return;
            }

            job();
            finish_admin_job();
        }
    }

    void post_admin(AdminLane& lane, AdminLane::value_type job)
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            lane.emplace_back(std::move(job));
            ++n_admin_jobs_;
        }
        wake_lanes();
    }

    // Enqueue one step of a move, removal, or rename. It counts as queued
    // admin work until the lane starts it. A torrent's steps run one at a
    // time, so its work is counted once.
    void post_disk_work(AdminLane& lane, AdminLane::value_type job)
    {
        board_.queued_admin_count.fetch_add(1U, std::memory_order_relaxed);
        post_admin(lane, [this, job = std::move(job)] {
            board_.queued_admin_count.fetch_sub(1U, std::memory_order_relaxed);
            job();
        });
    }

    // Wake the threads for the work just queued. With no threads, have
    // the session thread do it later instead. An enqueue that wakes the
    // threads itself, as admit_write() does, still calls schedule_pump(),
    // so that the threadless backend does not miss the work.
    void wake_one_worker()
    {
        work_cv_.notify_one();
        schedule_pump();
    }

    void wake_all_workers()
    {
        work_cv_.notify_all();
        schedule_pump();
    }

    void wake_lanes()
    {
        admin_cv_.notify_all();
        schedule_pump();
    }

    void finish_admin_job()
    {
        auto const lock = std::scoped_lock{ work_mutex_ };
        --n_admin_jobs_;
    }

    // Work is waiting for a thread. With no threads, the session thread
    // does some of it later, between its other work: never inside the
    // call that enqueued an op, and never inside a callback.
    void schedule_pump()
    {
        if (!threadless_) {
            return;
        }

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            if (paused_ || std::exchange(threadless_->pump_scheduled, true)) {
                return;
            }
        }

        marshal_([weak = weak_from_this()] {
            if (auto const self = weak.lock(); self) {
                self->pump();
            }
        });
    }

    void pump()
    {
        if (!threadless_) {
            return;
        }

        auto& threads = *threadless_;

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            threads.pump_scheduled = false;
            if (paused_) {
                return;
            }
        }

        // Callbacks are delivered between pumps. A varying number of
        // steps lets a varying number of ops be in flight when they are.
        static auto constexpr MaxSteps = 8U;
        auto n_left = 1U + (threads.rng() % MaxSteps);
        while (n_left != 0U && step(detail::DiskThread::Any)) {
            --n_left;
        }

        // there may be more to do
        if (n_left == 0U) {
            schedule_pump();
        }
    }

    void close_on_short_lane(std::vector<tr_open_files::Handle> files)
    {
        if (!std::empty(files)) {
            post_admin(short_lane_, [this, files = std::move(files)] mutable {
                auto const posting = DiskActivityBoard::Posting{ board_, {}, make_op(DiskOpKind::Close) };
                files.clear();
            });
        }
    }

    // Do a barrier's disk work, deliver its result on the session thread,
    // and let the ops behind the barrier go.
    void run_on_short_lane(tr_torrent_id_t const id, std::function<tr_error()> work, std::function<void(tr_error const&)> done)
    {
        post_disk_work(short_lane_, [this, id, work = std::move(work), done = std::move(done)] mutable {
            post_completion([this, id, error = work(), done = std::move(done)] {
                done(error);
                finish_barrier(id);
            });
        });
    }

    // Put the files in place. The session thread saves the new location
    // before the old one is cleared, so a kill can't lose track of the files.
    //
    // Every move starts on the short lane, where it may rename but not
    // copy. One that finds a file to copy from another filesystem moves
    // nothing and goes to the long lane to start over. So a torrent whose
    // move only renames never waits, barrier up, for another torrent's copy.
    // A rename that fails falls back to a copy wherever the move is running.
    void exec_place(std::shared_ptr<StorageDescriptor const> desc, MoveJob job, bool const may_copy)
    {
        auto error = tr_error{};
        auto needs_copy = false;
        auto leftovers = place_files(board_, desc, job.target, error, may_copy ? nullptr : &needs_copy);
        if (needs_copy) {
            post_disk_work(long_lane_, [this, desc = std::move(desc), job = std::move(job)] mutable {
                exec_place(std::move(desc), std::move(job), true);
            });
            return;
        }

        // NOLINTNEXTLINE(bugprone-exception-escape): falsely reports on MSVC STL's std::set move constructor
        post_completion([this, job = std::move(job), error = std::move(error), leftovers = std::move(leftovers)] mutable {
            if (!leftovers) {
                finish_move(job, error);
                return;
            }

            if (job.on_placed) {
                job.on_placed(job.id, job.target.parent);
            }

            // NOLINTNEXTLINE(bugprone-exception-escape): falsely reports on MSVC STL's std::set move constructor
            post_disk_work(short_lane_, [this, job = std::move(job), leftovers = std::move(*leftovers)] mutable {
                remove_leftovers(board_, leftovers, job.target);
                post_completion([this, job = std::move(job)] { finish_move(job, {}); });
            });
        });
    }

    void finish_move(MoveJob const& job, tr_error const& error)
    {
        if (job.on_move) {
            job.on_move(job.id, job.target.parent, error);
        }
        finish_barrier(job.id);
    }

    // An eighth of the write budget also fills a hold. Held writes take
    // budget that requests to peers could use, so where the budget limits
    // a download, a hold shrinks the data in flight; an eighth keeps that
    // dip small. Writes that wait for a busy file take budget too, so they
    // count. Call with work_mutex_ held.
    [[nodiscard]] bool hold_is_full() const noexcept
    {
        auto const limit = write_budget_ ? std::min(hold_bytes_, *write_budget_ / 8U) : hold_bytes_;
        auto const n_writes = std::size(pending_writes_) + std::size(waiting_writes_) + std::size(write_sweep_);
        return n_writes * TrBlockSize >= limit;
    }

    // A write run takes up to half the write budget, more than a hold
    // gathers (see hold_is_full()), so one run can take a whole hold, but no
    // more than MaxWriteRunBytes, which bounds how long a run keeps its
    // budget and its file. At least one block, the most a write carries,
    // so every run takes something. Call with work_mutex_ held.
    [[nodiscard]] uint64_t max_write_run_bytes() const noexcept
    {
        auto const limit = write_budget_ ? std::min(*write_budget_ / 2U, MaxWriteRunBytes) : MaxWriteRunBytes;
        return std::max(limit, uint64_t{ TrBlockSize });
    }

    // When workers should stop waiting for more writes to join the
    // pending ones, or nothing if they shouldn't wait. Call with
    // work_mutex_ held.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> hold_deadline() const
    {
        // With no threads, nothing times a hold. See detail::start_threadless().
        if (threadless_ || draining_ || stopping_ || std::empty(pending_writes_) || hold_is_full()) {
            return {};
        }

        auto const deadline = pending_since_ + hold_time_;
        return std::chrono::steady_clock::now() < deadline ? std::optional{ deadline } : std::nullopt;
    }

    // An op that waits for held writes ends their hold by moving them
    // into the write sweep, where workers take them at once. Only the
    // torrent's writes that touch `span` move, or all of them without
    // one; other writes stay held.
    void cut_hold(tr_torrent_id_t const tor_id, std::optional<tr_byte_span_t> const span)
    {
        auto moved = false;
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            for (auto* const from : { &pending_writes_, &waiting_writes_ }) {
                auto it = from->lower_bound({ .tor_id = tor_id, .begin = 0U });
                while (it != std::end(*from) && it->first.tor_id == tor_id) {
                    if (span && !overlaps(it->second.span, *span)) {
                        ++it;
                        continue;
                    }

                    // The gate never runs two writes to one span, so no key is in two maps.
                    [[maybe_unused]] auto const inserted = write_sweep_.insert(from->extract(it++)).inserted;
                    TR_ASSERT(inserted);
                    moved = true;
                }
            }
        }
        if (moved) {
            wake_one_worker();
        }
    }

    // Changes a setting that workers read, and wakes them to apply it.
    template<typename T>
    void set_and_wake(T& member, T const value)
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            member = value;
        }
        wake_all_workers();
    }

    // Call with work_mutex_ held.
    [[nodiscard]] std::optional<tr_file_index_t> file_being_written(tr_torrent_id_t const tor_id, FileSpan const files) const
    {
        for (auto file = files.begin; file < files.end; ++file) {
            if (files_being_written_.contains({ .tor_id = tor_id, .file = file })) {
                return file;
            }
        }

        return {};
    }

    // The first write at or past `it` in `writes` whose files no worker
    // is writing. Call with work_mutex_ held.
    [[nodiscard]] auto skip_files_being_written(
        std::map<OpKey, PendingWrite>& writes,
        std::map<OpKey, PendingWrite>::iterator it) const
    {
        while (it != std::end(writes)) {
            auto const& op = it->second;
            auto const busy = file_being_written(op.tor_id, files_touched(*op.desc, op.span));
            if (!busy) {
                break;
            }

            it = writes.lower_bound({ .tor_id = op.tor_id, .begin = op.desc->fpm.byte_span_for_file(*busy).end });
        }

        return it;
    }

    // True if `writes` holds a write whose files no worker is writing.
    // Call with work_mutex_ held.
    [[nodiscard]] bool has_unclaimed_write(std::map<OpKey, PendingWrite>& writes) const
    {
        return skip_files_being_written(writes, std::begin(writes)) != std::end(writes);
    }

    // True if take_write_run() has a write to give. Call with work_mutex_ held.
    [[nodiscard]] bool has_write_to_take()
    {
        return has_unclaimed_write(write_sweep_) || has_unclaimed_write(waiting_writes_) ||
            (!hold_deadline() && has_unclaimed_write(pending_writes_));
    }

    // Move the writes in `from` whose files no worker is writing into
    // the write sweep, and the others into `busy_to` if it is given.
    // Call with work_mutex_ held.
    void sweep_writes(std::map<OpKey, PendingWrite>& from, std::map<OpKey, PendingWrite>* const busy_to)
    {
        // The gate never runs two writes to one span, so no key is in two maps and each insert succeeds.
        auto it = std::begin(from);
        while (it != std::end(from)) {
            auto const& op = it->second;
            if (auto const busy = file_being_written(op.tor_id, files_touched(*op.desc, op.span)); busy) {
                auto const next = from.lower_bound(
                    { .tor_id = op.tor_id, .begin = op.desc->fpm.byte_span_for_file(*busy).end });
                while (busy_to != nullptr && it != next) {
                    [[maybe_unused]] auto const inserted = busy_to->insert(from.extract(it++)).inserted;
                    TR_ASSERT(inserted);
                }
                it = next;
                continue;
            }

            [[maybe_unused]] auto const inserted = write_sweep_.insert(from.extract(it++)).inserted;
            TR_ASSERT(inserted);
        }
    }

    // Take the write sweep's first write whose files no worker is
    // writing, plus the writes that continue it, and claim their files.
    // Once no write in the sweep can be taken, the pending writes for
    // other files join it, so a worker isn't left idle while the rest
    // of the sweep waits for files that other workers are writing. A
    // busy file's pending writes wait in `waiting_writes_` instead, so
    // that they can't overtake that file's writes in the sweep, and
    // join the sweep once their file is free. Call with work_mutex_ held.
    [[nodiscard]] WriteRun take_write_run()
    {
        auto it = skip_files_being_written(write_sweep_, std::begin(write_sweep_));
        if (it == std::end(write_sweep_)) {
            // Their hold is over.
            sweep_writes(waiting_writes_, nullptr);
            it = skip_files_being_written(write_sweep_, std::begin(write_sweep_));
        }
        if (it == std::end(write_sweep_)) {
            if (hold_deadline()) {
                return {};
            }

            sweep_writes(pending_writes_, &waiting_writes_);
            it = skip_files_being_written(write_sweep_, std::begin(write_sweep_));
            if (it == std::end(write_sweep_)) {
                return {};
            }
        }

        auto const tor_id = it->second.tor_id;
        auto const* const desc = it->second.desc.get();
        auto const begin = it->second.span.begin;
        auto end = it->second.span.end;
        auto const first_file = files_touched(*desc, it->second.span).begin;
        auto run = WriteRun{ .ops = {}, .tor_id = tor_id, .files = { .begin = first_file, .end = first_file } };

        auto const max_bytes = max_write_run_bytes();
        while (it != std::end(write_sweep_)) {
            auto& op = it->second;
            if (op.tor_id != tor_id || op.desc.get() != desc || op.span.begin > end ||
                std::max(end, op.span.end) - begin > max_bytes) {
                break;
            }

            // A run only reaches later files, and those may be another worker's.
            auto const files = files_touched(*desc, op.span);
            auto const unclaimed = FileSpan{ .begin = std::max(files.begin, run.files.end), .end = files.end };
            if (file_being_written(tor_id, unclaimed)) {
                break;
            }

            for (auto file = unclaimed.begin; file < unclaimed.end; ++file) {
                files_being_written_.insert({ .tor_id = tor_id, .file = file });
            }
            run.files.end = std::max(run.files.end, files.end);

            end = std::max(end, op.span.end);
#ifdef TR_ENABLE_BLOCK_PROFILING
            if (tr::profile::Collector::instance().batches_enabled()) {
                op.queue_ns = op.admitted.elapsed_ns();
            }
#endif
            op.admitted.record_since("storage.write_queue_wait");
            run.ops.emplace_back(std::move(op));
            it = write_sweep_.erase(it);
        }

        // Writes that arrived while the sweep still had one to take woke no
        // worker (see admit_write()), so the worker that takes the last one
        // wakes another for them.
        run.more = has_write_to_take();
        return run;
    }

    void release_files(tr_torrent_id_t const tor_id, FileSpan const files)
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            for (auto file = files.begin; file < files.end; ++file) {
                files_being_written_.erase({ .tor_id = tor_id, .file = file });
            }
        }
        work_cv_.notify_one();
    }

    // Take the read sweep's first op, plus the ops in it that continue
    // or overlap that one. Once the sweep is empty, the ops in `pending`
    // become the next one. Call with work_mutex_ held.
    template<typename Pending>
    [[nodiscard]] static std::vector<typename Pending::mapped_type> take_run(Pending& sweep, Pending& pending)
    {
        if (std::empty(sweep)) {
            std::swap(sweep, pending);
        }

        auto it = std::begin(sweep);
        if (it == std::end(sweep)) {
            return {};
        }

        auto const tor_id = it->second.tor_id;
        auto const* const desc = it->second.desc.get();
        auto const begin = it->second.span.begin;
        auto end = it->second.span.end;

        auto run = std::vector<typename Pending::mapped_type>{};
        while (it != std::end(sweep)) {
            auto& op = it->second;
            if (op.tor_id != tor_id || op.desc.get() != desc || op.span.begin > end ||
                std::max(end, op.span.end) - begin > MaxReadRunBytes) {
                break;
            }

            end = std::max(end, op.span.end);
            run.emplace_back(std::move(it->second));
            it = sweep.erase(it);
        }

        return run;
    }

    void stop_workers()
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            stopping_ = true;
            paused_ = false;
        }
        work_cv_.notify_all();
        admin_cv_.notify_all();

        // Exiting threads finish the work that is waiting.
        // With no threads, finish it here.
        while (step(detail::DiskThread::Any)) {
        }

        for (auto& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }

        workers_.clear();
    }

    // `writeme` is the worker's own, kept between runs so that its
    // capacity is reused.
    void exec_write_run(
        std::vector<PendingWrite> run,
        std::vector<std::span<uint8_t const>>& writeme,
        DiskActivityBoard::WriteSlot& write_slot)
    {
        TR_PROFILE_SCOPE("storage.write_run");
        TR_ASSERT(!std::empty(run));

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto const n_bytes = static_cast<size_t>(run.back().span.end - begin);

#ifdef TR_ENABLE_BLOCK_PROFILING
        auto const trace_batch = tr::profile::Collector::instance().batches_enabled();
        auto const write_start = trace_batch ? tr::profile::Clock::now() : tr::profile::Clock::time_point{};
#endif

        // Adjacent blocks go to the disk as one write, straight from their buffers.
        writeme.clear();
        for (auto const& op : run) {
            writeme.emplace_back(std::span<uint8_t const>{ *op.data }.first(op.span.size()));
        }

        auto error = tr_error{};
        {
            auto const showing = DiskActivityBoard::WriteSlot::Showing{ write_slot, desc, n_bytes };
            error = tr_ioWrite(desc, open_files_, begin, writeme);
        }
#ifdef TR_ENABLE_BLOCK_PROFILING
        if (trace_batch) {
            auto const write_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tr::profile::Clock::now() - write_start)
                                      .count();
            auto queue_sum = int64_t{};
            auto queue_max = int64_t{};
            for (auto const& op : run) {
                queue_sum += op.queue_ns;
                queue_max = std::max(queue_max, op.queue_ns);
            }
            tr::profile::Collector::instance().record_batch(
                { static_cast<uint64_t>(run.front().tor_id),
                  begin,
                  n_bytes,
                  std::size(run),
                  queue_sum / static_cast<int64_t>(std::size(run)),
                  queue_max,
                  write_ns,
                  error.code() });
        }
#endif

        board_.queued_write_bytes.fetch_sub(n_bytes, std::memory_order_relaxed);
        if (!error) {
            write_runs_.fetch_add(1U, std::memory_order_relaxed);
            blocks_written_.fetch_add(std::size(run), std::memory_order_relaxed);
        }

        for (auto& op : run) {
            // Keep the block for its piece's hash. Only whole blocks
            // are kept, since that's the unit the hash pulls.
            auto const block = desc.block_info.byte_loc(op.span.begin).block;
            auto const block_span = desc.block_info.byte_span_for_block(block);
            if (!error && op.span == block_span) {
                retained_.stash(op.tor_id, desc.block_info, block, std::move(op.data));
            }
        }

        post_completion([this, run = std::move(run), error = std::move(error)] mutable {
            auto const id = run.front().tor_id;

            // Each op stays registered until just before its own callback,
            // and the run holds its gate until the release below. So no
            // barrier that one callback enqueues, not even a file close,
            // overtakes the callbacks still to come.
            auto& gate = gate_of(id);
            for (auto const& op : run) {
                unregister_running_write(gate, op.span);
                if (op.on_write) {
                    op.on_write(id, op.span, error);
                }
            }
            release(id, std::size(run));
        });
    }

    void exec_read_run(std::vector<PendingRead> run, std::vector<uint8_t>& scratch)
    {
        TR_ASSERT(!std::empty(run));

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto end = begin;
        for (auto const& op : run) {
            end = std::max(end, op.span.end);
        }

        // The run comes off the disk as one read into `scratch`, and
        // each request copies its bytes out. Requests may repeat or
        // overlap one another, and the copy serves those too. If the one
        // read fails, each is tried on its own, so that one missing file
        // of several doesn't fail its neighbors.
        auto merged = false;
        if (std::size(run) > 1U) {
            auto const buf = scratch_bytes(scratch, static_cast<size_t>(end - begin));
            merged = !tr_ioRead(desc, open_files_, begin, buf);
            if (merged) {
                for (auto const& op : run) {
                    std::copy_n(std::data(buf) + (op.span.begin - begin), op.data->size(), op.data->data());
                }
            }
        }

        auto errors = std::vector<tr_error>(std::size(run));
        if (!merged) {
            for (auto i = size_t{}; i < std::size(run); ++i) {
                auto& data = *run[i].data;
                errors[i] = tr_ioRead(desc, open_files_, run[i].span.begin, std::span{ data.data(), data.size() });
            }
        }

        auto const n_ok = static_cast<uint64_t>(std::ranges::count_if(errors, [](tr_error const& error) { return !error; }));
        read_runs_.fetch_add(merged ? 1U : n_ok, std::memory_order_relaxed);
        blocks_read_.fetch_add(n_ok, std::memory_order_relaxed);

        post_completion([this, run = std::move(run), errors = std::move(errors)] mutable {
            auto const id = run.front().tor_id;

            // As with writes, the run holds its gate until every callback
            // has run, so no barrier a callback enqueues overtakes the rest.
            auto& gate = gate_of(id);
            for (auto i = size_t{}; i < std::size(run); ++i) {
                auto& op = run[i];
                unregister_running_read(gate, op.span);
                if (op.on_read) {
                    auto data = errors[i] ? nullptr : std::move(op.data);
                    std::move(op.on_read)(id, op.span, errors[i], std::move(data));
                }
            }
            release(id, std::size(run));
        });
    }

    void exec_hash_span(PendingHashSpan pending, std::vector<uint8_t>& scratch)
    {
        TR_PROFILE_SCOPE("storage.hash_span");
        auto& op = pending.op;
        auto hashes = std::vector<tr_sha1_digest_t>{};
        auto error = hash_span_from_disk(*pending.desc, open_files_, op.span, scratch, *op.sha, hashes);

        post_completion(
            [this, id = pending.tor_id, op = std::move(op), error = std::move(error), hashes = std::move(hashes)] mutable {
                unregister_running_hash(gate_of(id), op.span);
                std::move(op.on_hashed)(id, op.span, error, std::move(hashes), std::move(op.sha));
                release(id);
            });
    }

    void exec_test(PendingTest op)
    {
        TR_PROFILE_SCOPE("storage.test_piece");
        auto const& block_info = op.desc->block_info;
        auto hash = tr_sha1_digest_t{};
        auto error = tr_error{};

        if (auto const blocks = retained_.take(op.tor_id, op.piece); !std::empty(blocks)) {
            TR_PROFILE_SCOPE("storage.hash_retained_buffers");
            auto const first_block = block_info.block_span_for_piece(op.piece).begin;
            auto const found = tr_ioHashPiece(
                block_info,
                op.piece,
                [&blocks, first_block](tr_block_index_t const block) -> std::span<uint8_t const> {
                    auto const& data = *blocks[block - first_block];
                    return { std::data(data), std::size(data) };
                });
            TR_ASSERT(found.has_value()); // every block was here, and none is empty
            hash = found.value_or(tr_sha1_digest_t{});
            if (!found) {
                error.set_from_errno(EIO);
            }
            hashes_from_buffers_.fetch_add(1U, std::memory_order_relaxed);
        } else {
            error = tr_ioRecalculateHash(*op.desc, open_files_, op.piece, hash);
            hashes_from_disk_.fetch_add(1U, std::memory_order_relaxed);
        }

        post_completion([this, op = std::move(op), error = std::move(error), hash] mutable {
            auto const id = op.tor_id;
            unregister_running_hash(gate_of(id), op.desc->block_info.byte_span_for_piece(op.piece));
            if (op.on_test) {
                std::move(op.on_test)(id, op.piece, error, !error ? std::optional<tr_sha1_digest_t>{ hash } : std::nullopt);
            }
            release(id);
        });
    }

    // --- session-thread state

    tr_open_files& open_files_;
    DiskActivityBoard& board_;
    DescriptorProvider provider_;
    Marshal marshal_;

    std::map<tr_torrent_id_t, Gate> gates_;

    // Reads the page cache couldn't answer, waiting for flush_reads().
    // Keyed like pending_reads_, so the flush moves them under the lock
    // without allocating.
    std::multimap<OpKey, PendingRead> staged_reads_;

    // Set by cancel_reads(). Reads admitted afterwards fail at once.
    bool cancel_reads_ = false;

    // --- state shared with the workers

    std::mutex work_mutex_;
    std::condition_variable work_cv_;
    std::condition_variable admin_cv_;

    // Admin disk work has two threads of its own, so that it holds up no
    // data op.
    //
    // The long lane places the files of the moves that have to copy from
    // another filesystem, one move at a time: concurrent copies only make
    // a disk seek.
    AdminLane long_lane_;
    // The short lane does everything else: moves that only rename,
    // renames, removals, clearing a move's old location, and closing
    // files. On the long lane each of those would wait behind other
    // torrents' whole copies.
    AdminLane short_lane_;
    // admin jobs posted and not yet finished, on both lanes
    size_t n_admin_jobs_ = 0U;

    std::deque<PendingTest> pending_tests_;
    // spans of verifies, which wait their turn after other work. See take_turn().
    std::deque<PendingHashSpan> pending_hash_spans_;
    // turns taken while a verify span waited. See take_turn().
    size_t turns_ahead_of_verify_ = 0U;
    // The ops that wait for the next sweep, and the sweep being drained.
    std::multimap<OpKey, PendingRead> pending_reads_;
    std::multimap<OpKey, PendingRead> read_sweep_;
    std::map<OpKey, PendingWrite> pending_writes_;
    // Writes whose hold is over, waiting for another worker to finish their file.
    std::map<OpKey, PendingWrite> waiting_writes_;
    std::map<OpKey, PendingWrite> write_sweep_;
    std::set<FileKey> files_being_written_;
    std::chrono::steady_clock::time_point pending_since_;
    std::chrono::milliseconds hold_time_ = DefaultHoldTime;
    uint64_t hold_bytes_ = DefaultHoldBytes;
    std::optional<uint64_t> write_budget_;
    bool draining_ = false;
    bool stopping_ = false;
    bool paused_ = false;
    // Workers waiting for a hold to end: one at most, so that the hold's end
    // wakes one worker. Guarded by work_mutex_.
    size_t n_timing_hold_ = 0U;

    std::mutex done_mutex_;
    std::condition_variable done_cv_;
    std::deque<std::unique_ptr<Parked>> done_;

    RetainedBlocks retained_;

    std::atomic<uint64_t> write_runs_ = 0U;
    std::atomic<uint64_t> blocks_written_ = 0U;
    std::atomic<uint64_t> hashes_from_buffers_ = 0U;
    std::atomic<uint64_t> hashes_from_disk_ = 0U;
    std::atomic<uint64_t> cached_reads_ = 0U;
    std::atomic<uint64_t> read_runs_ = 0U;
    std::atomic<uint64_t> blocks_read_ = 0U;

    std::vector<std::thread> workers_;
    std::optional<Threadless> threadless_;
};

LocalData::LocalData(tr_torrents const& torrents, tr_open_files& open_files)
    : board_{ std::make_unique<DiskActivityBoard>() }
    , backend_{ std::make_unique<DefaultBackend>(torrents, open_files, *board_) }
{
}

LocalData::LocalData(std::unique_ptr<Backend> backend)
    : board_{ std::make_unique<DiskActivityBoard>() }
    , backend_{ std::move(backend) }
{
}

LocalData::~LocalData() = default;

void LocalData::start_workers(size_t worker_count, tr_open_files& open_files, Marshal marshal, DescriptorProvider provider)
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

    threaded_ = std::make_shared<Threaded>(
        open_files,
        *board_,
        std::move(provider),
        std::move(marshal),
        worker_count,
        retained_bytes(),
        Threaded::WriteSettings{ .budget = write_budget_, .hold_bytes = write_hold_bytes_, .hold_time = write_hold_time_ });
}

void LocalData::read(tr_torrent_id_t const id, tr_byte_span_t const byte_span, OnRead on_read)
{
    if (threaded_) {
        threaded_->read(id, byte_span, std::move(on_read));
        return;
    }

    auto data = std::make_unique<BlockData>();
    auto const error = backend_->read(id, byte_span, *data);
    if (error) {
        data = nullptr;
    }

    if (on_read) {
        std::move(on_read)(id, byte_span, error, std::move(data));
    }
}

void LocalData::test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, OnTest on_test)
{
    if (threaded_) {
        threaded_->test_piece(id, piece, std::move(on_test));
        return;
    }

    auto hash = tr_sha1_digest_t{};
    auto const error = backend_->test_piece(id, piece, hash);

    if (on_test) {
        std::move(on_test)(id, piece, error, !error ? std::optional<tr_sha1_digest_t>{ hash } : std::nullopt);
    }
}

void LocalData::hash_span(
    tr_torrent_id_t const id,
    tr_byte_span_t const span,
    std::unique_ptr<tr_sha1> sha,
    OnHashSpan on_hashed)
{
    TR_ASSERT(sha != nullptr);

    if (threaded_) {
        threaded_->hash_span(id, span, std::move(sha), std::move(on_hashed));
        return;
    }

    auto hashes = std::vector<tr_sha1_digest_t>{};
    auto const error = backend_->hash_span(id, span, *sha, hashes);
    std::move(on_hashed)(id, span, error, std::move(hashes), std::move(sha));
}

void LocalData::write(
    tr_torrent_id_t const id,
    tr_byte_span_t const byte_span,
    std::unique_ptr<BlockData> data,
    OnWrite on_write) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->write(id, byte_span, std::move(data), std::move(on_write));
        return;
    }

    auto const error = data != nullptr ? backend_->write(id, byte_span, *data) : tr_error::from_errno(EINVAL);

    if (on_write) {
        std::move(on_write)(id, byte_span, error);
    }
}

// Run an admin op as a barrier: wait for the ops in flight, run
// exclusively, and hold back the ops enqueued behind it (rule 3).
// With `file`, only the ops that touch that file count. `body` is the
// whole op. It calls the backend and delivers its own completion.
void LocalData::admin(tr_torrent_id_t const id, std::function<void()> body, std::optional<tr_file_index_t> const file)
{
    if (threaded_) {
        threaded_->barrier(id, std::move(body), file);
        return;
    }

    body();
}

void LocalData::close_torrent(tr_torrent_id_t const tor_id, OnClose on_close) // NOLINT(performance-unnecessary-value-param)
{
    admin(tor_id, [this, tor_id, on_close = std::move(on_close)] mutable {
        if (threaded_) {
            threaded_->close_torrent(tor_id);
        } else {
            backend_->close_torrent(tor_id);
        }
        if (on_close) {
            std::move(on_close)(tor_id);
        }
    });
}

void LocalData::close_file(
    tr_torrent_id_t const tor_id,
    tr_file_index_t const file_num,
    OnClose on_close) // NOLINT(performance-unnecessary-value-param)
{
    admin(
        tor_id,
        [this, tor_id, file_num, on_close = std::move(on_close)] mutable {
            if (threaded_) {
                threaded_->close_file(tor_id, file_num);
            } else {
                backend_->close_file(tor_id, file_num);
            }
            if (on_close) {
                std::move(on_close)(tor_id);
            }
        },
        file_num);
}

void LocalData::close_all()
{
    if (threaded_) {
        threaded_->drain_all();
    }

    backend_->close_all();
}

void LocalData::move(
    tr_torrent_id_t const id,
    MoveParent parent, // NOLINT(performance-unnecessary-value-param)
    OnMove on_move, // NOLINT(performance-unnecessary-value-param)
    OnPlaced on_placed) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->move(id, std::move(parent), std::move(on_move), std::move(on_placed));
        return;
    }

    // See Threaded::submit_disk_work().
    backend_->close_torrent(id);

    auto const target = parent();
    auto const placed = [&on_placed, id, &target] {
        if (on_placed) {
            on_placed(id, target.parent);
        }
    };
    auto const error = std::empty(target.parent) ? tr_error{} : backend_->move(id, target, placed);
    if (on_move) {
        on_move(id, target.parent, error);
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

    backend_->close_torrent(id);
    auto const error = backend_->remove(id, std::move(remove_func));
    if (on_remove) {
        on_remove(id, error);
    }
}

void LocalData::rename(
    tr_torrent_id_t const id,
    std::string_view const oldpath,
    std::string_view const newname,
    RenameCheck check, // NOLINT(performance-unnecessary-value-param)
    OnRename on_rename) // NOLINT(performance-unnecessary-value-param)
{
    if (threaded_) {
        threaded_->rename(id, std::string{ oldpath }, std::string{ newname }, std::move(check), std::move(on_rename));
        return;
    }

    auto error = check();
    if (!error) {
        backend_->close_torrent(id);
        error = backend_->rename(id, oldpath, newname);
    }
    on_rename(id, error);
}

void LocalData::shutdown()
{
    if (threaded_) {
        threaded_->shutdown();
        threaded_.reset();
    }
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

void LocalData::set_write_budget(uint64_t const bytes)
{
    write_budget_ = bytes;
    if (threaded_) {
        threaded_->set_retained_bytes(retained_bytes());
        threaded_->set_write_budget(bytes);
    }
}

size_t LocalData::retained_bytes() const noexcept
{
    return write_budget_ ? static_cast<size_t>(std::min<uint64_t>(MaxRetainedBytes, *write_budget_ / 2U)) : MaxRetainedBytes;
}

std::optional<uint64_t> LocalData::spare_write_bytes(uint64_t const requested) const noexcept
{
    if (!threaded_ || !write_budget_) {
        return {};
    }

    auto const in_flight = enqueued_write_bytes() + requested;
    return *write_budget_ - std::min(*write_budget_, in_flight);
}

void LocalData::set_workers_paused(bool const paused)
{
    if (threaded_) {
        threaded_->set_paused(paused);
    }
}

void LocalData::set_write_hold_bytes(uint64_t const bytes)
{
    write_hold_bytes_ = bytes;
    if (threaded_) {
        threaded_->set_write_hold_bytes(bytes);
    }
}

void LocalData::set_write_hold_time(std::chrono::milliseconds const hold_time)
{
    write_hold_time_ = hold_time;
    if (threaded_) {
        threaded_->set_write_hold_time(hold_time);
    }
}

struct detail::LocalDataTestAccess {
    static void start_threadless(
        LocalData& local_data,
        size_t const worker_count,
        uint32_t const seed,
        tr_open_files& open_files,
        LocalData::Marshal marshal,
        LocalData::DescriptorProvider provider)
    {
        TR_ASSERT(!local_data.threaded_);
        TR_ASSERT(worker_count != 0U);

        local_data.threaded_ = std::make_shared<LocalData::Threaded>(
            open_files,
            *local_data.board_,
            std::move(provider),
            std::move(marshal),
            worker_count,
            local_data.retained_bytes(),
            LocalData::Threaded::WriteSettings{
                .budget = local_data.write_budget_,
                .hold_bytes = local_data.write_hold_bytes_,
                .hold_time = local_data.write_hold_time_,
            },
            seed);
    }

    [[nodiscard]] static LocalData::Threaded* threaded(LocalData& local_data) noexcept
    {
        return local_data.threaded_.get();
    }
};

void detail::start_threadless(
    LocalData& local_data,
    size_t const worker_count,
    uint32_t const seed,
    tr_open_files& open_files,
    LocalData::Marshal marshal,
    LocalData::DescriptorProvider provider)
{
    LocalDataTestAccess::start_threadless(local_data, worker_count, seed, open_files, std::move(marshal), std::move(provider));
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

} // namespace tr
