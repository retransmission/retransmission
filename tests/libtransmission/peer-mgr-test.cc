// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstddef> // size_t
#include <cstdint>
#include <memory>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/peer-socket.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/torrent.h>
#include <libtransmission/tr-strbuf.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "test-fixtures.h"

namespace tr::test
{
namespace
{
auto constexpr MaxWaitMsec = 5000;

// How many dials a list holds, and how many of them torrents that aren't downloading keep
// when downloading torrents could fill the list.
auto constexpr ListSize = size_t{ 36U };
auto constexpr OthersShare = size_t{ 4U };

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
    void SetUp() override
    {
        SessionTest::SetUp();

        // The tests read the list of dials. Nothing is to be dialed.
        blockingRunInSessionThread([this] { tr::detail::tr_peerMgrStopBandwidthTimer(peerManager()); });
    }

    // Starts a one-block torrent of zeroes that has no trackers.
    [[nodiscard]] tr_torrent* startTorrent(std::string_view const name, bool const finished, tr_priority_t const priority)
    {
        auto const contents = std::string(TrBlockSize, '\0');
        if (finished) {
            createFileWithContents(tr_pathbuf{ tr_sessionGetDownloadDir(session_), '/', name }, contents);
        }

        auto const piece_hash = tr_sha1::digest(contents);
        auto info = tr_variant::Map{};
        info.try_emplace(TR_KEY_name, name);
        info.try_emplace(TR_KEY_length, TrBlockSize);
        info.try_emplace(TR_KEY_piece_length, TrBlockSize);
        info.try_emplace(TR_KEY_pieces, std::string{ reinterpret_cast<char const*>(piece_hash.data()), piece_hash.size() });
        auto metainfo = tr_variant::Map{};
        metainfo.try_emplace(TR_KEY_info, std::move(info));
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo(tr_variant_serde::benc().to_string(std::move(metainfo))));
        builder.set_paused(true);
        builder.set_bandwidth_priority(priority);

        auto* const tor = createTorrentAndWaitForVerifyDone(&builder);
        tr_torrentStartNow(tor);
        EXPECT_TRUE(waitFor(
            [tor]() {
                auto const lock = tor->unique_lock();
                return tor->is_running();
            },
            MaxWaitMsec));
        EXPECT_EQ(finished, tor->is_done());
        return tor;
    }

    // An address no other call returned.
    [[nodiscard]] tr_socket_address nextAddress()
    {
        return { *tr_address::from_string("192.0.2.1"), tr_port::from_host(next_port_++) };
    }

    // Tells `tor` about `n` peers that nobody has dialed.
    void addPeers(tr_torrent* const tor, size_t const n)
    {
        auto pex = std::vector<tr_pex>{};
        std::ranges::generate_n(std::back_inserter(pex), n, [this] { return tr_pex{ nextAddress() }; });
        blockingRunInSessionThread(
            [tor, &pex] { EXPECT_EQ(std::size(pex), tr_peerMgrAddPex(tor, TR_PEER_FROM_TRACKER, pex)); });
    }

    // The torrent of each dial a new list holds, the first to be dialed first.
    [[nodiscard]] std::vector<tr_torrent_id_t> dialOrder()
    {
        auto ids = std::vector<tr_torrent_id_t>{};
        blockingRunInSessionThread([this, &ids] {
            std::ranges::copy(
                std::views::keys(tr::detail::tr_peerMgrOutboundCandidates(peerManager())),
                std::back_inserter(ids));
        });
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
    uint16_t next_port_ = 1024U;
};

TEST_F(PeerMgrTest, downloadsAreDialedFirst)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_LOW);
    addPeers(seed, 3U);
    addPeers(download, 2U);

    EXPECT_EQ(dials({ { download, 2U }, { seed, 3U } }), dialOrder());
}

TEST_F(PeerMgrTest, seedsKeepAShareOfAListThatDownloadsCouldFill)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_LOW);
    addPeers(seed, ListSize + 1U);
    addPeers(download, ListSize + 1U);

    EXPECT_EQ(dials({ { download, ListSize - OthersShare }, { seed, OthersShare } }), dialOrder());
}

TEST_F(PeerMgrTest, seedsGetWhatDownloadsLeave)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    addPeers(seed, ListSize + 1U);
    addPeers(download, 3U);

    EXPECT_EQ(dials({ { download, 3U }, { seed, ListSize - 3U } }), dialOrder());
}

TEST_F(PeerMgrTest, downloadsGetWhatSeedsLeave)
{
    auto* const seed = startTorrent("seed", true, TR_PRI_NORMAL);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    addPeers(seed, OthersShare - 1U);
    addPeers(download, ListSize + 1U);

    EXPECT_EQ(dials({ { download, ListSize - OthersShare + 1U }, { seed, OthersShare - 1U } }), dialOrder());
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

TEST_F(PeerMgrTest, seedsAreNotListedWhileSocketsAreAllInUse)
{
    static auto constexpr PeerLimit = uint16_t{ 20U };

    auto* const seed = startTorrent("seed", true, TR_PRI_HIGH);
    auto* const download = startTorrent("download", false, TR_PRI_NORMAL);
    addPeers(seed, ListSize + 1U);
    addPeers(download, 2U);

    blockingRunInSessionThread([this] { tr_sessionSetPeerLimit(session_, PeerLimit); });
    auto sockets = std::vector<std::unique_ptr<IdleSocket>>{};
    std::ranges::generate_n(std::back_inserter(sockets), PeerLimit, [this] {
        return std::make_unique<IdleSocket>(nextAddress());
    });
    EXPECT_EQ(dials({ { download, 2U } }), dialOrder());

    sockets.clear();
    EXPECT_EQ(dials({ { download, 2U }, { seed, ListSize - 2U } }), dialOrder());
}

} // namespace
} // namespace tr::test
