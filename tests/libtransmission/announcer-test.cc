// This file Copyright (C) 2022 Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef> // std::byte, size_t
#include <cstdint> // SIZE_MAX
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <event2/http.h>

#include <fmt/format.h>

#define LIBTRANSMISSION_ANNOUNCER_MODULE

#include <libtransmission/transmission.h>

#include <libtransmission/announcer-common.h>
#include <libtransmission/net.h>
#include <libtransmission/peer-mgr.h>
#include <libtransmission/torrent.h>

#include "loopback-server.h"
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

// --- a running torrent's trackers change

namespace tr::test
{
namespace
{
// An HTTP tracker on loopback that gives every announce the same reply.
class LoopbackTracker
{
public:
    // The announce list puts URLs with the same host and path in one tier,
    // so each tracker that needs a tier of its own needs a path of its own.
    // A path that doesn't end in "announce" has no scrape URL, so the tracker gets only announces.
    explicit LoopbackTracker(std::string_view const path)
        : path_{ path }
    {
        if (server_) {
            server_->setHandler([this](evhttp_request* const req) { onAnnounce(req); });
        }
    }

    LoopbackTracker(LoopbackTracker const&) = delete;
    LoopbackTracker(LoopbackTracker&&) = delete;
    LoopbackTracker& operator=(LoopbackTracker const&) = delete;
    LoopbackTracker& operator=(LoopbackTracker&&) = delete;

    ~LoopbackTracker()
    {
        // the server's thread may be waiting in onAnnounce()
        release();
        server_.reset();
    }

    [[nodiscard]] bool isUp() const noexcept
    {
        return server_ != nullptr;
    }

    // Each announce goes out once per IP family. With a "localhost" URL, the IPv6 one
    // goes to ::1, where nothing listens, so the tracker gets each announce once.
    [[nodiscard]] std::string url() const
    {
        return fmt::format("http://localhost:{:d}{:s}", server_->port(), path_);
    }

    void setReply(std::string_view const reply)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        reply_ = reply;
    }

    // The `event` of each of the first `n` announces: "" for a periodic one.
    [[nodiscard]] std::vector<std::string> events(size_t const n = SIZE_MAX) const
    {
        auto const lock = std::scoped_lock{ mutex_ };
        auto events = events_;
        events.resize(std::min(n, std::size(events)));
        return events;
    }

    // Announces wait for their reply until release().
    void hold()
    {
        auto const lock = std::scoped_lock{ mutex_ };
        held_ = true;
    }

    void release()
    {
        {
            auto const lock = std::scoped_lock{ mutex_ };
            held_ = false;
        }

        released_.notify_all();
    }

private:
    void onAnnounce(evhttp_request* const req)
    {
        auto lock = std::unique_lock{ mutex_ };
        events_.emplace_back(eventOf(evhttp_request_get_uri(req)));
        released_.wait_for(lock, 10s, [this] { return !held_; });
        auto const reply = reply_;
        lock.unlock();

        LoopbackServer::reply(req, HTTP_OK, "OK", reply);
    }

    [[nodiscard]] static std::string eventOf(std::string_view const uri)
    {
        static auto constexpr Key = "&event="sv;

        auto const pos = uri.find(Key);
        if (pos == std::string_view::npos) {
            return {};
        }

        auto const value = uri.substr(pos + std::size(Key));
        return std::string{ value.substr(0, value.find('&')) };
    }

    std::string const path_;

    mutable std::mutex mutex_;
    std::condition_variable released_;
    std::string reply_;
    std::vector<std::string> events_;
    bool held_ = false;

    // last, so that it stops before the members its thread uses are gone
    std::unique_ptr<LoopbackServer> server_ = LoopbackServer::create(TR_AF_INET);
};

class AnnouncerResetTest : public SessionTest
{
protected:
    void SetUp() override
    {
        SessionTest::SetUp();

        if (!a_.isUp() || !b_.isUp()) {
            GTEST_SKIP() << "IPv4 loopback is unavailable";
        }
    }

    // A running public torrent whose only tracker is a_.
    [[nodiscard]] tr_torrent* startTorrent()
    {
        auto* const tor = zeroTorrentInit(ZeroTorrentState::NoFiles);
        if (tor != nullptr) {
            EXPECT_TRUE(tor->is_public());
            EXPECT_TRUE(tr_torrentSetTrackerList(tor, a_.url()));
            tr_torrentStart(tor);
        }

        return tor;
    }

    // Whether `tor` knows of a peer at `address`, e.g. "192.0.2.1:6881".
    [[nodiscard]] bool knowsPeer(tr_torrent const* const tor, std::string_view const address)
    {
        return blockingRunInSessionThread([tor, address] {
            auto const peers = tr_peerMgrGetPeers(tor, TR_AF_INET, TR_PEERS_INTERESTING, 50U);
            return std::ranges::any_of(peers, [address](tr_pex const& peer) { return peer.display_name() == address; });
        });
    }

    LoopbackTracker a_{ "/a"sv };
    LoopbackTracker b_{ "/b"sv };
};
} // namespace

// When a tracker joins a running torrent's list, the tracker the torrent
// had keeps its announce schedule, and the new one hears `started` and
// its peers reach the torrent.
TEST_F(AnnouncerResetTest, addTrackerToRunningTorrent)
{
    // clang-format off
    a_.setReply(
        "d"
            "8:interval" "i2e"
            "5:peers" "0:"
        "e"sv);
    b_.setReply(
        "d"
            "8:interval" "i1800e"
            "5:peers" "6:\xC0\x00\x02\x01\x1A\xE1" // 192.0.2.1:6881
        "e"sv);
    // clang-format on

    auto* const tor = startTorrent();
    ASSERT_NE(nullptr, tor);

    // a_ answered `started`, so the torrent is waiting to announce to it again
    ASSERT_TRUE(waitForInSessionThread(
        [tor] {
            auto const view = tr_torrentTracker(tor, 0U);
            return view.lastAnnounceSucceeded && view.announceState == TR_TRACKER_WAITING;
        },
        10000));
    EXPECT_EQ(std::vector{ "started"s }, a_.events());

    EXPECT_TRUE(tr_torrentSetTrackerList(tor, fmt::format("{:s}\n\n{:s}", a_.url(), b_.url())));

    // a_ gets that announce
    EXPECT_TRUE(waitFor([this] { return std::size(a_.events()) >= 2U; }, 10s));
    EXPECT_EQ((std::vector{ "started"s, ""s }), a_.events(2U));

    // b_ hears `started`, and the peer it gives reaches the torrent
    EXPECT_TRUE(waitFor([this] { return !std::empty(b_.events()); }, 10s));
    EXPECT_EQ(std::vector{ "started"s }, b_.events());
    EXPECT_TRUE(waitFor([this, tor] { return knowsPeer(tor, "192.0.2.1:6881"sv); }, 10s));
}

// When the default trackers change while a public torrent's announce is
// unanswered, the answer still reaches the torrent and the tracker keeps
// getting announces. The new default tracker hears `started`.
TEST_F(AnnouncerResetTest, changeDefaultTrackersDuringAnnounce)
{
    // clang-format off
    a_.setReply(
        "d"
            "8:interval" "i1e"
            "5:peers" "6:\xC0\x00\x02\x02\x1A\xE1" // 192.0.2.2:6881
        "e"sv);
    b_.setReply(
        "d"
            "8:interval" "i1800e"
            "5:peers" "0:"
        "e"sv);
    // clang-format on
    a_.hold();

    auto* const tor = startTorrent();
    ASSERT_NE(nullptr, tor);

    // a_ has `started`, unanswered
    ASSERT_TRUE(waitFor([this] { return !std::empty(a_.events()); }, 10s));
    EXPECT_EQ(std::vector{ "started"s }, a_.events());

    blockingRunInSessionThread([this] { tr_sessionSetDefaultTrackers(session_, b_.url()); });
    a_.release();

    // a_'s answer reaches the torrent, and a_ gets the next announce
    EXPECT_TRUE(waitFor([this, tor] { return knowsPeer(tor, "192.0.2.2:6881"sv); }, 10s));
    EXPECT_TRUE(waitFor([this] { return std::size(a_.events()) >= 2U; }, 10s));
    EXPECT_EQ((std::vector{ "started"s, ""s }), a_.events(2U));

    // b_ hears `started`
    EXPECT_TRUE(waitFor([this] { return !std::empty(b_.events()); }, 10s));
    EXPECT_EQ(std::vector{ "started"s }, b_.events());
}
} // namespace tr::test
