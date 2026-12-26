// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#ifndef __TRANSMISSION__
#error only libtransmission should #include this header.
#endif

#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // uintX_t
#include <ctime> // time_t
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission/bitfield.h"
#include "libtransmission/digest.h"
#include "libtransmission/error.h"
#include "libtransmission/torrent-files.h"
#include "libtransmission/transmission.h"
#include "libtransmission/types.h"

class tr_open_files;
class tr_sha1;

namespace tr
{

class BlockData;
class DiskActivityBoard;
struct StorageDescriptor;
class TimerMaker;

namespace detail
{
class ThreadedLocalData;
// Lets the test hooks declared after LocalData reach its backend.
struct LocalDataTestAccess;
} // namespace detail

/**
 * All torrent local-data IO goes through here.
 *
 * # Ordering contract
 *
 * Every backend follows these rules. No caller may assume more.
 *
 * The rules are weaker than FIFO on purpose. They leave a backend free
 * to merge ops and to reorder them to suit the disk.
 *
 * 1. Ops on different torrents are unordered.
 *
 * 2. Data ops on the same torrent are unordered too. `read`,
 *    `test_piece`, `hash_span`, and `write` may run at the same time and
 *    may finish in any order. If op B needs to see op A's result, wait
 *    for A's callback before starting B.
 *
 * 3. Admin ops are barriers. `move`, `rename`, `remove`,
 *    `close_torrent`, and `find_files` wait for the ops already in
 *    flight on their torrent, and ops started later wait for them.
 *    `close_file` and `close_completed_file` do the same for the ops
 *    that touch their file, and `create_empty_files` for the ops that
 *    touch no bytes: the admin ops.
 *
 * 4. Every callback fires exactly once. It may fire before the enqueue
 *    call returns, or long afterwards from the session thread. Callers
 *    have to work either way.
 *
 * 5. Anything may have changed before a callback runs. The torrent may
 *    have stopped or been removed, the peer may be gone, the files may
 *    have moved. Look up what you need by id, and drop the work if it's
 *    gone.
 *
 * Reads and hashes still see finished writes, even though rule 2
 * promises no such thing. That works because we don't start the second
 * op until the write's callback has run. A piece is hashed from its last
 * write completion, and we only read pieces we already have.
 *
 * # Backends
 *
 * The synchronous backend runs every op on the session thread before
 * the enqueue call returns. A LocalData starts on it.
 *
 * start_workers() switches to the threaded backend. Reads, writes, and
 * piece hashes then run on worker threads and complete later, from the
 * session thread. `move`, `rename`, and `remove` do their disk work on
 * background threads of their own, so that a long copy doesn't hold up
 * other torrents' data ops. Their callbacks run on the session thread, and the barrier stays up until the last of them has returned.
 * `close_torrent` and `close_file` complete as soon as their barrier is
 * reached: the files are out of the pool by then, and are closed on one
 * of those background threads, ahead of any admin op enqueued later.
 * `create_empty_files` and `find_files` do their disk work on that
 * thread as well.
 * A close that also renames `.part` suffixes is the exception: like a
 * move, it keeps its barrier up until that thread has done the renames.
 */
class LocalData
{
public:
    using BlockData = tr::BlockData;

    // Required. `data` is empty if the read failed.
    using OnRead = std::function<
        void(tr_torrent_id_t, tr_byte_span_t byte_span, tr_error const& error, std::span<uint8_t const> data)>;

    // Required. `hash` is empty if the piece couldn't be read.
    using OnTest = std::function<
        void(tr_torrent_id_t, tr_piece_index_t piece, tr_error const& error, std::optional<tr_sha1_digest_t> hash)>;

    // Required. `hashes` holds the digest of each piece that ends in
    // `span`, in order. A failed read leaves it empty. `sha` comes back
    // either way.
    using OnHashSpan = std::function<void(
        tr_torrent_id_t,
        tr_byte_span_t span,
        tr_error const& error,
        std::vector<tr_sha1_digest_t> hashes,
        std::unique_ptr<tr_sha1> sha)>;

    // Required.
    using OnWrite = std::function<void(tr_torrent_id_t, tr_byte_span_t byte_span, tr_error const& error)>;

    struct MoveTarget {
        // The dir the files go under. Empty skips the move.
        std::string parent;

        // Also clear the copies that a killed move left at the old location.
        bool clear_killed_move = false;
    };

    using OnRemove = std::function<void(tr_torrent_id_t, tr_error const& error)>;

    using OnClose = std::function<void(tr_torrent_id_t)>;

    // Required. `mtime` is 0 if the file isn't on disk.
    using OnCompletedFileClosed = std::function<void(tr_torrent_id_t, time_t mtime)>;

    // Where each file is, or nothing for a file that isn't on disk.
    // The views refer to the torrent's storage descriptor.
    using OnFound = std::function<void(tr_torrent_id_t, std::span<std::optional<tr_torrent_files::FoundFile> const> found)>;

    // Required. `hashes` is null if they couldn't be read, as `error` says.
    using OnPieceHashes = std::function<
        void(tr_torrent_id_t, tr_error const& error, std::shared_ptr<std::vector<tr_sha1_digest_t> const> hashes)>;

    struct MoveRequest {
        // Required. Runs when the move starts, after the ops queued before it.
        std::function<MoveTarget()> parent;

        // Runs once every file is under `parent`, before the old location is cleared.
        // A location saved here can't name files that a kill has since removed.
        // `= {}` keeps -Wextra quiet when a designated initializer leaves these out.
        std::function<void(tr_torrent_id_t, std::string_view parent)>
            on_placed = {}; // NOLINT(readability-redundant-member-init)

        // `parent` is the dir the files went under, or empty if the move was skipped.
        std::function<void(tr_torrent_id_t, std::string_view parent, tr_error const& error)>
            on_done = {}; // NOLINT(readability-redundant-member-init)
    };

    struct RenameRequest {
        std::string_view oldpath;
        std::string_view newname;

        // Required. Runs when the rename starts, after the ops queued before it.
        // An error fails the rename without touching the disk.
        std::function<tr_error()> check;

        // Required.
        std::function<void(tr_torrent_id_t, tr_error const& error)> on_done;
    };

    // Runs a function on the session thread. Must be callable from any
    // thread. Disk workers call it to deliver completions.
    using Marshal = std::function<void(std::function<void()>)>;

    // Returns the torrent's current storage descriptor, or nullptr if
    // the torrent is gone. Called on the session thread when an op is
    // admitted.
    using DescriptorProvider = std::function<std::shared_ptr<StorageDescriptor const>(tr_torrent_id_t)>;

    // Counters for tests, diagnostics, and release_memory_sometimes().
    struct Stats {
        // disk writes that succeeded, after adjacent blocks were combined
        uint64_t write_runs = 0U;
        // blocks those writes put on disk
        uint64_t blocks_written = 0U;
        // piece hashes computed from still-buffered block data
        uint64_t hashes_from_buffers = 0U;
        // piece hashes that read the piece back from disk
        uint64_t hashes_from_disk = 0U;
        // disk reads that succeeded, after adjacent requests were combined
        uint64_t read_runs = 0U;
        // read requests those disk reads answered
        uint64_t blocks_read = 0U;
    };

    // Workers hold written blocks until `bytes` of writes are held or
    // the first held one has waited `time`, so that blocks arriving one
    // at a time share a disk write. Zero in either holds nothing.
    struct WriteHold {
        uint64_t bytes = 0U;
        std::chrono::milliseconds time = {};
    };

    LocalData(tr_open_files& open_files, DescriptorProvider provider);

    LocalData(LocalData const&) = delete;
    LocalData(LocalData&&) = delete;
    LocalData& operator=(LocalData const&) = delete;
    LocalData& operator=(LocalData&&) = delete;

    ~LocalData();

    /**
     * Switch to the threaded backend.
     *
     * Workers resolve torrent data through the descriptor provider passed
     * at construction and never touch `tr_torrent` or `tr_session`.
     *
     * Call at most once, before any ops are enqueued. A `worker_count`
     * of zero keeps the synchronous backend.
     *
     * Throws if the worker threads can't be spawned. The synchronous
     * backend stays in place when it does.
     */
    void start_workers(size_t worker_count, Marshal marshal);

    void read(tr_torrent_id_t id, tr_byte_span_t byte_span, OnRead on_read);
    void test_piece(tr_torrent_id_t id, tr_piece_index_t piece, OnTest on_test);

    // Hashes `span`'s bytes, as they are on the disk, piece by piece.
    // `sha` holds the hash of the first piece's bytes before `span`. It
    // comes back holding the hash of the last piece's bytes if `span` ends
    // partway through that piece, and cleared if not. A verify carries it
    // across the spans of a piece too big for one. A failed read leaves it
    // as it was.
    // The threaded backend gives the span a turn after other work.
    // `span` is at most max_hash_span_bytes() long.
    void hash_span(tr_torrent_id_t id, tr_byte_span_t span, std::unique_ptr<tr_sha1> sha, OnHashSpan on_hashed);

    // The most a worker reads in one go.
    [[nodiscard]] static constexpr size_t max_hash_span_bytes() noexcept
    {
        return MaxRunBytes;
    }

    // How long a verify's spans should be. The synchronous backend reads
    // and hashes each one on the session thread, which waits for it, so
    // it gets shorter ones.
    [[nodiscard]] size_t hash_span_bytes() const noexcept
    {
        return threaded_ ? max_hash_span_bytes() : SessionThreadHashSpanBytes;
    }

    void write(tr_torrent_id_t id, tr_byte_span_t byte_span, std::unique_ptr<BlockData> data, OnWrite on_write);

    // Closes every open descriptor of `tor_id` and drops its retained blocks.
    // When `sync_complete` is supplied, also syncs every file's `.part` suffix
    // off the session thread after the handles are closed.
    void close_torrent(tr_torrent_id_t tor_id, OnClose on_close = {}, std::optional<tr_bitfield> sync_complete = {});

    // Closes `file_num` under a per-file barrier so ops on other files keep
    // flowing.
    void close_file(tr_torrent_id_t tor_id, tr_file_index_t file_num, OnClose on_close = {});

    // close_file() for a complete file. Its `.part` suffix comes off the
    // session thread after the handle is closed.
    void close_completed_file(tr_torrent_id_t tor_id, tr_file_index_t file_num, OnCompletedFileClosed on_closed);

    // Creates the torrent's wanted zero-length files that aren't on disk
    // yet, which no write creates. It keeps its place among admin ops but
    // touches no bytes, so data ops don't wait for it.
    void create_empty_files(tr_torrent_id_t id);

    // Looks for the torrent's files as StorageDescriptor::find() does.
    // With `stop_at_first`, `found` ends at the first file found. It's
    // empty if the torrent is gone.
    void find_files(tr_torrent_id_t id, bool stop_at_first, OnFound on_found);

    // Reads every piece's hash from `torrent_file`, as tr_torrent_metainfo::read_piece_hashes()
    // does. It touches no torrent data files, so data ops and barriers don't wait for it.
    void read_piece_hashes(
        tr_torrent_id_t id,
        std::string torrent_file,
        tr_sha1_digest_t const& info_hash,
        tr_piece_index_t piece_count,
        OnPieceHashes on_read);

    void move(tr_torrent_id_t id, MoveRequest request);
    void remove(tr_torrent_id_t id, tr_torrent_remove_func remove_func, OnRemove on_remove = {});
    void rename(tr_torrent_id_t id, RenameRequest request);

    // For a closing session. Reads that haven't started, and reads enqueued
    // until try_finish_shutdown() succeeds, fail with ECANCELED instead of
    // touching the disk. Other ops finish, and paused workers resume.
    void begin_shutdown();

    // True once nothing is in flight. The workers have stopped by then,
    // and later ops run on the synchronous backend. A closing session
    // calls it after begin_shutdown(). Doesn't block.
    [[nodiscard]] bool try_finish_shutdown();

    // True while an admin op on the whole torrent (a move, rename,
    // removal, close, or file lookup) is queued or running. Blocks requested now would
    // wait behind it, holding write budget that other torrents need, so
    // callers shouldn't request any.
    // Call from the session thread.
    [[nodiscard]] bool admin_op_pending(tr_torrent_id_t id) const;

    // True while worker threads (or the threadless test driver) are active.
    [[nodiscard]] bool has_workers() const noexcept
    {
        return static_cast<bool>(threaded_);
    }

    // Bytes of block data waiting to be written, or being written now.
    // Always zero on the synchronous backend.
    [[nodiscard]] uint64_t enqueued_write_bytes() const noexcept;

    // Queued or running writes outside the hold.
    [[nodiscard]] bool has_unheld_writes() const;
    // The hold has parked writes or staged writes that can join it.
    [[nodiscard]] bool has_held_writes() const;

    [[nodiscard]] Stats stats() const noexcept;

    // What the disk threads are doing, for a slow close to explain
    // itself. Leaves the session's fields alone. Callable from any thread.
    [[nodiscard]] tr_disk_activity activity() const;

    // Call once a second. A burst of downloaded blocks waiting for the disk can
    // leave tens of MiB of freed memory behind, so while blocks are being written
    // this has a disk thread give it back to the system now and then.
    void release_memory_sometimes();

    // Sizes the cache of recently written blocks kept for piece hashing,
    // up to MaxRetainedBytes.
    void set_retained_bytes(uint64_t bytes);

    [[nodiscard]] size_t retained_bytes() const noexcept
    {
        return retained_bytes_;
    }

    void set_write_hold(WriteHold hold);

    [[nodiscard]] WriteHold write_hold() const noexcept
    {
        return write_hold_;
    }

    // End the active hold, including its staged writes.
    void end_write_hold();

    // How many bytes of reads one requester should keep in flight: two
    // runs' worth, so that one run is read while the last is consumed.
    // Keeping more in flight would let one requester crowd out the rest
    // at the disk.
    [[nodiscard]] static constexpr size_t read_ahead_bytes() noexcept
    {
        return 2U * MaxRunBytes;
    }

private:
    friend struct detail::LocalDataTestAccess;

    // The threaded backend combines pending ops that continue one another
    // into runs of up to this many bytes, and does each run with one call.
    static auto constexpr MaxRunBytes = size_t{ 1024U * 1024U };

    // About 10 ms of reading from a USB 2 drive
    static auto constexpr SessionThreadHashSpanBytes = size_t{ 256U * 1024U };

    static auto constexpr MaxRetainedBytes = size_t{ 32U * 1024U * 1024U };

    // The backends write it, and any thread reads it, so it outlives them.
    std::unique_ptr<DiskActivityBoard> board_;

    tr_open_files& open_files_;
    DescriptorProvider provider_;
    std::vector<uint8_t> scratch_;

    std::shared_ptr<detail::ThreadedLocalData> threaded_;
    size_t retained_bytes_ = MaxRetainedBytes;
    WriteHold write_hold_;

    // For release_memory_sometimes().
    uint64_t written_at_release_ = 0U; // Stats::blocks_written at the last release
    size_t seconds_ = 0U;
};

namespace detail
{

// For tests. Clients call LocalData::start_workers().
//
// Selects the threaded backend without starting its threads. The work
// that `worker_count` workers and the two admin threads would do waits
// for the session thread, which does it a step at a time between its
// other work: never inside the call that enqueued an op, and never
// inside a callback. A step is one thread's next move, and a random
// number generator seeded with `seed` picks the thread from those with
// work waiting. A seed replays its schedule only if the caller's own
// events are deterministic: sockets and timers can change which work is
// waiting at each pick.
// The gate, the queues, and the delivery of callbacks are the ones the
// threads use.
void start_threadless(
    LocalData& local_data,
    size_t worker_count,
    uint32_t seed,
    LocalData::Marshal marshal,
    TimerMaker* timers = nullptr);

enum class DiskThread : uint8_t { Any, Worker, LongLane, ShortLane };

// Takes one step now, on the calling thread, paused or not. A worker
// takes its next hash, run of reads, run of writes, or verify span, or
// does the one it took earlier. A lane does its next job. False if no
// thread of `which` has anything to do.
bool step(LocalData& local_data, DiskThread which = DiskThread::Any);

// Does now what the backend left for the session thread to do later:
// delivers the callbacks of the ops that have finished, and hands the
// staged reads and writes to the workers.
void deliver(LocalData& local_data);

// Paused workers take no new ops, and nor do the admin lanes unless
// `lanes_too` is false, which needs real threads. With no threads, the
// session thread takes no steps of its own.
void set_workers_paused(LocalData& local_data, bool paused, bool lanes_too = true);

} // namespace detail

} // namespace tr
