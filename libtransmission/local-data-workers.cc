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
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/local-data.h"
#include "libtransmission/local-data-internal.h"

#include "libtransmission/block-info.h"
#include "libtransmission/constants.h"
#include "libtransmission/crypto-utils.h"
#include "libtransmission/disk-activity-board.h"
#include "libtransmission/error.h"
#include "libtransmission/inout.h"
#include "libtransmission/log.h"
#include "libtransmission/open-files.h"
#include "libtransmission/profile.h"
#include "libtransmission/retained-blocks.h"
#include "libtransmission/storage-descriptor.h"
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
 * A worker takes the sweep's first op along with the ops that continue
 * it and does the whole run with one call. That turns the swarm's
 * scattered block requests into sequential disk IO of up to MaxRunBytes.
 * A worker takes a piece hash, a run of reads, and a run of writes in
 * turn, skipping the kinds that have nothing waiting, so that a flood
 * of one kind can't starve the others. A hash can read a whole piece
 * from the disk, which is why it gets no more than its turn. A span of
 * a verify goes when none of those waits, or after a few turns of them.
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

struct BarrierOp {
    // Runs exclusively on the session thread. True means it handed
    // disk work to an admin lane, and the barrier stays up until
    // that work calls finish_barrier().
    std::function<bool()> body;
    // The bytes the op touches. Absent, it touches the whole torrent.
    std::optional<tr_byte_span_t> span;
};

using QueuedOp = std::variant<ReadOp, TestOp, WriteOp, HashSpanOp, BarrierOp>;

// Implements rule 3 of LocalData's ordering contract.
// Session thread only; needs no lock.
class AdmissionGate
{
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
        {
            ++owner_.gate_of(id_).n_holds;
        }

        Hold(Hold const&) = delete;
        Hold(Hold&&) = delete;
        Hold& operator=(Hold const&) = delete;
        Hold& operator=(Hold&&) = delete;

        ~Hold()
        {
            auto& gate = owner_.gate_of(id_);
            TR_ASSERT(gate.n_holds > 0U);
            --gate.n_holds;
            owner_.advance(id_);
        }

    private:
        AdmissionGate& owner_;
        tr_torrent_id_t id_;
    };

    AdmissionGate(LocalData::DescriptorProvider const& provider, Dispatch dispatch)
        : provider_{ provider }
        , dispatch_{ std::move(dispatch) }
    {
    }

    [[nodiscard]] bool has_gate(tr_torrent_id_t const id) const noexcept
    {
        return gates_.contains(id);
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

    void log_busy() const
    {
        for (auto const& [id, gate] : gates_) {
            tr_logAddWarn(
                fmt::format(
                    "Still waiting for disk IO on torrent {id}: {running} running, {queued} queued",
                    fmt::arg("id", id),
                    fmt::arg("running", gate.n_running() + (gate.running_barrier ? 1U : 0U)),
                    fmt::arg("queued", std::size(gate.queue))));
        }
    }

    // Queue the op if a barrier blocks it or it must wait for a write,
    // else run it, then run whatever the gate allows next. Barriers
    // always queue; advance() is what grants them.
    void submit(tr_torrent_id_t const id, QueuedOp&& op)
    {
        auto& gate = gates_[id];
        auto const span = span_of(id, op);
        if (std::holds_alternative<BarrierOp>(op) || (span && (is_blocked(gate, *span) || waits_for_write(gate, op, *span)))) {
            gate.queue.emplace_back(std::move(op));
        } else {
            dispatch_(id, std::move(op));
        }

        advance(id);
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

    void begin_read(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        gates_[id].running_reads.emplace(span.begin, span.end);
    }

    void end_read(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        auto& reads = gate_of(id).running_reads;
        auto const it = reads.find({ span.begin, span.end });
        TR_ASSERT(it != std::end(reads));
        if (it != std::end(reads)) {
            reads.erase(it);
        }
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

    void end_hash(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        auto& hashes = gate_of(id).running_hashes;
        // find_if rather than find to avoid STL vectorized find bug in MSVC
        auto const it = std::ranges::find_if(hashes, [span](tr_byte_span_t const& hash) { return hash == span; });
        TR_ASSERT(it != std::end(hashes));
        hashes.erase(it);
    }

    void begin_write(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        gate_of(id).running_writes.emplace(span.begin, span.end);
    }

    void end_write(tr_torrent_id_t const id, tr_byte_span_t const span)
    {
        [[maybe_unused]] auto const n_erased = gate_of(id).running_writes.erase(span.begin);
        TR_ASSERT(n_erased == 1U);
    }

private:
    struct Gate {
        size_t n_holds = 0U;
        std::optional<BarrierOp> running_barrier;
        std::deque<QueuedOp> queue;
        // The data ops in flight. Writes never overlap one another, so
        // an ordered map keyed by begin finds an overlap in two lookups.
        // Hashes are few, and may overlap writes. Reads may duplicate
        // one another when two peers ask for the same block.
        std::map<uint64_t, uint64_t> running_writes; // begin -> end
        std::vector<tr_byte_span_t> running_hashes;
        std::multiset<std::pair<uint64_t, uint64_t>> running_reads; // (begin, end)

        [[nodiscard]] size_t n_running() const noexcept
        {
            return std::size(running_writes) + std::size(running_hashes) + std::size(running_reads);
        }
    };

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
    [[nodiscard]] static bool waits_for_write(Gate const& gate, QueuedOp const& op, tr_byte_span_t const span) noexcept
    {
        return !std::holds_alternative<WriteOp>(op) && overlaps_running_write(gate, span);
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

    // The bytes a data op touches. Nothing for a barrier, or for a hash
    // whose torrent is gone.
    [[nodiscard]] std::optional<tr_byte_span_t> span_of(tr_torrent_id_t const id, QueuedOp const& op) const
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

            if (auto const span = span_of(id, gate.queue.front()); span && waits_for_write(gate, gate.queue.front(), *span)) {
                return; // that write's completion calls advance() again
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

    LocalData::DescriptorProvider const& provider_;
    Dispatch dispatch_;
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
        std::optional<uint32_t> const threadless_seed = {})
        : open_files_{ open_files }
        , board_{ board }
        , provider_{ std::move(provider) }
        , marshal_{ std::move(marshal) }
        , gate_{ provider_, [this](tr_torrent_id_t const id, QueuedOp&& op) { dispatch(id, std::move(op)); } }
        , retained_{ retained_bytes }
    {
        if (threadless_seed) {
            // The session thread runs one write at a time.
            threadless_.emplace(n_workers, *threadless_seed, board_.add_write_slot());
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
        auto op = ReadOp{ .span = span, .on_read = std::move(on_read) };

        // A torrent with nothing in flight has no gate and no barrier to
        // wait for. Skip creating a gate for a read the page cache answers,
        // or for one that cancel_reads() fails.
        if (!gate_.has_gate(id) || cancel_reads_) {
            admit_read(id, std::move(op));
            return;
        }

        gate_.submit(id, std::move(op));
    }

    void test_piece(tr_torrent_id_t const id, tr_piece_index_t const piece, OnTest on_test) override
    {
        gate_.submit(id, TestOp{ .piece = piece, .on_test = std::move(on_test) });
    }

    void hash_span(tr_torrent_id_t const id, tr_byte_span_t const span, std::unique_ptr<tr_sha1> sha, OnHashSpan on_hashed)
        override
    {
        gate_.submit(id, HashSpanOp{ .span = span, .sha = std::move(sha), .on_hashed = std::move(on_hashed) });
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
        gate_.submit(id, WriteOp{ .span = span, .data = std::move(data), .on_write = std::move(on_write) });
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

    // The two closes below are barriers. They take the files out of the
    // pool and leave the closing itself to the short lane. See close_barrier().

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

        gate_.submit(id, BarrierOp{ .body = std::move(body), .span = {} });
    }

    // A barrier on the file's bytes alone, or on the whole torrent if the
    // torrent has no such file.
    void close_file(tr_torrent_id_t const id, tr_file_index_t const file, OnClose on_close, bool const strip_partial_suffix)
        override
    {
        auto body = [this, id, file, on_close = std::move(on_close), strip_partial_suffix] mutable {
            auto files = take_file_handle(id, file);

            auto sync = std::function<void()>{};
            if (auto desc = strip_partial_suffix ? provider_(id) : nullptr; desc && file < desc->files.file_count()) {
                sync = [desc = std::move(desc), file] {
                    detail::sync_partial_suffix_on_disk(*desc, file, true);
                };
            }
            return close_barrier(id, std::move(files), std::move(sync), std::move(on_close));
        };

        gate_.submit(id, BarrierOp{ .body = std::move(body), .span = file_span_of(id, file) });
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

    // Block until every op in flight, and every op those completions
    // enqueue, has been delivered. On return the gates are idle.
    void drain_all() override
    {
        // A lost callback would hang this forever. Say what is still busy.
        static auto constexpr WarnInterval = std::chrono::seconds{ 10 };
        auto next_warning = std::chrono::steady_clock::now() + WarnInterval;

        for (;;) {
            // The marshaled flush can't run while this blocks the session
            // thread, and the completions just delivered may have staged
            // ops of their own.
            pump_done();
            flush_staged();

            if (gate_.idle()) {
                return;
            }

            if (threadless_) {
                // No thread will finish anything, so do the work here.
                if (!step(detail::DiskThread::Any)) {
                    // Nothing is left to run or deliver, so an op was lost.
                    // Only tests get here. Fail them in every build type:
                    // on real threads, the same bug hangs.
                    gate_.log_busy();
                    fmt::print(stderr, "Lost a disk IO op: the gates are busy, and no work is left to run or deliver\n");
                    std::abort();
                }
                continue;
            }

            if (auto const now = std::chrono::steady_clock::now(); now >= next_warning) {
                gate_.log_busy();
                next_warning = now + WarnInterval;
            }

            auto lock = std::unique_lock{ done_mutex_ };
            done_cv_.wait_until(lock, next_warning, [this] { return !std::empty(done_); });
        }
    }

    // Cancel the reads that no worker has taken, then let the workers
    // finish the rest. Nothing holds a closing session's workers back.
    void begin_shutdown() override
    {
        cancel_reads();
        set_paused(false);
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
            auto const hold = gate_.hold(id);
            gate_.end_read(id, read.span);
            std::move(read.on_read)(id, read.span, tr_error::from_errno(ECANCELED), {});
        }
    }

    // True once no op is queued, running, or waiting to be delivered.
    // A file close holds no gate, so the lanes are checked too.
    [[nodiscard]] bool is_quiet() override
    {
        if (!gate_.idle()) {
            return false;
        }

        auto const lock = std::scoped_lock{ work_mutex_ };
        return n_admin_jobs_ == 0U;
    }

    [[nodiscard]] Stats stats() const noexcept override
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

    void set_paused(bool const paused) override
    {
        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            paused_ = paused;
        }
        wake_all_workers();
        wake_lanes();
    }

    void set_retained_bytes(size_t const max_bytes) override
    {
        retained_.set_capacity(max_bytes);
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
            run_turn(std::exchange(worker.turn, {}), threads.scratch, threads.write_slot);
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

    // Admin disk work, one job at a time per lane.
    using AdminLane = std::deque<std::function<void()>>;

    // A read the page cache couldn't answer, waiting for a worker.
    struct PendingRead {
        tr_torrent_id_t tor_id;
        std::shared_ptr<StorageDescriptor const> desc;
        tr_byte_span_t span;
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

    // What a worker takes in one go: a piece hash, a run of reads, a run
    // of writes, or a span of a verify.
    struct Turn {
        std::optional<PendingTest> test;
        std::vector<PendingRead> reads;
        std::vector<PendingWrite> writes;
        std::optional<PendingHashSpan> hash_span;

        [[nodiscard]] bool empty() const noexcept
        {
            return !test && std::empty(reads) && std::empty(writes) && !hash_span;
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
        gate_.submit(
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

    void dispatch(tr_torrent_id_t const id, QueuedOp&& op)
    {
        if (auto* const read = std::get_if<ReadOp>(&op); read != nullptr) {
            TR_ASSERT(!gate_.overlaps_running_write(id, read->span));
            admit_read(id, std::move(*read));
        } else if (auto* const test = std::get_if<TestOp>(&op); test != nullptr) {
            admit_test(id, std::move(*test));
        } else if (auto* const hash = std::get_if<HashSpanOp>(&op); hash != nullptr) {
            admit_hash_span(id, std::move(*hash));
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

    // Answer the read from the page cache if that needs no disk access.
    // Otherwise stage it for the workers.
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

        auto data = BlockData{};
        data.resize(static_cast<size_t>(span.size()));
        if (tr_ioReadCached(*desc, open_files_, span.begin, std::span{ data.data(), data.size() })) {
            cached_reads_.fetch_add(1U, std::memory_order_relaxed);
            std::move(op.on_read)(id, span, tr_error{}, std::span<uint8_t const>{ data.data(), data.size() });
            return;
        }

        gate_.begin_read(id, span);

        auto const flush_scheduled = has_staged_ops();
        staged_reads_.emplace(
            OpKey{ .tor_id = id, .begin = span.begin },
            PendingRead{
                .tor_id = id,
                .desc = std::move(desc),
                .span = span,
                .on_read = std::move(op.on_read),
            });

        if (!flush_scheduled) {
            schedule_flush();
        }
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
    void flush_staged()
    {
        auto const n_staged = std::size(staged_reads_) + std::size(staged_writes_);
        if (n_staged == 0U) {
            return;
        }

        {
            auto const lock = std::scoped_lock{ work_mutex_ };
            pending_reads_.merge(staged_reads_);
            pending_writes_.merge(staged_writes_);
            TR_ASSERT(std::empty(staged_writes_));
        }

        if (n_staged == 1U) {
            wake_one_worker();
        } else {
            wake_all_workers();
        }
    }

    void admit_test(tr_torrent_id_t const id, TestOp op)
    {
        auto desc = provider_(id);
        if (!desc || op.piece >= desc->block_info.piece_count()) {
            std::move(op.on_test)(id, op.piece, tr_error::from_errno(EINVAL), {});
            return;
        }

        auto const span = desc->block_info.byte_span_for_piece(op.piece);
        admit_hash(
            id,
            span,
            pending_tests_,
            PendingTest{ .tor_id = id, .desc = std::move(desc), .piece = op.piece, .on_test = std::move(op.on_test) });
    }

    void admit_hash_span(tr_torrent_id_t const id, HashSpanOp op)
    {
        auto desc = provider_(id);
        if (!detail::is_valid_hash_span(desc.get(), op.span)) {
            std::move(op.on_hashed)(id, op.span, tr_error::from_errno(EINVAL), {}, std::move(op.sha));
            return;
        }

        auto const span = op.span;
        admit_hash(
            id,
            span,
            pending_hash_spans_,
            PendingHashSpan{ .tor_id = id, .desc = std::move(desc), .op = std::move(op) });
    }

    // Registers a hash of `span` on the gate and hands it to the workers.
    template<typename Pending>
    void admit_hash(tr_torrent_id_t const id, tr_byte_span_t const span, std::deque<Pending>& queue, Pending pending)
    {
        gate_.begin_hash(id, span);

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

        auto const flush_scheduled = has_staged_ops();
        staged_writes_.emplace(
            OpKey{ .tor_id = id, .begin = span.begin },
            PendingWrite{
                .tor_id = id,
                .desc = std::move(desc),
                .span = span,
                .data = std::move(op.data),
                .on_write = std::move(op.on_write),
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
                turn.writes = take_run(write_sweep_, pending_writes_);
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
    [[nodiscard]] bool has_waiting_work() const noexcept
    {
        return !std::empty(pending_tests_) || !std::empty(pending_reads_) || !std::empty(read_sweep_) ||
            !std::empty(pending_writes_) || !std::empty(write_sweep_) || !std::empty(pending_hash_spans_);
    }

    void run_turn(Turn turn, std::vector<uint8_t>& scratch, DiskActivityBoard::WriteSlot& write_slot)
    {
        if (turn.test) {
            exec_test(std::move(*turn.test), scratch);
        } else if (!std::empty(turn.reads)) {
            exec_read_run(std::move(turn.reads));
        } else if (!std::empty(turn.writes)) {
            exec_write_run(std::move(turn.writes), scratch, write_slot);
        } else if (turn.hash_span) {
            exec_hash_span(std::move(*turn.hash_span), scratch);
        }
    }

    void worker_main()
    {
        auto scratch = std::vector<uint8_t>{};
        auto& write_slot = board_.add_write_slot();
        auto next = size_t{};

        for (;;) {
            auto turn = Turn{};

            {
                auto lock = std::unique_lock{ work_mutex_ };
                work_cv_.wait(lock, [this, &turn, &next] {
                    if (paused_) {
                        return false;
                    }

                    turn = take_turn(next);
                    return !turn.empty() || stopping_;
                });
            }

            if (turn.empty()) {
                return;
            }

            run_turn(std::move(turn), scratch, write_slot);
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

    // Enqueue a job on `lane`. With `count_as_admin`, it counts toward
    // queued_admin_count (moves, removals, and renames) until the lane starts it.
    void post_admin(AdminLane& lane, AdminLane::value_type job, bool const count_as_admin = false)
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
            lane.emplace_back(std::move(job));
            ++n_admin_jobs_;
        }
        wake_lanes();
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

    [[nodiscard]] std::optional<tr_byte_span_t> file_span_of(tr_torrent_id_t const id, tr_file_index_t const file) const
    {
        if (auto const desc = provider_(id); desc && file < desc->files.file_count()) {
            return desc->fpm.byte_span_for_file(file);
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
    void run_on_short_lane(
        tr_torrent_id_t const id,
        std::function<tr_error()> work,
        std::function<void(tr_error const&)> done,
        bool const count_as_admin)
    {
        post_admin(
            short_lane_,
            [this, id, work = std::move(work), done = std::move(done)] mutable {
                post_completion([this, id, error = work(), done = std::move(done)] {
                    done(error);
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

    // Take the sweep's first op, plus the ops in it that continue or
    // overlap that one. Writes never overlap, so a run of writes is
    // contiguous. Once the sweep is empty, the ops in `pending` become
    // the next one. Call with work_mutex_ held.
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
                std::max(end, op.span.end) - begin > MaxRunBytes) {
                break;
            }

            end = std::max(end, op.span.end);
            if constexpr (std::is_same_v<typename Pending::mapped_type, PendingWrite>) {
#ifdef TR_ENABLE_BLOCK_PROFILING
                if (tr::profile::Collector::instance().batches_enabled()) {
                    op.queue_ns = op.admitted.elapsed_ns();
                }
#endif
                op.admitted.record_since("storage.write_queue_wait");
            }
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

    void exec_write_run(std::vector<PendingWrite> run, std::vector<uint8_t>& scratch, DiskActivityBoard::WriteSlot& write_slot)
    {
        TR_PROFILE_SCOPE("storage.write_run");
        TR_ASSERT(!std::empty(run));

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto const n_bytes = static_cast<size_t>(run.back().span.end - begin);

        auto writeme = std::span<uint8_t const>{ *run.front().data }.first(run.front().span.size());
        if (std::size(run) > 1U) {
            // Adjacent blocks go to the disk as one write.
            auto const buf = detail::scratch_bytes(scratch, n_bytes);
            for (auto const& op : run) {
                std::copy_n(std::data(*op.data), op.span.size(), std::data(buf) + (op.span.begin - begin));
            }

            writeme = buf;
        }

#ifdef TR_ENABLE_BLOCK_PROFILING
        auto const trace_batch = tr::profile::Collector::instance().batches_enabled();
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
            // and `hold` keeps the gate from running barriers until the loop
            // ends. So no barrier a callback enqueues overtakes the rest.
            auto const hold = gate_.hold(id);
            for (auto const& op : run) {
                gate_.end_write(id, op.span);
                op.on_write(id, op.span, error);
            }
        });
    }

    void exec_read_run(std::vector<PendingRead> run)
    {
        TR_ASSERT(!std::empty(run));

        auto const& desc = *run.front().desc;
        auto const begin = run.front().span.begin;
        auto end = begin;
        for (auto const& op : run) {
            end = std::max(end, op.span.end);
        }

        // The run comes off the disk as one read into a single buffer, and
        // each request receives its slice. Requests may repeat or overlap
        // one another, and slicing serves those too. If the merged read
        // fails, each is tried on its own, so that one missing file of
        // several doesn't fail its neighbors.
        auto buf = std::unique_ptr<uint8_t[]>{}; // NOLINT(modernize-avoid-c-arrays)
        auto offsets = std::vector<size_t>(std::size(run));
        auto errors = std::vector<tr_error>(std::size(run));
        auto merged = false;
        if (std::size(run) > 1U) {
            auto const total = static_cast<size_t>(end - begin);
            buf = std::make_unique_for_overwrite<uint8_t[]>(total); // NOLINT(modernize-avoid-c-arrays)
            merged = !tr_ioRead(desc, open_files_, begin, { buf.get(), total });
            if (merged) {
                for (auto i = size_t{}; i < std::size(run); ++i) {
                    offsets[i] = static_cast<size_t>(run[i].span.begin - begin);
                }
            }
        }

        if (!merged) {
            auto total = size_t{};
            for (auto i = size_t{}; i < std::size(run); ++i) {
                offsets[i] = total;
                total += static_cast<size_t>(run[i].span.size());
            }
            buf = std::make_unique_for_overwrite<uint8_t[]>(total); // NOLINT(modernize-avoid-c-arrays)
            for (auto i = size_t{}; i < std::size(run); ++i) {
                auto const len = static_cast<size_t>(run[i].span.size());
                errors[i] = tr_ioRead(desc, open_files_, run[i].span.begin, { buf.get() + offsets[i], len });
            }
        }

        auto const n_ok = static_cast<uint64_t>(std::ranges::count_if(errors, [](tr_error const& error) { return !error; }));
        read_runs_.fetch_add(merged ? 1U : n_ok, std::memory_order_relaxed);
        blocks_read_.fetch_add(n_ok, std::memory_order_relaxed);

        post_completion([this,
                         run = std::move(run),
                         buf = std::move(buf),
                         offsets = std::move(offsets),
                         errors = std::move(errors)] mutable {
            auto const id = run.front().tor_id;

            // As with writes, `hold` keeps barriers from overtaking the rest.
            auto const hold = gate_.hold(id);
            for (auto i = size_t{}; i < std::size(run); ++i) {
                auto& op = run[i];
                gate_.end_read(id, op.span);
                auto const data = errors[i] ?
                    std::span<uint8_t const>{} :
                    std::span<uint8_t const>{ buf.get() + offsets[i], static_cast<size_t>(op.span.size()) };
                std::move(op.on_read)(id, op.span, errors[i], data);
            }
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
                auto const hold = gate_.hold(id);
                gate_.end_hash(id, op.span);
                std::move(op.on_hashed)(id, op.span, error, std::move(hashes), std::move(op.sha));
            });
    }

    void exec_test(PendingTest op, std::vector<uint8_t>& scratch)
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
            error = detail::hash_piece_from_disk(*op.desc, open_files_, op.piece, scratch, hash);
            hashes_from_disk_.fetch_add(1U, std::memory_order_relaxed);
        }

        post_completion([this, op = std::move(op), error = std::move(error), hash] mutable {
            auto const id = op.tor_id;
            auto const hold = gate_.hold(id);
            gate_.end_hash(id, op.desc->block_info.byte_span_for_piece(op.piece));
            std::move(op.on_test)(id, op.piece, error, !error ? std::optional<tr_sha1_digest_t>{ hash } : std::nullopt);
        });
    }

    // --- session-thread state

    tr_open_files& open_files_;
    DiskActivityBoard& board_;
    DescriptorProvider provider_;
    Marshal marshal_;

    AdmissionGate gate_;

    // Reads and writes waiting for flush_staged(). Keyed like
    // pending_reads_ and pending_writes_, so the flush moves them under
    // the lock without allocating.
    std::multimap<OpKey, PendingRead> staged_reads_;
    std::map<OpKey, PendingWrite> staged_writes_;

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
    std::map<OpKey, PendingWrite> write_sweep_;
    bool stopping_ = false;
    bool paused_ = false;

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

} // namespace

std::shared_ptr<detail::ThreadedLocalData> detail::ThreadedLocalData::create(
    tr_open_files& open_files,
    DiskActivityBoard& board,
    LocalData::DescriptorProvider provider,
    LocalData::Marshal marshal,
    size_t const n_workers,
    size_t const retained_bytes,
    std::optional<uint32_t> const threadless_seed)
{
    return std::make_shared<ThreadedImpl>(
        open_files,
        board,
        std::move(provider),
        std::move(marshal),
        n_workers,
        retained_bytes,
        threadless_seed);
}

} // namespace tr
