// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t
#include <cstdint> // uintX_t
#include <deque>
#include <functional>
#include <iterator> // std::prev
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <small/vector.hpp>

#include "libtransmission/local-data.h"
#include "libtransmission/local-data-internal.h"

#include "libtransmission/block-data.h"
#include "libtransmission/block-info.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/disk-activity-board.h"
#include "libtransmission/error.h"
#include "libtransmission/inout.h"
#include "libtransmission/open-files.h"
#include "libtransmission/platform.h"
#include "libtransmission/profile.h"
#include "libtransmission/retained-blocks.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/timer.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/types.h"

namespace tr
{

/**
 * The threaded backend.
 *
 * Threading model:
 *
 * - Every public method runs on the session thread. Only the session
 *   thread touches the admission gate (`gate_`), so it needs no lock.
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
 * Reads: once admitted, a read is staged, and the staged reads go to
 * the workers together once the session thread finishes its current
 * event, so that the requests one pass issued can be merged before any
 * worker takes one.
 *
 * Scheduling: pending reads, and each file's pending writes, are drained
 * in (torrent, offset) order, one elevator sweep at a time, taking the
 * next batch of arrivals once the current sweep is empty. An op that
 * arrives during a sweep waits for the next one, so a requester that
 * keeps asking for the bytes just ahead of the workers can't hold them
 * there, and no op waits more than two sweeps.
 * A worker takes the sweep's first op along with the ops that continue
 * it and does the whole run with one call. That turns the swarm's
 * scattered block requests into sequential disk IO: reads of up to
 * MaxRunBytes, and writes of up to MaxWriteRunBytes.
 * A file takes one write at a time, and workers pass over a file that
 * another worker is writing. See WriteLanes.
 * A worker takes a hash turn, a run of reads, and a run of writes in
 * turn, skipping the kinds that have nothing waiting, so that a flood
 * of one kind can't starve the others. A hash can read a whole piece
 * from the disk, so a hash turn reads at most one; pieces whose blocks
 * are all in `retained_` share a turn. A span of a verify goes when
 * none of those waits, or after a few turns of them.
 *
 * Blocks that arrive one at a time would each cost a write call and a
 * worker wakeup, so admitted writes are held until the hold has enough
 * bytes or the first has waited long enough (see LocalData::WriteHold), and only
 * then handed to the workers. Fast traffic fills a hold quickly, and
 * slow traffic has few blocks to delay. An op that queues in the gate may
 * wait for held writes, so it ends the hold.
 *
 * A written block's buffer is kept in `retained_` so that the piece
 * hash can consume it instead of reading the piece back from disk.
 */
namespace
{

struct ReadOp {
    tr_byte_span_t span;
    LocalData::OnRead on_read;
};

struct TestOp {
    tr_piece_index_t piece;
    // the piece's bytes, for the gate
    tr_byte_span_t span;
    LocalData::OnTest on_test;
};

struct WriteOp {
    tr_byte_span_t span;
    std::unique_ptr<BlockData> data;
    LocalData::OnWrite on_write;
};

struct HashSpanOp {
    tr_byte_span_t span;
    std::unique_ptr<tr_sha1> sha;
    LocalData::OnHashSpan on_hashed;
};

struct ReadPieceHashesOp {
    std::string torrent_file;
    tr_sha1_digest_t info_hash;
    tr_piece_index_t piece_count;
    LocalData::OnPieceHashes on_read;
};

struct BarrierOp {
    // Runs exclusively on the session thread. True means it handed
    // disk work to an admin lane, and the barrier stays up until
    // that work calls finish_barrier().
    std::function<bool()> body;
    // The bytes the op touches. Absent, it touches the whole torrent.
    std::optional<tr_byte_span_t> span;
};

using QueuedOp = std::variant<ReadOp, TestOp, WriteOp, HashSpanOp, ReadPieceHashesOp, BarrierOp>;

// Implements rule 3 of LocalData's ordering contract.
// Session thread only; needs no lock.
class AdmissionGate
{
private:
    struct Gate {
        size_t n_holds = 0U;
        std::optional<BarrierOp> running_barrier;
        std::deque<QueuedOp> queue;
        // The data ops in flight. Writes never overlap one another, so
        // an ordered map keyed by begin finds an overlap in two lookups.
        // Hashes are few, and may overlap writes. Reads may duplicate
        // one another when two peers ask for the same block; each sits
        // in a reusable slot for O(1) start and finish.
        std::map<uint64_t, uint64_t> running_writes; // begin -> end
        std::vector<tr_byte_span_t> running_hashes;
        static auto constexpr NoReadSlot = ~size_t{};
        std::vector<tr_byte_span_t> running_reads;
        size_t free_read_head = NoReadSlot;
        size_t n_running_reads = 0U;

        [[nodiscard]] size_t n_running() const noexcept
        {
            return std::size(running_writes) + std::size(running_hashes) + n_running_reads;
        }
    };

public:
    using Dispatch = std::function<void(tr_torrent_id_t, QueuedOp&&)>;

    // Keeps `id`'s gate alive and holds barriers back until a batch of
    // completions finishes delivering, then advances the gate.
    class Hold
    {
    public:
        Hold(AdmissionGate& owner, tr_torrent_id_t const id)
            : owner_{ owner }
            , id_{ id }
            , gate_{ owner_.gate_of(id_) }
        {
            ++gate_.n_holds;
        }

        Hold(Hold const&) = delete;
        Hold(Hold&&) = delete;
        Hold& operator=(Hold const&) = delete;
        Hold& operator=(Hold&&) = delete;

        ~Hold()
        {
            TR_ASSERT(gate_.n_holds > 0U);
            --gate_.n_holds;
            owner_.advance(id_);
        }

        void end_read(size_t const slot) noexcept
        {
            TR_ASSERT(slot < std::size(gate_.running_reads));
            TR_ASSERT(gate_.n_running_reads > 0U);
            if (--gate_.n_running_reads == 0U) {
                gate_.running_reads.clear();
                gate_.free_read_head = Gate::NoReadSlot;
            } else {
                gate_.running_reads[slot] = { .begin = gate_.free_read_head, .end = 0U };
                gate_.free_read_head = slot;
            }
        }

        void end_write(tr_byte_span_t const span)
        {
            [[maybe_unused]] auto const n_erased = gate_.running_writes.erase(span.begin);
            TR_ASSERT(n_erased == 1U);
        }

        void end_hash(tr_byte_span_t const span)
        {
            auto& hashes = gate_.running_hashes;
            // find_if rather than find to avoid STL vectorized find bug in MSVC
            auto const it = std::ranges::find_if(hashes, [span](tr_byte_span_t const& hash) { return hash == span; });
            TR_ASSERT(it != std::end(hashes));
            hashes.erase(it);
        }

    private:
        AdmissionGate& owner_;
        tr_torrent_id_t id_;
        // Stable for Hold's lifetime: `gates_` is std::map and n_holds > 0 prevents erasure.
        Gate& gate_;
    };

    AdmissionGate(Dispatch dispatch, std::function<void()> on_write_blocked)
        : dispatch_{ std::move(dispatch) }
        , on_write_blocked_{ std::move(on_write_blocked) }
    {
    }

    // Every pending or running op holds an entry in its gate, and advance()
    // erases a gate once nothing is in flight, held, or queued, so an empty
    // map means idle.
    [[nodiscard]] bool idle() const noexcept
    {
        return std::empty(gates_);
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

    // Queue the op if a barrier blocks it or it must wait for a write,
    // else run it, then run whatever the gate allows next. Barriers
    // always queue; advance() is what grants them. True if the op queued.
    [[nodiscard]] bool submit(tr_torrent_id_t const id, QueuedOp&& op)
    {
        auto& gate = gates_[id];
        auto const span = span_of(op);
        auto const queued = std::holds_alternative<BarrierOp>(op) ||
            (span && (is_blocked(gate, *span) || waits_for_write(gate, op, *span)));
        if (queued) {
            gate.queue.emplace_back(std::move(op));
        } else {
            dispatch_(id, std::move(op));
        }

        advance(id);
        return queued;
    }

    // An admin op's last callback has run. Let the ops behind it go.
    void finish_barrier(tr_torrent_id_t const id)
    {
        gate_of(id).running_barrier.reset();
        advance(id);
    }

    [[nodiscard]] Hold hold(tr_torrent_id_t const id)
    {
        return { *this, id };
    }

    [[nodiscard]] bool overlaps_running_write(tr_torrent_id_t const id, tr_byte_span_t const span) const noexcept
    {
        auto const it = gates_.find(id);
        return it != std::end(gates_) && overlaps_running_write(it->second, span);
    }

    [[nodiscard]] size_t begin_read(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        auto& gate = gate_of(id);
        ++gate.n_running_reads;
        if (gate.free_read_head != Gate::NoReadSlot) {
            auto const slot = gate.free_read_head;
            gate.free_read_head = static_cast<size_t>(gate.running_reads[slot].begin);
            gate.running_reads[slot] = span;
            return slot;
        }
        gate.running_reads.emplace_back(span);
        return std::size(gate.running_reads) - 1U;
    }

    // A hash never overlaps a write in flight: a download hash starts only
    // after its piece's writes complete, and waits_for_write() holds back
    // any other. A write may overlap a hash in flight. When a piece
    // fails its hash, a block it shares with a neighbor is downloaded
    // again while the neighbor's hash may still be running. The torrent
    // drops that hash's result, since the neighbor no longer has the
    // block, and hashes the neighbor again once the new block lands.
    void begin_hash(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        auto& gate = gate_of(id);
        TR_ASSERT(!overlaps_running_write(gate, span));
        gate.running_hashes.emplace_back(span);
    }

    void begin_write(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        gate_of(id).running_writes.emplace(span.begin, span.end);
    }

    [[nodiscard]] bool has_write_waiters() const
    {
        return std::ranges::any_of(gates_, [](auto const& entry) {
            auto const& gate = entry.second;
            return !gate.running_barrier && !std::empty(gate.queue) && front_waits_for_write(gate);
        });
    }

private:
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

    // True if a read in flight covers any byte of `span`. Free slots hold
    // `end == 0` (the intrusive free-list link lives in `begin`), which never
    // overlaps any span.
    [[nodiscard]] static bool overlaps_running_read(Gate const& gate, tr_byte_span_t const span) noexcept
    {
        return std::ranges::any_of(gate.running_reads, [span](auto const& read) { return overlaps(read, span); });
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
    [[nodiscard]] static bool waits_for_write(Gate const& gate, QueuedOp const& op, tr_byte_span_t const span) noexcept
    {
        return !std::holds_alternative<WriteOp>(op) && overlaps_running_write(gate, span);
    }

    [[nodiscard]] static bool front_waits_for_write(Gate const& gate)
    {
        auto const& op = gate.queue.front();
        if (auto const* const barrier = std::get_if<BarrierOp>(&op); barrier != nullptr) {
            return barrier->span ? overlaps_running_write(gate, *barrier->span) : !std::empty(gate.running_writes);
        }

        auto const span = span_of(op);
        return span && waits_for_write(gate, op, *span);
    }

    // True if no op in flight touches the barrier's span and no completion
    // batch is still delivering callbacks.
    [[nodiscard]] static bool can_run(Gate const& gate, BarrierOp const& barrier) noexcept
    {
        if (gate.n_holds != 0U) {
            return false;
        }

        if (!barrier.span) {
            return gate.n_running() == 0U;
        }

        return !overlaps_running_write(gate, *barrier.span) && !overlaps_running_hash(gate, *barrier.span) &&
            !overlaps_running_read(gate, *barrier.span);
    }

    // The bytes a data op touches. Nothing for a barrier.
    [[nodiscard]] static std::optional<tr_byte_span_t> span_of(QueuedOp const& op) noexcept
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
            return test->span;
        }

        if (std::holds_alternative<ReadPieceHashesOp>(op)) {
            return tr_byte_span_t{};
        }

        return {};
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
                if (gate.n_running() == 0U && gate.n_holds == 0U) {
                    gates_.erase(it);
                }
                return;
            }

            if (front_waits_for_write(gate)) {
                on_write_blocked_();
                return;
            }

            if (auto* const barrier = std::get_if<BarrierOp>(&gate.queue.front()); barrier != nullptr) {
                if (!can_run(gate, *barrier)) {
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

            auto op = std::move(gate.queue.front());
            gate.queue.pop_front();
            dispatch_(id, std::move(op));
        }
    }

    [[nodiscard]] Gate& gate_of(tr_torrent_id_t const id)
    {
        auto const it = gates_.find(id);
        TR_ASSERT(it != std::end(gates_));
        return it->second;
    }

    Dispatch dispatch_;
    std::function<void()> on_write_blocked_;
    std::map<tr_torrent_id_t, Gate> gates_;
};

class ThreadedImpl final
    : public detail::ThreadedLocalData
    , public std::enable_shared_from_this<ThreadedImpl>
{
public:
    using BlockData = LocalData::BlockData;
    using OnRead = LocalData::OnRead;
    using OnTest = LocalData::OnTest;
    using OnHashSpan = LocalData::OnHashSpan;
    using OnWrite = LocalData::OnWrite;
    using MoveTarget = LocalData::MoveTarget;
    using MoveRequest = LocalData::MoveRequest;
    using RenameRequest = LocalData::RenameRequest;
    using OnRemove = LocalData::OnRemove;
    using OnClose = LocalData::OnClose;
    using OnCompletedFileClosed = LocalData::OnCompletedFileClosed;
    using OnFound = LocalData::OnFound;
    using OnPieceHashes = LocalData::OnPieceHashes;
    using Marshal = LocalData::Marshal;
    using DescriptorProvider = LocalData::DescriptorProvider;
    using Stats = LocalData::Stats;
    static auto constexpr MaxRunBytes = LocalData::max_hash_span_bytes();

    ThreadedImpl(
        tr_open_files& open_files,
        DiskActivityBoard& board,
        DescriptorProvider provider,
        Marshal marshal,
        size_t const n_workers,
        size_t const retained_bytes,
        LocalData::WriteHold const write_hold,
        std::optional<uint32_t> const threadless_seed,
        TimerMaker* const threadless_timers)
        : open_files_{ open_files }
        , board_{ board }
        , provider_{ std::move(provider) }
        , marshal_{ std::move(marshal) }
        , gate_{ [this](tr_torrent_id_t const id, QueuedOp&& op) { dispatch(id, std::move(op)); },
                 [this] { end_write_hold(); } }
        , hold_{ write_hold }
        , read_buf_pool_{ std::min(std::max(n_workers, size_t{ 1U }) * 2U, size_t{ 16U }) }
        , retained_{ retained_bytes }
    {
        if (threadless_seed) {
            // The session thread runs one write at a time.
            threadless_.emplace(n_workers, *threadless_seed, board_.add_write_slot());
            if (threadless_timers != nullptr) {
                threadless_->hold_timer = threadless_timers->create();
                auto* const timer = threadless_->hold_timer.get();
                timer->set_callback([this, timer] { on_hold_timer(*timer); });
            }
            return;
        }

        workers_.reserve(n_workers + 2U);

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

    ThreadedImpl(ThreadedImpl const&) = delete;
    ThreadedImpl(ThreadedImpl&&) = delete;
    ThreadedImpl& operator=(ThreadedImpl const&) = delete;
    ThreadedImpl& operator=(ThreadedImpl&&) = delete;

    // NOLINTNEXTLINE(bugprone-exception-escape): stop_workers() allocates
    ~ThreadedImpl() override
    {
        stop_workers();
    }

    void read(tr_torrent_id_t const id, tr_byte_span_t const span, OnRead on_read) override
    {
        if (cancel_reads_) {
            std::move(on_read)(id, span, tr_error::from_errno(ECANCELED), {});
            return;
        }

        submit(id, ReadOp{ .span = span, .on_read = std::move(on_read) });
    }

    void test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, OnTest on_test) override
    {
        auto const desc = provider_(id);
        if (!desc || piece >= desc->block_info.piece_count()) {
            std::move(on_test)(id, piece, tr_error::from_errno(EINVAL), {});
            return;
        }

        submit(
            id,
            TestOp{ .piece = piece, .span = desc->block_info.byte_span_for_piece(piece), .on_test = std::move(on_test) });
    }

    void hash_span(tr_torrent_id_t const id, tr_byte_span_t const span, std::unique_ptr<tr_sha1> sha, OnHashSpan on_hashed)
        override
    {
        submit(id, HashSpanOp{ .span = span, .sha = std::move(sha), .on_hashed = std::move(on_hashed) });
    }

    void write(tr_torrent_id_t const id, tr_byte_span_t const span, std::unique_ptr<BlockData> data, OnWrite on_write) override
    {
        if (!detail::is_valid_write(span, data.get())) {
            std::move(on_write)(id, span, tr_error::from_errno(EINVAL));
            return;
        }

        // Nothing to write, which succeeds as it does on the synchronous
        // backend. The gate keys a write by its first byte, so an empty
        // span would collide with the write that starts there.
        if (span.size() == 0U) {
            std::move(on_write)(id, span, tr_error{});
            return;
        }

        board_.queued_write_bytes.fetch_add(span.size(), std::memory_order_relaxed);
        submit(id, WriteOp{ .span = span, .data = std::move(data), .on_write = std::move(on_write) });
    }

    // The ops below are barriers on the whole torrent whose disk work runs
    // on an admin lane. They resolve paths through the descriptor, as the
    // data ops do, and touch torrent state only through their callbacks.

    void move(tr_torrent_id_t const id, MoveRequest request) override
    {
        auto body = [this, id, request = std::move(request)] mutable {
            auto target = request.parent();
            auto desc = provider_(id);
            if (std::empty(target.parent) || !desc) {
                if (request.on_done) {
                    request.on_done(id, target.parent, std::empty(target.parent) ? tr_error{} : tr_error::from_errno(EINVAL));
                }
                return false;
            }

            post_admin(
                short_lane_,
                [this,
                 desc = std::move(desc),
                 job = MoveJob{ .id = id,
                                .target = std::move(target),
                                .on_placed = std::move(request.on_placed),
                                .on_done = std::move(request.on_done) }] mutable {
                    exec_place(std::move(desc), std::move(job), false);
                },
                true);
            return true;
        };

        submit_disk_work(id, std::move(body));
    }

    void remove(tr_torrent_id_t const id, tr_torrent_remove_func remove_func, OnRemove on_remove) override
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
                    return detail::remove_files(board_, desc, remove_func);
                },
                [this, id, on_remove = std::move(on_remove)](tr_error const& error) { finish_remove(id, error, on_remove); },
                true);
            return true;
        };

        submit_disk_work(id, std::move(body));
    }

    void rename(tr_torrent_id_t const id, RenameRequest request) override
    {
        auto body = [this,
                     id,
                     oldpath = std::string{ request.oldpath },
                     newname = std::string{ request.newname },
                     check = std::move(request.check),
                     on_done = std::move(request.on_done)] mutable {
            auto desc = provider_(id);
            if (auto const rejected = desc ? check() : tr_error::from_errno(EINVAL); rejected) {
                on_done(id, rejected);
                return false;
            }

            run_on_short_lane(
                id,
                [this, desc = std::move(desc), oldpath = std::move(oldpath), newname = std::move(newname)] {
                    return detail::rename_on_disk(board_, desc, oldpath, newname);
                },
                [id, on_done = std::move(on_done)](tr_error const& error) { on_done(id, error); },
                true);
            return true;
        };

        submit_disk_work(id, std::move(body));
    }

    // The closes below are barriers. They take the files out of the pool
    // and leave the closing itself to the short lane.

    void close_torrent(tr_torrent_id_t const id, OnClose on_close, std::optional<tr_bitfield> sync_complete) override
    {
        auto body = [this, id, on_close = std::move(on_close), sync_complete = std::move(sync_complete)] mutable {
            auto files = open_files_.close_torrent(id);
            forget(id);

            auto sync = std::function<void()>{};
            if (auto desc = sync_complete ? provider_(id) : nullptr; desc) {
                sync = [desc = std::move(desc), complete = std::move(*sync_complete)] {
                    detail::sync_partial_suffixes_on_disk(*desc, complete);
                };
            }
            return close_barrier(id, std::move(files), std::move(sync), std::move(on_close));
        };

        submit(id, BarrierOp{ .body = std::move(body), .span = {} });
    }

    // A barrier on the file's bytes alone, or on the whole torrent if the
    // torrent has no such file.
    void close_file(tr_torrent_id_t const id, tr_file_index_t const file, OnClose on_close) override
    {
        auto body = [this, id, file, on_close = std::move(on_close)] mutable {
            return close_barrier(id, take_file_handle(id, file), {}, std::move(on_close));
        };

        submit(id, BarrierOp{ .body = std::move(body), .span = file_span_of(id, file) });
    }

    // close_file()'s barrier, held until the short lane has closed the
    // file and stripped its suffix.
    void close_completed_file(tr_torrent_id_t const id, tr_file_index_t const file, OnCompletedFileClosed on_closed) override
    {
        auto body = [this, id, file, on_closed = std::move(on_closed)] mutable {
            run_on_short_lane(
                id,
                [this, files = take_file_handle(id, file), desc = provider_(id), file] mutable {
                    close_handles_now(files);
                    return desc ? detail::sync_completed_file_on_disk(*desc, file) : time_t{};
                },
                [id, on_closed = std::move(on_closed)](time_t const mtime) { on_closed(id, mtime); },
                false);
            return true;
        };

        submit(id, BarrierOp{ .body = std::move(body), .span = file_span_of(id, file) });
    }

    // A barrier on no bytes, so it keeps its place among the torrent's
    // barriers and holds back no data op. The short lane runs its jobs in
    // order, so the barrier can end once the job is queued.
    void create_empty_files(tr_torrent_id_t const id) override
    {
        auto body = [this, id] {
            if (auto desc = provider_(id); desc) {
                post_admin(short_lane_, [desc = std::move(desc)] { detail::create_empty_files_on_disk(*desc); });
            }
            return false;
        };

        submit(id, BarrierOp{ .body = std::move(body), .span = tr_byte_span_t{} });
    }

    // A barrier on the whole torrent, up until the callback has run, so
    // that nothing changes where the files are first.
    void find_files(tr_torrent_id_t const id, bool const stop_at_first, OnFound on_found) override
    {
        auto body = [this, id, stop_at_first, on_found = std::move(on_found)] mutable {
            auto desc = provider_(id);
            if (!desc) {
                on_found(id, {});
                return false;
            }

            // `found` refers to `desc`, which the callback keeps alive
            run_on_short_lane(
                id,
                [desc, stop_at_first] { return detail::find_files(*desc, stop_at_first); },
                [id, desc, on_found = std::move(on_found)](auto const& found) { on_found(id, found); },
                false);
            return true;
        };

        submit(id, BarrierOp{ .body = std::move(body), .span = {} });
    }

    // Runs on the short lane as a data op on the gate, so whole-torrent barriers
    // such as close_torrent() wait for it before a removal unlinks the .torrent file.
    void read_piece_hashes(
        tr_torrent_id_t const id,
        std::string torrent_file,
        tr_sha1_digest_t const& info_hash,
        tr_piece_index_t const piece_count,
        OnPieceHashes on_read) override
    {
        submit(
            id,
            ReadPieceHashesOp{ .torrent_file = std::move(torrent_file),
                               .info_hash = info_hash,
                               .piece_count = piece_count,
                               .on_read = std::move(on_read) });
    }

    [[nodiscard]] bool admin_op_pending(tr_torrent_id_t const id) const override
    {
        return gate_.admin_op_pending(id);
    }

    // Drop the buffers kept for a torrent whose files are closed.
    void forget(tr_torrent_id_t const id)
    {
        retained_.forget(id);
    }

    // Cancel the reads that no worker has taken, then let the workers
    // finish the rest. Nothing holds a closing session's workers back.
    void begin_shutdown() override
    {
        cancel_reads();
        read_buf_pool_.clear();
        set_paused(false, true);
        set_write_hold({});
    }

    void cancel_reads()
    {
        cancel_reads_ = true;

        auto reads = std::exchange(staged_reads_, {});
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            reads_.drain_into(reads);
        }

        for (auto& read : reads) {
            auto const id = read.tor_id;
            auto hold = gate_.hold(id);
            hold.end_read(read.read_slot);
            std::move(read.on_read)(id, read.span, tr_error::from_errno(ECANCELED), {});
        }
    }

    // True once no op is queued, running, or waiting to be delivered.
    // File closes hold no gate, so the lanes and pending completions are checked too.
    [[nodiscard]] bool is_quiet() override
    {
        if (!gate_.idle()) {
            return false;
        }

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            if (n_admin_jobs_ != 0U) {
                return false;
            }
        }

        auto const lock = std::scoped_lock{ done_mutex_ };
        return std::empty(done_);
    }

    [[nodiscard]] Stats stats() const noexcept override
    {
        return {
            .write_runs = write_runs_.load(std::memory_order_relaxed),
            .blocks_written = blocks_written_.load(std::memory_order_relaxed),
            .hashes_from_buffers = hashes_from_buffers_.load(std::memory_order_relaxed),
            .hashes_from_disk = hashes_from_disk_.load(std::memory_order_relaxed),
            .read_runs = read_runs_.load(std::memory_order_relaxed),
            .blocks_read = blocks_read_.load(std::memory_order_relaxed),
        };
    }

    void set_paused(bool const paused, bool const lanes_too) override
    {
        // the session thread steps lanes and workers alike
        TR_ASSERT(!threadless_ || !paused || lanes_too);

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            paused_ = paused;
            lanes_paused_ = paused && lanes_too;
        }
        notify_all_threads();
        schedule_pump();
    }

    void set_retained_bytes(size_t const max_bytes) override
    {
        retained_.set_capacity(max_bytes);
    }

    // The writes held now go, and later ones are held by the new rule.
    void set_write_hold(LocalData::WriteHold const hold) override
    {
        auto wake_timer = false;
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            hold_ = hold;
            wake_timer = timing_hold_;
        }
        flush_staged(false);
        if (wake_timer) {
            work_cv_.notify_all();
        }
    }

    void end_write_hold() override
    {
        if (has_held_writes()) {
            flush_staged(false);
        }
    }

    void release_unused_memory() override
    {
        post_admin(short_lane_, &tr::platform::release_unused_memory);
    }

    [[nodiscard]] bool has_held_writes() const override
    {
        auto const lock = std::scoped_lock{ work_mutex_ };
        return holds_writes() && (!std::empty(staged_writes_) || !std::empty(held_writes_));
    }

    [[nodiscard]] bool has_unheld_writes() const override
    {
        auto const lock = std::scoped_lock{ work_mutex_ };
        return board_.queued_write_bytes.load(std::memory_order_relaxed) > held_write_bytes_;
    }

    // One thread does the next thing it would do. A worker takes a turn,
    // or runs the turn it took earlier. A lane runs its next job. The
    // thread is picked at random from those of `which` that have
    // something to do. False if none has, or if the threads are real.
    bool step(detail::DiskThread const which) override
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
                    if (waiting || !is_empty(threads.workers[i].turn)) {
                        ready.emplace_back(i);
                    }
                }
            }

            if ((which == Any || which == LongLane) && !std::empty(long_lane_.jobs)) {
                ready.emplace_back(n_workers);
            }

            if ((which == Any || which == ShortLane) && !std::empty(short_lane_.jobs)) {
                ready.emplace_back(n_workers + 1U);
            }
        }

        if (std::empty(ready)) {
            return false;
        }

        auto const pick = ready[threads.rng() % std::size(ready)];
        if (pick >= n_workers) {
            auto job = AdminLane::Job{};
            {
                auto const lock = std::scoped_lock{ work_mutex_ };
                job = take_job(pick == n_workers ? long_lane_ : short_lane_);
            }
            job();
            finish_admin_job();
        } else if (auto& worker = threads.workers[pick]; is_empty(worker.turn)) {
            auto const lock = std::scoped_lock{ work_mutex_ };
            worker.turn = take_turn(worker.next);
        } else {
            run_turn(std::exchange(worker.turn, {}), threads.scratch, threads.writeme, threads.write_slot);
        }

        return true;
    }

    // Do now what was left for the session thread to do later.
    void deliver() override
    {
        pump_done();
        flush_staged();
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

    struct MoveJob {
        tr_torrent_id_t id;
        MoveTarget target;
        decltype(MoveRequest::on_placed) on_placed;
        decltype(MoveRequest::on_done) on_done;
    };

    // Admin disk work, one job at a time per lane, each with its own
    // condition variable so short-lane jobs don't wake the long lane.
    struct AdminLane {
        using Job = std::function<void()>;

        std::deque<Job> jobs;
        std::condition_variable cv;
    };

    // Bounded pool of read buffers handed from workers to the session
    // thread. Reusing buffers avoids repeated cross-thread large allocations
    // and minor page faults on the read hot path.
    class ReadBufferPool
    {
    public:
        struct Buffer {
            std::unique_ptr<uint8_t[]> data; // NOLINT(modernize-avoid-c-arrays)
            size_t capacity = 0U;
        };

        explicit ReadBufferPool(size_t const max_cached) noexcept
            : max_cached_{ max_cached }
        {
            TR_ASSERT(max_cached_ > 0U);
        }

        [[nodiscard]] Buffer acquire(size_t const n_bytes)
        {
            if (n_bytes == 0U) {
                return {};
            }

            {
                auto const lock = std::scoped_lock{ mutex_ };
                auto best = std::end(pool_);
                for (auto it = std::begin(pool_); it != std::end(pool_); ++it) {
                    if (it->capacity >= n_bytes && (best == std::end(pool_) || it->capacity < best->capacity)) {
                        best = it;
                    }
                }
                if (best != std::end(pool_)) {
                    auto buf = std::move(*best);
                    *best = std::move(pool_.back());
                    pool_.pop_back();
                    return buf;
                }
            }

            static_assert(std::has_single_bit(MaxRunBytes) && MaxRunBytes >= TrBlockSize);
            TR_ASSERT(n_bytes <= MaxRunBytes);
            auto const alloc_bytes = std::bit_ceil(std::max(n_bytes, size_t{ TrBlockSize }));
            return {
                .data = std::make_unique_for_overwrite<uint8_t[]>(alloc_bytes), // NOLINT(modernize-avoid-c-arrays)
                .capacity = alloc_bytes,
            };
        }

        void release(Buffer buf)
        {
            if (!buf.data) {
                return;
            }

            auto const lock = std::scoped_lock{ mutex_ };
            if (std::size(pool_) < max_cached_) {
                pool_.emplace_back(std::move(buf));
                return;
            }

            // Replace the smallest cached buffer so the pool converges to
            // the active run size without keeping undersized slots. Swap
            // into the by-value parameter so any evicted buffer frees unlocked.
            auto const smallest = std::ranges::min_element(pool_, {}, &Buffer::capacity);
            if (smallest->capacity < buf.capacity) {
                std::swap(*smallest, buf);
            }
        }

        void clear()
        {
            auto drained = std::vector<Buffer>{};
            {
                auto const lock = std::scoped_lock{ mutex_ };
                drained.swap(pool_);
            }
        }

    private:
        size_t const max_cached_;
        std::mutex mutex_;
        std::vector<Buffer> pool_;
    };

    // A read the gate admitted, waiting for a worker.
    struct PendingRead {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_byte_span_t span;
        size_t read_slot;
        OnRead on_read;
    };

    // A write the gate admitted, waiting for a worker.
    struct PendingWrite {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_byte_span_t span;
        std::unique_ptr<BlockData> data;
        OnWrite on_write;
        // the file that holds the first byte. See WriteLanes.
        tr_file_index_t file = {};
        tr::profile::Stamp admitted = {};
    };

    // A piece hash the gate admitted, waiting for a worker.
    struct PendingTest {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        TestOp op;
        std::vector<RetainedBlocks::Block> blocks;
    };

    // A span of a verify the gate admitted, waiting for a worker.
    struct PendingHashSpan {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        HashSpanOp op;
    };

    template<typename Op>
    using Run = small::vector<Op, 1U>;

    // What a worker takes in one go: a run of piece hashes, a run of reads, a run
    // of writes, or a span of a verify.
    using Turn = std::variant<std::monostate, Run<PendingTest>, Run<PendingRead>, Run<PendingWrite>, PendingHashSpan>;

    [[nodiscard]] static constexpr bool is_empty(Turn const& turn) noexcept
    {
        return std::holds_alternative<std::monostate>(turn);
    }

    template<typename Op>
    [[nodiscard]] static constexpr bool compare_op(Op const& a, Op const& b) noexcept
    {
        return a.tor_id != b.tor_id ? a.tor_id < b.tor_id : a.span.begin < b.span.begin;
    }

    // A write run can take a whole hold of the default size. See tr_session's write hold.
    static auto constexpr MaxWriteRunBytes = size_t{ 16U * 1024U * 1024U };

    template<typename Op>
    static auto constexpr MaxRunBytesOf = std::is_same_v<Op, PendingWrite> ? MaxWriteRunBytes : MaxRunBytes;

    template<typename Op>
    [[nodiscard]] static size_t run_end(std::vector<Op> const& ops, size_t const first) noexcept
    {
        auto const tor_id = ops[first].tor_id;
        auto const* const desc = ops[first].desc.get();
        auto const begin = ops[first].span.begin;
        auto end = ops[first].span.end;

        auto last = first + 1U;
        while (last < std::size(ops)) {
            auto const& op = ops[last];
            if (op.tor_id != tor_id || op.desc.get() != desc || op.span.begin > end ||
                std::max(end, op.span.end) - begin > MaxRunBytesOf<Op>) {
                break;
            }
            end = std::max(end, op.span.end);
            ++last;
        }
        return last;
    }

    // Sorts a staged batch in disk order and returns 0, 1, or 2 (capped at 2)
    // runs take_run() will carve from it. Call with sole access to `ops`.
    template<typename Op>
    [[nodiscard]] static size_t prepare_staged(std::vector<Op>& ops)
    {
        if (std::size(ops) <= 1U) {
            return std::size(ops);
        }

        if (!std::ranges::is_sorted(ops, compare_op<Op>)) {
            std::ranges::sort(ops, compare_op<Op>);
        }

        return run_end(ops, 0U) == std::size(ops) ? 1U : 2U;
    }

    // Elevator queue for pending reads or writes. Guarded by work_mutex_.
    // Arriving ops land in `pending_` and swap into `sweep_` once the current
    // sweep finishes, sorting in disk order only when multiple batches merged.
    template<typename Op>
    class SweepQueue
    {
    public:
        [[nodiscard]] bool empty() const noexcept
        {
            return std::empty(sweep_) && std::empty(pending_);
        }

        // `batch` must already be sorted in `compare_op` order.
        void append(std::vector<Op>& batch)
        {
            if (std::empty(batch)) {
                return;
            }

            if (std::empty(pending_)) {
                pending_.swap(batch);
                pending_sorted_ = true;
                return;
            }

            auto const stays_sorted = pending_sorted_ && !compare_op(batch.front(), pending_.back());
            pending_.insert(
                std::end(pending_),
                std::make_move_iterator(std::begin(batch)),
                std::make_move_iterator(std::end(batch)));
            batch.clear();
            pending_sorted_ = stays_sorted;
        }

        void drain_into(std::vector<Op>& out)
        {
            out.reserve(std::size(out) + (std::size(sweep_) - cursor_) + std::size(pending_));
            for (auto i = cursor_; i < std::size(sweep_); ++i) {
                out.emplace_back(std::move(sweep_[i]));
            }
            sweep_.clear();
            cursor_ = 0U;
            for (auto& op : pending_) {
                out.emplace_back(std::move(op));
            }
            pending_.clear();
            pending_sorted_ = true;
        }

        // Take the sweep's first op, plus the ops in it that continue or
        // overlap that one. Writes never overlap, so a run of writes is
        // contiguous. Once the sweep is empty, `pending_` becomes the next one.
        [[nodiscard]] Run<Op> take_run()
        {
            if (std::empty(sweep_)) {
                if (std::empty(pending_)) {
                    return {};
                }
                sweep_.swap(pending_);
                auto const sorted = std::exchange(pending_sorted_, true);
                if (!sorted && std::size(sweep_) > 1U) {
                    std::ranges::sort(sweep_, compare_op<Op>);
                }
            }

            TR_ASSERT(cursor_ < std::size(sweep_));
            auto const first = cursor_;
            auto const last = run_end(sweep_, first);

            auto run = Run<Op>{};
            run.reserve(last - first);
            for (auto i = first; i < last; ++i) {
                run.emplace_back(std::move(sweep_[i]));
            }

            cursor_ = last;
            if (cursor_ == std::size(sweep_)) {
                sweep_.clear();
                cursor_ = 0U;
            }

            return run;
        }

    private:
        std::vector<Op> pending_;
        bool pending_sorted_ = true;
        std::vector<Op> sweep_;
        size_t cursor_ = 0U;
    };

    // Pending writes, in an elevator queue per file, and one write per
    // file at a time. Linux filesystems hold a file's inode lock through
    // each buffered write, and on Windows the descriptor's io_lock() does
    // the same, so a second worker writing a file would only wait for the
    // first, on Linux spinning in the kernel. A worker passes over a file
    // that another is writing and takes another file's run, or other work.
    // A block that runs past the end of its file goes with its first file.
    // Workers look for an idle file in (torrent, file) order, starting at
    // the last one taken, so each file waits at most one pass over the
    // others. Guarded by work_mutex_.
    class WriteLanes
    {
    public:
        // a torrent's file
        using Key = std::pair<tr_torrent_id_t, tr_file_index_t>;

        // True if take_run() has something to give.
        [[nodiscard]] bool has_ready() const noexcept
        {
            return std::size(lanes_) > n_busy_;
        }

        // `batch` must already be sorted in `compare_op` order.
        void append(std::vector<PendingWrite>& batch)
        {
            auto hint = std::end(lanes_);
            auto first = std::begin(batch);
            while (first != std::end(batch)) {
                auto const key = key_of(*first);
                auto const last = std::find_if(first, std::end(batch), [&key](auto const& op) { return key_of(op) != key; });
                segment_.assign(std::make_move_iterator(first), std::make_move_iterator(last));
                hint = lanes_.try_emplace(hint, key);
                hint->second.queue.append(segment_);
                ++hint;
                first = last;
            }
            batch.clear();
        }

        // Takes the next idle file's run. The file stays busy until finish().
        [[nodiscard]] Run<PendingWrite> take_run()
        {
            if (!has_ready()) {
                return {};
            }

            auto it = lanes_.lower_bound(next_);
            for (;;) {
                if (it == std::end(lanes_)) {
                    it = std::begin(lanes_);
                }
                if (!it->second.busy) {
                    break;
                }
                ++it;
            }

            it->second.busy = true;
            ++n_busy_;
            next_ = it->first;
            return it->second.queue.take_run();
        }

        // The file's write is done. True if more are waiting for it.
        bool finish(Key const& key)
        {
            auto const it = lanes_.find(key);
            TR_ASSERT(it != std::end(lanes_) && it->second.busy);
            it->second.busy = false;
            --n_busy_;
            if (it->second.queue.empty()) {
                lanes_.erase(it);
                return false;
            }
            return true;
        }

        [[nodiscard]] static Key key_of(PendingWrite const& op) noexcept
        {
            return { op.tor_id, op.file };
        }

    private:
        struct Lane {
            SweepQueue<PendingWrite> queue;
            bool busy = false;
        };

        // Each lane has writes queued, or one running, or both.
        std::map<Key, Lane> lanes_;
        size_t n_busy_ = 0U;
        Key next_;
        // reused by append()
        std::vector<PendingWrite> segment_;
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
        std::unique_ptr<Timer> hold_timer;
        // guarded by work_mutex_
        bool pump_scheduled = false;
    };

    // --- session-thread op admission

    // A move, removal, or rename counts as queued admin work while it
    // waits for its barrier. `body` hands the disk work to a lane with
    // `count_as_admin`, which counts it again before this count is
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

    // An op that queues may wait for a held write, so the hold ends.
    void submit(tr_torrent_id_t const id, QueuedOp&& op)
    {
        if (gate_.submit(id, std::move(op))) {
            flush_staged(false);
        }
    }

    void dispatch(tr_torrent_id_t const id, QueuedOp&& op)
    {
        if (auto* const read = std::get_if<ReadOp>(&op); read != nullptr) {
            TR_ASSERT(!gate_.overlaps_running_write(id, read->span));
            admit_read(id, std::move(*read));
        } else if (auto* const test = std::get_if<TestOp>(&op); test != nullptr) {
            admit_test(id, std::move(*test));
        } else if (auto* const hash = std::get_if<HashSpanOp>(&op); hash != nullptr) {
            admit_hash_span(id, std::move(*hash));
        } else if (auto* const read_hashes = std::get_if<ReadPieceHashesOp>(&op); read_hashes != nullptr) {
            admit_read_piece_hashes(id, std::move(*read_hashes));
        } else {
            admit_write(id, std::get<WriteOp>(std::move(op)));
        }
    }

    void finish_remove(tr_torrent_id_t const id, tr_error const& error, OnRemove const& on_remove)
    {
        forget(id);
        if (on_remove) {
            on_remove(id, error);
        }
    }

    // Stage the read for the workers.
    void admit_read(tr_torrent_id_t const id, ReadOp op)
    {
        auto const span = op.span;
        if (cancel_reads_) {
            std::move(op.on_read)(id, span, tr_error::from_errno(ECANCELED), {});
            return;
        }

        auto desc = provider_(id);
        if (!detail::is_valid_read(desc.get(), span)) {
            std::move(op.on_read)(id, span, tr_error::from_errno(EINVAL), {});
            return;
        }

        auto const read_slot = gate_.begin_read(id, span);

        auto const flush_scheduled = has_staged_ops();
        staged_reads_.emplace_back(
            PendingRead{
                .tor_id = id,
                .desc = std::move(desc),
                .span = span,
                .read_slot = read_slot,
                .on_read = std::move(op.on_read),
            });

        if (!flush_scheduled) {
            schedule_flush();
        }
    }

    void admit_read_piece_hashes(tr_torrent_id_t const id, ReadPieceHashesOp op)
    {
        auto const read_slot = gate_.begin_read(id, {});
        post_admin(short_lane_, [this, id, read_slot, op = std::move(op)] mutable {
            auto error = tr_error{};
            auto hashes = tr_torrent_metainfo::read_piece_hashes(op.torrent_file, op.info_hash, op.piece_count, &error);

            post_completion([this,
                             id,
                             read_slot,
                             error = std::move(error),
                             hashes = std::move(hashes),
                             on_read = std::move(op.on_read)] mutable {
                auto hold = gate_.hold(id);
                hold.end_read(read_slot);
                std::move(on_read)(id, error, std::move(hashes));
            });
        });
    }

    [[nodiscard]] bool has_staged_ops() const noexcept
    {
        return !std::empty(staged_reads_) || !std::empty(staged_writes_);
    }

    void schedule_flush()
    {
        marshal_([weak = weak_from_this()] {
            if (auto const self = weak.lock(); self) {
                self->flush_staged();
            }
        });
    }

    // Hand staged reads and writes to the workers. They wait until the
    // session thread is done with its current event so that ops issued in
    // one pass, from one peer or several, can be merged into larger runs.
    // Staged writes join the held ones, and all go unless `may_hold`.
    void flush_staged(bool const may_hold = true)
    {
        auto n_runs = prepare_staged(staged_reads_);

        auto had_backlog = false;
        auto new_deadline = std::optional<std::chrono::steady_clock::time_point>{};
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            had_backlog = has_ready_work();
            reads_.append(staged_reads_);

            auto const starts_hold = std::empty(held_writes_) && !std::empty(staged_writes_);
            if (starts_hold) {
                held_since_ = std::chrono::steady_clock::now();
            }
            for (auto const& write : staged_writes_) {
                held_write_bytes_ += write.span.size();
            }
            held_writes_.insert(
                std::end(held_writes_),
                std::make_move_iterator(std::begin(staged_writes_)),
                std::make_move_iterator(std::end(staged_writes_)));
            staged_writes_.clear();

            if (!std::empty(held_writes_) &&
                (!may_hold || !holds_writes() || hold_is_full() || hold_is_due() || gate_.has_write_waiters())) {
                n_runs += release_held();
            } else if (starts_hold) {
                new_deadline = hold_deadline();
            }
        }

        if (new_deadline && threadless_ && threadless_->hold_timer) {
            arm_hold_timer(*threadless_->hold_timer, *new_deadline);
        }

        if (n_runs == 0U) {
            // A worker times the new hold.
            if (new_deadline && !threadless_) {
                wake_one_worker();
            }
        } else if (!had_backlog && n_runs == 1U) {
            wake_one_worker();
        } else {
            wake_all_workers();
        }
    }

    // True if writes are held at all. Call with work_mutex_ held.
    [[nodiscard]] bool holds_writes() const noexcept
    {
        return hold_.bytes != 0U && hold_.time != std::chrono::milliseconds::zero();
    }

    // Call with work_mutex_ held.
    [[nodiscard]] bool hold_is_full() const noexcept
    {
        return held_write_bytes_ >= hold_.bytes;
    }

    // When the held writes go, if any are held. Call with work_mutex_ held.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> hold_deadline() const
    {
        if (std::empty(held_writes_)) {
            return {};
        }
        return held_since_ + hold_.time;
    }

    [[nodiscard]] bool hold_is_due() const
    {
        auto const deadline = hold_deadline();
        return deadline && *deadline <= std::chrono::steady_clock::now();
    }

    static void arm_hold_timer(Timer& timer, std::chrono::steady_clock::time_point const deadline)
    {
        auto const delay = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        timer.stop();
        timer.start_single_shot(std::max(delay, std::chrono::milliseconds{ 1 }));
    }

    void on_hold_timer(Timer& timer)
    {
        auto const deadline = [this] {
            auto const lock = std::scoped_lock{ work_mutex_ };
            return hold_deadline();
        }();
        if (deadline && *deadline <= std::chrono::steady_clock::now()) {
            schedule_pump();
        } else if (deadline) {
            arm_hold_timer(timer, *deadline);
        }
    }

    // Hands the held writes to the workers, and returns as many runs as
    // prepare_staged() does. Call with work_mutex_ held.
    size_t release_held()
    {
        auto const n_runs = prepare_staged(held_writes_);
        writes_.append(held_writes_);
        held_write_bytes_ = 0U;
        return n_runs;
    }

    void admit_test(tr_torrent_id_t const id, TestOp op)
    {
        auto desc = provider_(id);
        if (!desc) {
            std::move(op.on_test)(id, op.piece, tr_error::from_errno(EINVAL), {});
            return;
        }

        admit_hash(pending_tests_, PendingTest{ .tor_id = id, .desc = std::move(desc), .op = std::move(op), .blocks = {} });
    }

    void admit_hash_span(tr_torrent_id_t const id, HashSpanOp op)
    {
        auto desc = provider_(id);
        if (!detail::is_valid_hash_span(desc.get(), op.span)) {
            std::move(op.on_hashed)(id, op.span, tr_error::from_errno(EINVAL), {}, std::move(op.sha));
            return;
        }

        admit_hash(pending_hash_spans_, PendingHashSpan{ .tor_id = id, .desc = std::move(desc), .op = std::move(op) });
    }

    // Registers a hash of `pending.op.span` on the gate and hands it to the workers.
    template<typename Pending>
    void admit_hash(std::deque<Pending>& queue, Pending pending)
    {
        gate_.begin_hash(pending.tor_id, pending.op.span);

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            queue.push_back(std::move(pending));
        }
        wake_one_worker();
    }

    void admit_write(tr_torrent_id_t const id, WriteOp op)
    {
        auto const span = op.span;
        auto desc = provider_(id);

        // A write for a block still being written fails rather than
        // queuing under the same key: a dropped op would hold the gate
        // open forever.
        if (!desc || span.end > desc->block_info.total_size() || gate_.overlaps_running_write(id, span)) {
            board_.queued_write_bytes.fetch_sub(span.size(), std::memory_order_relaxed);
            std::move(op.on_write)(id, span, tr_error::from_errno(EINVAL));
            return;
        }

        gate_.begin_write(id, span);

        auto const file = desc->fpm->file_offset(span.begin).index;
        auto const flush_scheduled = has_staged_ops();
        staged_writes_.emplace_back(
            PendingWrite{
                .tor_id = id,
                .desc = std::move(desc),
                .span = span,
                .data = std::move(op.data),
                .on_write = std::move(op.on_write),
                .file = file,
            });

        if (!flush_scheduled) {
            schedule_flush();
        }
    }

    // Parks `fn` for the session thread to run. See Parked.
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
        auto done = std::exchange(done_scratch_, {});
        {
            auto const lock = std::scoped_lock{ done_mutex_ };
            std::swap(done, done_);
        }

        TR_PROFILE_SCOPE("storage.deliver_completions");
        for (auto const& completion : done) {
            completion->deliver();
        }
        done.clear();

        static auto constexpr MaxRetainedDoneCapacity = size_t{ 256U };
        if (done.capacity() <= MaxRetainedDoneCapacity && done.capacity() > done_scratch_.capacity()) {
            done_scratch_ = std::move(done);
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

        if (hold_is_due()) {
            auto const had_backlog = has_ready_work();
            auto const n_runs = release_held();
            if (n_runs > 1U) {
                work_cv_.notify_all();
            } else if (had_backlog) {
                work_cv_.notify_one();
            }
        }

        auto turn = Turn{};
        for (auto i = size_t{}; i < std::size(Kinds) && turns_ahead_of_verify_ < MaxTurnsAheadOfAVerify; ++i) {
            auto const kind = (next + i) % std::size(Kinds);
            switch (Kinds[kind]) {
            case Kind::Hash:
                if (!std::empty(pending_tests_)) {
                    turn.emplace<Run<PendingTest>>(take_tests());
                }
                break;

            case Kind::Reads:
                if (auto reads = reads_.take_run(); !std::empty(reads)) {
                    turn.emplace<Run<PendingRead>>(std::move(reads));
                }
                break;

            case Kind::Writes:
                if (auto writes = writes_.take_run(); !std::empty(writes)) {
                    turn.emplace<Run<PendingWrite>>(std::move(writes));
                }
                break;
            }

            if (!is_empty(turn)) {
                // the next turn starts with the kind after this one
                next = (kind + 1U) % std::size(Kinds);
                break;
            }
        }

        // only counted while a verify span waits, so zero when none does
        if (!std::empty(pending_hash_spans_)) {
            if (!is_empty(turn)) {
                ++turns_ahead_of_verify_;
            } else {
                turns_ahead_of_verify_ = 0U;
                turn.emplace<PendingHashSpan>(std::move(pending_hash_spans_.front()));
                pending_hash_spans_.pop_front();
            }
        }

        return turn;
    }

    // Pieces whose blocks are all retained share a turn, up to the size of
    // the write run that retained them. Only the first piece may read from disk.
    [[nodiscard]] Run<PendingTest> take_tests()
    {
        auto tests = Run<PendingTest>{};
        auto& first = pending_tests_.front();
        first.blocks = retained_.take(first.tor_id, first.op.piece);
        tests.emplace_back(std::move(first));
        pending_tests_.pop_front();

        if (std::empty(tests.front().blocks)) {
            return tests;
        }

        auto n_bytes = tests.front().op.span.size();
        while (!std::empty(pending_tests_) && n_bytes < MaxWriteRunBytes) {
            auto& pending = pending_tests_.front();
            auto const bytes = pending.op.span.size();
            if (bytes > MaxWriteRunBytes - n_bytes) {
                break;
            }
            auto blocks = retained_.take(pending.tor_id, pending.op.piece, false);
            if (std::empty(blocks)) {
                break;
            }
            pending.blocks = std::move(blocks);
            tests.emplace_back(std::move(pending));
            pending_tests_.pop_front();
            n_bytes += bytes;
        }
        return tests;
    }

    // True if take_turn() has something to give. Call with work_mutex_ held.
    [[nodiscard]] bool has_waiting_work() const
    {
        return has_ready_work() || hold_is_due();
    }

    [[nodiscard]] bool has_ready_work() const
    {
        return !std::empty(pending_tests_) || !reads_.empty() || writes_.has_ready() || !std::empty(pending_hash_spans_);
    }

    // The write into `key`'s file is done, so the file's next one may go.
    // The worker that wrote it comes back for it unless other work is
    // waiting. Then another worker is woken for it.
    void finish_write_lane(WriteLanes::Key const& key)
    {
        auto wake = false;
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            wake = writes_.finish(key) && (!std::empty(pending_tests_) || !reads_.empty() || !std::empty(pending_hash_spans_));
        }

        if (wake) {
            work_cv_.notify_one();
        }
    }

    void run_turn(
        Turn turn,
        std::vector<uint8_t>& scratch,
        std::vector<std::span<uint8_t const>>& writeme,
        DiskActivityBoard::WriteSlot& write_slot)
    {
        if (auto* const tests = std::get_if<Run<PendingTest>>(&turn); tests != nullptr) {
            for (auto& test : *tests) {
                exec_test(std::move(test), scratch);
            }
        } else if (auto* const reads = std::get_if<Run<PendingRead>>(&turn); reads != nullptr) {
            exec_read_run(std::move(*reads));
        } else if (auto* const writes = std::get_if<Run<PendingWrite>>(&turn); writes != nullptr) {
            exec_write_run(std::move(*writes), writeme, write_slot);
        } else if (auto* const hash_span = std::get_if<PendingHashSpan>(&turn); hash_span != nullptr) {
            exec_hash_span(std::move(*hash_span), scratch);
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
                        if (!is_empty(turn) || stopping_) {
                            break;
                        }
                    }

                    // One idle worker times the hold. See take_turn().
                    if (auto const deadline = hold_deadline(); deadline && !paused_ && !timing_hold_) {
                        timing_hold_ = true;
                        work_cv_.wait_until(lock, *deadline);
                        timing_hold_ = false;
                    } else {
                        work_cv_.wait(lock);
                    }
                }

                // If this worker was timing the hold, another takes over.
                if (!timing_hold_ && hold_deadline()) {
                    work_cv_.notify_one();
                }
            }

            if (is_empty(turn)) {
                return;
            }

            run_turn(std::move(turn), scratch, writeme, write_slot);
        }
    }

    // Takes a lane's next job, or nothing if none is waiting.
    // Call with work_mutex_ held.
    [[nodiscard]] static AdminLane::Job take_job(AdminLane& lane)
    {
        auto job = AdminLane::Job{};
        if (!std::empty(lane.jobs)) {
            job = std::move(lane.jobs.front());
            lane.jobs.pop_front();
        }
        return job;
    }

    void admin_main(AdminLane& lane)
    {
        for (;;) {
            auto job = AdminLane::Job{};

            {
                auto lock = std::unique_lock{ work_mutex_ };
                lane.cv.wait(lock, [this, &lane, &job] {
                    if (lanes_paused_) {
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

    // Enqueue a job on `lane`. With `count_as_admin`, it counts toward
    // queued_admin_count (moves, removals, and renames) until the lane starts it.
    void post_admin(AdminLane& lane, AdminLane::Job job, bool const count_as_admin = false)
    {
        if (count_as_admin) {
            board_.queued_admin_count.fetch_add(1U, std::memory_order_relaxed);
            job = [this, inner = std::move(job)] {
                board_.queued_admin_count.fetch_sub(1U, std::memory_order_relaxed);
                inner();
            };
        }

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            lane.jobs.emplace_back(std::move(job));
            ++n_admin_jobs_;
        }
        lane.cv.notify_one();
        schedule_pump();
    }

    // Wake the threads for the work just queued. With no threads, have
    // the session thread do it later instead. Every enqueue goes through
    // one of these, so that neither kind of backend misses the work.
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

    void notify_all_threads() noexcept
    {
        work_cv_.notify_all();
        long_lane_.cv.notify_one();
        short_lane_.cv.notify_one();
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

    [[nodiscard]] std::optional<tr_byte_span_t> file_span_of(tr_torrent_id_t const id, tr_file_index_t const file) const
    {
        if (auto const desc = provider_(id); desc && file < desc->files->file_count()) {
            return desc->fpm->byte_span_for_file(file);
        }
        return {};
    }

    [[nodiscard]] std::vector<tr_open_files::Handle> take_file_handle(tr_torrent_id_t const id, tr_file_index_t const file)
    {
        auto files = std::vector<tr_open_files::Handle>{};
        if (auto handle = open_files_.close_file(id, file); handle) {
            files.emplace_back(std::move(handle));
        }
        return files;
    }

    void close_handles_now(std::vector<tr_open_files::Handle>& files)
    {
        if (!std::empty(files)) {
            auto const posting = DiskActivityBoard::Posting{ board_, detail::make_disk_op(tr_disk_activity::Op::Kind::Close) };
            files.clear();
        }
    }

    void close_on_short_lane(std::vector<tr_open_files::Handle> files)
    {
        if (!std::empty(files)) {
            post_admin(short_lane_, [this, files = std::move(files)] mutable { close_handles_now(files); });
        }
    }

    // The end of a close's barrier body, which returns what this does.
    // Without `sync`, the barrier ends now and `on_close` runs at once.
    // With it, the barrier stays up while the short lane closes `files`
    // and runs `sync`, and `on_close` runs after that.
    [[nodiscard]] bool close_barrier(
        tr_torrent_id_t const id,
        std::vector<tr_open_files::Handle> files,
        std::function<void()> sync,
        OnClose on_close)
    {
        if (!sync) {
            close_on_short_lane(std::move(files));
            if (on_close) {
                on_close(id);
            }
            return false;
        }

        run_on_short_lane(
            id,
            [this, files = std::move(files), sync = std::move(sync)] mutable {
                close_handles_now(files);
                sync();
                return tr_error{};
            },
            // Analyzer false positive: `sync`, moved into the lambda above, still owns its closure.
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
            [id, on_close = std::move(on_close)](tr_error const& /*error*/) {
                if (on_close) {
                    on_close(id);
                }
            },
            false);
        return true;
    }

    // Do a barrier's disk work, deliver its result on the session thread,
    // and let the ops behind the barrier go.
    template<typename Work, typename Done>
    void run_on_short_lane(tr_torrent_id_t const id, Work work, Done done, bool const count_as_admin)
    {
        post_admin(
            short_lane_,
            [this, id, work = std::move(work), done = std::move(done)] mutable {
                post_completion([this, id, result = work(), done = std::move(done)] {
                    done(result);
                    gate_.finish_barrier(id);
                });
            },
            count_as_admin);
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
        auto leftovers = detail::place_files(board_, desc, job.target, error, may_copy ? nullptr : &needs_copy);
        if (needs_copy) {
            post_admin(
                long_lane_,
                [this, desc = std::move(desc), job = std::move(job)] mutable {
                    exec_place(std::move(desc), std::move(job), true);
                },
                true);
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

            post_admin(
                short_lane_,
                // NOLINTNEXTLINE(bugprone-exception-escape): falsely reports on MSVC STL's std::set move constructor
                [this, job = std::move(job), leftovers = std::move(*leftovers)] mutable {
                    detail::remove_leftovers(board_, leftovers, job.target);
                    post_completion([this, job = std::move(job)] { finish_move(job, {}); });
                },
                true);
        });
    }

    void finish_move(MoveJob const& job, tr_error const& error)
    {
        if (job.on_done) {
            job.on_done(job.id, job.target.parent, error);
        }
        gate_.finish_barrier(job.id);
    }

    void stop_workers()
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            stopping_ = true;
            paused_ = false;
            lanes_paused_ = false;
            release_held();
        }
        notify_all_threads();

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
        Run<PendingWrite> run,
        std::vector<std::span<uint8_t const>>& writeme,
        DiskActivityBoard::WriteSlot& write_slot)
    {
        TR_ASSERT(!std::empty(run));

#ifdef TR_ENABLE_BLOCK_PROFILING
        auto const& collector = tr::profile::Collector::instance();
        auto const trace_batch = collector.batches_enabled();
        auto queue_sum = int64_t{};
        auto queue_max = int64_t{};
        if (collector.enabled()) {
            for (auto const& op : run) {
                auto const wait_ns = op.admitted.elapsed_ns();
                tr::profile::record("storage.write_queue_wait", wait_ns);
                if (trace_batch) {
                    queue_sum += wait_ns;
                    queue_max = std::max(queue_max, wait_ns);
                }
            }
        }
#endif

        TR_PROFILE_SCOPE("storage.write_run");

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto const n_bytes = static_cast<size_t>(run.back().span.end - begin);

        // Adjacent blocks go to the disk as one write, straight from their buffers.
        writeme.clear();
        for (auto const& op : run) {
            writeme.emplace_back(std::span<uint8_t const>{ *op.data }.first(op.span.size()));
        }

#ifdef TR_ENABLE_BLOCK_PROFILING
        auto const write_start = trace_batch ? tr::profile::Clock::now() : tr::profile::Clock::time_point{};
#endif
        auto error = tr_error{};
        {
            auto const showing = DiskActivityBoard::WriteSlot::Showing{ write_slot, desc, n_bytes };
            error = tr_ioWrite(desc, open_files_, begin, writeme);
        }
#ifdef TR_ENABLE_BLOCK_PROFILING
        if (trace_batch) {
            auto const write_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tr::profile::Clock::now() - write_start)
                                      .count();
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
        finish_write_lane(WriteLanes::key_of(run.front()));

        board_.queued_write_bytes.fetch_sub(n_bytes, std::memory_order_relaxed);
        if (!error) {
            write_runs_.fetch_add(1U, std::memory_order_relaxed);
            blocks_written_.fetch_add(std::size(run), std::memory_order_relaxed);

            // Keep whole blocks for their piece's hash, since that's the unit the hash pulls.
            auto const& block_info = desc.block_info;
            auto items = small::vector<RetainedBlocks::StashItem, 64U>{};
            for (auto& op : run) {
                auto const block = block_info.byte_loc(op.span.begin).block;
                if (op.span == block_info.byte_span_for_block(block)) {
                    op.data->resize(static_cast<size_t>(op.span.size()));
                    items.emplace_back(RetainedBlocks::StashItem{ .block = block, .data = std::move(op.data) });
                }
            }
            if (!std::empty(items)) {
                retained_.stash_batch(run.front().tor_id, block_info, items);
            }
        }

        // Release descriptors and unretained buffers on the worker thread.
        for (auto& op : run) {
            op.desc.reset();
            op.data.reset();
        }

        post_completion([this, run = std::move(run), error = std::move(error)] mutable {
            auto const id = run.front().tor_id;

            // Each op stays registered until just before its own callback,
            // and `hold` keeps the gate from running barriers until the loop
            // ends. So no barrier a callback enqueues overtakes the rest.
            auto hold = gate_.hold(id);
            for (auto const& op : run) {
                hold.end_write(op.span);
                op.on_write(id, op.span, error);
            }
        });
    }

    void exec_read_run(Run<PendingRead> run)
    {
        TR_ASSERT(!std::empty(run));

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto end = run.front().span.end;
        for (auto i = size_t{ 1U }; i < std::size(run); ++i) {
            end = std::max(end, run[i].span.end);
        }

        // The run comes off the disk as one read into a single buffer, and
        // each request receives its slice. Requests may repeat or overlap
        // one another, and slicing serves those too. If a merged read
        // fails, each is read again into its slice on its own, so that one
        // missing file of several doesn't fail its neighbors.
        auto buf = read_buf_pool_.acquire(static_cast<size_t>(end - begin));
        // `buf` moves into the completion below, keeping this address.
        auto const slice = [base = buf.data.get(), begin](tr_byte_span_t const span) {
            return std::span{ base + (span.begin - begin), static_cast<size_t>(span.size()) };
        };

        auto error = tr_ioRead(desc, open_files_, begin, slice({ .begin = begin, .end = end }));
        auto errors = std::vector<tr_error>{};
        if (!error) {
            read_runs_.fetch_add(1U, std::memory_order_relaxed);
            blocks_read_.fetch_add(std::size(run), std::memory_order_relaxed);
        } else if (std::size(run) > 1U) {
            errors.reserve(std::size(run));
            auto n_ok = uint64_t{};
            for (auto const& op : run) {
                if (!errors.emplace_back(tr_ioRead(desc, open_files_, op.span.begin, slice(op.span)))) {
                    ++n_ok;
                }
            }

            read_runs_.fetch_add(n_ok, std::memory_order_relaxed);
            blocks_read_.fetch_add(n_ok, std::memory_order_relaxed);
        }

        for (auto& op : run) {
            op.desc.reset();
        }

        post_completion([this,
                         run = std::move(run),
                         buf = std::move(buf),
                         error = std::move(error),
                         errors = std::move(errors),
                         slice] mutable {
            auto const id = run.front().tor_id;

            // As with writes, `hold` keeps barriers from overtaking the rest.
            auto hold = gate_.hold(id);
            for (auto i = size_t{}; i < std::size(run); ++i) {
                auto& op = run[i];
                auto const& op_error = std::empty(errors) ? error : errors[i];
                hold.end_read(op.read_slot);
                auto const data = op_error ? std::span<uint8_t const>{} : slice(op.span);
                std::move(op.on_read)(id, op.span, op_error, data);
            }
            read_buf_pool_.release(std::move(buf));
        });
    }

    void exec_hash_span(PendingHashSpan pending, std::vector<uint8_t>& scratch)
    {
        TR_PROFILE_SCOPE("storage.hash_span");
        auto& op = pending.op;
        auto hashes = std::vector<tr_sha1_digest_t>{};
        auto error = detail::hash_span_from_disk(*pending.desc, open_files_, op.span, scratch, *op.sha, hashes);

        post_completion(
            [this, id = pending.tor_id, op = std::move(op), error = std::move(error), hashes = std::move(hashes)] mutable {
                auto hold = gate_.hold(id);
                hold.end_hash(op.span);
                std::move(op.on_hashed)(id, op.span, error, std::move(hashes), std::move(op.sha));
            });
    }

    // `blocks` holds each of the piece's blocks, whole, as RetainedBlocks::take() returns them.
    [[nodiscard]] static tr_sha1_digest_t hash_retained_piece(
        tr_block_info const& block_info,
        tr_piece_index_t const piece,
        std::span<RetainedBlocks::Block const> const blocks)
    {
        auto const piece_span = block_info.byte_span_for_piece(piece);
        auto const [first_block, end_block] = block_info.block_span_for_piece(piece);
        TR_ASSERT(std::size(blocks) == end_block - first_block);

        auto sha = tr_sha1{};
        for (auto i = size_t{}; i < std::size(blocks); ++i) {
            auto const block_span = block_info.byte_span_for_block(static_cast<tr_block_index_t>(first_block + i));
            auto const& data = *blocks[i];
            TR_ASSERT(std::size(data) == block_span.size());

            // The piece's first and last blocks may straddle its edges.
            auto const begin = std::max(block_span.begin, piece_span.begin);
            auto const end = std::min(block_span.end, piece_span.end);
            sha.add(std::span{ data }.subspan(static_cast<size_t>(begin - block_span.begin), static_cast<size_t>(end - begin)));
        }
        return sha.finish();
    }

    void exec_test(PendingTest pending, std::vector<uint8_t>& scratch)
    {
        TR_PROFILE_SCOPE("storage.test_piece");
        auto& op = pending.op;
        auto hash = tr_sha1_digest_t{};
        auto error = tr_error{};

        if (!std::empty(pending.blocks)) {
            TR_PROFILE_SCOPE("storage.hash_retained_buffers");
            hash = hash_retained_piece(pending.desc->block_info, op.piece, pending.blocks);
            hashes_from_buffers_.fetch_add(1U, std::memory_order_relaxed);
        } else {
            error = tr_ioRecalculateHash(*pending.desc, open_files_, op.piece, hash, scratch);
            hashes_from_disk_.fetch_add(1U, std::memory_order_relaxed);
        }

        pending.desc.reset();

        post_completion([this, id = pending.tor_id, op = std::move(op), error = std::move(error), hash] mutable {
            auto hold = gate_.hold(id);
            hold.end_hash(op.span);
            std::move(op.on_test)(id, op.piece, error, !error ? std::optional<tr_sha1_digest_t>{ hash } : std::nullopt);
        });
    }

    // --- session-thread state

    tr_open_files& open_files_;
    DiskActivityBoard& board_;
    DescriptorProvider provider_;
    Marshal marshal_;

    AdmissionGate gate_;

    // Reads and writes waiting for flush_staged().
    std::vector<PendingRead> staged_reads_;
    std::vector<PendingWrite> staged_writes_;

    // Set by cancel_reads(). Reads admitted afterwards fail at once.
    bool cancel_reads_ = false;

    // --- state shared with the workers

    mutable std::mutex work_mutex_;
    std::condition_variable work_cv_;

    // Admin disk work has two threads of its own, so that it holds up no
    // data op.
    //
    // The long lane places the files of the moves that have to copy from
    // another filesystem, one move at a time: concurrent copies only make
    // a disk seek.
    AdminLane long_lane_;
    // The short lane does everything else: moves that only rename,
    // renames, removals, clearing a move's old location, closing files,
    // creating empty ones, looking for a torrent's files, and releasing
    // unused memory. On the long lane each of those would wait behind
    // other torrents' whole copies.
    AdminLane short_lane_;
    // admin jobs posted and not yet finished, on both lanes
    size_t n_admin_jobs_ = 0U;

    std::deque<PendingTest> pending_tests_;
    // spans of verifies, which wait their turn after other work. See take_turn().
    std::deque<PendingHashSpan> pending_hash_spans_;
    // turns taken while a verify span waited. See take_turn().
    size_t turns_ahead_of_verify_ = 0U;
    SweepQueue<PendingRead> reads_;
    WriteLanes writes_;
    // Admitted writes that wait for the hold to end. See flush_staged().
    std::vector<PendingWrite> held_writes_;
    uint64_t held_write_bytes_ = 0U;
    std::chrono::steady_clock::time_point held_since_;
    LocalData::WriteHold hold_;
    // An idle worker waits for the hold's deadline. See worker_main().
    bool timing_hold_ = false;
    bool stopping_ = false;
    bool paused_ = false;
    bool lanes_paused_ = false;

    ReadBufferPool read_buf_pool_;

    std::mutex done_mutex_;
    std::vector<std::unique_ptr<Parked>> done_;
    std::vector<std::unique_ptr<Parked>> done_scratch_;

    RetainedBlocks retained_;

    std::atomic<uint64_t> write_runs_ = 0U;
    std::atomic<uint64_t> blocks_written_ = 0U;
    std::atomic<uint64_t> hashes_from_buffers_ = 0U;
    std::atomic<uint64_t> hashes_from_disk_ = 0U;
    std::atomic<uint64_t> read_runs_ = 0U;
    std::atomic<uint64_t> blocks_read_ = 0U;

    std::vector<std::thread> workers_;
    std::optional<Threadless> threadless_;
};

} // namespace

std::shared_ptr<detail::ThreadedLocalData> detail::ThreadedLocalData::create(
    tr_open_files& open_files,
    DiskActivityBoard& board,
    LocalData::DescriptorProvider provider,
    LocalData::Marshal marshal,
    size_t const n_workers,
    size_t const retained_bytes,
    LocalData::WriteHold const write_hold,
    std::optional<uint32_t> const threadless_seed,
    TimerMaker* const threadless_timers)
{
    return std::make_shared<ThreadedImpl>(
        open_files,
        board,
        std::move(provider),
        std::move(marshal),
        n_workers,
        retained_bytes,
        write_hold,
        threadless_seed,
        threadless_timers);
}

} // namespace tr
