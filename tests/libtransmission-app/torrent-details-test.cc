// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/converters.h>
#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/file-tree.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-details.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

#include "../libtransmission/fake-timer.h"
#include "mock-rpc-session-test.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using tr::app::AllDetailsParts;
using tr::app::DetailsPart;
using tr::app::DetailsParts;
using tr::app::FileTree;
using tr::app::LabelsField;
using tr::app::OptionNumber;
using tr::app::Session;
using tr::app::TorrentDetails;
using tr::app::TorrentKeySet;
using tr::app::TorrentLabels;
using tr::app::TorrentList;
using Ids = TorrentList::Ids;

constexpr auto Now = time_t{ 1'700'000'000 };

// the `fields` of a `torrent_get` for `keys`
[[nodiscard]] std::vector<std::string> field_names(TorrentKeySet const keys)
{
    auto names = std::vector<std::string>{};
    for (auto const key : tr::app::torrent_keys(keys)) {
        names.emplace_back(tr_quark_get_string_view(key));
    }
    return names;
}

class AppTorrentDetailsTest : public MockRpcSessionTest
{
protected:
    void SetUp() override
    {
        connect();
    }

    // applies `rows`, and the `removed` ids, as a fetch for some torrents would
    void update_list(tr_variant::Vector rows, std::optional<Ids> const& removed = {})
    {
        session_.torrents().update(make_args(std::move(rows), removed), TorrentList::Coverage::Partial);
    }
};

TEST_F(AppTorrentDetailsTest, setIdsSortsThemAndFetchesTheirDetails)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto const ids_changes = Emissions{ details.ids_changed };

    EXPECT_TRUE(details.set_ids({ 3, 1, 3 }));
    EXPECT_EQ(1U, std::size(ids_changes));

    auto const requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ("torrent_get", requests.front().method);
    EXPECT_EQ(field_names(TorrentKeySet::DetailAll), requests.front().fields);
    EXPECT_EQ((Ids{ 1, 3 }), requests.front().ids);

    // the same ids in another order are no change
    EXPECT_FALSE(details.set_ids({ 3, 1 }));
    EXPECT_TRUE(no_requests());
    EXPECT_EQ(1U, std::size(ids_changes));
}

TEST_F(AppTorrentDetailsTest, pollsTheShownTorrentsStats)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    ASSERT_EQ(1U, std::size(timer_maker_.timers()));
    auto const& timer = *timer_maker_.timers().front();
    EXPECT_TRUE(timer.isRunning());
    EXPECT_TRUE(timer.is_repeating());
    EXPECT_EQ(TorrentDetails::PollInterval, timer.interval());

    details.set_ids({ 2 });
    std::ignore = take_requests(1U);

    auto fired = std::vector<DetailsParts>{};
    auto const tag = details.changed.connect_scoped([&fired](DetailsParts const& parts) { fired.push_back(parts); });

    timer.fire();
    // even with no field changed, a shown part with text relative to the current time redraws
    EXPECT_EQ((std::vector{ DetailsParts{ DetailsPart::Info } }), fired);

    auto const requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPollFiles), requests.front().fields);
    EXPECT_EQ((Ids{ 2 }), requests.front().ids);
}

// the files, peers and trackers cost the session the most to send, so they wait for a tab that shows them
TEST_F(AppTorrentDetailsTest, pollsOnlyWhatTheShownPartShows)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    details.set_ids({ 2 });
    std::ignore = take_requests(1U);

    // the polls until now covered these
    details.show_part(DetailsPart::Files);
    details.show_part(DetailsPart::Options);
    EXPECT_TRUE(no_requests());

    for (
        auto const& [part, keys] : { std::pair{ DetailsPart::Files, TorrentKeySet::DetailPollFiles },
                                     std::pair{ DetailsPart::Peers, TorrentKeySet::DetailPollPeers },
                                     std::pair{ DetailsPart::Trackers, TorrentKeySet::DetailPollTrackers } }) {
        // a part that comes into view gets its data at once
        details.show_part(part);
        auto requests = take_requests(1U);
        ASSERT_EQ(1U, std::size(requests));
        EXPECT_EQ(field_names(keys), requests.front().fields);

        timer.fire();
        requests = take_requests(1U);
        ASSERT_EQ(1U, std::size(requests));
        EXPECT_EQ(field_names(keys), requests.front().fields);
    }

    details.show_part(DetailsPart::Options);
    timer.fire();
    auto requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPoll), requests.front().fields);

    // several torrents have no files to show
    details.set_ids({ 2, 3 });
    std::ignore = take_requests(1U);
    details.show_part(DetailsPart::Files);
    timer.fire();
    requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPoll), requests.front().fields);
}

TEST_F(AppTorrentDetailsTest, onlyAShownPartRedrawsAtEachPoll)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 2 });

    auto fired = std::vector<DetailsParts>{};
    auto const tag = details.changed.connect_scoped([&fired](DetailsParts const& parts) { fired.push_back(parts); });
    details.show_part(DetailsPart::Options);
    timer_maker_.timers().front()->fire();
    EXPECT_TRUE(std::empty(fired));

    // its relative times went stale while it was hidden
    details.show_part(DetailsPart::Trackers);
    EXPECT_EQ((std::vector{ DetailsParts{ DetailsPart::Trackers } }), fired);
}

TEST_F(AppTorrentDetailsTest, pollsTheKnownPeersOnlyWhileTheyAreShown)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    details.set_ids({ 2 });
    details.show_part(DetailsPart::Peers);
    std::ignore = take_requests(2U);

    // turning them on gets the data at once
    details.show_not_connected_peers(true);
    auto requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPollKnownPeers), requests.front().fields);

    timer.fire();
    requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPollKnownPeers), requests.front().fields);

    // another part gets its own data at once, and then polls without the known peers
    details.show_part(DetailsPart::Info);
    requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPollFiles), requests.front().fields);

    timer.fire();
    requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailPollFiles), requests.front().fields);
}

TEST_F(AppTorrentDetailsTest, onlyTheShownTorrentsKeepTheirKnownPeers)
{
    auto const peers = [] {
        auto peer = tr_variant::Map{ 1U };
        peer.try_emplace(TR_KEY_address, "127.0.0.2"sv);
        return make_list(std::move(peer));
    };
    update_list(make_list(make_row(1, kv(TR_KEY_known_peers, peers())), make_row(2, kv(TR_KEY_known_peers, peers()))));
    auto const n_known = [this](tr_torrent_id_t const id) {
        return std::size(session_.torrents().find(id)->known_peers());
    };

    {
        auto details = TorrentDetails{ session_, timer_maker_ };
        details.set_ids({ 1, 2 });
        details.show_part(DetailsPart::Peers);
        details.show_part(DetailsPart::Info);
        EXPECT_EQ(1U, n_known(1));
        EXPECT_EQ(1U, n_known(2));

        details.set_ids({ 2 });
        EXPECT_EQ(0U, n_known(1));
        EXPECT_EQ(1U, n_known(2));
    }
    EXPECT_EQ(0U, n_known(2));

    // no poll asks for them while they are off, so they would grow old
    update_list(make_list(make_row(1, kv(TR_KEY_known_peers, peers()))));
    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    details.show_not_connected_peers(true);
    EXPECT_EQ(1U, n_known(1));
    details.show_not_connected_peers(false);
    EXPECT_EQ(0U, n_known(1));
}

// `DetailAll` has no known peers, so they are fetched beside it
TEST_F(AppTorrentDetailsTest, newlyShownTorrentsGetTheirKnownPeersAtOnce)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    details.show_part(DetailsPart::Peers);
    details.show_not_connected_peers(true);
    std::ignore = take_requests(3U);

    details.set_ids({ 2 });
    auto const requests = take_requests(2U);
    ASSERT_EQ(2U, std::size(requests));
    // the two are in flight at once, so they can arrive in either order
    auto fields = std::vector{ requests.front().fields, requests.back().fields };
    std::ranges::sort(fields);
    auto expected = std::vector{ field_names(TorrentKeySet::DetailAll), field_names(TorrentKeySet::DetailPollKnownPeers) };
    std::ranges::sort(expected);
    EXPECT_EQ(expected, fields);
}

// a backoff can end while no field changes
TEST_F(AppTorrentDetailsTest, aPollRedrawsTheKnownPeers)
{
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto const& timer = *timer_maker_.timers().front();
    details.set_ids({ 2 });
    details.show_part(DetailsPart::Peers);

    auto parts = DetailsParts{};
    auto const connection = details.changed.connect_scoped([&parts](DetailsParts const& changed) { parts |= changed; });

    timer.fire();
    EXPECT_FALSE(parts.contains(DetailsPart::Peers));

    details.show_not_connected_peers(true);
    EXPECT_TRUE(parts.contains(DetailsPart::Peers));

    parts = {};
    timer.fire();
    EXPECT_TRUE(parts.contains(DetailsPart::Peers));
}

TEST_F(AppTorrentDetailsTest, torrentsAreTheShownOnesInTheList)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 5, 2, 1 });

    auto ids = Ids{};
    for (auto const* const tor : details.torrents()) {
        ids.push_back(tor->id());
    }
    EXPECT_EQ((Ids{ 1, 2 }), ids);
}

TEST_F(AppTorrentDetailsTest, singleTorrentIsTheOneShownTorrentInTheList)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    EXPECT_EQ(nullptr, details.single_torrent());

    details.set_ids({ 2 });
    ASSERT_NE(nullptr, details.single_torrent());
    EXPECT_EQ(2, details.single_torrent()->id());

    details.set_ids({ 1, 2 });
    EXPECT_EQ(nullptr, details.single_torrent());

    // shown, but not in the list
    details.set_ids({ 5 });
    EXPECT_EQ(nullptr, details.single_torrent());
}

TEST_F(AppTorrentDetailsTest, optionsAreTheSharedSettingsAndTheFirstTorrentsNumbers)
{
    update_list(make_list(
        make_row(
            1,
            kv(TR_KEY_honors_session_limits, true),
            kv(TR_KEY_download_limited, true),
            kv(TR_KEY_download_limit, int64_t{ 10 }),
            kv(TR_KEY_upload_limit, int64_t{ 40 }),
            kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
            kv(TR_KEY_seed_ratio_limit, 1.5),
            kv(TR_KEY_seed_idle_limit, int64_t{ 30 }),
            kv(TR_KEY_peer_limit, int64_t{ 7 })),
        make_row(
            2,
            kv(TR_KEY_honors_session_limits, true),
            kv(TR_KEY_download_limited, false),
            kv(TR_KEY_download_limit, int64_t{ 20 }),
            kv(TR_KEY_upload_limit, int64_t{ 40 }),
            kv(TR_KEY_seed_ratio_mode, static_cast<int64_t>(TR_RATIOLIMIT_SINGLE)),
            kv(TR_KEY_seed_ratio_limit, 3.0),
            kv(TR_KEY_seed_idle_limit, int64_t{ 30 }),
            kv(TR_KEY_peer_limit, int64_t{ 9 }))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    EXPECT_FALSE(details.options()) << "no torrent is shown";

    details.set_ids({ 5 });
    EXPECT_FALSE(details.options()) << "the shown torrent is not in the list";

    details.set_ids({ 2, 1 });
    auto const opts = details.options();
    ASSERT_TRUE(opts);
    EXPECT_EQ(true, opts->honors_session_limits);
    EXPECT_EQ(std::nullopt, opts->download_limited);
    EXPECT_EQ(TR_RATIOLIMIT_SINGLE, opts->seed_ratio_mode);
    EXPECT_EQ((OptionNumber<int>{ .value = 10, .mixed = true }), opts->download_limit);
    EXPECT_EQ((OptionNumber<int>{ .value = 40, .mixed = false }), opts->upload_limit);
    EXPECT_EQ((OptionNumber<double>{ .value = 1.5, .mixed = true }), opts->seed_ratio_limit);
    EXPECT_EQ((OptionNumber<int>{ .value = 30, .mixed = false }), opts->seed_idle_limit);
    EXPECT_EQ((OptionNumber<int>{ .value = 7, .mixed = true }), opts->peer_limit);
}

TEST_F(AppTorrentDetailsTest, aSpeedLimitPastAnIntShowsAsTheMostItHolds)
{
    update_list(make_list(make_row(1, kv(TR_KEY_download_limit, int64_t{ 5'000'000'000 }))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    auto const opts = details.options();
    ASSERT_TRUE(opts);
    EXPECT_EQ(std::numeric_limits<int>::max(), opts->download_limit.value);
}

TEST_F(AppTorrentDetailsTest, anEditReFetchesTheShownTorrentsInfo)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_edit_date, Now - 100)),
        make_row(2, kv(TR_KEY_name, "bravo"sv), kv(TR_KEY_edit_date, Now - 100))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    update_list(make_list(make_row(1, kv(TR_KEY_edit_date, Now - 50)), make_row(2, kv(TR_KEY_edit_date, Now - 50))));

    // the Session's own `MainAll` fetch for both, and this one
    auto const requests = take_requests(2U);
    ASSERT_EQ(2U, std::size(requests));
    auto const info_fields = field_names(TorrentKeySet::DetailInfo);
    auto const info = std::ranges::find(requests, info_fields, &Request::fields);
    ASSERT_NE(std::end(requests), info);
    EXPECT_EQ((Ids{ 1 }), info->ids);
}

TEST_F(AppTorrentDetailsTest, aReinsertAfterClearReFetchesTheShownTorrentsDetails)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    auto fired = DetailsParts{};
    auto const tag = details.changed.connect_scoped([&fired](DetailsParts const& parts) { fired |= parts; });

    session_.torrents().clear();
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto const requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailAll), requests.front().fields);
    EXPECT_EQ((Ids{ 1 }), requests.front().ids);
    EXPECT_EQ(AllDetailsParts, fired);
}

TEST_F(AppTorrentDetailsTest, changedNamesTheShownTorrentsChangedFields)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });

    auto fired = std::vector<DetailsParts>{};
    auto const tag = details.changed.connect_scoped([&fired](DetailsParts const& parts) { fired.push_back(parts); });

    update_list(make_list(make_row(2, kv(TR_KEY_peer_limit, 9))));
    EXPECT_TRUE(std::empty(fired));

    // no part shows the speed
    update_list(make_list(make_row(1, kv(TR_KEY_rate_download, 100))));
    EXPECT_TRUE(std::empty(fired));

    update_list(make_list(make_row(1, kv(TR_KEY_peer_limit, 8)), make_row(2, kv(TR_KEY_name, "charlie"sv))));
    EXPECT_EQ(std::vector{ DetailsParts{ DetailsPart::Options } }, fired);
}

TEST_F(AppTorrentDetailsTest, aShownTorrentsRemovalChangesTheShownIds)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });

    auto ids_changes = Emissions{ details.ids_changed };
    auto changed = Emissions{ details.changed };

    update_list({}, Ids{ 2 });
    EXPECT_TRUE(std::empty(ids_changes));
    EXPECT_TRUE(std::empty(changed));

    update_list({}, Ids{ 1 });
    EXPECT_EQ(1U, std::size(ids_changes));
    EXPECT_TRUE(std::empty(changed));
    EXPECT_TRUE(std::empty(details.torrents()));
}

TEST_F(AppTorrentDetailsTest, editsArePendingUntilTheSessionAnswersThemAll)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));

    auto fired = std::vector<DetailsParts>{};
    auto const tag = details.changed.connect_scoped([&fired](DetailsParts const& parts) { fired.push_back(parts); });

    // each set's tag fires once the re-fetch lands, whoever sent it
    auto sets_done = size_t{};
    auto const done_tag = session_.torrent_set_done.connect_scoped(
        [&sets_done](Session::Tag const /*set*/, Session::SetResult const& /*result*/) { ++sets_done; });

    ASSERT_TRUE(details.options());
    details.set_torrents(TR_KEY_peer_limit, 7);
    details.set_torrents(TR_KEY_peer_limit, 8);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Options));
    EXPECT_FALSE(details.options()) << "the Options tab holds the user's edits";

    // another caller's set is none of these edits
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 9);

    // each set, then one re-fetch
    auto const requests = take_requests(4U);
    ASSERT_EQ(4U, std::size(requests));
    EXPECT_EQ(3, std::ranges::count(requests, "torrent_set"sv, &Request::method));
    EXPECT_TRUE(std::ranges::all_of(requests, [](Request const& req) { return req.ids == Ids{ 1 }; }));

    // with all three tags fired, no reply is in flight
    ASSERT_TRUE(loop_.pump_until([&sets_done] { return sets_done == 3U; }));
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_TRUE(details.options());

    // one redraw, for the editable widgets that held the user's edits
    EXPECT_EQ(std::vector{ DetailsParts{ DetailsPart::Options } }, fired);
}

// A stop ends the edits it cut short, so the view stops holding its widgets
// even when the old session never answers them.
TEST_F(AppTorrentDetailsTest, aStopEndsTheEditsItCutShort)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    server_.answer_nothing();
    details.set_torrents(TR_KEY_peer_limit, 7);
    std::ignore = take_requests(1U);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Options));

    auto fired = Emissions{ details.changed };

    session_.stop();
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));

    // the stop's answer to the cut-short edit is no news
    fired.clear();
    loop_.drain();
    EXPECT_TRUE(std::empty(fired));
}

// An edit typed but not yet committed when the session stops was for its torrents: a view that
// commits it as its selection follows the emptied list, or as focus leaves the field, sends nothing.
TEST_F(AppTorrentDetailsTest, anEditCommittedAsOrAfterTheSessionStopsSendsNothing)
{
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    EXPECT_TRUE(details.show_labels({}));
    ASSERT_TRUE(details.labels_field().editable());

    auto const sets = Emissions{ session_.torrent_set_done };
    auto const tag = session_.torrents().rows_removed.connect_scoped([&details](size_t const /*row*/, size_t const /*count*/) {
        details.set_torrents(TR_KEY_peer_limit, 7);
        EXPECT_TRUE(details.set_ids({}, "iso"));
    });
    session_.stop();

    details.set_labels("iso, debian");
    details.set_torrents(TR_KEY_peer_limit, 8);
    loop_.drain();
    EXPECT_TRUE(std::empty(sets));
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
}

// The next session numbers its torrents anew, so the shown ids would name others.
TEST_F(AppTorrentDetailsTest, aStopShowsNoTorrent)
{
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    ASSERT_TRUE(details.options());

    auto fired = size_t{};
    auto const tag = details.ids_changed.connect_scoped([&details, &fired] {
        EXPECT_TRUE(std::empty(details.torrents())) << "a slot reads the cleared state";
        ++fired;
    });

    session_.stop();
    EXPECT_EQ(1U, fired);
    EXPECT_TRUE(std::empty(details.torrents()));
    EXPECT_EQ(std::nullopt, details.options());

    // a poll asks the stopped session for nothing
    timer_maker_.timers().front()->fire();
    EXPECT_TRUE(no_requests());
}

// A daemon that restarted may number its torrents anew, so the shown ids may name others.
TEST_F(AppTorrentDetailsTest, aRenumberingShowsNoTorrent)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto const ids_changes = Emissions{ details.ids_changed };

    // the poll's reply lists another torrent as 1
    server_.set_body_override(
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}})");
    timer_maker_.timers().front()->fire();
    ASSERT_TRUE(loop_.pump_until([&ids_changes] { return !std::empty(ids_changes); }));
    EXPECT_EQ(1U, std::size(ids_changes));
    EXPECT_TRUE(std::empty(details.torrents()));
}

// A `DetailAll` fetch may have failed or been dropped during an outage; reconnecting fetches it again.
TEST_F(AppTorrentDetailsTest, aReconnectReFetchesTheShownTorrentsDetails)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    session_.reconnected();
    auto const requests = take_requests(4U); // poller's 3 + details' DetailAll
    auto const detail = std::ranges::find_if(requests, [](Request const& req) {
        return req.method == "torrent_get"sv && req.fields == field_names(TorrentKeySet::DetailAll);
    });
    ASSERT_NE(std::end(requests), detail);
    EXPECT_EQ((Ids{ 1 }), detail->ids);
}

// e.g. the view follows the main window's selection once the next session's torrents arrive
TEST_F(AppTorrentDetailsTest, afterAStopTheNextSessionsTorrentsShowEvenWithAShownOnesId)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    session_.stop();
    connect();
    update_list(make_list(make_row(1, kv(TR_KEY_name, "bravo"sv))));

    EXPECT_TRUE(details.set_ids({ 1 })) << "the next session's torrent 1 is another torrent";
    auto const requests = take_requests(1U);
    ASSERT_EQ(1U, std::size(requests));
    EXPECT_EQ(field_names(TorrentKeySet::DetailAll), requests.front().fields);
    EXPECT_EQ((Ids{ 1 }), requests.front().ids);

    auto const* const tor = details.single_torrent();
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ("bravo"sv, tor->name());
}

TEST(AppLabelsFieldTest, parseSplitsAtEachCommaAndTrims)
{
    using Labels = std::vector<std::string>;

    EXPECT_EQ((Labels{ "linux", "iso", "big files" }), LabelsField::parse(" linux,iso ,\tbig files "));
    EXPECT_EQ((Labels{ "a", "b" }), LabelsField::parse(",a,, ,\t,b,"));
    EXPECT_EQ((Labels{ "a;b", "c" }), LabelsField::parse("a;b, c")) << "the session takes a ';' in a label";
    EXPECT_EQ(Labels{}, LabelsField::parse(""));
    EXPECT_EQ(Labels{}, LabelsField::parse(" , , "));
}

TEST(AppLabelsFieldTest, textJoinsTheLabelsAsParseReadsThem)
{
    auto field = LabelsField{};
    EXPECT_EQ("", field.text()) << "no torrent is shown";

    auto const labels = std::vector<std::string>{ "linux", "big files" };
    field.show(TorrentLabels{ .labels = labels, .mixed = false });
    EXPECT_EQ("linux, big files", field.text());
    EXPECT_EQ(labels, LabelsField::parse(field.text()));
}

TEST(AppLabelsFieldTest, takesEditsOnlyToTheLabelsEveryTorrentHas)
{
    auto field = LabelsField{};
    EXPECT_FALSE(field.editable()) << "no torrent is shown";
    EXPECT_FALSE(field.mixed());
    EXPECT_EQ(std::nullopt, field.commit("linux"));

    field.show(TorrentLabels{ .labels = {}, .mixed = true });
    EXPECT_FALSE(field.editable());
    EXPECT_TRUE(field.mixed());
    EXPECT_EQ("", field.text());
    EXPECT_EQ(std::nullopt, field.commit("linux"));

    field.show(TorrentLabels{ .labels = { "linux" }, .mixed = false });
    EXPECT_TRUE(field.editable());
    EXPECT_FALSE(field.mixed());
}

TEST(AppLabelsFieldTest, commitSendsTheTypedLabelsWhenTheyDifferFromTheShownOnes)
{
    using Labels = std::vector<std::string>;

    auto field = LabelsField{};
    field.show(TorrentLabels{ .labels = { "linux" }, .mixed = false });

    EXPECT_EQ(std::nullopt, field.commit(" linux ,")) << "the shown labels, however typed, are no edit";
    EXPECT_EQ((Labels{ "linux", "iso" }), field.commit("linux, iso"));
    EXPECT_EQ(std::nullopt, field.commit("linux, iso")) << "the field holds what it sent";
    EXPECT_EQ((Labels{ "linux" }), field.commit("linux")) << "going back is an edit";
    EXPECT_EQ(Labels{}, field.commit(" ")) << "an emptied field clears the labels";
}

// A label set without the session's trimming, e.g. through the C API, reads back trimmed.
TEST(AppLabelsFieldTest, anUntouchedFieldSendsNothingEvenIfALabelHasSurroundingWhitespace)
{
    using Labels = std::vector<std::string>;

    auto field = LabelsField{};
    field.show(TorrentLabels{ .labels = { "a;b", " padded " }, .mixed = false });

    EXPECT_EQ(std::nullopt, field.commit(field.text()));
    EXPECT_EQ((Labels{ "a;b", "padded", "c" }), field.commit(field.text() + ", c"));
}

TEST_F(AppTorrentDetailsTest, labelsAreTheOnesEveryShownTorrentHas)
{
    update_list(make_list(
        make_row(1, kv(TR_KEY_labels, make_list("linux"sv, "iso"sv))),
        make_row(2, kv(TR_KEY_labels, make_list("linux"sv, "iso"sv))),
        make_row(3, kv(TR_KEY_labels, make_list("linux"sv))),
        make_row(4, kv(TR_KEY_labels, tr_variant::Vector{})),
        make_row(5, kv(TR_KEY_labels, make_list("iso"sv, "linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    auto const& field = details.labels_field();
    auto const show = [&details, &field](Ids ids) {
        details.set_ids(std::move(ids));
        EXPECT_TRUE(details.show_labels(field.text()));
    };

    show({ 1, 2 });
    EXPECT_EQ("linux, iso", field.text());
    EXPECT_TRUE(field.editable());

    show({ 9 }); // not in the list
    EXPECT_EQ("", field.text());
    EXPECT_FALSE(field.editable());

    show({ 4 }); // no labels
    EXPECT_EQ("", field.text());
    EXPECT_TRUE(field.editable());

    show({ 1, 3 });
    EXPECT_TRUE(field.mixed());

    show({ 1 });
    show({ 1, 5 }); // the same labels in another order
    EXPECT_TRUE(field.mixed());
}

TEST_F(AppTorrentDetailsTest, aLabelsEditSetsTheTypedLabelsOnEveryShownTorrent)
{
    update_list(
        make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv))), make_row(2, kv(TR_KEY_labels, make_list("linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1, 2 });
    std::ignore = take_requests(1U);
    EXPECT_TRUE(details.show_labels({}));

    details.set_labels("linux");
    EXPECT_TRUE(no_requests()) << "the shown labels are no edit";

    details.set_labels("linux, iso");

    // the set, then its re-fetch
    auto const requests = take_requests(2U);
    ASSERT_EQ(2U, std::size(requests));
    auto const set = std::ranges::find(requests, "torrent_set"sv, &Request::method);
    ASSERT_NE(std::end(requests), set);
    EXPECT_EQ((Ids{ 1, 2 }), set->ids);
    EXPECT_EQ(
        (std::vector<std::string>{ "linux", "iso" }),
        tr::serializer::to_value<std::vector<std::string>>(set->params, TR_KEY_labels));

    // e.g. committed on focus-out, then again on close
    details.set_labels("linux, iso");
    EXPECT_TRUE(no_requests());
}

// e.g. the user types labels, then picks other torrents in the main window
TEST_F(AppTorrentDetailsTest, switchingTorrentsCommitsTheTypedLabelsToTheOnesShownUntilNow)
{
    update_list(
        make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv))), make_row(2, kv(TR_KEY_labels, make_list("bsd"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    EXPECT_TRUE(details.show_labels({}));

    // the same ids switch nothing, so the edit stays typed
    EXPECT_FALSE(details.set_ids({ 1 }, "linux, iso"));
    EXPECT_TRUE(no_requests());

    EXPECT_TRUE(details.set_ids({ 2 }, "linux, iso"));
    auto const requests = take_requests(2U);
    auto const get = std::ranges::find(requests, "torrent_get"sv, &Request::method);
    ASSERT_NE(std::end(requests), get);
    EXPECT_EQ((Ids{ 2 }), get->ids);
    auto const set = std::ranges::find(requests, "torrent_set"sv, &Request::method);
    ASSERT_NE(std::end(requests), set);
    EXPECT_EQ((Ids{ 1 }), set->ids);
    EXPECT_EQ(
        (std::vector<std::string>{ "linux", "iso" }),
        tr::serializer::to_value<std::vector<std::string>>(set->params, TR_KEY_labels));
}

TEST_F(AppTorrentDetailsTest, aLabelsEditSendsNothingOnceNoShownTorrentIsInTheList)
{
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    EXPECT_TRUE(details.show_labels({}));
    ASSERT_TRUE(details.labels_field().editable());

    update_list({}, Ids{ 1 });
    details.set_labels("iso");
    EXPECT_TRUE(no_requests());
}

// a client's labels field, redrawn as its dialog does
struct LabelsView {
    explicit LabelsView(TorrentDetails& details_in)
        : details{ details_in }
    {
    }

    void refresh()
    {
        if (details.show_labels(text)) {
            text = details.labels_field().text();
        }
    }

    TorrentDetails& details;
    std::string text; // as typed

    sigslot::scoped_connection ids_changed = details.ids_changed.connect_scoped([this] { refresh(); });
    sigslot::scoped_connection changed = details.changed.connect_scoped([this](DetailsParts const& parts) {
        if (parts.contains(DetailsPart::Labels)) {
            refresh();
        }
    });
};

TEST_F(AppTorrentDetailsTest, aRefusedLabelsEditRevertsAndCanBeSentAgain)
{
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv)))));
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto view = LabelsView{ details };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    EXPECT_EQ("linux", view.text);

    server_.set_body_override(R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"nope"}})");
    view.text = "linux, iso";
    details.set_labels(view.text);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Labels));
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("bsd"sv))))); // e.g. a poll sent before the edit
    EXPECT_EQ("linux, iso", view.text);
    ASSERT_TRUE(loop_.pump_until([&details] { return !details.edits_pending(DetailsPart::Labels); }));
    EXPECT_EQ("bsd", view.text);
    std::ignore = take_requests(1U);

    view.text = "linux, iso";
    details.set_labels(view.text);
    EXPECT_EQ("torrent_set", take_requests(1U).front().method);
}

TEST_F(AppTorrentDetailsTest, labelsChangedElsewhereShowUnlessTheUserHasTyped)
{
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv)))));
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto view = LabelsView{ details };
    details.set_ids({ 1 });

    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv, "iso"sv)))));
    EXPECT_EQ("linux, iso", view.text);

    view.text = "linux, iso, ";
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv, "iso"sv)), kv(TR_KEY_name, "alpha"sv))));
    EXPECT_EQ("linux, iso, ", view.text);

    view.text = "linux, iso, big";
    update_list(make_list(make_row(1, kv(TR_KEY_labels, make_list("bsd"sv)))));
    EXPECT_EQ("linux, iso, big", view.text);

    view.text = "linux, iso"; // the user takes the typing back
    view.refresh();
    EXPECT_EQ("bsd", view.text);
}

TEST_F(AppTorrentDetailsTest, typedLabelsStayWhenOneOfTheShownTorrentsIsRemoved)
{
    update_list(
        make_list(make_row(1, kv(TR_KEY_labels, make_list("linux"sv))), make_row(2, kv(TR_KEY_labels, make_list("linux"sv)))));
    auto details = TorrentDetails{ session_, timer_maker_ };
    auto view = LabelsView{ details };
    details.set_ids({ 1, 2 });

    view.text = "linux, iso";
    update_list({}, Ids{ 2 });
    EXPECT_EQ("linux, iso", view.text);

    update_list({}, Ids{ 1 });
    EXPECT_EQ("", view.text);
    EXPECT_FALSE(details.labels_field().editable());
}

// The session reads an empty file list as every file, so an edit of no files sends nothing.
TEST_F(AppTorrentDetailsTest, aFileEditSendsItsKeyForSomeFiles)
{
    update_list(make_list(make_row(
        1,
        kv(TR_KEY_files, make_list(make_file_row("d/zero"sv, 1), make_file_row("d/one"sv, 1), make_file_row("d/two"sv, 1))))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.show_part(DetailsPart::Files);
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    auto& files = details.files();

    auto const none = std::vector<FileTree::Id>{};
    files.set_wanted(none, false);
    files.set_priority(none, TR_PRI_HIGH);
    EXPECT_FALSE(details.edits_pending(DetailsPart::Files));
    EXPECT_TRUE(no_requests());

    // the rows of files 0 and 2
    auto const& tree = files.tree();
    auto rows = std::vector<FileTree::Id>{};
    for (auto id = FileTree::Id{ FileTree::Root + 1U }; id < tree.size(); ++id) {
        if (auto const file = tree.node(id).file; file == 0U || file == 2U) {
            rows.push_back(id);
        }
    }
    auto const some = std::vector<tr_file_index_t>{ 0U, 2U };
    files.set_wanted(rows, false);
    files.set_wanted(rows, true);
    files.set_priority(rows, TR_PRI_LOW);
    files.set_priority(rows, TR_PRI_NORMAL);
    files.set_priority(rows, TR_PRI_HIGH);
    EXPECT_TRUE(details.edits_pending(DetailsPart::Files));

    // each set, then one re-fetch
    auto requests = take_requests(6U);
    ASSERT_EQ(6U, std::size(requests));
    EXPECT_EQ(1, std::ranges::count(requests, field_names(TorrentKeySet::DetailPollFiles), &Request::fields));
    std::erase_if(requests, [](Request const& req) { return req.method != "torrent_set"sv; });
    ASSERT_EQ(5U, std::size(requests));

    auto const sent_files = [&requests](tr_quark const key) -> std::optional<std::vector<tr_file_index_t>> {
        for (auto const& req : requests) {
            if (auto indices = tr::serializer::to_value<std::vector<tr_file_index_t>>(req.params, key)) {
                EXPECT_EQ((Ids{ 1 }), req.ids);
                return indices;
            }
        }
        return {};
    };
    EXPECT_EQ(some, sent_files(TR_KEY_files_wanted));
    EXPECT_EQ(some, sent_files(TR_KEY_files_unwanted));
    EXPECT_EQ(some, sent_files(TR_KEY_priority_low));
    EXPECT_EQ(some, sent_files(TR_KEY_priority_normal));
    EXPECT_EQ(some, sent_files(TR_KEY_priority_high));
}

// An edit holds only its own part, and only while its torrents are shown.
TEST_F(AppTorrentDetailsTest, anEditHoldsItsPartForTheShownTorrents)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);
    server_.answer_nothing(); // every edit stays pending

    EXPECT_TRUE(details.show_labels({}));
    details.set_labels("iso");
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
    EXPECT_TRUE(details.options()) << "a labels edit holds the Options tab";

    details.set_torrents(TR_KEY_peer_limit, 7);
    EXPECT_FALSE(details.options());

    details.set_ids({ 2 });
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
    EXPECT_TRUE(details.options()) << "torrent 1's edit holds torrent 2's Options tab";
}

// A torrent that has left the list may have left the session, and the next session may give
// its id to another torrent, e.g. while a spin commits as the dialog closes.
TEST_F(AppTorrentDetailsTest, anEditGoesOnlyToTheShownTorrentsTheListHolds)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv)), make_row(2, kv(TR_KEY_name, "bravo"sv))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1, 2 });
    std::ignore = take_requests(1U);

    update_list({}, Ids{ 2 });
    details.set_torrents(TR_KEY_peer_limit, 7);
    auto const requests = take_requests(2U); // the set, then its re-fetch
    auto const set = std::ranges::find(requests, "torrent_set"sv, &Request::method);
    ASSERT_NE(std::end(requests), set);
    EXPECT_EQ((Ids{ 1 }), set->ids);
    auto const get = std::ranges::find(requests, "torrent_get"sv, &Request::method);
    ASSERT_NE(std::end(requests), get);
    EXPECT_EQ(field_names(TorrentKeySet::DetailPoll), get->fields) << "the files, peers and trackers may take megabytes";
    ASSERT_FALSE(details.edits_pending(DetailsPart::Options));

    update_list({}, Ids{ 1 });
    details.set_torrents(TR_KEY_peer_limit, 8);
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
    EXPECT_TRUE(no_requests());
}

// Leaving the list drops the id from the details, so a restarted daemon reusing it doesn't adopt the dialog.
TEST_F(AppTorrentDetailsTest, aRemovedTorrentIsNotAdoptedWhenItsIdReturns)
{
    update_list(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_labels, make_list("linux"sv)))));

    auto details = TorrentDetails{ session_, timer_maker_ };
    details.set_ids({ 1 });
    std::ignore = take_requests(1U);

    EXPECT_TRUE(details.show_labels({}));
    auto ids_changes = Emissions{ details.ids_changed };

    update_list({}, Ids{ 1 });
    EXPECT_EQ(1U, std::size(ids_changes));
    EXPECT_TRUE(std::empty(details.torrents()));

    // committing labels while nothing is listed sends nothing and leaves the field untouched
    details.set_labels("iso");
    EXPECT_EQ("linux"sv, details.labels_field().text());
    EXPECT_TRUE(no_requests());

    // a new torrent at id 1 (e.g. after a restart while the list was empty) is not shown or polled
    update_list(make_list(make_row(1, kv(TR_KEY_name, "bravo"sv))));
    EXPECT_TRUE(std::empty(details.torrents()));
    timer_maker_.timers().front()->fire();
    EXPECT_TRUE(no_requests());
}

// Session::set_torrents() returns 0 when it sends nothing, and 0 never fires.
TEST_F(AppTorrentDetailsTest, anEditOfNoTorrentsIsNotPending)
{
    auto details = TorrentDetails{ session_, timer_maker_ };

    details.set_torrents(TR_KEY_peer_limit, 7);
    EXPECT_FALSE(details.edits_pending(DetailsPart::Options));
    EXPECT_TRUE(no_requests());
}

} // namespace
