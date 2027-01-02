// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef> // std::byte, size_t
#include <cstdint>
#include <ctime>
#include <optional>
#include <set>
#include <span>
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
#include <libtransmission/utils.h>

#include "session-fixtures.h"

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

    struct Scrape {
        tr_scrape_request request;
        tr_scrape_response_func on_response;
    };

    void scrape(tr_scrape_request const& request, tr_scrape_response_func on_response) override
    {
        scrapes.push_back({ .request = request, .on_response = std::move(on_response) });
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

    void reset_connections() noexcept override
    {
    }

    std::vector<Announce> announces;
    std::vector<Scrape> scrapes;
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

    // A torrent whose "stopped", announce 1, waits for its answer. nullptr on failure.
    [[nodiscard]] tr_torrent* startAndStopTorrent()
    {
        auto* const tor = startTorrent();
        if (!waitForAnnounceCount(1U)) {
            return nullptr;
        }

        session_->run_in_session_thread([this, tor] {
            answerWithSuccess(0U); // its counts keep a scrape from holding back the next announce
            tor->stop_now();
        });
        return waitForAnnounceCount(2U) ? tor : nullptr;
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

    // Answers announce `index` as a fetch that a binding change ended. Session thread only.
    void answerCancelled(size_t const index)
    {
        auto const& [request, on_response] = tracker_.announces.at(index);
        auto response = tr_announce_response{};
        response.info_hash = request.info_hash;
        response.cancelled = true;
        on_response(response);
    }

    // Answers announce `index` with an empty reply from the tracker. Session thread only.
    void answerConnected(size_t const index)
    {
        auto const& [request, on_response] = tracker_.announces.at(index);
        auto response = tr_announce_response{};
        response.info_hash = request.info_hash;
        response.did_connect = true;
        on_response(response);
    }

    // Answers announce `index` with an empty peer list. Session thread only.
    void answerWithSuccess(size_t const index, std::string_view const warning = {})
    {
        auto const& [request, on_response] = tracker_.announces.at(index);
        auto response = tr_announce_response{};
        response.info_hash = request.info_hash;
        response.did_connect = true;
        response.interval = 1800;
        response.tracker_id = "id-to-send-back";
        response.warning = warning;
        // a full set of counts means no separate scrape is due
        response.seeders = 1;
        response.leechers = 1;
        response.downloads = 1;
        on_response(response);
    }

    FakeTrackerUdp tracker_;
};
} // namespace

// A flushed "stopped" reports the traffic so far, and the next announce counts from there.
// Its answer can be lost with the old binding after the tracker got it, so a failure
// gives the traffic back to nobody.
TEST_F(AnnouncerTierTest, failedFlushedStopIsNotCountedAgain)
{
    static auto constexpr Uploaded = uint32_t{ 12345U };

    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        tr_announcerAddBytes(tor, TR_ANN_UP, Uploaded);
        announcer()->leave_binding();

        ASSERT_EQ(2U, std::size(tracker_.announces));
        auto const& [stop, on_response] = tracker_.announces.at(1U);
        EXPECT_EQ(Uploaded, stop.up);
        auto unanswered = tr_announce_response{};
        unanswered.info_hash = stop.info_hash;
        on_response(unanswered);

        announcer()->upkeep();
    });

    ASSERT_TRUE(waitForAnnounceCount(3U));
    blockingRunInSessionThread([&] { EXPECT_EQ(0U, tracker_.announces.at(2U).request.up); });
}

// A flush is the last chance to send a "stopped" over the current binding,
// so neither an announce in flight nor a queued "completed" may hold it back.
TEST_F(AnnouncerTierTest, flushSendsStopWhileStartIsInFlight)
{
    (void)startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        ASSERT_EQ(2U, std::size(tracker_.announces));
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces.at(1U).request.event);
    });
}

TEST_F(AnnouncerTierTest, flushSendsStopAheadOfQueuedCompleted)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        tr_announcerTorrentCompleted(tor);
        announcer()->leave_binding();

        ASSERT_EQ(2U, std::size(tracker_.announces));
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces.at(1U).request.event);
    });
}

// The interface change ended this announce, so its failure says nothing about
// the tracker: no penalty, and the new binding announces at once.
TEST_F(AnnouncerTierTest, announceEndedByBindingChangeRunsAgainAtOnce)
{
    (void)startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        answerCancelled(0U);
    });

    // the flushed "stopped", then "started" again
    ASSERT_TRUE(waitForAnnounceCount(3U));
    blockingRunInSessionThread([&] { EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, tracker_.announces.at(2U).request.event); });
}

// From the new binding, this "stopped" would tell the tracker that both
// addresses are the same peer.
TEST_F(AnnouncerTierTest, stoppedEndedByBindingChangeIsNotSentAgain)
{
    ASSERT_NE(nullptr, startAndStopTorrent());

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces.at(1U).request.event);
        answerCancelled(1U);
    });

    // upkeep() would send a queued event within 500 msec
    EXPECT_FALSE(waitForInSessionThread([this] { return std::size(tracker_.announces) > 2U; }, 2000));
}

// The change lets a "stopped" in flight finish, so its answer can come after it.
// The address in that answer is the old binding's.
TEST_F(AnnouncerTierTest, lateStoppedAnswerDoesNotSetTheGlobalAddress)
{
    auto const external_ip = tr_address::from_string("1.2.3.4"sv);
    ASSERT_TRUE(external_ip);

    ASSERT_NE(nullptr, startAndStopTorrent());

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        auto const& [request, on_response] = tracker_.announces.at(1U);
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, request.event);
        auto response = tr_announce_response{};
        response.info_hash = request.info_hash;
        response.did_connect = true;
        response.external_ip = external_ip;
        on_response(response);

        EXPECT_NE(external_ip, session_->global_address(TR_AF_INET));
    });
}

TEST_F(AnnouncerTierTest, stoppedThatFailsAfterBindingChangeIsNotSentAgain)
{
    auto* const tor = startAndStopTorrent();
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces.at(1U).request.event);
        answerWithError(1U, "Some tracker error"sv);

        // a queued retry would go out ahead of the "started"
        tr_torrentStartNow(tor);
    });
    ASSERT_TRUE(waitForAnnounceCount(3U));
    blockingRunInSessionThread([&] { EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, tracker_.announces.at(2U).request.event); });
}

// Nor does closing the session send another.
TEST_F(AnnouncerTierTest, stoppedEndedByBindingChangeIsNotSentAgainAtShutdown)
{
    ASSERT_NE(nullptr, startAndStopTorrent());

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();
        answerCancelled(1U);

        announcer()->startShutdown();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

// The "stopped" can still wait for its answer when the session closes.
TEST_F(AnnouncerTierTest, stoppedInFlightAtBindingChangeIsNotSentAgainAtShutdown)
{
    ASSERT_NE(nullptr, startAndStopTorrent());

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();

        announcer()->startShutdown();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

// The old binding's "stopped" ended what this answer says has started.
TEST_F(AnnouncerTierTest, lateStartedAnswerSendsNoStoppedAtShutdown)
{
    (void)startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        answerWithSuccess(0U);

        announcer()->startShutdown();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

// Removing a paused torrent stops it again.
TEST_F(AnnouncerTierTest, pausedTorrentSendsNoStoppedAfterBindingChange)
{
    auto* const tor = startAndStopTorrent();
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        answerWithSuccess(1U);
        announcer()->leave_binding();

        tor->stop_now();
        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

TEST_F(AnnouncerTierTest, completedEndedByBindingChangeIsNotSentAgainWhilePaused)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));
    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        tr_announcerTorrentCompleted(tor);
    });
    ASSERT_TRUE(waitForAnnounceCount(2U));

    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_COMPLETED, tracker_.announces.at(1U).request.event);
        tor->stop_now();
        announcer()->leave_binding(); // sends the "stopped"
        answerCancelled(1U);

        announcer()->upkeep();
        EXPECT_EQ(3U, std::size(tracker_.announces));
    });
}

TEST_F(AnnouncerTierTest, startedThatFailsAfterBindingChangeIsNotSentAgainWhilePaused)
{
    auto* const tor = startTorrent();
    // the retry goes to the tier's other tracker, at once
    ASSERT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\nudp://backup.invalid:6969/announce"));
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, tracker_.announces.at(0U).request.event);
        tor->stop_now();
        announcer()->leave_binding(); // sends the "stopped"
        answerWithError(0U, "Some tracker error"sv);

        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

// A paused torrent can still have a "completed" to retry.
TEST_F(AnnouncerTierTest, bindingChangeDropsWhatAPausedTorrentHasQueued)
{
    auto* const tor = startAndStopTorrent();
    ASSERT_NE(nullptr, tor);

    blockingRunInSessionThread([&] {
        answerWithSuccess(1U);
        tr_announcerTorrentCompleted(tor);
        announcer()->leave_binding();

        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

TEST_F(AnnouncerTierTest, scrapeEndedByBindingChangeRunsAgainAtOnce)
{
    (void)startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    // an answered "started" makes the tier scrape
    blockingRunInSessionThread([&] { answerConnected(0U); });
    ASSERT_TRUE(waitForInSessionThread([this] { return std::size(tracker_.scrapes) == 1U; }, 15000));

    blockingRunInSessionThread([&] {
        auto const& [request, on_response] = tracker_.scrapes.at(0U);
        auto response = tr_scrape_response{};
        response.scrape_url = request.scrape_url;
        response.row_count = 1;
        response.rows[0].info_hash = request.info_hash[0];
        response.cancelled = true;
        on_response(response);
    });

    EXPECT_TRUE(waitForInSessionThread([this] { return std::size(tracker_.scrapes) == 2U; }, 5000));
}

// Only a request that the change ended says nothing about the tracker.
TEST_F(AnnouncerTierTest, trackerErrorAfterBindingChangeIsReported)
{
    auto const* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        announcer()->leave_binding();
        answerWithError(0U, "Some tracker error"sv);

        auto const view = tr_announcerTracker(tor, 0U);
        EXPECT_EQ("Some tracker error"sv, std::string_view{ std::data(view.lastAnnounceResult) });
    });
}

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
        EXPECT_TRUE(std::empty(tracker_.scrapes));
    });
}

// A tracker kept through an edit of the tracker list keeps its schedule, the bytes
// to report, and its tracker id; a tracker new to the list is told the torrent started.
TEST_F(AnnouncerTierTest, trackerEditKeepsAnnouncing)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    auto next_announce = time_t{};
    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        tr_announcerAddBytes(tor, TR_ANN_UP, 1000U);
        next_announce = tr_announcerTracker(tor, 0U).nextAnnounceTime;
        EXPECT_NE(0, next_announce);
    });

    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\n\nudp://added.invalid:6969/announce"));
    ASSERT_TRUE(waitForAnnounceCount(2U));

    blockingRunInSessionThread([&] {
        auto const kept = tr_announcerTracker(tor, 0U);
        EXPECT_EQ(TR_TRACKER_WAITING, kept.announceState);
        EXPECT_EQ(next_announce, kept.nextAnnounceTime);
        EXPECT_TRUE(kept.lastAnnounceSucceeded);

        auto const& added = tracker_.announces[1].request;
        EXPECT_EQ("udp://added.invalid:6969/announce"sv, added.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, added.event);

        answerWithSuccess(1U);
        tr_announcerManualAnnounce(tor);
        announcer()->upkeep();
        ASSERT_EQ(4U, std::size(tracker_.announces));
        for (auto const& [request, on_response] : std::span{ tracker_.announces }.subspan(2U)) {
            EXPECT_EQ(TR_ANNOUNCE_EVENT_NONE, request.event);
            if (request.announce_url.sv() == "udp://tracker.invalid:6969/announce"sv) {
                EXPECT_EQ(1000U, request.up);
                EXPECT_EQ("id-to-send-back"sv, request.tracker_id);
            }
        }
    });
}

// A tier whose tracker is removed asks its next tracker right away,
// with the bytes it has yet to report.
TEST_F(AnnouncerTierTest, trackerEditKeepsTierWhoseTrackerIsRemoved)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        tr_announcerAddBytes(tor, TR_ANN_UP, 1000U);
    });

    // give the tier a second tracker, then remove the one it is talking to
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\nudp://backup.invalid:6969/announce"));
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://backup.invalid:6969/announce"));

    blockingRunInSessionThread([&] {
        announcer()->upkeep();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        auto const& request = tracker_.announces[1].request;
        EXPECT_EQ("udp://backup.invalid:6969/announce"sv, request.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_NONE, request.event);
        EXPECT_EQ(1000U, request.up);
    });
}

// An announce still in flight to a removed tracker finishes before the tier
// sends its next announce to its next tracker.
TEST_F(AnnouncerTierTest, trackerEditWaitsForAnnounceInFlightToRemovedTracker)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));
    blockingRunInSessionThread([&] { tr_announcerManualAnnounce(tor); });

    // give the tier a second tracker, then remove the one it is talking to
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\nudp://backup.invalid:6969/announce"));
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://backup.invalid:6969/announce"));

    blockingRunInSessionThread([&] {
        announcer()->upkeep();
        EXPECT_EQ(1U, std::size(tracker_.announces));

        answerWithSuccess(0U);
        announcer()->upkeep();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        auto const& request = tracker_.announces[1].request;
        EXPECT_EQ("udp://backup.invalid:6969/announce"sv, request.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, request.event);

        // the manual announce queued behind it would only have repeated it
        answerWithSuccess(1U);
        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.announces));
    });
}

// The answer to an announce in flight to a tracker that an edit removes is not credited
// to the tracker the tier moves on to, which is asked as soon as that answer arrives.
TEST_F(AnnouncerTierTest, trackerEditResendsAnnounceInFlightToRemovedTracker)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    // give the tier a second tracker, then remove the one it is talking to
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\nudp://backup.invalid:6969/announce"));
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://backup.invalid:6969/announce"));

    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        EXPECT_EQ(-1, tr_announcerTracker(tor, 0U).seederCount);

        announcer()->upkeep();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        auto const& request = tracker_.announces[1].request;
        EXPECT_EQ("udp://backup.invalid:6969/announce"sv, request.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, request.event);
        EXPECT_TRUE(std::empty(request.tracker_id));
    });
}

// A torrent stopped while an announce is in flight to a tracker that an edit removes
// sends the tracker the tier moves on to only its "stopped".
TEST_F(AnnouncerTierTest, trackerEditThenStopSendsOnlyStopToNextTracker)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    // give the tier a second tracker, then remove the one it is talking to
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\nudp://backup.invalid:6969/announce"));
    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://backup.invalid:6969/announce"));
    tr_torrentStop(tor);
    ASSERT_TRUE(waitForInSessionThread([tor] { return !tor->is_running(); }, 5000));

    blockingRunInSessionThread([&] {
        answerWithSuccess(0U);
        announcer()->upkeep();
        ASSERT_EQ(2U, std::size(tracker_.announces));
        auto const& request = tracker_.announces[1].request;
        EXPECT_EQ("udp://backup.invalid:6969/announce"sv, request.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, request.event);
    });
}

// Replacing a tracker, e.g. one that doesn't know the torrent, announces to its replacement.
TEST_F(AnnouncerTierTest, replacedTrackerIsAnnouncedTo)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));
    blockingRunInSessionThread([&] { answerWithError(0U, "Unregistered torrent"sv); });

    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/fixed/announce"));
    ASSERT_TRUE(waitForAnnounceCount(2U));

    blockingRunInSessionThread([&] {
        auto const& request = tracker_.announces[1].request;
        EXPECT_EQ("udp://tracker.invalid:6969/fixed/announce"sv, request.announce_url.sv());
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, request.event);

        // the torrent still hears from its tracker
        answerWithError(1U, "Unregistered torrent"sv);
        EXPECT_EQ(tr_stat::Error::TrackerError, tr_torrentStat(tor).error);
    });
}

// A tracker's answer to an announce sent before an edit of the tracker list still counts.
TEST_F(AnnouncerTierTest, trackerEditKeepsAnnounceInFlight)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    EXPECT_TRUE(tr_torrentSetTrackerList(tor, "udp://tracker.invalid:6969/announce\n\nudp://added.invalid:6969/announce"));
    ASSERT_TRUE(waitForAnnounceCount(2U));

    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_TRACKER_ACTIVE, tr_announcerTracker(tor, 0U).announceState);
        answerWithSuccess(0U);
        auto const kept = tr_announcerTracker(tor, 0U);
        EXPECT_EQ(TR_TRACKER_WAITING, kept.announceState);
        EXPECT_TRUE(kept.lastAnnounceSucceeded);
    });
}

// A tracker's replies leave a local error in place until the torrent starts again.
TEST_F(AnnouncerTierTest, repliesKeepALocalError)
{
    static auto constexpr LocalError = "No space left on device"sv;

    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    auto const expect_local_error = [tor] {
        EXPECT_EQ(tr_stat::Error::LocalError, tr_torrentStat(tor).error);
        EXPECT_EQ(LocalError, tr_torrentStat(tor).error_string);
    };

    blockingRunInSessionThread([&] {
        tor->error().set_local_error(LocalError);
        answerWithSuccess(0U, "Please update your client"sv);
        expect_local_error();
    });

    tr_torrentStop(tor);
    ASSERT_TRUE(waitForAnnounceCount(2U));
    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STOPPED, tracker_.announces[1].request.event);
        answerWithError(1U, "Torrent not registered"sv);
        expect_local_error();
    });

    tr_torrentStartNow(tor);
    ASSERT_TRUE(waitForAnnounceCount(3U));
    blockingRunInSessionThread([&] {
        EXPECT_EQ(TR_ANNOUNCE_EVENT_STARTED, tracker_.announces[2].request.event);
        answerWithError(2U, "Torrent not registered"sv);
        EXPECT_EQ(tr_stat::Error::TrackerError, tr_torrentStat(tor).error);
    });
}

TEST_F(AnnouncerTierTest, upkeepAnnouncesWhenTheTimeComes)
{
    auto* const tor = startTorrent();
    ASSERT_TRUE(waitForAnnounceCount(1U));

    blockingRunInSessionThread([&] {
        auto const now = tr_time();
        answerWithSuccess(0U);
        auto const due_at = tr_announcerTracker(tor, 0U).nextAnnounceTime;
        ASSERT_GT(due_at, now);

        tr_timeUpdate(due_at - 1);
        announcer()->upkeep();
        EXPECT_EQ(1U, std::size(tracker_.announces));

        tr_timeUpdate(due_at);
        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.announces));
        tr_timeUpdate(now);
    });
}

TEST_F(AnnouncerTierTest, pausedTorrentIsScrapedWhenAddedAndAgainAfterAnAnswer)
{
    auto settings = tr_variant::Map{};
    settings.try_emplace(TR_KEY_scrape_paused_torrents_enabled, true);
    tr_sessionSet(session_, settings);

    blockingRunInSessionThread([this] {
        auto builder = tr_torrent_builder{ session_ };
        EXPECT_TRUE(builder.set_metainfo_from_magnet_link(
            "magnet:?xt=urn:btih:fa5794674a18241bec985ddc3390e3cb171345e4&tr=udp%3A%2F%2Ftracker.invalid%3A6969%2Fannounce"));
        builder.set_paused(true);
        EXPECT_NE(nullptr, tr_torrentNew(&builder, nullptr));

        auto const now = tr_time();
        tr_timeUpdate(now + 10);
        announcer()->upkeep();
        ASSERT_EQ(1U, std::size(tracker_.scrapes));

        auto const& [request, on_response] = tracker_.scrapes.front();
        auto response = tr_scrape_response{};
        response.did_connect = true;
        response.scrape_url = request.scrape_url;
        response.row_count = 1U;
        response.rows[0].info_hash = request.info_hash[0];
        on_response(response);

        tr_timeUpdate(now + 86400);
        announcer()->upkeep();
        EXPECT_EQ(2U, std::size(tracker_.scrapes));
        tr_timeUpdate(now);
    });
}

TEST_F(AnnouncerTierTest, upkeepStartsTheTiersItHadNoRoomForOnItsNextPass)
{
    static auto constexpr MaxPerPass = size_t{ 20U };
    static auto constexpr N = MaxPerPass + 5U;

    blockingRunInSessionThread([this] {
        for (auto i = size_t{ 1U }; i <= N; ++i) {
            auto builder = tr_torrent_builder{ session_ };
            EXPECT_TRUE(builder.set_metainfo_from_magnet_link(
                fmt::format("magnet:?xt=urn:btih:{:040x}&tr=udp%3A%2F%2Ftracker.invalid%3A6969%2Fannounce", i)));
            builder.set_paused(true);
            tr_torrentStartNow(tr_torrentNew(&builder, nullptr));
        }

        announcer()->upkeep();
        EXPECT_EQ(MaxPerPass, std::size(tracker_.announces));
        announcer()->upkeep();
        EXPECT_EQ(N, std::size(tracker_.announces));
    });
}
