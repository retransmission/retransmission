// This file Copyright (C) 2013-2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

#include <event2/util.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/bep55-holepunch.h>
#include <libtransmission/bitfield.h>
#include <libtransmission/crypto-utils.h> // tr_base64_decode()
#include <libtransmission/error.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-io.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/peer-mse.h>
#include <libtransmission/peer-msgs.h>
#include <libtransmission/peer-socket-tcp.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-buffer.h>
#include <libtransmission/utils.h>

#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
// a length-prefixed peer message
[[nodiscard]] std::string makeMessage(uint8_t const id, std::string_view const payload)
{
    auto message = std::string{};
    auto const length = static_cast<uint32_t>(std::size(payload) + 1U);
    for (auto const shift : { 24U, 16U, 8U, 0U }) {
        message.push_back(static_cast<char>(length >> shift));
    }
    message.push_back(static_cast<char>(id));
    message.append(payload);
    return message;
}

// our ut_metadata id, which the test peers also announce as theirs
auto constexpr UtMetadataId = uint8_t{ 3U };

// our upload_only id
auto constexpr UploadOnlyId = uint8_t{ 4U };

[[nodiscard]] std::string makeLtepMessage(uint8_t const ltep_id, std::string_view const payload)
{
    auto body = std::string(1U, static_cast<char>(ltep_id));
    body.append(payload);
    return makeMessage(20U, body);
}

[[nodiscard]] std::string makeLtepHandshake(size_t const metadata_size)
{
    return makeLtepMessage(0U, fmt::format("d1:md11:ut_metadatai{}ee13:metadata_sizei{}ee", UtMetadataId, metadata_size));
}

[[nodiscard]] std::string makeMetadataData(size_t const total_size, int const piece, std::string_view const data)
{
    auto const dict = fmt::format("d8:msg_typei1e5:piecei{}e10:total_sizei{}ee", piece, total_size);
    return makeLtepMessage(UtMetadataId, dict + std::string{ data });
}

// the ut_holepunch id that the test peers announce
auto constexpr PeerUtHolepunchId = uint8_t{ 4U };

// a ut_holepunch payload, encoded as we encode ours
[[nodiscard]] std::string makeHolepunchPayload(
    bep55::MsgType const msg_type,
    tr_socket_address const& addr,
    bep55::ErrorCode const err_code = bep55::ErrNonError)
{
    auto payload = tr::StackBuffer<bep55::PayloadFullIPv6>{};
    EXPECT_TRUE(bep55::encode(payload, msg_type, addr, err_code));
    return payload.to_string();
}

[[nodiscard]] std::string makeHolepunchMessage(bep55::MsgType const msg_type, tr_socket_address const& addr)
{
    return makeLtepMessage(bep55::LtepExtensionId, makeHolepunchPayload(msg_type, addr));
}

// `count` endpoints, each a port of `address`
[[nodiscard]] std::vector<tr_socket_address> makeEndpoints(std::string_view const address, size_t const count)
{
    auto endpoints = std::vector<tr_socket_address>{};
    for (size_t i = 0U; i < count; ++i) {
        endpoints.push_back(*tr_socket_address::from_string(fmt::format("{}:{}", address, 10000U + i)));
    }
    return endpoints;
}

[[nodiscard]] std::string makeHolepunchConnects(std::vector<tr_socket_address> const& targets)
{
    auto wire = std::string{};
    for (auto const& target : targets) {
        wire += makeHolepunchMessage(bep55::MsgConnect, target);
    }
    return wire;
}

// A rendezvous for an endpoint that isn't connected, which we answer with readMarkerReply().
// Sent last, it shows when we have read a peer's messages.
[[nodiscard]] std::string makeReadMarker()
{
    return makeHolepunchMessage(bep55::MsgRendezvous, *tr_socket_address::from_string("192.0.2.1:6881"sv));
}

[[nodiscard]] std::string readMarkerReply()
{
    return makeHolepunchPayload(bep55::MsgError, *tr_socket_address::from_string("192.0.2.1:6881"sv), bep55::ErrNotConnected);
}

auto constexpr MetadataRequest0 = "d8:msg_typei0e5:piecei0ee"sv;
auto constexpr MetadataRequest1 = "d8:msg_typei0e5:piecei1ee"sv;
auto constexpr MetadataReject0 = "d8:msg_typei2e5:piecei0ee"sv;
auto constexpr MetadataReject1 = "d8:msg_typei2e5:piecei1ee"sv;

// a macOS socketpair holds 8 KiB, less than a metadata piece, so this may take several sends
void sendAll(tr_socket_t const sock, std::string_view bytes)
{
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    while (!std::empty(bytes)) {
        if (auto const sent = send(sock, std::data(bytes), std::size(bytes), 0); sent > 0) {
            bytes.remove_prefix(static_cast<size_t>(sent));
            continue;
        }

        auto const err = EVUTIL_SOCKET_ERROR();
        ASSERT_TRUE(tr_error::is_transient(err)) << err;
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline) << "the peer never drained its socket";
        std::this_thread::sleep_for(1ms);
    }
}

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
    [[nodiscard]] std::shared_ptr<tr_peerIo> makeIo(std::string_view const peer_address = "127.0.0.1"sv)
    {
        auto sockets = std::array<evutil_socket_t, 2>{};
        EXPECT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, std::data(sockets)));
        peer_sockets_.push_back(static_cast<tr_socket_t>(sockets[1]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));

        return blockingRunInSessionThread([this, fd = sockets[0], peer_address] {
            auto const address = tr_socket_address{ *tr_address::from_string(peer_address), tr_port::from_host(48000) };
            return tr_peerIo::new_incoming(
                session_,
                nullptr,
                tr_peer_socket_tcp::create(*session_, address, static_cast<tr_socket_t>(fd)));
        });
    }

    // Appends whatever the newest peer has received to `received`.
    void receive(std::string& received) const
    {
        receive(peer_sockets_.back(), received);
    }

    // Appends whatever the peer at `sock` has received to `received`.
    static void receive(tr_socket_t const sock, std::string& received)
    {
        auto buf = std::array<char, 4096>{};
        for (;;) {
            auto const n = recv(sock, std::data(buf), std::size(buf), 0);
            if (n <= 0) {
                break;
            }
            received.append(std::data(buf), static_cast<size_t>(n));
        }
    }

    // A peer of `tor`, and the socket that the test talks to it through.
    [[nodiscard]] std::pair<std::shared_ptr<tr_peerMsgs>, tr_socket_t> makePeer(
        tr_torrent& tor,
        std::string_view const peer_address = "127.0.0.1"sv)
    {
        auto io = makeIo(peer_address);
        auto msgs = blockingRunInSessionThread([&tor, &io, peer_address] {
            auto info = std::make_shared<tr_peer_info>(
                *tr_address::from_string(peer_address),
                uint8_t{},
                TR_PEER_FROM_INCOMING,
                [] { return tr_port{}; });
            auto peer = tr_peerMsgs::create(tor, std::move(info), io, tr_peer_id_t{}, [](auto...) {}, nullptr);
            // outside the bandwidth tree, nothing else enables reading
            io->set_enabled(tr_direction::Down, true);
            return peer;
        });
        return { std::move(msgs), peer_sockets_.back() };
    }

    [[nodiscard]] tr_torrent* startTorrent(tr_torrent* const tor)
    {
        if (tor != nullptr) {
            tr_torrentStart(tor);
            EXPECT_TRUE(waitForInSessionThread([tor] { return tor->is_running(); }, 2000));
        }
        return tor;
    }

    // Like makePeer(), for a peer that supports ut_holepunch.
    [[nodiscard]] std::pair<std::shared_ptr<tr_peerMsgs>, tr_socket_t> makeHolepunchPeer(
        tr_torrent& tor,
        std::string_view const peer_address = "127.0.0.1"sv)
    {
        auto peer = makePeer(tor, peer_address);
        sendAll(peer.second, makeLtepMessage(0U, fmt::format("d1:md12:ut_holepunchi{}eee", PeerUtHolepunchId)));

        // our own handshake goes out once the peer's has been read
        auto received = std::string{};
        EXPECT_TRUE(waitForReceived(peer.second, received, "12:ut_holepunch"sv));
        return peer;
    }

    // Sends `wire` from the peer at `sock`, and waits until we have read it.
    [[nodiscard]] bool sendAndWaitForRead(tr_socket_t const sock, std::string const& wire)
    {
        sendAll(sock, wire + makeReadMarker());
        auto received = std::string{};
        return waitForReceived(sock, received, readMarkerReply());
    }

    // How many of `addresses` `tor` started a hole punch to.
    [[nodiscard]] size_t countPunched(tr_torrent const* const tor, std::vector<tr_socket_address> const& addresses)
    {
        return blockingRunInSessionThread([tor, &addresses] {
            return static_cast<size_t>(std::ranges::count_if(addresses, [tor](auto const& address) {
                auto const info = tr::detail::tr_peerMgrKnownPeer(tor, address);
                return info && info->from_first() == TR_PEER_FROM_HOLEPUNCH && info->connection_attempt_time() != 0;
            }));
        });
    }

    [[nodiscard]] bool wasPunched(tr_torrent const* const tor, tr_socket_address const& address)
    {
        return countPunched(tor, { address }) == 1U;
    }

    // Whether `tor` knows of a peer at `address`, as it does before it dials one.
    [[nodiscard]] bool isKnown(tr_torrent const* const tor, tr_socket_address const& address)
    {
        return blockingRunInSessionThread([tor, &address] { return tr::detail::tr_peerMgrKnownPeer(tor, address) != nullptr; });
    }

    // Appends what the peer at `sock` receives to `received` until it holds `bytes`.
    [[nodiscard]] bool waitForReceived(tr_socket_t const sock, std::string& received, std::string_view const bytes)
    {
        return waitForInSessionThread(
            [&] {
                receive(sock, received);
                return received.contains(bytes);
            },
            5000);
    }

    // Calls `pulse` in the session thread until the peer at `sock` is asked for metadata piece 0.
    [[nodiscard]] bool waitForMetadataRequest(tr_socket_t const sock, std::function<void()> const& pulse)
    {
        auto received = std::string{};
        return waitForInSessionThread(
            [&] {
                pulse();
                receive(sock, received);
                return received.contains(MetadataRequest0);
            },
            5000);
    }

    // Each peer needs its own port, or the peer manager treats it as already connected.
    void connectPeer(tr_torrent* const tor, bool const remote_is_seed, uint16_t const port = 48000U)
    {
        if (!blockingRunInSessionThread([tor] { return tor->is_running(); })) {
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

        auto pieces = tr_bitfield{ tor->piece_count() };
        if (remote_is_seed) {
            pieces.set_has_all();
        }
        auto const raw = pieces.raw();
        wire = makeMessage(5U, { reinterpret_cast<char const*>(std::data(raw)), std::size(raw) }); // Bitfield
        if (!remote_is_seed) {
            wire += makeMessage(2U, {}); // Interested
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

// A peer that sends Piece messages to a client missing piece 0, which is all zeroes.
class PeerMsgsPieceTest : public PeerMsgsTest
{
protected:
    using DH = tr_message_stream_encryption::DH;

    void TearDown() override
    {
        blockingRunInSessionThread([this] {
            msgs_.reset();
            io_.reset();
        });
        PeerMsgsTest::TearDown();
    }

    void expectCancelledBlockMidReadIsDropped(bool encrypted);

    void connect(bool const encrypted)
    {
        tor_ = zeroTorrentInit(ZeroTorrentState::Partial);
        ASSERT_NE(nullptr, tor_);
        ASSERT_FALSE(tor_->has_piece(0U));
        tr_torrentStart(tor_);
        // The torrent drops any block that arrives before the start has found its files.
        ASSERT_TRUE(waitForInSessionThread(
            [this] { return tor_->is_running() && !session_->local_data.admin_op_pending(tor_->id()); },
            5000));

        io_ = makeIo();
        ASSERT_TRUE(io_);

        if (encrypted) {
            auto client_dh = DH{ DH::randomPrivateKey() };
            auto peer_dh = DH{ DH::randomPrivateKey() };
            client_dh.setPeerPublicKey(peer_dh.publicKey());
            peer_dh.setPeerPublicKey(client_dh.publicKey());
            filter_.encrypt_init(false, peer_dh, tor_->info_hash());
            blockingRunInSessionThread([this, &client_dh] { io_->decrypt_init(true, client_dh, tor_->info_hash()); });
        }

        msgs_ = blockingRunInSessionThread([this] {
            auto info = std::make_shared<tr_peer_info>(
                *tr_address::from_string("127.0.0.1"),
                uint8_t{},
                TR_PEER_FROM_INCOMING,
                [] { return tr_port{}; });
            auto msgs = tr_peerMsgs::create(*tor_, std::move(info), io_, tr_peer_id_t{}, [](auto...) {}, nullptr);
            io_->update_read_enabled(); // as a bandwidth pulse would, had makeIo()'s I/O one
            return msgs;
        });
        ASSERT_TRUE(msgs_);
    }

    // A Piece message with `len` zero bytes of `piece` from `offset`.
    [[nodiscard]] static std::string pieceMessage(uint32_t const piece, uint32_t const offset, uint32_t const len)
    {
        auto msg = std::string{};
        auto const add_uint32 = [&msg](uint32_t const val) {
            for (auto const shift : { 24U, 16U, 8U, 0U }) {
                msg.push_back(static_cast<char>(val >> shift));
            }
        };
        add_uint32(1U + 4U + 4U + len);
        msg.push_back('\7'); // Piece
        add_uint32(piece);
        add_uint32(offset);
        msg.append(len, '\0');
        return msg;
    }

    // Piece messages for every block of piece 0, each in one message.
    [[nodiscard]] std::string piece0() const
    {
        auto wire = std::string{};
        auto const [begin, end] = tor_->block_span_for_piece(0U);
        for (auto block = begin; block < end; ++block) {
            auto const loc = tor_->block_loc(block);
            wire += pieceMessage(loc.piece, loc.piece_offset, tor_->block_size(block));
        }
        return wire;
    }

    // Sends `wire` in `chunk_size` pieces, giving the client time to read each one.
    void send(std::string wire, size_t const chunk_size = SIZE_MAX)
    {
        filter_.encrypt(std::data(wire), std::size(wire), std::data(wire));
        for (size_t pos = 0U; pos < std::size(wire);) {
            auto const n = std::min(chunk_size, std::size(wire) - pos);
            ASSERT_NO_FATAL_FAILURE(sendAll(peer_sockets_.back(), std::string_view{ std::data(wire) + pos, n }));
            pos += n;
            if (chunk_size != SIZE_MAX) {
                std::this_thread::sleep_for(1ms);
            }
        }
    }

    [[nodiscard]] bool waitForPiece0()
    {
        return waitForInSessionThread([this] { return tor_->has_piece(0U); }, 5000);
    }

    // Waits until the client has read from the socket.
    [[nodiscard]] bool waitForClientRead()
    {
        return waitForInSessionThread(
            [this] { return !io_->bandwidth().get_raw_speed(tr_time_msec(), tr_direction::Down).is_zero(); },
            5000);
    }

    // Small enough to split a message's block data across reads.
    static auto constexpr SmallChunk = size_t{ 4093U };

    tr_torrent* tor_ = nullptr;
    std::shared_ptr<tr_peerIo> io_;
    std::shared_ptr<tr_peerMsgs> msgs_;
    tr_message_stream_encryption::Filter filter_;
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

TEST_F(PeerMsgsTest, handshakeAddressKeysNeedPeerExchange)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_sessionSetPexEnabled(session_, false);
    connectPeer(tor, false);
    ASSERT_FALSE(HasFatalFailure());

    // an LTEP handshake with the peer's listening port and another address for it
    auto dict = "d4:ipv44:"s;
    dict.append("\xc0\x00\x02\x01", 4U); // 192.0.2.1
    dict.append("1:pi6881ee");
    auto wire = std::string{};
    auto const length = static_cast<uint32_t>(std::size(dict) + 2U);
    for (auto const shift : { 24U, 16U, 8U, 0U }) {
        wire.push_back(static_cast<char>(length >> shift));
    }
    wire.push_back('\x14'); // Ltep
    wire.push_back('\0'); // handshake
    wire.append(dict);
    auto const peer_socket = peer_sockets_.back();
    auto const known_from_handshakes = [tor] {
        return tr_torrentStat(tor).known_peers_from[TR_PEER_FROM_LTEP];
    };

    // our own handshake goes out once the peer's has been read
    sendAll(peer_socket, wire);
    auto received = std::string{};
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return received.contains("4:reqq");
        },
        2000));
    EXPECT_EQ(0U, known_from_handshakes());

    // with peer exchange on, the same handshake adds the address
    tr_sessionSetPexEnabled(session_, true);
    sendAll(peer_socket, wire);
    EXPECT_TRUE(waitForInSessionThread([&known_from_handshakes] { return known_from_handshakes() == 1U; }, 2000));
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

TEST_F(PeerMsgsTest, firstHandshakeWithoutUploadOnlyClearsAnOlderHint)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);
    blockingRunInSessionThread([&] { msgs->peer_info->hint_upload_only(); });

    // our handshake reply shows that the peer's was read
    sendAll(sock, makeLtepMessage(0U, "d1:v4:TESTe"sv));
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(sock, received, "11:upload_only"sv));
    EXPECT_FALSE(blockingRunInSessionThread([&] { return msgs->peer_info->is_upload_only(); }));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, laterHandshakeWithoutUploadOnlyKeepsIt)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);

    sendAll(sock, makeLtepMessage(0U, "d11:upload_onlyi1ee"sv));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->peer_info->is_upload_only(); }, 5000));

    // the new client name shows that the second handshake was read
    sendAll(sock, makeLtepMessage(0U, "d1:v4:TESTe"sv));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->user_agent() == "TEST"sv; }, 5000));
    EXPECT_TRUE(blockingRunInSessionThread([&] { return msgs->peer_info->is_upload_only(); }));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, uploadOnlyMessageUpdatesThePeer)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);
    auto const is_upload_only = [&] {
        return msgs->peer_info->is_upload_only();
    };

    // upload_only is off, then on
    sendAll(sock, makeLtepMessage(0U, "de"sv) + makeLtepMessage(UploadOnlyId, "\1"sv));
    EXPECT_TRUE(waitForInSessionThread(is_upload_only, 5000));

    // Payloads of the wrong size are ignored.
    // The new client name shows that they were read.
    sendAll(
        sock,
        makeLtepMessage(UploadOnlyId, ""sv) + makeLtepMessage(UploadOnlyId, "\0\0"sv) + makeLtepMessage(0U, "d1:v4:TESTe"sv));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->user_agent() == "TEST"sv; }, 5000));
    EXPECT_TRUE(blockingRunInSessionThread(is_upload_only));

    sendAll(sock, makeLtepMessage(UploadOnlyId, "\0"sv));
    EXPECT_TRUE(waitForInSessionThread([&] { return !is_upload_only(); }, 5000));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, magnetIsNotUploadOnly)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);

    sendAll(sock, makeLtepMessage(0U, "d1:v4:TESTe"sv));
    auto received = std::string{};
    EXPECT_TRUE(waitForReceived(sock, received, "11:upload_onlyi0e"sv));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, wrongMetadataSizeDoesNotBlockRightSize)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto const info_dict = tr_base64_decode(ZeroTorrentInfoDictBase64);
    auto const size = std::size(info_dict);

    // the first peer announces one byte too many and never answers
    auto [wrong, wrong_sock] = makePeer(*tor);
    sendAll(wrong_sock, makeLtepHandshake(size + 1U));
    ASSERT_TRUE(waitForMetadataRequest(wrong_sock, [&] { wrong->pulse(); }));

    auto [right, right_sock] = makePeer(*tor);
    sendAll(right_sock, makeLtepHandshake(size));
    ASSERT_TRUE(waitForMetadataRequest(right_sock, [&] { right->pulse(); }));
    sendAll(right_sock, makeMetadataData(size, 0, info_dict));
    EXPECT_TRUE(waitForInSessionThread([tor] { return tor->has_metainfo(); }, 5000));

    blockingRunInSessionThread([&] {
        wrong.reset();
        right.reset();
    });
}

TEST_F(PeerMsgsTest, unrequestedMetadataPieceIsIgnored)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    static auto constexpr LastPieceSize = size_t{ 100U };
    static auto constexpr Size = MetadataPieceSize + LastPieceSize;
    auto const piece_0 = std::string(MetadataPieceSize, 'a');
    auto const piece_1 = std::string(LastPieceSize, 'b');

    auto [msgs, sock] = makePeer(*tor);
    sendAll(sock, makeLtepHandshake(Size));

    // Our handshake reply shows that the peer's was read.
    // Then one pulse asks for piece 0 only.
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(sock, received, "11:ut_metadata"sv));
    blockingRunInSessionThread([&] { msgs->pulse(); });
    ASSERT_TRUE(waitForReceived(sock, received, MetadataRequest0));

    // Piece 1, which wasn't asked for.
    // Our reply to the request after it shows that it was read.
    sendAll(sock, makeMetadataData(Size, 1, piece_1) + makeLtepMessage(UtMetadataId, MetadataRequest0));
    ASSERT_TRUE(waitForReceived(sock, received, MetadataReject0));
    EXPECT_EQ(0U, blockingRunInSessionThread([tor] { return tor->get_metadata_percent().have(); }));

    // piece 0, which was
    sendAll(sock, makeMetadataData(Size, 0, piece_0));
    EXPECT_TRUE(
        waitForInSessionThread([tor] { return tor->get_metadata_percent().have() == uint64_t{ MetadataPieceSize }; }, 5000));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, eachMetadataReplyAnswersOneRequest)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    static auto constexpr Size = MetadataPieceSize + size_t{ 100U };

    auto [msgs, sock] = makePeer(*tor);
    sendAll(sock, makeLtepHandshake(Size));
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(sock, received, "11:ut_metadata"sv));

    // pulses in the session thread once a requested piece may be asked for again
    auto const pulse_later = [&msgs] {
        auto const now = tr_time();
        tr_timeUpdate(now + 4);
        msgs->pulse();
        tr_timeUpdate(now);
    };

    // Pieces 0 and 1 are asked for, then nothing more while both are unanswered.
    // Our reply to a request shows that what the pulses sent has arrived.
    blockingRunInSessionThread([&] {
        msgs->pulse();
        msgs->pulse();
        pulse_later();
    });
    sendAll(sock, makeLtepMessage(UtMetadataId, MetadataRequest0));
    ASSERT_TRUE(waitForReceived(sock, received, MetadataReject0));
    EXPECT_TRUE(received.contains(MetadataRequest0));
    EXPECT_TRUE(received.contains(MetadataRequest1));
    EXPECT_EQ(received.find(MetadataRequest0), received.rfind(MetadataRequest0)) << "a third request was sent";

    // rejecting piece 1 frees a request, which asks for piece 0 again
    sendAll(sock, makeLtepMessage(UtMetadataId, MetadataReject1));
    ASSERT_TRUE(waitForMetadataRequest(sock, pulse_later));

    // rejecting one request for piece 0 leaves the other, which the piece answers
    auto const piece_0 = std::string(MetadataPieceSize, 'a');
    sendAll(sock, makeLtepMessage(UtMetadataId, MetadataReject0) + makeMetadataData(Size, 0, piece_0));
    EXPECT_TRUE(
        waitForInSessionThread([tor] { return tor->get_metadata_percent().have() == uint64_t{ MetadataPieceSize }; }, 5000));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

namespace
{
// A peer outside the swarm: the swarm doesn't count it as a requester, so a
// test can ask tr_peerMgrGetNextRequests() what a peer delivering at a given
// speed would be offered without changing what the swarm's peers hold.
class FakePeer final : public tr_peer
{
public:
    // whether can_cancel_requests(), as for a BitTorrent peer, or not, as for a webseed
    enum class Cancel : uint8_t { Possible, Impossible };

    FakePeer(tr_torrent const& tor, uint64_t const speed_byps, Cancel const cancel = Cancel::Possible)
        : tr_peer{ tor }
        , has_{ tor.piece_count() }
        , speed_{ speed_byps, Speed::Units::Byps }
        , cancel_{ cancel }
    {
        has_.set_has_all();
    }

    [[nodiscard]] Speed get_piece_speed(uint64_t /*now*/, tr_direction const direction) const override
    {
        return direction == tr_direction::PeerToClient ? speed_ : Speed{};
    }

    [[nodiscard]] std::string display_name() const override
    {
        return "fake";
    }

    [[nodiscard]] tr_bitfield const& has() const noexcept override
    {
        return has_;
    }

    [[nodiscard]] size_t active_req_count(tr_direction /*direction*/) const noexcept override
    {
        return {};
    }

    void request_blocks(tr_block_span_t const* /*block_spans*/, size_t /*n_spans*/) override
    {
    }

    void request_more_blocks() override
    {
    }

    void ban() override
    {
    }

    [[nodiscard]] bool can_cancel_requests() const noexcept override
    {
        return cancel_ == Cancel::Possible;
    }

private:
    tr_bitfield has_;
    Speed speed_;
    Cancel cancel_;
};

// Endgame through the peer manager: a torrent missing only piece 0, whose two
// blocks the swarm's seeds request as soon as they unchoke the client.
class PeerMgrEndgameTest : public PeerMsgsTest
{
protected:
    static auto constexpr FastSpeed = uint64_t{ 1024U } * 1024U;
    static auto constexpr PortA = uint16_t{ 48000U };
    static auto constexpr PortB = uint16_t{ 48001U };

    // the torrent, missing only piece 0
    [[nodiscard]] tr_torrent* partialTorrent()
    {
        auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
        EXPECT_NE(nullptr, tor);
        if (tor != nullptr) {
            EXPECT_EQ(2U, tor->block_span_for_piece(0U).end - tor->block_span_for_piece(0U).begin);
            EXPECT_EQ(tor->piece_size(0U), tor->left_until_done());
        }
        return tor;
    }

    // Connects a seed on `port` and has it unchoke the client, which then requests from it.
    // Returns the test's end of the seed's socket.
    tr_socket_t connectUnchokingSeed(tr_torrent* const tor, uint16_t const port)
    {
        connectPeer(tor, true, port);
        auto const sock = peer_sockets_.back();
        EXPECT_TRUE(waitForInSessionThread(
            [tor, port] {
                auto const stats = tr_peerMgrPeerStats(tor);
                return std::ranges::any_of(stats, [port](auto const& st) {
                    return st.port == port && st.client_is_interested;
                });
            },
            2000));
        sendAll(sock, makeMessage(1U, {})); // Unchoke
        return sock;
    }

    // Requests the client has in flight to the swarm peer on `port`.
    [[nodiscard]] static size_t requestsTo(tr_torrent const* const tor, uint16_t const port)
    {
        auto const stats = tr_peerMgrPeerStats(tor);
        auto const iter = std::ranges::find_if(stats, [port](auto const& st) { return st.port == port; });
        return iter != std::end(stats) ? iter->active_reqs_to_peer : size_t{};
    }

    // How many blocks tr_peerMgrGetNextRequests() offers a FakePeer.
    [[nodiscard]] size_t countOffered(tr_torrent* const tor, uint64_t const speed_byps, FakePeer::Cancel const cancel)
    {
        return blockingRunInSessionThread([tor, speed_byps, cancel] {
            auto const peer = FakePeer{ *tor, speed_byps, cancel };
            auto n_blocks = size_t{};
            for (auto const& [begin, end] : tr_peerMgrGetNextRequests(tor, &peer, 8U)) {
                n_blocks += end - begin;
            }
            return n_blocks;
        });
    }

    [[nodiscard]] bool requesterCountsMatch(tr_torrent const* const tor)
    {
        return blockingRunInSessionThread([tor] { return tr::detail::tr_peerMgrRequesterCountsMatch(tor); });
    }

    [[nodiscard]] bool waitForPeerCount(tr_torrent const* const tor, size_t const n_peers)
    {
        return waitForInSessionThread([tor, n_peers] { return std::size(tr_peerMgrPeerStats(tor)) == n_peers; }, 5000);
    }

    [[nodiscard]] bool waitForRequestsTo(tr_torrent const* const tor, uint16_t const port, size_t const n_requests)
    {
        return waitForInSessionThread([tor, port, n_requests] { return requestsTo(tor, port) == n_requests; }, 2000);
    }
};
} // namespace

TEST_F(PeerMgrEndgameTest, fastPeerDisplacesSlowestRequester)
{
    auto* const tor = partialTorrent();
    ASSERT_NE(nullptr, tor);

    // A requests both missing blocks; that is endgame, so B takes one of
    // them as a duplicate, its cap at a speed of 0
    connectUnchokingSeed(tor, PortA);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 2U));
    connectUnchokingSeed(tor, PortB);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortB, 1U));

    // A fast peer takes the block with one requester as a duplicate, and the
    // one at the two-requester cap by displacing a slower requester (A and B
    // both deliver nothing), whose request is cancelled.
    auto const [n_offered, n_in_flight] = blockingRunInSessionThread([tor] {
        auto const fast = FakePeer{ *tor, FastSpeed };
        auto const spans = tr_peerMgrGetNextRequests(tor, &fast, 8U);
        auto n_blocks = size_t{};
        for (auto const& [begin, end] : spans) {
            n_blocks += end - begin;
        }
        return std::pair{ n_blocks, requestsTo(tor, PortA) + requestsTo(tor, PortB) };
    });
    EXPECT_EQ(2U, n_offered);
    EXPECT_EQ(2U, n_in_flight);
}

TEST_F(PeerMgrEndgameTest, requesterCountsFollowPeersInAndOut)
{
    auto* const tor = partialTorrent();
    ASSERT_NE(nullptr, tor);

    connectUnchokingSeed(tor, PortA);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 2U));
    auto const sock_b = connectUnchokingSeed(tor, PortB);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortB, 1U));
    EXPECT_TRUE(requesterCountsMatch(tor));

    // B hangs up, so the swarm removes it with its duplicate request
    shutdown(sock_b, TR_IF_WIN32(SD_BOTH, SHUT_RDWR));
    ASSERT_TRUE(waitForPeerCount(tor, 1U));
    EXPECT_TRUE(requesterCountsMatch(tor));

    // stopping the torrent removes every peer
    blockingRunInSessionThread([tor] { tr_torrentStop(tor); });
    ASSERT_TRUE(waitForPeerCount(tor, 0U));
    EXPECT_TRUE(requesterCountsMatch(tor));
}

TEST_F(PeerMgrEndgameTest, onlyPeersThatCanCancelGetDuplicates)
{
    auto* const tor = partialTorrent();
    ASSERT_NE(nullptr, tor);

    // A requests both missing blocks, so only duplicates are left
    connectUnchokingSeed(tor, PortA);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 2U));

    // a webseed's losing copy could not be cancelled
    EXPECT_EQ(0U, countOffered(tor, FastSpeed, FakePeer::Cancel::Impossible));
    EXPECT_EQ(0U, countOffered(tor, 0U, FakePeer::Cancel::Impossible));

    // a BitTorrent peer gets what it delivers in about a second, at least one
    EXPECT_EQ(1U, countOffered(tor, 0U, FakePeer::Cancel::Possible));
    EXPECT_EQ(2U, countOffered(tor, FastSpeed, FakePeer::Cancel::Possible));
}

TEST_F(PeerMgrEndgameTest, blocksPendingWriteCountAsCoveredForEndgame)
{
    static auto constexpr Paused = true;
    static auto constexpr Unpaused = false;

    auto* const tor = partialTorrent();
    ASSERT_NE(nullptr, tor);

    auto const sock = connectUnchokingSeed(tor, PortA);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 2U));

    // disk writes queue up instead of finishing
    blockingRunInSessionThread([this] { tr::detail::set_workers_paused(session_->local_data, Paused); });

    // A delivers block 0, which waits to be written
    auto piece = std::string(8U, '\0'); // piece index 0, offset 0
    piece.append(TrBlockSize, '\0');
    sendAll(sock, makeMessage(7U, piece)); // Piece
    EXPECT_TRUE(waitForRequestsTo(tor, PortA, 1U));
    EXPECT_EQ(TrBlockSize, session_->local_data.enqueued_write_bytes());

    // Only block 1 is requested, half of what is left, but block 0 is
    // pending: that's endgame, so another peer may duplicate block 1.
    EXPECT_EQ(1U, countOffered(tor, 0U, FakePeer::Cancel::Possible));

    blockingRunInSessionThread([this] { tr::detail::set_workers_paused(session_->local_data, Unpaused); });
}

TEST_F(PeerMgrEndgameTest, messageBehindLateBlockCopyIsRead)
{
    auto* const tor = partialTorrent();
    ASSERT_NE(nullptr, tor);

    auto const sock = connectUnchokingSeed(tor, PortA);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 2U));

    // A delivers block 0
    auto payload = std::string(8U, '\0'); // piece index 0, offset 0
    payload.append(TrBlockSize, '\0');
    auto const piece = makeMessage(7U, payload); // Piece
    sendAll(sock, piece);
    ASSERT_TRUE(waitForRequestsTo(tor, PortA, 1U));

    // A late second copy of block 0, as when a cancel crosses the block on
    // the wire, then nothing more but a Choke. Its last byte arrives in the
    // same read as the Choke, which must still be read: A sends nothing
    // else that would get the client to read on.
    auto const view = std::string_view{ piece };
    sendAll(sock, view.substr(0U, std::size(view) - 1U));
    sendAll(sock, std::string{ view.back() } + makeMessage(0U, {})); // Choke

    // Without fast extensions, the Choke drops A's request for block 1
    EXPECT_TRUE(waitForRequestsTo(tor, PortA, 0U));
}

TEST_F(PeerMsgsPieceTest, wholeBlocksInOneRead)
{
    ASSERT_NO_FATAL_FAILURE(connect(false));
    ASSERT_NO_FATAL_FAILURE(send(piece0()));
    EXPECT_TRUE(waitForPiece0());
}

TEST_F(PeerMsgsPieceTest, wholeBlocksInSmallReads)
{
    ASSERT_NO_FATAL_FAILURE(connect(false));
    ASSERT_NO_FATAL_FAILURE(send(piece0(), SmallChunk));
    EXPECT_TRUE(waitForPiece0());
}

TEST_F(PeerMsgsPieceTest, encryptedWholeBlocksInOneRead)
{
    ASSERT_NO_FATAL_FAILURE(connect(true));
    ASSERT_NO_FATAL_FAILURE(send(piece0()));
    EXPECT_TRUE(waitForPiece0());
}

TEST_F(PeerMsgsPieceTest, encryptedWholeBlocksInSmallReads)
{
    ASSERT_NO_FATAL_FAILURE(connect(true));
    ASSERT_NO_FATAL_FAILURE(send(piece0(), SmallChunk));
    EXPECT_TRUE(waitForPiece0());
}

// The first block comes in two messages, one per half.
TEST_F(PeerMsgsPieceTest, blockSplitAcrossTwoMessages)
{
    ASSERT_NO_FATAL_FAILURE(connect(true));

    auto const [begin, end] = tor_->block_span_for_piece(0U);
    auto const block_size = tor_->block_size(begin);
    auto const half = block_size / 2U;
    auto wire = pieceMessage(0U, 0U, half) + pieceMessage(0U, half, block_size - half);
    for (auto block = begin + 1U; block < end; ++block) {
        auto const loc = tor_->block_loc(block);
        wire += pieceMessage(loc.piece, loc.piece_offset, tor_->block_size(block));
    }

    ASSERT_NO_FATAL_FAILURE(send(wire, SmallChunk));
    EXPECT_TRUE(waitForPiece0());
}

// Both messages arrive in one read, so no later read makes up for a missed one.
TEST_F(PeerMsgsPieceTest, messageAfterPartialBlockIsReadAtOnce)
{
    ASSERT_NO_FATAL_FAILURE(connect(false));
    ASSERT_FALSE(blockingRunInSessionThread([this] { return msgs_->peer_is_interested(); }));

    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(0U, 0U, 1U) + makeMessage(2U, {}))); // Interested
    EXPECT_TRUE(waitForInSessionThread([this] { return msgs_->peer_is_interested(); }, 5000));
}

// The first read ends inside a Piece message's <index><begin> header.
TEST_F(PeerMsgsPieceTest, encryptedPieceHeaderSplitAcrossTwoReads)
{
    ASSERT_NO_FATAL_FAILURE(connect(true));

    // The length prefix, the id, and the first three bytes of <index>.
    auto const split = size_t{ 4U + 1U + 3U };
    auto const wire = piece0();
    ASSERT_NO_FATAL_FAILURE(send(wire.substr(0U, split)));
    ASSERT_TRUE(waitForClientRead());

    ASSERT_NO_FATAL_FAILURE(send(wire.substr(split)));
    EXPECT_TRUE(waitForPiece0());
}

// A rejected Piece message is still read to its end, so the next message is read whole.
// A rejection ends the read pass, so keep-alives make the client read on.
TEST_F(PeerMsgsPieceTest, rejectedBlocksKeepTheStreamInSync)
{
    ASSERT_NO_FATAL_FAILURE(connect(true));
    ASSERT_TRUE(tor_->has_piece(1U));

    // A whole block the client has already.
    auto const have = tor_->block_loc(tor_->block_span_for_piece(1U).begin);
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(have.piece, have.piece_offset, tor_->block_size(have.block))));

    // A block that runs past the end of its block.
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(0U, 1U, tor_->block_size(0U))));

    // The torrent's short last block, whole: the client has it.
    auto const last = tor_->block_count() - 1U;
    auto const last_loc = tor_->block_loc(last);
    ASSERT_GT(TrBlockSize, tor_->block_size(last));
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(last_loc.piece, last_loc.piece_offset, tor_->block_size(last))));

    // A full-size block where the short last block is.
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(last_loc.piece, last_loc.piece_offset, TrBlockSize)));

    // A whole block past the end of the torrent.
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(tor_->piece_count(), 0U, TrBlockSize)));

    ASSERT_NO_FATAL_FAILURE(send(piece0()));

    // Each keep-alive lets the client move past one rejection.
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline && !blockingRunInSessionThread([this] { return tor_->has_piece(0U); })) {
        ASSERT_NO_FATAL_FAILURE(send(std::string(4U, '\0')));
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(waitForPiece0());
}

// The client cancels a block's request while the block is half read.
// With the disk write budget spent, the rest of the block is read and dropped.
void PeerMsgsPieceTest::expectCancelledBlockMidReadIsDropped(bool const encrypted)
{
    ASSERT_NO_FATAL_FAILURE(connect(encrypted));

    // A 1 MiB budget is 64 blocks. Requests for all 65 blocks spend it, also after one cancel.
    auto config = tr_sessionGetSettings(session_);
    config.insert_or_assign(TR_KEY_disk_write_budget_mib, int64_t{ 1 });
    tr_sessionSet(session_, config);
    ASSERT_EQ(65U, tor_->block_count());
    blockingRunInSessionThread([this] { msgs_->set_active_requests({ .begin = 0U, .end = tor_->block_count() }); });

    auto const first = tor_->block_span_for_piece(0U).begin;
    auto const second = first + 1U;
    auto const first_msg = pieceMessage(0U, 0U, tor_->block_size(first));
    auto const half = std::size(first_msg) / 2U;
    ASSERT_NO_FATAL_FAILURE(send(first_msg.substr(0U, half)));
    // the half is read into the block buffer before the cancel
    ASSERT_TRUE(waitForClientRead());

    auto const spare = blockingRunInSessionThread([this, first] {
        msgs_->maybe_cancel_block_request(first);
        return session_->spare_request_blocks();
    });
    ASSERT_EQ(std::optional<size_t>{ 0U }, spare);

    auto const second_loc = tor_->block_loc(second);
    ASSERT_NO_FATAL_FAILURE(
        send(first_msg.substr(half) + pieceMessage(second_loc.piece, second_loc.piece_offset, tor_->block_size(second))));

    EXPECT_TRUE(waitForInSessionThread([this, second] { return tor_->has_block_or_pending(second); }, 5000));
    EXPECT_FALSE(blockingRunInSessionThread([this, first] { return tor_->has_block_or_pending(first); }));
}

TEST_F(PeerMsgsPieceTest, cancelledBlockMidReadIsDropped)
{
    expectCancelledBlockMidReadIsDropped(false);
}

TEST_F(PeerMsgsPieceTest, cancelledEncryptedBlockMidReadIsDropped)
{
    expectCancelledBlockMidReadIsDropped(true);
}

TEST_F(PeerMsgsTest, holepunchConnectsFromOnePeerAreBounded)
{
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makeHolepunchPeer(*tor);

    // a peer that streams connects for endpoints of its choosing gets only a few dialled
    auto const targets = makeEndpoints("198.51.100.1"sv, 500U);
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchConnects(targets)));
    auto const n_dials = countPunched(tor, targets);
    EXPECT_LT(0U, n_dials);
    EXPECT_GE(4U, n_dials);

    // a pulse later, the pace has room again, but this peer's allowance is spent
    std::this_thread::sleep_for(1200ms);
    auto const later = makeEndpoints("198.51.100.2"sv, 500U);
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchConnects(later)));
    EXPECT_EQ(0U, countPunched(tor, later));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, holepunchConnectsShareTheOutboundConnectionPace)
{
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);

    // all in one pulse: without the pulse that dials, nothing makes room for more
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });

    static auto constexpr NumPeers = size_t{ 8U };
    auto peers = std::vector<std::pair<std::shared_ptr<tr_peerMsgs>, tr_socket_t>>{};
    for (size_t i = 0U; i < NumPeers; ++i) {
        peers.emplace_back(makeHolepunchPeer(*tor));
    }

    // each peer stays within its own allowance, but together they ask for many dials at once
    static auto constexpr ConnectsPerPeer = size_t{ 4U };
    auto all_targets = std::vector<tr_socket_address>{};
    for (size_t i = 0U; i < NumPeers; ++i) {
        auto const targets = makeEndpoints(fmt::format("198.51.100.{}", i + 1U), ConnectsPerPeer);
        all_targets.insert(std::end(all_targets), std::begin(targets), std::end(targets));
        sendAll(peers[i].second, makeHolepunchConnects(targets) + makeReadMarker());
    }
    for (auto const& [msgs, sock] : peers) {
        auto received = std::string{};
        ASSERT_TRUE(waitForReceived(sock, received, readMarkerReply()));
    }

    // MaxConnectionsPerPulse / 3: 18 dials a second, a pulse every 500 ms
    EXPECT_EQ(3U, countPunched(tor, all_targets));

    blockingRunInSessionThread([&] { peers.clear(); });
}

TEST_F(PeerMsgsTest, holepunchConnectThatAnswersOurRendezvousIsDialledPastThePeersAllowance)
{
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [introducer, introducer_sock] = makeHolepunchPeer(*tor);
    auto [other, other_sock] = makeHolepunchPeer(*tor);

    // both peers use up their allowance of connects
    ASSERT_TRUE(sendAndWaitForRead(introducer_sock, makeHolepunchConnects(makeEndpoints("198.51.100.1"sv, 4U))));
    ASSERT_TRUE(sendAndWaitForRead(other_sock, makeHolepunchConnects(makeEndpoints("198.51.100.2"sv, 4U))));

    // a pulse later, only their allowances hold them back
    std::this_thread::sleep_for(1200ms);

    // we ask one of them to introduce us to a peer
    auto const target = *tr_socket_address::from_string("203.0.113.1:6881"sv);
    blockingRunInSessionThread([&introducer, &target] { introducer->send_ut_holepunch(bep55::MsgRendezvous, target); });
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(introducer_sock, received, makeHolepunchPayload(bep55::MsgRendezvous, target)));

    // only the peer that we asked can answer
    ASSERT_TRUE(sendAndWaitForRead(other_sock, makeHolepunchMessage(bep55::MsgConnect, target)));
    EXPECT_FALSE(wasPunched(tor, target));
    ASSERT_TRUE(sendAndWaitForRead(introducer_sock, makeHolepunchMessage(bep55::MsgConnect, target)));
    EXPECT_TRUE(wasPunched(tor, target));

    blockingRunInSessionThread([&] {
        introducer.reset();
        other.reset();
    });
}

TEST_F(PeerMsgsTest, unsolicitedHolepunchConnectStopsAtTheDialLimit)
{
    // a magnet is downloading, which the session's limit wouldn't hold back
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makeHolepunchPeer(*tor);

    // room for one more socket, which dial_limit() keeps for incoming peers
    blockingRunInSessionThread(
        [this] { tr_sessionSetPeerLimit(session_, static_cast<uint16_t>(tr_peer_socket::open_count() + 1U)); });
    auto const refused = *tr_socket_address::from_string("198.51.100.1:10000"sv);
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchMessage(bep55::MsgConnect, refused)));
    EXPECT_FALSE(wasPunched(tor, refused));

    // with room to dial
    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, 200U); });
    auto const dialled = *tr_socket_address::from_string("198.51.100.1:10001"sv);
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchMessage(bep55::MsgConnect, dialled)));
    EXPECT_TRUE(wasPunched(tor, dialled));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, unsolicitedHolepunchRetryStopsAtTheDialLimit)
{
    // a magnet is downloading, which the session's limit wouldn't hold back
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makeHolepunchPeer(*tor);

    auto const target = *tr_socket_address::from_string("198.51.100.1:6881"sv);
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchMessage(bep55::MsgConnect, target)));
    ASSERT_TRUE(wasPunched(tor, target));

    // the punch didn't connect, and the session now has room for one more socket,
    // which dial_limit() keeps for incoming peers
    blockingRunInSessionThread([this, tor, &target] {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, target);
        ASSERT_TRUE(info);
        info->destroy_handshake();
        EXPECT_TRUE(info->is_holepunch_attempt());
        tr_sessionSetPeerLimit(session_, static_cast<uint16_t>(tr_peer_socket::open_count() + 1U));
    });

    // the retry is refused, which ends the punch
    EXPECT_TRUE(waitForInSessionThread(
        [tor, &target] { return !tr::detail::tr_peerMgrKnownPeer(tor, target)->is_holepunch_attempt(); },
        5000));
    blockingRunInSessionThread([tor, &target] {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, target);
        EXPECT_FALSE(info->has_handshake());
        EXPECT_EQ(0U, info->fruitless_connection_count());
    });

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, holepunchConnectFromAPublicPeerToANonPublicAddressIsIgnored)
{
    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [public_peer, public_sock] = makeHolepunchPeer(*tor, "1.2.3.4"sv);

    // documentation and unique local addresses aren't public
    auto const non_public = *tr_socket_address::from_string("192.0.2.7:6881"sv);
    auto const unique_local = *tr_socket_address::from_string("[fd00::7]:6881"sv);
    ASSERT_TRUE(sendAndWaitForRead(
        public_sock,
        makeHolepunchMessage(bep55::MsgConnect, non_public) + makeHolepunchMessage(bep55::MsgConnect, unique_local)));
    EXPECT_FALSE(isKnown(tor, non_public));
    EXPECT_FALSE(isKnown(tor, unique_local));

    // a peer that isn't public can send us there
    auto [local_peer, local_sock] = makeHolepunchPeer(*tor);
    ASSERT_TRUE(sendAndWaitForRead(
        local_sock,
        makeHolepunchMessage(bep55::MsgConnect, non_public) + makeHolepunchMessage(bep55::MsgConnect, unique_local)));
    EXPECT_TRUE(wasPunched(tor, non_public));
    EXPECT_TRUE(isKnown(tor, unique_local)); // whether or not this host can dial IPv6

    blockingRunInSessionThread([&] {
        public_peer.reset();
        local_peer.reset();
    });
}

TEST_F(PeerMsgsTest, incomingPeerTakesTheSocketOfAnUnsolicitedHolepunch)
{
    auto* const tor = startTorrent(zeroTorrentInit(ZeroTorrentState::Complete));
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makeHolepunchPeer(*tor);

    auto const target = *tr_socket_address::from_string("198.51.100.1:6881"sv);
    auto const is_dialing = [tor, &target] {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, target);
        return info && info->has_handshake();
    };
    ASSERT_TRUE(sendAndWaitForRead(sock, makeHolepunchMessage(bep55::MsgConnect, target)));
    ASSERT_TRUE(blockingRunInSessionThread(is_dialing));

    // a session with no socket to spare
    blockingRunInSessionThread(
        [this] { tr_sessionSetPeerLimit(session_, static_cast<uint16_t>(tr_peer_socket::open_count())); });
    connectPeer(tor, false, 48001U);
    ASSERT_FALSE(HasFatalFailure());

    // the punch was given up on, rather than failing
    blockingRunInSessionThread([tor, &target] {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, target);
        ASSERT_TRUE(info);
        EXPECT_FALSE(info->has_handshake());
        EXPECT_FALSE(info->is_holepunch_attempt());
        EXPECT_EQ(0U, info->fruitless_connection_count());
    });

    blockingRunInSessionThread([&] { msgs.reset(); });
}
} // namespace tr::test
