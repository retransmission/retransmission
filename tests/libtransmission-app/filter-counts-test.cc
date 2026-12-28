// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstddef> // size_t
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/quark.h>
#include <libtransmission/shared-string.h>
#include <libtransmission/transmission.h> // tr_torrent_activity
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/display-modes.h"
#include "libtransmission-app/filter-counts.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-list.h"

#include "../libtransmission/fake-timer.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;
using tr::app::FilterCounts;
using tr::app::ShowMode;
using tr::app::TorrentList;

namespace
{

using Sites = std::vector<FilterCounts::Site>;

[[nodiscard]] FilterCounts::Site site(std::string_view const sitename, int const count)
{
    return { .sitename = tr::shared_string{ sitename }, .count = count };
}

// A view's copy of `FilterCounts::sites()`, kept only through the row signals,
// with a log of them: "+row" inserted, "~row" changed, "-row" removed.
class SiteMirror
{
public:
    explicit SiteMirror(FilterCounts& counts)
        : rows_{ counts.sites() }
        , connections_{
            counts.site_inserted.connect_scoped([this, &counts](size_t const row) {
                rows_.insert(std::begin(rows_) + static_cast<std::ptrdiff_t>(row), counts.sites().at(row));
                log_.emplace_back(fmt::format("+{:d}", row));
            }),
            counts.site_changed.connect_scoped([this, &counts](size_t const row) {
                rows_.at(row) = counts.sites().at(row);
                log_.emplace_back(fmt::format("~{:d}", row));
            }),
            counts.site_removed.connect_scoped([this](size_t const row) {
                rows_.erase(std::begin(rows_) + static_cast<std::ptrdiff_t>(row));
                log_.emplace_back(fmt::format("-{:d}", row));
            }),
        }
    {
    }

    [[nodiscard]] Sites const& rows() const noexcept
    {
        return rows_;
    }

    [[nodiscard]] std::vector<std::string> const& log() const noexcept
    {
        return log_;
    }

private:
    Sites rows_;
    std::vector<std::string> log_;
    std::array<sigslot::scoped_connection, 3U> connections_;
};

class AppFilterCountsTest : public TransmissionTest
{
protected:
    // a named torrent in `activity` with a tracker on each of `sitenames`
    [[nodiscard]] static tr_variant::Map make_torrent(
        tr_torrent_id_t const id,
        tr_torrent_activity const activity,
        std::initializer_list<std::string_view> const sitenames = {})
    {
        auto trackers = tr_variant::Vector{};
        for (auto const sitename : sitenames) {
            trackers.emplace_back(make_tracker(fmt::format("https://tracker.{:s}/announce", sitename), sitename));
        }

        return make_row(
            id,
            kv(TR_KEY_name, fmt::format("torrent {:d}", id)),
            kv(TR_KEY_status, static_cast<int64_t>(activity)),
            kv(TR_KEY_trackers, std::move(trackers)));
    }

    // a complete response: torrents it omits are removed
    template<typename... Rows>
    void update(Rows&&... rows)
    {
        list_.update(make_args(make_list(std::forward<Rows>(rows)...)), TorrentList::Coverage::Complete);
    }

    [[nodiscard]] std::string filter_trackers() const
    {
        return prefs_.get<std::string>(TR_KEY_filter_trackers);
    }

    [[nodiscard]] std::string filter_text() const
    {
        return prefs_.get<std::string>(TR_KEY_filter_text);
    }

    // the search text's timer
    [[nodiscard]] tr::test::FakeTimer& text_timer() const
    {
        return *timer_maker_.timers().at(0);
    }

    tr::app::Prefs prefs_;
    TorrentList list_{ prefs_ };
    tr::test::FakeTimerMaker timer_maker_;
};

[[nodiscard]] int count(FilterCounts const& counts, ShowMode const mode)
{
    return counts.mode_counts().at(static_cast<size_t>(mode));
}

} // namespace

TEST_F(AppFilterCountsTest, countsWhatIsListedWhenConstructed)
{
    update(
        make_torrent(1, TR_STATUS_STOPPED, { "a.example"sv }),
        make_torrent(2, TR_STATUS_DOWNLOAD, { "a.example"sv, "a.example"sv, "b.example"sv }), // counts once per site
        make_torrent(3, TR_STATUS_SEED));

    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    EXPECT_EQ(3, count(counts, ShowMode::ShowAll));
    EXPECT_EQ(1, count(counts, ShowMode::ShowPaused));
    EXPECT_EQ(1, count(counts, ShowMode::ShowDownloading));
    EXPECT_EQ(1, count(counts, ShowMode::ShowSeeding));
    EXPECT_EQ(0, count(counts, ShowMode::ShowError));
    EXPECT_EQ((Sites{ site("a.example"sv, 2), site("b.example"sv, 1) }), counts.sites());
}

TEST_F(AppFilterCountsTest, capitalizesSiteNames)
{
    EXPECT_EQ("Example"s, site("example"sv, 1).display_name());
    EXPECT_EQ("1337x"s, site("1337x"sv, 1).display_name());
    EXPECT_EQ(""s, site(""sv, 1).display_name());
}

TEST_F(AppFilterCountsTest, findsASitesRowByName)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv, "c.example"sv }));
    auto const counts = FilterCounts{ list_, prefs_, timer_maker_ };

    EXPECT_EQ(0U, counts.site_row("a.example"sv));
    EXPECT_EQ(1U, counts.site_row("c.example"sv));
    EXPECT_EQ(std::nullopt, counts.site_row(""sv));
    EXPECT_EQ(std::nullopt, counts.site_row("b.example"sv));
    EXPECT_EQ(std::nullopt, counts.site_row("d.example"sv));
}

TEST_F(AppFilterCountsTest, mirrorsSitesRowForRow)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }), make_torrent(2, TR_STATUS_SEED, { "c.example"sv }));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto const mirror = SiteMirror{ counts };

    update(
        make_torrent(1, TR_STATUS_SEED, { "b.example"sv }),
        make_torrent(2, TR_STATUS_SEED, { "c.example"sv, "d.example"sv }),
        make_torrent(3, TR_STATUS_SEED, { "c.example"sv }));

    auto const expected = Sites{ site("b.example"sv, 1), site("c.example"sv, 2), site("d.example"sv, 1) };
    EXPECT_EQ(expected, counts.sites());
    EXPECT_EQ(expected, mirror.rows());
    EXPECT_EQ((std::vector{ "-0"s, "+0"s, "~1"s, "+2"s }), mirror.log());
}

TEST_F(AppFilterCountsTest, recountsOncePerUpdate)
{
    update(
        make_torrent(1, TR_STATUS_STOPPED),
        make_torrent(2, TR_STATUS_STOPPED),
        make_torrent(3, TR_STATUS_STOPPED),
        make_torrent(4, TR_STATUS_STOPPED),
        make_torrent(5, TR_STATUS_STOPPED));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto recounts = 0;
    auto const tag = counts.mode_counts_changed.connect_scoped([&recounts] { ++recounts; });

    // removes three runs of rows and inserts one
    update(make_torrent(2, TR_STATUS_STOPPED), make_torrent(4, TR_STATUS_STOPPED), make_torrent(6, TR_STATUS_SEED));

    EXPECT_EQ(1, recounts);
    EXPECT_EQ(3, count(counts, ShowMode::ShowAll));
    EXPECT_EQ(2, count(counts, ShowMode::ShowPaused));
    EXPECT_EQ(1, count(counts, ShowMode::ShowSeeding));
}

TEST_F(AppFilterCountsTest, recountsWhenAFieldTheCountsReadChanges)
{
    update(make_torrent(1, TR_STATUS_STOPPED, { "a.example"sv }));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto const mirror = SiteMirror{ counts };
    auto recounts = 0;
    auto const tag = counts.mode_counts_changed.connect_scoped([&recounts] { ++recounts; });

    list_.update(make_args(make_list(make_row(1, kv(TR_KEY_comment, "edited"sv)))), TorrentList::Coverage::Partial);
    EXPECT_EQ(0, recounts);
    EXPECT_TRUE(std::empty(mirror.log()));

    list_.update(
        make_args(make_list(make_row(1, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_DOWNLOAD))))),
        TorrentList::Coverage::Partial);
    EXPECT_EQ(1, recounts);
    EXPECT_EQ(1, count(counts, ShowMode::ShowDownloading));
    EXPECT_TRUE(std::empty(mirror.log()));
}

TEST_F(AppFilterCountsTest, waitsForTheTrackerFilterSiteToBeListed)
{
    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto moves = 0;
    auto const tag = counts.selected_site_changed.connect_scoped([&moves] { ++moves; });

    // nothing is listed yet, so the torrents may not have loaded
    EXPECT_EQ("b.example"s, filter_trackers());
    EXPECT_EQ(FilterCounts::AllRow, counts.selected_tracker_row());

    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv, "b.example"sv }));
    EXPECT_EQ(1, moves);
    EXPECT_EQ(FilterCounts::tracker_row(1U), counts.selected_tracker_row());
    EXPECT_EQ("b.example"s, filter_trackers());
}

// a remote session's poll can be answered before the whole list is
TEST_F(AppFilterCountsTest, keepsTheTrackerFilterUntilTheWholeListLoads)
{
    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    list_.update(make_args(make_list(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }))), TorrentList::Coverage::Partial);
    EXPECT_EQ("b.example"s, filter_trackers());

    // the whole list has no more sites
    update(make_torrent(1, TR_STATUS_STOPPED, { "a.example"sv }));
    EXPECT_EQ(""s, filter_trackers());
}

TEST_F(AppFilterCountsTest, clearsATrackerFilterThatOtherSitesAreListedWithout)
{
    prefs_.set(TR_KEY_filter_trackers, "gone.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto moves = 0;
    auto const tag = counts.selected_site_changed.connect_scoped([&moves] { ++moves; });

    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }));
    EXPECT_EQ(1, moves);
    EXPECT_EQ(""s, filter_trackers());
    EXPECT_EQ(FilterCounts::AllRow, counts.selected_tracker_row());
}

// e.g. the first torrent that the user adds after removing them all
TEST_F(AppFilterCountsTest, clearsTheTrackerFilterWhenAnEmptySessionGetsATorrent)
{
    prefs_.set(TR_KEY_filter_trackers, "gone.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    update();
    EXPECT_EQ("gone.example"s, filter_trackers());

    list_.update(make_args(make_list(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }))), TorrentList::Coverage::Partial);
    EXPECT_EQ(""s, filter_trackers());
}

TEST_F(AppFilterCountsTest, clearsTheTrackerFilterWhenItsSiteGoes)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }), make_torrent(2, TR_STATUS_SEED, { "b.example"sv }));
    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    EXPECT_EQ(FilterCounts::tracker_row(1U), counts.selected_tracker_row());

    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }));
    EXPECT_EQ(""s, filter_trackers());
    EXPECT_EQ(FilterCounts::AllRow, counts.selected_tracker_row());
}

TEST_F(AppFilterCountsTest, clearsTheTrackerFilterWhenNoListedTorrentUsesItsSite)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }), make_torrent(2, TR_STATUS_SEED));
    prefs_.set(TR_KEY_filter_trackers, "a.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    // the only site goes, and the torrent left has no trackers
    update(make_torrent(2, TR_STATUS_SEED));
    EXPECT_EQ(""s, filter_trackers());
}

TEST_F(AppFilterCountsTest, waitsForTheTorrentsInfoBeforeClearingTheTrackerFilter)
{
    prefs_.set(TR_KEY_filter_trackers, "a.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto moves = 0;
    auto const tag = counts.selected_site_changed.connect_scoped([&moves] { ++moves; });

    // a stats-only row: without its info, its trackers aren't known
    update(make_row(1, kv(TR_KEY_status, static_cast<int64_t>(TR_STATUS_SEED))));
    EXPECT_EQ(0, moves);
    EXPECT_EQ("a.example"s, filter_trackers());

    // its info arrives, with no tracker on the filter's site
    update(make_torrent(1, TR_STATUS_SEED));
    EXPECT_EQ(1, moves);
    EXPECT_EQ(""s, filter_trackers());
}

TEST_F(AppFilterCountsTest, keepsTheTrackerFilterWhenTheListEmpties)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }));
    prefs_.set(TR_KEY_filter_trackers, "a.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto const mirror = SiteMirror{ counts };
    auto recounts = 0;
    auto const tag = counts.mode_counts_changed.connect_scoped([&recounts] { ++recounts; });

    // `clear()` sends only row signals, e.g. when a remote session disconnects
    list_.clear();
    EXPECT_EQ(1, recounts);
    EXPECT_EQ(0, count(counts, ShowMode::ShowAll));
    EXPECT_TRUE(std::empty(counts.sites()));
    EXPECT_EQ((std::vector{ "-0"s }), mirror.log());
    EXPECT_EQ("a.example"s, filter_trackers());

    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }));
    EXPECT_EQ(FilterCounts::tracker_row(0U), counts.selected_tracker_row());
}

TEST_F(AppFilterCountsTest, followsTheTrackerFilter)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv, "b.example"sv }));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto moves = 0;
    auto const tag = counts.selected_site_changed.connect_scoped([&moves] { ++moves; });

    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    EXPECT_EQ(1, moves);
    EXPECT_EQ(FilterCounts::tracker_row(1U), counts.selected_tracker_row());

    // a site that isn't listed while others are can't be chosen
    prefs_.set(TR_KEY_filter_trackers, "c.example"s);
    EXPECT_EQ(2, moves);
    EXPECT_EQ(""s, filter_trackers());
    EXPECT_EQ(FilterCounts::AllRow, counts.selected_tracker_row());

    prefs_.set(TR_KEY_show_mode, ShowMode::ShowPaused);
    EXPECT_EQ(2, moves);
}

TEST_F(AppFilterCountsTest, ignoresAChoiceEchoedFromItsOwnSignals)
{
    update(
        make_torrent(1, TR_STATUS_SEED, { "a.example"sv }),
        make_torrent(2, TR_STATUS_SEED, { "b.example"sv }),
        make_torrent(3, TR_STATUS_SEED, { "c.example"sv }));
    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    {
        // a combo box picks the row that takes the place of its removed current row
        auto const tag = counts.site_removed.connect_scoped(
            [&counts](size_t const row) { counts.select_tracker_row(FilterCounts::tracker_row(row)); });
        update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv }), make_torrent(3, TR_STATUS_SEED, { "c.example"sv }));
        EXPECT_EQ(""s, filter_trackers());
    }

    // a combo box that is still between rows reports none picked
    auto const tag = counts.selected_site_changed.connect_scoped([&counts] { counts.select_tracker_row(-1); });
    prefs_.set(TR_KEY_filter_trackers, "c.example"s);
    EXPECT_EQ("c.example"s, filter_trackers());
}

TEST_F(AppFilterCountsTest, selectsASiteByRow)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv, "b.example"sv }));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    counts.select_tracker_row(FilterCounts::tracker_row(1U));
    EXPECT_EQ("b.example"s, filter_trackers());
    EXPECT_EQ(FilterCounts::tracker_row(1U), counts.selected_tracker_row());

    counts.select_tracker_row(FilterCounts::AllRow);
    EXPECT_EQ(""s, filter_trackers());

    counts.select_tracker_row(FilterCounts::tracker_row(0U));
    counts.select_tracker_row(FilterCounts::tracker_row(2U));
    EXPECT_EQ(""s, filter_trackers());
}

TEST_F(AppFilterCountsTest, listsTheShowModesWithASeparatorAfterAll)
{
    auto expected = std::vector<std::optional<ShowMode>>{ std::begin(tr::app::ShowModes), std::end(tr::app::ShowModes) };
    expected.insert(std::begin(expected) + 1, std::nullopt);
    EXPECT_EQ(
        expected,
        (std::vector<std::optional<ShowMode>>{ std::begin(FilterCounts::ModeRows), std::end(FilterCounts::ModeRows) }));
}

TEST_F(AppFilterCountsTest, selectsAShowModeByRow)
{
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    counts.select_mode_row(2);
    EXPECT_EQ(ShowMode::ShowActive, prefs_.get<ShowMode>(TR_KEY_show_mode));
    EXPECT_EQ(2, counts.selected_mode_row());

    // neither the separator nor no row is a choice
    for (auto const row : { 1, -1, static_cast<int>(std::size(FilterCounts::ModeRows)) }) {
        counts.select_mode_row(row);
        EXPECT_EQ(ShowMode::ShowActive, prefs_.get<ShowMode>(TR_KEY_show_mode)) << row;
    }

    counts.select_mode_row(0);
    EXPECT_EQ(ShowMode::ShowAll, prefs_.get<ShowMode>(TR_KEY_show_mode));
    EXPECT_EQ(0, counts.selected_mode_row());
}

TEST_F(AppFilterCountsTest, followsTheShowMode)
{
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto moves = 0;
    // a combo box reports the row its view just picked
    auto const tag = counts.selected_mode_changed.connect_scoped([&counts, &moves] {
        ++moves;
        counts.select_mode_row(0);
    });

    prefs_.set(TR_KEY_show_mode, ShowMode::ShowPaused);
    EXPECT_EQ(1, moves);
    EXPECT_EQ(ShowMode::ShowPaused, prefs_.get<ShowMode>(TR_KEY_show_mode));
    EXPECT_EQ(ShowMode::ShowPaused, FilterCounts::ModeRows.at(static_cast<size_t>(counts.selected_mode_row())));

    prefs_.set(TR_KEY_filter_trackers, "a.example"s);
    EXPECT_EQ(1, moves);
}

TEST_F(AppFilterCountsTest, takesTheSearchTextAfterTheFirstChangeOfABurst)
{
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto changes = 0;
    auto const tag = counts.text_changed.connect_scoped([&changes] { ++changes; });

    counts.set_text("a"sv);
    EXPECT_EQ(""s, filter_text());
    EXPECT_TRUE(text_timer().isRunning());
    EXPECT_EQ(FilterCounts::TextDelay, text_timer().interval());
    EXPECT_FALSE(text_timer().is_repeating());

    // more typing doesn't put it off
    counts.set_text("al"sv);
    counts.set_text("alp"sv);
    EXPECT_EQ(1, text_timer().startCount());

    text_timer().fire();
    EXPECT_EQ("alp"s, filter_text());
    EXPECT_EQ("alp"s, counts.text());

    // the next change starts another burst
    counts.set_text("alpha"sv);
    EXPECT_EQ("alp"s, filter_text());
    EXPECT_EQ(2, text_timer().startCount());
    text_timer().fire();
    EXPECT_EQ("alpha"s, filter_text());

    EXPECT_EQ(0, changes);
}

TEST_F(AppFilterCountsTest, takesBlankSearchTextAtOnce)
{
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    counts.set_text("alpha"sv);
    text_timer().fire();

    counts.set_text("alp"sv);
    counts.set_text(" "sv);
    EXPECT_EQ(" "s, filter_text());
    EXPECT_FALSE(text_timer().isRunning());

    counts.set_text(""sv);
    EXPECT_EQ(""s, filter_text());
}

TEST_F(AppFilterCountsTest, ignoresSearchTextThatChangesNothing)
{
    prefs_.set(TR_KEY_filter_text, "alpha"s);
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };

    // e.g. a view showing the text filter it just followed
    counts.set_text("alpha"sv);
    EXPECT_EQ(0, text_timer().startCount());
}

TEST_F(AppFilterCountsTest, clearsEveryFilter)
{
    update(make_torrent(1, TR_STATUS_SEED, { "a.example"sv, "b.example"sv }));
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    prefs_.set(TR_KEY_show_mode, ShowMode::ShowSeeding);
    prefs_.set(TR_KEY_filter_trackers, "b.example"s);
    prefs_.set(TR_KEY_filter_text, "alpha"s);
    counts.set_text("alphabet"sv);

    auto log = std::vector<std::string>{};
    auto const tags = std::array{
        counts.selected_mode_changed.connect_scoped([&log] { log.emplace_back("mode"); }),
        counts.selected_site_changed.connect_scoped([&log] { log.emplace_back("site"); }),
        counts.text_changed.connect_scoped([&log] { log.emplace_back("text"); }),
    };

    counts.clear_filters();
    EXPECT_EQ(ShowMode::ShowAll, prefs_.get<ShowMode>(TR_KEY_show_mode));
    EXPECT_EQ(""s, filter_trackers());
    EXPECT_EQ(""s, filter_text());
    EXPECT_EQ((std::vector{ "mode"s, "site"s, "text"s }), log);

    // the search text that the text filter hadn't taken yet is gone too
    text_timer().fire();
    EXPECT_EQ(""s, filter_text());
}

TEST_F(AppFilterCountsTest, clearsSearchTextThatTheTextFilterHasntTaken)
{
    auto counts = FilterCounts{ list_, prefs_, timer_maker_ };
    auto changes = 0;
    auto const tag = counts.text_changed.connect_scoped([&changes] { ++changes; });

    counts.set_text("alpha"sv);
    counts.clear_filters();
    EXPECT_EQ(1, changes);
    EXPECT_EQ(""s, counts.text());
    EXPECT_FALSE(text_timer().isRunning());

    // blank search text has nothing to clear
    counts.clear_filters();
    EXPECT_EQ(1, changes);
}
