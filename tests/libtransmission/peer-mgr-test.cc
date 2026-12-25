// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // size_t
#include <cstdint>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <event2/util.h>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/block-data.h>
#include <libtransmission/crypto-utils.h>
#include <libtransmission/error.h>
#include <libtransmission/local-data.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/peer-socket-tcp.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h> // tr_time()
#include <libtransmission/variant.h>

#include "session-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{
auto constexpr MaxWaitMsec = 5000;

// How many dials a list holds.
auto constexpr ListSize = size_t{ 36U };

auto constexpr PeerLimit = uint16_t{ 3U };
// 95% of PeerLimit, rounded down, as dial_limit() computes it.
auto constexpr MaxOutboundPeers = size_t{ 2U };

auto constexpr Interested = "\0\0\0\1\2"sv;
auto constexpr NotInterested = "\0\0\0\1\3"sv;
auto constexpr Unchoke = "\0\0\0\1\1"sv;
auto constexpr Have0 = "\0\0\0\5\4\0\0\0\0"sv;

// the Bitfield of a peer that has the only piece
auto constexpr AllPieces = "\0\0\0\2\5\200"sv;

// our ID for upload_only messages
auto constexpr UploadOnlyId = uint8_t{ 4U };

// our ID for lt_donthave messages
auto constexpr DontHaveId = uint8_t{ 5U };

// the payload of an lt_donthave message about piece 0
auto constexpr Piece0 = "\0\0\0\0"sv;

// A request for the first block of `piece`, or our answer that rejects one.
[[nodiscard]] std::string makeRequest(uint8_t const piece, bool const reject = false)
{
    auto message = std::string{ "\0\0\0\15"sv };
    message.push_back(reject ? '\20' : '\6');
    message.append("\0\0\0"sv);
    message.push_back(static_cast<char>(piece));
    message.append("\0\0\0\0\0\0\100\0"sv); // offset 0, length TrBlockSize
    return message;
}

// Counts against the session's socket limit and does nothing else.
class IdleSocket final : public tr_peer_socket
{
public:
    explicit IdleSocket(tr_socket_address const& address)
        : tr_peer_socket{ address }
    {
    }

    constexpr void set_read_enabled(bool /*enabled*/) noexcept override
    {
    }

    constexpr void set_write_enabled(bool /*enabled*/) noexcept override
    {
    }

    [[nodiscard]] constexpr bool is_read_enabled() const noexcept override
    {
        return false;
    }

    [[nodiscard]] constexpr bool is_write_enabled() const noexcept override
    {
        return false;
    }

    [[nodiscard]] constexpr bool is_connected() const noexcept override
    {
        return false;
    }

    [[nodiscard]] constexpr tr_transport_protocol type() const noexcept override
    {
        return tr_transport_protocol::TCP;
    }

protected:
    [[nodiscard]] constexpr size_t try_read_impl(InBuf& /*buf*/, size_t /*n_bytes*/, tr_error* /*error*/) noexcept override
    {
        return {};
    }

    [[nodiscard]] constexpr size_t try_write_impl(OutBuf& /*buf*/, size_t /*n_bytes*/, tr_error* /*error*/) noexcept override
    {
        return {};
    }
};

class PeerMgrTest : public SessionTest
{
protected:
    void TearDown() override
    {
        for (auto const sock : remote_sockets_) {
            evutil_closesocket(sock);
        }
        SessionTest::TearDown();
    }

    // Starts a torrent of zeroes that has no trackers. By default it is one block.
    [[nodiscard]] tr_torrent* startTorrent(
        std::string_view const name,
        bool const finished,
        tr_priority_t const priority,
        bool const is_private = false,
        size_t const piece_size = TrBlockSize,
        size_t const n_pieces = 1U)
    {
        auto const contents = std::string(piece_size * n_pieces, '\0');
        if (finished) {
            createFileWithContents(tr_pathbuf{ tr_sessionGetDownloadDir(session_), '/', name }, contents);
        }

        auto const piece_hash = tr_sha1::digest(std::string(piece_size, '\0'));
        auto pieces = std::string{};
        for (auto i = size_t{}; i < n_pieces; ++i) {
            pieces.append(reinterpret_cast<char const*>(piece_hash.data()), piece_hash.size());
        }
        auto info = tr_variant::Map{};
        info.try_emplace(TR_KEY_name, name);
        info.try_emplace(TR_KEY_length, std::size(contents));
        info.try_emplace(TR_KEY_piece_length, piece_size);
        info.try_emplace(TR_KEY_pieces, std::move(pieces));
        info.try_emplace(TR_KEY_private, is_private);
        auto metainfo = tr_variant::Map{};
        metainfo.try_emplace(TR_KEY_info, std::move(info));
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo(tr_variant_serde::benc().to_string(std::move(metainfo))));
        builder.set_paused(true);
        builder.set_bandwidth_priority(priority);

        auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
        tr_torrentStartNow(tor);
        EXPECT_TRUE(waitForStart(tor));
        EXPECT_EQ(finished, tor->is_done());
        return tor;
    }

    // An address no other call returned.
    [[nodiscard]] tr_socket_address nextAddress()
    {
        return { *tr_address::from_string("192.0.2.1"), tr_port::from_host(next_port_++) };
    }

    // Tells `tor` about `n` peers that nobody has dialed. Returns their addresses.
    // Nobody will dial them: the tests read the list of dials, so this stops the pulse that dials them.
    std::vector<tr_socket_address> addPeers(tr_torrent* const tor, size_t const n)
    {
        auto pex = std::vector<tr_pex>{};
        std::ranges::generate_n(std::back_inserter(pex), n, [this] { return tr_pex{ nextAddress() }; });
        blockingRunInSessionThread([this, tor, &pex] {
            tr::detail::tr_peerMgrStopBandwidthTimer(peerManager());
            EXPECT_EQ(std::size(pex), tr_peerMgrAddPex(tor, TR_PEER_FROM_TRACKER, pex));
        });

        auto addresses = std::vector<tr_socket_address>{};
        std::ranges::transform(pex, std::back_inserter(addresses), &tr_pex::socket_address);
        return addresses;
    }

    [[nodiscard]] static size_t peerCount(tr_torrent const* const tor)
    {
        return std::size(tr_peerMgrPeerStats(tor));
    }

    // What a peer of `tor` sends first.
    [[nodiscard]] static std::string makeHandshake(tr_torrent const* const tor, bool const fext = false)
    {
        auto handshake = std::string{ "\023BitTorrent protocol" };
        // supports LTEP, and maybe BEP 6
        handshake.append(fext ? "\0\0\0\0\0\20\0\4"sv : "\0\0\0\0\0\20\0\0"sv);
        auto const& hash = tor->info_hash();
        handshake.append(reinterpret_cast<char const*>(std::data(hash)), std::size(hash));
        handshake.append("-TEST00-000000000000");
        return handshake;
    }

    [[nodiscard]] static std::string makeLtepMessage(uint8_t const ltep_id, std::string_view const payload)
    {
        auto message = std::string(3U, '\0');
        message.push_back(static_cast<char>(std::size(payload) + 2U));
        message.push_back('\24');
        message.push_back(static_cast<char>(ltep_id));
        message.append(payload);
        return message;
    }

    [[nodiscard]] static std::string makeLtepHandshake(std::string_view const dict)
    {
        return makeLtepMessage(0U, dict);
    }

    // Whether the peer at `remote` is sent `bytes`. Appends what it is sent to `received`.
    [[nodiscard]] static bool waitForReceived(
        evutil_socket_t const remote,
        std::string& received,
        std::string_view const bytes,
        int const max_wait_msec = MaxWaitMsec)
    {
        return waitFor(
            [remote, &received, bytes] {
                receiveAtPeer(remote, received);
                return received.contains(bytes);
            },
            max_wait_msec);
    }

    // Whether `tor` unchokes its only peer soon. The periodic rechoke runs only every 10 seconds.
    [[nodiscard]] bool waitForUnchoke(tr_torrent const* const tor)
    {
        return waitForInSessionThread(
            [tor] {
                auto const peers = tr_peerMgrPeerStats(tor);
                return std::size(peers) == 1U && !peers.front().peer_is_choked;
            },
            2000);
    }

    // Selects or deselects the one file of `tor`, and waits until that changes whether `tor` is done.
    void setFileWanted(tr_torrent* const tor, bool const wanted)
    {
        auto const file = tr_file_index_t{};
        tr_torrentSetFileDLs(tor, { &file, 1U }, wanted);
        EXPECT_TRUE(waitForInSessionThread([tor, wanted] { return tor->is_done() != wanted; }, MaxWaitMsec));
    }

    // Stores a block of `tor` whose every byte is `value`, as if a peer had sent it.
    void saveBlock(tr_torrent* const tor, tr_block_index_t const block, uint8_t const value)
    {
        blockingRunInSessionThread([tor, block, value] {
            auto data = std::make_unique<tr::LocalData::BlockData>();
            data->resize(tor->block_size(block));
            std::ranges::fill(*data, value);
            tor->save_block(block, std::move(data));
        });
    }

    // Has a peer that has no pieces connect to `tor`. Returns the peer's end of the connection.
    [[nodiscard]] evutil_socket_t openPeer(tr_torrent const* const tor, bool const fext = false)
    {
        auto sockets = std::array<evutil_socket_t, 2>{};
        EXPECT_EQ(0, evutil_socketpair(TR_IF_WIN32(AF_INET, AF_UNIX), SOCK_STREAM, 0, std::data(sockets)));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[0]));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(sockets[1]));
        auto const remote = sockets[1];
        remote_sockets_.push_back(remote);

        sendFromPeer(remote, makeHandshake(tor, fext));

        blockingRunInSessionThread([this, fd = sockets[0]] {
            auto const address = tr_socket_address{ *tr_address::from_string("127.0.0.1"), tr_port::from_host(next_port_++) };
            tr_peerMgrAddIncoming(peerManager(), tr_peer_socket_tcp::create(*session_, address, static_cast<tr_socket_t>(fd)));
        });
        return remote;
    }

    // Like openPeer(), and waits until `tor` has the peer.
    [[nodiscard]] evutil_socket_t connectPeer(tr_torrent const* const tor, bool const fext = false)
    {
        auto const n_peers = peerCount(tor);
        auto const remote = openPeer(tor, fext);
        EXPECT_TRUE(waitForInSessionThread([tor, n_peers] { return peerCount(tor) == n_peers + 1U; }, MaxWaitMsec));
        return remote;
    }

    // Whether we hang up on the peer at `remote`. Closing with its handshake unread may reset the
    // connection instead of ending it.
    [[nodiscard]] static bool waitForHangup(evutil_socket_t const remote)
    {
        return waitFor(
            [remote] {
                auto ch = char{};
                auto const n_read = recv(remote, &ch, 1, 0);
                return n_read == 0 || (n_read < 0 && !tr_error::is_transient(EVUTIL_SOCKET_ERROR()));
            },
            MaxWaitMsec);
    }

    // Has `tor` dial the peer at `address`, and waits for the dial to start.
    void dialPeer(tr_torrent* const tor, tr_socket_address const& address, uint8_t const pex_flags = {})
    {
        blockingRunInSessionThread([tor, &address, pex_flags] {
            auto const pex = std::array{ tr_pex{ address, pex_flags } };
            EXPECT_EQ(1U, tr_peerMgrAddPex(tor, TR_PEER_FROM_LPD, pex));
        });
        EXPECT_TRUE(waitForInSessionThread([tor, &address] { return isDialing(tor, address); }, MaxWaitMsec));
    }

    [[nodiscard]] static bool isDialing(tr_torrent const* const tor, tr_socket_address const& address)
    {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, address);
        return info && info->has_handshake();
    }

    [[nodiscard]] static bool isKnownUploadOnly(tr_torrent const* const tor, tr_socket_address const& address)
    {
        auto const info = tr::detail::tr_peerMgrKnownPeer(tor, address);
        return info && info->is_upload_only();
    }

    // Lets the session have the peer sockets that are open now and no more.
    void fillSession()
    {
        blockingRunInSessionThread(
            [this] { tr_sessionSetPeerLimit(session_, static_cast<uint16_t>(tr_peer_socket::open_count())); });
    }

    // A loopback UDP port that takes µTP dials and never answers them.
    [[nodiscard]] tr_socket_address silentUtpPeer()
    {
        return bindToLoopback(SOCK_DGRAM).second;
    }

    // Has the peer at `remote` download the one block of the seed it is connected to.
    static void downloadBlock(evutil_socket_t const remote)
    {
        auto received = std::string{};
        sendFromPeer(remote, Interested);
        EXPECT_TRUE(waitForReceived(remote, received, Unchoke));

        received.clear();
        sendFromPeer(remote, makeRequest(0U));
        EXPECT_TRUE(waitFor(
            [remote, &received] {
                receiveAtPeer(remote, received);
                return std::size(received) >= TrBlockSize;
            },
            MaxWaitMsec));
    }

    // Listens on a loopback TCP port for connections that it will never answer.
    [[nodiscard]] std::pair<evutil_socket_t, tr_socket_address> listenOnLoopback()
    {
        auto const ret = bindToLoopback(SOCK_STREAM);
        EXPECT_EQ(0, listen(ret.first, 8));
        return ret;
    }

    // Takes the connections waiting at `listener`. Returns how many there were.
    [[nodiscard]] size_t acceptAll(evutil_socket_t const listener)
    {
        auto n = size_t{};
        for (;;) {
            auto const fd = accept(listener, nullptr, nullptr);
            if (!is_valid_socket(fd)) {
                return n;
            }
            remote_sockets_.push_back(fd);
            ++n;
        }
    }

    // Answers the dial that `tor` made to `listener`, and waits until `tor` has the peer.
    // Returns the peer's end of the connection.
    [[nodiscard]] evutil_socket_t answerDial(tr_torrent const* const tor, evutil_socket_t const listener)
    {
        EXPECT_TRUE(waitFor([this, listener] { return acceptAll(listener) != 0U; }, MaxWaitMsec));
        auto const remote = remote_sockets_.back();
        EXPECT_EQ(0, evutil_make_socket_nonblocking(remote));
        auto const n_peers = peerCount(tor);
        sendFromPeer(remote, makeHandshake(tor));
        EXPECT_TRUE(waitForInSessionThread([tor, n_peers] { return peerCount(tor) == n_peers + 1U; }, MaxWaitMsec));
        return remote;
    }

    // Has the peer at `remote` close its connection.
    void hangUp(evutil_socket_t const remote)
    {
        std::erase(remote_sockets_, remote);
        evutil_closesocket(remote);
    }

    static void sendFromPeer(evutil_socket_t const remote, std::string_view const bytes)
    {
        EXPECT_EQ(static_cast<int>(std::size(bytes)), send(remote, std::data(bytes), std::size(bytes), 0));
    }

    // Appends what the peer at `remote` has been sent to `received`.
    static void receiveAtPeer(evutil_socket_t const remote, std::string& received)
    {
        auto buf = std::array<char, 4096>{};
        for (;;) {
            auto const n = recv(remote, std::data(buf), std::size(buf), 0);
            if (n <= 0) {
                break;
            }
            received.append(std::data(buf), static_cast<size_t>(n));
        }
    }

    // The dials a new list holds, the first to be dialed first.
    [[nodiscard]] std::vector<std::pair<tr_torrent_id_t, tr_socket_address>> dialList()
    {
        auto list = std::vector<std::pair<tr_torrent_id_t, tr_socket_address>>{};
        blockingRunInSessionThread([this, &list] { list = tr::detail::tr_peerMgrOutboundCandidates(peerManager()); });
        return list;
    }

    // Has the peer at `remote`, the only peer of `tor`, hang up.
    // Expects that `address` is dialed once `tor` may dial that peer again.
    void expectRedial(tr_torrent const* const tor, evutil_socket_t const remote, tr_socket_address const& address)
    {
        hangUp(remote);
        EXPECT_TRUE(waitForInSessionThread([tor] { return peerCount(tor) == 0U; }, MaxWaitMsec));

        auto list = std::vector<std::pair<tr_torrent_id_t, tr_socket_address>>{};
        blockingRunInSessionThread([this, &list] {
            tr::detail::tr_peerMgrStopBandwidthTimer(peerManager());
            auto const now = tr_time();
            tr_timeUpdate(now + 60);
            list = tr::detail::tr_peerMgrOutboundCandidates(peerManager());
            tr_timeUpdate(now);
        });
        ASSERT_EQ(1U, std::size(list));
        EXPECT_EQ(address, list.front().second);
    }

    // The torrent of each dial a new list holds, the first to be dialed first.
    [[nodiscard]] std::vector<tr_torrent_id_t> dialOrder()
    {
        auto ids = std::vector<tr_torrent_id_t>{};
        std::ranges::copy(std::views::keys(dialList()), std::back_inserter(ids));
        return ids;
    }

    // `n` dials for each of `tors`, in that order.
    [[nodiscard]] static std::vector<tr_torrent_id_t> dials(std::vector<std::pair<tr_torrent const*, size_t>> const& tors)
    {
        auto ids = std::vector<tr_torrent_id_t>{};
        for (auto const& [tor, n] : tors) {
            ids.insert(std::end(ids), n, tor->id());
        }
        return ids;
    }

private:
    // Opens a nonblocking socket of `type` on a free loopback port.
    [[nodiscard]] std::pair<evutil_socket_t, tr_socket_address> bindToLoopback(int const type)
    {
        auto const fd = socket(AF_INET, type, 0);
        remote_sockets_.push_back(fd);
        auto sin = sockaddr_in{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        auto* const sa = reinterpret_cast<sockaddr*>(&sin);
        auto len = socklen_t{ sizeof(sin) };
        EXPECT_EQ(0, bind(fd, sa, len));
        EXPECT_EQ(0, getsockname(fd, sa, &len));
        EXPECT_EQ(0, evutil_make_socket_nonblocking(fd));
        return { fd, *tr_socket_address::from_sockaddr(sa) };
    }

    uint16_t next_port_ = 1024U;

    // the test's sockets, closed when it ends
    std::vector<evutil_socket_t> remote_sockets_;
};

// A session whose dials go out over TCP, so that one to a listening port connects at once,
// and in the clear, so that a test can answer them.
class PeerMgrTcpTest : public PeerMgrTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_utp_enabled, false);
        PeerMgrTest::SetUp();
        tr_sessionSetEncryption(session_, TR_CLEAR_PREFERRED);
    }
};

// A session whose torrents have one upload slot besides the optimistic one.
class PeerMgrOneSlotTest : public PeerMgrTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_upload_slots_per_torrent, 1);
        PeerMgrTest::SetUp();
    }
};

// A session whose torrents have no upload slot but the optimistic one.
class PeerMgrOptimisticTest : public PeerMgrTest
{
protected:
    void SetUp() override
    {
        settings().insert_or_assign(TR_KEY_upload_slots_per_torrent, 0);
        PeerMgrTest::SetUp();
    }

    // Has a peer that wants data connect to `tor`. Returns the peer's end of the connection.
    [[nodiscard]] evutil_socket_t connectInterestedPeer(tr_torrent const* const tor)
    {
        auto const remote = connectPeer(tor);
        sendFromPeer(remote, Interested);
        EXPECT_TRUE(waitForInSessionThread([tor] { return tr_peerMgrPeerStats(tor).front().peer_is_interested; }, MaxWaitMsec));
        return remote;
    }

    // Whether the only peer of `tor` is choked after a rechoke at `now`.
    // A peer's choke state changes at most once in 10 seconds.
    [[nodiscard]] bool isChokedAfterRechoke(tr_torrent const* const tor, time_t const now)
    {
        return blockingRunInSessionThread([this, tor, now] {
            auto const old_now = tr_time();
            tr_timeUpdate(now);
            tr::detail::tr_peerMgrRechoke(peerManager());
            tr_timeUpdate(old_now);
            return tr_peerMgrPeerStats(tor).front().peer_is_choked;
        });
    }
};

TEST_F(PeerMgrTest, downloadsAreDialedFirst)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_LOW);
    addPeers(seed, 3U);
    addPeers(download, 2U);

    EXPECT_EQ(dials({ { download, 2U }, { seed, 3U } }), dialOrder());
}

TEST_F(PeerMgrTest, downloadsCanFillAList)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_LOW);
    addPeers(seed, ListSize + 1U);
    addPeers(download, ListSize + 1U);

    EXPECT_EQ(dials({ { download, ListSize } }), dialOrder());
}

TEST_F(PeerMgrTest, seedsGetWhatDownloadsLeave)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    addPeers(seed, ListSize + 1U);
    addPeers(download, 3U);

    EXPECT_EQ(dials({ { download, 3U }, { seed, ListSize - 3U } }), dialOrder());
}

TEST_F(PeerMgrTest, priorityOrdersTorrentsOfTheSameKind)
{
    auto* const normal_seed = startTorrent("normal seed", true, TR_PRI_NORMAL);
    auto* const high_seed = startTorrent("high seed", true, TR_PRI_HIGH);
    auto* const low_download = startTorrent("low download", false, TR_PRI_LOW);
    auto* const normal_download = startTorrent("normal download", false, TR_PRI_NORMAL);
    for (auto* const tor : { normal_seed, high_seed, low_download, normal_download }) {
        addPeers(tor, 2U);
    }

    EXPECT_EQ(dials({ { normal_download, 2U }, { low_download, 2U }, { high_seed, 2U }, { normal_seed, 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, torrentThatMayNotDownloadIsDialedLikeASeed)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto* const limited = startTorrent("limited", false, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_LOW);
    blockingRunInSessionThread([limited] {
        tr_torrentSetSpeedLimit_KBps(limited, tr_direction::Down, 0U);
        tr_torrentUseSpeedLimit(limited, tr_direction::Down, true);
    });
    for (auto* const tor : { seed, limited, download }) {
        addPeers(tor, 2U);
    }

    EXPECT_EQ(dials({ { download, 2U }, { limited, 2U }, { seed, 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, onlyDownloadsDialKnownSeeds)
{
    // A public torrent, so its peers could tell us of others.
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    ASSERT_TRUE(seed->allows_pex());
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const seed_peers = addPeers(seed, 3U);
    auto const download_peers = addPeers(download, 2U);

    blockingRunInSessionThread([seed, download, &seed_peers, &download_peers] {
        tr::detail::tr_peerMgrKnownPeer(seed, seed_peers[0])->set_seed();
        tr::detail::tr_peerMgrKnownPeer(seed, seed_peers[1])->set_upload_only();
        tr::detail::tr_peerMgrKnownPeer(download, download_peers[0])->set_seed();
    });
    auto const list = dialList();
    ASSERT_EQ(3U, std::size(list));
    EXPECT_EQ(dials({ { download, 2U }, { seed, 1U } }), dialOrder());
    EXPECT_EQ(seed_peers[2], list.back().second);

    // a swarm of nothing but seeds
    blockingRunInSessionThread([seed, &seed_peers] { tr::detail::tr_peerMgrKnownPeer(seed, seed_peers[2])->set_seed(); });
    EXPECT_EQ(dials({ { download, 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, seedsLeaveSocketsForIncomingPeers)
{
    static auto constexpr SocketLimit = uint16_t{ 20U };
    // 95% of SocketLimit, rounded down
    static auto constexpr MaxDialingSockets = size_t{ 19U };

    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    addPeers(seed, ListSize + 1U);
    addPeers(download, 2U);

    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, SocketLimit); });
    // sockets that aren't peers, as those of handshakes aren't
    auto sockets = std::vector<std::unique_ptr<IdleSocket>>{};
    std::ranges::generate_n(std::back_inserter(sockets), MaxDialingSockets, [this] {
        return std::make_unique<IdleSocket>(nextAddress());
    });
    EXPECT_EQ(dials({ { download, 2U } }), dialOrder());

    sockets.pop_back();
    EXPECT_EQ(dials({ { download, 2U }, { seed, ListSize - 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, incomingPeerTakesTheSocketOfTheLongestUnansweredDial)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const first = silentUtpPeer();
    auto const second = silentUtpPeer();
    dialPeer(seed, first);
    dialPeer(seed, second);
    fillSession();

    std::ignore = connectPeer(seed);
    blockingRunInSessionThread([seed, &first, &second] {
        EXPECT_FALSE(isDialing(seed, first));
        EXPECT_TRUE(isDialing(seed, second));

        // that we gave up says nothing about the peer
        auto const info = tr::detail::tr_peerMgrKnownPeer(seed, first);
        EXPECT_FALSE(info->is_connectable().has_value());
        EXPECT_EQ(0U, info->fruitless_connection_count());
    });

    std::ignore = connectPeer(seed);
    blockingRunInSessionThread([seed, &second] { EXPECT_FALSE(isDialing(seed, second)); });

    // no dial is left to give up
    EXPECT_TRUE(waitForHangup(openPeer(seed)));
    EXPECT_EQ(2U, peerCount(seed));
}

TEST_F(PeerMgrTest, incomingPeerDoesNotTakeADownloadsDial)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const peer = silentUtpPeer();
    dialPeer(download, peer);
    fillSession();

    EXPECT_TRUE(waitForHangup(openPeer(download)));
    blockingRunInSessionThread([download, &peer] { EXPECT_TRUE(isDialing(download, peer)); });
}

TEST_F(PeerMgrTest, incomingPeerTakesTheSocketOfAHolePunch)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const peer = silentUtpPeer();
    dialPeer(seed, peer);

    // the dial is flagged as a hole punch
    blockingRunInSessionThread([seed, &peer] { tr::detail::tr_peerMgrKnownPeer(seed, peer)->on_holepunch_attempt(false); });
    fillSession();

    std::ignore = connectPeer(seed);
    blockingRunInSessionThread([seed, &peer] {
        EXPECT_FALSE(isDialing(seed, peer));

        // a punch given up on isn't retried
        EXPECT_FALSE(tr::detail::tr_peerMgrKnownPeer(seed, peer)->is_holepunch_attempt());
    });
}

TEST_F(PeerMgrTcpTest, incomingPeerDoesNotTakeAnAnsweredDial)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(seed, address);
    EXPECT_TRUE(waitForInSessionThread(
        [seed, &address] { return !tr::detail::tr_peerMgrKnownPeer(seed, address)->is_dial_unanswered(); },
        MaxWaitMsec));
    fillSession();

    EXPECT_TRUE(waitForHangup(openPeer(seed)));
    blockingRunInSessionThread([seed, &address] { EXPECT_TRUE(isDialing(seed, address)); });
}

TEST_F(PeerMgrTest, downloadsDialIntoASessionThatSeedsFilled)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, PeerLimit); });
    for (auto i = size_t{}; i < MaxOutboundPeers; ++i) {
        std::ignore = connectPeer(seed);
    }
    addPeers(seed, 2U);
    addPeers(download, 2U);

    EXPECT_EQ(dials({ { download, 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, downloadsLeaveRoomForIncomingPeers)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, PeerLimit); });
    for (auto i = size_t{}; i < MaxOutboundPeers; ++i) {
        std::ignore = connectPeer(download);
    }
    addPeers(seed, 2U);
    addPeers(download, 2U);

    EXPECT_EQ(dials({}), dialOrder());
}

TEST_F(PeerMgrTest, sessionOverItsPeerLimitClosesSeedsPeersFirst)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);

    // The seed's peer is the one that has been of use.
    downloadBlock(connectPeer(seed));
    std::ignore = connectPeer(download);

    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, 1U); });
    EXPECT_TRUE(waitForInSessionThread([seed, download] { return peerCount(seed) + peerCount(download) == 1U; }, MaxWaitMsec));
    EXPECT_EQ(0U, peerCount(seed));
    EXPECT_EQ(1U, peerCount(download));
}

TEST_F(PeerMgrTest, torrentIsDialedForNoMorePeersThanItHasFreeSlots)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    blockingRunInSessionThread([download] { tr_torrentSetPeerLimit(download, 3U); });
    std::ignore = connectPeer(download);
    addPeers(download, 5U);

    EXPECT_EQ(dials({ { download, 2U } }), dialOrder());
}

TEST_F(PeerMgrTest, holePunchRetryIsDialedAheadOfUntriedPeers)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const addresses = addPeers(download, 3U);
    auto const& punched = addresses[1];

    // what a hole punch that didn't connect leaves behind
    blockingRunInSessionThread([download, &punched] {
        auto const info = tr::detail::tr_peerMgrKnownPeer(download, punched);
        ASSERT_TRUE(info);
        info->on_holepunch_attempt(false);
        info->on_fruitless_connection();
        info->set_connection_attempt_time(tr_time());
    });
    auto list = dialList();
    ASSERT_FALSE(std::empty(list));
    EXPECT_EQ(punched, list.front().second);

    // The retry is also the one dial that a torrent with one free slot gets.
    blockingRunInSessionThread([download] { tr_torrentSetPeerLimit(download, 1U); });
    list = dialList();
    ASSERT_EQ(1U, std::size(list));
    EXPECT_EQ(punched, list.front().second);
}

TEST_F(PeerMgrTcpTest, dialsInFlightTakeATorrentsFreeSlots)
{
    static auto constexpr Slots = uint16_t{ 2U };

    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    blockingRunInSessionThread([download] { tr_torrentSetPeerLimit(download, Slots); });

    // Twice as many peers as slots. Each takes a connection and never answers its handshake.
    auto listeners = std::vector<evutil_socket_t>{};
    auto pex = std::vector<tr_pex>{};
    for (auto i = 0U; i < 2U * Slots; ++i) {
        auto const [listener, address] = listenOnLoopback();
        listeners.push_back(listener);
        pex.emplace_back(address);
    }
    blockingRunInSessionThread(
        [download, &pex] { EXPECT_EQ(std::size(pex), tr_peerMgrAddPex(download, TR_PEER_FROM_LPD, pex)); });

    auto n_dialed = size_t{};
    auto const count_dials = [this, &listeners, &n_dialed] {
        for (auto const listener : listeners) {
            n_dialed += acceptAll(listener);
        }
        return n_dialed;
    };
    EXPECT_TRUE(waitFor([&count_dials] { return count_dials() >= Slots; }, MaxWaitMsec));

    // Three more of the peer manager's pulses dial nobody else.
    EXPECT_FALSE(waitFor([&count_dials] { return count_dials() > Slots; }, 1500));
    EXPECT_EQ(dials({}), dialOrder());
}

TEST_F(PeerMgrTcpTest, handshakeWithoutUploadOnlyOverridesAnOlderHint)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(download, address, ADDED_F_UPLOAD_ONLY_FLAG);
    auto const remote = answerDial(download, listener);

    sendFromPeer(remote, makeLtepHandshake("d1:v4:TESTe"sv) + std::string{ Interested });
    EXPECT_TRUE(waitForUnchoke(download));
}

TEST_F(PeerMgrTcpTest, interestedPeerIsNoLongerARememberedSeed)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(download, address);
    auto const info = tr::detail::tr_peerMgrKnownPeer(download, address);
    blockingRunInSessionThread([&info] { info->set_seed(); });
    auto const remote = answerDial(download, listener);

    // says nothing about its pieces, so it may still be a seed
    sendFromPeer(remote, makeLtepHandshake("d1:v4:TESTe"sv));
    EXPECT_TRUE(waitForInSessionThread([&info] { return info->upload_only_hint().has_value(); }, MaxWaitMsec));
    EXPECT_TRUE(blockingRunInSessionThread([&info] { return info->is_upload_only(); }));

    // a peer that has no pieces may skip its bitfield
    sendFromPeer(remote, Interested);
    EXPECT_TRUE(waitForUnchoke(download));
}

TEST_F(PeerMgrTest, newPeerStaysChokedWhileWeHaveOnlyPartOfAPiece)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL, false, size_t{ 2U } * TrBlockSize);
    saveBlock(download, 0U, 0U);
    EXPECT_TRUE(waitForInSessionThread([download] { return download->has_block(0U); }, MaxWaitMsec));

    std::ignore = connectPeer(download);
    EXPECT_TRUE(blockingRunInSessionThread([download] { return tr_peerMgrPeerStats(download).front().peer_is_choked; }));
}

TEST_F(PeerMgrOneSlotTest, peerThatIsNoLongerUploadOnlyIsUnchoked)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);

    // A new peer is unchoked if a slot is free, so another peer takes the only one.
    auto const slot_holder = connectPeer(seed);
    sendFromPeer(slot_holder, Interested);
    auto const remote = connectPeer(seed);
    sendFromPeer(remote, makeLtepHandshake("d11:upload_onlyi1ee"sv) + std::string{ Interested });
    EXPECT_TRUE(waitForInSessionThread(
        [seed] { return std::ranges::all_of(tr_peerMgrPeerStats(seed), &tr_peer_stat::peer_is_interested); },
        MaxWaitMsec));

    // an upload-only peer doesn't get the slot when it's free again
    hangUp(slot_holder);
    EXPECT_TRUE(waitForInSessionThread([seed] { return peerCount(seed) == 1U; }, MaxWaitMsec));
    auto const is_choked = [seed] {
        return tr_peerMgrPeerStats(seed).front().peer_is_choked;
    };
    EXPECT_TRUE(blockingRunInSessionThread(is_choked));

    // nor when it asks for the free slot
    auto const says_interested = [this, seed, remote](bool const value) {
        sendFromPeer(remote, value ? Interested : NotInterested);
        return waitForInSessionThread(
            [seed, value] { return tr_peerMgrPeerStats(seed).front().peer_is_interested == value; },
            MaxWaitMsec);
    };
    EXPECT_TRUE(says_interested(false));
    EXPECT_TRUE(says_interested(true));
    EXPECT_TRUE(blockingRunInSessionThread(is_choked));

    sendFromPeer(remote, makeLtepMessage(UploadOnlyId, "\0"sv));
    EXPECT_TRUE(waitForUnchoke(seed));
}

TEST_F(PeerMgrOptimisticTest, uploadOnlyPeerGivesUpTheOptimisticSlot)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const remote = connectInterestedPeer(seed);
    auto const say_upload_only = [this, seed, remote](bool const value) {
        sendFromPeer(remote, makeLtepHandshake(fmt::format("d11:upload_onlyi{:d}ee", value)));
        EXPECT_TRUE(waitForInSessionThread(
            [seed, value] { return tr_peerMgrKnownPeerStats(seed).front().is_upload_only == value; },
            MaxWaitMsec));
    };

    auto const now = tr_time();
    EXPECT_FALSE(isChokedAfterRechoke(seed, now));
    say_upload_only(true);
    EXPECT_TRUE(isChokedAfterRechoke(seed, now + 20));
    say_upload_only(false);
    EXPECT_FALSE(isChokedAfterRechoke(seed, now + 40));
}

TEST_F(PeerMgrOptimisticTest, peerGivesUpTheOptimisticSlotWhenUploadsAreOff)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    [[maybe_unused]] auto const remote = connectInterestedPeer(seed);
    auto const allow_uploads = [this, seed](bool const allowed) {
        blockingRunInSessionThread([seed, allowed] {
            tr_torrentSetSpeedLimit_KBps(seed, tr_direction::Up, 0U);
            tr_torrentUseSpeedLimit(seed, tr_direction::Up, !allowed);
            EXPECT_EQ(allowed, seed->client_can_upload());
        });
    };

    auto const now = tr_time();
    EXPECT_FALSE(isChokedAfterRechoke(seed, now));
    allow_uploads(false);
    EXPECT_TRUE(isChokedAfterRechoke(seed, now + 20));
    allow_uploads(true);
    EXPECT_FALSE(isChokedAfterRechoke(seed, now + 40));
}

TEST_F(PeerMgrTest, privateTorrentTakesUploadOnlyUpdates)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL, true);
    auto received = std::string{};
    EXPECT_TRUE(waitForReceived(connectPeer(seed), received, "1:md11:lt_donthavei5e11:upload_onlyi4ee"sv));
}

TEST_F(PeerMgrTest, peersAreToldWhenWeStartOrStopBeingUploadOnly)
{
    static auto constexpr TheirId = uint8_t{ 7U };

    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const told = connectPeer(download);
    auto const untold = connectPeer(download); // doesn't take updates
    sendFromPeer(told, makeLtepHandshake("d1:md11:upload_onlyi7eee"sv));
    sendFromPeer(untold, makeLtepHandshake("d1:v4:TESTe"sv));

    auto received = std::string{};
    EXPECT_TRUE(waitForReceived(told, received, "11:upload_onlyi0e"sv));

    setFileWanted(download, false);
    EXPECT_TRUE(waitForReceived(told, received, makeLtepMessage(TheirId, "\1"sv)));
    EXPECT_FALSE(received.contains(makeLtepMessage(TheirId, "\0"sv)));

    received.clear();
    setFileWanted(download, true);
    EXPECT_TRUE(waitForReceived(told, received, makeLtepMessage(TheirId, "\0"sv)));

    received.clear();
    receiveAtPeer(untold, received);
    EXPECT_FALSE(received.contains("\0\0\0\3\24"sv));
}

TEST_F(PeerMgrTest, peerIsToldWhatChangedBeforeItsHandshake)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const remote = connectPeer(download);
    auto received = std::string{};
    EXPECT_TRUE(waitForReceived(remote, received, "11:upload_onlyi0e"sv));

    setFileWanted(download, false);
    sendFromPeer(remote, makeLtepHandshake("d1:md11:upload_onlyi7eee"sv));
    EXPECT_TRUE(waitForReceived(remote, received, makeLtepMessage(7U, "\1"sv)));
}

TEST_F(PeerMgrTest, losingTheLastPieceWeWantEndsOurInterest)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const remote = connectPeer(download);
    auto received = std::string{};
    sendFromPeer(remote, AllPieces);
    EXPECT_TRUE(waitForReceived(remote, received, Interested));

    received.clear();
    sendFromPeer(remote, makeLtepMessage(DontHaveId, Piece0));
    EXPECT_TRUE(waitForReceived(remote, received, NotInterested));

    received.clear();
    sendFromPeer(remote, Have0);
    EXPECT_TRUE(waitForReceived(remote, received, Interested));
}

TEST_F(PeerMgrTest, requestsForALostPieceEndOnce)
{
    static auto constexpr BothPieces = "\0\0\0\2\5\300"sv; // Bitfield

    for (auto const fext : { false, true }) {
        auto* const download = startTorrent(fext ? "fext" : "plain", false, TR_PRI_NORMAL, false, TrBlockSize, 2U);
        auto const remote = connectPeer(download, fext);
        auto const n_requests = [download] {
            return tr_peerMgrPeerStats(download).front().active_reqs_to_peer;
        };

        auto received = std::string{};
        sendFromPeer(remote, std::string{ BothPieces } + std::string{ Unchoke });
        EXPECT_TRUE(waitForReceived(remote, received, makeRequest(0U)));
        EXPECT_TRUE(waitForReceived(remote, received, makeRequest(1U)));
        EXPECT_EQ(2U, blockingRunInSessionThread(n_requests));

        // The new client name shows that the lost piece was read.
        // A peer that supports BEP 6 has yet to reject the request.
        sendFromPeer(remote, makeLtepMessage(DontHaveId, Piece0) + makeLtepHandshake("d1:v4:TESTe"sv));
        EXPECT_TRUE(waitForInSessionThread(
            [download] { return tr_peerMgrPeerStats(download).front().user_agent == "TEST"sv; },
            MaxWaitMsec));
        EXPECT_EQ(fext ? 2U : 1U, blockingRunInSessionThread(n_requests));

        if (fext) {
            sendFromPeer(remote, makeRequest(0U, true));
            EXPECT_TRUE(waitForInSessionThread([&n_requests] { return n_requests() == 1U; }, MaxWaitMsec));
        }

        // the block is requested again only once the peer has the piece
        received.clear();
        EXPECT_FALSE(waitForReceived(remote, received, makeRequest(0U), 1000));
        sendFromPeer(remote, Have0);
        EXPECT_TRUE(waitForReceived(remote, received, makeRequest(0U)));
    }
}

TEST_F(PeerMgrTest, onlyThePeerThatAskedIsToldOfAFailedRead)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const asks = connectPeer(seed, true);
    auto const waits = connectPeer(seed, true);
    auto const unsupported = connectPeer(seed, true); // doesn't take lt_donthave
    sendFromPeer(asks, makeLtepHandshake("d1:md11:lt_donthavei7eee"sv) + std::string{ Interested });
    sendFromPeer(waits, makeLtepHandshake("d1:md11:lt_donthavei7eee"sv) + std::string{ Interested });
    sendFromPeer(unsupported, makeLtepHandshake("d1:v4:TESTe"sv) + std::string{ Interested });
    EXPECT_TRUE(waitForInSessionThread(
        [seed] { return std::ranges::all_of(tr_peerMgrPeerStats(seed), &tr_peer_stat::peer_is_interested); },
        MaxWaitMsec));

    // the file is cut short
    auto const path = tr_pathbuf{ tr_sessionGetDownloadDir(session_), "/seed"sv };
    createFileWithContents(path, ""sv);

    // the reject comes last, so that the peer doesn't ask again
    auto const dont_have = makeLtepMessage(7U, Piece0);
    auto const reject = makeRequest(0U, true);
    auto received = std::string{};
    sendFromPeer(asks, makeRequest(0U));
    EXPECT_TRUE(waitForReceived(asks, received, dont_have + reject));

    auto received_by_unsupported = std::string{};
    sendFromPeer(unsupported, makeRequest(0U));
    EXPECT_TRUE(waitForReceived(unsupported, received_by_unsupported, reject));
    EXPECT_FALSE(received_by_unsupported.contains("\0\0\0\6\24"sv));

    // It was told that the piece is gone, so that holds even if the file comes back.
    createFileWithContents(path, std::string(TrBlockSize, '\0'));
    received.clear();
    sendFromPeer(asks, makeRequest(0U));
    EXPECT_TRUE(waitForReceived(asks, received, reject));
    EXPECT_FALSE(received.contains(dont_have));

    // the peer that wasn't told can still have it
    auto received_by_waiting = std::string{};
    receiveAtPeer(waits, received_by_waiting);
    EXPECT_FALSE(received_by_waiting.contains(dont_have));
    sendFromPeer(waits, makeRequest(0U));
    EXPECT_TRUE(waitForReceived(waits, received_by_waiting, "\0\0\100\11\7"sv)); // Piece
}

TEST_F(PeerMgrTest, peersAreToldOfAPieceThatItsNeighborTookBack)
{
    // The middle block ends piece 0 and starts piece 1.
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL, false, TrBlockSize * 3U / 2U, 2U);
    auto const told = connectPeer(download);
    auto const unsupported = connectPeer(download); // doesn't take lt_donthave
    auto const late = connectPeer(download); // sends its LTEP handshake after the loss
    for (auto const peer : { told, unsupported, late }) {
        // unchoked now, so that no rechoke sends anything between the messages below
        auto received = std::string{};
        sendFromPeer(peer, Interested);
        EXPECT_TRUE(waitForReceived(peer, received, Unchoke));
    }

    auto const n_named_test = [download] {
        return std::ranges::count(tr_peerMgrPeerStats(download), "TEST"sv, &tr_peer_stat::user_agent);
    };
    sendFromPeer(told, makeLtepHandshake("d1:md11:lt_donthavei7ee1:v4:TESTe"sv));
    sendFromPeer(unsupported, makeLtepHandshake("d1:v4:TESTe"sv));
    EXPECT_TRUE(waitForInSessionThread([&n_named_test] { return n_named_test() == 2; }, MaxWaitMsec));

    saveBlock(download, 0U, 0U);
    for (auto i = 0; i < 2; ++i) {
        // piece 0 is announced each time that it completes
        auto received = std::string{};
        saveBlock(download, 1U, 0U);
        EXPECT_TRUE(waitForReceived(told, received, Have0));
        EXPECT_FALSE(received.contains(makeLtepMessage(7U, Piece0)));

        // piece 1 fails its hash check and takes back the middle block
        received.clear();
        saveBlock(download, 2U, 1U);
        EXPECT_TRUE(waitForReceived(told, received, makeLtepMessage(7U, Piece0)));
        EXPECT_FALSE(received.contains(Have0));
        EXPECT_FALSE(blockingRunInSessionThread([download] { return download->has_piece(0U); }));
    }

    // A peer that couldn't be told at the time is told when it says that it takes lt_donthave.
    // It isn't told about piece 1, which we never announced.
    auto received = std::string{};
    sendFromPeer(late, makeLtepHandshake("d1:md11:lt_donthavei7eee"sv) + makeRequest(1U));
    auto const dont_have = makeLtepMessage(7U, Piece0);
    EXPECT_TRUE(waitForReceived(late, received, dont_have));
    received.erase(0U, received.find(dont_have) + std::size(dont_have));

    // another handshake doesn't repeat it
    sendFromPeer(
        late,
        makeLtepHandshake("d1:md11:lt_donthavei0eee"sv) + makeLtepHandshake("d1:md11:lt_donthavei7ee1:v4:TESTe"sv));
    EXPECT_TRUE(waitForInSessionThread([&n_named_test] { return n_named_test() == 3; }, MaxWaitMsec));
    saveBlock(download, 1U, 0U);
    EXPECT_TRUE(waitForReceived(late, received, Have0));
    EXPECT_TRUE(received.starts_with(Have0));

    // the peer that doesn't take lt_donthave is sent nothing between the announcements
    received.clear();
    EXPECT_TRUE(waitForReceived(unsupported, received, fmt::format("{0}{0}{0}", Have0)));
}

TEST_F(PeerMgrTcpTest, pexDoesNotOverrideAConnectedPeersUploadOnly)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(download, address);
    auto const remote = answerDial(download, listener);
    auto const info = tr::detail::tr_peerMgrKnownPeer(download, address);

    // a handshake without the key says that the peer is not upload-only
    sendFromPeer(remote, makeLtepHandshake("d1:v4:TESTe"sv));
    EXPECT_TRUE(waitForInSessionThread([&info] { return info->upload_only_hint().has_value(); }, MaxWaitMsec));

    blockingRunInSessionThread([download, &address, &info] {
        auto const pex = std::array{ tr_pex{ address, ADDED_F_UPLOAD_ONLY_FLAG } };
        EXPECT_EQ(1U, tr_peerMgrAddPex(download, TR_PEER_FROM_LPD, pex));
        EXPECT_FALSE(info->is_upload_only());
    });
}

TEST_F(PeerMgrTcpTest, trackerCountsDoNotOverrideAConnectedPeersUploadOnly)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL, true);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(download, address);
    auto const remote = answerDial(download, listener);
    auto const info = tr::detail::tr_peerMgrKnownPeer(download, address);

    // the tracker of a private torrent counts no downloaders
    auto const on_counts = [download] {
        download->swarm_is_all_upload_only_(download);
    };

    // the peer hasn't said yet
    blockingRunInSessionThread([&on_counts, &info] {
        on_counts();
        EXPECT_TRUE(info->is_upload_only());
    });

    // it has now
    sendFromPeer(remote, makeLtepHandshake("d11:upload_onlyi1ee"sv) + makeLtepMessage(UploadOnlyId, "\0"sv));
    EXPECT_TRUE(waitForInSessionThread([&info] { return !info->is_upload_only(); }, MaxWaitMsec));
    blockingRunInSessionThread([&on_counts, &info] {
        on_counts();
        EXPECT_FALSE(info->is_upload_only());
    });

    // it said so on a connection that has ended
    hangUp(remote);
    EXPECT_TRUE(waitForInSessionThread([download] { return peerCount(download) == 0U; }, MaxWaitMsec));
    blockingRunInSessionThread([&on_counts, &info] {
        on_counts();
        EXPECT_TRUE(info->is_upload_only());
    });
}

TEST_F(PeerMgrTcpTest, newerUploadOnlyOutlivesItsConnection)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const address = tr_socket_address{ *tr_address::from_string("127.0.0.1"), tr_port::from_host(6881) };
    auto const incoming = connectPeer(download);
    sendFromPeer(incoming, makeLtepHandshake("d1:pi6881e11:upload_onlyi1ee"sv));
    EXPECT_TRUE(waitForInSessionThread([&] { return isKnownUploadOnly(download, address); }, MaxWaitMsec));

    // we dial that peer at another port, where we once met a seed
    auto const [listener, other_address] = listenOnLoopback();
    dialPeer(download, other_address);
    auto const info = tr::detail::tr_peerMgrKnownPeer(download, other_address);
    blockingRunInSessionThread([&info] { info->set_seed(); });
    auto const dialed = answerDial(download, listener);

    // we keep the older connection because the peer made it
    sendFromPeer(dialed, makeLtepHandshake("d1:pi6881e11:upload_onlyi0ee"sv));
    EXPECT_TRUE(waitForInSessionThread([download] { return peerCount(download) == 1U; }, MaxWaitMsec));

    blockingRunInSessionThread([&] {
        EXPECT_FALSE(isKnownUploadOnly(download, address));

        // it is still the peer's own word
        auto const pex = std::array{ tr_pex{ address, ADDED_F_UPLOAD_ONLY_FLAG } };
        EXPECT_EQ(1U, tr_peerMgrAddPex(download, TR_PEER_FROM_LPD, pex));
        EXPECT_FALSE(isKnownUploadOnly(download, address));
    });
}

TEST_F(PeerMgrTcpTest, newerUploadOnlyReplacesTheOneFromADroppedConnection)
{
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(download, address);
    auto const dialed = answerDial(download, listener);
    sendFromPeer(dialed, makeLtepHandshake("d11:upload_onlyi1ee"sv));
    EXPECT_TRUE(waitForInSessionThread([&] { return isKnownUploadOnly(download, address); }, MaxWaitMsec));

    // a second connection to that peer: we keep it because the peer made it
    auto const incoming = connectPeer(download);
    sendFromPeer(incoming, makeLtepHandshake(fmt::format("d1:pi{}e11:upload_onlyi0ee", address.port().host())));
    EXPECT_TRUE(waitForInSessionThread([download] { return peerCount(download) == 1U; }, MaxWaitMsec));
    EXPECT_FALSE(blockingRunInSessionThread([&] { return isKnownUploadOnly(download, address); }));
}

TEST_F(PeerMgrTcpTest, seedRedialsAPeerThatIsNoLongerUploadOnly)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(seed, address);
    auto const remote = answerDial(seed, listener);
    auto const info = tr::detail::tr_peerMgrKnownPeer(seed, address);

    // the seed now remembers that it knows only upload-only peers
    static auto constexpr NoPieces = "\0\0\0\2\5\0"sv; // Bitfield
    sendFromPeer(remote, makeLtepHandshake("d11:upload_onlyi1ee"sv) + std::string{ NoPieces });
    EXPECT_TRUE(waitForInSessionThread([&info] { return info->seed_status().has_value(); }, MaxWaitMsec));
    EXPECT_TRUE(blockingRunInSessionThread([&info] { return info->is_upload_only(); }));
    EXPECT_EQ(dials({}), dialOrder());

    sendFromPeer(remote, makeLtepHandshake("d11:upload_onlyi0ee"sv));
    EXPECT_TRUE(waitForInSessionThread([&info] { return !info->is_upload_only(); }, MaxWaitMsec));
    expectRedial(seed, remote, address);
}

TEST_F(PeerMgrTcpTest, seedRedialsASeedThatLostAPiece)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto const [listener, address] = listenOnLoopback();
    dialPeer(seed, address);
    auto const remote = answerDial(seed, listener);
    auto const info = tr::detail::tr_peerMgrKnownPeer(seed, address);

    // our seed now remembers that it knows only upload-only peers
    sendFromPeer(remote, makeLtepHandshake("d1:v4:TESTe"sv) + std::string{ AllPieces });
    EXPECT_TRUE(waitForInSessionThread([&info] { return info->is_upload_only(); }, MaxWaitMsec));
    EXPECT_EQ(dials({}), dialOrder());

    sendFromPeer(remote, makeLtepMessage(DontHaveId, Piece0));
    EXPECT_TRUE(waitForInSessionThread([&info] { return !info->is_upload_only(); }, MaxWaitMsec));
    expectRedial(seed, remote, address);
}

TEST_F(PeerMgrTcpTest, tracksSwarmsWithPeersAcrossConnectDisconnectAndStop)
{
    auto* const tor_a = startTorrent("swarm-a", false, TR_PRI_NORMAL);
    auto* const tor_b = startTorrent("swarm-b", false, TR_PRI_NORMAL);
    EXPECT_EQ(0U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    auto const peer_a1 = connectPeer(tor_a);
    EXPECT_EQ(1U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    auto const peer_a2 = connectPeer(tor_a);
    EXPECT_EQ(1U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    [[maybe_unused]] auto const peer_b1 = connectPeer(tor_b);
    EXPECT_EQ(2U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    // tor_a still has a peer.
    hangUp(peer_a1);
    EXPECT_TRUE(waitForInSessionThread([tor_a] { return peerCount(tor_a) == 1U; }, MaxWaitMsec));
    EXPECT_EQ(2U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    // Stopping tor_b removes its peers.
    tr_torrentStop(tor_b);
    EXPECT_TRUE(waitForInSessionThread([tor_b] { return !tor_b->is_running(); }, MaxWaitMsec));
    EXPECT_EQ(1U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));

    // tor_a's last peer leaves.
    hangUp(peer_a2);
    EXPECT_TRUE(waitForInSessionThread([tor_a] { return peerCount(tor_a) == 0U; }, MaxWaitMsec));
    EXPECT_EQ(0U, tr::detail::tr_peerMgrSwarmsWithPeersCount(peerManager()));
}

TEST_F(PeerMgrTest, emptyCandidateListIsRebuiltAfterItsTtlOrWhenAPeerMayBeDialable)
{
    blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });

    auto* const seed = startTorrent("seed-empty", true, TR_PRI_NORMAL);
    auto* const paused_seed = startTorrent("seed-started", true, TR_PRI_NORMAL);
    tr_torrentStop(paused_seed);
    ASSERT_TRUE(waitForInSessionThread([paused_seed] { return !paused_seed->is_running(); }, MaxWaitMsec));

    blockingRunInSessionThread([this] {
        auto const base = tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager());

        // The first pulse builds an empty list, which starts the 4-pulse wait.
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(base + 1U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));

        // The next three pulses are inside the wait.
        for (auto i = 0U; i < 3U; ++i) {
            tr::detail::tr_peerMgrBandwidthPulse(peerManager());
            EXPECT_EQ(base + 1U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));
        }

        // The fifth pulse rebuilds.
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(base + 2U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));

        // Waiting again.
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(base + 2U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));
    });

    // A peer that is new to a running torrent ends the wait.
    blockingRunInSessionThread([this, seed] {
        auto const before = tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager());

        // A peer limit of 0 keeps the torrent from dialing the RFC 5737 peer added below.
        tr_torrentSetPeerLimit(seed, 0U);
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(before, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));

        auto const pex = std::array{ tr_pex{ nextAddress() } };
        EXPECT_EQ(1U, tr_peerMgrAddPex(seed, TR_PEER_FROM_PEX, pex));
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(before + 1U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));

        // A peer that is already known does not.
        EXPECT_EQ(1U, tr_peerMgrAddPex(seed, TR_PEER_FROM_PEX, pex));
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(before + 1U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));
    });

    // Starting a torrent ends the wait too.
    auto const before_start = blockingRunInSessionThread([this] {
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        return tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager());
    });
    tr_torrentStartNow(paused_seed);
    ASSERT_TRUE(waitForStart(paused_seed));
    blockingRunInSessionThread([this, before_start] {
        tr::detail::tr_peerMgrBandwidthPulse(peerManager());
        EXPECT_EQ(before_start + 1U, tr::detail::tr_peerMgrOutboundCandidateBuildCount(peerManager()));
    });
}

} // namespace
} // namespace tr::test
