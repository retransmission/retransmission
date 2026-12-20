// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef> // std::byte, size_t
#include <cstdint>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#define LIBTRANSMISSION_ANNOUNCER_MODULE

#include <libtransmission/announcer-common.h>
#include <libtransmission/announcer.h>
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/transmission.h>
#include <libtransmission/types.h>

#include "test-fixtures.h"

using AnnouncerTest = ::tr::test::TransmissionTest;

using namespace std::literals;

static char const* const LogName = "LogName";

TEST_F(AnnouncerTest, parseHttpAnnounceResponseNoPeers)
{
    // clang-format off
    auto constexpr NoPeers =
        "d"
            "8:complete" "i3e"
            "10:downloaded" "i2e"
            "10:incomplete" "i0e"
            "8:interval" "i1803e"
            "12:min interval" "i1800e"
            "5:peers" "0:"
            "11:external ip" "4:\x01\x02\x03\x04"
        "e"sv;
    // clang-format on

    auto response = tr_announce_response{};
    tr_announcerParseHttpAnnounceResponse(response, NoPeers, LogName);
    EXPECT_EQ(1803, response.interval);
    EXPECT_EQ(1800, response.min_interval);
    EXPECT_EQ(3, response.seeders);
    EXPECT_EQ(0, response.leechers);
    EXPECT_EQ(2, response.downloads);
    auto addr = tr_address::from_string("1.2.3.4");
    ASSERT_TRUE(addr.has_value());
    EXPECT_EQ(*addr, response.external_ip);
    EXPECT_EQ(0U, std::size(response.pex));
    EXPECT_EQ(0U, std::size(response.pex6));
    EXPECT_EQ(""sv, response.errmsg);
    EXPECT_EQ(""sv, response.warning);
}

TEST_F(AnnouncerTest, parseHttpAnnounceResponsePexCompact)
{
    // clang-format off
    auto constexpr IPv4Peers =
        "d"
            "8:complete" "i3e"
            "10:downloaded" "i2e"
            "10:incomplete" "i0e"
            "8:interval" "i1803e"
            "12:min interval" "i1800e"
            "5:peers"
            "6:\x7F\x00\x00\x01\xfc\x27"
        "e"sv;
    // clang-format on

    auto response = tr_announce_response{};
    tr_announcerParseHttpAnnounceResponse(response, IPv4Peers, LogName);
    EXPECT_EQ(1803, response.interval);
    EXPECT_EQ(1800, response.min_interval);
    EXPECT_EQ(3, response.seeders);
    EXPECT_EQ(0, response.leechers);
    EXPECT_EQ(2, response.downloads);
    EXPECT_EQ(""sv, response.errmsg);
    EXPECT_EQ(""sv, response.warning);
    EXPECT_EQ(1U, std::size(response.pex));
    EXPECT_EQ(0U, std::size(response.pex6));

    if (std::size(response.pex) == 1) {
        EXPECT_EQ("127.0.0.1:64551"sv, response.pex[0].display_name());
    }
}

TEST_F(AnnouncerTest, parseHttpAnnounceResponsePexList)
{
    // clang-format off
    auto constexpr IPv4Peers =
        "d"
            "8:complete" "i3e"
            "10:downloaded" "i2e"
            "10:incomplete" "i0e"
            "8:interval" "i1803e"
            "12:min interval" "i1800e"
            "5:peers"
            "l"
                "d"
                    "7:peer id" "20:-TR300Z-0123456789AB"
                    "2:ip" "7:8.8.4.4"
                    "4:port" "i53e"
                "e"
            "e"
        "e"sv;
    // clang-format on

    auto response = tr_announce_response{};
    tr_announcerParseHttpAnnounceResponse(response, IPv4Peers, LogName);
    EXPECT_EQ(1803, response.interval);
    EXPECT_EQ(1800, response.min_interval);
    EXPECT_EQ(3, response.seeders);
    EXPECT_EQ(0, response.leechers);
    EXPECT_EQ(2, response.downloads);
    EXPECT_EQ(""sv, response.errmsg);
    EXPECT_EQ(""sv, response.warning);
    EXPECT_EQ(1U, std::size(response.pex));
    EXPECT_EQ(0U, std::size(response.pex6));

    if (std::size(response.pex) == 1) {
        EXPECT_EQ("8.8.4.4:53"sv, response.pex[0].display_name());
    }
}

TEST_F(AnnouncerTest, parseHttpAnnounceResponseFailureReason)
{
    // clang-format off
    auto constexpr NoPeers =
        "d"
            "8:complete" "i3e"
            "14:failure reason" "6:foobar"
            "10:downloaded" "i2e"
            "10:incomplete" "i0e"
            "8:interval" "i1803e"
            "12:min interval" "i1800e"
            "5:peers" "0:"
        "e"sv;
    // clang-format on

    auto response = tr_announce_response{};
    tr_announcerParseHttpAnnounceResponse(response, NoPeers, LogName);
    EXPECT_EQ(1803, response.interval);
    EXPECT_EQ(1800, response.min_interval);
    EXPECT_EQ(3, response.seeders);
    EXPECT_EQ(0, response.leechers);
    EXPECT_EQ(2, response.downloads);
    EXPECT_EQ(0U, std::size(response.pex));
    EXPECT_EQ(0U, std::size(response.pex6));
    EXPECT_EQ("foobar"sv, response.errmsg);
    EXPECT_EQ(""sv, response.warning);
}

TEST_F(AnnouncerTest, parseHttpScrapeResponseMulti)
{
    // clang-format off
    auto constexpr ResponseBenc =
        "d"
            "5:files"
            "d"
                "20:aaaaaaaaaaaaaaaaaaaa"
                "d"
                    "8:complete" "i1e"
                    "10:incomplete" "i2e"
                    "10:downloaded" "i3e"
                "e"

                "20:bbbbbbbbbbbbbbbbbbbb"
                "d"
                    "8:complete" "i4e"
                    "10:incomplete" "i5e"
                    "10:downloaded" "i6e"
                "e"

                "20:cccccccccccccccccccc"
                "d"
                    "8:complete" "i7e"
                    "10:incomplete" "i8e"
                    "10:downloaded" "i9e"
                "e"
            "e"
        "e"sv;
    // clang-format on

    auto response = tr_scrape_response{};
    std::fill_n(std::data(response.rows[0].info_hash), std::size(response.rows[0].info_hash), std::byte{ 'a' });
    std::fill_n(std::data(response.rows[1].info_hash), std::size(response.rows[1].info_hash), std::byte{ 'b' });
    std::fill_n(std::data(response.rows[2].info_hash), std::size(response.rows[2].info_hash), std::byte{ 'c' });
    response.row_count = 3U;
    tr_announcerParseHttpScrapeResponse(response, ResponseBenc, LogName);

    EXPECT_EQ(1, response.rows[0].seeders);
    EXPECT_EQ(2, response.rows[0].leechers);
    EXPECT_EQ(3, response.rows[0].downloads);

    EXPECT_EQ(4, response.rows[1].seeders);
    EXPECT_EQ(5, response.rows[1].leechers);
    EXPECT_EQ(6, response.rows[1].downloads);

    EXPECT_EQ(7, response.rows[2].seeders);
    EXPECT_EQ(8, response.rows[2].leechers);
    EXPECT_EQ(9, response.rows[2].downloads);
}

TEST_F(AnnouncerTest, parseHttpScrapeResponseMultiWithUnexpected)
{
    // clang-format off
    auto constexpr ResponseBenc =
        "d"
            "5:files"
            "d"
                "20:aaaaaaaaaaaaaaaaaaaa"
                "d"
                    "8:complete" "i1e"
                    "10:incomplete" "i2e"
                    "10:downloaded" "i3e"
                "e"

                "20:bbbbbbbbbbbbbbbbbbbb"
                "d"
                    "8:complete" "i4e"
                    "10:incomplete" "i5e"
                    "10:downloaded" "i6e"
                "e"

                "20:cccccccccccccccccccc"
                "d"
                    "8:complete" "i7e"
                    "10:incomplete" "i8e"
                    "10:downloaded" "i9e"
                "e"

                "20:dddddddddddddddddddd"
                "d"
                    "8:complete" "i7e"
                    "10:incomplete" "i8e"
                    "10:downloaded" "i9e"
                "e"
            "e"
        "e"sv;
    // clang-format on

    auto response = tr_scrape_response{};
    std::fill_n(std::data(response.rows[0].info_hash), std::size(response.rows[0].info_hash), std::byte{ 'a' });
    std::fill_n(std::data(response.rows[1].info_hash), std::size(response.rows[1].info_hash), std::byte{ 'b' });
    std::fill_n(std::data(response.rows[2].info_hash), std::size(response.rows[2].info_hash), std::byte{ 'c' });
    response.row_count = 3U;
    tr_announcerParseHttpScrapeResponse(response, ResponseBenc, LogName);

    EXPECT_EQ(1, response.rows[0].seeders);
    EXPECT_EQ(2, response.rows[0].leechers);
    EXPECT_EQ(3, response.rows[0].downloads);

    EXPECT_EQ(4, response.rows[1].seeders);
    EXPECT_EQ(5, response.rows[1].leechers);
    EXPECT_EQ(6, response.rows[1].downloads);

    EXPECT_EQ(7, response.rows[2].seeders);
    EXPECT_EQ(8, response.rows[2].leechers);
    EXPECT_EQ(9, response.rows[2].downloads);
}

TEST_F(AnnouncerTest, parseHttpScrapeResponseMultiWithMissing)
{
    // clang-format off
    auto constexpr ResponseBenc =
        "d"
            "5:files"
            "d"
                "20:aaaaaaaaaaaaaaaaaaaa"
                "d"
                    "8:complete" "i1e"
                    "10:incomplete" "i2e"
                    "10:downloaded" "i3e"
                "e"

                "20:cccccccccccccccccccc"
                "d"
                    "8:complete" "i7e"
                    "10:incomplete" "i8e"
                    "10:downloaded" "i9e"
                "e"
            "e"
        "e"sv;
    // clang-format on

    auto response = tr_scrape_response{};
    std::fill_n(std::data(response.rows[0].info_hash), std::size(response.rows[0].info_hash), std::byte{ 'a' });
    std::fill_n(std::data(response.rows[1].info_hash), std::size(response.rows[1].info_hash), std::byte{ 'b' });
    std::fill_n(std::data(response.rows[2].info_hash), std::size(response.rows[2].info_hash), std::byte{ 'c' });
    response.row_count = 3U;
    tr_announcerParseHttpScrapeResponse(response, ResponseBenc, LogName);

    EXPECT_EQ(1, response.rows[0].seeders);
    EXPECT_EQ(2, response.rows[0].leechers);
    EXPECT_EQ(3, response.rows[0].downloads);

    EXPECT_EQ(std::nullopt, response.rows[1].seeders);
    EXPECT_EQ(std::nullopt, response.rows[1].leechers);
    EXPECT_EQ(std::nullopt, response.rows[1].downloads);

    EXPECT_EQ(7, response.rows[2].seeders);
    EXPECT_EQ(8, response.rows[2].leechers);
    EXPECT_EQ(9, response.rows[2].downloads);
}

// --- TRYING ORDER

namespace
{
// advancing a fresh tr_tracker_trying_order n_trackers times walks the
// full trying order once; collect it for asserting on later laps
[[nodiscard]] std::vector<size_t> advanceFullLap(tr_tracker_trying_order& order, size_t n_trackers)
{
    auto lap = std::vector<size_t>{};
    lap.reserve(n_trackers);

    for (size_t i = 0; i < n_trackers; ++i) {
        auto const current = order.advance();
        assert(current.has_value());
        lap.push_back(*current);
    }

    return lap;
}
} // namespace

TEST_F(AnnouncerTest, tryingOrderVisitsEveryTrackerOncePerLap)
{
    static auto constexpr TrackerCount = size_t{ 5 };
    auto order = tr_tracker_trying_order{ TrackerCount };

    // no tracker is current until the first advance()
    EXPECT_EQ(std::nullopt, order.current());

    // one lap visits each tracker exactly once...
    auto const lap = advanceFullLap(order, TrackerCount);
    EXPECT_EQ(TrackerCount, std::size(std::set<size_t>{ std::begin(lap), std::end(lap) }));
    for (auto const idx : lap) {
        EXPECT_LT(idx, TrackerCount);
    }

    // ...and the next lap repeats the same order
    EXPECT_EQ(lap, advanceFullLap(order, TrackerCount));
}

TEST_F(AnnouncerTest, tryingOrderIsShuffled)
{
    static auto constexpr TrackerCount = size_t{ 6 };

    auto distinct_orders = std::set<std::vector<size_t>>{};
    for (auto i = 0U; i < 32U; ++i) {
        auto order = tr_tracker_trying_order{ TrackerCount };
        distinct_orders.insert(advanceFullLap(order, TrackerCount));
    }

    // a fixed start-at-the-first-tracker order would collapse
    // all 32 orders into a single entry
    EXPECT_GT(std::size(distinct_orders), 1U);
}

TEST_F(AnnouncerTest, tryingOrderPromoteMovesCurrentToFront)
{
    static auto constexpr TrackerCount = size_t{ 5 };
    auto order = tr_tracker_trying_order{ TrackerCount };
    auto const lap = advanceFullLap(order, TrackerCount);

    // walk into the second lap, to the second tracker in the order
    order.advance();
    order.advance();
    EXPECT_EQ(lap[1], order.current());

    // promoting keeps it current...
    order.promote_current();
    EXPECT_EQ(lap[1], order.current());

    // ...and the rest of the order now follows it
    auto const expected = std::vector<size_t>{ lap[0], lap[2], lap[3], lap[4], lap[1] };
    EXPECT_EQ(expected, advanceFullLap(order, TrackerCount));
}

TEST_F(AnnouncerTest, tryingOrderSetCurrent)
{
    static auto constexpr TrackerCount = size_t{ 4 };
    auto order = tr_tracker_trying_order{ TrackerCount };
    auto const lap = advanceFullLap(order, TrackerCount);

    // selecting a tracker by index leaves the trying order unchanged
    order.set_current(lap[2]);
    EXPECT_EQ(lap[2], order.current());
    EXPECT_EQ(lap[3], order.advance());

    // nullopt unsets the current tracker, and advancing
    // from there restarts at the front of the order
    order.set_current(std::nullopt);
    EXPECT_EQ(std::nullopt, order.current());
    EXPECT_EQ(lap[0], order.advance());
}

TEST_F(AnnouncerTest, tryingOrderEmpty)
{
    auto order = tr_tracker_trying_order{ 0U };

    EXPECT_EQ(std::nullopt, order.current());
    EXPECT_EQ(std::nullopt, order.advance());

    order.promote_current();
    order.set_current(std::nullopt);
    EXPECT_EQ(std::nullopt, order.current());
}

// --- TIER STATE

namespace
{
// Keeps the announces and scrapes the announcer sends, for a test to answer. Session thread only.
class FakeTrackerUdp final : public tr_announcer_udp
{
public:
    struct Announce {
        tr_announce_request request;
        tr_announce_response_func on_response;
    };

    void announce(tr_announce_request const& request, tr_announce_response_func on_response) override
    {
        announces.push_back({ .request = request, .on_response = std::move(on_response) });
    }

    void scrape(tr_scrape_request const& /*request*/, tr_scrape_response_func /*on_response*/) override
    {
        ++scrape_count;
    }

    void upkeep() override
    {
    }

    [[nodiscard]] bool handle_message(
        uint8_t const* /*msg*/,
        size_t /*msglen*/,
        sockaddr const* /*from*/,
        socklen_t /*fromlen*/) override
    {
        return false;
    }

    [[nodiscard]] bool is_idle() const noexcept override
    {
        return true;
    }

    std::vector<Announce> announces;
    size_t scrape_count = 0U;
};

class AnnouncerTierTest : public ::tr::test::SessionTest
{
protected:
    void SetUp() override
    {
        // An unanswered scrape holds back its tier's announces.
        // Paused torrents aren't scraped then, nor are tiers that never announced successfully.
        settings().insert_or_assign(TR_KEY_scrape_paused_torrents_enabled, false);
        SessionTest::SetUp();
        blockingRunInSessionThread([this] { announcer() = tr_announcer::create(session_, tracker_); });
    }

    // A started torrent whose one tracker is tracker_.
    [[nodiscard]] tr_torrent* startTorrent()
    {
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo_from_magnet_link(
            "magnet:?xt=urn:btih:fa5794674a18241bec985ddc3390e3cb171345e4&tr=udp%3A%2F%2Ftracker.invalid%3A6969%2Fannounce"));
        builder.set_paused(true);
        auto* const tor = tr_torrentNew(&builder, nullptr);
        EXPECT_NE(nullptr, tor);
        tr_torrentStartNow(tor);
        return tor;
    }

    [[nodiscard]] bool waitForAnnounceCount(size_t const n)
    {
        return waitForInSessionThread([this, n] { return std::size(tracker_.announces) == n; }, 5000);
    }

    // Answers announce `index` with a tracker error. Session thread only.
    void answerWithError(size_t const index, std::string_view const errmsg)
    {
        auto const& [request, on_response] = tracker_.announces.at(index);
        auto response = tr_announce_response{};
        response.info_hash = request.info_hash;
        response.did_connect = true;
        response.errmsg = errmsg;
        on_response(response);
    }

    FakeTrackerUdp tracker_;
};
} // namespace

// A tracker that doesn't know the torrent isn't asked again,
// so it isn't shown as queued to be asked.
TEST_F(AnnouncerTierTest, unregisteredTorrentIsNotQueued)
{
    auto const* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        answerWithError(0U, "Unregistered torrent"sv);

        auto const view = tr_announcerTracker(tor, 0U);
        EXPECT_EQ(TR_TRACKER_INACTIVE, view.announceState);
        EXPECT_EQ(0, view.nextAnnounceTime);
        EXPECT_TRUE(view.hasAnnounced);
        EXPECT_FALSE(view.lastAnnounceSucceeded);
        EXPECT_FALSE(view.lastAnnounceTimedOut);
        EXPECT_EQ("Unregistered torrent"sv, std::string_view{ std::data(view.lastAnnounceResult) });

        announcer()->upkeep();
        EXPECT_EQ(1U, std::size(tracker_.announces));
    });
}

// A manual reannounce, a stop, and a start each still ask the tracker.
TEST_F(AnnouncerTierTest, unregisteredTorrentStillAnnouncesNewEvents)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        answerWithError(0U, "Torrent not registered"sv);
        tr_announcerManualAnnounce(tor);
        EXPECT_EQ(TR_TRACKER_QUEUED, tr_announcerTracker(tor, 0U).announceState);

        announcer()->upkeep();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        EXPECT_EQ(TR_ANNOUNCE_EVENT_NONE, tracker_.announces[1].request.event);
        EXPECT_EQ(TR_TRACKER_ACTIVE, tr_announcerTracker(tor, 0U).announceState);
        answerWithError(1U, "Torrent not registered"sv);
        EXPECT_EQ(TR_TRACKER_INACTIVE, tr_announcerTracker(tor, 0U).announceState);
    });

    tr_torrentStop(tor);
    ASSERT_TRUE(waitForAnnounceCount(3U));
    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces[2].request.event);
        answerWithError(2U, "Torrent not registered"sv);
    });

    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForAnnounceCount(4U));
    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, tracker_.announces[3].request.event);
        EXPECT_EQ(0U, tracker_.scrape_count);
    });
}
