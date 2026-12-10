// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // int64_t
#include <ctime> // std::time()
#include <iterator> // std::empty(), std::size()
#include <optional>
#include <ostream>
#include <tuple> // std::ignore
#include <utility> // std::move
#include <vector>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_activity, tr_torrent_id_t
#include <libtransmission/variant.h>

#include "libtransmission-app/display-modes.h" // StatsMode
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-actions.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/window-refresh.h"

#include "../libtransmission/fake-timer.h"
#include "mock-rpc-server.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;
using tr::app::WindowPart;
using tr::app::WindowParts;

namespace tr::app
{
// so failures name the parts instead of printing bytes
void PrintTo(WindowParts const& parts, std::ostream* os)
{
    static auto constexpr Names = std::to_array<char const*>({ "Title", "Statusbar", "Tray", "Actions", "NetworkIndicator" });
    static_assert(std::size(Names) == static_cast<size_t>(WindowPart::NetworkIndicator) + 1U);

    *os << '{';
    for (auto i = 0U; i < std::size(Names); ++i) {
        if (parts.contains(static_cast<WindowPart>(i))) {
            *os << ' ' << Names[i];
        }
    }
    *os << " }";
}
} // namespace tr::app

namespace
{

class AppWindowRefreshTest
    : public TransmissionTest
    , public SessionUnderTest<>
{
protected:
    // lists one torrent for each id, seeding, that may reannounce at `announce_at`
    void list_torrents(std::vector<tr_torrent_id_t> const& ids, time_t const announce_at = 0)
    {
        auto rows = tr_variant::Vector{};
        for (auto const id : ids) {
            rows.emplace_back(make_row(
                id,
                kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_SEED)),
                kv(TR_KEY_manual_announce_time, static_cast<int64_t>(announce_at))));
        }
        session_.torrents().update(make_args(std::move(rows)), tr::app::TorrentList::Coverage::Complete, std::time(nullptr));
    }

    // runs the UI loop's next turn, and returns what it refreshed; nullopt if nothing
    [[nodiscard]] std::optional<WindowParts> next_turn()
    {
        auto refreshed = std::optional<WindowParts>{};
        auto const tag = refresh_.refresh.connect_scoped([&refreshed](WindowParts const parts) {
            EXPECT_FALSE(refreshed) << "one refresh per turn";
            refreshed = parts;
        });
        flush_timer().fire();
        return refreshed;
    }

    [[nodiscard]] tr::test::FakeTimer const& flush_timer() const
    {
        return *timer_maker_.timers().at(0U);
    }

    [[nodiscard]] tr::test::FakeTimer const& actions_timer() const
    {
        return *timer_maker_.timers().at(1U);
    }

    tr::test::FakeTimerMaker timer_maker_;
    std::vector<tr_torrent_id_t> selected_;
    tr::app::WindowRefresh refresh_{ session_, prefs_, timer_maker_, [this] { return selected_; } };
};

TEST_F(AppWindowRefreshTest, nothingRefreshesUntilSomethingChanges)
{
    EXPECT_FALSE(flush_timer().isRunning());
    EXPECT_EQ(std::nullopt, next_turn());
}

TEST_F(AppWindowRefreshTest, refreshAllRefreshesEveryPartAtOnce)
{
    list_torrents({ 1, 2 });
    selected_ = { 2 };

    auto refreshed = std::vector<WindowParts>{};
    auto const tag = refresh_.refresh.connect_scoped([&refreshed](WindowParts const parts) { refreshed.push_back(parts); });
    refresh_.refresh_all();
    EXPECT_EQ(std::vector{ tr::app::AllWindowParts }, refreshed);
    EXPECT_EQ(std::vector<tr_torrent_id_t>{ 2 }, refresh_.selection());
    EXPECT_TRUE(refresh_.actions().contains(tr::app::TorrentAction::Pause));

    // the changes it covered refresh nothing more
    EXPECT_EQ(std::nullopt, next_turn());
}

TEST_F(AppWindowRefreshTest, aBurstOfChangesRefreshesOnceOnTheNextTurn)
{
    session_.stats_updated();
    refresh_.selection_changed();
    refresh_.selection_changed();
    EXPECT_EQ(1, flush_timer().startCount());
    EXPECT_EQ(0ms, flush_timer().interval());

    EXPECT_EQ((WindowParts{ WindowPart::Statusbar, WindowPart::Actions }), next_turn());
    EXPECT_EQ(std::nullopt, next_turn());

    session_.stats_updated();
    EXPECT_EQ(2, flush_timer().startCount());
    EXPECT_EQ(WindowParts{ WindowPart::Statusbar }, next_turn());
}

TEST_F(AppWindowRefreshTest, eachSessionChangeRefreshesTheParts)
{
    using enum WindowPart;

    struct LocalTest {
        sigslot::signal<>& signal;
        WindowParts parts;
    };

    auto const tests = std::array{
        LocalTest{ session_.source_changed, { Title, NetworkIndicator } },
        LocalTest{ session_.stopped, { Title, NetworkIndicator } },
        LocalTest{ session_.connection_status_changed, { NetworkIndicator } },
        LocalTest{ session_.stats_updated, { Statusbar } },
        LocalTest{ session_.type_changed, { Actions } },
    };

    for (auto const& test : tests) {
        test.signal();
        EXPECT_EQ(test.parts, next_turn());
    }
}

TEST_F(AppWindowRefreshTest, theTorrentsRefreshTheSpeedsAndTheActions)
{
    static auto constexpr Parts = WindowParts{ WindowPart::Statusbar, WindowPart::Tray, WindowPart::Actions };

    list_torrents({ 1, 2 }); // rows inserted
    EXPECT_EQ(Parts, next_turn());

    list_torrents({ 1, 2 }, std::time(nullptr) + 60); // fields changed
    EXPECT_EQ(Parts, next_turn());

    // the speeds that the statusbar and the tray show come with the refresh
    auto rows = tr_variant::Vector{};
    rows.emplace_back(make_row(1, kv(TR_KEY_rate_download, int64_t{ 2000 })));
    session_.torrents().update(make_args(std::move(rows)), tr::app::TorrentList::Coverage::Partial, std::time(nullptr));
    EXPECT_EQ(Parts, next_turn());
    EXPECT_LT(0U, refresh_.transfer_stats().speed_down.base_quantity());

    session_.torrents().clear(); // rows removed, e.g. as the session stops
    EXPECT_EQ(Parts, next_turn());
}

TEST_F(AppWindowRefreshTest, thePrefsRefreshTheirParts)
{
    prefs_.set(TR_KEY_statusbar_stats, tr::app::StatsMode::SessionTransfer);
    EXPECT_EQ(WindowParts{ WindowPart::Statusbar }, next_turn());

    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));
    EXPECT_EQ(std::nullopt, next_turn());
}

TEST_F(AppWindowRefreshTest, theTrayFollowsANetworkError)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());
    EXPECT_EQ((WindowParts{ WindowPart::Tray, WindowPart::NetworkIndicator }), next_turn());

    // the same error again leaves the tray alone
    session_.connection_status_changed();
    EXPECT_EQ(WindowParts{ WindowPart::NetworkIndicator }, next_turn());

    rpc_.stop();
    session_.connection_status_changed();
    EXPECT_EQ((WindowParts{ WindowPart::Tray, WindowPart::NetworkIndicator }), next_turn());
}

TEST_F(AppWindowRefreshTest, theActionsRefreshWhenTheSelectionMayReannounce)
{
    auto const announce_at = std::time(nullptr) + 100;
    list_torrents({ 1, 2 }, announce_at);
    selected_ = { 1 };
    refresh_.selection_changed();
    std::ignore = next_turn();
    EXPECT_FALSE(refresh_.actions().contains(tr::app::TorrentAction::Reannounce));

    ASSERT_TRUE(actions_timer().isRunning());
    EXPECT_FALSE(actions_timer().is_repeating());
    EXPECT_GT(actions_timer().interval(), 98s);
    EXPECT_LE(actions_timer().interval(), 100s);

    actions_timer().fire();
    EXPECT_EQ(WindowParts{ WindowPart::Actions }, next_turn());

    // nothing to wait for without a selection
    selected_.clear();
    refresh_.selection_changed();
    std::ignore = next_turn();
    EXPECT_FALSE(actions_timer().isRunning());
}

TEST_F(AppWindowRefreshTest, nothingRefreshesOnceTheSessionShutsDown)
{
    session_.stats_updated();
    session_.shut_down();
    EXPECT_EQ(std::nullopt, next_turn());

    session_.stats_updated();
    EXPECT_EQ(std::nullopt, next_turn());
}

TEST(AppWindowPartsTest, holdsEachPartOnce)
{
    auto parts = WindowParts{};
    EXPECT_TRUE(parts.empty());

    parts |= WindowParts{ WindowPart::Tray, WindowPart::Tray };
    EXPECT_FALSE(parts.empty());
    EXPECT_TRUE(parts.contains(WindowPart::Tray));
    EXPECT_FALSE(parts.contains(WindowPart::Title));

    for (auto const part : { WindowPart::Title, WindowPart::NetworkIndicator }) {
        EXPECT_TRUE(tr::app::AllWindowParts.contains(part));
    }
}

} // namespace
