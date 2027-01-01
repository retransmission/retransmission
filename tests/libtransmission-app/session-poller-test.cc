// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>

#include "libtransmission-app/prefs.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session-poller.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-keys.h"

#include "../libtransmission/fake-timer.h"
#include "mock-rpc-session-test.h"
#include "test-fixtures.h"

namespace
{

using namespace std::literals;
using tr::app::SessionPoller;
using tr::app::TorrentKeySet;

// whether `body` is a request for `method`
[[nodiscard]] bool is_request(std::string_view const body, std::string_view const method)
{
    return body.contains(fmt::format(R"("method":"{:s}")", method));
}

[[nodiscard]] bool has_key(std::string_view const body, std::string_view const key)
{
    return body.contains(fmt::format(R"("{:s}")", key));
}

// the one body in `bodies` that requests `method`, or empty if there isn't exactly one
[[nodiscard]] std::string the_request(std::vector<std::string> const& bodies, std::string_view const method)
{
    auto const is_method = [method](std::string const& body) {
        return is_request(body, method);
    };
    if (std::ranges::count_if(bodies, is_method) != 1) {
        return {};
    }
    return *std::ranges::find_if(bodies, is_method);
}

[[nodiscard]] bool has_every_key(std::string_view const body, TorrentKeySet const keys)
{
    return std::ranges::all_of(tr::app::torrent_keys(keys), [body](tr_quark const key) {
        return has_key(body, tr_quark_get_string_view(key));
    });
}

class AppSessionPollerTest : public MockRpcSessionTest
{
protected:
    // fires `signal`, then expects the Session's own poller to fetch everything at once
    void expect_a_full_fetch_on(sigslot::signal<>& signal)
    {
        connect();

        signal();

        auto const bodies = take_bodies(3);
        EXPECT_TRUE(has_every_key(the_request(bodies, "torrent_get"), TorrentKeySet::MainAll));
        EXPECT_FALSE(std::empty(the_request(bodies, "session_stats")));
        EXPECT_FALSE(std::empty(the_request(bodies, "session_get")));
    }
};

// A stopped client would only answer each tick with a network error.
TEST_F(AppSessionPollerTest, aStoppedSessionPausesTheTimerUntilANewSource)
{
    auto poller = SessionPoller{ session_, timer_maker_, { .tick = 3s, .full_list = 60s } };
    auto const& timer = *timer_maker_.timers().front();

    for (int i = 0; i < 2; ++i) {
        connect();
        session_.source_changed();
        EXPECT_TRUE(timer.isRunning());
        // both `session_`'s own poller and `poller` answer `source_changed()`
        std::ignore = take_bodies(6U);

        session_.stop();
        EXPECT_FALSE(timer.isRunning());
    }
}

TEST_F(AppSessionPollerTest, aNewSourceFetchesEverything)
{
    expect_a_full_fetch_on(session_.source_changed);
}

TEST_F(AppSessionPollerTest, aReconnectFetchesEverything)
{
    expect_a_full_fetch_on(session_.reconnected);
}

// the renumbering cleared the list, so it is fetched whole at once
TEST_F(AppSessionPollerTest, aRenumberingFetchesEverything)
{
    expect_a_full_fetch_on(session_.renumbered);
}

TEST_F(AppSessionPollerTest, aZeroFullListMakesEveryTickFull)
{
    connect();

    auto poller = SessionPoller{ session_, timer_maker_, { .tick = 3s, .full_list = 0ms } };
    auto const& timer = *timer_maker_.timers().front();
    poller.refresh_now();
    std::ignore = take_bodies(3U);

    for (int i = 0; i < 3; ++i) {
        timer.fire();
        auto const bodies = take_bodies(3U);
        EXPECT_EQ(3U, std::size(bodies));
        auto const torrent_get = the_request(bodies, "torrent_get");
        EXPECT_TRUE(has_every_key(torrent_get, TorrentKeySet::MainStats)) << torrent_get;
        EXPECT_FALSE(has_key(torrent_get, "name")) << torrent_get; // not a MainStats key
        EXPECT_FALSE(has_key(torrent_get, "ids")) << torrent_get;
    }
}

TEST_F(AppSessionPollerTest, refreshNowFetchesEverythingAndRestartsTheTick)
{
    connect();

    auto poller = SessionPoller{ session_, timer_maker_, { .tick = 3s, .full_list = 1h } };
    auto const& timer = *timer_maker_.timers().front();
    poller.refresh_now();
    EXPECT_TRUE(timer.isRunning());
    EXPECT_TRUE(timer.is_repeating());
    EXPECT_EQ(3s, timer.interval());
    std::ignore = take_bodies(3U);
    auto const starts = timer.startCount();
    auto const stops = timer.stopCount();

    poller.refresh_now();
    auto bodies = take_bodies(3U);
    EXPECT_EQ(3U, std::size(bodies));
    auto const torrent_get = the_request(bodies, "torrent_get");
    EXPECT_FALSE(has_key(torrent_get, "ids")) << torrent_get;
    EXPECT_TRUE(has_every_key(torrent_get, TorrentKeySet::MainAll)) << torrent_get;
    EXPECT_FALSE(std::empty(the_request(bodies, "session_stats")));
    EXPECT_FALSE(std::empty(the_request(bodies, "session_get")));

    // stopped then started: a start then a stop would leave it stopped
    EXPECT_EQ(starts + 1, timer.startCount());
    EXPECT_EQ(stops + 1, timer.stopCount());
    EXPECT_TRUE(timer.isRunning());

    // refresh_now() was the full poll
    timer.fire();
    bodies = take_bodies(3U);
    auto const active_get = the_request(bodies, "torrent_get");
    EXPECT_TRUE(active_get.contains(R"("ids":"recently_active")")) << active_get;
    EXPECT_TRUE(has_every_key(active_get, TorrentKeySet::MainStats)) << active_get;
    EXPECT_FALSE(std::empty(the_request(bodies, "session_stats")));
    auto const session_get = the_request(bodies, "session_get");
    EXPECT_TRUE(has_key(session_get, "alt_speed_enabled")) << session_get;
    EXPECT_FALSE(has_key(session_get, "download_dir_free_space")) << session_get;
}

} // namespace
