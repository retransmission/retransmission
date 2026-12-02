// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <event2/util.h>

#include <gtest/gtest.h>

#include <libtransmission/bitfield.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/peer-msgs.h>
#include <libtransmission/peer-socket-tcp.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent.h>
#include <libtransmission/utils.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
class PeerMsgsTest : public SessionTest
{
protected:
    void TearDown() override
    {
        for (auto const sock : peer_sockets_) {
            tr_net_close_socket(sock);
        }
        SessionTest::TearDown();
    }

    // An I/O over a socketpair, left outside the bandwidth tree
    // so its periodic flush cannot conceal a stalled message.
    [[nodiscard]] std::shared_ptr<tr_peerIo> makeIo()
    {
        auto sockets = std::array<evutil_socket_t, 2>{};
        EXPECT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, std::data(sockets)));
        peer_sockets_.push_back(static_cast<tr_socket_t>(sockets[1]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));

        return blockingRunInSessionThread([this, fd = sockets[0]] {
            auto const address = tr_socket_address{ *tr_address::from_string("127.0.0.1"), tr_port::from_host(48000) };
            return tr_peerIo::new_incoming(
                session_,
                nullptr,
                tr_peer_socket_tcp::create(*session_, address, static_cast<tr_socket_t>(fd)));
        });
    }

    // Appends whatever the newest peer has received to `received`.
    void receive(std::string& received) const
    {
        auto buf = std::array<char, 4096>{};
        for (;;) {
            auto const n = recv(peer_sockets_.back(), std::data(buf), std::size(buf), 0);
            if (n <= 0) {
                break;
            }
            received.append(std::data(buf), static_cast<size_t>(n));
        }
    }

    // Each peer needs its own port, or the peer manager treats it as already connected.
    void connectPeer(tr_torrent* const tor, bool const remote_is_seed, uint16_t const port = 48000U)
    {
        if (!tor->is_running()) {
            tr_torrentStart(tor);
            ASSERT_TRUE(waitForInSessionThread([tor] { return tor->is_running(); }, 2000));
        }
        auto const peer_count = std::size(tr_peerMgrPeerStats(tor)) + 1U;

        auto sockets = std::array<evutil_socket_t, 2>{};
        ASSERT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, std::data(sockets)));
        auto const peer_socket = static_cast<tr_socket_t>(sockets[1]);
        peer_sockets_.push_back(peer_socket);
        ASSERT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        ASSERT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));

        auto wire = std::string{ "\023BitTorrent protocol" };
        wire.append(8, '\0');
        auto const& hash = tor->info_hash();
        wire.append(reinterpret_cast<char const*>(std::data(hash)), std::size(hash));
        wire.append("-TEST00-000000000000");
        ASSERT_EQ(static_cast<int>(std::size(wire)), send(peer_socket, std::data(wire), std::size(wire), 0));

        blockingRunInSessionThread([this, fd = sockets[0], port] {
            auto const address = tr_socket_address{ *tr_address::from_string("127.0.0.1"), tr_port::from_host(port) };
            tr_peerMgrAddIncoming(peerManager(), tr_peer_socket_tcp::create(*session_, address, static_cast<tr_socket_t>(fd)));
        });
        ASSERT_TRUE(
            waitForInSessionThread([tor, peer_count] { return std::size(tr_peerMgrPeerStats(tor)) == peer_count; }, 2000));

        // Real peers send their bitfield a round trip after the handshake.
        std::this_thread::sleep_for(300ms);

        wire.clear();
        auto pieces = tr_bitfield{ tor->piece_count() };
        if (remote_is_seed) {
            pieces.set_has_all();
        }
        auto const raw = pieces.raw();
        auto const length = static_cast<uint32_t>(std::size(raw) + 1U);
        for (auto const shift : { 24U, 16U, 8U, 0U }) {
            wire.push_back(static_cast<char>(length >> shift));
        }
        wire.push_back('\5'); // Bitfield
        wire.append(reinterpret_cast<char const*>(std::data(raw)), std::size(raw));
        if (!remote_is_seed) {
            wire.append("\0\0\0\1\2", 5); // Interested
        }
        ASSERT_EQ(static_cast<int>(std::size(wire)), send(peer_socket, std::data(wire), std::size(wire), 0));
    }

    // The test's end of each socketpair, oldest first.
    std::vector<tr_socket_t> peer_sockets_;
};

class PeerMsgsOneSlotTest : public PeerMsgsTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_upload_slots_per_torrent, 1);
        PeerMsgsTest::SetUp();
    }

    // Connects two downloaders. The first takes the only upload slot.
    // The unchoke decision is made when Interested arrives, so once both peers
    // are interested the second one has already been refused the slot.
    void connectSlotHolderAndWaitingPeer(tr_torrent* const tor)
    {
        connectPeer(tor, false, SlotHolderPort);
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(waitForInSessionThread(
            [tor] {
                auto const peers = tr_peerMgrPeerStats(tor);
                return std::size(peers) == 1U && !peers.front().peer_is_choked;
            },
            2000));

        connectPeer(tor, false, WaitingPeerPort);
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_TRUE(waitForInSessionThread(
            [tor] {
                auto const peers = tr_peerMgrPeerStats(tor);
                return std::ranges::count_if(peers, [](auto const& peer) { return peer.peer_is_interested; }) == 2;
            },
            2000));
    }

    // The timeout is a fraction of the 10 seconds between periodic rechokes.
    [[nodiscard]] bool waitForWaitingPeerUnchoke(tr_torrent* const tor)
    {
        return waitForInSessionThread(
            [tor] {
                auto const peers = tr_peerMgrPeerStats(tor);
                return std::ranges::any_of(peers, [](auto const& peer) {
                    return peer.port == WaitingPeerPort && !peer.peer_is_choked;
                });
            },
            2000);
    }

    static constexpr auto SlotHolderPort = uint16_t{ 48000U };
    static constexpr auto WaitingPeerPort = uint16_t{ 48001U };
};
} // namespace

TEST_F(PeerMsgsTest, smallProtocolMessagesFlushWithoutBandwidthPulse)
{
    auto io = makeIo();
    ASSERT_TRUE(io);

    // Interest, one request, seven requests, and larger batches.
    // Split writes model protocol headers and bodies.
    for (auto const size : { 5U, 17U, 119U, 128U, 256U }) {
        auto const expected = std::string(size, static_cast<char>(size));
        auto received = std::string{};
        blockingRunInSessionThread([&io, &expected] {
            io->write_bytes(expected.data(), 4U, false);
            io->write_bytes(expected.data() + 4U, expected.size() - 4U, false);
        });
        EXPECT_TRUE(waitForInSessionThread(
            [this, &received, size] {
                receive(received);
                return received.size() >= size;
            },
            5000))
            << "message size: " << size;
        EXPECT_EQ(expected, received);
    }

    blockingRunInSessionThread([&io] { io.reset(); });
}

TEST_F(PeerMsgsTest, deferredWriteWaitsForNextFlush)
{
    auto io = makeIo();
    ASSERT_TRUE(io);

    // A HAVE, then a request.
    auto const deferred = std::string(9U, 'h');
    auto const urgent = std::string(17U, 'r');

    blockingRunInSessionThread(
        [&io, &deferred] { io->write_bytes(deferred.data(), deferred.size(), false, tr_peerIo::Flush::WithNext); });

    // Long enough for an undeferred write to be sent.
    std::this_thread::sleep_for(50ms);
    auto received = std::string{};
    EXPECT_TRUE(blockingRunInSessionThread([this, &received] {
        receive(received);
        return received.empty();
    })) << "a deferred write was sent on its own";

    blockingRunInSessionThread([&io, &urgent] { io->write_bytes(urgent.data(), urgent.size(), false); });
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received, n = deferred.size() + urgent.size()] {
            receive(received);
            return received.size() >= n;
        },
        5000));
    EXPECT_EQ(deferred + urgent, received);

    blockingRunInSessionThread([&io] { io.reset(); });
}

TEST_F(PeerMsgsTest, queuedRequestsAreServedWithoutBandwidthPulse)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto io = makeIo();
    ASSERT_TRUE(io);

    auto msgs = blockingRunInSessionThread([tor, &io] {
        auto info = std::make_shared<tr_peer_info>(*tr_address::from_string("127.0.0.1"), uint8_t{}, TR_PEER_FROM_INCOMING, [] {
            return tr_port{};
        });
        auto peer = tr_peerMsgs::create(*tor, std::move(info), io, tr_peer_id_t{}, [](auto*, auto const&, void*) {}, nullptr);
        peer->set_choke(false);
        io->set_enabled(tr_direction::Down, true); // as the handshake leaves it
        return peer;
    });
    ASSERT_TRUE(msgs);

    // The bitfield and the unchoke.
    auto received = std::string{};
    ASSERT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return !received.empty();
        },
        5000));
    std::this_thread::sleep_for(50ms);
    blockingRunInSessionThread([this, &received] { receive(received); });
    received.clear();

    // More blocks than an idle peer's output buffer holds, then silence.
    static auto constexpr NBlocks = 16U;
    static auto constexpr BlockSize = 16384U;
    auto wire = std::string{};
    auto const append_uint32 = [&wire](uint32_t const value) {
        for (auto const shift : { 24U, 16U, 8U, 0U }) {
            wire.push_back(static_cast<char>(value >> shift));
        }
    };
    for (auto block = 0U; block < NBlocks; ++block) {
        append_uint32(13U);
        wire.push_back('\6'); // Request
        append_uint32(block / 2U); // two blocks per piece
        append_uint32(block % 2U * BlockSize);
        append_uint32(BlockSize);
    }
    ASSERT_EQ(static_cast<int>(std::size(wire)), send(peer_sockets_.back(), std::data(wire), std::size(wire), 0));

    // Each Piece message: length, id, piece, offset, block
    static auto constexpr Expected = NBlocks * (13U + BlockSize);
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return received.size() >= Expected;
        },
        5000));
    EXPECT_EQ(Expected, received.size());

    blockingRunInSessionThread([&msgs, &io] {
        msgs.reset();
        io.reset();
    });
}

TEST_F(PeerMsgsTest, haveWaitsForInterestedMessage)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    auto io = makeIo();
    ASSERT_TRUE(io);

    auto msgs = blockingRunInSessionThread([tor, &io] {
        auto info = std::make_shared<tr_peer_info>(*tr_address::from_string("127.0.0.1"), uint8_t{}, TR_PEER_FROM_INCOMING, [] {
            return tr_port{};
        });
        return tr_peerMsgs::create(*tor, std::move(info), io, tr_peer_id_t{}, [](auto*, auto const&, void*) {}, nullptr);
    });
    ASSERT_TRUE(msgs);

    // The bitfield sent on connect.
    auto received = std::string{};
    ASSERT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return !received.empty();
        },
        5000));
    std::this_thread::sleep_for(50ms);
    blockingRunInSessionThread([this, &received] { receive(received); });
    received.clear();

    blockingRunInSessionThread([&msgs] { msgs->on_piece_completed(0U); });
    std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(blockingRunInSessionThread([this, &received] {
        receive(received);
        return received.empty();
    })) << "a HAVE was sent on its own";

    blockingRunInSessionThread([&msgs] { msgs->set_interested(true); });
    static auto constexpr Have = "\x00\x00\x00\x05\x04\x00\x00\x00\x00"sv;
    static auto constexpr Interested = "\x00\x00\x00\x01\x02"sv;
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return received.size() >= Have.size() + Interested.size();
        },
        5000));
    EXPECT_EQ(std::string{ Have } + std::string{ Interested }, received);

    blockingRunInSessionThread([&msgs, &io] {
        msgs.reset();
        io.reset();
    });
}

TEST_F(PeerMsgsTest, idlePeerGetsOneKeepalivePerInterval)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    auto io = makeIo();
    ASSERT_TRUE(io);

    // Created a minute before its bitfield is written, so the idle
    // clock must restart at that write.
    auto msgs = blockingRunInSessionThread([tor, &io] {
        auto const now = tr_time();
        tr_timeUpdate(now - 60);
        auto info = std::make_shared<tr_peer_info>(*tr_address::from_string("127.0.0.1"), uint8_t{}, TR_PEER_FROM_INCOMING, [] {
            return tr_port{};
        });
        auto peer = tr_peerMsgs::create(*tor, std::move(info), io, tr_peer_id_t{}, [](auto...) {}, nullptr);
        tr_timeUpdate(now);
        return peer;
    });
    ASSERT_TRUE(msgs);

    // The bitfield sent on connect.
    auto received = std::string{};
    ASSERT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return !received.empty();
        },
        5000));
    std::this_thread::sleep_for(50ms);
    blockingRunInSessionThread([this, &received] { receive(received); });
    received.clear();

    // Pulses `n` times as if `idle` had passed since the bitfield was sent.
    auto const pulse_after = [this, &msgs](std::chrono::seconds const idle, int const n) {
        blockingRunInSessionThread([&msgs, idle, n] {
            auto const now = tr_time();
            tr_timeUpdate(now + idle.count());
            for (int i = 0; i < n; ++i) {
                msgs->pulse();
            }
            tr_timeUpdate(now);
        });
    };

    pulse_after(60s, 1);
    std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(blockingRunInSessionThread([this, &received] {
        receive(received);
        return received.empty();
    })) << "a keepalive was sent to a peer written to a minute ago";

    // Two pulses in the same interval must send only one keepalive.
    pulse_after(120s, 2);
    static auto constexpr Keepalive = "\x00\x00\x00\x00"sv;
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return received.size() >= Keepalive.size();
        },
        5000));
    std::this_thread::sleep_for(50ms);
    blockingRunInSessionThread([this, &received] { receive(received); });
    EXPECT_EQ(std::string{ Keepalive }, received);

    blockingRunInSessionThread([&msgs, &io] {
        msgs.reset();
        io.reset();
    });
}

TEST_F(PeerMsgsTest, NewSeedPromptsInterestBeforePeriodicRechoke)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);
    connectPeer(tor, true);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(waitForInSessionThread(
        [tor] {
            auto const peers = tr_peerMgrPeerStats(tor);
            return std::size(peers) == 1U && peers.front().client_is_interested;
        },
        2000));
}

TEST_F(PeerMsgsTest, NewDownloaderIsUnchokedBeforePeriodicRechoke)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectPeer(tor, false);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_TRUE(waitForInSessionThread(
        [tor] {
            auto const peers = tr_peerMgrPeerStats(tor);
            return std::size(peers) == 1U && peers.front().peer_is_interested && !peers.front().peer_is_choked;
        },
        2000));
}

TEST_F(PeerMsgsOneSlotTest, DownloaderBeyondUploadSlotsStaysChoked)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    connectSlotHolderAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());

    auto const unchoked = blockingRunInSessionThread([tor] {
        auto const peers = tr_peerMgrPeerStats(tor);
        return std::ranges::count_if(peers, [](auto const& peer) { return !peer.peer_is_choked; });
    });
    EXPECT_EQ(1, unchoked);
}

TEST_F(PeerMsgsOneSlotTest, WaitingDownloaderIsUnchokedWhenSlotHolderLosesInterest)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    connectSlotHolderAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());

    static constexpr auto NotInterested = "\0\0\0\1\3"sv;
    ASSERT_EQ(
        static_cast<int>(std::size(NotInterested)),
        send(peer_sockets_.front(), std::data(NotInterested), std::size(NotInterested), 0));

    EXPECT_TRUE(waitForWaitingPeerUnchoke(tor));
}

TEST_F(PeerMsgsOneSlotTest, WaitingDownloaderIsUnchokedWhenSlotHolderDisconnects)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    connectSlotHolderAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());

    tr_net_close_socket(peer_sockets_.front());
    peer_sockets_.erase(std::begin(peer_sockets_));

    EXPECT_TRUE(waitForWaitingPeerUnchoke(tor));
}
} // namespace tr::test
