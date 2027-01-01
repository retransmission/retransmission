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
#include <ranges>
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
#include <libtransmission/types.h>
#include <libtransmission/utils.h>
#include <libtransmission/values.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
// a number as peer messages hold it
[[nodiscard]] std::string makeUint32(uint32_t const value)
{
    auto bytes = std::string{};
    for (auto const shift : { 24U, 16U, 8U, 0U }) {
        bytes.push_back(static_cast<char>(value >> shift));
    }
    return bytes;
}

// a length-prefixed peer message
[[nodiscard]] std::string makeMessage(uint8_t const id, std::string_view const payload)
{
    auto message = makeUint32(static_cast<uint32_t>(std::size(payload) + 1U));
    message.push_back(static_cast<char>(id));
    message.append(payload);
    return message;
}

[[nodiscard]] std::string makeRequest(uint32_t const piece, uint32_t const offset, uint32_t const length)
{
    return makeMessage(6U, makeUint32(piece) + makeUint32(offset) + makeUint32(length));
}

// our ut_metadata id, which the test peers also announce as theirs
auto constexpr UtMetadataId = uint8_t{ 3U };

// our ut_pex id
auto constexpr UtPexId = uint8_t{ 1U };

// our upload_only id
auto constexpr UploadOnlyId = uint8_t{ 4U };

// our lt_donthave id
auto constexpr DontHaveId = uint8_t{ 5U };

[[nodiscard]] std::string makeLtepMessage(uint8_t const ltep_id, std::string_view const payload)
{
    auto body = std::string(1U, static_cast<char>(ltep_id));
    body.append(payload);
    return makeMessage(20U, body);
}

[[nodiscard]] std::string makeDontHave(tr_piece_index_t const piece)
{
    return makeLtepMessage(DontHaveId, makeUint32(piece));
}

[[nodiscard]] std::string makeLtepHandshake(size_t const metadata_size)
{
    return makeLtepMessage(0U, fmt::format("d1:md11:ut_metadatai{}ee13:metadata_sizei{}ee", UtMetadataId, metadata_size));
}

// an LTEP handshake from a peer that listens on the port of `addr`, and has the IPv4 address of `addr` too
[[nodiscard]] std::string makeAddressHandshake(tr_socket_address const& addr)
{
    auto compact = tr::StackBuffer<tr_address::CompactAddrBytes[TR_AF_INET]>{};
    addr.address().to_compact_buf(compact);
    return makeLtepMessage(
        0U,
        fmt::format("d4:ipv4{}:{}1:pi{}ee", std::size(compact), compact.to_string_view(), addr.port().host()));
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

// message ids
auto constexpr BtHave = uint8_t{ 4U };
auto constexpr BtPiece = uint8_t{ 7U };
auto constexpr BtHaveAll = uint8_t{ 14U };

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
    // The peer supports BEP 6. `lost_pieces` gets the piece of each GotDontHave event.
    [[nodiscard]] std::pair<std::shared_ptr<tr_peerMsgs>, tr_socket_t> makePeer(
        tr_torrent& tor,
        std::string_view const peer_address = "127.0.0.1"sv,
        std::vector<tr_piece_index_t>* const lost_pieces = nullptr)
    {
        static auto constexpr OnEvent = [](tr_peerMsgs*, tr_peer_event const& event, void* const vpieces) {
            if (vpieces != nullptr && event.type == tr_peer_event::Type::ClientGotDontHave) {
                static_cast<std::vector<tr_piece_index_t>*>(vpieces)->push_back(event.pieceIndex);
            }
        };

        auto io = makeIo(peer_address);
        auto msgs = blockingRunInSessionThread([&tor, &io, peer_address, lost_pieces] {
            io->set_supports_fext(true);
            auto info = std::make_shared<tr_peer_info>(
                *tr_address::from_string(peer_address),
                uint8_t{},
                TR_PEER_FROM_INCOMING,
                [] { return tr_port{}; });
            auto peer = tr_peerMsgs::create(tor, std::move(info), io, tr_peer_id_t{}, OnEvent, lost_pieces);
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
            EXPECT_TRUE(waitForStart(tor));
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

    // Connects a peer that sends its handshake and then nothing.
    // Each peer needs its own port, or the peer manager treats it as already connected.
    void connectSilentPeer(tr_torrent* const tor, uint16_t const port = 48000U)
    {
        if (!blockingRunInSessionThread([tor] { return tor->is_running(); })) {
            tr_torrentStart(tor);
            ASSERT_TRUE(waitForStart(tor));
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
    }

    void connectPeer(tr_torrent* const tor, bool const remote_is_seed, uint16_t const port = 48000U)
    {
        connectSilentPeer(tor, port);
        ASSERT_FALSE(HasFatalFailure());
        auto const peer_socket = peer_sockets_.back();

        // Real peers send their bitfield a round trip after the handshake.
        std::this_thread::sleep_for(300ms);

        auto wire = makeBitfield(*tor, remote_is_seed);
        if (!remote_is_seed) {
            wire += Interested;
        }
        ASSERT_EQ(static_cast<int>(std::size(wire)), send(peer_socket, std::data(wire), std::size(wire), 0));
    }

    // Leaves nothing of the session's download limit, now and at each bandwidth pulse.
    void exhaustDownloadQuota()
    {
        using tr::Values::Speed;

        blockingRunInSessionThread([this] {
            session_->top_bandwidth_.set_limited(tr_direction::Down, true);
            // too little for one byte per pulse; at zero, we wouldn't ask for blocks at all
            session_->top_bandwidth_.set_desired_speed(tr_direction::Down, Speed{ 1U, Speed::Units::Byps });
        });
    }

    // Runs `func` in the session thread as if it were `offset` from now.
    template<typename Func>
    void runAt(std::chrono::seconds const offset, Func const& func)
    {
        blockingRunInSessionThread([offset, &func] {
            auto const now = tr_time();
            tr_timeUpdate(now + offset.count());
            func();
            tr_timeUpdate(now);
        });
    }

    // The Bitfield message of a peer that has all of the torrent, or none of it.
    [[nodiscard]] static std::string makeBitfield(tr_torrent const& tor, bool const has_all)
    {
        auto pieces = tr_bitfield{ tor.piece_count() };
        if (has_all) {
            pieces.set_has_all();
        }
        auto const raw = pieces.raw();
        return makeMessage(5U, { reinterpret_cast<char const*>(std::data(raw)), std::size(raw) });
    }

    [[nodiscard]] static auto countPeers(tr_torrent const* const tor, bool tr_peer_stat::* const field)
    {
        return std::ranges::count_if(tr_peerMgrPeerStats(tor), [field](auto const& peer) { return peer.*field; });
    }

    static constexpr auto Interested = "\0\0\0\1\2"sv;
    static constexpr auto NotInterested = "\0\0\0\1\3"sv;
    static constexpr auto Unchoke = "\0\0\0\1\1"sv;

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
    void connectSlotHolderAndWaitingPeer(tr_torrent* const tor)
    {
        connectSilentPeerAndWaitingPeer(tor);
        ASSERT_FALSE(HasFatalFailure());
        sendAll(peer_sockets_.front(), Interested);
        ASSERT_TRUE(waitForInterestedPeers(tor, 2));
    }

    // Rechokes while one of three interested peers has the only slot and downloads.
    void rechokeWhileSlotHolderDownloads(tr_torrent* const tor)
    {
        connectSlotHolderAndWaitingPeer(tor);
        ASSERT_FALSE(HasFatalFailure());
        connectSilentPeer(tor, WaitingPeerPort + 1U);
        ASSERT_FALSE(HasFatalFailure());
        sendAll(peer_sockets_.back(), Interested);
        ASSERT_TRUE(waitForInterestedPeers(tor, 3));
        EXPECT_EQ(2, countPeers(tor, &tr_peer_stat::peer_is_choked));

        for (auto block = 0U; block < 4U; ++block) {
            sendAll(peer_sockets_.front(), makeRequest(block / 2U, block % 2U * TrBlockSize, TrBlockSize));
        }
        auto received = std::string{};
        ASSERT_TRUE(waitForInSessionThread(
            [this, &received] {
                receive(peer_sockets_.front(), received);
                if (std::size(received) <= TrBlockSize) {
                    return false;
                }
                tr::detail::tr_peerMgrRechoke(peerManager());
                return true;
            },
            5000));
    }

    // Connects a peer that takes the only upload slot before it says that it's interested,
    // and another that is interested. Expects the second to get the slot once the first sends `answer`.
    void expectAnswerFreesSlot(tr_torrent* const tor, std::string_view const answer)
    {
        connectSilentPeerAndWaitingPeer(tor);
        ASSERT_FALSE(HasFatalFailure());
        sendAll(peer_sockets_.front(), answer);
        EXPECT_TRUE(waitForWaitingPeerUnchoke(tor));
    }

    // The silent peer holds the slot for only 3 seconds, so callers have to be done sooner.
    void connectSilentPeerAndWaitingPeer(tr_torrent* const tor)
    {
        connectSilentPeer(tor, SlotHolderPort);
        ASSERT_FALSE(HasFatalFailure());
        ASSERT_EQ(0, countPeers(tor, &tr_peer_stat::peer_is_choked));

        connectSilentPeer(tor, WaitingPeerPort);
        ASSERT_FALSE(HasFatalFailure());
        sendAll(peer_sockets_.back(), Interested);
        ASSERT_TRUE(waitForInterestedPeers(tor, 1));
        ASSERT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));
    }

    [[nodiscard]] bool waitForInterestedPeers(tr_torrent const* const tor, int const n_peers)
    {
        return waitForInSessionThread(
            [tor, n_peers] { return countPeers(tor, &tr_peer_stat::peer_is_interested) == n_peers; },
            2000);
    }

    // The default timeout is less than the 3 seconds that a silent peer may hold the slot,
    // and a fraction of the 10 seconds between periodic rechokes.
    [[nodiscard]] bool waitForWaitingPeerUnchoke(tr_torrent* const tor, std::chrono::milliseconds const timeout = 2s)
    {
        return waitForInSessionThread(
            [tor] {
                auto const peers = tr_peerMgrPeerStats(tor);
                return std::ranges::any_of(peers, [](auto const& peer) {
                    return peer.port == WaitingPeerPort && !peer.peer_is_choked;
                });
            },
            timeout.count());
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
        ASSERT_TRUE(waitForStart(tor_));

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

    // Connects a peer that unchokes us, and leaves it nothing of the session's download limit.
    void connectWithoutDownloadQuota()
    {
        ASSERT_NO_FATAL_FAILURE(connect(false));
        ASSERT_NO_FATAL_FAILURE(send(std::string{ Unchoke }));
        ASSERT_TRUE(waitForInSessionThread([this] { return !msgs_->client_is_choked(); }, 5000));

        exhaustDownloadQuota();
        blockingRunInSessionThread([this] {
            tor_->bandwidth().set_active(true); // as the peer manager would, had it made this peer
            io_->set_bandwidth(&tor_->bandwidth());
        });
    }

    void requestPiece0()
    {
        blockingRunInSessionThread([this] {
            msgs_->set_interested(true);
            auto const blocks = tor_->block_span_for_piece(0U);
            msgs_->request_blocks(&blocks, 1U);
        });
    }

    // Finishes the torrent by not wanting its files.
    void finishTorrent()
    {
        blockingRunInSessionThread([this] {
            tor_->set_files_wanted(std::array<tr_file_index_t, 3>{ 0U, 1U, 2U }, false);
            msgs_->set_interested(false);
        });
        ASSERT_TRUE(tor_->is_done());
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
    for (auto block = 0U; block < NBlocks; ++block) {
        wire += makeRequest(block / 2U, block % 2U * BlockSize, BlockSize); // two blocks per piece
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

// Another torrent can spend the whole download limit.
// A seed reads its peers' requests all the same.
TEST_F(PeerMsgsTest, requestsAreServedWithoutDownloadQuota)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectSilentPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    auto const sock = peer_sockets_.back();
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(sock, received, Unchoke));

    exhaustDownloadQuota();
    ASSERT_NO_FATAL_FAILURE(sendAll(sock, makeRequest(0U, 0U, TrBlockSize)));
    // <index>, <begin> and a block of zeroes
    EXPECT_TRUE(waitForReceived(sock, received, makeMessage(BtPiece, std::string(8U + TrBlockSize, '\0'))));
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
        runAt(idle, [&msgs, n] {
            for (int i = 0; i < n; ++i) {
                msgs->pulse();
            }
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

    // uploads are off when it connects, so it starts choked
    blockingRunInSessionThread([tor] {
        tr_torrentUseSpeedLimit(tor, tr_direction::Up, true);
        tr_torrentSetSpeedLimit_KBps(tor, tr_direction::Up, 0U);
    });
    connectSilentPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));

    blockingRunInSessionThread([tor] { tr_torrentUseSpeedLimit(tor, tr_direction::Up, false); });
    sendAll(peer_sockets_.back(), Interested);
    EXPECT_TRUE(waitForInSessionThread(
        [tor] {
            auto const peers = tr_peerMgrPeerStats(tor);
            return std::size(peers) == 1U && peers.front().peer_is_interested && !peers.front().peer_is_choked;
        },
        2000));
}

TEST_F(PeerMsgsTest, peerThatStopsRequestingHoldsNoUploadSlot)
{
    static auto constexpr BlockSize = 16384U;

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);
    auto const holds_slot_at = [this, &msgs](std::chrono::seconds const offset) {
        auto ret = false;
        runAt(offset, [&msgs, &ret] { ret = msgs->holds_upload_slot(); });
        return ret;
    };

    sendAll(sock, Interested);
    ASSERT_TRUE(waitForInSessionThread([&msgs] { return msgs->peer_is_interested(); }, 5000));
    runAt(-100s, [&msgs] { msgs->set_choke(false); });
    EXPECT_TRUE(holds_slot_at(-50s));
    EXPECT_FALSE(holds_slot_at(0s));
    auto received = std::string{};
    ASSERT_TRUE(waitForReceived(sock, received, Unchoke));

    // A request restarts the clock, which runs again once the peer has the block.
    received.clear();
    blockingRunInSessionThread([&msgs] { msgs->peer_info->on_wanted_nothing(); });
    sendAll(sock, makeRequest(0U, 0U, BlockSize));
    ASSERT_TRUE(waitForInSessionThread(
        [sock, &received] {
            receive(sock, received);
            return std::size(received) >= std::size(makeRequest(0U, 0U, 0U)) - sizeof(uint32_t) + BlockSize;
        },
        5000));
    EXPECT_TRUE(holds_slot_at(50s));
    EXPECT_FALSE(holds_slot_at(100s));

    // It also ends an earlier turning away.
    blockingRunInSessionThread([&msgs] {
        auto const info = msgs->peer_info;
        msgs.reset();
        EXPECT_FALSE(info->is_turned_away(tr_time()));
    });
}

TEST_F(PeerMsgsTest, seedClosesUnchokedPeerThatRequestsNothing)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);

    // The peer gets its time to request only once it's interested.
    runAt(-100s, [&msgs] { msgs->set_choke(false); });
    sendAll(sock, Interested);
    ASSERT_TRUE(waitForInSessionThread([&msgs] { return msgs->peer_is_interested(); }, 5000));
    auto const expect_open_at = [this, &msgs](std::chrono::seconds const offset) {
        runAt(offset, [&msgs] {
            msgs->pulse();
            EXPECT_FALSE(msgs->is_disconnecting());
        });
    };
    expect_open_at(50s);

    // The last piece of a new seed gives it more time.
    runAt(90s, [&msgs] { msgs->on_piece_completed(0U); });
    expect_open_at(140s);

    runAt(140s, [&msgs] {
        for (auto now = tr_time(); !msgs->is_disconnecting() && msgs->idle_secs(now) < 100; tr_timeUpdate(++now)) {
            msgs->pulse();
        }
        EXPECT_TRUE(msgs->is_disconnecting());
        EXPECT_LE(msgs->idle_secs(tr_time()), 61) << "the idle purge would have come first";
    });

    blockingRunInSessionThread([&msgs] {
        auto const info = msgs->peer_info;
        msgs.reset();
        EXPECT_TRUE(info->is_turned_away(tr_time()));
    });
}

TEST_F(PeerMsgsTest, seedTurnsAwayReturningPeerThatWantedNothing)
{
    static auto constexpr ListenPort = uint16_t{ 6881U };
    auto const listen_address = tr_socket_address{ *tr_address::from_string("127.0.0.1"), tr_port::from_host(ListenPort) };
    auto const ltep_handshake = makeLtepMessage(0U, fmt::format("d1:pi{}ee", ListenPort));

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectPeer(tor, false, 48000U);
    ASSERT_FALSE(HasFatalFailure());
    sendAll(peer_sockets_.back(), ltep_handshake);
    ASSERT_TRUE(waitForInSessionThread(
        [tor, &listen_address] {
            auto const info = tr::detail::tr_peerMgrKnownPeer(tor, listen_address);
            if (info) {
                info->on_wanted_nothing();
            }
            return static_cast<bool>(info);
        },
        2000));
    tr_net_close_socket(peer_sockets_.back());
    peer_sockets_.pop_back();
    ASSERT_TRUE(waitForInSessionThread([tor] { return std::empty(tr_peerMgrPeerStats(tor)); }, 5000));

    // It dials us again, so from another port.
    connectPeer(tor, false, 48001U);
    ASSERT_FALSE(HasFatalFailure());
    sendAll(peer_sockets_.back(), ltep_handshake);
    EXPECT_TRUE(waitForInSessionThread([tor] { return std::empty(tr_peerMgrPeerStats(tor)); }, 5000));
}

TEST_F(PeerMsgsTest, newPeerIsUnchokedAfterOurBitfield)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectSilentPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(0, countPeers(tor, &tr_peer_stat::peer_is_choked));

    auto const expected = makeBitfield(*tor, true) + std::string{ Unchoke };
    auto received = std::string{};
    EXPECT_TRUE(waitForReceived(peer_sockets_.back(), received, expected));
    EXPECT_TRUE(received.ends_with(expected));

    // some clients ignore an unchoke that comes before they're interested
    received.clear();
    sendAll(peer_sockets_.back(), Interested);
    EXPECT_TRUE(waitForReceived(peer_sockets_.back(), received, Unchoke));
    EXPECT_EQ(Unchoke, received);
}

TEST_F(PeerMsgsTest, newPeerStaysChokedWhileWeHaveNoPieces)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);
    connectSilentPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));
}

TEST_F(PeerMsgsTest, handshakeAddressKeysNeedPeerExchange)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    tr_sessionSetPexEnabled(session_, false);
    connectPeer(tor, false);
    ASSERT_FALSE(HasFatalFailure());

    auto const known_from_handshakes = [tor] {
        return tr_torrentStat(tor).known_peers_from[TR_PEER_FROM_LTEP];
    };

    // our own handshake goes out once the peer's has been read
    sendAll(peer_sockets_.back(), makeAddressHandshake(*tr_socket_address::from_string("192.0.2.1:6881"sv)));
    auto received = std::string{};
    EXPECT_TRUE(waitForInSessionThread(
        [this, &received] {
            receive(received);
            return received.contains("4:reqq");
        },
        2000));
    EXPECT_EQ(0U, known_from_handshakes());

    // with peer exchange on, a new peer's handshake adds the address
    tr_sessionSetPexEnabled(session_, true);
    connectPeer(tor, false, 48001U);
    ASSERT_FALSE(HasFatalFailure());
    sendAll(peer_sockets_.back(), makeAddressHandshake(*tr_socket_address::from_string("192.0.2.1:6882"sv)));
    EXPECT_TRUE(waitForInSessionThread([&known_from_handshakes] { return known_from_handshakes() == 1U; }, 2000));
}

TEST_F(PeerMsgsTest, repeatedHandshakeUpdatesThePortButAddsNoAddress)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectPeer(tor, false);
    ASSERT_FALSE(HasFatalFailure());
    auto const sock = peer_sockets_.back();

    auto const first = *tr_socket_address::from_string("192.0.2.1:6881"sv);
    sendAll(sock, makeAddressHandshake(first));
    ASSERT_TRUE(waitForInSessionThread([&] { return isKnown(tor, first); }, 5000));

    auto const second = *tr_socket_address::from_string("192.0.2.2:6882"sv);
    sendAll(sock, makeAddressHandshake(second));
    auto const new_port = *tr_socket_address::from_string("127.0.0.1:6882"sv);
    EXPECT_TRUE(waitForInSessionThread([&] { return isKnown(tor, new_port); }, 5000));
    EXPECT_FALSE(isKnown(tor, second));
}

TEST_F(PeerMsgsTest, repeatedHandshakeSendsNoExtraPeerExchange)
{
    static auto constexpr PexId = 7;
    static auto constexpr OtherPexId = 8;
    auto const make_handshake = [](int const pex_id, bool const upload_only) {
        return makeLtepMessage(
            0U,
            fmt::format("d1:md12:ut_holepunchi{}e6:ut_pexi{}ee11:upload_onlyi{:d}ee", PeerUtHolepunchId, pex_id, upload_only));
    };
    auto const marker_reply = makeLtepMessage(PeerUtHolepunchId, readMarkerReply());

    auto* const tor = startTorrent(zeroTorrentMagnetInit());
    ASSERT_NE(nullptr, tor);
    auto [msgs, sock] = makePeer(*tor);

    // the peer leaves PEX off at first
    ASSERT_TRUE(sendAndWaitForRead(sock, make_handshake(0, false)));

    // turning it on gets the peer its first PEX message
    auto received = std::string{};
    sendAll(sock, make_handshake(PexId, false) + makeReadMarker());
    ASSERT_TRUE(waitForReceived(sock, received, marker_reply));
    EXPECT_EQ(makeLtepMessage(PexId, "de"sv) + marker_reply, received);

    // the same again, then PEX off and on, then other settings
    received.clear();
    sendAll(
        sock,
        make_handshake(PexId, false) + make_handshake(0, false) + make_handshake(PexId, false) +
            make_handshake(OtherPexId, true) + makeReadMarker());
    ASSERT_TRUE(waitForReceived(sock, received, marker_reply));
    EXPECT_EQ(marker_reply, received);
    EXPECT_TRUE(blockingRunInSessionThread([&] { return msgs->peer_info->is_upload_only(); }));

    blockingRunInSessionThread([&] { msgs.reset(); });
}

TEST_F(PeerMsgsTest, peerThatSendsPeerExchangeTooOftenIsDisconnected)
{
    auto* const tor = zeroTorrentMagnetInit();
    ASSERT_NE(nullptr, tor);
    auto io = makeIo();
    ASSERT_TRUE(io);
    auto const sock = peer_sockets_.back();

    blockingRunInSessionThread([&] {
        auto info = std::make_shared<tr_peer_info>(*tr_address::from_string("127.0.0.1"), uint8_t{}, TR_PEER_FROM_INCOMING, [] {
            return tr_port{};
        });
        auto const msgs = tr_peerMsgs::create(*tor, std::move(info), io, tr_peer_id_t{}, [](auto...) {}, nullptr);

        auto const start = tr_time();
        auto const deadline = std::chrono::steady_clock::now() + 3s;
        auto const read_pex = [&](std::chrono::seconds const when, size_t const n_messages) {
            auto wire = std::string{};
            for (size_t i = 0U; i < n_messages; ++i) {
                wire += makeLtepMessage(UtPexId, "de"sv);
            }
            sendAll(sock, wire);

            tr_timeUpdate(start + when.count());
            auto n_left = std::size(wire);
            while (n_left > 0U && std::chrono::steady_clock::now() < deadline) {
                n_left -= io->flush(tr_direction::Down, n_left);
            }
            EXPECT_EQ(0U, n_left);
        };

        // one a minute
        for (auto when = 0s; when < 10min; when += 1min) {
            read_pex(when, 1U);
        }
        EXPECT_FALSE(msgs->is_disconnecting());

        // as many as a slow connection may deliver at once
        read_pex(20min, 6U);
        read_pex(21min, 6U);
        EXPECT_FALSE(msgs->is_disconnecting());

        // the clock goes back
        read_pex(0s, 6U);
        EXPECT_FALSE(msgs->is_disconnecting());

        read_pex(59s, 1U);
        EXPECT_TRUE(msgs->is_disconnecting());

        tr_timeUpdate(start);
        io.reset();
    });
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

TEST_F(PeerMsgsOneSlotTest, slotHolderThatRequestsNothingGivesUpTheSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Partial);
    ASSERT_NE(nullptr, tor);
    connectSlotHolderAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    connectPeer(tor, false, WaitingPeerPort + 1U);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_TRUE(waitForInterestedPeers(tor, 3));
    auto const rechoke = [this] {
        tr::detail::tr_peerMgrRechoke(peerManager());
    };

    // the slot holder, and an optimistic unchoke
    runAt(30s, rechoke);
    EXPECT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));

    // The last peer takes the slot that its holder made no use of.
    // The others stay unchoked, and stay: they may yet have pieces for us.
    runAt(100s, rechoke);
    EXPECT_EQ(0, countPeers(tor, &tr_peer_stat::peer_is_choked));
    EXPECT_EQ(3U, std::size(tr_peerMgrPeerStats(tor)));
}

TEST_F(PeerMsgsOneSlotTest, WaitingDownloaderIsUnchokedWhenSlotHolderLosesInterest)
{
    auto* tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);

    connectSlotHolderAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());

    sendAll(peer_sockets_.front(), NotInterested);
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

TEST_F(PeerMsgsOneSlotTest, burstOfNewPeersStaysWithinUploadSlots)
{
    static auto constexpr Peers = 5;

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    for (auto i = 0; i < Peers; ++i) {
        connectSilentPeer(tor, static_cast<uint16_t>(SlotHolderPort + i));
        ASSERT_FALSE(HasFatalFailure());
    }
    EXPECT_EQ(Peers - 1, countPeers(tor, &tr_peer_stat::peer_is_choked));

    // the choked peers ask first
    for (auto const sock : std::views::reverse(peer_sockets_)) {
        sendAll(sock, Interested);
    }
    ASSERT_TRUE(waitForInterestedPeers(tor, Peers));
    EXPECT_EQ(Peers - 1, countPeers(tor, &tr_peer_stat::peer_is_choked));
}

TEST_F(PeerMsgsOneSlotTest, silentPeerGivesUpItsSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectSilentPeerAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_TRUE(waitForWaitingPeerUnchoke(tor, 6s));
}

TEST_F(PeerMsgsOneSlotTest, rechokeCountsASilentPeersSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    connectSilentPeerAndWaitingPeer(tor);
    ASSERT_FALSE(HasFatalFailure());
    connectSilentPeer(tor, WaitingPeerPort + 1U);
    ASSERT_FALSE(HasFatalFailure());
    sendAll(peer_sockets_.back(), Interested);
    ASSERT_TRUE(waitForInterestedPeers(tor, 2));
    EXPECT_EQ(2, countPeers(tor, &tr_peer_stat::peer_is_choked));

    // the optimistic unchoke is on top of the one slot
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrRechoke(peerManager()); });
    EXPECT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));
}

TEST_F(PeerMsgsOneSlotTest, fastDownloaderEarnsAnotherSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    rechokeWhileSlotHolderDownloads(tor);
    ASSERT_FALSE(HasFatalFailure());

    // one waiting peer has the earned slot, the other the optimistic unchoke
    EXPECT_EQ(0, countPeers(tor, &tr_peer_stat::peer_is_choked));
}

TEST_F(PeerMsgsOneSlotTest, noSlotIsEarnedAtTheUploadLimit)
{
    // so low that one write uses up a 500 ms period, even into macOS's 8 KiB socketpair
    blockingRunInSessionThread([this] {
        tr_sessionSetSpeedLimit_KBps(session_, tr_direction::Up, 15U);
        tr_sessionLimitSpeed(session_, tr_direction::Up, true);
    });

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    rechokeWhileSlotHolderDownloads(tor);
    ASSERT_FALSE(HasFatalFailure());

    // only the optimistic unchoke
    EXPECT_EQ(1, countPeers(tor, &tr_peer_stat::peer_is_choked));
}

TEST_F(PeerMsgsOneSlotTest, earnedSlotsEndWithTheLastPeer)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    rechokeWhileSlotHolderDownloads(tor);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(0, countPeers(tor, &tr_peer_stat::peer_is_choked));

    std::ranges::for_each(peer_sockets_, tr_net_close_socket);
    peer_sockets_.clear();
    ASSERT_TRUE(waitForInSessionThread([tor] { return std::empty(tr_peerMgrPeerStats(tor)); }, 5000));

    // expects the second peer to wait for the only slot
    connectSlotHolderAndWaitingPeer(tor);
}

TEST_F(PeerMsgsOneSlotTest, uninterestedPeerGivesUpItsSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    expectAnswerFreesSlot(tor, NotInterested);
}

TEST_F(PeerMsgsOneSlotTest, seedGivesUpItsSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    expectAnswerFreesSlot(tor, makeBitfield(*tor, true));
}

TEST_F(PeerMsgsOneSlotTest, peerThatBecomesASeedGivesUpItsSlot)
{
    static auto constexpr Have0 = "\0\0\0\5\4\0\0\0\0"sv;

    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    auto all_but_piece0 = makeBitfield(*tor, true);
    all_but_piece0[5] = '\x7F'; // the first byte of the bitfield
    expectAnswerFreesSlot(tor, all_but_piece0 + std::string{ Interested } + std::string{ Have0 });
}

TEST_F(PeerMsgsOneSlotTest, uploadOnlyPeerGivesUpItsSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    expectAnswerFreesSlot(tor, makeLtepMessage(0U, "d11:upload_onlyi1ee"sv));
}

TEST_F(PeerMsgsOneSlotTest, interestedUploadOnlyPeerGivesUpItsSlot)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::Complete);
    ASSERT_NE(nullptr, tor);
    expectAnswerFreesSlot(tor, makeLtepMessage(0U, "d11:upload_onlyi1ee"sv) + std::string{ Interested });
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

TEST_F(PeerMsgsTest, dontHaveClearsAPieceOnce)
{
    auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
    ASSERT_NE(nullptr, tor);
    auto const n_pieces = tor->piece_count();
    auto lost_pieces = std::vector<tr_piece_index_t>{};
    auto [msgs, sock] = makePeer(*tor, "127.0.0.1"sv, &lost_pieces);

    sendAll(sock, makeMessage(BtHaveAll, {}));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->is_seed() && msgs->peer_info->is_seed(); }, 5000));

    // Messages of the wrong size, or about a piece that doesn't exist, are ignored.
    // The new client name shows that they were read.
    sendAll(
        sock,
        makeLtepMessage(DontHaveId, ""sv) + makeLtepMessage(DontHaveId, "\0\0\1"sv) +
            makeLtepMessage(DontHaveId, "\0\0\0\0\1"sv) + makeDontHave(n_pieces) + makeDontHave(~tr_piece_index_t{}) +
            makeLtepMessage(0U, "d1:v4:TESTe"sv));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->user_agent() == "TEST"sv; }, 5000));
    blockingRunInSessionThread([&] {
        EXPECT_TRUE(msgs->is_seed());
        EXPECT_FALSE(msgs->is_disconnecting());
        EXPECT_TRUE(std::empty(lost_pieces));
    });

    // the second message about a piece says nothing new
    sendAll(sock, makeDontHave(3U) + makeDontHave(3U) + makeLtepMessage(0U, "d1:v4:DONEe"sv));
    ASSERT_TRUE(waitForInSessionThread([&] { return msgs->user_agent() == "DONE"sv; }, 5000));
    blockingRunInSessionThread([&] {
        EXPECT_FALSE(msgs->has_piece(3U));
        EXPECT_EQ(n_pieces - 1U, msgs->has().count());
        EXPECT_FALSE(msgs->is_seed());
        EXPECT_FALSE(msgs->peer_info->is_seed());
        EXPECT_FALSE(msgs->is_disconnecting());
        EXPECT_EQ(std::vector<tr_piece_index_t>{ 3U }, lost_pieces);
    });

    // the peer gets the piece again
    sendAll(sock, makeMessage(BtHave, "\0\0\0\3"sv));
    EXPECT_TRUE(waitForInSessionThread([&] { return msgs->is_seed() && msgs->peer_info->is_seed(); }, 5000));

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

TEST_F(PeerMsgsPieceTest, wholeBlocksInOneRead)
{
    ASSERT_NO_FATAL_FAILURE(connect(false));
    ASSERT_NO_FATAL_FAILURE(send(piece0()));
    EXPECT_TRUE(waitForPiece0());
}

TEST_F(PeerMsgsPieceTest, requestedBlocksWaitForDownloadQuota)
{
    ASSERT_NO_FATAL_FAILURE(connectWithoutDownloadQuota());

    // Request the blocks, then give up on them.
    requestPiece0();
    blockingRunInSessionThread([this] {
        msgs_->clear_active_requests();
        msgs_->set_interested(false);
        msgs_->pulse();
    });

    // They come late, and have to wait all the same.
    // Part of a block will do: a macOS socketpair holds 8 KiB.
    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(0U, 0U, 1024U)));
    std::this_thread::sleep_for(600ms); // longer than the 500 ms between allowances
    auto const has_read_data = [this] {
        return !msgs_->get_piece_speed(tr_time_msec(), tr_direction::PeerToClient).is_zero();
    };
    EXPECT_FALSE(blockingRunInSessionThread(has_read_data));

    blockingRunInSessionThread([this] { session_->top_bandwidth_.set_limited(tr_direction::Down, false); });
    EXPECT_TRUE(waitForInSessionThread(has_read_data, 5000));
}

TEST_F(PeerMsgsPieceTest, finishedTorrentIgnoresDownloadQuotaOnceItsBlocksAreIn)
{
    ASSERT_NO_FATAL_FAILURE(connectWithoutDownloadQuota());
    requestPiece0();
    ASSERT_NO_FATAL_FAILURE(finishTorrent());

    blockingRunInSessionThread([this] {
        msgs_->pulse();
        EXPECT_FALSE(io_->has_bandwidth_left(tr_direction::Down));

        msgs_->clear_active_requests();
        msgs_->pulse();
        EXPECT_TRUE(io_->has_bandwidth_left(tr_direction::Down));
    });
}

TEST_F(PeerMsgsPieceTest, unrequestedBlocksWaitForDownloadQuota)
{
    ASSERT_NO_FATAL_FAILURE(connectWithoutDownloadQuota());
    EXPECT_TRUE(blockingRunInSessionThread([this] { return io_->has_bandwidth_left(tr_direction::Down); }));

    ASSERT_NO_FATAL_FAILURE(send(pieceMessage(0U, 0U, 1024U)));
    EXPECT_TRUE(waitForInSessionThread([this] { return !io_->has_bandwidth_left(tr_direction::Down); }, 5000));

    // on a finished torrent, too, while they keep coming
    ASSERT_NO_FATAL_FAILURE(finishTorrent());
    blockingRunInSessionThread([this] {
        msgs_->pulse();
        EXPECT_FALSE(io_->has_bandwidth_left(tr_direction::Down));
    });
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
