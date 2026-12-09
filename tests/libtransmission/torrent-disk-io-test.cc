// This file Copyright (C) 2026 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <event2/util.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/bitfield.h>
#include <libtransmission/block-data.h>
#include <libtransmission/config-dir-lock.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/inout.h>
#include <libtransmission/local-data.h>
#include <libtransmission/open-files.h>
#include <libtransmission/peer-common.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/peer-msgs.h>
#include <libtransmission/peer-socket-tcp.h>
#include <libtransmission/platform.h>
#include <libtransmission/session.h>
#include <libtransmission/storage-descriptor.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/torrent.h>
#include <libtransmission/utils.h>
#include <libtransmission/variant.h>
#include <libtransmission/webseed.h>

#include "local-data-test-utils.h"
#include "loopback-server.h"
#include "session-fixtures.h"

namespace tr::test
{
namespace
{
auto constexpr MaxWaitMsec = 5000;
auto constexpr MiB = uint64_t{ 1024U } * 1024U;

// On Windows, EVUTIL_INVALID_SOCKET is an unsigned SOCKET while
// evutil_socket_t is signed, so spell the conversion out once.
auto constexpr InvalidSocket = TR_IF_WIN32(
    static_cast<evutil_socket_t>(EVUTIL_INVALID_SOCKET),
    evutil_socket_t{ EVUTIL_INVALID_SOCKET });

[[nodiscard]] uint32_t readUint32(uint8_t const* const bytes) noexcept
{
    auto value = uint32_t{};
    std::memcpy(&value, bytes, sizeof(value));
    return ntohl(value);
}

void appendUint32(std::vector<uint8_t>& message, uint32_t const value)
{
    for (auto const shift : { 24U, 16U, 8U, 0U }) {
        message.push_back(static_cast<uint8_t>(value >> shift));
    }
}

// Sends `message` from the remote end of a peer connection to the session.
// The remote socket is nonblocking and its send buffer may be smaller
// than a block message (8 KiB on macOS), so send in as many passes
// as it takes. The session thread drains the other end meanwhile.
void sendFromRemote(evutil_socket_t const remote, std::vector<uint8_t> const& message)
{
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{ MaxWaitMsec };
    auto remaining = std::span<uint8_t const>{ message };
    while (!std::empty(remaining)) {
        auto const sent = send(remote, reinterpret_cast<char const*>(std::data(remaining)), std::size(remaining), 0);
        if (sent > 0) {
            remaining = remaining.subspan(static_cast<size_t>(sent));
            continue;
        }

        auto const err = EVUTIL_SOCKET_ERROR();
        ASSERT_TRUE(sent < 0 && (err == TR_IF_WIN32(WSAEWOULDBLOCK, EAGAIN) || err == TR_IF_WIN32(WSAEWOULDBLOCK, EWOULDBLOCK)))
            << err;
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "the peer never drained its socket";
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }
}

// Lets `sock` hold a burst of block messages. A macOS socketpair holds
// 8 KiB, and a test that drains it every 10 ms then moves under 1 MiB/s.
// Tries smaller sizes because NetBSD refuses any above kern.sbmax.
void growSocketBuffers(evutil_socket_t const sock)
{
    for (auto const option : { SO_SNDBUF, SO_RCVBUF }) {
        for (auto size = 1024 * 1024; size >= 16 * 1024; size /= 2) {
            if (setsockopt(sock, SOL_SOCKET, option, reinterpret_cast<char const*>(&size), sizeof(size)) == 0) {
                break;
            }
        }
    }
}

// Appends to `input` what the session has sent to the remote end of a
// peer connection so far.
void receiveAtRemote(evutil_socket_t const remote, std::vector<uint8_t>& input)
{
    auto buffer = std::array<uint8_t, 4096>{};
    for (;;) {
        // Analyzer false positive: it carries std::future::wait_for's internal lock past its scope.
        // NOLINTNEXTLINE(clang-analyzer-unix.BlockInCriticalSection)
        auto const count = recv(remote, reinterpret_cast<char*>(std::data(buffer)), std::size(buffer), 0);
        if (count <= 0) {
            break;
        }
        input.insert(std::end(input), std::begin(buffer), std::begin(buffer) + count);
    }
}

// Takes each complete peer message off the front of `input`, and passes
// its length and body to `on_message`.
template<typename OnMessage>
void takeMessages(std::vector<uint8_t>& input, OnMessage const& on_message)
{
    while (std::size(input) >= 4U) {
        auto const length = readUint32(std::data(input));
        if (std::size(input) < 4U + length) {
            break;
        }
        on_message(length, std::data(input) + 4U);
        input.erase(std::begin(input), std::begin(input) + 4U + length);
    }
}

class RequestBudgetPeer final : public tr_peer
{
public:
    using tr_peer::tr_peer;

    [[nodiscard]] Speed get_piece_speed(uint64_t /*now*/, tr_direction /*direction*/) const override
    {
        return {};
    }

    [[nodiscard]] std::string display_name() const override
    {
        return {};
    }

    [[nodiscard]] tr_bitfield const& has() const noexcept override
    {
        return active_requests();
    }

    [[nodiscard]] size_t active_req_count(tr_direction const direction) const noexcept override
    {
        return direction == tr_direction::ClientToPeer ? active_requests().count() : 0U;
    }

    void request_blocks(tr_block_span_t const* const spans, size_t const n_spans) override
    {
        for (auto index = size_t{}; index < n_spans; ++index) {
            set_active_requests(spans[index]);
        }
    }

    void request_more_blocks() override
    {
    }

    void ban() override
    {
        clear_active_requests();
    }
};

using tr::Values::Speed;

// A peer with every piece, so tr_peerMgrGetNextRequests() can offer it any block,
// that delivers at `rate` and has `in_flight` blocks requested.
class SeedRequestPeer final : public tr_peer
{
public:
    explicit SeedRequestPeer(tr_torrent const& tor, Speed const rate = {}, size_t const in_flight = 0U)
        : tr_peer{ tor }
        , has_{ tor.piece_count() }
        , rate_{ rate }
        , in_flight_{ in_flight }
    {
        has_.set_has_all();
    }

    [[nodiscard]] Speed get_piece_speed(uint64_t /*now*/, tr_direction const direction) const override
    {
        return direction == tr_direction::PeerToClient ? rate_ : Speed{};
    }

    [[nodiscard]] std::string display_name() const override
    {
        return {};
    }

    [[nodiscard]] tr_bitfield const& has() const noexcept override
    {
        return has_;
    }

    [[nodiscard]] size_t active_req_count(tr_direction const direction) const noexcept override
    {
        return direction == tr_direction::ClientToPeer ? in_flight_ : 0U;
    }

    void request_blocks(tr_block_span_t const* /*spans*/, size_t /*n_spans*/) override
    {
    }

    void request_more_blocks() override
    {
    }

    void setHasNone()
    {
        has_.set_has_none();
    }

    void setHasPiece(tr_piece_index_t const piece)
    {
        setHasNone();
        has_.set(piece);
    }

    void ban() override
    {
    }

private:
    tr_bitfield has_;
    Speed rate_;
    size_t in_flight_;
};

// The peer that asks for blocks in RequestBudgetTest::blocksOfferedOnceTheBudgetFrees().
struct Requester {
    // How fast it delivers now.
    Speed rate = Speed{ 0U, Speed::Units::Byps };
    // Blocks it has requested and not yet received.
    size_t in_flight = 0U;
    // Whether the count of senders counted it, as one of the peers it was given, and its rate then.
    bool counted = false;
    Speed counted_rate = Speed{ 0U, Speed::Units::Byps };
    bool has_pieces = true;
};

// Helpers for the torrent call sites that read and write through tr::LocalData.
class TorrentDiskIoTestBase : public SessionTest
{
protected:
    [[nodiscard]] static std::unique_ptr<tr::LocalData::BlockData> zeroBlock(tr_torrent const* tor, tr_block_index_t block)
    {
        auto data = std::make_unique<tr::LocalData::BlockData>();
        data->resize(tor->block_size(block));
        std::ranges::fill(*data, uint8_t{ 0U });
        return data;
    }

    // A paused torrent of `n_pieces` pieces of zeroes, with nothing on
    // disk. It has one file, or files of `file_sizes`, named by their
    // index. Those add up to the pieces.
    [[nodiscard]] tr_torrent* zeroPiecesTorrentInit(
        std::string_view const name,
        size_t const piece_size,
        size_t const n_pieces,
        std::vector<uint64_t> const& file_sizes = {})
    {
        auto builder = zeroPiecesBuilder(name, piece_size, n_pieces, file_sizes);
        return createTorrentAndWaitForVerifyDone(&builder);
    }

    // The builder of zeroPiecesTorrentInit()'s torrent.
    [[nodiscard]] tr_torrent_builder zeroPiecesBuilder(
        std::string_view const name,
        size_t const piece_size,
        size_t const n_pieces,
        std::vector<uint64_t> const& file_sizes = {})
    {
        auto const piece_hash = tr_sha1::digest(std::string(piece_size, '\0'));
        auto pieces = std::string{};
        for (auto i = size_t{}; i < n_pieces; ++i) {
            pieces.append(reinterpret_cast<char const*>(std::data(piece_hash)), std::size(piece_hash));
        }

        auto info = tr_variant::Map{};
        info.try_emplace(TR_KEY_name, name);
        info.try_emplace(TR_KEY_piece_length, uint64_t{ piece_size });
        info.try_emplace(TR_KEY_pieces, std::move(pieces));
        if (std::empty(file_sizes)) {
            info.try_emplace(TR_KEY_length, uint64_t{ n_pieces * piece_size });
        } else {
            EXPECT_EQ(n_pieces * piece_size, std::accumulate(std::begin(file_sizes), std::end(file_sizes), uint64_t{}));
            auto files = tr_variant::Vector{};
            for (auto i = size_t{}; i < std::size(file_sizes); ++i) {
                auto path = tr_variant::Vector{};
                path.emplace_back(std::to_string(i));
                auto file = tr_variant::Map{ 2U };
                file.try_emplace(TR_KEY_length, file_sizes[i]);
                file.try_emplace(TR_KEY_path, std::move(path));
                files.emplace_back(std::move(file));
            }
            info.try_emplace(TR_KEY_files, std::move(files));
        }
        auto metainfo = tr_variant::Map{};
        metainfo.try_emplace(TR_KEY_info, std::move(info));
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo(tr_variant_serde::benc().to_string(std::move(metainfo))));
        builder.set_paused(true);
        return builder;
    }

    // The builder of a two-piece, one-file torrent of zeroes, whose file
    // was written to the download dir an hour before the torrent is added.
    // `first_byte` starts the file.
    [[nodiscard]] tr_torrent_builder zeroFileOnDiskBuilder(char const first_byte = '\0')
    {
        static auto constexpr PieceSize = size_t{ 16384U };
        auto builder = zeroPiecesBuilder("on-disk", PieceSize, 2U);
        auto const path = tr_pathbuf{ tr_sessionGetDownloadDir(session_), "/on-disk"sv };
        auto contents = std::string(2U * PieceSize, '\0');
        contents.front() = first_byte;
        createFileWithContents(path, contents);
        setMtimeAnHourAgo(path);
        return builder;
    }

    static void setMtimeAnHourAgo(std::string_view const path)
    {
        setMtime(path, -1h);
    }

    // The file mtimes in `tor`'s resume file, which a restart compares
    // with the files on disk.
    [[nodiscard]] std::vector<time_t> savedMtimes(tr_torrent* const tor)
    {
        blockingRunInSessionThread([tor] { tor->save_resume_file(); });

        auto ret = std::vector<time_t>{};
        auto const resume = tr_variant_serde::benc().parse_file(tor->resume_file());
        auto const* const map = resume ? resume->get_if<tr_variant::Map>() : nullptr;
        auto const* const progress = map != nullptr ? map->find_if<tr_variant::Map>(TR_KEY_progress) : nullptr;
        auto const* const mtimes = progress != nullptr ? progress->find_if<tr_variant::Vector>(TR_KEY_mtimes) : nullptr;
        if (mtimes != nullptr) {
            for (auto const& mtime : *mtimes) {
                ret.push_back(static_cast<time_t>(mtime.value_if<int64_t>().value_or(-1)));
            }
        }
        return ret;
    }

    // The saved mtimes match the files on disk, so pieces checked now
    // stay checked after a restart.
    void expectSavedMtimesMatchDisk(tr_torrent* const tor)
    {
        auto const saved = savedMtimes(tor);
        ASSERT_EQ(tor->file_count(), std::size(saved));
        for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
            auto const info = tr_sys_path_get_info(tr_torrentFindFile(tor, file));
            ASSERT_TRUE(info) << "file " << file;
            EXPECT_EQ(info->last_modified_at, saved[file]) << "file " << file;
        }
    }

    // True if the fd pool holds none of `tor`'s files.
    [[nodiscard]] bool poolHoldsNoFilesOf(tr_torrent const* const tor)
    {
        return blockingRunInSessionThread([this, tor] {
            for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
                if (session_->openFiles().get(tor->id(), file, false)) {
                    return false;
                }
            }
            return true;
        });
    }

    // Starts `tor`'s verify, and waits until it's under way.
    virtual void startVerify(tr_torrent* const tor)
    {
        tr_torrentVerify(tor);
        EXPECT_TRUE(waitFor([tor] { return tr_torrentStat(tor).activity == TR_STATUS_CHECK; }, MaxWaitMsec));
    }

    // Reads the start of `tor`'s first file, which puts it in the fd pool.
    void readFirstFile(tr_torrent const* const tor)
    {
        blockingRunInSessionThread([this, tor] {
            auto buf = std::vector<uint8_t>(16U);
            EXPECT_FALSE(tr_ioRead(*tor->storage_descriptor(), session_->openFiles(), 0U, buf));
        });
        EXPECT_FALSE(poolHoldsNoFilesOf(tor));
    }
};

// Covers the synchronous backend, whatever the environment asks for.
class SynchronousDiskIoTest : public TorrentDiskIoTestBase
{
protected:
    [[nodiscard]] bool useLocalDataBackendFromEnv() const override
    {
        return false;
    }
};

// Covers the call sites on the threaded backend with no threads. The
// session thread takes no steps of its own here, so each test decides
// when the disk does its work and when the completions arrive.
class TorrentDiskIoTest : public TorrentDiskIoTestBase
{
protected:
    [[nodiscard]] bool useLocalDataBackendFromEnv() const override
    {
        return false;
    }

    void SetUp() override
    {
        TorrentDiskIoTestBase::SetUp();

        // one worker, so that hashes finish in the order they were enqueued
        startThreadlessDiskIo(1U, 1U, true);
    }

    // runThreadlessDiskIo() on the session's disk IO. Session thread only.
    void pump(tr::detail::DiskThread const which = tr::detail::DiskThread::Any) const
    {
        runThreadlessDiskIo(session_->local_data, which);
    }

    void deliver() const
    {
        tr::detail::deliver(session_->local_data);
    }

    // Starts `tor`, once the short lane has looked for its files.
    void startTorrent(tr_torrent* const tor)
    {
        tr_torrentStart(tor);
        blockingRunInSessionThread([this] { pump(tr::detail::DiskThread::ShortLane); });
    }

    // Queues `tor`'s verify, once the short lane has looked for its files.
    void queueVerify(tr_torrent* const tor)
    {
        tr_torrentVerify(tor);
        blockingRunInSessionThread([this] { pump(tr::detail::DiskThread::ShortLane); });
    }

    // The verify starts once the short lane has looked for the files and read any piece hashes.
    void startVerify(tr_torrent* const tor) override
    {
        queueVerify(tor);
        EXPECT_TRUE(waitFor(
            [this, tor] {
                blockingRunInSessionThread([this] { pump(tr::detail::DiskThread::ShortLane); });
                return tr_torrentStat(tor).activity == TR_STATUS_CHECK;
            },
            MaxWaitMsec));
    }

    // A new torrent verifies, which reads on the disk workers and leaves
    // the closing of its files to the short lane. That runs here, so that
    // a test's steps start with nothing queued.
    [[nodiscard]] tr_torrent* createTorrentAndWaitForVerifyDone(tr_torrent_builder* builder) override
    {
        auto& local_data = session_->local_data;
        tr::detail::set_workers_paused(local_data, false);
        auto* const tor = TorrentDiskIoTestBase::createTorrentAndWaitForVerifyDone(builder);
        blockingRunInSessionThread([this] { pump(); });
        tr::detail::set_workers_paused(local_data, true);
        return tor;
    }

    // Two 24 KiB pieces of zeroes. The middle block ends piece 0 and
    // starts piece 1, so writing it last completes both.
    [[nodiscard]] tr_torrent* straddlingTorrentInit()
    {
        return zeroPiecesTorrentInit("straddle", 24576U, 2U);
    }

    // Writes the straddling torrent's blocks, the middle one last.
    void writeStraddlingBlocks(tr_torrent* const tor, bool const bad_piece_1)
    {
        for (auto const block : { tr_block_index_t{ 0U }, tr_block_index_t{ 2U }, tr_block_index_t{ 1U } }) {
            auto data = zeroBlock(tor, block);
            if (bad_piece_1 && block == 2U) {
                std::ranges::fill(*data, uint8_t{ 1U });
            }
            tor->save_block(block, std::move(data));
            pump();
        }
    }
};

// Covers the session's scripts, on whichever backend the environment asks for.
class TorrentScriptTest : public TorrentDiskIoTestBase
{
};

// Covers the torrent's admin ops, a step at a time: what the torrent says
// once the disk has done its part and before the torrent hears of it.
class TorrentAdminOpsTest : public TorrentDiskIoTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_incomplete_dir_enabled, true);
        TorrentDiskIoTest::SetUp();
    }

    // The short lane does its next job. False if it has none.
    [[nodiscard]] bool stepShortLane() const
    {
        return tr::detail::step(session_->local_data, tr::detail::DiskThread::ShortLane);
    }

    // True if no disk thread has anything left to do.
    [[nodiscard]] bool diskIsIdle() const
    {
        return !tr::detail::step(session_->local_data);
    }

    [[nodiscard]] static bool fileExists(std::string_view const dir, std::string_view const subpath)
    {
        return tr_sys_path_exists(tr_pathbuf{ dir, '/', subpath });
    }
};

// Covers the same call sites on the threaded backend, where writes and
// piece hashes finish on worker threads.
class TorrentDiskIoWorkersTest : public TorrentDiskIoTestBase
{
protected:
    [[nodiscard]] bool useLocalDataBackendFromEnv() const override
    {
        return false;
    }

    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_disk_io_threads, int64_t{ 2 });
        TorrentDiskIoTestBase::SetUp();
    }

    // Runs an RPC method and returns its result.
    [[nodiscard]] tr_variant::Map rpc(tr_quark const method, tr_variant::Map params)
    {
        auto request = tr_variant::Map{ 4U };
        request.try_emplace(TR_KEY_id, 1);
        request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
        request.try_emplace(TR_KEY_method, tr_variant::unmanaged_string(method));
        request.try_emplace(TR_KEY_params, std::move(params));

        auto response = tr_variant{};
        tr_rpc_request_exec(session_, std::move(request), [&response](tr_variant&& resp) { response = std::move(resp); });
        if (auto* const map = response.get_if<tr_variant::Map>(); map != nullptr) {
            if (auto* const result = map->find_if<tr_variant::Map>(TR_KEY_result); result != nullptr) {
                return std::move(*result);
            }
        }
        return {};
    }
};

class RequestBudgetTest : public TorrentDiskIoWorkersTest
{
protected:
    static auto constexpr BudgetBlocks = size_t{ 64U };
    static auto constexpr TorrentSize = uint64_t{ 4U } * 1024U * 1024U;

    struct Request {
        uint32_t piece;
        uint32_t offset;
        uint32_t length;
    };

    struct ConnectedPeer {
        ConnectedPeer() = default;
        ConnectedPeer(ConnectedPeer const&) = delete;
        ConnectedPeer(ConnectedPeer&&) = delete;
        ConnectedPeer& operator=(ConnectedPeer const&) = delete;
        ConnectedPeer& operator=(ConnectedPeer&&) = delete;

        ~ConnectedPeer()
        {
            if (remote != InvalidSocket) {
                evutil_closesocket(remote);
            }
        }

        evutil_socket_t remote = InvalidSocket;
        std::vector<uint8_t> input;
        std::vector<Request> requests;
        size_t n_cancels = 0U;
        bool handshaken = false;
        bool interested = false;
    };

    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_disk_write_budget_mib, int64_t{ 1 });
        TorrentDiskIoWorkersTest::SetUp();
    }

    void TearDown() override
    {
        tr::detail::set_workers_paused(session_->local_data, false);
        blockingRunInSessionThread([this] { webseed_.reset(); });
        peers_.clear();
        TorrentDiskIoWorkersTest::TearDown();
    }

    // A peer without the fast extension drops our requests when it chokes us.
    // `speed_blocks` completed blocks arrive before its piece availability,
    // giving it `speed_blocks * TrBlockSize / 2` bytes/s over the 2 s rate window.
    [[nodiscard]] ConnectedPeer& addPeer(
        tr_torrent& tor,
        bool const fext = true,
        size_t const speed_blocks = 0U,
        std::optional<tr_piece_index_t> const only_piece = {})
    {
        auto peer = std::make_unique<ConnectedPeer>();
        auto sockets = std::array<evutil_socket_t, 2>{ InvalidSocket, InvalidSocket };
        EXPECT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, sockets.data()));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));
        peer->remote = sockets[1];
        auto const address = *tr_address::from_string("127.0.0." + std::to_string(peers_.size() + 2U));
        auto const socket_address = tr_socket_address{ address, tr_port::from_host(8080) };
        blockingRunInSessionThread([&] {
            tr_peerMgrAddIncoming(
                peerManager(),
                tr_peer_socket_tcp::create(*session_, socket_address, static_cast<tr_socket_t>(sockets[0])));
        });
        auto const protocol = std::string_view{ "\023BitTorrent protocol" };
        auto handshake = std::vector<uint8_t>{ protocol.begin(), protocol.end() };
        handshake.resize(28U, 0U);
        handshake.back() = fext ? 4U : 0U;
        auto const& hash = tor.info_hash();
        auto const* hash_bytes = reinterpret_cast<uint8_t const*>(hash.data());
        handshake.insert(handshake.end(), hash_bytes, hash_bytes + hash.size());
        handshake.resize(68U, static_cast<uint8_t>(peers_.size() + 1U));
        receive(*peer, handshake);
        receive(*peer, { 0U, 0U, 0U, 1U, 1U });
        for (auto i = size_t{}; i < speed_blocks; ++i) {
            receiveBlock(*peer, { .piece = 9U, .offset = 0U, .length = TrBlockSize });
        }
        if (only_piece) {
            auto have = std::vector<uint8_t>{ 0U, 0U, 0U, 5U, 4U };
            appendUint32(have, *only_piece);
            receive(*peer, have);
        } else if (fext) {
            receive(*peer, { 0U, 0U, 0U, 1U, 14U });
        } else {
            auto const n_bytes = tr_bytes_needed(tor.piece_count());
            auto bitfield = std::vector<uint8_t>{ 0U, 0U, 0U, static_cast<uint8_t>(1U + n_bytes), 5U };
            bitfield.resize(5U + n_bytes, 255U);
            receive(*peer, bitfield);
        }
        peers_.push_back(std::move(peer));
        return *peers_.back();
    }

    [[nodiscard]] tr_torrent* makeBudgetTorrent(std::string_view const name, std::string_view const webseed = {})
    {
        auto const piece_hash = tr_sha1::digest(std::string(TrBlockSize, '\0'));
        auto hashes = std::string{};
        for (auto block = size_t{}; block < TorrentSize / TrBlockSize; ++block) {
            hashes.append(reinterpret_cast<char const*>(piece_hash.data()), piece_hash.size());
        }
        auto info = tr_variant::Map{};
        info.try_emplace(TR_KEY_name, name);
        info.try_emplace(TR_KEY_length, TorrentSize);
        info.try_emplace(TR_KEY_piece_length, TrBlockSize);
        info.try_emplace(TR_KEY_pieces, std::move(hashes));
        auto metainfo = tr_variant::Map{};
        metainfo.try_emplace(TR_KEY_info, std::move(info));
        if (!webseed.empty()) {
            metainfo.try_emplace(TR_KEY_url_list, webseed);
        }
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo(tr_variant_serde::benc().to_string(std::move(metainfo))));
        builder.set_paused(true);
        builder.set_sequential_download(true);
        return createTorrentAndWaitForVerifyDone(&builder);
    }

    static void receive(ConnectedPeer const& peer, std::vector<uint8_t> const& message)
    {
        sendFromRemote(peer.remote, message);
    }

    static void collectMessages(ConnectedPeer& peer)
    {
        receiveAtRemote(peer.remote, peer.input);
        if (!peer.handshaken) {
            if (peer.input.size() < 68U) {
                return;
            }
            EXPECT_EQ(19U, peer.input.front());
            peer.input.erase(peer.input.begin(), peer.input.begin() + 68U);
            peer.handshaken = true;
        }
        takeMessages(peer.input, [&peer](uint32_t const length, uint8_t const* const body) {
            if (length == 13U && body[0] == 6U) {
                peer.requests.push_back(
                    Request{ .piece = readUint32(body + 1U),
                             .offset = readUint32(body + 5U),
                             .length = readUint32(body + 9U) });
            } else if (length == 13U && body[0] == 8U) {
                ++peer.n_cancels;
            } else if (length == 1U && body[0] == 2U) {
                peer.interested = true;
            }
        });
    }

    [[nodiscard]] size_t requestCount()
    {
        auto count = size_t{};
        for (auto const& peer : peers_) {
            collectMessages(*peer);
            count += peer->requests.size();
        }
        return count;
    }

    [[nodiscard]] size_t spareBlocks()
    {
        auto spare = size_t{};
        blockingRunInSessionThread([this, &spare] { spare = session_->spare_request_blocks().value(); });
        return spare;
    }

    [[nodiscard]] tr_torrent* startBudgetTorrent(std::string_view const name, std::string_view const webseed = {})
    {
        auto* const tor = makeBudgetTorrent(name, webseed);
        tr_torrentStart(tor);
        EXPECT_TRUE(waitForStart(tor));
        return tor;
    }

    [[nodiscard]] size_t senderCount()
    {
        auto count = size_t{};
        blockingRunInSessionThread([this, &count] { count = tr::detail::tr_peerMgrCountSenders(peerManager()).count; });
        return count;
    }

    // Adds a peer to `tor` and waits until it unchokes us and we want its pieces.
    [[nodiscard]] ConnectedPeer& addSendingPeer(
        tr_torrent& tor,
        size_t const speed_blocks = 0U,
        std::optional<tr_piece_index_t> const only_piece = {})
    {
        auto& peer = addPeer(tor, true, speed_blocks, only_piece);
        EXPECT_TRUE(waitFor(
            [&peer]() {
                collectMessages(peer);
                return peer.interested;
            },
            15000));
        return peer;
    }

    // Connects a sending peer to each of `peer_torrents` while the whole budget is spoken for, so
    // they request nothing. Then frees the budget, queues `queued_blocks` writes behind paused
    // workers, and returns how many blocks a `requester` of `tor` is offered. Whether its request
    // then waits for finished writes ends up in `requests_deferred_`.
    [[nodiscard]] size_t blocksOfferedOnceTheBudgetFrees(
        tr_torrent* const tor,
        std::vector<tr_torrent*> const& peer_torrents,
        Requester const& requester = {},
        size_t const queued_blocks = 0U)
    {
        auto holder = std::unique_ptr<RequestBudgetPeer>{};
        blockingRunInSessionThread([tor, &holder] {
            holder = std::make_unique<RequestBudgetPeer>(*tor);
            holder->set_active_requests({ .begin = 0U, .end = BudgetBlocks });
        });
        EXPECT_EQ(0U, spareBlocks());
        for (auto* const peer_tor : peer_torrents) {
            std::ignore = addSendingPeer(*peer_tor);
        }
        EXPECT_EQ(0U, requestCount());

        // The peer manager's pulse would hand the spare blocks to the peers above, so it is stopped.
        tr::detail::set_workers_paused(session_->local_data, true);
        auto n_blocks = size_t{};
        blockingRunInSessionThread([this, tor, &peer_torrents, &requester, queued_blocks, &holder, &n_blocks] {
            tr::detail::tr_peerMgrStopBandwidthTimer(peerManager());
            holder.reset();
            for (auto block = tr_block_index_t{}; block < queued_blocks; ++block) {
                tor->save_block(block, zeroBlock(tor, block));
            }
            EXPECT_EQ(BudgetBlocks - queued_blocks, session_->spare_request_blocks());
            auto const senders = tr::detail::tr_peerMgrCountSenders(peerManager());
            EXPECT_EQ(peer_torrents.size(), senders.count);
            // The peers above found the budget full, which left a refill waiting for writes.
            clearDeferredRequests();
            auto peer = SeedRequestPeer{ *tor, requester.rate, requester.in_flight };
            if (!requester.has_pieces) {
                peer.setHasNone();
            }
            if (requester.counted) {
                peer.sender_count_id = senders.id;
                peer.sender_rate_byps = requester.counted_rate.base_quantity();
            }
            for (auto const& span : tr_peerMgrGetNextRequests(tor, &peer, BudgetBlocks)) {
                n_blocks += span.end - span.begin;
            }
            requests_deferred_ = requestsDeferred();
        });
        return n_blocks;
    }

    // Starts `tor` with the whole budget spoken for, so its webseed requests nothing. Then frees the
    // budget and resumes deferred requests, as a finished write does. Returns whether the webseed
    // requested in that refill.
    [[nodiscard]] bool webseedRequestsInARefill(tr_torrent* const tor)
    {
        auto holder = std::unique_ptr<RequestBudgetPeer>{};
        blockingRunInSessionThread([tor, &holder] {
            holder = std::make_unique<RequestBudgetPeer>(*tor);
            holder->set_active_requests({ .begin = 0U, .end = BudgetBlocks });
        });
        tr_torrentStart(tor);
        EXPECT_TRUE(waitForStart(tor));

        // In one session-thread call, so the webseed's own idle timer cannot request first.
        auto requested = false;
        blockingRunInSessionThread([this, tor, &holder, &requested] {
            EXPECT_FALSE(tr_torrentWebseed(tor, 0U).is_downloading);
            holder.reset();
            session_->defer_requests(tor->id());
            resumeDeferredRequests();
            requested = tr_torrentWebseed(tor, 0U).is_downloading;
            tr_torrentStop(tor);
        });
        return requested;
    }

    static auto constexpr LastBlocks = tr_block_index_t{ 2U };

    // Starts a torrent that needs only its first `n_blocks` blocks.
    [[nodiscard]] tr_torrent* startAlmostDoneTorrent(
        std::string_view const name,
        std::string_view const webseed = {},
        tr_block_index_t const n_blocks = LastBlocks)
    {
        auto* const tor = makeBudgetTorrent(name, webseed);
        blockingRunInSessionThread([tor, n_blocks] {
            for (auto block = n_blocks; block < tor->block_count(); ++block) {
                tor->save_block(block, zeroBlock(tor, block));
            }
        });
        EXPECT_TRUE(waitForInSessionThread(
            [tor, n_blocks] { return tor->left_until_done() == uint64_t{ n_blocks } * TrBlockSize; },
            MaxWaitMsec));
        tr_torrentStart(tor);
        EXPECT_TRUE(waitForStart(tor));
        return tor;
    }

    // As above, and connects a peer that all `n_blocks` blocks are requested from.
    [[nodiscard]] std::pair<tr_torrent*, ConnectedPeer&> startTorrentInEndgame(
        std::string_view const name,
        tr_block_index_t const n_blocks = LastBlocks)
    {
        auto* const tor = startAlmostDoneTorrent(name, {}, n_blocks);
        auto& peer = addSendingPeer(*tor);
        EXPECT_TRUE(waitFor([this, n_blocks] { return requestCount() == n_blocks; }, 15000));
        return { tor, peer };
    }

    // Every byte of a budget torrent is zero, so a block of any other `fill` fails its piece's hash.
    [[nodiscard]] static std::vector<uint8_t> blockMessage(Request const& request, uint8_t const fill = 0U)
    {
        auto message = std::vector<uint8_t>{};
        appendUint32(message, 9U + request.length);
        message.push_back(7U);
        appendUint32(message, request.piece);
        appendUint32(message, request.offset);
        message.resize(message.size() + request.length, fill);
        return message;
    }

    static void receiveBlock(ConnectedPeer const& peer, Request const& request, uint8_t const fill = 0U)
    {
        receive(peer, blockMessage(request, fill));
    }

    // A tr_peer_callback_webseed that counts the webseed's rejected blocks in the size_t at `count`.
    static void countRejections(tr_peer* const /*peer*/, tr_peer_event const& event, void* const count)
    {
        if (event.type == tr_peer_event::Type::ClientGotRej) {
            ++*static_cast<size_t*>(count);
        }
    }

    // Skips the only file of `tor`, which finishes it, and waits until the torrent is done.
    [[nodiscard]] bool skipTheOnlyFile(tr_torrent* const tor)
    {
        auto done = std::atomic<bool>{ false };
        auto const done_conn = tor->done_.connect_scoped([&done](tr_torrent*, bool) { done = true; });
        auto const file = tr_file_index_t{ 0U };
        tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, false);
        return waitForInSessionThread(
            [this, tor, &done] { return done.load() && !session_->local_data.admin_op_pending(tor->id()); },
            MaxWaitMsec);
    }

    void wantTheOnlyFile(tr_torrent* const tor)
    {
        blockingRunInSessionThread([tor] {
            auto const file = tr_file_index_t{ 0U };
            tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, true);
        });
    }

    [[nodiscard]] bool hasWishlist(tr_torrent const* const tor)
    {
        auto has = false;
        blockingRunInSessionThread([tor, &has] { has = tr::detail::tr_peerMgrHasWishlist(tor); });
        return has;
    }

    // Waits until `peer` has been sent a request.
    [[nodiscard]] static bool waitForRequests(ConnectedPeer& peer)
    {
        return waitFor(
            [&peer] {
                collectMessages(peer);
                return !peer.requests.empty();
            },
            MaxWaitMsec);
    }

    std::vector<std::unique_ptr<ConnectedPeer>> peers_;
    std::unique_ptr<tr_webseed> webseed_;
    bool requests_deferred_ = false;
};

class WebseedRequestBudgetTest
    : public RequestBudgetTest
    , public ::testing::WithParamInterface<bool>
{
};

class TorrentRemovalTest
    : public TorrentDiskIoWorkersTest
    , public ::testing::WithParamInterface<bool>
{
};

// Completes torrents whose files start in the incomplete dir.
class IncompleteDirWorkersTest : public TorrentDiskIoWorkersTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_incomplete_dir_enabled, true);
        TorrentDiskIoWorkersTest::SetUp();
    }

    // Completes `tor` from this thread by skipping the file that holds
    // its missing piece. A paused write holds back the disk barriers
    // until then. `before` runs on the session thread first. Returns the
    // torrent's current dir as the completeness callback saw it.
    [[nodiscard]] std::string completeBehindAWrite(tr_torrent* const tor, std::function<void()> const& before = {})
    {
        auto dir = std::string{};
        auto called = std::atomic<bool>{ false };
        tr_sessionSetCompletenessCallback(session_, [tor, &dir, &called](tr_torrent_id_t, tr_completeness, bool) {
            dir = tor->current_dir().sv();
            called = true;
        });

        tr::detail::set_workers_paused(session_->local_data, true);
        blockingRunInSessionThread([tor, &before] {
            auto const block = tor->block_span_for_piece(0U).begin;
            tor->save_block(block, zeroBlock(tor, block));
            if (before) {
                before();
            }
        });
        auto const file = tr_file_index_t{ 0U };
        tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, false);

        // the callback waits for the move out, which waits for the write
        blockingRunInSessionThread([&called] { EXPECT_FALSE(called); });
        tr::detail::set_workers_paused(session_->local_data, false);
        EXPECT_TRUE(waitFor([&called] { return called.load(); }, MaxWaitMsec));
        tr_sessionSetCompletenessCallback(session_, nullptr);
        return dir;
    }

    void expectFilesIn(tr_torrent* const tor, std::string_view const dir)
    {
        blockingRunInSessionThread([tor, dir] {
            EXPECT_EQ(dir, tor->current_dir().sv());
            EXPECT_TRUE(std::empty(tor->incomplete_dir()));
            for (auto file = tr_file_index_t{ 1U }; file < tor->file_count(); ++file) {
                auto const found = tor->find_file(file);
                ASSERT_TRUE(found);
                EXPECT_EQ(dir, found->base);
            }
        });
    }
};

class WriteBudgetTest
    : public TorrentDiskIoWorkersTest
    , public ::testing::WithParamInterface<int64_t>
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_disk_write_budget_mib, GetParam());
        TorrentDiskIoWorkersTest::SetUp();
    }
};

} // namespace

// A peer downloading from a seed. Unlike the fixtures above, this one
// follows TR_LOCAL_DATA_WORKERS and TR_LOCAL_DATA_SHUFFLE, so CI serves
// its requests on every backend. Outside the anonymous namespace so that
// tr_torrent::ResumeHelper can befriend it.
class UploadTest : public TorrentDiskIoTestBase
{
protected:
    static auto constexpr PieceSize = uint32_t{ 2U * TrBlockSize };
    static auto constexpr PieceCount = uint32_t{ 4U };
    static auto constexpr TotalSize = uint64_t{ PieceSize } * PieceCount;
    static auto constexpr MsgRequest = uint8_t{ 6U };
    static auto constexpr MsgPiece = uint8_t{ 7U };
    static auto constexpr MsgCancel = uint8_t{ 8U };
    static auto constexpr MsgReject = uint8_t{ 16U };
    static auto constexpr MsgLtep = uint8_t{ 20U };
    static auto constexpr DontHaveId = uint8_t{ 7U }; // chosen by the peer

    struct Reply {
        uint8_t id = 0U;
        uint32_t piece = 0U;
        uint32_t offset = 0U;
        std::string data;
    };

    void TearDown() override
    {
        blockingRunInSessionThread([this] { msgs_.reset(); });
        if (remote_ != InvalidSocket) {
            evutil_closesocket(remote_);
        }
        TorrentDiskIoTestBase::TearDown();
    }

    // Bytes that differ from block to block, so that a misplaced block shows.
    [[nodiscard]] static std::string content(uint64_t const begin, uint64_t const len)
    {
        auto str = std::string{};
        str.reserve(len);
        for (auto byte = begin; byte < begin + len; ++byte) {
            str.push_back(static_cast<char>(((byte * 31U) + 7U) ^ (byte / TrBlockSize)));
        }
        return str;
    }

    [[nodiscard]] std::string seedPath() const
    {
        return tr_pathbuf{ tr_sessionGetDownloadDir(session_), "/upload.bin" }.c_str();
    }

    // A seed of `piece_count` pieces of content() in one file.
    [[nodiscard]] tr_torrent* makeSeed(uint32_t const piece_count = PieceCount)
    {
        auto const total_size = uint64_t{ PieceSize } * piece_count;
        auto const data = content(0U, total_size);
        auto hashes = std::string{};
        for (auto piece = uint32_t{}; piece < piece_count; ++piece) {
            auto const hash = tr_sha1::digest(std::string_view{ data }.substr(size_t{ piece } * PieceSize, PieceSize));
            hashes.append(reinterpret_cast<char const*>(std::data(hash)), std::size(hash));
        }

        createFileWithContents(seedPath(), data);

        auto info = tr_variant::Map{};
        info.try_emplace(TR_KEY_name, "upload.bin");
        info.try_emplace(TR_KEY_length, total_size);
        info.try_emplace(TR_KEY_piece_length, PieceSize);
        info.try_emplace(TR_KEY_pieces, std::move(hashes));
        auto metainfo = tr_variant::Map{};
        metainfo.try_emplace(TR_KEY_info, std::move(info));

        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo(tr_variant_serde::benc().to_string(std::move(metainfo))));
        builder.set_paused(true);
        auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
        EXPECT_TRUE(tor != nullptr && tor->is_done());
        return tor;
    }

    // Connects a peer that has finished its handshake, and unchokes it.
    void connectPeer(tr_torrent* const tor)
    {
        auto sockets = std::array<evutil_socket_t, 2>{ InvalidSocket, InvalidSocket };
        ASSERT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, sockets.data()));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));
        for (auto const sock : sockets) {
            growSocketBuffers(sock);
        }
        remote_ = sockets[1];
        local_ = sockets[0];

        blockingRunInSessionThread([this, tor, local = sockets[0]] {
            auto const address = *tr_address::from_string("127.0.0.2");
            auto io = tr_peerIo::new_incoming(
                session_,
                &session_->top_bandwidth_,
                tr_peer_socket_tcp::create(
                    *session_,
                    tr_socket_address{ address, tr_port::from_host(8080) },
                    static_cast<tr_socket_t>(local)));
            io->set_torrent_hash(tor->info_hash());
            io->set_supports_fext(true);
            io->set_supports_ltep(true);
            auto info = std::make_shared<tr_peer_info>(address, uint8_t{}, TR_PEER_FROM_INCOMING, [] { return tr_port{}; });
            msgs_ = tr_peerMsgs::create(
                *tor,
                std::move(info),
                std::move(io),
                tr_peer_id_t{},
                [](tr_peerMsgs*, tr_peer_event const&, void*) {},
                nullptr);
            msgs_->set_choke(false);
        });
    }

    // Marks every piece as needing a check before its data is sent, as
    // when its file has changed since it was last checked.
    void forgetCheckedPieces(tr_torrent* const tor)
    {
        blockingRunInSessionThread([tor] {
            auto const mtimes = std::vector<time_t>(tor->file_count());
            tr_torrent::ResumeHelper{ *tor }.load_checked_pieces(tr_bitfield{ tor->piece_count() }, std::data(mtimes));
        });
    }

    // Has the peer send its one request with `send_request`, and runs
    // `during` on the session thread while the read for that request is
    // in flight.
    void runDuringARead(std::function<void()> const& send_request, std::function<void()> const& during)
    {
        // A read is never in flight on the synchronous backend, so this
        // moves a session that has it to the backend with no threads.
        if (diskIoIsSynchronous()) {
            startThreadlessDiskIo(1U);
        }

        blockingRunInSessionThread([this] { tr::detail::set_workers_paused(session_->local_data, true); });

        // the read starts as soon as the request arrives
        send_request();
        auto const is_reading = [this] {
            auto n_requests = size_t{};
            blockingRunInSessionThread(
                [this, &n_requests] { n_requests = msgs_->active_req_count(tr_direction::PeerToClient); });
            return n_requests == 1U;
        };
        ASSERT_TRUE(waitFor(is_reading, MaxWaitMsec));

        blockingRunInSessionThread([this, &during] {
            during();
            tr::detail::set_workers_paused(session_->local_data, false);
        });
    }

    // Takes back the piece's first block, as a neighbor's failed hash
    // takes back a block that the two pieces share.
    static void loseFirstBlock(tr_torrent* const tor, tr_piece_index_t const piece)
    {
        // An incomplete torrent keeps its piece hashes in memory.
        if (!tor->metainfo_.piece_hashes()) {
            tor->metainfo_.set_piece_hashes(
                tr_torrent_metainfo::read_piece_hashes(tor->torrent_file(), tor->info_hash(), tor->piece_count()));
        }

        auto helper = tr_torrent::ResumeHelper{ *tor };
        auto blocks = helper.blocks();
        blocks.unset(tor->block_span_for_piece(piece).begin);
        helper.load_blocks(std::move(blocks));
    }

    void sendRaw(std::vector<uint8_t> const& bytes) const
    {
        sendFromRemote(remote_, bytes);
    }

#ifdef __linux__
    // The session's end of the peer connection wakes for reading once this many bytes are waiting.
    [[nodiscard]] int readLowWatermark() const
    {
        auto lowat = 0;
        auto len = socklen_t{ sizeof(lowat) };
        EXPECT_EQ(0, getsockopt(local_, SOL_SOCKET, SO_RCVLOWAT, &lowat, &len));
        return lowat;
    }
#endif

    void request(uint32_t const piece, uint32_t const offset) const
    {
        sendBlockMessage(MsgRequest, piece, offset);
    }

    void cancel(uint32_t const piece, uint32_t const offset) const
    {
        sendBlockMessage(MsgCancel, piece, offset);
    }

    void sendBlockMessage(uint8_t const id, uint32_t const piece, uint32_t const offset) const
    {
        auto message = std::vector<uint8_t>{};
        appendUint32(message, 13U);
        message.push_back(id);
        appendUint32(message, piece);
        appendUint32(message, offset);
        appendUint32(message, TrBlockSize);
        sendFromRemote(remote_, message);
    }

    // Has the peer advertise lt_donthave.
    void advertiseDontHave() const
    {
        static auto constexpr Handshake = "d1:md11:lt_donthavei7eee"sv;
        auto message = std::vector<uint8_t>{};
        appendUint32(message, 2U + std::size(Handshake));
        message.push_back(MsgLtep);
        message.push_back(0U);
        message.insert(std::end(message), std::begin(Handshake), std::end(Handshake));
        sendRaw(message);
    }

    // Reads what the session has sent, keeping its pieces, rejects, and don't-haves.
    // Returns how many of those have arrived so far.
    size_t collectReplies()
    {
        receiveAtRemote(remote_, input_);
        takeMessages(input_, [this](uint32_t const length, uint8_t const* const body) {
            if (length >= 13U && (body[0] == MsgPiece || body[0] == MsgReject)) {
                auto data = std::string{};
                if (body[0] == MsgPiece) {
                    data.assign(reinterpret_cast<char const*>(body + 9U), length - 9U);
                }
                replies_.emplace_back(
                    Reply{ .id = body[0],
                           .piece = readUint32(body + 1U),
                           .offset = readUint32(body + 5U),
                           .data = std::move(data) });
            } else if (length == 6U && body[0] == MsgLtep && body[1] == DontHaveId) {
                replies_.emplace_back(Reply{ .id = MsgLtep, .piece = readUint32(body + 2U), .data = {} });
            }
        });

        return std::size(replies_);
    }

    // The peer manager pulses its peers to refill their output buffers.
    // This peer isn't in a swarm, so pulse it here.
    [[nodiscard]] bool waitForReplies(size_t const n)
    {
        return waitFor(
            [this, n] {
                blockingRunInSessionThread([this] { msgs_->pulse(); });
                return collectReplies() >= n;
            },
            MaxWaitMsec);
    }

    static void expectPiece(Reply const& reply)
    {
        EXPECT_EQ(MsgPiece, reply.id);
        EXPECT_EQ(content((uint64_t{ reply.piece } * PieceSize) + reply.offset, TrBlockSize), reply.data)
            << reply.piece << ':' << reply.offset;
    }

    std::vector<Reply> replies_;

private:
    std::shared_ptr<tr_peerMsgs> msgs_;
    evutil_socket_t remote_ = InvalidSocket;
    evutil_socket_t local_ = InvalidSocket; // owned by msgs_
    std::vector<uint8_t> input_;
};

TEST_P(WriteBudgetTest, followsTheSettingAtStartupAndRuntime)
{
    auto const automatic = tr::detail::write_budget_for_memory(tr::platform::get_memory_size());
    auto const check = [this, automatic](int64_t const budget_mib) {
        // Zero leaves the size to the session.
        auto const bytes = budget_mib != 0 ? static_cast<uint64_t>(budget_mib) * MiB : automatic;
        EXPECT_EQ(bytes, session_->effective_write_budget_bytes());
        EXPECT_EQ(bytes / TrBlockSize, session_->spare_request_blocks().value());
        EXPECT_EQ(std::min(bytes / 2U, 32U * MiB), session_->local_data.retained_bytes());
    };

    blockingRunInSessionThread([&] { check(GetParam()); });

    for (auto const budget_mib : { int64_t{ 0 }, int64_t{ 1 }, int64_t{ 64 }, int64_t{ 128 } }) {
        SCOPED_TRACE(budget_mib);
        auto config = tr_sessionGetSettings(session_);
        config.insert_or_assign(TR_KEY_disk_write_budget_mib, budget_mib);
        tr_sessionSet(session_, config);
        blockingRunInSessionThread([&] { check(budget_mib); });
    }
}

INSTANTIATE_TEST_SUITE_P(WriteBudget, WriteBudgetTest, ::testing::Values(int64_t{ 0 }, int64_t{ 1 }, int64_t{ 64 }));

TEST_F(TorrentDiskIoWorkersTest, writeBatchSettingsReachLocalDataAtStartupAndRuntime)
{
    // At startup: the 0 ms that the fixture's quiet defaults set.
    blockingRunInSessionThread([this] { EXPECT_EQ(std::chrono::milliseconds{ 0 }, session_->local_data.write_hold().time); });

    struct Case {
        int64_t budget_mib;
        int64_t mib;
        int64_t ms;
        uint64_t hold_bytes;
        std::chrono::milliseconds hold_time;
    };
    auto const cases = std::array{
        Case{ .budget_mib = 64, .mib = 4, .ms = 250, .hold_bytes = 4U * MiB, .hold_time = std::chrono::milliseconds{ 250 } },
        Case{ .budget_mib = 64, .mib = 16, .ms = 250, .hold_bytes = 16U * MiB, .hold_time = std::chrono::milliseconds{ 250 } },
        // Leave space for one block in the retained buffer cache.
        Case{ .budget_mib = 16,
              .mib = 16,
              .ms = 250,
              .hold_bytes = (8U * MiB) - TrBlockSize,
              .hold_time = std::chrono::milliseconds{ 250 } },
        Case{ .budget_mib = 1,
              .mib = 16,
              .ms = 250,
              .hold_bytes = (MiB / 2U) - TrBlockSize,
              .hold_time = std::chrono::milliseconds{ 250 } },
        // The retained buffer cache has a 32 MiB limit.
        Case{ .budget_mib = 16384,
              .mib = 2048,
              .ms = 10000,
              .hold_bytes = (32U * MiB) - TrBlockSize,
              .hold_time = std::chrono::milliseconds{ 5000 } },
    };
    for (auto const& c : cases) {
        SCOPED_TRACE(c.mib);
        auto config = tr_sessionGetSettings(session_);
        config.insert_or_assign(TR_KEY_disk_write_budget_mib, c.budget_mib);
        config.insert_or_assign(TR_KEY_disk_write_batch_mib, c.mib);
        config.insert_or_assign(TR_KEY_disk_write_batch_ms, c.ms);
        tr_sessionSet(session_, config);
        blockingRunInSessionThread([&] {
            EXPECT_EQ(c.hold_bytes, session_->local_data.write_hold().bytes);
            EXPECT_EQ(c.hold_time, session_->local_data.write_hold().time);
        });
    }
}

TEST(WriteBudgetForMemoryTest, isASixteenthOfMemoryFromOneTo64MiB)
{
    static auto constexpr GiB = 1024U * MiB;

    EXPECT_EQ(8U * MiB, tr::detail::write_budget_for_memory(128U * MiB));
    EXPECT_EQ(32U * MiB, tr::detail::write_budget_for_memory(512U * MiB));
    EXPECT_EQ(64U * MiB, tr::detail::write_budget_for_memory(GiB));
    EXPECT_EQ(64U * MiB, tr::detail::write_budget_for_memory(64U * GiB));

    EXPECT_EQ(MiB, tr::detail::write_budget_for_memory(8U * MiB));
    EXPECT_EQ(MiB, tr::detail::write_budget_for_memory(uint64_t{ 0U }));
}

TEST(WriteBudgetForMemoryTest, unknownMemoryCountsAs512MiB)
{
    EXPECT_EQ(tr::detail::write_budget_for_memory(512U * MiB), tr::detail::write_budget_for_memory(std::nullopt));
}

TEST_F(TorrentDiskIoTest, blockIsNotOursUntilItsWriteFinishes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;

    blockingRunInSessionThread([this, tor, block] {
        ASSERT_TRUE(tor->on_block_received(block));
        tor->save_block(block, zeroBlock(tor, block));

        // the write hasn't finished, so the block isn't ours yet
        EXPECT_FALSE(tor->has_block(block));
        EXPECT_TRUE(tor->has_block_or_pending(block));

        // and a second copy of it is refused while that write is in flight
        EXPECT_FALSE(tor->on_block_received(block));

        pump();
        EXPECT_TRUE(tor->has_block(block));

        // now that we have it, another copy is still refused
        EXPECT_FALSE(tor->on_block_received(block));
    });
}

TEST_F(TorrentDiskIoTest, writeHoldEndsWhenAllMissingWantedBytesArePending)
{
    static auto constexpr PieceSize = 24576U; // The middle block spans both pieces.
    auto* const tor = zeroPiecesTorrentInit("hold-wanted", PieceSize, 2U, { PieceSize, PieceSize });

    blockingRunInSessionThread([this, tor] {
        auto const files = std::array<tr_file_index_t, 1U>{ 0U };
        tor->set_files_wanted(files, false);

        auto& local_data = session_->local_data;
        local_data.set_write_hold({ .bytes = uint64_t{ 4U } * TrBlockSize, .time = std::chrono::hours{ 1 } });
        auto const before = local_data.stats().blocks_written;
        tor->save_block(0U, zeroBlock(tor, 0U));
        tor->save_block(1U, zeroBlock(tor, 1U));
        pump();
        EXPECT_EQ(before, local_data.stats().blocks_written);

        tor->save_block(2U, zeroBlock(tor, 2U));
        pump();
        EXPECT_EQ(before + 3U, local_data.stats().blocks_written);
    });
}

TEST_F(TorrentDiskIoTest, writeHoldEndsWhileStopCloseIsPending)
{
    auto* const tor = zeroPiecesTorrentInit("hold-stop", size_t{ 2U } * TrBlockSize, 2U);

    blockingRunInSessionThread([this, tor] {
        auto& local_data = session_->local_data;
        local_data.set_write_hold({ .bytes = uint64_t{ 4U } * TrBlockSize, .time = std::chrono::hours{ 1 } });
        tor->save_block(0U, zeroBlock(tor, 0U));
        EXPECT_TRUE(local_data.has_held_writes());
        tr_torrentStop(tor);
        EXPECT_FALSE(local_data.has_held_writes());

        ASSERT_TRUE(tor->on_block_received(1U));
        tor->save_block(1U, zeroBlock(tor, 1U));
        EXPECT_FALSE(local_data.has_held_writes());
        local_data.end_write_hold();
        pump();
    });
}

TEST_F(TorrentDiskIoTest, writeHoldContinuesAfterResumeWhileStopCloseIsPending)
{
    auto* const tor = zeroPiecesTorrentInit("hold-resume", size_t{ 2U } * TrBlockSize, 2U);
    startTorrent(tor);

    blockingRunInSessionThread([this, tor] {
        ASSERT_TRUE(tor->is_running());
        auto& local_data = session_->local_data;
        local_data.set_write_hold({ .bytes = uint64_t{ 4U } * TrBlockSize, .time = std::chrono::hours{ 1 } });
        tor->save_block(0U, zeroBlock(tor, 0U));
        EXPECT_TRUE(local_data.has_held_writes());
        tr_torrentStop(tor);
        ASSERT_FALSE(tor->is_running());
        EXPECT_FALSE(local_data.has_held_writes());
        EXPECT_FALSE(tor->has_block(0U));
        EXPECT_TRUE(tor->has_block_or_pending(0U));

        tr_torrentStart(tor);
        ASSERT_TRUE(tor->is_running());
        ASSERT_TRUE(tor->on_block_received(1U));
        tor->save_block(1U, zeroBlock(tor, 1U));
        EXPECT_TRUE(local_data.has_held_writes());
        local_data.end_write_hold();
        pump();
    });
}

TEST_F(TorrentDiskIoTest, onlyBlocksBeingWrittenArePending)
{
    auto* const tor = zeroPiecesTorrentInit("pending-writes", size_t{ 4U } * TrBlockSize, 4U);
    auto const last = tor->block_count() - 1U;
    auto const is_saved = [last](tr_block_index_t const block) {
        return block == 1U || block == 6U || block == last;
    };

    blockingRunInSessionThread([this, tor, &is_saved] {
        for (auto block = tr_block_index_t{}; block < tor->block_count(); ++block) {
            if (is_saved(block)) {
                tor->save_block(block, zeroBlock(tor, block));
            }
        }

        // the saved blocks are pending, and the ones between them are not
        for (auto block = tr_block_index_t{}; block < tor->block_count(); ++block) {
            EXPECT_EQ(is_saved(block), tor->has_block_or_pending(block)) << block;
        }

        pump();
        for (auto block = tr_block_index_t{}; block < tor->block_count(); ++block) {
            EXPECT_EQ(is_saved(block), tor->has_block(block)) << block;
        }

        // a write after the others finished is pending too
        tor->save_block(0U, zeroBlock(tor, 0U));
        EXPECT_TRUE(tor->has_block_or_pending(0U));
        EXPECT_FALSE(tor->has_block(0U));
        pump();
        EXPECT_TRUE(tor->has_block(0U));
    });
}

TEST_F(TorrentDiskIoTest, failedWriteStopsTorrent)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    startTorrent(tor);
    ASSERT_TRUE(waitForStart(tor));

    blockingRunInSessionThread([tor, block] {
        ASSERT_TRUE(tor->on_block_received(block));
        EXPECT_FALSE(tor->error().is_local_error());

        tor->on_block_written(block, tr_error::from_errno(ENOSPC));

        EXPECT_TRUE(tor->error().is_local_error());
        EXPECT_FALSE(tor->is_running());

        // the block was not counted, and is no longer pending
        EXPECT_FALSE(tor->has_block(block));
        EXPECT_FALSE(tor->has_block_or_pending(block));
    });
}

TEST_F(TorrentDiskIoTest, failedWriteStopsATorrentThatHasAnEarlierError)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    startTorrent(tor);
    ASSERT_TRUE(waitForStart(tor));

    blockingRunInSessionThread([tor] {
        tor->error().set_local_error("earlier");
        ASSERT_TRUE(tor->is_running());

        auto const error = tr_error::from_errno(ENOSPC);
        tor->on_block_written(0U, error);

        // the error shown is the one that stopped it
        EXPECT_FALSE(tor->is_running());
        EXPECT_EQ(error.message(), tor->error().errmsg());
    });
}

TEST_F(TorrentDiskIoTest, writtenPieceIsNotAdvertisedUntilItsHashCompletes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0U);
    blockingRunInSessionThread([this, tor, span] {
        ASSERT_TRUE(tor->is_piece_checked(0U));
        for (auto block = span.begin; block < span.end; ++block) {
            tor->save_block(block, zeroBlock(tor, block));
        }

        // every block is written, but the last one waits for the hash
        pump();
        EXPECT_EQ(1U, tor->count_missing_blocks_in_piece(0U));
        EXPECT_FALSE(tor->has_piece(0U));
        EXPECT_FALSE(tor->has_all());
        EXPECT_EQ(std::byte{}, tor->create_piece_bitfield().front() & std::byte{ 0x80 });

        pump();
        EXPECT_TRUE(tor->has_piece(0U));
        EXPECT_TRUE(tor->has_all());
        EXPECT_TRUE(tor->is_piece_checked(0U));
        EXPECT_EQ(std::byte{ 0x80 }, tor->create_piece_bitfield().front() & std::byte{ 0x80 });
    });
}

// The file is set back an hour after its last write, so the saved mtime
// matches it only if it was read from the disk. The resume file is saved
// before the file closes, as the save timer may do, so the mtime is saved
// only if recording it marks the torrent dirty.
TEST_F(TorrentDiskIoTest, aCompletedFileSavesItsMtime)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0U);
    blockingRunInSessionThread([this, tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            tor->save_block(block, zeroBlock(tor, block));
        }

        // the writes, then the hash that completes the file
        pump(tr::detail::DiskThread::Worker);
        pump(tr::detail::DiskThread::Worker);
        ASSERT_TRUE(tor->has_file(0U));
        setMtimeAnHourAgo(tr_torrentFindFile(tor, 0U));
        tor->save_resume_file();

        // the file's close
        pump(tr::detail::DiskThread::ShortLane);
    });
    expectSavedMtimesMatchDisk(tor);
}

// A verify cut short saves no mtimes. The pieces it didn't reach were
// checked against the files as they were before.
TEST_F(TorrentDiskIoTest, aStoppedVerifySavesNoMtimes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const before = savedMtimes(tor);
    ASSERT_EQ(tor->file_count(), std::size(before));
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        setMtimeAnHourAgo(tr_torrentFindFile(tor, file));
    }

    startVerify(tor);
    tr_torrentStop(tor);
    blockingRunInSessionThread([this] { pump(); });
    EXPECT_EQ(TR_STATUS_STOPPED, tr_torrentStat(tor).activity);
    EXPECT_EQ(before, savedMtimes(tor));
}

TEST_F(TorrentDiskIoTest, failedHashNeverMakesThePieceAvailable)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0U);
    blockingRunInSessionThread([this, tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            auto data = zeroBlock(tor, block);
            std::ranges::fill(*data, uint8_t{ 1U });
            tor->save_block(block, std::move(data));
        }
        pump();
        EXPECT_EQ(1U, tor->count_missing_blocks_in_piece(0U));
        EXPECT_FALSE(tor->has_piece(0U));
        EXPECT_EQ(std::byte{}, tor->create_piece_bitfield().front() & std::byte{ 0x80 });

        // the piece is downloaded again, block by block
        pump();
        for (auto block = span.begin; block < span.end; ++block) {
            EXPECT_FALSE(tor->has_block_or_pending(block));
        }
        EXPECT_FALSE(tor->has_piece(0U));
        EXPECT_EQ(std::byte{}, tor->create_piece_bitfield().front() & std::byte{ 0x80 });
    });
}

TEST_F(TorrentDiskIoTest, hashResultForInvalidatedPieceIsDropped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);
    auto n_completed = size_t{};
    auto const tag = tor->piece_completed_.connect_scoped([&n_completed](tr_torrent*, tr_piece_index_t) { ++n_completed; });

    blockingRunInSessionThread([this, tor, span, &n_completed] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }

        // deliver the writes, which leaves the piece's hash in flight
        pump();
        EXPECT_EQ(1U, tor->count_missing_blocks_in_piece(0));
        EXPECT_FALSE(tor->has_piece(0));

        // Invalidate the piece while its hash is still in flight.
        // The hash is now about a version of the piece that no longer
        // exists, so delivering it must not mark the piece complete again.
        tor->set_has_piece(0, false);
        pump();
        EXPECT_FALSE(tor->has_piece(0));
        EXPECT_EQ(span.end - span.begin, tor->count_missing_blocks_in_piece(0));
        EXPECT_EQ(0U, n_completed);
    });
}

TEST_F(TorrentDiskIoTest, lazyCheckOfALostPieceIsDropped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([this, tor] {
        // a read from a piece whose files changed since its last check...
        tor->checked_pieces_.set(0, false);
        auto read_error = std::optional<tr_error>{};
        auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(0));
        tor->read_piece_data(0, 0, length, [&read_error](auto, auto, tr_error const& error, auto) { read_error = error; });
        EXPECT_FALSE(read_error.has_value());

        // ...loses the piece while its hash is in flight, as when a neighbor's
        // failed hash takes back a block they share. The hash may have read
        // that block mid-rewrite, so neither its result nor the data counts.
        tor->set_has_piece(0, false);
        pump();
        pump();
        ASSERT_TRUE(read_error.has_value());
        EXPECT_TRUE(*read_error);
        EXPECT_FALSE(tor->is_piece_checked(0));
        EXPECT_TRUE(tor->error().empty()) << tor->error().errmsg();
    });
}

// A seed has no piece hashes in memory. The first piece it must check
// before sending reads them all from its .torrent file. It keeps them
// until every piece is checked.
TEST_F(TorrentDiskIoTest, aSeedChecksAPieceAgainstItsTorrentFile)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_LT(1U, tor->piece_count());

    blockingRunInSessionThread([this, tor] {
        ASSERT_EQ(nullptr, tor->metainfo().piece_hashes());
        tor->checked_pieces_.set(0, false);
        tor->checked_pieces_.set(1, false);

        auto const check = [this, tor](tr_piece_index_t const piece) {
            auto read_error = std::optional<tr_error>{};
            auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(piece));
            tor->read_piece_data(piece, 0, length, [&read_error](auto, auto, tr_error const& error, auto) {
                read_error = error;
            });

            // the hashes if they aren't in yet, the check, then the read
            pump();
            pump();
            pump();
            ASSERT_TRUE(read_error.has_value());
            EXPECT_FALSE(*read_error) << *read_error;
            EXPECT_TRUE(tor->is_piece_checked(piece));
        };

        check(0);
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());

        check(1);
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });
}

// A hash that can't be read says nothing about the piece. The piece isn't
// sent, and stays had and unchecked. Able to check no piece, the torrent stops.
TEST_F(TorrentDiskIoTest, aLazyCheckWithoutTheTorrentFileSendsNothing)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto const torrent_file = tor->torrent_file();
    ASSERT_TRUE(tr_sys_path_remove(torrent_file));
    startTorrent(tor);

    blockingRunInSessionThread([this, tor, &torrent_file] {
        ASSERT_TRUE(tor->is_running());
        tor->checked_pieces_.set(0, false);
        auto read_error = std::optional<tr_error>{};
        auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(0));
        tor->read_piece_data(0, 0, length, [&read_error](auto, auto, tr_error const& error, auto) { read_error = error; });
        pump();
        pump();

        ASSERT_TRUE(read_error.has_value());
        EXPECT_TRUE(*read_error);
        EXPECT_TRUE(tor->has_piece(0));
        EXPECT_FALSE(tor->is_piece_checked(0));
        EXPECT_TRUE(tor->error().is_local_error());
        EXPECT_TRUE(tor->error().errmsg().contains(torrent_file)) << tor->error().errmsg();
        EXPECT_TRUE(tor->is_running()); // a peer may be the caller, so it stops on a later turn
    });
    blockingRunInSessionThread([tor] { EXPECT_FALSE(tor->is_running()); });
}

// A tracker edit rewrites the .torrent file. A piece check that was
// waiting for the piece hashes still gets them.
TEST_F(TorrentDiskIoTest, aTrackerEditDuringAPieceCheckKeepsThePiece)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    startTorrent(tor);

    blockingRunInSessionThread([this, tor] {
        ASSERT_EQ(nullptr, tor->metainfo().piece_hashes());
        tor->checked_pieces_.set(0U, false);
        auto read_error = std::optional<tr_error>{};
        auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(0U));
        tor->read_piece_data(0U, 0U, length, [&read_error](auto, auto, tr_error const& error, auto) { read_error = error; });

        EXPECT_TRUE(tor->set_announce_list("https://a.invalid/announce\nhttps://b.invalid/announce"));
        pump();
        pump();
        pump();
        ASSERT_TRUE(read_error.has_value());
        EXPECT_FALSE(*read_error) << *read_error;
        EXPECT_TRUE(tor->is_piece_checked(0U));
        EXPECT_TRUE(tor->is_running());
        EXPECT_TRUE(tor->error().empty()) << tor->error().errmsg();
    });
}

TEST_F(TorrentDiskIoTest, stoppingCancelsInFlightLazyPieceCheckAndClosesFiles)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([this, tor] {
        tor->checked_pieces_.set(0, false);

        auto read_error = std::optional<tr_error>{};
        auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(0));
        tor->read_piece_data(0, 0, length, [&read_error](auto, auto, tr_error const& error, auto) { read_error = error; });
        EXPECT_FALSE(read_error.has_value());

        // Stopping cancels the waiter immediately so the in-flight check does
        // not enqueue a read behind close_torrent() and reopen a closed file.
        tor->stop_now();
        EXPECT_TRUE(read_error.has_value());
        if (read_error) {
            EXPECT_TRUE(*read_error);
        }

        pump();
        pump();
    });
    EXPECT_TRUE(poolHoldsNoFilesOf(tor));
}

TEST_F(TorrentDiskIoTest, canceledLazyPieceCheckDoesNotSettleLaterWaiter)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    // Stage a corrupt copy at a second location.
    auto const new_dir = tr_pathbuf{ sandboxDir(), "/corrupt-location"sv };
    auto const corrupt_file = tr_pathbuf{ new_dir, '/', tor->file_subpath(0U) };
    createFileWithContents(corrupt_file, std::string(tor->file_size(0U), 'X'));

    blockingRunInSessionThread([this, tor, &new_dir] {
        tor->checked_pieces_.set(0, false);

        auto first_error = std::optional<tr_error>{};
        auto const length = std::min<uint32_t>(TrBlockSize, tor->piece_size(0));
        tor->read_piece_data(0, 0, length, [&first_error](auto, auto, tr_error const& error, auto) { first_error = error; });
        EXPECT_FALSE(first_error.has_value());

        // Stop cancels the first waiter while its check against the valid file is still in flight.
        tor->stop_now();
        EXPECT_TRUE(first_error.has_value());
        if (first_error) {
            EXPECT_TRUE(*first_error);
        }

        // Relocate without moving files and queue a second lazy check behind the barrier.
        tr_torrentSetLocation(tor, new_dir, false, nullptr);
        auto second_error = std::optional<tr_error>{};
        tor->read_piece_data(0, 0, length, [&second_error](auto, auto, tr_error const& error, auto) { second_error = error; });
        EXPECT_FALSE(second_error.has_value());

        // The first check passes against the old dir, but its token is stale; the second
        // check hashes the corrupt file at the new dir and fails the second waiter.
        pump();
        pump();
        EXPECT_TRUE(second_error.has_value());
        if (second_error) {
            EXPECT_TRUE(*second_error);
        }
        EXPECT_FALSE(tor->is_piece_checked(0));
    });
}

TEST_F(TorrentDiskIoTest, blockSharedByTwoPiecesCountsOnceBothPass)
{
    auto* const tor = straddlingTorrentInit();
    ASSERT_NE(nullptr, tor);
    auto n_completed = size_t{};
    auto const tag = tor->piece_completed_.connect_scoped([&n_completed](tr_torrent*, tr_piece_index_t) { ++n_completed; });

    blockingRunInSessionThread([this, tor, &n_completed] {
        // the middle block's write leaves both hashes in flight
        writeStraddlingBlocks(tor, false);
        EXPECT_FALSE(tor->has_block(1U));
        EXPECT_TRUE(tor->has_block_or_pending(1U));
        EXPECT_EQ(0U, n_completed);

        // whichever hash lands first
        pump();
        EXPECT_EQ(2U, n_completed);
        EXPECT_TRUE(tor->has_all());
    });
}

// A file is complete once the last of its pieces is, in any order the
// pieces complete, and its partial suffix comes off then and not before.
TEST_F(TorrentDiskIoTest, aFileCompletesWithTheLastOfItsPieces)
{
    // Six pieces of two blocks. File 0 ends halfway through block 7, in
    // piece 3; file 1 ends halfway through block 8, in piece 4; file 2
    // has the rest. So pieces 3 and 4 each hold two files' blocks, and
    // blocks 7 and 8 each hold two files' bytes.
    static auto constexpr HalfBlock = uint64_t{ TrBlockSize / 2U };
    tr_sessionSetIncompleteFileNamingEnabled(session_, true);

    struct Step {
        tr_piece_index_t piece;
        std::array<bool, 3U> complete;
    };

    // Each file completes with a piece that has some of its blocks before
    // it, after it, or both. Files 1 and 2 complete with piece 4: the last
    // piece of one and the first of the other.
    static auto constexpr Steps = std::to_array<Step>({
        { .piece = 5U, .complete = { false, false, false } },
        { .piece = 3U, .complete = { false, false, false } },
        { .piece = 0U, .complete = { false, false, false } },
        { .piece = 4U, .complete = { false, true, true } },
        { .piece = 2U, .complete = { false, true, true } },
        { .piece = 1U, .complete = { true, true, true } },
    });

    // The other way around: file 1 completes with its first piece, 3, and
    // file 2 with its last, 5.
    static auto constexpr OtherSteps = std::to_array<Step>({
        { .piece = 4U, .complete = { false, false, false } },
        { .piece = 3U, .complete = { false, true, false } },
        { .piece = 5U, .complete = { false, true, true } },
        { .piece = 0U, .complete = { false, true, true } },
        { .piece = 1U, .complete = { false, true, true } },
        { .piece = 2U, .complete = { true, true, true } },
    });

    auto const download = [this](std::string_view const name, std::span<Step const> const steps) {
        auto* const tor = zeroPiecesTorrentInit(
            name,
            size_t{ 2U } * TrBlockSize,
            6U,
            { 15U * HalfBlock, 2U * HalfBlock, 7U * HalfBlock });
        ASSERT_NE(nullptr, tor);

        auto const is_renamed = [tor](tr_file_index_t const file) {
            auto const path = tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(file) };
            return tr_sys_path_exists(path) && !tr_sys_path_exists(tr_pathbuf{ path, tr_torrent_files::PartialFileSuffix });
        };

        blockingRunInSessionThread([this, tor, name, steps, &is_renamed] {
            for (auto const& [piece, complete] : steps) {
                for (auto [block, end] = tor->block_span_for_piece(piece); block < end; ++block) {
                    tor->save_block(block, zeroBlock(tor, block));
                }

                // the writes, the hash, and the closes that strip suffixes,
                // each queued by the one before
                pump();
                while (tr::detail::step(session_->local_data)) {
                    pump();
                }

                ASSERT_TRUE(tor->has_piece(piece));
                for (tr_file_index_t file = 0U; file < std::size(complete); ++file) {
                    EXPECT_EQ(complete[file], tor->has_file(file)) << name << " piece " << piece << " file " << file;
                    EXPECT_EQ(complete[file], is_renamed(file)) << name << " piece " << piece << " file " << file;
                }
            }
        });
    };

    download("by-piece-4", Steps);
    download("by-piece-3", OtherSteps);
}

TEST_F(TorrentDiskIoTest, blockSharedWithAFailedPieceIsDownloadedAgain)
{
    auto* const tor = straddlingTorrentInit();
    ASSERT_NE(nullptr, tor);
    auto n_completed = size_t{};
    auto const tag = tor->piece_completed_.connect_scoped([&n_completed](tr_torrent*, tr_piece_index_t) { ++n_completed; });

    // Piece 0's hash passes first. The block they share still waits for
    // piece 1, which fails and takes the block back.
    blockingRunInSessionThread([this, tor, &n_completed] {
        writeStraddlingBlocks(tor, true);
        pump();
        EXPECT_EQ(0U, n_completed);
        EXPECT_TRUE(tor->has_block(0U));
        EXPECT_FALSE(tor->has_block_or_pending(1U));
        EXPECT_FALSE(tor->has_block_or_pending(2U));
    });
}

TEST_F(TorrentDiskIoTest, smallV1PieceFailureDoesNotInvalidateNeighbors)
{
    static auto constexpr PieceSize = size_t{ 8192U };
    static auto constexpr PieceCount = tr_piece_index_t{ 4U };
    auto* const tor = zeroPiecesTorrentInit("small-v1-failure", PieceSize, PieceCount);
    ASSERT_NE(nullptr, tor);
    ASSERT_EQ(PieceCount, tor->block_count());

    blockingRunInSessionThread([this, tor] {
        for (auto block = tr_block_index_t{}; block < tor->block_count(); ++block) {
            auto data = zeroBlock(tor, block);
            if (block == 1U) {
                std::ranges::fill(*data, uint8_t{ 1U });
            }
            tor->save_block(block, std::move(data));
        }
        pump();
        pump();

        EXPECT_TRUE(tor->has_piece(0U));
        EXPECT_FALSE(tor->has_piece(1U));
        EXPECT_TRUE(tor->has_piece(2U));
        EXPECT_TRUE(tor->has_piece(3U));
        EXPECT_TRUE(tor->has_block(0U));
        EXPECT_FALSE(tor->has_block_or_pending(1U));
        EXPECT_TRUE(tor->has_block(2U));
        EXPECT_TRUE(tor->has_block(3U));
        EXPECT_EQ(3U * PieceSize, tor->has_total());
    });
}

TEST_F(TorrentDiskIoTest, blockArrivingDuringVerificationIsRefused)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    auto verified = std::atomic<bool>{ false };
    auto const tag = session_->verify_done_.connect_scoped([&verified](tr_torrent_id_t) { verified = true; });

    blockingRunInSessionThread([tor, block] {
        tr_torrentVerify(tor);

        // Stopping the torrent doesn't stop a webseed fetch, so its block
        // can still arrive. The verify may have scanned the piece already.
        EXPECT_FALSE(tor->on_block_received(block));
        EXPECT_FALSE(tor->has_block_or_pending(block));
    });

    // the verify reads through the disk workers
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&verified]() { return verified.load(); }, MaxWaitMsec));
}

TEST_F(SynchronousDiskIoTest, requestBudgetIsUnbounded)
{
    EXPECT_FALSE(session_->spare_request_blocks().has_value());
}

// A same-named file that is larger than the torrent's may not be the
// torrent's. A verify reads the torrent's bytes of it and leaves the rest.
TEST_F(SynchronousDiskIoTest, aVerifyLeavesATooLargeFileAlone)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const path = tr_torrentFindFile(tor, 0U);
    ASSERT_FALSE(std::empty(path));
    auto const file_size = tor->file_size(0U);
    createFileWithContents(path, std::string(file_size + 1U, '\0'));

    blockingTorrentVerify(tor);
    EXPECT_EQ(file_size + 1U, tr_sys_path_get_info(path)->size);
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->has_all(); }));
}

// A stopped torrent holds no files open, so that its drive can be ejected.
TEST_F(SynchronousDiskIoTest, aVerifyClosesTheFilesItReads)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    blockingTorrentVerify(tor);
    EXPECT_TRUE(poolHoldsNoFilesOf(tor));
}

// Windows won't rename a folder that holds an open file.
TEST_F(SynchronousDiskIoTest, aRenameClosesTheTorrentsFiles)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    readFirstFile(tor);

    auto renamed = std::atomic<bool>{};
    tr_torrentRenamePath(
        tor,
        "files-filled-with-zeroes"sv,
        "renamed"sv,
        [&renamed](tr_torrent_id_t, auto, auto, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            renamed = true;
        });
    EXPECT_TRUE(waitFor([&renamed] { return renamed.load(); }, MaxWaitMsec));
    EXPECT_TRUE(poolHoldsNoFilesOf(tor));
}

// A descriptor shares the torrent's file list and piece map without letting
// a later rename mutate them.
TEST_F(SynchronousDiskIoTest, aRenameLeavesEarlierDescriptorsUntouched)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto before = std::shared_ptr<tr::StorageDescriptor const>{};
    auto old_path_0 = std::string{};
    blockingRunInSessionThread([&] {
        before = tor->storage_descriptor();
        EXPECT_EQ(&tor->files(), before->files.get());
        EXPECT_EQ(tor->download_dir().c_str(), before->download_dir.c_str());
        EXPECT_EQ(tor->current_dir().c_str(), before->current_dir.c_str());
        old_path_0 = before->files->path(0);
    });

    auto renamed = std::atomic<bool>{};
    tr_torrentRenamePath(
        tor,
        "files-filled-with-zeroes"sv,
        "renamed"sv,
        [&renamed](tr_torrent_id_t, auto, auto, tr_error const& error) {
            EXPECT_FALSE(error) << error;
            renamed = true;
        });
    ASSERT_TRUE(waitFor([&renamed] { return renamed.load(); }, MaxWaitMsec));

    blockingRunInSessionThread([&] {
        auto const after = tor->storage_descriptor();
        EXPECT_NE(before.get(), after.get());
        EXPECT_EQ(old_path_0, before->files->path(0));
        EXPECT_NE(before->files.get(), after->files.get());
        EXPECT_EQ(&tor->files(), after->files.get());
        EXPECT_TRUE(after->files->path(0).starts_with("renamed/"sv)) << after->files->path(0);
        EXPECT_EQ(before->fpm.get(), after->fpm.get());
    });
}

// ...nor move one. A file moved across filesystems leaves its old fd
// pointing at the old copy, too.
TEST_F(SynchronousDiskIoTest, aMoveClosesTheTorrentsFiles)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    readFirstFile(tor);

    auto& state = newLocationState();
    tr_torrentSetLocation(tor, tr_pathbuf{ sandboxDir(), "/moved"sv }, true, &state);
    EXPECT_TRUE(waitFor([&state] { return state != TR_LOC_MOVING; }, MaxWaitMsec));
    EXPECT_EQ(TR_LOC_DONE, state);
    EXPECT_TRUE(poolHoldsNoFilesOf(tor));
}

// A verify that finds none of the torrent's files pauses it with an error.
TEST_F(SynchronousDiskIoTest, aVerifyThatFindsNoFilesPausesTheTorrent)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        EXPECT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, file)));
    }

    EXPECT_TRUE(blockingTorrentVerify(tor));
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->error().is_local_error(); }));
}

// A new torrent whose files look complete on disk hashes just its first
// piece, and is a seed if that passes.
TEST_F(SynchronousDiskIoTest, aNewTorrentOnDiskChecksJustItsFirstPiece)
{
    auto builder = zeroFileOnDiskBuilder();
    auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_all());
        EXPECT_TRUE(tor->is_piece_checked(0U));
        EXPECT_FALSE(tor->is_piece_checked(1U));
    });
}

// If that piece fails, the torrent is verified as usual.
TEST_F(SynchronousDiskIoTest, aNewTorrentWhoseFirstPieceFailsIsVerified)
{
    auto builder = zeroFileOnDiskBuilder('\1');
    auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] {
        EXPECT_FALSE(tor->has_piece(0U));
        EXPECT_TRUE(tor->has_piece(1U));
        EXPECT_TRUE(tor->is_piece_checked(1U));
    });
}

TEST_F(SynchronousDiskIoTest, aNewSeedSavesItsFilesMtimes)
{
    auto builder = zeroFileOnDiskBuilder();
    auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
    ASSERT_NE(nullptr, tor);
    expectSavedMtimesMatchDisk(tor);
}

TEST_F(SynchronousDiskIoTest, aVerifySavesItsFilesMtimes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        setMtimeAnHourAgo(tr_torrentFindFile(tor, file));
    }

    EXPECT_TRUE(blockingTorrentVerify(tor));
    expectSavedMtimesMatchDisk(tor);
}

TEST_F(SynchronousDiskIoTest, aSeedDropsItsPieceHashes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_all());
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });
}

TEST_F(SynchronousDiskIoTest, aLeechKeepsItsPieceHashes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] {
        EXPECT_FALSE(tor->is_done());
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());
    });
}

// A partial seed still lacks unwanted files, which the user may later want,
// so it keeps its piece hashes in memory.
TEST_F(SynchronousDiskIoTest, aPartialSeedKeepsItsPieceHashes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    auto const file = tr_file_index_t{ 0U };
    blockingRunInSessionThread([tor, file] {
        tr_torrentSetFileDLs(tor, { &file, 1U }, false);
        EXPECT_TRUE(tor->is_done());
        EXPECT_FALSE(tor->has_all());
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());
    });
}

// A session that doesn't hold the config dir keeps a seed's piece hashes:
// the session that holds it may change or remove the .torrent file.
TEST_F(SynchronousDiskIoTest, aSessionWithoutTheConfigDirKeepsPieceHashes)
{
    auto const* const seed = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, seed);
    auto const hash = seed->info_hash();
    closeSession();

    auto const lock = tr_config_dir_lock{ sandboxDir() };
    ASSERT_TRUE(lock.is_held());
    session_ = tr_sessionInit(sandboxDir(), false, settings());
    ASSERT_TRUE(tr_sessionConfigDirIsContended(session_));
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));

    blockingRunInSessionThread([this, hash] {
        auto const* const tor = session_->torrents().get(hash);
        ASSERT_NE(nullptr, tor);
        EXPECT_TRUE(tor->is_done());
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());
    });
    closeSession();
}

// A session that doesn't hold the config dir leaves its files alone when
// the user edits a torrent's trackers or removes the torrent.
TEST_F(SynchronousDiskIoTest, aSessionWithoutTheConfigDirLeavesItsTorrentFilesAlone)
{
    auto const* const seed = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, seed);
    auto const hash = seed->info_hash();
    auto const torrent_file = seed->torrent_file();
    auto const resume_file = seed->resume_file();
    closeSession();

    auto torrent_contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(torrent_file, torrent_contents));
    auto const expected = std::string_view{ std::data(torrent_contents), std::size(torrent_contents) };
    ASSERT_TRUE(tr_sys_path_exists(resume_file));

    auto const lock = tr_config_dir_lock{ sandboxDir() };
    ASSERT_TRUE(lock.is_held());
    session_ = tr_sessionInit(sandboxDir(), false, settings());
    ASSERT_TRUE(tr_sessionConfigDirIsContended(session_));
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));
    auto* const tor = blockingRunInSessionThread([this, hash] { return session_->torrents().get(hash); });
    ASSERT_NE(nullptr, tor);

    EXPECT_TRUE(tor->set_announce_list("https://a.example.com/announce\nhttps://b.example.com/announce"));
    EXPECT_EQ(2U, std::size(tor->announce_list()));
    expectContents(torrent_file, expected);

    auto const id = tor->id();
    tr_torrentRemove(tor, false);
    EXPECT_TRUE(waitForInSessionThread([this, id] { return session_->torrents().get(id) == nullptr; }, MaxWaitMsec));
    expectContents(torrent_file, expected);
    EXPECT_TRUE(tr_sys_path_exists(resume_file));
    closeSession();
}

// A renamed seed whose .torrent and .resume files still have Transmission 3.00
// names migrates both using the original metainfo name and drops piece hashes.
TEST_F(SynchronousDiskIoTest, aRenamedSeedMigratesItsLegacyTorrentFile)
{
    auto* const seed = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, seed);
    auto const hash = seed->info_hash();
    auto const torrent_file = seed->torrent_file();
    auto const resume_file = seed->resume_file();
    auto const legacy_torrent = seed->metainfo().legacy_torrent_file(session_->torrentDir());
    // 3.00 gave the .resume file the .torrent file's name
    auto legacy_resume = fmt::format("{}/{}", session_->resumeDir(), tr_sys_path_basename(legacy_torrent));
    legacy_resume.replace(legacy_resume.rfind(".torrent"sv), std::string::npos, ".resume"sv);
    blockingRunInSessionThread([seed] {
        seed->set_name("renamed-torrent"sv);
        seed->set_peer_limit(seed->peer_limit() + 1U);
        seed->save_resume_file();
    });
    closeSession();
    ASSERT_TRUE(tr_sys_path_rename(torrent_file, legacy_torrent));
    ASSERT_TRUE(tr_sys_path_rename(resume_file, legacy_resume));

    session_ = tr_sessionInit(sandboxDir(), false, settings());
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));
    EXPECT_TRUE(tr_sys_path_exists(torrent_file));
    EXPECT_FALSE(tr_sys_path_exists(legacy_torrent));
    EXPECT_TRUE(tr_sys_path_exists(resume_file));
    EXPECT_FALSE(tr_sys_path_exists(legacy_resume));

    blockingRunInSessionThread([this, hash] {
        auto const* const tor = session_->torrents().get(hash);
        ASSERT_NE(nullptr, tor);
        EXPECT_EQ("renamed-torrent"sv, tor->name());
        EXPECT_TRUE(tor->has_all());
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });
}

// A seed whose .torrent file has the name Transmission 3.00 gave it loads
// as the same torrent. The file gets the current name, and the seed reads
// its piece hashes from it.
TEST_F(SynchronousDiskIoTest, aSeedMigratesItsLegacyTorrentFileAndReadsHashesFromIt)
{
    auto const* const seed = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, seed);
    auto const hash = seed->info_hash();
    auto const torrent_file = seed->torrent_file();
    auto const legacy_file = seed->metainfo().legacy_torrent_file(session_->torrentDir());
    closeSession();
    ASSERT_NE(torrent_file, legacy_file);
    ASSERT_TRUE(tr_sys_path_rename(torrent_file, legacy_file));

    session_ = tr_sessionInit(sandboxDir(), false, settings());
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));
    EXPECT_TRUE(tr_sys_path_exists(torrent_file));
    EXPECT_FALSE(tr_sys_path_exists(legacy_file));

    auto* const tor = blockingRunInSessionThread([this, hash] { return session_->torrents().get(hash); });
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_all());
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });

    // A verify that can't read them is aborted, and reports nothing.
    // blockingTorrentVerify() listens to the fixture's first session
    auto verified = std::atomic<bool>{};
    auto const tag = session_->verify_done_.connect_scoped([&verified](tr_torrent_id_t) { verified = true; });
    tr_torrentVerify(tor);
    EXPECT_TRUE(waitFor([&verified] { return verified.load(); }, MaxWaitMsec));
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_all());
        EXPECT_TRUE(tor->is_piece_checked(0U));
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });
}

// A seed's piece hashes are read from its .torrent file, where a tracker
// edit moves them. A file without them gives an error, never the wrong bytes.
TEST_F(SynchronousDiskIoTest, aSeedReadsItsPieceHashesFromItsTorrentFile)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_EQ(nullptr, tor->metainfo().piece_hashes());
    auto const read = [tor](tr_error* const error = nullptr) {
        return tr_torrent_metainfo::read_piece_hashes(tor->torrent_file(), tor->info_hash(), tor->piece_count(), error);
    };

    auto error = tr_error{};
    auto const hashes = read(&error);
    ASSERT_NE(nullptr, hashes) << error;
    ASSERT_EQ(tor->piece_count(), std::size(*hashes));

    EXPECT_TRUE(tor->set_announce_list("https://a.example.com/announce\nhttps://b.example.com/announce"));
    auto moved = read();
    ASSERT_NE(nullptr, moved);
    EXPECT_EQ(*hashes, *moved);

    EXPECT_TRUE(tor->set_announce_list(""));
    moved = read();
    ASSERT_NE(nullptr, moved);
    EXPECT_EQ(*hashes, *moved);

    createFileWithContents(tor->torrent_file(), std::string(64U, 'X'));
    EXPECT_EQ(nullptr, read(&error));
    EXPECT_TRUE(error);
}

// A verify reads every piece hash, checked against the info hash, and
// lets them go once the torrent is done.
TEST_F(SynchronousDiskIoTest, aVerifyReadsThePieceHashesItNeeds)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    EXPECT_TRUE(blockingTorrentVerify(tor));
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_all());
        EXPECT_TRUE(tor->is_piece_checked(0U));
        EXPECT_EQ(nullptr, tor->metainfo().piece_hashes());
    });
}

// A verify that can't read the piece hashes doesn't run, so the torrent
// keeps every piece it had and marks itself dirty so the pause persists.
TEST_F(SynchronousDiskIoTest, aVerifyWithoutTheTorrentFileKeepsThePieces)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_EQ(nullptr, tor->metainfo().piece_hashes());
    auto const torrent_file = tor->torrent_file();
    auto const resume_file = tor->resume_file();

    auto const read_paused = [&resume_file] {
        auto serde = tr_variant_serde::benc();
        auto const top = serde.parse_file(resume_file);
        auto const* const map = top ? top->get_if<tr_variant::Map>() : nullptr;
        return map != nullptr ? map->value_if<bool>(TR_KEY_paused) : std::nullopt;
    };

    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    blockingRunInSessionThread([tor] { tor->save_resume_file(); });
    ASSERT_EQ(false, read_paused());
    ASSERT_TRUE(tr_sys_path_remove(torrent_file));

    tr_torrentVerify(tor);
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->error().is_local_error(); }, MaxWaitMsec));
    blockingRunInSessionThread([tor, &torrent_file] {
        EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());
        EXPECT_TRUE(tor->has_all());
        EXPECT_TRUE(tor->error().errmsg().contains(torrent_file)) << tor->error().errmsg();
        tor->save_resume_file();
    });
    EXPECT_EQ(true, read_paused());
}

// A verify that finds no local data leaves every piece to download, so the
// torrent keeps the piece hashes it read.
TEST_F(SynchronousDiskIoTest, aVerifyWithNoLocalDataKeepsThePieceHashes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    ASSERT_EQ(nullptr, tor->metainfo().piece_hashes());
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        ASSERT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, file)));
    }

    EXPECT_TRUE(blockingTorrentVerify(tor));
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->has_none());
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());
    });
}

// Set Location without a move finds which of the torrent's dirs holds its files.
TEST_F(SynchronousDiskIoTest, setLocationWithoutAMoveFindsTheFiles)
{
    tr_sessionSetIncompleteDir(session_, tr_pathbuf{ sandboxDir(), "/incomplete"sv });
    tr_sessionSetIncompleteDirEnabled(session_, true);
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const elsewhere = tr_pathbuf{ sandboxDir(), "/elsewhere"sv };
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        createFileWithContents(tr_pathbuf{ elsewhere, '/', tor->file_subpath(file) }, std::string(tor->file_size(file), '\0'));
    }

    auto& state = newLocationState();
    tr_torrentSetLocation(tor, elsewhere, false, &state);
    EXPECT_TRUE(waitFor([&state] { return state != TR_LOC_MOVING; }, MaxWaitMsec));
    EXPECT_EQ(elsewhere.sv(), blockingRunInSessionThread([tor] { return std::string{ tor->current_dir().sv() }; }));
}

// The added script is told the dir that holds the torrent's files, though
// the short lane has yet to find it when the torrent is added.
TEST_F(TorrentScriptTest, addedScriptIsToldTheDirThatHoldsTheFiles)
{
#ifdef _WIN32
    GTEST_SKIP() << "the script is a shell script";
#else
    tr_sessionSetIncompleteDir(session_, tr_pathbuf{ sandboxDir(), "/incomplete"sv });
    tr_sessionSetIncompleteDirEnabled(session_, true);
    auto const out = tr_pathbuf{ sandboxDir(), "/torrent-dir.txt"sv };
    auto const script = tr_pathbuf{ sandboxDir(), "/added.sh"sv };
    createFileWithContents(script, std::string{ "#!/bin/sh\nprintf '%s' \"$TR_TORRENT_DIR\" > '" } + out.c_str() + "'\n");
    std::filesystem::permissions(script.c_str(), std::filesystem::perms::owner_all);
    tr_sessionSetScript(session_, TR_SCRIPT_ON_TORRENT_ADDED, script);
    tr_sessionSetScriptEnabled(session_, TR_SCRIPT_ON_TORRENT_ADDED, true);

    auto builder = zeroFileOnDiskBuilder();
    auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
    ASSERT_NE(nullptr, tor);
    auto const download_dir = std::string{ tr_sessionGetDownloadDir(session_) };
    auto contents = std::vector<char>{};
    EXPECT_TRUE(waitFor(
        [&] {
            return tr_file_read(out, contents) && std::string_view{ std::data(contents), std::size(contents) } == download_dir;
        },
        MaxWaitMsec));
#endif
}

// A torrent whose data is gone doesn't start.
TEST_F(SynchronousDiskIoTest, aStartThatFindsNoFilesLeavesTheTorrentStopped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    // the verify's done step, which may start the torrent, has run
    blockingRunInSessionThread([] {});
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        EXPECT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, file)));
    }

    tr_torrentStart(tor);
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return !tor->is_running() && tor->error().is_local_error(); }));
}

// No write creates a zero-length file, so a start does, if it's wanted.
TEST_F(SynchronousDiskIoTest, startCreatesTheWantedEmptyFiles)
{
    auto* const tor = zeroPiecesTorrentInit("empty-files", 16384U, 1U, { 16384U, 0U, 0U });
    ASSERT_NE(nullptr, tor);
    auto const unwanted = tr_file_index_t{ 2U };
    tr_torrentSetFileDLs(tor, std::span{ &unwanted, 1U }, false);

    tr_torrentStartNow(tor);
    blockingRunInSessionThread([tor] {
        auto const dir = tor->current_dir().sv();
        EXPECT_TRUE(tr_sys_path_exists(tr_pathbuf{ dir, '/', tor->file_subpath(1U) }));
        EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ dir, '/', tor->file_subpath(2U) }));
    });
}

TEST_F(SynchronousDiskIoTest, webseedInlineWriteErrorDoesNotUseAfterFree)
{
    static auto constexpr TwoBlocks = size_t{ 2U } * TrBlockSize;
    auto const server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([](evhttp_request* const request) {
        LoopbackServer::reply(request, 206, "Partial Content", std::string(TwoBlocks, '\0'));
    });

    auto* const tor = zeroPiecesTorrentInit("webseed-inline-err", TwoBlocks, 1U);
    ASSERT_NE(nullptr, tor);

    // Put a directory at the target file path so opening for write fails inline.
    auto const target = tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(0U) };
    ASSERT_TRUE(tr_sys_dir_create(target, TR_SYS_DIR_CREATE_PARENTS, 0777));

    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));

    auto webseed = std::unique_ptr<tr_webseed>{};
    auto tag = tor->stopped_.connect_scoped([&webseed](tr_torrent*) { webseed.reset(); });

    blockingRunInSessionThread([tor, &server, &webseed] {
        webseed = tr_webseed::create(*tor, server->url(), nullptr, nullptr);
        auto const span = tr_block_span_t{ .begin = 0U, .end = 2U };
        webseed->request_blocks(&span, 1U);
    });

    EXPECT_TRUE(waitForInSessionThread([tor] { return !tor->is_running() && tor->error().is_local_error(); }, MaxWaitMsec));
    EXPECT_TRUE(blockingRunInSessionThread([&tag, &webseed] {
        tag.disconnect();
        auto const was_reset = webseed == nullptr;
        webseed.reset();
        return was_reset;
    }));
}

// ---

TEST_F(TorrentAdminOpsTest, doneStepRunsAfterTheMoveOutAndSeesTheDownloadDir)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const download_dir = std::string{ tor->download_dir().sv() };
    auto const incomplete_dir = std::string{ tor->incomplete_dir().sv() };
    auto const subpath = std::string{ tor->file_subpath(1U) };

    auto done_dir = std::optional<std::string>{};
    tr_sessionSetCompletenessCallback(session_, [tor, &done_dir](tr_torrent_id_t, tr_completeness, bool) {
        done_dir = tor->current_dir().sv();
    });

    blockingRunInSessionThread([&] {
        // skipping the file that holds the missing piece completes the torrent
        auto const file = tr_file_index_t{ 0U };
        tor->set_files_wanted(std::span{ &file, 1U }, false);
        EXPECT_TRUE(tor->is_done());

        // the move out is enqueued, and nothing has moved
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));
        EXPECT_TRUE(fileExists(incomplete_dir, subpath));
        EXPECT_FALSE(done_dir);

        // The disk has the files in the download dir. The torrent hasn't
        // heard, and the done step hasn't run.
        ASSERT_TRUE(stepShortLane());
        EXPECT_TRUE(fileExists(download_dir, subpath));
        EXPECT_FALSE(fileExists(incomplete_dir, subpath));
        EXPECT_EQ(incomplete_dir, tor->current_dir().sv());
        EXPECT_FALSE(done_dir);

        // The torrent hears where its files are. The done step still
        // waits for the incomplete dir to be cleared.
        deliver();
        EXPECT_EQ(download_dir, tor->current_dir().sv());
        EXPECT_TRUE(tor->completion_move_pending());
        EXPECT_FALSE(done_dir);
        ASSERT_TRUE(stepShortLane());
        EXPECT_FALSE(done_dir);

        deliver();
        EXPECT_EQ(download_dir, done_dir);
        EXPECT_FALSE(tor->completion_move_pending());
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));
        EXPECT_TRUE(diskIsIdle());
    });

    tr_sessionSetCompletenessCallback(session_, nullptr);
}

// A verify looks for the torrent's files on the short lane.
TEST_F(TorrentAdminOpsTest, verifyLooksForTheFilesOnTheShortLane)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        EXPECT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, file)));
    }

    tr_torrentVerify(tor);
    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_STATUS_CHECK_WAIT, tor->activity());
        ASSERT_TRUE(stepShortLane());
        EXPECT_FALSE(tor->error().is_local_error());

        // finding none, it pauses the torrent
        deliver();
        EXPECT_TRUE(tor->error().is_local_error());
    });
}

// A start looks for the torrent's files on the short lane before it goes
// on. Meanwhile the torrent runs, and its running time counts from the
// start. Finding no files, it stops with an error, and puts back the seed
// ratio and the start date it replaced.
TEST_F(TorrentAdminOpsTest, startLooksForTheFilesOnTheShortLane)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    tr_torrentSetRatioMode(tor, TR_RATIOLIMIT_SINGLE);
    tr_torrentSetRatioLimit(tor, 0.0);
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        EXPECT_TRUE(tr_sys_path_remove(tr_torrentFindFile(tor, file)));
    }
    auto const start_date_before = tr_torrentStat(tor).start_date;

    tr_torrentStart(tor);
    blockingRunInSessionThread([&] {
        EXPECT_TRUE(tor->is_running());
        EXPECT_LE(tr_time() - 1, tr_torrentStat(tor).start_date);
        EXPECT_EQ(TR_RATIOLIMIT_UNLIMITED, tor->seed_ratio_mode());
        ASSERT_TRUE(stepShortLane());
        EXPECT_TRUE(tor->is_running());
        EXPECT_FALSE(tor->error().is_local_error());

        deliver();
        EXPECT_FALSE(tor->is_running());
        EXPECT_TRUE(tor->error().is_local_error());
        EXPECT_EQ(TR_RATIOLIMIT_SINGLE, tor->seed_ratio_mode());
        EXPECT_EQ(start_date_before, tr_torrentStat(tor).start_date);
    });
}

// With nothing downloaded, there's nothing to lose, and a start doesn't look.
TEST_F(TorrentAdminOpsTest, startOfATorrentWithNothingDownloadedDoesntLook)
{
    auto* const tor = zeroPiecesTorrentInit("nothing", 16384U, 1U);

    tr_torrentStart(tor);
    blockingRunInSessionThread([&] {
        EXPECT_TRUE(tor->is_running());
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));
    });
}

// A torrent loaded with its progress starts once the short lane has looked
// at its files. Until then it keeps the checked pieces it loaded, and the
// pieces of a file changed since they were saved are unchecked after.
TEST_F(TorrentAdminOpsTest, aLoadedTorrentStartsOnceItsFilesAreLookedAt)
{
    auto builder = zeroFileOnDiskBuilder();
    builder.set_paused(false);
    EXPECT_TRUE(builder.save(builder.metainfo().torrent_file(session_->torrentDir())));

    // the file has changed since this was saved
    auto mtimes = tr_variant::Vector{};
    mtimes.emplace_back(int64_t{ 1 });
    auto progress = tr_variant::Map{ 3U };
    progress.try_emplace(TR_KEY_mtimes, std::move(mtimes));
    progress.try_emplace(TR_KEY_pieces, tr_variant::unmanaged_string("all"sv));
    progress.try_emplace(TR_KEY_blocks, tr_variant::unmanaged_string("all"sv));
    auto resume = tr_variant::Map{ 1U };
    resume.try_emplace(TR_KEY_progress, std::move(progress));
    auto serde = tr_variant_serde::benc();
    EXPECT_TRUE(serde.to_file(tr_variant{ std::move(resume) }, builder.metainfo().resume_file(session_->resumeDir())));

    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([&] {
        EXPECT_FALSE(tor->is_running());
        EXPECT_TRUE(tor->is_piece_checked(0U));

        ASSERT_TRUE(stepShortLane());
        deliver();
        EXPECT_FALSE(tor->is_piece_checked(0U));
        EXPECT_TRUE(tor->is_running());
    });
}

// Set Location without a move leaves the short lane to find which of the
// torrent's dirs holds its files. Until then, it's the incomplete dir.
TEST_F(TorrentAdminOpsTest, setLocationWithoutAMoveFindsTheFilesOnTheShortLane)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const incomplete_dir = std::string{ tor->incomplete_dir().sv() };
    auto const elsewhere = tr_pathbuf{ sandboxDir(), "/elsewhere"sv };
    for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
        createFileWithContents(tr_pathbuf{ elsewhere, '/', tor->file_subpath(file) }, std::string(tor->file_size(file), '\0'));
    }

    tr_torrentSetLocation(tor, elsewhere, false, nullptr);
    blockingRunInSessionThread([&] {
        EXPECT_EQ(elsewhere.sv(), tor->download_dir().sv());
        EXPECT_EQ(incomplete_dir, tor->current_dir().sv());
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));

        ASSERT_TRUE(stepShortLane());
        deliver();
        EXPECT_EQ(elsewhere.sv(), tor->current_dir().sv());
    });
}

// A new torrent looks for its files on the short lane and hashes its
// first piece on a worker. Until then, it's queued for verification.
TEST_F(TorrentAdminOpsTest, aNewTorrentOnDiskIsCheckedOffTheSessionThread)
{
    auto builder = zeroFileOnDiskBuilder();
    auto const n_before = verifiedCount();
    auto* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        // the short lane finds the torrent's dir, then looks at its files
        EXPECT_EQ(TR_STATUS_CHECK_WAIT, tor->activity());
        ASSERT_TRUE(stepShortLane());
        deliver();
        ASSERT_TRUE(stepShortLane());
        deliver();
        EXPECT_EQ(TR_STATUS_CHECK_WAIT, tor->activity());
        EXPECT_FALSE(tor->has_all());

        pump(tr::detail::DiskThread::Worker);
        EXPECT_TRUE(tor->has_all());
        EXPECT_FALSE(tor->is_piece_checked(1U));
        EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());
    });
    EXPECT_TRUE(wasVerified(tor, n_before));
}

// A start leaves its empty files to the short lane, and the torrent's
// writes don't wait for them.
TEST_F(TorrentAdminOpsTest, startCreatesEmptyFilesOnTheShortLane)
{
    auto* const tor = zeroPiecesTorrentInit("empty-files", 16384U, 1U, { 16384U, 0U });
    ASSERT_NE(nullptr, tor);

    tr_torrentStartNow(tor);
    blockingRunInSessionThread([&] {
        auto const dir = std::string{ tor->current_dir().sv() };
        auto const subpath = std::string{ tor->file_subpath(1U) };
        EXPECT_FALSE(fileExists(dir, subpath));
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));

        tor->save_block(0U, zeroBlock(tor, 0U));
        pump(tr::detail::DiskThread::Worker);
        EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
        EXPECT_FALSE(fileExists(dir, subpath));

        ASSERT_TRUE(stepShortLane());
        EXPECT_TRUE(fileExists(dir, subpath));
    });
}

TEST_F(TorrentAdminOpsTest, staleCompletionDoesNotMoveIncompleteTorrent)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const download_dir = std::string{ tor->download_dir().sv() };
    auto const incomplete_dir = std::string{ tor->incomplete_dir().sv() };
    auto const subpath = std::string{ tor->file_subpath(1U) };

    // Hold the session thread briefly so two off-thread completeness toggles
    // run before the queued finish_completion() callback executes.
    auto entered = std::promise<void>{};
    auto release = std::promise<void>{};
    auto const allow_continue = release.get_future();
    session_->run_in_session_thread([&entered, &allow_continue] {
        entered.set_value();
        allow_continue.wait();
    });
    entered.get_future().wait();

    auto const file = tr_file_index_t{ 0U };
    tor->set_files_wanted(std::span{ &file, 1U }, false);
    EXPECT_TRUE(tor->is_done());
    tor->set_files_wanted(std::span{ &file, 1U }, true);
    EXPECT_FALSE(tor->is_done());

    release.set_value();

    blockingRunInSessionThread([&] {
        EXPECT_FALSE(tor->is_done());
        EXPECT_FALSE(tor->completion_move_pending());
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));
        EXPECT_EQ(incomplete_dir, tor->current_dir().sv());
        EXPECT_TRUE(fileExists(incomplete_dir, subpath));
        EXPECT_FALSE(fileExists(download_dir, subpath));
        EXPECT_TRUE(diskIsIdle());
    });
}

TEST_F(TorrentAdminOpsTest, renameAppliesItsNamesAfterTheDiskStep)
{
    static auto constexpr OldName = "files-filled-with-zeroes"sv;
    static auto constexpr NewName = "renamed"sv;
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const dir = std::string{ tor->current_dir().sv() };

    auto result = std::optional<tr_error>{};
    blockingRunInSessionThread([&] {
        tr_torrentRenamePath(
            tor,
            OldName,
            NewName,
            [&result](tr_torrent_id_t, std::string_view, std::string_view, tr_error const& error) { result = error; });

        // the rename is enqueued, and nothing is renamed
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));
        EXPECT_TRUE(fileExists(dir, OldName));
        EXPECT_FALSE(result);

        // The disk has the new name. The torrent still has the old ones.
        ASSERT_TRUE(stepShortLane());
        EXPECT_TRUE(fileExists(dir, "renamed/4096"sv));
        EXPECT_FALSE(fileExists(dir, OldName));
        EXPECT_EQ(OldName, tor->name());
        EXPECT_EQ("files-filled-with-zeroes/4096"sv, tor->file_subpath(1U));
        EXPECT_FALSE(result);

        deliver();
        ASSERT_TRUE(result);
        EXPECT_FALSE(*result) << *result;
        EXPECT_EQ(NewName, tor->name());
        EXPECT_EQ("renamed/4096"sv, tor->file_subpath(1U));
        EXPECT_TRUE(tor->find_file(1U));
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));
        EXPECT_TRUE(diskIsIdle());
    });
}

TEST_F(TorrentAdminOpsTest, removedTorrentIsFreedAfterItsFilesAreUnlinked)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const id = tor->id();
    auto const filename = tr_torrentFindFile(tor, 1U);
    auto const torrent_file = std::string{ tor->torrent_file() };
    ASSERT_TRUE(tr_sys_path_exists(filename));
    ASSERT_TRUE(tr_sys_path_exists(torrent_file));

    blockingRunInSessionThread([&] {
        tr_torrentRemove(tor, true);

        // the removal is enqueued, and nothing is removed
        EXPECT_TRUE(tr_sys_path_exists(filename));
        EXPECT_EQ(tor, session_->torrents().get(id));

        // The files are unlinked. The torrent is still there to say so.
        ASSERT_TRUE(stepShortLane());
        EXPECT_FALSE(tr_sys_path_exists(filename));
        EXPECT_EQ(tor, session_->torrents().get(id));
        EXPECT_TRUE(tr_sys_path_exists(torrent_file));

        deliver();
        EXPECT_EQ(nullptr, session_->torrents().get(id));
        EXPECT_FALSE(tr_sys_path_exists(torrent_file));
        EXPECT_TRUE(diskIsIdle());
    });
}

TEST_F(TorrentAdminOpsTest, pauseQueuedBehindAMoveSavesItsResumeFileAfterTheMove)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const target = tr_pathbuf{ sandboxDir(), "/target"sv };
    auto const resume_file = std::string{ tor->resume_file() };
    auto& state = newLocationState();

    blockingRunInSessionThread([&] {
        // a save would bring the resume file back
        tr_sys_path_remove(resume_file);
        tr_torrentSetLocation(tor, target, true, &state);
        tr_torrentStop(tor);

        // the pause's save waits behind the move, which hasn't started
        EXPECT_EQ(TR_LOC_MOVING, state);
        EXPECT_FALSE(tr_sys_path_exists(resume_file));
        ASSERT_TRUE(stepShortLane());
        EXPECT_FALSE(tr_sys_path_exists(resume_file));

        // the move saves the new location before it clears the old one
        deliver();
        EXPECT_EQ(target.sv(), tor->current_dir().sv());
        EXPECT_TRUE(tr_sys_path_exists(resume_file));

        // A setting changes while the old location is cleared. The
        // pause's save is what records it, and it is still waiting.
        tr_sys_path_remove(resume_file);
        tr_torrentSetPeerLimit(tor, uint16_t{ 13U });
        ASSERT_TRUE(stepShortLane());
        EXPECT_EQ(TR_LOC_MOVING, state);
        EXPECT_FALSE(tr_sys_path_exists(resume_file));

        deliver();
        EXPECT_EQ(TR_LOC_DONE, state);
        EXPECT_TRUE(tr_sys_path_exists(resume_file));
        EXPECT_TRUE(diskIsIdle());
    });
}

TEST_F(TorrentAdminOpsTest, removalFindsTheTorrentsFilesClosed)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const id = tor->id();

    blockingRunInSessionThread([&] {
        // a hash from the disk leaves the piece's file open in the pool
        auto hashed = false;
        session_->local_data.test_piece(id, 0U, [&hashed](auto, auto, tr_error const& error, auto) {
            EXPECT_FALSE(error) << error;
            hashed = true;
        });
        pump();
        ASSERT_TRUE(hashed);
        auto const file = std::weak_ptr{ session_->openFiles().get(id, 0U, false) };
        ASSERT_FALSE(file.expired());

        // Removing the torrent stops it, which takes the file out of the
        // pool and leaves the closing to the short lane.
        tr_torrentRemove(tor, true);
        EXPECT_FALSE(session_->openFiles().get(id, 0U, false));
        EXPECT_FALSE(file.expired());

        // the lane closes the file before it unlinks anything
        auto const filename = tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(0U) };
        ASSERT_TRUE(stepShortLane());
        EXPECT_TRUE(file.expired());
        EXPECT_TRUE(tr_sys_path_exists(filename));
        ASSERT_TRUE(stepShortLane());
        EXPECT_FALSE(tr_sys_path_exists(filename));

        deliver();
        EXPECT_EQ(nullptr, session_->torrents().get(id));
        EXPECT_TRUE(diskIsIdle());
    });
}

// ---

TEST_F(RequestBudgetTest, smallV1PiecesAreRequestedAndDownloadedAsWholeBlocks)
{
    static auto constexpr PieceSize = size_t{ 10000U };
    static auto constexpr PieceCount = size_t{ 4U };
    auto* const tor = zeroPiecesTorrentInit("small-v1-requests", PieceSize, PieceCount);
    ASSERT_NE(nullptr, tor);
    tr_torrentStart(tor);
    ASSERT_TRUE(waitFor(
        [tor]() {
            auto const lock = tor->unique_lock();
            return tor->is_running();
        },
        MaxWaitMsec));

    auto& peer = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() >= PieceCount; }, 15000));
    ASSERT_EQ(PieceCount, requestCount());
    std::ranges::sort(peer.requests, {}, &Request::piece);
    for (auto piece = size_t{}; piece < PieceCount; ++piece) {
        EXPECT_EQ(piece, peer.requests[piece].piece);
        EXPECT_EQ(0U, peer.requests[piece].offset);
        EXPECT_EQ(PieceSize, peer.requests[piece].length);
    }

    for (auto const& request : peer.requests) {
        receiveBlock(peer, request);
    }
    ASSERT_TRUE(waitFor(
        [tor] {
            auto const lock = tor->unique_lock();
            return tor->has_all();
        },
        MaxWaitMsec));
    EXPECT_EQ(PieceCount * PieceSize, tor->has_total());
}

TEST_F(RequestBudgetTest, peersResumeOnlyAfterReceivedDataIsWritten)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& first = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() >= 32U; }, 15000));
    EXPECT_EQ(32U, requestCount());
    EXPECT_EQ(32U, spareBlocks());
    auto& second = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() >= BudgetBlocks; }, 15000));
    EXPECT_EQ(32U, second.requests.size());
    auto& waiting = addPeer(*tor);
    ASSERT_TRUE(waitFor(
        [&waiting]() {
            collectMessages(waiting);
            return waiting.interested;
        },
        15000));
    EXPECT_EQ(BudgetBlocks, requestCount());
    EXPECT_TRUE(waiting.requests.empty());
    EXPECT_EQ(0U, spareBlocks());

    auto const request = std::ranges::find_if(first.requests, [](Request const& item) { return item.length == TrBlockSize; });
    ASSERT_NE(first.requests.end(), request);
    receiveBlock(first, *request);
    ASSERT_TRUE(waitFor([this] { return session_->local_data.enqueued_write_bytes() == TrBlockSize; }, MaxWaitMsec));
    EXPECT_EQ(0U, spareBlocks());
    EXPECT_EQ(BudgetBlocks, requestCount());

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([this] { return session_->local_data.enqueued_write_bytes() == 0U; }, MaxWaitMsec));
    EXPECT_TRUE(waitFor([this] { return requestCount() > BudgetBlocks; }, MaxWaitMsec));
    EXPECT_EQ(BudgetBlocks + 1U, requestCount());
    EXPECT_EQ(0U, spareBlocks());
    peers_.clear();
    EXPECT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks; }, MaxWaitMsec));
}

TEST_F(RequestBudgetTest, peersResumeWhenWritesFreePartOfTheBudget)
{
    auto* const tor = makeBudgetTorrent("refill.bin");
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& first = addPeer(*tor);
    ASSERT_TRUE(waitFor([this]() { return requestCount() >= 32U; }, 15000));
    std::ignore = addPeer(*tor);
    ASSERT_TRUE(waitFor([this]() { return requestCount() >= BudgetBlocks; }, 15000));

    // An eighth of the budget, received and queued behind the paused workers.
    auto constexpr NFreed = BudgetBlocks / 8U;
    auto blocks = std::vector<Request>{};
    std::ranges::copy_if(first.requests, std::back_inserter(blocks), [](Request const& r) { return r.length == TrBlockSize; });
    ASSERT_GT(std::size(blocks), NFreed);
    for (auto const& request : blocks | std::views::take(NFreed)) {
        receiveBlock(first, request);
    }
    ASSERT_TRUE(waitFor([this]() { return session_->local_data.enqueued_write_bytes() == NFreed * TrBlockSize; }, MaxWaitMsec));

    // One more block waits behind a barrier, which runs once the first
    // writes finish and pauses the workers again. The refill must arrive
    // while that block is still queued.
    blockingRunInSessionThread([this, tor] {
        session_->local_data.close_file(tor->id(), 0U, [this](tr_torrent_id_t) {
            tr::detail::set_workers_paused(session_->local_data, true);
        });
    });
    receiveBlock(first, blocks[NFreed]);
    ASSERT_TRUE(
        waitFor([this]() { return session_->local_data.enqueued_write_bytes() == (NFreed + 1U) * TrBlockSize; }, MaxWaitMsec));
    EXPECT_EQ(BudgetBlocks, requestCount());

    // The peer manager's pulse would request the freed blocks too, so it is stopped.
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([this]() { return requestCount() == BudgetBlocks + NFreed; }, MaxWaitMsec));
    EXPECT_EQ(TrBlockSize, session_->local_data.enqueued_write_bytes());
}

TEST_F(RequestBudgetTest, peersResumeWhenTheDiskQueueDrains)
{
    auto* const tor = makeBudgetTorrent("drain.bin");
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& first = addPeer(*tor);
    ASSERT_TRUE(waitFor([this]() { return requestCount() >= 32U; }, 15000));
    std::ignore = addPeer(*tor);
    ASSERT_TRUE(waitFor([this]() { return requestCount() >= BudgetBlocks; }, 15000));

    // One block, less than an eighth of the budget, and nothing else queued.
    auto const request = std::ranges::find_if(first.requests, [](auto const& r) { return r.length == TrBlockSize; });
    ASSERT_NE(std::end(first.requests), request);
    receiveBlock(first, *request);
    ASSERT_TRUE(waitFor([this]() { return session_->local_data.enqueued_write_bytes() == TrBlockSize; }, MaxWaitMsec));

    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor(
        [this]() { return session_->local_data.enqueued_write_bytes() == 0U && requestCount() == BudgetBlocks + 1U; },
        MaxWaitMsec));
}

TEST_F(RequestBudgetTest, peersRequestNothingWhileTheTorrentMoves)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));

    // the move waits for a worker...
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& state = newLocationState();
    tr_torrentSetLocation(tor, tr_pathbuf{ session_->configDir(), "/target"sv }, true, &state);
    blockingRunInSessionThread([this, tor] { EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id())); });

    // ...so a peer that's ready to give us blocks isn't asked for any
    auto& peer = addPeer(*tor);
    ASSERT_TRUE(waitFor(
        [&peer]() {
            collectMessages(peer);
            return peer.interested;
        },
        15000));
    EXPECT_FALSE(waitFor([this] { return requestCount() != 0U; }, 1000));

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&state] { return state == TR_LOC_DONE; }, MaxWaitMsec));
    EXPECT_TRUE(waitFor([this] { return requestCount() != 0U; }, 15000));
}

TEST_F(RequestBudgetTest, unrequestedBlockIsRefusedWhileTheBudgetIsSpent)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& first = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() >= 32U; }, 15000));
    auto& second = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() >= BudgetBlocks; }, 15000));
    EXPECT_EQ(0U, spareBlocks());

    auto const was_requested = [&first, &second](tr_block_info::Location const& loc) {
        return std::ranges::any_of(std::array{ &first, &second }, [&loc](ConnectedPeer const* const peer) {
            return std::ranges::any_of(peer->requests, [&loc](Request const& request) {
                return request.piece == loc.piece && request.offset == loc.piece_offset;
            });
        });
    };
    auto unrequested = std::optional<tr_block_index_t>{};
    for (auto block = tr_block_index_t{}; block < tor->block_count(); ++block) {
        if (!was_requested(tor->block_loc(block))) {
            unrequested = block;
            break;
        }
    }
    ASSERT_TRUE(unrequested.has_value());
    auto const requested = std::ranges::find_if(first.requests, [](Request const& item) { return item.length == TrBlockSize; });
    ASSERT_NE(first.requests.end(), requested);
    auto const requested_block = tor->piece_loc(requested->piece, requested->offset).block;

    // A peer can send a block we never asked it for. With the budget
    // spent, that block is refused. The requested block sent after it on
    // the same connection shows when the peer's messages were read.
    auto const loc = tor->block_loc(*unrequested);
    receiveBlock(first, Request{ .piece = loc.piece, .offset = loc.piece_offset, .length = tor->block_size(*unrequested) });
    receiveBlock(first, *requested);
    ASSERT_TRUE(waitFor(
        [tor, requested_block] {
            auto const lock = tor->unique_lock();
            return tor->has_block_or_pending(requested_block);
        },
        MaxWaitMsec));
    auto const lock = tor->unique_lock();
    EXPECT_FALSE(tor->has_block_or_pending(*unrequested));
    EXPECT_EQ(TrBlockSize, session_->local_data.enqueued_write_bytes());
}

TEST_F(RequestBudgetTest, aPeerSendsToUsUntilItChokesUsOrLeaves)
{
    auto* const tor = startBudgetTorrent("senders.bin");
    auto const& choking = addSendingPeer(*tor);
    std::ignore = addSendingPeer(*tor);
    EXPECT_EQ(2U, senderCount());

    receive(choking, { 0U, 0U, 0U, 1U, 0U });
    EXPECT_TRUE(waitFor([this]() { return senderCount() == 1U; }, MaxWaitMsec));

    peers_.pop_back();
    EXPECT_TRUE(waitFor([this]() { return senderCount() == 0U; }, MaxWaitMsec));
}

TEST_F(RequestBudgetTest, peersOfATorrentThatCannotDownloadDoNotSendToUs)
{
    auto* const tor = startBudgetTorrent("senders-limited.bin");
    std::ignore = addSendingPeer(*tor);
    EXPECT_EQ(1U, senderCount());

    blockingRunInSessionThread([tor] {
        tr_torrentSetSpeedLimit_KBps(tor, tr_direction::PeerToClient, 0U);
        tr_torrentUseSpeedLimit(tor, tr_direction::PeerToClient, true);
    });
    EXPECT_EQ(0U, senderCount());
}

TEST_F(RequestBudgetTest, aFinishedTorrentThatWantsAFileAgainRequestsIt)
{
    auto* const tor = startBudgetTorrent("wants-again.bin");
    // a peer with every piece, so each piece has a source to request it from
    std::ignore = addSendingPeer(*tor);
    ASSERT_TRUE(skipTheOnlyFile(tor));

    blockingRunInSessionThread([tor] {
        auto const file = tr_file_index_t{ 0U };
        tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, true);
        auto const peer = SeedRequestPeer{ *tor };
        EXPECT_FALSE(std::empty(tr_peerMgrGetNextRequests(tor, &peer, 1U)));
    });
}

TEST_F(RequestBudgetTest, aStartedSeedHoldsNoWishlist)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto started = std::atomic<bool>{ false };
    auto const tag = tor->started_.connect_scoped([&started](tr_torrent*) { started = true; });
    tr_torrentStart(tor);
    ASSERT_TRUE(waitFor([&started] { return started.load(); }, MaxWaitMsec));
    blockingRunInSessionThread([tor] { EXPECT_TRUE(tor->is_done()); });
    EXPECT_FALSE(hasWishlist(tor));
}

TEST_F(RequestBudgetTest, aPausedTorrentRequestsNothing)
{
    // a webseed, so every piece has a source to request it from
    auto const server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    auto* const tor = makeBudgetTorrent("paused.bin", server->url());
    blockingRunInSessionThread([tor] {
        auto const peer = SeedRequestPeer{ *tor };
        EXPECT_TRUE(std::empty(tr_peerMgrGetNextRequests(tor, &peer, 1U)));
    });
    EXPECT_FALSE(hasWishlist(tor));
}

TEST_F(RequestBudgetTest, aFinishedTorrentThatWantsAFileAgainRequestsEachBlockOnce)
{
    auto* const tor = startBudgetTorrent("each-block-once.bin");
    auto& first = addSendingPeer(*tor);
    ASSERT_TRUE(waitForRequests(first));
    EXPECT_TRUE(hasWishlist(tor));

    ASSERT_TRUE(skipTheOnlyFile(tor));
    EXPECT_FALSE(hasWishlist(tor));

    // `first` still has requests in flight, so a peer that arrives
    // once the file is wanted again must be asked for other blocks.
    wantTheOnlyFile(tor);
    auto& second = addSendingPeer(*tor);
    ASSERT_TRUE(waitForRequests(second));
    EXPECT_TRUE(hasWishlist(tor));

    collectMessages(first);
    auto blocks = std::set<std::pair<uint32_t, uint32_t>>{};
    for (auto const* const peer : { &first, &second }) {
        for (auto const& request : peer->requests) {
            EXPECT_TRUE(blocks.emplace(request.piece, request.offset).second)
                << "piece " << request.piece << " offset " << request.offset << " was requested twice";
        }
    }
}

TEST_F(RequestBudgetTest, aPieceThatFailsItsHashAfterTheTorrentFinishedIsRequestedAgain)
{
    auto* const tor = startBudgetTorrent("bad-piece.bin");
    ASSERT_TRUE(skipTheOnlyFile(tor));
    wantTheOnlyFile(tor);

    auto& peer = addSendingPeer(*tor);
    ASSERT_TRUE(waitForRequests(peer));
    ASSERT_LE(2U, peer.requests.size());
    auto const bad = peer.requests[0];
    auto const is_bad = [&bad](Request const& request) {
        return request.piece == bad.piece && request.offset == bad.offset;
    };
    receiveBlock(peer, bad, 1U);
    ASSERT_TRUE(waitForInSessionThread([tor] { return tr_torrentStat(tor).corrupt_ever != 0U; }, MaxWaitMsec));

    // the peer's requests are refilled as they are answered, so answer another to make room
    receiveBlock(peer, peer.requests[1]);
    EXPECT_TRUE(waitFor(
        [&peer, &is_bad] {
            collectMessages(peer);
            return std::ranges::count_if(peer.requests, is_bad) == 2;
        },
        MaxWaitMsec));
}

TEST_F(RequestBudgetTest, aWebseedWithBlocksRequestedSendsToUs)
{
    auto release_response = std::promise<void>{};
    auto const response_allowed = release_response.get_future().share();
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([response_allowed](evhttp_request* const request) {
        EXPECT_EQ(std::future_status::ready, response_allowed.wait_for(5s));
        LoopbackServer::reply(request, 503, "Service Unavailable", {});
    });

    auto* const tor = startBudgetTorrent("senders-webseed.bin", server->url());
    EXPECT_TRUE(waitFor([this]() { return senderCount() == 1U; }, MaxWaitMsec));
    blockingRunInSessionThread([tor] { tr_torrentStop(tor); });
    release_response.set_value();
}

TEST_F(RequestBudgetTest, aRefillReachesWebseeds)
{
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([](evhttp_request* const request) { LoopbackServer::reply(request, 503, "Service Unavailable", {}); });

    EXPECT_TRUE(webseedRequestsInARefill(makeBudgetTorrent("refill-webseed.bin", server->url())));
}

TEST_F(RequestBudgetTest, aRefillVisitsOnlyTheTorrentsTurnedAway)
{
    auto* const turned_away = startBudgetTorrent("refill-turned-away.bin");
    auto* const other = startBudgetTorrent("refill-other.bin");

    // Both peers unchoke us while the whole budget is spoken for, so neither is asked for blocks.
    auto holder = std::unique_ptr<RequestBudgetPeer>{};
    blockingRunInSessionThread([turned_away, &holder] {
        holder = std::make_unique<RequestBudgetPeer>(*turned_away);
        holder->set_active_requests({ .begin = 0U, .end = BudgetBlocks });
    });
    auto& waiting = addSendingPeer(*turned_away);
    auto& unvisited = addSendingPeer(*other);
    ASSERT_TRUE(waitFor([this] { return senderCount() == 2U; }, MaxWaitMsec));
    EXPECT_EQ(0U, requestCount());

    // The budget frees, and a finished write refills one torrent. The peer manager's pulse
    // would let the other torrent's peer request too, so it is stopped.
    auto n_requested = size_t{};
    blockingRunInSessionThread([this, turned_away, &holder, &n_requested] {
        tr::detail::tr_peerMgrStopBandwidthTimer(peerManager());
        holder.reset();
        clearDeferredRequests();
        session_->defer_requests(turned_away->id());
        resumeDeferredRequests();
        n_requested = session_->active_request_count();
    });

    EXPECT_NE(0U, n_requested);
    EXPECT_TRUE(waitFor(
        [&waiting, n_requested] {
            collectMessages(waiting);
            return waiting.requests.size() == n_requested;
        },
        MaxWaitMsec));
    collectMessages(unvisited);
    EXPECT_TRUE(unvisited.requests.empty());
}

TEST_F(RequestBudgetTest, aRefillSkipsATorrentRemovedWhileItWaited)
{
    auto* const tor = makeBudgetTorrent("refill-removed.bin");
    auto const id = tor->id();
    blockingRunInSessionThread([this, tor, id] {
        session_->defer_requests(id);
        tr_torrentRemove(tor, false);
    });
    ASSERT_TRUE(waitForInSessionThread([this, id] { return session_->torrents().get(id) == nullptr; }, MaxWaitMsec));

    blockingRunInSessionThread([this] {
        EXPECT_TRUE(requestsDeferred());
        resumeDeferredRequests();
        EXPECT_FALSE(requestsDeferred());
    });
}

TEST_F(RequestBudgetTest, aWebseedOfATorrentThatCannotDownloadRequestsNothing)
{
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([](evhttp_request* const request) { LoopbackServer::reply(request, 503, "Service Unavailable", {}); });

    auto* const tor = makeBudgetTorrent("refill-webseed-limited.bin", server->url());
    blockingRunInSessionThread([tor] {
        tr_torrentSetSpeedLimit_KBps(tor, tr_direction::PeerToClient, 0U);
        tr_torrentUseSpeedLimit(tor, tr_direction::PeerToClient, true);
    });
    EXPECT_FALSE(webseedRequestsInARefill(tor));
}

TEST_F(RequestBudgetTest, aPeerGetsNoMoreThanItsShareOfTheBudget)
{
    auto* const tor = startBudgetTorrent("share.bin");

    // Three peers send and none has a rate yet. The requester is about to send too, so a share
    // is a quarter of the budget, though all of it is spare.
    EXPECT_EQ(BudgetBlocks / 4U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }));
}

TEST_F(RequestBudgetTest, aPeerThatTakesTheLastSpareBlocksWaitsForWrites)
{
    auto* const tor = startBudgetTorrent("spare-tie.bin");

    // The other peer delivers nothing, so the requester's share equals the spare count, below what
    // it asks for. Taking every spare block leaves nothing for others, so finished writes refill.
    auto const requester = Requester{ .rate = Speed{ 10U, Speed::Units::MByps } };
    EXPECT_EQ(BudgetBlocks - 1U, blocksOfferedOnceTheBudgetFrees(tor, { tor }, requester, 1U));
    EXPECT_TRUE(requests_deferred_);
}

TEST_F(RequestBudgetTest, aPeerServedShortOfSpareIsNotDeferred)
{
    auto* const tor = startBudgetTorrent("spare-short-wishlist.bin");

    auto holder = std::unique_ptr<RequestBudgetPeer>{};
    blockingRunInSessionThread([tor, &holder] {
        holder = std::make_unique<RequestBudgetPeer>(*tor);
        holder->set_active_requests({ .begin = 0U, .end = BudgetBlocks });
    });
    std::ignore = addSendingPeer(*tor);
    ASSERT_EQ(0U, requestCount());

    auto n_blocks = size_t{};
    blockingRunInSessionThread([this, tor, &holder, &n_blocks] {
        tr::detail::tr_peerMgrStopBandwidthTimer(peerManager());
        holder->clear_active_requests();
        holder->set_active_requests({ .begin = 0U, .end = 4U });
        EXPECT_EQ(BudgetBlocks - 4U, session_->spare_request_blocks());
        clearDeferredRequests();
        auto peer = SeedRequestPeer{ *tor, Speed{ 10U, Speed::Units::MByps } };
        peer.setHasPiece(0U);
        for (auto const& span : tr_peerMgrGetNextRequests(tor, &peer, BudgetBlocks)) {
            n_blocks += span.end - span.begin;
        }
        requests_deferred_ = requestsDeferred();
        holder.reset();
    });

    EXPECT_EQ(1U, n_blocks);
    EXPECT_FALSE(requests_deferred_);
}

TEST_F(RequestBudgetTest, aPeerCutShortByItsShareWithMostOfTheBudgetSpareWaitsForItsBlocks)
{
    auto* const tor = startBudgetTorrent("share-not-deferred.bin");

    // Finished writes would barely grow the share, so the peer asks again as its blocks arrive.
    EXPECT_EQ(BudgetBlocks / 4U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }));
    EXPECT_FALSE(requests_deferred_);
}

TEST_F(RequestBudgetTest, aPeerCutShortByItsShareWithLittleSpareRequestsMoreAsWritesFinish)
{
    auto* const tor = startBudgetTorrent("share-deferred.bin");

    // Queued writes hold all but 4 blocks, under the refill threshold of an eighth of the budget.
    // Writes that finish grow the share, so they refill.
    auto constexpr Queued = BudgetBlocks - 4U;
    EXPECT_EQ(1U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, {}, Queued));
    EXPECT_TRUE(requests_deferred_);
}

TEST_F(RequestBudgetTest, aPeerCutShortByItsShareThatFindsNoBlocksIsNotDeferred)
{
    auto* const tor = startBudgetTorrent("share-nothing-left.bin");
    auto constexpr Queued = BudgetBlocks - 4U;
    auto const requester = Requester{ .has_pieces = false };
    EXPECT_EQ(0U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, requester, Queued));
    EXPECT_FALSE(requests_deferred_);
}

TEST_F(RequestBudgetTest, aCountedPeerSharesWithTheOthersCounted)
{
    auto* const tor = startBudgetTorrent("share-counted.bin");

    // The requester is one of the three peers counted, so a share is a third of the budget.
    EXPECT_EQ(BudgetBlocks / 3U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, { .counted = true }));
}

TEST_F(RequestBudgetTest, aPeerThatSpeedsUpKeepsTheShareOfTheRateItWasCountedAt)
{
    auto* const tor = startBudgetTorrent("share-ramp.bin");

    // The requester had no rate when the three peers were counted. Weighed against that count's
    // total, its newer rate would earn it the whole budget.
    auto const requester = Requester{ .rate = Speed{ 10U, Speed::Units::MByps }, .counted = true };
    EXPECT_EQ(BudgetBlocks / 3U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, requester));
}

TEST_F(RequestBudgetTest, blocksInFlightCountAgainstTheShare)
{
    auto* const tor = startBudgetTorrent("share-in-flight.bin");

    auto constexpr InFlight = BudgetBlocks / 16U;
    EXPECT_EQ(
        (BudgetBlocks / 4U) - InFlight,
        blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, { .in_flight = InFlight }));
}

TEST_F(RequestBudgetTest, aPeerThatDeliversGetsTheShareItsRateEarns)
{
    auto* const tor = startBudgetTorrent("share-rate.bin");

    // The three peers send nothing yet, so the requester delivers all the data: its share is the
    // whole budget, not a quarter of it.
    auto const requester = Requester{ .rate = Speed{ 10U, Speed::Units::MByps } };
    EXPECT_EQ(BudgetBlocks, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, requester));

    // It got all it asked for, so there is nothing to refill as writes finish.
    EXPECT_FALSE(requests_deferred_);
}

TEST_F(RequestBudgetTest, theBudgetIsSharedAcrossTorrents)
{
    auto* const tor = startBudgetTorrent("share-a.bin");
    auto* const other = startBudgetTorrent("share-b.bin");

    // The budget is the session's, so the peer sending for the other torrent counts too.
    EXPECT_EQ(BudgetBlocks / 4U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, other }));
}

TEST_F(RequestBudgetTest, queuedWritesAreLeftOutOfTheShares)
{
    auto* const tor = startBudgetTorrent("share-queued.bin");

    // A quarter of the budget waits to be written, so the requester and the three peers share
    // the rest.
    auto constexpr Queued = BudgetBlocks / 4U;
    EXPECT_EQ((BudgetBlocks - Queued) / 4U, blocksOfferedOnceTheBudgetFrees(tor, { tor, tor, tor }, {}, Queued));
}

TEST(RequestShareTest, aSenderGetsItsPartOfTheTotalRate)
{
    EXPECT_EQ(60U, tr_peerMgrRequestShareBlocks(120U, { .count = 3U, .rate_byps = 600U }, 300U));
}

TEST(RequestShareTest, aSlowSenderGetsHalfAnEqualPart)
{
    EXPECT_EQ(20U, tr_peerMgrRequestShareBlocks(120U, { .count = 3U, .rate_byps = 600U }, 10U));
}

TEST(RequestShareTest, sendersWithoutARateShareEqually)
{
    EXPECT_EQ(40U, tr_peerMgrRequestShareBlocks(120U, { .count = 3U }, 0U));
}

TEST(RequestShareTest, aSenderGetsAtLeastOneBlock)
{
    EXPECT_EQ(1U, tr_peerMgrRequestShareBlocks(2U, { .count = 3U }, 0U));
}

TEST_F(RequestBudgetTest, duplicateWebseedResponseReleasesItsReservation)
{
    auto release_response = std::promise<void>{};
    auto const response_allowed = release_response.get_future().share();
    auto requested = std::promise<void>{};
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([&](evhttp_request* const request) {
        requested.set_value();
        EXPECT_EQ(std::future_status::ready, response_allowed.wait_for(5s));
        LoopbackServer::reply(request, 206, "Partial Content", std::string(TrBlockSize, '\0'));
    });
    auto* const tor = makeBudgetTorrent("duplicate.bin");
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([&] {
        webseed_ = tr_webseed::create(*tor, server->url(), nullptr, nullptr);
        auto const span = tr_block_span_t{ .begin = 0U, .end = 1U };
        webseed_->request_blocks(&span, 1U);
        EXPECT_EQ(BudgetBlocks - 1U, session_->spare_request_blocks());
        tor->save_block(0U, zeroBlock(tor, 0U));
        EXPECT_EQ(BudgetBlocks - 2U, session_->spare_request_blocks());
        tr_torrentStop(tor);
    });
    EXPECT_EQ(std::future_status::ready, requested.get_future().wait_for(5s));
    release_response.set_value();

    EXPECT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks - 1U; }, MaxWaitMsec));
    blockingRunInSessionThread([this] {
        EXPECT_EQ(0U, webseed_->active_requests().count());
        EXPECT_EQ(TrBlockSize, session_->local_data.enqueued_write_bytes());
    });
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks; }, MaxWaitMsec));
}

// A webseed's block that the torrent can't take, here because a move is
// under way, is reported as rejected. Nothing else puts a block that a
// webseed asked for back among the blocks to request.
TEST_F(RequestBudgetTest, aWebseedBlockTheTorrentTurnsDownIsRejected)
{
    auto release_response = std::promise<void>{};
    auto const response_allowed = release_response.get_future().share();
    auto requested = std::promise<void>{};
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([&](evhttp_request* const request) {
        requested.set_value();
        EXPECT_EQ(std::future_status::ready, response_allowed.wait_for(5s));
        LoopbackServer::reply(request, 206, "Partial Content", std::string(TrBlockSize, '\0'));
    });
    auto* const tor = startBudgetTorrent("turned-down.bin");

    // counted on the session thread, where the webseed reports
    auto n_rejected = size_t{};

    // the move waits for a worker
    tr::detail::set_workers_paused(session_->local_data, true);
    auto& state = newLocationState();
    blockingRunInSessionThread([&] {
        webseed_ = tr_webseed::create(*tor, server->url(), countRejections, &n_rejected);
        auto const span = tr_block_span_t{ .begin = 0U, .end = 1U };
        webseed_->request_blocks(&span, 1U);
        tr_torrentSetLocation(tor, tr_pathbuf{ session_->configDir(), "/target"sv }, true, &state);
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));
    });
    EXPECT_EQ(std::future_status::ready, requested.get_future().wait_for(5s));
    release_response.set_value();

    EXPECT_TRUE(waitForInSessionThread([this] { return webseed_->active_requests().count() == 0U; }, MaxWaitMsec));
    blockingRunInSessionThread([tor, &n_rejected] {
        EXPECT_EQ(1U, n_rejected);
        EXPECT_FALSE(tor->has_block_or_pending(0U));
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&state] { return state == TR_LOC_DONE; }, MaxWaitMsec));
}

// A banned webseed's tasks never finish, so its blocks are reported as rejected
// for others to request.
TEST_F(RequestBudgetTest, aBannedWebseedRejectsItsRequests)
{
    auto* const tor = startBudgetTorrent("banned.bin");
    blockingRunInSessionThread([this, tor] {
        auto n_rejected = size_t{};
        // nothing listens there
        webseed_ = tr_webseed::create(*tor, "http://127.0.0.1:1/", countRejections, &n_rejected);
        auto const span = tr_block_span_t{ .begin = 1U, .end = 4U };
        webseed_->request_blocks(&span, 1U);
        EXPECT_EQ(3U, webseed_->active_requests().count());

        webseed_->ban();
        EXPECT_EQ(3U, n_rejected);
        EXPECT_EQ(0U, webseed_->active_requests().count());
        webseed_.reset();
    });
}

TEST_F(RequestBudgetTest, aSecondPeerRacesForTheLastBlocks)
{
    auto const [tor, first] = startTorrentInEndgame("endgame.bin");
    auto& second = addSendingPeer(*tor);

    // one block at a time while it has no speed, also after two more pulses
    ASSERT_TRUE(waitFor([this] { return requestCount() == 3U; }, MaxWaitMsec));
    EXPECT_FALSE(waitFor([this] { return requestCount() != 3U; }, 1100));

    // the first copy wins
    receiveBlock(second, second.requests.front());
    EXPECT_TRUE(waitFor([this, &first] { return requestCount() == 4U && first.n_cancels == 1U; }, MaxWaitMsec));
    EXPECT_NE(second.requests.front().piece, second.requests.back().piece);
}

TEST_F(RequestBudgetTest, fastPeersTakeTheLastBlocksOverFromASlowOne)
{
    auto const [tor, slow] = startTorrentInEndgame("takeover.bin");
    auto const fast = std::array<ConnectedPeer*, 2>{ &addSendingPeer(*tor), &addSendingPeer(*tor) };
    ASSERT_TRUE(waitFor([this] { return requestCount() == 4U; }, MaxWaitMsec));
    EXPECT_EQ(0U, slow.n_cancels);

    // blocks that we have count towards a peer's speed too
    auto const send_and_check = [&] {
        for (auto const* const peer : fast) {
            receiveBlock(*peer, { .piece = 9U, .offset = 0U, .length = TrBlockSize });
        }
        return requestCount() == 6U && slow.n_cancels == 2U;
    };
    EXPECT_TRUE(waitFor(send_and_check, MaxWaitMsec));
    EXPECT_EQ(0U, fast[0]->n_cancels + fast[1]->n_cancels);
    EXPECT_EQ(BudgetBlocks - 4U, spareBlocks());
}

TEST_F(RequestBudgetTest, aPeerBelowTheMarginKeepsAOneSecondAllowance)
{
    auto const [tor, first] = startTorrentInEndgame("below-margin.bin", 6U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });

    // 6 blocks over the 2 s rate window is 48 KiB/s (3 blocks/s), below 64 KiB/s
    auto& below = addSendingPeer(*tor, 6U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrBandwidthPulse(peerManager()); });
    EXPECT_TRUE(waitFor([this] { return requestCount() == 9U; }, MaxWaitMsec));
    EXPECT_EQ(3U, std::size(below.requests));
    EXPECT_EQ(0U, first.n_cancels);
}

TEST_F(RequestBudgetTest, aFastPeerUsesItsSecondSecondOnlyForSecondCopies)
{
    auto const [tor, first] = startTorrentInEndgame("two-seconds.bin", 7U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });

    auto& second_slow = addSendingPeer(*tor, 0U, 5U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrBandwidthPulse(peerManager()); });
    ASSERT_TRUE(waitFor([this] { return requestCount() == 8U; }, MaxWaitMsec));

    // 10 blocks over 2 s is 80 KiB/s: 5 blocks for takeovers, 10 for second copies.
    // Pieces 0..4 fill its 1 s takeover cap, so it skips full piece 5 and still takes piece 6.
    auto& faster = addSendingPeer(*tor, 10U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrBandwidthPulse(peerManager()); });
    ASSERT_TRUE(waitFor([this] { return requestCount() == 14U; }, MaxWaitMsec));
    EXPECT_EQ(6U, std::size(faster.requests));
    EXPECT_EQ(6U, faster.requests.back().piece);
    EXPECT_EQ(0U, first.n_cancels + second_slow.n_cancels);

    // Another fast peer (64 KiB/s) still under its 1 s takeover cap can take piece 5 over,
    // even though `faster` comes ahead of it and still has second-copy room left.
    auto& fast_enough = addSendingPeer(*tor, 8U, 5U);
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrBandwidthPulse(peerManager()); });
    EXPECT_TRUE(waitFor(
        [this, &first, &second_slow] { return requestCount() == 15U && first.n_cancels + second_slow.n_cancels == 1U; },
        MaxWaitMsec));
    ASSERT_EQ(1U, std::size(fast_enough.requests));
    EXPECT_EQ(5U, fast_enough.requests.front().piece);
}

TEST_F(RequestBudgetTest, theLastOfTheBudgetIsNotForDuplicates)
{
    auto const [tor, first] = startTorrentInEndgame("endgame.bin");
    auto* const other = startBudgetTorrent("starved.bin");
    auto holder = std::unique_ptr<RequestBudgetPeer>{};
    blockingRunInSessionThread([other, &holder] {
        holder = std::make_unique<RequestBudgetPeer>(*other);
        holder->set_active_requests({ .begin = 0U, .end = BudgetBlocks - 2U });
    });
    auto& second = addSendingPeer(*tor);
    auto& starved = addSendingPeer(*other);
    EXPECT_EQ(2U, requestCount());

    // a pulse hands four blocks to the torrent that has some to request
    blockingRunInSessionThread([&holder] { holder->set_active_requests({ .begin = 0U, .end = 4U }, false); });
    EXPECT_TRUE(waitFor([this, &starved] { return requestCount() == 6U && std::size(starved.requests) == 4U; }, MaxWaitMsec));
    EXPECT_EQ(0U, spareBlocks());

    blockingRunInSessionThread([&holder] { holder.reset(); });
    EXPECT_TRUE(waitFor([this, &second] { return requestCount() > 6U && !std::empty(second.requests); }, MaxWaitMsec));
}

TEST_F(RequestBudgetTest, aBlockThatAWebseedIsFetchingIsNotDuplicated)
{
    auto release_response = std::promise<void>{};
    auto const response_allowed = release_response.get_future().share();
    auto const server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([response_allowed](evhttp_request* const request) {
        EXPECT_EQ(std::future_status::ready, response_allowed.wait_for(5s));
        LoopbackServer::reply(request, 503, "Service Unavailable", {});
    });

    auto* const tor = startAlmostDoneTorrent("fetching.bin", server->url());
    ASSERT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks - LastBlocks; }, MaxWaitMsec));
    std::ignore = addSendingPeer(*tor);

    // for two pulses
    EXPECT_FALSE(waitFor([this] { return requestCount() != 0U; }, 1100));
    release_response.set_value();
}

// A peer that shared a block with one that let go of it still has our request.
TEST_F(RequestBudgetTest, aChokingPeersBlocksGoToOthersOnce)
{
    auto* const tor = startAlmostDoneTorrent("choking.bin");
    auto const& choking = addPeer(*tor, false);
    ASSERT_TRUE(waitFor([this] { return requestCount() == LastBlocks; }, 15000));
    auto const& other = addSendingPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() == 3U; }, MaxWaitMsec));

    receive(choking, { 0U, 0U, 0U, 1U, 0U });
    EXPECT_TRUE(waitFor([this] { return requestCount() == 4U; }, MaxWaitMsec));
    EXPECT_EQ(BudgetBlocks - 2U, spareBlocks());
    EXPECT_NE(other.requests.front().piece, other.requests.back().piece);
}

// A late copy, as when a cancel crosses the block on the wire, is no reason to
// stop reading: a peer with nothing left to send may never wake the reader again.
TEST_F(RequestBudgetTest, aMessageBehindALateCopyIsRead)
{
    auto& peer = startTorrentInEndgame("late.bin").second;
    auto const block = blockMessage(peer.requests.front());
    receive(peer, block);
    ASSERT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks - 1U; }, MaxWaitMsec));
    EXPECT_EQ(1U, senderCount());

    // the late copy's last byte arrives in the same read as a choke
    receive(peer, { block.begin(), block.end() - 1 });
    receive(peer, { block.back(), 0U, 0U, 0U, 1U, 0U });
    EXPECT_TRUE(waitFor([this] { return senderCount() == 0U; }, MaxWaitMsec));
}

// A block that arrives while its piece is deselected is dropped. That answers
// the request, so reselecting the piece requests the block again right away.
TEST_F(RequestBudgetTest, aBlockDroppedWhileDeselectedIsRequestedAgainOnceReselected)
{
    static auto constexpr File = tr_file_index_t{ 0U };
    auto* const tor = zeroPiecesTorrentInit("reselect", TrBlockSize, 2U, { TrBlockSize, TrBlockSize });
    tr_torrentStart(tor);
    ASSERT_TRUE(waitForStart(tor));
    auto& peer = addPeer(*tor);
    ASSERT_TRUE(waitFor([this] { return requestCount() == 2U; }, 15000));

    tr_torrentSetFileDLs(tor, std::span{ &File, 1U }, false);
    receiveBlock(peer, { .piece = 0U, .offset = 0U, .length = TrBlockSize });
    EXPECT_TRUE(waitFor([this] { return spareBlocks() == BudgetBlocks - 1U; }, MaxWaitMsec));

    tr_torrentSetFileDLs(tor, std::span{ &File, 1U }, true);
    EXPECT_TRUE(waitFor([this] { return requestCount() == 3U; }, MaxWaitMsec));
    EXPECT_EQ(0U, peer.requests.back().piece);
}

// A peer's block that the torrent turns down while a move is pending frees its
// request and write budget right away and is re-requested once the move ends.
TEST_F(RequestBudgetTest, aPeerBlockTheTorrentTurnsDownIsRejectedAndReRequested)
{
    auto* const tor = startBudgetTorrent("peer-turned-down.bin");
    auto& peer = addPeer(*tor);
    ASSERT_TRUE(waitFor(
        [&peer] {
            collectMessages(peer);
            return !peer.requests.empty();
        },
        MaxWaitMsec));

    auto const initial_requests = peer.requests.size();
    auto const req = peer.requests.front();
    auto const block = tor->piece_loc(req.piece, req.offset).block;
    auto const spare_before = spareBlocks();

    tr::detail::set_workers_paused(session_->local_data, true);
    auto& state = newLocationState();
    blockingRunInSessionThread([&] {
        tr_torrentSetLocation(tor, tr_pathbuf{ session_->configDir(), "/target"sv }, true, &state);
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));
    });

    receiveBlock(peer, req);

    // Dropping the block frees its active request and write budget immediately.
    EXPECT_TRUE(waitFor([this, spare_before] { return spareBlocks() == spare_before + 1U; }, MaxWaitMsec));
    blockingRunInSessionThread([tor, block] { EXPECT_FALSE(tor->has_block_or_pending(block)); });

    // Once the move finishes, the rejected block is requested again without waiting for timeout.
    tr::detail::set_workers_paused(session_->local_data, false);
    ASSERT_TRUE(waitFor([&state] { return state == TR_LOC_DONE; }, MaxWaitMsec));
    EXPECT_TRUE(waitFor(
        [&peer, initial_requests, req] {
            collectMessages(peer);
            return std::ranges::any_of(std::span{ peer.requests }.subspan(initial_requests), [req](Request const& next) {
                return next.piece == req.piece && next.offset == req.offset;
            });
        },
        MaxWaitMsec));
}

TEST_P(WebseedRequestBudgetTest, rangeRequestsResumeAfterTheDiskQueueDrains)
{
    auto const peer_blocks = GetParam() ? size_t{ 32U } : size_t{};
    auto const available_bytes = (BudgetBlocks - peer_blocks) * TrBlockSize;
    if (GetParam()) {
        auto* const peer_torrent = makeBudgetTorrent("peer.bin");
        tr_torrentStart(peer_torrent);
        ASSERT_TRUE(waitForStart(peer_torrent));
        auto& peer = addPeer(*peer_torrent);
        ASSERT_TRUE(waitFor(
            [&peer, peer_blocks] {
                collectMessages(peer);
                return peer.requests.size() >= peer_blocks;
            },
            15000));
        EXPECT_EQ(peer_blocks, requestCount());
    }

    auto requests = std::atomic<size_t>{};
    auto received_bytes = std::atomic<uint64_t>{};
    auto server = LoopbackServer::create(TR_AF_INET);
    if (!server) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    server->setHandler([&](evhttp_request* const request) {
        auto const* header = evhttp_find_header(evhttp_request_get_input_headers(request), "Range");
        if (header == nullptr) {
            ADD_FAILURE() << "missing HTTP range";
            LoopbackServer::reply(request, 400, "Bad Request", {});
            return;
        }
        auto const range = std::string_view{ header };
        auto const dash = range.find('-');
        auto begin = uint64_t{};
        auto end = uint64_t{};
        if (!range.starts_with("bytes=") || dash == std::string_view::npos ||
            std::from_chars(range.data() + 6U, range.data() + dash, begin).ec != std::errc{} ||
            std::from_chars(range.data() + dash + 1U, range.data() + range.size(), end).ec != std::errc{} || begin > end ||
            end >= TorrentSize) {
            ADD_FAILURE() << "invalid HTTP range: " << range;
            LoopbackServer::reply(request, 400, "Bad Request", {});
            return;
        }
        auto const length = end - begin + 1U;
        EXPECT_LE(length, available_bytes);
        ++requests;
        received_bytes += length;
        auto const content_range = fmt::format("bytes {}-{}/{}", begin, end, TorrentSize);
        evhttp_add_header(evhttp_request_get_output_headers(request), "Content-Range", content_range.c_str());
        LoopbackServer::reply(request, 206, "Partial Content", std::string(static_cast<size_t>(length), '\0'));
    });

    auto* const tor = makeBudgetTorrent("webseed.bin", server->url());
    tr::detail::set_workers_paused(session_->local_data, true);
    tr_torrentStart(tor);
    ASSERT_TRUE(
        waitFor([this, available_bytes] { return session_->local_data.enqueued_write_bytes() == available_bytes; }, 15000));
    EXPECT_EQ(0U, spareBlocks());
    EXPECT_EQ(available_bytes, received_bytes.load());
    auto const requests_when_full = requests.load();
    EXPECT_FALSE(waitFor([&requests, requests_when_full]() { return requests.load() != requests_when_full; }, 2500));

    tr::detail::set_workers_paused(session_->local_data, false);
    ASSERT_TRUE(waitFor(
        [tor] {
            auto const lock = tor->unique_lock();
            return tor->is_done();
        },
        30000));
    EXPECT_EQ(TorrentSize, received_bytes.load());
    EXPECT_GT(requests.load(), requests_when_full);
    EXPECT_EQ(BudgetBlocks - peer_blocks, spareBlocks());
    EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
    if (GetParam()) {
        EXPECT_EQ(peer_blocks, requestCount());
    }
}

INSTANTIATE_TEST_SUITE_P(SharedBudget, WebseedRequestBudgetTest, ::testing::Bool());

TEST_P(TorrentRemovalTest, waitsForWritesAndHashesBeforeUnregistering)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const id = tor->id();
    auto const filename = tr_torrentFindFile(tor, 0U);
    auto hash_completed = false;

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, id, &hash_completed] {
        tor->save_block(0U, zeroBlock(tor, 0U));
        session_->local_data.test_piece(
            id,
            1U,
            [&hash_completed](tr_torrent_id_t, tr_piece_index_t, tr_error const& error, auto hash) {
                EXPECT_FALSE(error);
                EXPECT_TRUE(hash);
                hash_completed = true;
            });
        tr_torrentRemove(tor, GetParam());
        EXPECT_EQ(tor, session_->torrents().get(id));
        EXPECT_FALSE(tor->is_running());
        EXPECT_FALSE(tor->on_block_received(1U));
    });
    tr::detail::set_workers_paused(session_->local_data, false);

    EXPECT_TRUE(waitForInSessionThread([this, id]() { return session_->torrents().get(id) == nullptr; }, MaxWaitMsec));
    blockingRunInSessionThread([this, &hash_completed] {
        EXPECT_TRUE(hash_completed);
        EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
    });
    EXPECT_EQ(!GetParam(), tr_sys_path_exists(filename));
}

TEST_P(TorrentRemovalTest, rpcSeesTheRemovalBeforeDiskIoDrains)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const id = tor->id();
    auto const filename = tr_torrentFindFile(tor, 0U);

    // A paused write holds back the removal.
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, id] {
        tor->save_block(0U, zeroBlock(tor, 0U));
        tr_torrentRemove(tor, GetParam());
        tr_torrentRemove(tor, !GetParam());

        auto fields = tr_variant::Vector{};
        fields.emplace_back(tr_quark_get_string_view(TR_KEY_id));
        auto params = tr_variant::Map{ 2U };
        params.try_emplace(TR_KEY_fields, std::move(fields));
        params.try_emplace(TR_KEY_ids, tr_quark_get_string_view(TR_KEY_recently_active));
        auto const got = rpc(TR_KEY_torrent_get, std::move(params));
        auto const* const torrents = got.find_if<tr_variant::Vector>(TR_KEY_torrents);
        ASSERT_NE(nullptr, torrents);
        EXPECT_TRUE(std::empty(*torrents));
        auto const* const removed = got.find_if<tr_variant::Vector>(TR_KEY_removed);
        ASSERT_NE(nullptr, removed);
        ASSERT_EQ(1U, std::size(*removed));
        EXPECT_EQ(int64_t{ id }, removed->front().value_if<int64_t>());

        auto const stats = rpc(TR_KEY_session_stats, {});
        EXPECT_EQ(int64_t{ 0 }, stats.value_if<int64_t>(TR_KEY_torrent_count));

        // the torrent itself stays until its disk IO drains
        EXPECT_EQ(tor, session_->torrents().get(id));
    });
    tr::detail::set_workers_paused(session_->local_data, false);

    EXPECT_TRUE(waitForInSessionThread([this, id] { return session_->torrents().get(id) == nullptr; }, MaxWaitMsec));
    // the first request's keep-or-delete choice stands
    EXPECT_EQ(!GetParam(), tr_sys_path_exists(filename));
}

INSTANTIATE_TEST_SUITE_P(KeepOrDeleteData, TorrentRemovalTest, ::testing::Bool());

TEST_F(TorrentDiskIoWorkersTest, requestBudgetTracksChangesAndPeerDestruction)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    blockingRunInSessionThread([this, tor] {
        auto const budget = session_->spare_request_blocks();
        ASSERT_TRUE(budget);
        {
            auto first = RequestBudgetPeer{ *tor };
            auto second = RequestBudgetPeer{ *tor };
            first.set_active_requests({ .begin = 0U, .end = 3U });
            first.set_active_requests({ .begin = 1U, .end = 4U });
            second.set_active_requests({ .begin = 2U, .end = 4U });
            EXPECT_EQ(*budget - 6U, session_->spare_request_blocks());

            first.unset_active_request(1U);
            first.unset_active_request(1U);
            EXPECT_EQ(*budget - 5U, session_->spare_request_blocks());
            first.set_active_requests({ .begin = 2U, .end = 4U }, false);
            EXPECT_EQ(*budget - 3U, session_->spare_request_blocks());

            second.ban();
            second.clear_active_requests();
            EXPECT_EQ(*budget - 1U, session_->spare_request_blocks());
        }
        EXPECT_EQ(budget, session_->spare_request_blocks());
    });
}

TEST_F(TorrentDiskIoWorkersTest, queuedWritesConsumeTheRequestBudget)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;

    auto budget = std::optional<size_t>{};
    blockingRunInSessionThread([this, &budget] { budget = session_->spare_request_blocks(); });
    ASSERT_TRUE(budget.has_value());
    EXPECT_GT(*budget, 0U);

    // a queued write takes its block out of the budget until it lands
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, block, &budget] {
        ASSERT_TRUE(tor->on_block_received(block));
        tor->save_block(block, zeroBlock(tor, block));
        EXPECT_EQ(*budget - 1U, session_->spare_request_blocks());
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitForInSessionThread([tor, block]() { return tor->has_block(block); }, MaxWaitMsec));
    blockingRunInSessionThread([this, &budget] { EXPECT_EQ(budget, session_->spare_request_blocks()); });
}

TEST_F(TorrentDiskIoWorkersTest, writesBehindBarriersConsumeTheRequestBudget)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, block] {
        auto const budget = session_->spare_request_blocks();
        ASSERT_TRUE(budget.has_value());
        tor->save_block(block, zeroBlock(tor, block));
        session_->local_data.close_torrent(tor->id());
        tor->save_block(block + 1U, zeroBlock(tor, block + 1U));
        EXPECT_EQ(*budget - 2U, session_->spare_request_blocks());
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(
        waitForInSessionThread([tor, block]() { return tor->has_block(block) && tor->has_block(block + 1U); }, MaxWaitMsec));
    EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
}

TEST_F(TorrentDiskIoWorkersTest, blockCountsOnlyAfterItsWriteFinishes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;

    blockingRunInSessionThread([tor, block] {
        ASSERT_TRUE(tor->on_block_received(block));
        tor->save_block(block, zeroBlock(tor, block));

        // the write is on a worker, so the block is pending but not ours
        EXPECT_FALSE(tor->has_block(block));
        EXPECT_TRUE(tor->has_block_or_pending(block));
        EXPECT_FALSE(tor->on_block_received(block));
    });

    EXPECT_TRUE(waitForInSessionThread([tor, block]() { return tor->has_block(block); }, MaxWaitMsec));
    EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
}

TEST_F(TorrentDiskIoWorkersTest, blockArrivingDuringAMoveIsDropped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    auto const target = tr_pathbuf{ sandboxDir(), "/target" };
    auto& state = newLocationState();

    // The move waits for a worker. A block that was requested before the
    // move began arrives, and isn't queued behind it.
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, block, &target, &state] {
        tr_torrentSetLocation(tor, target, true, &state);
        EXPECT_EQ(TR_LOC_MOVING, state);
        EXPECT_TRUE(session_->local_data.admin_op_pending(tor->id()));

        EXPECT_FALSE(tor->on_block_received(block));
        EXPECT_FALSE(tor->has_block_or_pending(block));
        EXPECT_EQ(0U, session_->local_data.enqueued_write_bytes());
    });

    // once the move is done, the block can be downloaded again
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitForInSessionThread([&state] { return state == TR_LOC_DONE; }, MaxWaitMsec));
    blockingRunInSessionThread([this, tor, block] {
        EXPECT_FALSE(session_->local_data.admin_op_pending(tor->id()));
        ASSERT_TRUE(tor->on_block_received(block));
        tor->save_block(block, zeroBlock(tor, block));
    });
    EXPECT_TRUE(waitForInSessionThread([tor, block]() { return tor->has_block(block); }, MaxWaitMsec));
}

TEST_F(TorrentDiskIoWorkersTest, queuedMovesUseTheLatestSourceDirectory)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    auto const first_dir = tr_pathbuf{ sandboxDir(), "/first" };
    auto const last_dir = tr_pathbuf{ sandboxDir(), "/last" };
    auto& first_state = newLocationState();
    auto& last_state = newLocationState();
    auto closed = std::atomic<bool>{ false };

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, block, &first_dir, &last_dir, &first_state, &last_state, &closed] {
        tor->save_block(block, zeroBlock(tor, block));
        tr_torrentSetLocation(tor, first_dir, true, &first_state);
        tr_torrentSetLocation(tor, last_dir, true, &last_state);
        EXPECT_EQ(TR_LOC_MOVING, first_state);
        EXPECT_EQ(TR_LOC_MOVING, last_state);
        session_->local_data.close_torrent(tor->id(), [&closed](tr_torrent_id_t) { closed = true; });
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&closed] { return closed.load(); }, MaxWaitMsec));
    blockingRunInSessionThread([tor, &last_dir, &first_state, &last_state] {
        EXPECT_EQ(TR_LOC_DONE, first_state);
        EXPECT_EQ(TR_LOC_DONE, last_state);
        EXPECT_EQ(last_dir.sv(), tor->download_dir().sv());
        for (auto file = tr_file_index_t{}; file < tor->file_count(); ++file) {
            auto const found = tor->find_file(file);
            ASSERT_TRUE(found);
            EXPECT_EQ(last_dir.sv(), found->base);
        }
    });
}

TEST_F(TorrentDiskIoWorkersTest, verificationWaitsForPendingWrites)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);
    auto verified = std::atomic<bool>{ false };
    auto const tag = session_->verify_done_.connect_scoped([&verified](tr_torrent_id_t) { verified = true; });

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            tor->save_block(block, zeroBlock(tor, block));
        }
        tr_torrentVerify(tor);
        EXPECT_EQ(TR_STATUS_CHECK_WAIT, tor->activity());
    });
    EXPECT_FALSE(verified);

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&verified]() { return verified.load(); }, MaxWaitMsec));
    blockingRunInSessionThread([this, tor] {
        EXPECT_TRUE(tor->has_piece(0));
        EXPECT_EQ(0U, session_->local_data.stats().hashes_from_buffers);
        EXPECT_EQ(0U, session_->local_data.stats().hashes_from_disk);
    });
}

TEST_F(TorrentDiskIoWorkersTest, stoppingCancelsVerificationWaitingForWrites)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    auto closed = std::atomic<bool>{ false };
    auto verified = std::atomic<bool>{ false };
    auto const tag = session_->verify_done_.connect_scoped([&verified](tr_torrent_id_t) { verified = true; });

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([this, tor, block, &closed] {
        tor->save_block(block, zeroBlock(tor, block));
        tr_torrentVerify(tor);
        tr_torrentStop(tor);
        EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());
        session_->local_data.close_torrent(tor->id(), [&closed](tr_torrent_id_t) { closed = true; });
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&closed] { return closed.load(); }, MaxWaitMsec));
    blockingRunInSessionThread([tor, &verified] {
        EXPECT_EQ(TR_STATUS_STOPPED, tor->activity());
        EXPECT_FALSE(verified);
    });
}

TEST_F(TorrentDiskIoWorkersTest, cancelledVerificationRestoresDeferredPieceHashes)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;
    auto hashed = std::atomic<bool>{ false };
    auto const tag = tor->piece_completed_.connect_scoped([&hashed](tr_torrent*, tr_piece_index_t const piece) {
        if (piece == 1U) {
            hashed = true;
        }
    });

    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor, block] {
        // the paused write holds the verify back...
        tor->save_block(block, zeroBlock(tor, block));
        tr_torrentVerify(tor);

        // ...while piece 1's writes land, which defers its hash
        tor->set_has_piece(1U, false);
        auto const [begin, end] = tor->block_span_for_piece(1U);
        for (auto written = begin; written < end; ++written) {
            tor->on_block_written(written, {});
        }
        tr_torrentStop(tor);
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&hashed] { return hashed.load(); }, MaxWaitMsec));
}

TEST_F(TorrentDiskIoWorkersTest, completedPieceIsHashedFromBufferedBlocks)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);

    // The hash passing is what completes the piece.
    auto n_completed = std::atomic<size_t>{};
    auto const tag = tor->piece_completed_.connect_scoped([&n_completed](tr_torrent*, tr_piece_index_t) { ++n_completed; });

    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }
    });

    EXPECT_TRUE(waitFor([&n_completed]() { return n_completed > 0U; }, MaxWaitMsec));

    // and the hash came from the blocks still in memory
    auto const stats = session_->local_data.stats();
    EXPECT_EQ(1U, stats.hashes_from_buffers);
    EXPECT_EQ(0U, stats.hashes_from_disk);
}

TEST_F(TorrentDiskIoWorkersTest, sessionStatsReportsDiskCounters)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);

    auto n_completed = std::atomic<size_t>{};
    auto const tag = tor->piece_completed_.connect_scoped([&n_completed](tr_torrent*, tr_piece_index_t) { ++n_completed; });

    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }
    });
    EXPECT_TRUE(waitFor([&n_completed]() { return n_completed > 0U; }, MaxWaitMsec));

    auto const result = rpc(TR_KEY_session_stats, {});
    auto const* const disk = result.find_if<tr_variant::Map>(TR_KEY_disk_stats);
    ASSERT_NE(nullptr, disk);
    auto const expected = session_->local_data.stats();
    EXPECT_EQ(static_cast<int64_t>(span.end - span.begin), disk->value_if<int64_t>(TR_KEY_blocks_written));
    EXPECT_EQ(static_cast<int64_t>(expected.write_runs), disk->value_if<int64_t>(TR_KEY_write_runs));
    EXPECT_EQ(int64_t{ 1 }, disk->value_if<int64_t>(TR_KEY_hashes_from_buffers));
    EXPECT_EQ(int64_t{ 0 }, disk->value_if<int64_t>(TR_KEY_hashes_from_disk));
    for (auto const key : { TR_KEY_blocks_read, TR_KEY_read_runs }) {
        EXPECT_EQ(int64_t{ 0 }, disk->value_if<int64_t>(key)) << tr_quark_get_string_view(key);
    }
}

// A start from another thread does part of its work on the session thread.
// A stop that runs there first, as a closing session's does, wins.
TEST_F(TorrentDiskIoWorkersTest, aStopBeforeAStartReachesTheSessionThreadWins)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);

    // Hold the session thread so that the start's second half queues behind this.
    auto start_queued = std::promise<void>{};
    auto start_queued_future = start_queued.get_future();
    auto stopped = std::promise<void>{};
    session_->run_in_session_thread([tor, &start_queued_future, &stopped] {
        start_queued_future.wait();
        tr_torrentStop(tor);
        stopped.set_value();
    });
    tr_torrentStartNow(tor);
    start_queued.set_value();
    stopped.get_future().wait();

    blockingRunInSessionThread([tor] { EXPECT_FALSE(tor->is_running()); });
    EXPECT_EQ(TR_STATUS_STOPPED, tr_torrentStat(tor).activity);
}

// A close waits for the writes in flight and the hashes they start,
// then saves the resume file.
TEST_F(TorrentDiskIoWorkersTest, closeSavesWritesThatLandWhileItWaits)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);
    auto const hash = tor->info_hash();
    ASSERT_FALSE(tor->has_piece(0));

    // the writes wait until the close resumes the workers
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }
    });
    closeSession();

    session_ = tr_sessionInit(sandboxDir(), false, settings());
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));
    auto const* const reloaded = session_->torrents().get(hash);
    ASSERT_NE(nullptr, reloaded);
    EXPECT_TRUE(reloaded->has_piece(0));
}

namespace
{
// A removal that waits until the close has reported it.
class SlowRemovalTest : public TorrentDiskIoWorkersTest
{
protected:
    void SetUp() override
    {
        session_remove_func_ = [this](std::string_view const path, tr_error* const error) {
            auto lock = std::unique_lock{ mutex_ };
            cv_.wait_for(lock, std::chrono::seconds{ 10 }, [this] { return reported_; });
            return tr_sys_path_remove(path, error);
        };
        TorrentDiskIoWorkersTest::SetUp();
    }

    void setReported()
    {
        auto const lock = std::scoped_lock{ mutex_ };
        reported_ = true;
        cv_.notify_all();
    }

    // A torrent to keep while the zero torrent is removed. Its one piece
    // has two blocks, so writing the first claims it without a hash.
    [[nodiscard]] tr_torrent* otherTorrentInit()
    {
        return zeroPiecesTorrentInit("other", size_t{ 2U } * TrBlockSize, 1U);
    }

    [[nodiscard]] static bool isRemovalOf(tr_disk_activity const& activity, std::string_view const name)
    {
        return std::ranges::any_of(activity.in_flight, [name](tr_disk_activity::Op const& op) {
            return op.kind == tr_disk_activity::Op::Kind::Remove && op.torrent_name == name;
        });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool reported_ = false;
};
} // namespace

TEST_F(SlowRemovalTest, closeReportsTheRemovalItWaitsFor)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const name = std::string{ tor->name() };
    EXPECT_EQ(tr_close_phase::None, tr_sessionGetDiskActivity(session_).phase);
    tr_torrentRemove(tor, true);

    auto reported = std::optional<tr_disk_activity>{};
    tr_sessionClose(std::exchange(session_, nullptr), 0.1, [this, &name, &reported](tr_disk_activity const& activity) {
        if (!reported && isRemovalOf(activity, name)) {
            reported = activity;
            setReported();
        }
    });

    ASSERT_TRUE(reported);
    EXPECT_EQ(tr_close_phase::DrainingDisk, reported->phase);
}

// One torrent's slow disk work doesn't hold back another's resume file.
TEST_F(SlowRemovalTest, closeSavesATorrentWhileAnotherIsStillBusy)
{
    auto* const removed = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const removed_name = std::string{ removed->name() };
    auto* const saved = otherTorrentInit();
    auto const resume_file = std::string{ saved->resume_file() };

    blockingRunInSessionThread([saved, &resume_file] {
        // only a save brings the resume file back
        tr_sys_path_remove(resume_file);
        ASSERT_TRUE(saved->on_block_received(0U));
        saved->save_block(0U, zeroBlock(saved, 0U));
    });
    tr_torrentRemove(removed, true);

    auto saved_during_removal = false;
    tr_sessionClose(
        std::exchange(session_, nullptr),
        0.1,
        [this, &removed_name, &resume_file, &saved_during_removal](tr_disk_activity const& activity) {
            if (isRemovalOf(activity, removed_name) && tr_sys_path_exists(resume_file)) {
                saved_during_removal = true;
                setReported();
            }
        });

    EXPECT_TRUE(saved_during_removal);
}

// A closing session's torrents stay stopped after their resume files are
// saved, whatever asks them to start or verify.
TEST_F(SlowRemovalTest, closingSessionRefusesStartAndVerify)
{
    auto* const removed = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const removed_name = std::string{ removed->name() };
    auto* const kept = otherTorrentInit();
    tr_torrentRemove(removed, true);

    auto asked = false;
    auto activity_after = std::optional<tr_torrent_activity>{};
    tr_sessionClose(
        std::exchange(session_, nullptr),
        0.1,
        [this, &removed_name, kept, &asked, &activity_after](tr_disk_activity const& activity) {
            if (!isRemovalOf(activity, removed_name)) {
                return;
            }

            // The removal holds the close until this has had a turn to look.
            if (!std::exchange(asked, true)) {
                tr_torrentStart(kept);
                tr_torrentVerify(kept);
                return;
            }

            activity_after = tr_torrentStat(kept).activity;
            setReported();
        });

    ASSERT_TRUE(activity_after);
    EXPECT_EQ(TR_STATUS_STOPPED, *activity_after);
}

TEST_F(TorrentDiskIoWorkersTest, failedWriteSetsLocalError)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const block = tor->block_span_for_piece(0).begin;

    // Replace the block's file with a directory. Nobody can open that
    // for writing, on any platform or as root.
    auto const filename = tr_torrentFindFile(tor, 0);
    ASSERT_FALSE(std::empty(filename));
    ASSERT_TRUE(tr_sys_path_remove(filename));
    ASSERT_TRUE(tr_sys_dir_create(filename, 0, 0700));

    blockingRunInSessionThread([tor, block] {
        ASSERT_TRUE(tor->on_block_received(block));
        tor->save_block(block, zeroBlock(tor, block));
    });

    EXPECT_TRUE(waitForInSessionThread([tor]() { return tor->error().is_local_error(); }, MaxWaitMsec));

    // the block was not counted, and is no longer pending
    blockingRunInSessionThread([tor, block] {
        EXPECT_FALSE(tor->has_block(block));
        EXPECT_FALSE(tor->has_block_or_pending(block));
    });
}

TEST_F(TorrentDiskIoWorkersTest, doneStepOfAnUndoneCompletionIsDropped)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const id = tor->id();
    auto n_done = std::atomic<size_t>{};
    tr_sessionSetCompletenessCallback(session_, [&n_done](tr_torrent_id_t, tr_completeness const completeness, bool) {
        if (completeness != TR_LEECH) {
            ++n_done;
        }
    });

    // A paused write holds back each completion's done step.
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor] {
        auto const block = tor->block_span_for_piece(0U).begin;
        tor->save_block(block, zeroBlock(tor, block));
    });

    // Skipping the file that holds the missing piece completes the torrent.
    // Wanting it again undoes that, and skipping it again completes it anew.
    auto const file = tr_file_index_t{ 0U };
    for (auto const wanted : { false, true, false }) {
        tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, wanted);
    }

    // This close queues behind both done steps.
    auto closed = std::atomic<bool>{ false };
    blockingRunInSessionThread(
        [this, id, &closed] { session_->local_data.close_torrent(id, [&closed](tr_torrent_id_t) { closed = true; }); });
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&closed] { return closed.load(); }, MaxWaitMsec));
    tr_sessionSetCompletenessCallback(session_, nullptr);

    EXPECT_EQ(1U, n_done.load());
}

TEST_F(IncompleteDirWorkersTest, doneCallbackWaitsForTheMoveOut)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const download_dir = std::string{ tor->download_dir().sv() };

    EXPECT_EQ(download_dir, completeBehindAWrite(tor));
    expectFilesIn(tor, download_dir);
}

TEST_F(IncompleteDirWorkersTest, setLocationQueuedBeforeCompletionPicksTheDir)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const target = tr_pathbuf{ sandboxDir(), "/target" };
    auto& state = newLocationState();

    EXPECT_EQ(target.sv(), completeBehindAWrite(tor, [tor, &target, &state] {
                  tr_torrentSetLocation(tor, target, true, &state);
              }));
    EXPECT_EQ(TR_LOC_DONE, state);
    expectFilesIn(tor, target);
}

TEST_F(IncompleteDirWorkersTest, failedSetLocationStillLeavesTheIncompleteDir)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const download_dir = std::string{ tor->download_dir().sv() };

    // nothing can be created under a regular file
    auto const blocker = tr_pathbuf{ sandboxDir(), "/blocker" };
    createFileWithContents(blocker, std::string_view{ "x" });
    auto const target = tr_pathbuf{ blocker, "/target" };
    auto& state = newLocationState();

    EXPECT_EQ(download_dir, completeBehindAWrite(tor, [tor, &target, &state] {
                  tr_torrentSetLocation(tor, target, true, &state);
              }));
    EXPECT_EQ(TR_LOC_ERROR, state);
    expectFilesIn(tor, download_dir);
}

TEST_F(IncompleteDirWorkersTest, failedCompletionMoveKeepsPendingAndSkipsDoneStep)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const incomplete_dir = std::string{ tor->incomplete_dir().sv() };

    // Point download_dir under a regular file so moving out of incomplete_dir fails.
    auto const blocker = tr_pathbuf{ sandboxDir(), "/blocker" };
    createFileWithContents(blocker, std::string_view{ "x" });
    auto const bad_download_dir = tr_pathbuf{ blocker, "/target" };
    blockingRunInSessionThread([tor, &bad_download_dir] { tor->set_download_dir(bad_download_dir); });

    auto done_called = std::atomic<bool>{ false };
    auto completeness_called = std::atomic<bool>{ false };
    auto const done_conn = tor->done_.connect_scoped([&done_called](tr_torrent*, bool) { done_called = true; });
    tr_sessionSetCompletenessCallback(session_, [&completeness_called](tr_torrent_id_t, tr_completeness, bool) {
        completeness_called = true;
    });

    auto const file = tr_file_index_t{ 0U };
    tr_torrentSetFileDLs(tor, std::span{ &file, 1U }, false);

    EXPECT_TRUE(waitForInSessionThread(
        [this, tor] { return tor->error().is_local_error() && !session_->local_data.admin_op_pending(tor->id()); },
        MaxWaitMsec));

    blockingRunInSessionThread([tor, &incomplete_dir, &done_called, &completeness_called] {
        EXPECT_TRUE(tor->completion_move_pending());
        EXPECT_EQ(incomplete_dir, tor->incomplete_dir().sv());
        EXPECT_EQ(incomplete_dir, tor->current_dir().sv());
        EXPECT_FALSE(done_called.load());
        EXPECT_FALSE(completeness_called.load());
    });

    tr_sessionSetCompletenessCallback(session_, nullptr);
}

// A completion clears nothing from the incomplete dir that it didn't move
// out itself. A file there with a torrent file's name and size may be
// another torrent's: only the retry of a move that a kill interrupted
// knows it for a leftover copy.
TEST_F(IncompleteDirWorkersTest, aCompletionLeavesSameNamedFilesInTheIncompleteDir)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const download_dir = std::string{ tor->download_dir().sv() };
    auto const incomplete_dir = std::string{ tor->incomplete_dir().sv() };

    // The torrent's files are in the download dir already, as when it
    // was added over existing data...
    auto others = std::vector<std::pair<std::string, uint64_t>>{};
    blockingRunInSessionThread([tor, &download_dir, &incomplete_dir, &others] {
        for (auto file = tr_file_index_t{}; file < tor->file_count(); ++file) {
            auto const found = tor->find_file(file);
            ASSERT_TRUE(found);
            ASSERT_EQ(incomplete_dir, found->base);
            auto const old_path = found->filename();
            auto const new_path = found->filename_under(download_dir);
            ASSERT_TRUE(tr_sys_dir_create(tr_sys_path_dirname(new_path), TR_SYS_DIR_CREATE_PARENTS, 0700));
            ASSERT_TRUE(tr_sys_path_rename(old_path, new_path));
            if (!found->is_partial) {
                others.emplace_back(old_path, found->size);
            }
        }
    });
    ASSERT_FALSE(std::empty(others));

    // ...and files of the same names and sizes are in the incomplete dir.
    for (auto const& [path, size] : others) {
        createFileWithContents(path, std::string(static_cast<size_t>(size), 'x'));
    }

    EXPECT_EQ(download_dir, completeBehindAWrite(tor));
    expectFilesIn(tor, download_dir);
    for (auto const& [path, size] : others) {
        EXPECT_TRUE(tr_sys_path_exists(path)) << path;
    }
}

// A download whose last piece lands while the session closes is still
// seen to be done, and leaves the incomplete dir, before the close ends.
// The next session would never do it: it finds a seed from the start.
TEST_F(IncompleteDirWorkersTest, aDownloadThatCompletesDuringTheCloseLeavesTheIncompleteDir)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    auto const span = tor->block_span_for_piece(0);
    auto const hash = tor->info_hash();
    auto const download_dir = std::string{ tor->download_dir().sv() };
    ASSERT_FALSE(tor->has_piece(0));
    ASSERT_NE(download_dir, tor->current_dir().sv());

    // the writes wait until the close resumes the workers
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }
    });
    closeSession();

    session_ = tr_sessionInit(sandboxDir(), false, settings());
    auto builder = tr_torrent_builder{ session_ };
    ASSERT_EQ(1U, tr_sessionLoadTorrents(session_, &builder));
    auto const* const reloaded = session_->torrents().get(hash);
    ASSERT_NE(nullptr, reloaded);
    EXPECT_TRUE(reloaded->is_done());
    // the short lane finds it there after the torrent loads
    EXPECT_TRUE(waitForInSessionThread(
        [reloaded, &download_dir] { return reloaded->current_dir().sv() == download_dir; },
        MaxWaitMsec));
}

TEST_F(UploadTest, servesEveryRequestedBlock)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);

    // one burst of pipelined requests, as a fast leecher sends
    for (auto piece = uint32_t{}; piece < PieceCount; ++piece) {
        for (auto offset = uint32_t{}; offset < PieceSize; offset += TrBlockSize) {
            request(piece, offset);
        }
    }

    auto const n_blocks = size_t{ TotalSize / TrBlockSize };
    ASSERT_TRUE(waitForReplies(n_blocks));
    EXPECT_EQ(n_blocks, std::size(replies_));
    for (auto const& reply : replies_) {
        expectPiece(reply);
    }
}

TEST_F(UploadTest, checksAPieceBeforeSendingIt)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);
    forgetCheckedPieces(tor);

    request(1U, 0U);
    request(1U, TrBlockSize);

    ASSERT_TRUE(waitForReplies(2U));
    for (auto const& reply : replies_) {
        expectPiece(reply);
    }

    // only the piece that was asked for
    blockingRunInSessionThread([tor] {
        EXPECT_TRUE(tor->is_piece_checked(1U));
        EXPECT_FALSE(tor->is_piece_checked(0U));
        EXPECT_TRUE(tor->error().empty()) << tor->error().errmsg();
    });
}

TEST_F(UploadTest, rejectsACorruptPiece)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);

    // piece 2 changes on disk
    auto const fd = tr_sys_file_open(seedPath(), TR_SYS_FILE_WRITE, 0);
    ASSERT_NE(TR_BAD_SYS_FILE, fd);
    auto const garbage = std::string(TrBlockSize, 'x');
    EXPECT_TRUE(tr_sys_file_write_at(fd, std::data(garbage), std::size(garbage), uint64_t{ 2U } * PieceSize, nullptr));
    tr_sys_file_close(fd);

    connectPeer(tor);
    advertiseDontHave();
    forgetCheckedPieces(tor);

    request(2U, 0U);
    request(2U, TrBlockSize);
    request(3U, 0U);

    // the peer is told once that we lost piece 2, before its requests are rejected
    ASSERT_TRUE(waitForReplies(4U));
    auto ids = std::vector<uint8_t>{};
    for (auto const& reply : replies_) {
        if (reply.piece == 2U) {
            ids.push_back(reply.id);
        } else {
            expectPiece(reply);
        }
    }
    EXPECT_EQ((std::vector<uint8_t>{ MsgLtep, MsgReject, MsgReject }), ids);

    blockingRunInSessionThread([tor] {
        EXPECT_FALSE(tor->is_piece_checked(2U));
        EXPECT_TRUE(tor->error().is_local_error());
        EXPECT_TRUE(tor->error().errmsg().contains("Piece #2 is corrupt")) << tor->error().errmsg();
    });
}

TEST_F(UploadTest, answersARequestCancelledDuringItsCheckOnce)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);
    forgetCheckedPieces(tor);

    // Cancelled while its piece is checked, where the check finishes later,
    // so the read that follows the check has nobody to answer.
    request(1U, 0U);
    cancel(1U, 0U);
    request(1U, TrBlockSize);
    request(3U, 0U);
    ASSERT_TRUE(waitForReplies(3U));

    // later requests aren't held back by the cancelled one's read...
    request(3U, TrBlockSize);
    ASSERT_TRUE(waitForReplies(4U));

    // ...which got a reject or its piece, but not both
    auto const is_cancelled = [](Reply const& reply) {
        return reply.piece == 1U && reply.offset == 0U;
    };
    EXPECT_EQ(1, std::ranges::count_if(replies_, is_cancelled));
    for (auto const& reply : replies_) {
        if (!is_cancelled(reply)) {
            expectPiece(reply);
        }
    }
}

TEST_F(UploadTest, rejectsAPieceLostDuringItsRead)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);

    runDuringARead(
        [this] { request(1U, TrBlockSize); },
        [tor] {
            loseFirstBlock(tor, 1U);
            EXPECT_FALSE(tor->has_piece(1U));
        });

    // the block that was read is intact, but its piece no longer vouches for it
    ASSERT_TRUE(waitForReplies(1U));
    EXPECT_EQ(MsgReject, replies_.front().id);
    EXPECT_EQ(1U, replies_.front().piece);
    EXPECT_EQ(TrBlockSize, replies_.front().offset);
}

TEST_F(UploadTest, aCanceledCheckDoesNotRetractThePiece)
{
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);
    advertiseDontHave();
    forgetCheckedPieces(tor);

    // setting the location without a move cancels the piece's check
    runDuringARead(
        [this] { request(1U, 0U); },
        [tor] { tr_torrentSetLocation(tor, tr_torrentGetDownloadDir(tor), false, nullptr); });

    ASSERT_TRUE(waitForReplies(1U));
    EXPECT_EQ(MsgReject, replies_.front().id);

    // so the peer can still have it
    request(1U, 0U);
    ASSERT_TRUE(waitForReplies(2U));
    expectPiece(replies_.back());
}

#ifdef __linux__
// SO_RCVLOWAT is verified on Linux only. A Unix socket keeps the mark
// without honoring it, so this checks the mark the reader asks for.
TEST_F(UploadTest, readerWaitsForTheRestOfABlock)
{
    if (!tr_peer_socket_tcp::kernel_handles_read_low_watermark()) {
        GTEST_SKIP() << "This kernel stalls the sender while SO_RCVLOWAT is unmet, so the mark stays at 1";
    }
    auto* const tor = makeSeed();
    ASSERT_NE(nullptr, tor);
    blockingRunInSessionThread([tor] { loseFirstBlock(tor, 0U); });
    connectPeer(tor);

    // a Piece message for the lost block, cut off after its first bytes
    static auto constexpr NFirst = size_t{ 1000U };
    auto const block = content(0U, TrBlockSize);
    auto message = std::vector<uint8_t>{};
    appendUint32(message, 9U + TrBlockSize);
    message.push_back(MsgPiece);
    appendUint32(message, 0U);
    appendUint32(message, 0U);
    message.insert(std::end(message), std::begin(block), std::begin(block) + NFirst);
    sendRaw(message);

    auto const is_mark = [this](int const want) {
        return waitFor([this, want] { return readLowWatermark() == want; }, MaxWaitMsec);
    };
    EXPECT_TRUE(is_mark(static_cast<int>(TrBlockSize - NFirst))) << readLowWatermark();

    sendRaw({ std::begin(block) + NFirst, std::end(block) });
    EXPECT_TRUE(is_mark(1)) << readLowWatermark();

    auto const block_arrived = [this, tor] {
        auto has = false;
        blockingRunInSessionThread([tor, &has] { has = tor->has_block_or_pending(0U); });
        return has;
    };
    EXPECT_TRUE(waitFor(block_arrived, MaxWaitMsec));
}
#endif

TEST_F(UploadTest, servesMoreThanItKeepsInFlight)
{
    static auto constexpr NPieces = static_cast<uint32_t>((tr::LocalData::read_ahead_bytes() / PieceSize) + 8U);
    auto* const tor = makeSeed(NPieces);
    ASSERT_NE(nullptr, tor);
    connectPeer(tor);

    // more requests than the read-ahead budget lets into flight at once
    for (auto piece = uint32_t{}; piece < NPieces; ++piece) {
        for (auto offset = uint32_t{}; offset < PieceSize; offset += TrBlockSize) {
            request(piece, offset);
        }
    }

    auto const n_blocks = size_t{ NPieces } * (PieceSize / TrBlockSize);
    ASSERT_TRUE(waitForReplies(n_blocks));
    EXPECT_EQ(n_blocks, std::size(replies_));
    for (auto const& reply : replies_) {
        expectPiece(reply);
    }
}

namespace
{
// A verify held at its first piece while the torrent's paths change.
class VerifyDuringPathChangeTest : public TorrentDiskIoWorkersTest
{
protected:
    static auto constexpr TopDir = "files-filled-with-zeroes"sv;

    // Starts a verify, which waits at its first span until finishVerify().
    // The short lane looks for the torrent's files before the verify starts.
    void startHeldVerify(tr_torrent* const tor)
    {
        n_verified_before_ = verifiedCount();
        tr::detail::set_workers_paused(session_->local_data, true, false);
        startVerify(tor);
        tr::detail::set_workers_paused(session_->local_data, true);
    }

    // Lets the verify go on, and waits for it to finish.
    [[nodiscard]] bool finishVerify(tr_torrent const* const tor)
    {
        tr::detail::set_workers_paused(session_->local_data, false);
        return waitForVerify(tor, n_verified_before_);
    }

    // verifies finished since startHeldVerify()
    [[nodiscard]] size_t nVerified()
    {
        return verifiedCount() - n_verified_before_;
    }

    // A copy of the torrent's files under `parent`, all zeroes but the first byte.
    static void writeCopyWithABadFirstPiece(tr_torrent const* const tor, std::string_view const parent)
    {
        for (tr_file_index_t file = 0; file < tor->file_count(); ++file) {
            auto contents = std::string(tor->file_size(file), '\0');
            if (file == 0U) {
                contents.front() = '\1';
            }
            createFileWithContents(tr_pathbuf{ parent, '/', tor->file_subpath(file) }, contents);
        }
    }

private:
    size_t n_verified_before_ = 0U;
};
} // namespace

// The bytes don't change, so the verify goes on under the new names.
TEST_F(VerifyDuringPathChangeTest, aRenameDoesNotInterruptAVerify)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    startHeldVerify(tor);

    auto renamed = std::atomic<bool>{};
    tr_torrentRenamePath(tor, TopDir, "renamed", [&renamed](tr_torrent_id_t, auto, auto, tr_error const& error) {
        EXPECT_FALSE(error) << error;
        renamed = true;
    });

    ASSERT_TRUE(finishVerify(tor));
    EXPECT_TRUE(waitFor([&renamed] { return renamed.load(); }, MaxWaitMsec));
    EXPECT_EQ(1U, nVerified());
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->has_all(); }));
    EXPECT_TRUE(tr_torrentFindFile(tor, 0).contains("renamed"));
}

// The bytes arrive intact, so the verify goes on at the new location.
TEST_F(VerifyDuringPathChangeTest, aMoveDoesNotInterruptAVerify)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const target = tr_pathbuf{ sandboxDir(), "/moved"sv };
    startHeldVerify(tor);

    auto& state = newLocationState();
    tr_torrentSetLocation(tor, target, true, &state);

    ASSERT_TRUE(finishVerify(tor));
    EXPECT_TRUE(waitFor([&state] { return state != TR_LOC_MOVING; }, MaxWaitMsec));
    EXPECT_EQ(TR_LOC_DONE, state);
    EXPECT_EQ(1U, nVerified());
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->has_all(); }));
    EXPECT_TRUE(tr_torrentFindFile(tor, 0).starts_with(target.sv()));
}

// Pieces checked at the old location say nothing about the new one.
TEST_F(VerifyDuringPathChangeTest, setLocationWithoutAMoveStartsTheVerifyOver)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    auto const elsewhere = tr_pathbuf{ sandboxDir(), "/elsewhere"sv };
    writeCopyWithABadFirstPiece(tor, elsewhere);
    startHeldVerify(tor);

    // the first piece, still waiting, checks the old location
    tr_torrentSetLocation(tor, elsewhere, false, nullptr);

    ASSERT_TRUE(finishVerify(tor));
    EXPECT_FALSE(blockingRunInSessionThread([tor] { return tor->has_piece(0); }));
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->has_piece(1); }));
}

TEST_F(VerifyDuringPathChangeTest, stoppingEndsAVerify)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    startHeldVerify(tor);

    tr_torrentStop(tor);
    EXPECT_TRUE(waitFor([tor] { return tr_torrentStat(tor).activity == TR_STATUS_STOPPED; }, MaxWaitMsec));

    // The span in flight finishes, and nothing comes of it. A barrier
    // queued now runs once that span's result has been delivered.
    auto closed = std::atomic<bool>{};
    blockingRunInSessionThread(
        [this, tor, &closed] { session_->local_data.close_torrent(tor->id(), [&closed](tr_torrent_id_t) { closed = true; }); });
    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitFor([&closed] { return closed.load(); }, MaxWaitMsec));
    EXPECT_EQ(0U, nVerified());
    EXPECT_EQ(TR_STATUS_STOPPED, tr_torrentStat(tor).activity);
}

TEST_F(TorrentDiskIoWorkersTest, aVerifyClosesTheFilesItReads)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    blockingTorrentVerify(tor);
    EXPECT_TRUE(poolHoldsNoFilesOf(tor));
}

TEST_F(TorrentDiskIoWorkersTest, pausingWhileLastBlockOfPieceWritesHashesFromBuffersAndClosesFiles)
{
    auto* const tor = zeroPiecesTorrentInit("pause-in-flight", size_t{ 2U } * TrBlockSize, 2U);
    auto const span = tor->block_span_for_piece(0U);

    // Pause the torrent while the final block of piece 0 is still writing.
    // Piece 0 does not finish the file, so stop_now()'s close is the only one.
    tr::detail::set_workers_paused(session_->local_data, true);
    blockingRunInSessionThread([tor, span] {
        for (auto block = span.begin; block < span.end; ++block) {
            ASSERT_TRUE(tor->on_block_received(block));
            tor->save_block(block, zeroBlock(tor, block));
        }
        tr_torrentStop(tor);
    });

    tr::detail::set_workers_paused(session_->local_data, false);
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_piece(0U); }, MaxWaitMsec));
    EXPECT_TRUE(waitFor([this, tor] { return poolHoldsNoFilesOf(tor); }, MaxWaitMsec));

    auto const stats = session_->local_data.stats();
    EXPECT_EQ(1U, stats.hashes_from_buffers);
    EXPECT_EQ(0U, stats.hashes_from_disk);
}

namespace
{
// Covers the verifier on the threaded backend with no threads, a step at a time.
class ThreadlessVerifyTest : public TorrentDiskIoTest
{
protected:
    void SetUp() override
    {
        // so that a verify goes on in the same turn its span lands in
        settings().insert_or_assign(TR_KEY_sleep_per_seconds_during_verify, int64_t{ 0 });
        TorrentDiskIoTest::SetUp();
    }

    // A paused one-file torrent of `n_pieces` pieces of zeroes, on disk
    // under `subpath_suffix`. A piece is as long as a span can be unless
    // `piece_size` says otherwise, so that each one takes a span.
    [[nodiscard]] tr_torrent* zeroFileInit(
        std::string_view const name,
        size_t const n_pieces,
        std::string_view const subpath_suffix = {},
        size_t const piece_size = tr::LocalData::max_hash_span_bytes())
    {
        auto* const tor = zeroPiecesTorrentInit(name, piece_size, n_pieces);
        createFileWithContents(
            tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(0U), subpath_suffix },
            std::string(n_pieces * piece_size, '\0'));
        return tor;
    }

    // Starts `tor`'s verify, and lets the disk work until it's done.
    [[nodiscard]] bool pumpVerify(tr_torrent* const tor)
    {
        auto const n_before = verifiedCount();
        tr_torrentVerify(tor);
        return pumpUntil([this, tor, n_before] { return wasVerified(tor, n_before); });
    }

    // Verifies `tor`, and returns how many spans the worker read.
    [[nodiscard]] size_t countVerifySpans(tr_torrent* const tor)
    {
        auto const n_before = verifiedCount();
        tr_torrentVerify(tor);

        // the worker takes each span in one step, and reads it in the next
        auto n_steps = size_t{};
        EXPECT_TRUE(waitFor(
            [this, tor, n_before, &n_steps] {
                n_steps += blockingRunInSessionThread([this] {
                    auto n = size_t{};
                    while (tr::detail::step(session_->local_data, tr::detail::DiskThread::Worker)) {
                        ++n;
                    }
                    while (tr::detail::step(session_->local_data, tr::detail::DiskThread::ShortLane)) {
                    }
                    deliver();
                    return n;
                });
                return wasVerified(tor, n_before);
            },
            MaxWaitMsec));
        return n_steps / 2U;
    }

    // Whether `tor` has each of its pieces.
    [[nodiscard]] std::vector<bool> havePieces(tr_torrent const* const tor)
    {
        return blockingRunInSessionThread([tor] {
            auto has = std::vector<bool>{};
            for (tr_piece_index_t piece = 0; piece < tor->piece_count(); ++piece) {
                has.push_back(tor->has_piece(piece));
            }
            return has;
        });
    }

    // The worker takes the verify's next span, and reads it.
    // Session thread only.
    void readNextSpan() const
    {
        EXPECT_TRUE(tr::detail::step(session_->local_data, tr::detail::DiskThread::Worker));
        EXPECT_TRUE(tr::detail::step(session_->local_data, tr::detail::DiskThread::Worker));
    }

    // Queues a move of `tor`'s files to `dir`. The short lane holds it
    // until the test steps the lane.
    void queueMove(tr_torrent* const tor, std::string_view const dir, int volatile* const state)
    {
        tr_torrentSetLocation(tor, dir, true, state);
        waitForAdminOp(tor);
    }

    void waitForAdminOp(tr_torrent const* const tor)
    {
        EXPECT_TRUE(
            waitForInSessionThread([this, tor] { return session_->local_data.admin_op_pending(tor->id()); }, MaxWaitMsec));
    }

    // Lets the disk threads of `which` work until `done`. The verifier takes
    // its steps between these, on the session thread's timer.
    template<typename Done>
    [[nodiscard]] bool pumpUntil(Done const& done, tr::detail::DiskThread const which = tr::detail::DiskThread::Any)
    {
        return waitFor(
            [this, &done, which] {
                blockingRunInSessionThread([this, which] { pump(which); });
                return done();
            },
            MaxWaitMsec);
    }
};
} // namespace

// Its next span would wait for the move. The verifies queued behind it go
// first, and it picks up where it was once the move is done.
TEST_F(ThreadlessVerifyTest, aVerifyWaitingForAMoveLetsTheNextOneGo)
{
    auto* const moving = zeroFileInit("moving", 4U);
    auto* const next = zeroFileInit("next", 2U);
    auto const target = tr_pathbuf{ sandboxDir(), "/moved"sv };
    auto const n_before = verifiedCount();

    startVerify(moving);
    auto& state = newLocationState();
    queueMove(moving, target, &state);
    queueVerify(next);

    EXPECT_TRUE(
        pumpUntil([next] { return tr_torrentStat(next).activity == TR_STATUS_STOPPED; }, tr::detail::DiskThread::Worker));
    EXPECT_FALSE(wasVerified(moving, n_before));
    EXPECT_EQ(TR_LOC_MOVING, state);
    EXPECT_TRUE(blockingRunInSessionThread([next] { return next->has_all(); }));

    EXPECT_TRUE(
        pumpUntil([this, moving, next, n_before] { return wasVerified(moving, n_before) && wasVerified(next, n_before); }));
    EXPECT_EQ(TR_LOC_DONE, state);
    EXPECT_TRUE(blockingRunInSessionThread([moving] { return moving->has_all(); }));
    EXPECT_EQ(target.sv(), blockingRunInSessionThread([moving] { return std::string{ moving->current_dir().sv() }; }));
}

// The verify's last step renames files for what it found. It waits for a
// move queued during the verify, so it renames them where the move put them.
TEST_F(ThreadlessVerifyTest, aVerifysLastStepWaitsForAMove)
{
    auto* const tor = zeroFileInit("one", 1U, tr_torrent_files::PartialFileSuffix);
    auto const target = tr_pathbuf{ sandboxDir(), "/moved"sv };
    auto const n_before = verifiedCount();

    startVerify(tor);
    auto& state = newLocationState();
    queueMove(tor, target, &state);

    // the verify has read its only piece, and the move hasn't started
    EXPECT_TRUE(pumpUntil([tor] { return tr_torrentStat(tor).activity != TR_STATUS_CHECK; }, tr::detail::DiskThread::Worker));
    EXPECT_EQ(n_before, verifiedCount());

    EXPECT_TRUE(pumpUntil([this, n_before] { return verifiedCount() > n_before; }));
    EXPECT_EQ(TR_LOC_DONE, state);
    EXPECT_TRUE(tr_sys_path_exists(tr_pathbuf{ target, "/one"sv }));
    EXPECT_FALSE(tr_sys_path_exists(tr_pathbuf{ target, "/one"sv, tr_torrent_files::PartialFileSuffix }));
}

// With nothing on disk, every piece is missing and there's nothing to read.
// The workers take no steps here, so a verify that read would never finish.
TEST_F(ThreadlessVerifyTest, aVerifyWithNoLocalDataReadsNothing)
{
    auto* const tor = zeroPiecesTorrentInit("empty", 16384U, 4U);
    auto const n_before = verifiedCount();
    queueVerify(tor);
    EXPECT_TRUE(waitForVerify(tor, n_before));
    EXPECT_TRUE(blockingRunInSessionThread([tor] { return tor->has_none(); }));
}

// A seed has its piece hashes while its verify runs, and a seed waiting
// in line holds none. Reading them leaves the storage descriptor alone.
TEST_F(ThreadlessVerifyTest, aSeedWaitingToVerifyHoldsNoPieceHashes)
{
    auto* const first = zeroFileInit("first", 2U);
    auto* const second = zeroFileInit("second", 2U);
    ASSERT_TRUE(pumpVerify(first));
    ASSERT_TRUE(pumpVerify(second));
    auto const holds_hashes = [this](tr_torrent const* const tor) {
        return blockingRunInSessionThread([tor] { return tor->metainfo().piece_hashes() != nullptr; });
    };
    ASSERT_FALSE(holds_hashes(first));
    ASSERT_FALSE(holds_hashes(second));
    auto const first_desc = blockingRunInSessionThread([first] { return first->storage_descriptor(); });

    auto const n_before = verifiedCount();
    queueVerify(first);
    queueVerify(second);
    EXPECT_TRUE(
        pumpUntil([first] { return tr_torrentStat(first).activity == TR_STATUS_CHECK; }, tr::detail::DiskThread::ShortLane));
    EXPECT_TRUE(holds_hashes(first));
    EXPECT_EQ(first_desc, blockingRunInSessionThread([first] { return first->storage_descriptor(); }));
    EXPECT_EQ(TR_STATUS_CHECK_WAIT, tr_torrentStat(second).activity);
    EXPECT_FALSE(holds_hashes(second));

    EXPECT_TRUE(
        pumpUntil([this, first, second, n_before] { return wasVerified(first, n_before) && wasVerified(second, n_before); }));
    EXPECT_FALSE(holds_hashes(first));
    EXPECT_EQ(first_desc, blockingRunInSessionThread([first] { return first->storage_descriptor(); }));
    EXPECT_FALSE(holds_hashes(second));
}

// Stopping a seed's verify after a piece fails leaves the torrent incomplete,
// so it keeps the piece hashes the verify read.
TEST_F(ThreadlessVerifyTest, anAbortedVerifyThatLostAPieceKeepsThePieceHashes)
{
    auto* const tor = zeroFileInit("seed", 2U);
    ASSERT_TRUE(pumpVerify(tor));
    ASSERT_TRUE(blockingRunInSessionThread([tor] { return tor->metainfo().piece_hashes() == nullptr; }));

    createFileWithContents(tr_torrentFindFile(tor, 0U), std::string(tor->total_size(), '\1'));
    queueVerify(tor);
    ASSERT_TRUE(
        pumpUntil([tor] { return tr_torrentStat(tor).activity == TR_STATUS_CHECK; }, tr::detail::DiskThread::ShortLane));
    blockingRunInSessionThread([this] {
        readNextSpan();
        deliver();
    });
    tr_torrentStop(tor);
    EXPECT_TRUE(pumpUntil([tor] { return tr_torrentStat(tor).activity == TR_STATUS_STOPPED; }));

    blockingRunInSessionThread([tor] {
        EXPECT_FALSE(tor->has_all());
        EXPECT_NE(nullptr, tor->metainfo().piece_hashes());
    });
}

// A stopped verify leaves its span in flight, and that span's result lands
// during the next torrent's verify. The stopped torrent's bytes are ones,
// so the next torrent would fail its pieces if it took that result.
TEST_F(ThreadlessVerifyTest, aStoppedVerifysSpanLeavesTheNextOneAlone)
{
    auto* const stopped = zeroFileInit("stopped", 2U);
    auto* const next = zeroFileInit("next", 2U);
    createFileWithContents(tr_torrentFindFile(stopped, 0U), std::string(stopped->total_size(), '\1'));
    auto const n_before = verifiedCount();

    startVerify(stopped);
    queueVerify(next);
    tr_torrentStop(stopped);
    EXPECT_TRUE(waitFor([next] { return tr_torrentStat(next).activity == TR_STATUS_CHECK; }, MaxWaitMsec));

    EXPECT_TRUE(pumpUntil([this, next, n_before] { return wasVerified(next, n_before); }));
    EXPECT_TRUE(blockingRunInSessionThread([next] { return next->has_all(); }));
    EXPECT_FALSE(wasVerified(stopped, n_before));
}

// A verify that waited for a rename doesn't wait for the verify that went in
// its place to finish. Between that one's spans, the first in line goes on:
// of two verifies under way, the smaller torrent's.
TEST_F(ThreadlessVerifyTest, aVerifyThatWaitedForARenameGoesBackFirst)
{
    auto* const renamed = zeroFileInit("renamed", 2U);
    auto* const other = zeroFileInit("other", 8U);
    auto const n_before = verifiedCount();

    startVerify(renamed);
    auto done = std::atomic<bool>{};
    tr_torrentRenamePath(renamed, "renamed"sv, "renamed2"sv, [&done](tr_torrent_id_t, auto, auto, tr_error const& error) {
        EXPECT_FALSE(error) << error;
        done = true;
    });
    waitForAdminOp(renamed);
    queueVerify(other);

    // the renamed torrent's span lands, and the other torrent takes its place
    EXPECT_TRUE(
        pumpUntil([other] { return tr_torrentStat(other).activity == TR_STATUS_CHECK; }, tr::detail::DiskThread::Worker));

    // the rename finishes, and the renamed torrent's verify goes on first
    EXPECT_TRUE(pumpUntil([&done] { return done.load(); }, tr::detail::DiskThread::ShortLane));
    EXPECT_TRUE(
        pumpUntil([renamed] { return tr_torrentStat(renamed).activity == TR_STATUS_STOPPED; }, tr::detail::DiskThread::Worker));
    EXPECT_FALSE(wasVerified(other, n_before));
    EXPECT_TRUE(blockingRunInSessionThread([renamed] { return renamed->has_all(); }));

    EXPECT_TRUE(
        pumpUntil([this, renamed, other, n_before] { return wasVerified(renamed, n_before) && wasVerified(other, n_before); }));
    EXPECT_TRUE(blockingRunInSessionThread([other] { return other->has_all(); }));
}

// Small pieces share a span, so each doesn't pay for one: for a turn on a
// busy disk, and for a trip back to the session thread.
TEST_F(ThreadlessVerifyTest, aSpanHoldsAsManyPiecesAsFit)
{
    static auto constexpr PieceSize = size_t{ 16384U };
    static auto constexpr NPieces = tr::LocalData::max_hash_span_bytes() / PieceSize;
    auto* const tor = zeroFileInit("small-pieces", NPieces, {}, PieceSize);
    auto const n_before = verifiedCount();
    startVerify(tor);

    // the first span holds every piece
    auto const has_all = blockingRunInSessionThread([this, tor] {
        readNextSpan();
        deliver();
        return tor->has_all();
    });
    EXPECT_TRUE(has_all);

    EXPECT_TRUE(pumpUntil([this, tor, n_before] { return wasVerified(tor, n_before); }));
}

// A span of several pieces that can't be read is read again a piece at a
// time, so the pieces of a file that's there count, though the file after
// it is missing.
TEST_F(ThreadlessVerifyTest, aSpanThatCantBeReadIsReadAgainAPieceAtATime)
{
    static auto constexpr PieceSize = size_t{ 16384U };
    static auto constexpr FileSize = 2U * PieceSize;
    auto* const tor = zeroPiecesTorrentInit("one-missing", PieceSize, 4U, { FileSize, FileSize });
    createFileWithContents(tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(0U) }, std::string(FileSize, '\0'));

    EXPECT_TRUE(pumpVerify(tor));
    EXPECT_EQ((std::vector{ true, true, false, false }), havePieces(tor));
}

// A missing file costs one span, however many it would take to read. Each
// of its pieces is missing, the one it shares with the next file too.
TEST_F(ThreadlessVerifyTest, aMissingFileCostsOneSpan)
{
    static auto constexpr PieceSize = size_t{ 16384U };
    static auto constexpr SpanSize = tr::LocalData::max_hash_span_bytes();
    // two spans' worth, and half the piece it shares with the next file
    static auto constexpr MissingSize = (2U * SpanSize) + (PieceSize / 2U);
    static auto constexpr PresentSize = SpanSize - (PieceSize / 2U);
    static auto constexpr NPieces = (MissingSize + PresentSize) / PieceSize;
    static auto constexpr NMissing = (MissingSize / PieceSize) + 1U;

    auto* const tor = zeroPiecesTorrentInit("one-missing", PieceSize, NPieces, { MissingSize, PresentSize });
    createFileWithContents(tr_pathbuf{ tor->current_dir().sv(), '/', tor->file_subpath(1U) }, std::string(PresentSize, '\0'));

    // one span finds the file missing, and one reads the rest
    EXPECT_EQ(2U, countVerifySpans(tor));

    auto expected = std::vector<bool>(NPieces, true);
    std::fill_n(std::begin(expected), NMissing, false);
    EXPECT_EQ(expected, havePieces(tor));
}

// A verify reads each file once, front to back, and opens it for that.
// It closes the file when it's done, so later reads open it as usual.
TEST_F(ThreadlessVerifyTest, aVerifyOpensItsFilesForOnePass)
{
    auto* const tor = zeroFileInit("one-pass", 2U);
    auto const n_before = verifiedCount();
    startVerify(tor);

    // the worker takes the verify's first span, and reads it
    auto const verify_opened_for_one_pass = blockingRunInSessionThread([this, tor] {
        readNextSpan();
        auto const file = session_->openFiles().get(tor->id(), 0U, false);
        return file && file->is_sequential();
    });
    EXPECT_TRUE(verify_opened_for_one_pass);

    EXPECT_TRUE(pumpUntil([this, tor, n_before] { return wasVerified(tor, n_before); }));
    readFirstFile(tor);
    auto const read_opened_for_one_pass = blockingRunInSessionThread([this, tor] {
        auto const file = session_->openFiles().get(tor->id(), 0U, false);
        return file && file->is_sequential();
    });
    EXPECT_FALSE(read_opened_for_one_pass);
}

} // namespace tr::test
