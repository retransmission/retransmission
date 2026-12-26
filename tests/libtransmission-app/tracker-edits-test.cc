// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstddef> // ptrdiff_t, size_t
#include <cstdint> // int64_t
#include <ctime>
#include <deque>
#include <iterator> // std::begin()
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/announce-list.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>

#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-details.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/tracker-edits.h"

#include "mock-rpc-session-test.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace tr::app
{
// so failures print the set
// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(TrackerListSet const& set, std::ostream* os)
{
    *os << "{ ids:";
    for (auto const id : set.ids) {
        *os << ' ' << id;
    }
    *os << ", tracker_list: \"";
    for (auto const ch : set.tracker_list) {
        if (ch == '\n') {
            *os << "\\n";
        } else {
            *os << ch;
        }
    }
    *os << "\" }";
}

// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(TrackerActions const& actions, std::ostream* os)
{
    *os << "{ edit: " << (actions.edit != nullptr ? actions.edit->id() : 0) << ", add: " << actions.add
        << ", remove: " << actions.remove << " }";
}
} // namespace tr::app

namespace
{

using namespace std::literals;
using tr::app::RequestError;
using tr::app::Torrent;
using tr::app::TorrentDetails;
using tr::app::TorrentList;
using tr::app::TrackerActions;
using tr::app::TrackerEditor;
using tr::app::TrackerListSet;
using tr::app::TrackerRef;
using tr::app::TrackerRow;
using tr::app::TrackerRows;
using tr::app::TrackerTextForm;
using ParseError = tr_announce_list::ParseError;
using Submitted = TrackerTextForm::Submitted;

constexpr auto Now = time_t{ 1'700'000'000 };

auto constexpr A = "https://a.example/announce"sv;
auto constexpr B = "https://b.example/announce"sv;
auto constexpr C = "udp://c.example:6969/announce"sv;
auto constexpr D = "https://d.example/announce"sv;

auto constexpr Refusal = R"({"jsonrpc":"2.0","id":1,"error":{"code":2,"message":"invalid tracker list"}})"sv;

// a `trackers` entry: its tier's current tracker, or a backup
[[nodiscard]] tr_variant::Map make_tier_tracker(std::string_view const announce, int64_t const tier, bool const is_backup)
{
    auto tracker = make_tracker(announce, {}, tier);
    tracker.try_emplace(TR_KEY_is_backup, is_backup);
    return tracker;
}

class AppTrackerEditsTest : public MockRpcSessionTest
{
protected:
    // Lists a torrent whose session reports `tracker_list`: one URL per line, a blank line between tiers.
    // Its `tracker_stats()` hold the same trackers. Its info hash is `hash_of`'s, by default its own.
    void add_torrent(tr_torrent_id_t const id, std::string_view const tracker_list, tr_torrent_id_t const hash_of = 0)
    {
        auto list = tr_announce_list{};
        ASSERT_TRUE(list.parse(tracker_list)) << tracker_list;
        auto const hash_string = fmt::format("{:040x}", hash_of != 0 ? hash_of : id);
        update(make_row(
            id,
            kv(TR_KEY_hash_string, hash_string),
            kv(TR_KEY_tracker_list, tracker_list),
            kv(TR_KEY_trackers, trackers_of(list)),
            kv(TR_KEY_tracker_stats, trackers_of(list))));
    }

    // Lists torrent `from` again as `to`, as a restarted daemon may.
    void renumber(tr_torrent_id_t const from, tr_torrent_id_t const to)
    {
        auto const tracker_list = std::string{ find(from)->tracker_list().sv() };
        session_.torrents().update(
            make_args(make_list(), std::vector<tr_torrent_id_t>{ from }),
            TorrentList::Coverage::Partial,
            Now);
        add_torrent(to, tracker_list, from);
    }

    // Lists a torrent with trackers whose session reports no `tracker_list`, as before 4.0.
    void add_old_torrent(tr_torrent_id_t const id, std::string_view const tracker_list)
    {
        auto list = tr_announce_list{};
        ASSERT_TRUE(list.parse(tracker_list)) << tracker_list;
        update(make_row(id, kv(TR_KEY_trackers, trackers_of(list)), kv(TR_KEY_tracker_stats, trackers_of(list))));
    }

    // Lists a torrent whose session reports only `tracker_stats`, in that order
    void add_torrent_reporting(tr_torrent_id_t const id, tr_variant::Vector trackers)
    {
        update(make_row(id, kv(TR_KEY_tracker_stats, std::move(trackers))));
    }

    // Lists a torrent whose reported `tracker_list` this client can't read, as another version's session might.
    void add_unreadable_torrent(tr_torrent_id_t const id)
    {
        update(make_row(
            id,
            kv(TR_KEY_tracker_list, "not a url\n"sv),
            kv(TR_KEY_trackers, make_list(make_tracker("not a url"sv)))));
    }

    [[nodiscard]] Torrent const* find(tr_torrent_id_t const id) const
    {
        return session_.torrents().find(id);
    }

    // the listed torrents among `ids`, in that order
    [[nodiscard]] std::vector<Torrent const*> shown(std::vector<tr_torrent_id_t> const& ids) const
    {
        return session_.torrents().find(ids);
    }

    // the `tracker_list` set by each `torrent_set` among `requests`, sorted by ids:
    // the client sends requests on parallel connections, so they reach the mock in any order
    [[nodiscard]] static std::vector<TrackerListSet> sets_sent(std::vector<Request> const& requests)
    {
        auto sets = std::vector<TrackerListSet>{};
        for (auto const& req : requests) {
            if (req.method == "torrent_set"sv) {
                auto const list = req.params.value_if<std::string_view>(TR_KEY_tracker_list).value_or(""sv);
                sets.push_back({ .ids = req.ids, .tracker_list = std::string{ list } });
            }
        }
        std::ranges::sort(sets, {}, &TrackerListSet::ids);
        return sets;
    }

    void update(tr_variant::Map row)
    {
        session_.torrents().update(make_args(make_list(std::move(row))), TorrentList::Coverage::Partial, Now);
    }

    // Sends two tracker sets against a server that answers `replies` then hangs, waits for one set
    // to fail and `expected_requests` to reach the server, then stops and verifies the edit ends silent.
    void expect_stop_silences_failure(std::deque<std::string> replies, size_t const expected_requests)
    {
        connect();
        add_torrent(1, A);
        add_torrent(2, B);
        std::ignore = take_requests(2U); // the list's fetches of what the new rows lack

        server_.answer_only(std::move(replies));

        auto editor = TrackerEditor{ session_ };
        auto results = Emissions{ editor.done };
        auto set_results = Emissions{ session_.torrent_set_done };
        EXPECT_TRUE(editor.send(
            std::vector<TrackerListSet>{
                { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, C) },
                { .ids = { 2 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", B, C) },
            }));
        std::ignore = take_requests(expected_requests);
        ASSERT_TRUE(loop_.pump_until([&set_results] { return !std::empty(set_results); }));
        ASSERT_EQ(1U, std::size(set_results));
        ASSERT_TRUE(std::get<tr::app::Session::SetResult>(set_results.front()).error);
        EXPECT_TRUE(std::empty(results));

        session_.stop();
        EXPECT_FALSE(editor.pending());
        EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
        loop_.drain();
        EXPECT_EQ(1U, std::size(results));
    }

private:
    // a tier's first tracker is the one it announces to, as when the session starts; the rest are backups
    [[nodiscard]] static tr_variant::Vector trackers_of(tr_announce_list const& list)
    {
        auto trackers = tr_variant::Vector{};
        auto prev_tier = std::optional<tr_tracker_tier_t>{};
        for (auto const& tracker : list) {
            trackers.emplace_back(make_tier_tracker(tracker.announce.sv(), tracker.tier, prev_tier == tracker.tier));
            prev_tier = tracker.tier;
        }
        return trackers;
    }
};

// --- add

TEST_F(AppTrackerEditsTest, addNamesTheFirstBadLineAndPlansNothing)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_add(shown({ 1 }), fmt::format("{:s}\n  not a url \n{:s}\n", B, C));
    EXPECT_TRUE(std::empty(edit.sets));
    EXPECT_EQ((ParseError{ .line = 2U, .kind = ParseError::Kind::NotATracker, .url = "not a url", .offset = 29U }), edit.error);
}

TEST_F(AppTrackerEditsTest, addNamesAUrlTypedTwice)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_add(shown({ 1 }), fmt::format("{:s}\n\n{:s}\n", B, B));
    EXPECT_TRUE(std::empty(edit.sets));
    EXPECT_EQ(
        (ParseError{ .line = 3U, .kind = ParseError::Kind::Duplicate, .url = std::string{ B }, .offset = 28U }),
        edit.error);
}

// one set per resulting list, so torrents that share a list share a request
TEST_F(AppTrackerEditsTest, addSharesASetAmongTorrentsLeftWithTheSameList)
{
    add_torrent(1, A);
    add_torrent(2, B);
    add_torrent(3, A);

    auto const edit = tr::app::plan_tracker_add(shown({ 1, 2, 3 }), D);
    EXPECT_FALSE(edit.error);
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1, 3 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, D) },
        { .ids = { 2 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", B, D) },
    };
    EXPECT_EQ(expected, edit.sets);
}

// Each added URL gets a tier of its own, so each is announced to,
// whether or not the text puts a blank line between them.
TEST_F(AppTrackerEditsTest, addGivesEachUrlItsOwnTier)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_add(shown({ 1 }), fmt::format("{:s}\n{:s}\n\n{:s}\n", B, C, D));
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n\n{:s}\n\n{:s}\n", A, B, C, D) },
    };
    EXPECT_EQ(expected, edit.sets);
}

TEST_F(AppTrackerEditsTest, addSkipsWhatATorrentHasAndATorrentThatGainsNothing)
{
    add_torrent(1, A);
    add_torrent(2, fmt::format("{:s}\n\n{:s}\n", A, B));

    auto const edit = tr::app::plan_tracker_add(shown({ 1, 2 }), fmt::format("{:s}\n{:s}\n", A, B));
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, B) },
    };
    EXPECT_EQ(expected, edit.sets);

    auto const nothing_new = tr::app::plan_tracker_add(shown({ 2 }), A);
    EXPECT_FALSE(nothing_new.error);
    EXPECT_TRUE(std::empty(nothing_new.sets));
}

TEST_F(AppTrackerEditsTest, addToATorrentWithNoTrackersStartsItsList)
{
    update(make_row(
        1,
        kv(TR_KEY_name, "alpha"sv),
        kv(TR_KEY_hash_string, fmt::format("{:040x}", 1)),
        kv(TR_KEY_tracker_list, ""sv)));

    auto const edit = tr::app::plan_tracker_add(shown({ 1 }), A);
    auto const expected = std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n", A) } };
    EXPECT_EQ(expected, edit.sets);
}

// A set replaces the whole list, so a torrent whose list the session doesn't report is left alone.
TEST_F(AppTrackerEditsTest, aTorrentWhoseListIsNotReportedGetsNoSet)
{
    add_old_torrent(1, A);
    add_torrent(2, A);

    EXPECT_FALSE(tr::app::can_edit_trackers(*find(1)));
    EXPECT_TRUE(tr::app::can_edit_trackers(*find(2)));

    auto const edit = tr::app::plan_tracker_add(shown({ 1, 2 }), B);
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 2 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, B) },
    };
    EXPECT_EQ(expected, edit.sets);
    EXPECT_TRUE(std::empty(tr::app::plan_tracker_replace(*find(1), B).sets));

    auto const refs = std::vector<TrackerRef>{ { .torrent_id = 1, .announce = std::string{ A } } };
    EXPECT_TRUE(std::empty(tr::app::plan_tracker_remove(session_.torrents(), refs)));
}

// `tracker_stats` also lists the session's `default_trackers`, which aren't the torrent's to edit.
TEST_F(AppTrackerEditsTest, defaultTrackersCannotBeRemoved)
{
    auto const selected = std::vector<TrackerRef>{ { .torrent_id = 1, .announce = std::string{ D } } };
    add_torrent(1, A);
    update(make_row(1, kv(TR_KEY_tracker_stats, make_list(make_tracker(A), make_tracker(D, {}, 1)))));
    EXPECT_FALSE(tr::app::tracker_actions(shown({ 1 }), selected, false).remove);

    // a torrent with no trackers of its own can get some
    add_torrent(1, ""sv);
    update(make_row(1, kv(TR_KEY_tracker_stats, make_list(make_tracker(D)))));
    auto const actions = tr::app::tracker_actions(shown({ 1 }), selected, false);
    EXPECT_TRUE(actions.add);
    EXPECT_EQ(find(1), actions.edit);
    EXPECT_FALSE(actions.remove);
}

// A set replaces the whole list, so a list this client can't read is left alone.
TEST_F(AppTrackerEditsTest, aListThisClientCannotReadIsNotEdited)
{
    add_unreadable_torrent(1);

    EXPECT_FALSE(tr::app::can_edit_trackers(*find(1)));
    EXPECT_EQ(TrackerActions{}, tr::app::tracker_actions(shown({ 1 }), {}, false));
    EXPECT_TRUE(std::empty(tr::app::plan_tracker_add(shown({ 1 }), A).sets));
    EXPECT_TRUE(std::empty(tr::app::plan_tracker_replace(*find(1), A).sets));
}

// --- replace

TEST_F(AppTrackerEditsTest, replaceSendsTheTextAsTheSessionWritesIt)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_replace(*find(1), fmt::format("  {:s} \r\n\n\n{:s}", B, C));
    EXPECT_FALSE(edit.error);
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", B, C) },
    };
    EXPECT_EQ(expected, edit.sets);
}

TEST_F(AppTrackerEditsTest, replaceWithTheSameListSendsNothing)
{
    add_torrent(1, fmt::format("{:s}\n{:s}\n\n{:s}\n", A, B, C));

    auto const edit = tr::app::plan_tracker_replace(*find(1), fmt::format("\n{:s}\r\n{:s}\n\n\n{:s}", B, A, C));
    EXPECT_FALSE(edit.error);
    EXPECT_TRUE(std::empty(edit.sets));
}

TEST_F(AppTrackerEditsTest, replaceNamesTheBadLine)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_replace(*find(1), fmt::format("{:s}\n{:s}\n", A, "nope"sv));
    EXPECT_TRUE(std::empty(edit.sets));
    EXPECT_EQ((ParseError{ .line = 2U, .kind = ParseError::Kind::NotATracker, .url = "nope", .offset = 27U }), edit.error);
}

TEST_F(AppTrackerEditsTest, replaceWithNothingRemovesEveryTracker)
{
    add_torrent(1, A);

    auto const edit = tr::app::plan_tracker_replace(*find(1), "\n \n"sv);
    auto const expected = std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = "" } };
    EXPECT_EQ(expected, edit.sets);
}

// --- remove

TEST_F(AppTrackerEditsTest, removeSendsEachTorrentsListWithoutItsPickedTrackers)
{
    add_torrent(1, fmt::format("{:s}\n\n{:s}\n", A, B));
    add_torrent(2, fmt::format("{:s}\n\n{:s}\n", A, B));
    add_torrent(3, fmt::format("{:s}\n{:s}\n\n{:s}\n", A, C, B));

    auto const refs = std::vector<TrackerRef>{
        { .torrent_id = 3, .announce = std::string{ C } },
        { .torrent_id = 1, .announce = std::string{ A } },
        { .torrent_id = 2, .announce = std::string{ A } },
        { .torrent_id = 3, .announce = std::string{ B } },
    };
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 3 }, .tracker_list = fmt::format("{:s}\n", A) },
        { .ids = { 1, 2 }, .tracker_list = fmt::format("{:s}\n", B) },
    };
    EXPECT_EQ(expected, tr::app::plan_tracker_remove(session_.torrents(), refs));
}

// The rows may be older than the list; a tracker that's gone is not a reason to send.
TEST_F(AppTrackerEditsTest, removeSkipsTrackersAndTorrentsThatAreGone)
{
    add_torrent(1, A);

    auto const refs = std::vector<TrackerRef>{
        { .torrent_id = 1, .announce = std::string{ B } },
        { .torrent_id = 99, .announce = std::string{ A } },
    };
    EXPECT_TRUE(std::empty(tr::app::plan_tracker_remove(session_.torrents(), refs)));
}

TEST_F(AppTrackerEditsTest, removeOfEveryTrackerSendsAnEmptyList)
{
    add_torrent(1, A);

    auto const refs = std::vector<TrackerRef>{ { .torrent_id = 1, .announce = std::string{ A } } };
    auto const expected = std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = "" } };
    EXPECT_EQ(expected, tr::app::plan_tracker_remove(session_.torrents(), refs));
}

// --- actions

TEST_F(AppTrackerEditsTest, oneShownTorrentIsTheOneToEdit)
{
    add_torrent(1, A);

    auto const actions = tr::app::tracker_actions(shown({ 1 }), {}, false);
    EXPECT_EQ(find(1), actions.edit);
    EXPECT_TRUE(actions.add);
    EXPECT_FALSE(actions.remove) << "no tracker is selected";
}

TEST_F(AppTrackerEditsTest, withSeveralShownNoneIsEdited)
{
    add_torrent(1, A);
    add_torrent(2, fmt::format("{:s}\n\n{:s}\n", A, B));
    auto const both_shown = shown({ 1, 2 });

    EXPECT_EQ((TrackerActions{ .add = true }), tr::app::tracker_actions(both_shown, {}, false));

    auto const one = std::vector<TrackerRef>{ { .torrent_id = 2, .announce = std::string{ A } },
                                              { .torrent_id = 2, .announce = std::string{ B } } };
    EXPECT_EQ((TrackerActions{ .add = true, .remove = true }), tr::app::tracker_actions(both_shown, one, false))
        << "selecting one torrent's trackers doesn't pick it to edit";
}

TEST_F(AppTrackerEditsTest, actionsSkipTorrentsWhoseListIsNotReported)
{
    add_old_torrent(1, A);
    add_torrent(2, A);

    auto const refs = std::vector<TrackerRef>{ { .torrent_id = 1, .announce = std::string{ A } } };
    EXPECT_EQ(TrackerActions{}, tr::app::tracker_actions(shown({ 1 }), refs, false));
    EXPECT_EQ((TrackerActions{ .add = true }), tr::app::tracker_actions(shown({ 1, 2 }), refs, false));
}

TEST_F(AppTrackerEditsTest, aSelectedTrackerOfATorrentNotShownIsSkipped)
{
    add_torrent(1, A);
    add_torrent(2, A);

    auto const refs = std::vector<TrackerRef>{ { .torrent_id = 2, .announce = std::string{ A } } };
    EXPECT_EQ((TrackerActions{ .edit = find(1), .add = true }), tr::app::tracker_actions(shown({ 1 }), refs, false));
}

// Each edit starts from the list a pending one changes, so every button waits for it.
TEST_F(AppTrackerEditsTest, aPendingEditDisablesEveryAction)
{
    add_torrent(1, A);

    auto const refs = std::vector<TrackerRef>{ { .torrent_id = 1, .announce = std::string{ A } } };
    EXPECT_EQ(
        (TrackerActions{ .edit = find(1), .add = true, .remove = true }),
        tr::app::tracker_actions(shown({ 1 }), refs, false));
    EXPECT_EQ(TrackerActions{}, tr::app::tracker_actions(shown({ 1 }), refs, true));
}

// --- the editor

TEST_F(AppTrackerEditsTest, theEditorSendsEachSetAndFiresOnceAllAreAnswered)
{
    connect();
    add_torrent(1, A);
    add_torrent(2, B);

    auto editor = TrackerEditor{ session_ };
    auto results = std::vector<std::optional<RequestError>>{};
    auto const tag = editor.done.connect_scoped(
        [&results](std::optional<RequestError> const& error) { results.push_back(error); });

    auto const sets = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, C) },
        { .ids = { 2 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", B, C) },
    };
    EXPECT_TRUE(editor.send(sets));
    EXPECT_TRUE(editor.pending());

    // each set, then its re-fetch
    EXPECT_EQ(sets, sets_sent(take_requests(4U)));
    ASSERT_TRUE(loop_.pump_until([&results] { return !std::empty(results); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
    EXPECT_FALSE(editor.pending());
}

TEST_F(AppTrackerEditsTest, theEditorReportsARefusal)
{
    connect();
    server_.set_body_override(std::string{ Refusal });

    auto editor = TrackerEditor{ session_ };
    auto results = std::vector<std::optional<RequestError>>{};
    auto const tag = editor.done.connect_scoped(
        [&results](std::optional<RequestError> const& error) { results.push_back(error); });

    EXPECT_TRUE(editor.send(std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = std::string{ A } } }));
    ASSERT_TRUE(loop_.pump_until([&results] { return !std::empty(results); }));
    ASSERT_EQ(1U, std::size(results));
    ASSERT_TRUE(results.front());
    EXPECT_EQ(RequestError::Kind::Refused, results.front()->kind);
    EXPECT_EQ("invalid tracker list", results.front()->message);
}

TEST_F(AppTrackerEditsTest, theEditorSendsNothingForNoSets)
{
    connect();

    auto editor = TrackerEditor{ session_ };
    auto fired = false;
    auto const tag = editor.done.connect_scoped([&fired](std::optional<RequestError> const& /*error*/) { fired = true; });

    EXPECT_FALSE(editor.send({}));
    EXPECT_FALSE(editor.send(std::vector<TrackerListSet>{ { .ids = {}, .tracker_list = std::string{ A } } }));
    EXPECT_FALSE(editor.pending());
    EXPECT_TRUE(no_requests());
    EXPECT_FALSE(fired);
}

// A stop ends a pending edit right away, so a dialog waiting on the editor never hangs,
// and the edit was for the stopped session's torrents, so it reports nothing.
TEST_F(AppTrackerEditsTest, aStopEndsThePendingEditUnreported)
{
    connect();
    server_.answer_nothing();

    auto editor = TrackerEditor{ session_ };
    auto results = std::vector<std::optional<RequestError>>{};
    auto const tag = editor.done.connect_scoped(
        [&results](std::optional<RequestError> const& error) { results.push_back(error); });

    EXPECT_TRUE(editor.send(std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = std::string{ A } } }));
    std::ignore = take_requests(1U);

    session_.stop();
    EXPECT_FALSE(editor.pending());
    EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
    loop_.drain();
    EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
}

// The report would come after the stop, about the stopped session's torrents.
TEST_F(AppTrackerEditsTest, aStopSilencesAFailureFromEarlierInTheSameEdit)
{
    // the session refuses whichever set reaches it first, and never answers the other
    expect_stop_silences_failure({ std::string{ Refusal } }, 2U);
}

// Even while another set is in its follow-up re-fetch, stopping drops the earlier refusal.
TEST_F(AppTrackerEditsTest, aStopSilencesAFailureWhileAnotherSetReFetches)
{
    // the session refuses whichever set reaches it first and takes the other, but never answers its re-fetch
    expect_stop_silences_failure({ std::string{ Refusal }, std::string{} }, 3U);
}

// An edit sent right after a stop still reports its own refusal.
TEST_F(AppTrackerEditsTest, anEditSentRightAfterAStopStillReportsItsRefusal)
{
    connect();
    server_.answer_nothing();

    auto editor = TrackerEditor{ session_ };
    auto results = Emissions{ editor.done };
    EXPECT_TRUE(editor.send(std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = std::string{ A } } }));
    std::ignore = take_requests(1U);

    server_.answer_only({ std::string{ Refusal } });
    session_.stop();
    rpc_.start(server_.url());
    ASSERT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
    EXPECT_FALSE(editor.pending());

    // Sent before the old session's cancelled callbacks drain on the UI loop.
    EXPECT_TRUE(editor.send(std::vector<TrackerListSet>{ { .ids = { 2 }, .tracker_list = std::string{ B } } }));
    ASSERT_TRUE(loop_.pump_until([&results] { return std::size(results) >= 2U; }));
    ASSERT_EQ(2U, std::size(results));
    ASSERT_TRUE(results.back().has_value());
    EXPECT_EQ(RequestError::Kind::Refused, results.back()->kind);
}

// A slot may destroy the editor, as a dialog that closes on success does.
TEST_F(AppTrackerEditsTest, aSlotMayDestroyTheEditor)
{
    connect();

    auto editor = std::make_unique<TrackerEditor>(session_);
    auto fired = false;
    editor->done.connect([&editor, &fired](std::optional<RequestError> const& /*error*/) {
        fired = true;
        editor.reset();
    });

    EXPECT_TRUE(editor->send(std::vector<TrackerListSet>{ { .ids = { 1 }, .tracker_list = std::string{ A } } }));
    ASSERT_TRUE(loop_.pump_until([&fired] { return fired; }));
    EXPECT_EQ(nullptr, editor);
}

// --- the text form

TEST_F(AppTrackerEditsTest, formAddSendsToTheTorrentsItOpenedWith)
{
    connect();
    add_torrent(1, A);
    add_torrent(2, A);

    auto form = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1 }) };
    auto results = std::vector<std::optional<RequestError>>{};
    auto const tag = form.done().connect_scoped(
        [&results](std::optional<RequestError> const& error) { results.push_back(error); });

    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::Sent }), form.submit(B));
    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n\n{:s}\n", A, B) },
    };
    EXPECT_EQ(expected, sets_sent(take_requests(2U)));
    ASSERT_TRUE(loop_.pump_until([&results] { return !std::empty(results); }));
    EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
}

TEST_F(AppTrackerEditsTest, formReturnsABadLineAndSendsNothing)
{
    connect();
    add_torrent(1, A);
    std::ignore = take_requests(1U); // the info fetch for the new, nameless row

    auto form = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1 }) };
    auto const expected = ParseError{ .line = 2U, .kind = ParseError::Kind::NotATracker, .url = "nope", .offset = 27U };
    EXPECT_EQ((std::variant<Submitted, ParseError>{ expected }), form.submit(fmt::format("{:s}\nnope\n", B)));
    EXPECT_TRUE(no_requests());
}

TEST_F(AppTrackerEditsTest, formAddOfNothingNewSendsNothing)
{
    connect();
    add_torrent(1, A);
    std::ignore = take_requests(1U); // the info fetch for the new, nameless row

    auto form = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1 }) };
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NothingNew }), form.submit(A));
    EXPECT_TRUE(no_requests());
}

TEST_F(AppTrackerEditsTest, formEditOfTheSameListSendsNothing)
{
    connect();
    add_torrent(1, A);
    std::ignore = take_requests(1U); // the info fetch for the new, nameless row

    auto form = TrackerTextForm{ session_, TrackerTextForm::Mode::Edit, shown({ 1 }) };
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::Unchanged }), form.submit(A));
    EXPECT_TRUE(no_requests());
}

// A restarted daemon may renumber its torrents: the form edits the one it opened with,
// not whichever now has its id.
TEST_F(AppTrackerEditsTest, formFollowsItsTorrentToANewId)
{
    connect();
    add_torrent(1, A);

    auto form = TrackerTextForm{ session_, TrackerTextForm::Mode::Edit, shown({ 1 }) };
    renumber(1, 7);
    add_torrent(1, C, 99);

    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::Sent }), form.submit(B));
    auto const expected = std::vector<TrackerListSet>{ { .ids = { 7 }, .tracker_list = fmt::format("{:s}\n", B) } };
    EXPECT_EQ(expected, sets_sent(take_requests(2U)));
}

// e.g. while the list is fetched anew after a renumbering: the dialog keeps the text for another try
TEST_F(AppTrackerEditsTest, aFormWhoseTorrentsAreNotListedSendsNothing)
{
    connect();
    add_torrent(1, A);
    std::ignore = take_requests(1U); // the info fetch for the new, nameless row

    auto add = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1 }) };
    auto edit = TrackerTextForm{ session_, TrackerTextForm::Mode::Edit, shown({ 1 }) };
    renumber(1, 7);
    std::ignore = take_requests(1U); // the info fetch for the renumbered row
    session_.torrents().update(make_args(make_list(), std::vector<tr_torrent_id_t>{ 7 }), TorrentList::Coverage::Partial, Now);

    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NotListed }), add.submit(B));
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NotListed }), edit.submit(B));
    EXPECT_TRUE(no_requests());
}

// A `MainStats` poll carries `hash_string` before `MainAll` brings `name` and `tracker_list`;
// adding against that half-loaded row would overwrite existing trackers with only the new one.
TEST_F(AppTrackerEditsTest, aFormWaitsForTrackersOnAStatsOnlyRow)
{
    connect();
    add_torrent(1, A);
    add_torrent(2, A);
    std::ignore = take_requests(2U); // the info fetches for the new, nameless rows

    auto add = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1 }) };
    auto multi_add = TrackerTextForm{ session_, TrackerTextForm::Mode::Add, shown({ 1, 2 }) };
    auto edit = TrackerTextForm{ session_, TrackerTextForm::Mode::Edit, shown({ 1 }) };

    // torrent 1 is removed and re-added as 3; a `MainStats` poll arrives before `MainAll`
    update(make_row(3, kv(TR_KEY_hash_string, fmt::format("{:040x}", 1))));
    std::ignore = take_requests(1U); // `need_info` MainAll fetch still in flight

    EXPECT_FALSE(tr::app::can_edit_trackers(*find(3)));
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NotListed }), add.submit(B));
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NotListed }), multi_add.submit(B));
    EXPECT_EQ((std::variant<Submitted, ParseError>{ Submitted::NotListed }), edit.submit(""sv));
    EXPECT_TRUE(no_requests());
}

// --- the rows

// a row as "<torrent id> <announce URL>"
[[nodiscard]] std::string row_of(tr_torrent_id_t const id, std::string_view const announce)
{
    return fmt::format("{:d} {:s}", id, announce);
}

[[nodiscard]] std::string row_text(TrackerRow const& row)
{
    return row_of(row.torrent_id, row.tracker.announce.sv());
}

[[nodiscard]] std::vector<std::string> rows_text(TrackerRows const& rows)
{
    auto texts = std::vector<std::string>{};
    for (auto const& row : rows.rows()) {
        texts.push_back(row_text(row));
    }
    return texts;
}

// Follows a TrackerRows' signals as a view does, keeping its own copy of the rows.
// Checks that a "before" signal fires while the rows still match that copy.
class RowsView
{
public:
    explicit RowsView(TrackerRows& rows)
        : rows_{ rows }
        , connections_{
            rows.row_inserting.connect_scoped([this](size_t const row) {
                EXPECT_LE(row, std::size(shown_));
                EXPECT_EQ(std::size(shown_), std::size(rows_.rows()));
            }),
            rows.row_removing.connect_scoped([this](size_t const row) {
                EXPECT_LT(row, std::size(shown_));
                EXPECT_EQ(std::size(shown_), std::size(rows_.rows()));
            }),
            rows.row_inserted.connect_scoped([this](size_t const row) {
                events_.push_back(fmt::format("+{:d}", row));
                shown_.insert(std::begin(shown_) + static_cast<std::ptrdiff_t>(row), row_text(rows_.rows()[row]));
            }),
            rows.row_changed.connect_scoped([this](size_t const row) {
                events_.push_back(fmt::format("~{:d}", row));
                shown_.at(row) = row_text(rows_.rows()[row]);
            }),
            rows.row_removed.connect_scoped([this](size_t const row) {
                events_.push_back(fmt::format("-{:d}", row));
                shown_.erase(std::begin(shown_) + static_cast<std::ptrdiff_t>(row));
            }),
        }
    {
    }

    // the signals since the last call: "+1" inserted row 1, "~1" changed it, "-1" removed it
    [[nodiscard]] std::vector<std::string> take_events()
    {
        return std::exchange(events_, {});
    }

    // the view's copy of the rows, as `row_text()` writes them
    [[nodiscard]] constexpr auto const& shown() const noexcept
    {
        return shown_;
    }

private:
    TrackerRows const& rows_;
    std::vector<std::string> events_;
    std::vector<std::string> shown_;
    std::array<sigslot::scoped_connection, 5U> connections_;
};

// Rows of torrents shown together are in torrent id order. A torrent's rows follow its tiers,
// and a tier's current tracker comes before its backups, which are in URL order.
TEST_F(AppTrackerEditsTest, rowsAreInOneOrder)
{
    add_torrent_reporting(
        2,
        make_list(
            make_tier_tracker(C, 1, false),
            make_tier_tracker(B, 0, true),
            make_tier_tracker(D, 0, false),
            make_tier_tracker(A, 0, true)));
    add_torrent(1, C);

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 2, 1 });
    auto rows = TrackerRows{ session_, details, prefs_ };
    auto view = RowsView{ rows };
    prefs_.set(TR_KEY_show_backup_trackers, true);

    auto const expected = std::vector{ row_of(1, C), row_of(2, D), row_of(2, A), row_of(2, B), row_of(2, C) };
    EXPECT_EQ(expected, rows_text(rows));
    EXPECT_EQ(expected, view.shown());
}

TEST_F(AppTrackerEditsTest, backupsAreRowsOnlyWhileShown)
{
    add_torrent(1, fmt::format("{:s}\n{:s}\n\n{:s}\n", A, B, C));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    auto rows = TrackerRows{ session_, details, prefs_ };
    auto view = RowsView{ rows };

    rows.refresh();
    EXPECT_EQ((std::vector<std::string>{ "+0", "+1" }), view.take_events());
    EXPECT_EQ((std::vector{ row_of(1, A), row_of(1, C) }), view.shown());

    prefs_.set(TR_KEY_show_backup_trackers, true);
    EXPECT_EQ((std::vector<std::string>{ "~0", "+1", "~2" }), view.take_events());
    EXPECT_EQ((std::vector{ row_of(1, A), row_of(1, B), row_of(1, C) }), view.shown());

    prefs_.set(TR_KEY_show_backup_trackers, true);
    EXPECT_TRUE(std::empty(view.take_events())) << "the same setting refreshes nothing";

    prefs_.set(TR_KEY_show_backup_trackers, false);
    EXPECT_EQ((std::vector<std::string>{ "~0", "-1", "~1" }), view.take_events());
    EXPECT_EQ(rows_text(rows), view.shown());
}

// A row that stays fires `row_changed` at each refresh, so its view redraws the time-relative text.
TEST_F(AppTrackerEditsTest, aRefreshNamesEachRowItTouches)
{
    add_torrent(1, fmt::format("{:s}\n\n{:s}\n", A, B));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    auto rows = TrackerRows{ session_, details, prefs_ };
    auto view = RowsView{ rows };
    rows.refresh();
    std::ignore = view.take_events();

    add_torrent(1, fmt::format("{:s}\n\n{:s}\n", A, C));
    rows.refresh();
    EXPECT_EQ((std::vector<std::string>{ "~0", "-1", "+1" }), view.take_events());
    EXPECT_EQ((std::vector{ row_of(1, A), row_of(1, C) }), view.shown());

    details.set_ids({});
    rows.refresh();
    EXPECT_EQ((std::vector<std::string>{ "-0", "-0" }), view.take_events());
    EXPECT_TRUE(std::empty(view.shown()));
}

TEST_F(AppTrackerEditsTest, actionsReadTheSelectedRows)
{
    add_torrent(1, A);
    add_old_torrent(2, B);

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1, 2 });
    auto rows = TrackerRows{ session_, details, prefs_ };
    rows.refresh();
    ASSERT_EQ((std::vector{ row_of(1, A), row_of(2, B) }), rows_text(rows));

    auto const select = [&rows](size_t const row) {
        return rows.actions(std::span{ &row, 1U });
    };
    EXPECT_EQ((TrackerActions{ .add = true }), rows.actions({}));
    EXPECT_EQ((TrackerActions{ .add = true, .remove = true }), select(0U));
    EXPECT_EQ((TrackerActions{ .add = true }), select(1U)) << "its torrent's list is not reported";
    EXPECT_EQ((TrackerActions{ .add = true }), select(2U)) << "no such row";

    details.set_ids({ 1 });
    rows.refresh();
    EXPECT_EQ((TrackerActions{ .edit = find(1), .add = true }), rows.actions({}));
}

TEST_F(AppTrackerEditsTest, removeSendsTheSelectedRowsTrackers)
{
    connect();
    add_torrent(1, fmt::format("{:s}\n\n{:s}\n", A, B));
    add_torrent(2, A);

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1, 2 });
    std::ignore = take_requests(1U);
    auto rows = TrackerRows{ session_, details, prefs_ };
    rows.refresh();
    ASSERT_EQ((std::vector{ row_of(1, A), row_of(1, B), row_of(2, A) }), rows_text(rows));

    auto results = std::vector<std::optional<RequestError>>{};
    auto const tag = rows.removed().connect_scoped(
        [&results](std::optional<RequestError> const& error) { results.push_back(error); });

    auto const selected = std::vector<size_t>{ 1U, 2U };
    EXPECT_TRUE(rows.remove(selected));
    EXPECT_EQ(TrackerActions{}, rows.actions(selected)) << "every button waits for the session";
    EXPECT_FALSE(rows.remove(selected));

    auto const expected = std::vector<TrackerListSet>{
        { .ids = { 1 }, .tracker_list = fmt::format("{:s}\n", A) },
        { .ids = { 2 }, .tracker_list = "" },
    };
    EXPECT_EQ(expected, sets_sent(take_requests(2U)));
    ASSERT_TRUE(loop_.pump_until([&results] { return !std::empty(results); }));
    EXPECT_EQ((std::vector<std::optional<RequestError>>{ std::nullopt }), results);
    EXPECT_TRUE(rows.actions(selected).remove);
}

TEST_F(AppTrackerEditsTest, removeOfNoRowSendsNothing)
{
    connect();
    add_torrent(1, A);

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto rows = TrackerRows{ session_, details, prefs_ };
    rows.refresh();

    auto const past_the_end = size_t{ 1U };
    EXPECT_FALSE(rows.remove({}));
    EXPECT_FALSE(rows.remove(std::span{ &past_the_end, 1U }));
    EXPECT_TRUE(no_requests());
}

} // namespace
