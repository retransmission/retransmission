// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

TEST_F(AppSessionRpcTest, aTorrentNamedLikeAnRpcKeyKeepsItsName)
{
    session_.add_torrent(AddData{ "magnet:?xt=urn:btih:0000000000000000000000000000000000000001&dn=peer-limit" });
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents().empty() && session_.torrents()[0].has_name(); }));
    EXPECT_EQ("peer-limit", session_.torrents()[0].name());
}

TEST_F(AppSessionRpcTest, syncsCorePrefsToTheSessionOverRpc)
{
    auto const new_limit = size_t{ 111 };
    ASSERT_NE(new_limit, tr_sessionGetPeerLimit(core_));

    prefs_.set(TR_KEY_peer_limit_global, new_limit);
    EXPECT_TRUE(loop_.pump_until([this]() { return tr_sessionGetPeerLimit(core_) == new_limit; }));
}

// session_set ignores a `uint16_t` setting unless it arrives as an int.
TEST_F(AppSessionRpcTest, syncsUint16PrefsToTheSessionOverRpc)
{
    auto const new_limit = uint16_t{ 45 };
    ASSERT_NE(new_limit, tr_sessionGetIdleLimit(core_));

    prefs_.set(TR_KEY_idle_seeding_limit, new_limit);
    EXPECT_TRUE(loop_.pump_until([this]() { return tr_sessionGetIdleLimit(core_) == new_limit; }));
}

TEST_F(AppSessionRpcTest, fetchesAMagnetLinkFromTheSession)
{
    auto const id = add_torrent(Debian);

    auto link = std::string{};
    session_.fetch_magnet_link(id, [&link](std::string_view const value) { link = value; });
    ASSERT_TRUE(loop_.pump_until([&link] { return !std::empty(link); }));
    EXPECT_TRUE(link.starts_with("magnet:?xt=urn:btih:")) << link;

    // a torrent the session lacks has no link to hand over
    auto called = false;
    session_.fetch_magnet_link(id + 1, [&called](std::string_view const /*value*/) { called = true; });
    pump_replies();
    EXPECT_FALSE(called);
}

// A session_get queued before our session_set carries the value being replaced;
// importing it would revert the pref until the next poll.
TEST_F(AppSessionRpcTest, importSkipsAKeyWithASessionSetInFlight)
{
    auto stale = tr_variant::Map{ 1U };
    stale.insert_or_assign(TR_KEY_peer_limit_global, 50);

    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 }); // its reply is queued until pumped
    EXPECT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    session_.import_session_settings(stale);
    EXPECT_EQ(111U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 0U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

// e.g. a text field commits its text when the imported value disables it
TEST_F(AppSessionRpcTest, anEditMadeDuringAnImportReachesTheSession)
{
    auto const tag = prefs_.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_speed_limit_up_enabled) {
            prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
        }
    });

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_speed_limit_up_enabled, !prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));
    session_.import_session_settings(settings);
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_speed_limit_up_enabled));
    EXPECT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
}

// A spin box stepped twice has two sets in flight; the key stays guarded until both are answered.
TEST_F(AppSessionRpcTest, importSkipsAKeyUntilEverySessionSetIsAnswered)
{
    auto stale = tr_variant::Map{ 1U };
    stale.insert_or_assign(TR_KEY_peer_limit_global, 50);

    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 112 });
    EXPECT_EQ(2U, session_.pending_session_sets(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 1U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(112U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 0U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

TEST_F(AppSessionRpcTest, aStopClearsTheGuardOfASessionSetInFlight)
{
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    ASSERT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    session_.stop();
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
}

// A toolkit's event queue outlives the Session, so a reply may be delivered after it is gone.
TEST_F(AppSessionRpcTest, aReplyToADestroyedSessionDoesNothing)
{
    auto prefs = Prefs{};
    auto session = std::make_unique<TestSession>(std::string{}, prefs, toolkit_);
    session->rpc().start(core_);

    prefs.set(TR_KEY_peer_limit_global, size_t{ 111 });
    session.reset();

    // the reply comes once the Session's client is gone, which drops it
    EXPECT_TRUE(loop_.pump_until([this] { return tr_sessionGetPeerLimit(core_) == 111U; }));
    std::ignore = loop_.quiet_for(100ms);
}

TEST_F(AppSessionRpcTest, refreshAllTorrentsFetchesEveryTorrent)
{
    auto const id1 = add_torrent(Debian);
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
    EXPECT_TRUE(has_name(id1));

    // a listed refresh only reaches the torrents it names
    auto const id2 = add_torrent(Arch);
    session_.refresh_torrents({ id1 }, TorrentKeySet::MainStats);
    pump_replies();
    EXPECT_EQ(1U, session_.torrents().size());

    session_.refresh_all_torrents(TorrentKeySet::MainStats);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 2U; }));
    EXPECT_NE(nullptr, session_.torrents().find(id2));
}

TEST_F(AppSessionRpcTest, refreshActiveTorrentsIsPartialAndAppliesRemoved)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));

    // the session marks the removal on its own thread, so one poll may be too early to carry it
    tr_torrentRemove(tr_torrentFindFromId(core_, id2), false);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_active_torrents(); },
        [this, id2] { return session_.torrents().find(id2) == nullptr; }));
    EXPECT_NE(nullptr, session_.torrents().find(id1));
}

TEST_F(AppSessionRpcTest, refreshTorrentsWithNoIdsSendsNothing)
{
    session_.refresh_torrents({}, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.quiet_for(50ms));
}

// A stats-only row has no name, so the list asks for its info; the Session fetches it.
TEST_F(AppSessionRpcTest, aTorrentThatNeedsInfoGetsMainAll)
{
    auto need_info = TorrentList::Ids{};
    auto const tag = session_.torrents().changed.connect_scoped([&need_info](TorrentList::Changes const& changes) {
        need_info.insert(std::end(need_info), std::begin(changes.need_info), std::end(changes.need_info));
    });

    auto const id = add_torrent(Debian);
    session_.refresh_all_torrents(TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id] { return has_name(id); }));
    EXPECT_EQ(TorrentList::Ids{ id }, need_info);
}

// `labels` is in `MainAll` but not `MainStats`, so only the Session's reaction to `edited` can fetch it.
TEST_F(AppSessionRpcTest, anEditedTorrentGetsMainAll)
{
    auto const id = add_torrent(Debian);

    // another client labels the torrent
    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_ids, make_list(id));
    params.try_emplace(TR_KEY_labels, make_list("linux"sv));
    rpc_.exec(TR_KEY_torrent_set, std::move(params), {});

    // the list's copy predates that edit
    seed_unedited_row(id);
    ASSERT_TRUE(has_name(id));
    ASSERT_TRUE(std::empty(session_.torrents().find(id)->labels()));

    session_.refresh_torrents({ id }, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id] {
        auto const& fetched = session_.torrents().find(id)->labels();
        return std::size(fetched) == 1U && fetched.front() == "linux";
    }));
}

// A toolkit's event queue outlives the Session, so a torrent_get reply may be delivered after it is gone.
TEST_F(AppSessionRpcTest, aTorrentReplyToADestroyedSessionDoesNothing)
{
    std::ignore = add_torrent(Debian);

    auto session = std::make_unique<TestSession>(std::string{}, prefs_, toolkit_);
    session->rpc().start(core_);
    session->refresh_all_torrents(TorrentKeySet::MainAll);
    session.reset();

    // the reply comes once the Session's client is gone, which drops it
    pump_replies();
}

TEST_F(AppSessionRpcTest, verbsWithNoIdsSendNothing)
{
    session_.send_torrent_verb(TR_KEY_torrent_start, {});
    session_.remove_torrents({}, false);
    session_.set_torrent_location({}, sandbox_dir(), false);
    session_.rename_torrent_path({}, "old", "new");

    EXPECT_EQ(Session::Tag{}, session_.set_torrents({}, TR_KEY_peer_limit, 7));

    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_TRUE(std::empty(set_done_));
}

// No poller exists, so only the verb's own re-fetch can update the list.
TEST_F(AppSessionRpcTest, startReFetchesItsTorrents)
{
    // a new torrent may verify first; start from one the list sees plainly stopped
    auto const id = add_torrent(Debian);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainAll); },
        [this, id] { return has_name(id) && activity(id) == TR_STATUS_STOPPED; }));

    session_.send_torrent_verb(TR_KEY_torrent_start, { id });
    EXPECT_TRUE(loop_.pump_until([this, id] { return activity(id) != TR_STATUS_STOPPED; }));
}

// The list starts empty each time, so the row can only come from the verb's re-fetch.
TEST_F(AppSessionRpcTest, everyVerbReFetchesItsTorrents)
{
    auto const id = add_torrent(Debian);

    for (
        auto const method : { TR_KEY_torrent_stop,
                              TR_KEY_torrent_verify,
                              TR_KEY_torrent_reannounce,
                              TR_KEY_queue_move_top,
                              TR_KEY_queue_move_up,
                              TR_KEY_queue_move_down,
                              TR_KEY_queue_move_bottom,
                              TR_KEY_torrent_start_now }) {
        session_.torrents().clear();
        session_.send_torrent_verb(method, { id, id });
        // the stats-only row needs info, so a `MainAll` fetch follows; let it land before the next clear()
        EXPECT_TRUE(loop_.pump_until([this, id] { return has_name(id); }));
    }
}

TEST_F(AppSessionRpcTest, startAllReachesEveryTorrent)
{
    // new torrents may verify first; start from two the list sees plainly stopped
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainAll); },
        [this, id1, id2] {
            return session_.torrents().size() == 2U && activity(id1) == TR_STATUS_STOPPED && activity(id2) == TR_STATUS_STOPPED;
        }));

    // A torrent that is still verifying starts when its check ends, which can be after
    // the verb's own re-fetch, so ask again until both have started.
    session_.send_torrent_verb_to_all(TR_KEY_torrent_start);
    EXPECT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainStats); },
        [this, id1, id2] { return activity(id1) != TR_STATUS_STOPPED && activity(id2) != TR_STATUS_STOPPED; }));
}

// The `_all` verbs re-fetch every torrent, a complete fetch, so the list also learns of removals.
TEST_F(AppSessionRpcTest, theAllVerbsDropTheTorrentsTheSessionLacks)
{
    auto const kept = add_torrent(Debian);

    // a torrent per verb: the first `gone` may still be closing when the second is added
    for (auto const& [method, filename] : { std::pair{ TR_KEY_torrent_start, Arch }, std::pair{ TR_KEY_torrent_stop, Gimp } }) {
        auto const gone = add_torrent(filename);
        ASSERT_TRUE(list_all(2U));

        tr_torrentRemove(tr_torrentFindFromId(core_, gone), false);

        session_.send_torrent_verb_to_all(method);
        EXPECT_TRUE(loop_.pump_until([this, gone] { return session_.torrents().find(gone) == nullptr; }));
        EXPECT_NE(nullptr, session_.torrents().find(kept));
    }
}

// A complete re-fetch answered after stop() is a network error, so it removes nothing.
TEST_F(AppSessionRpcTest, startAllAfterStopRemovesNothing)
{
    auto const id2 = add_torrent(Arch);
    std::ignore = add_torrent(Debian);
    ASSERT_TRUE(list_all(2U));

    tr_torrentRemove(tr_torrentFindFromId(core_, id2), false);

    // the start's reply is the only one in flight; running it sends the re-fetch
    session_.send_torrent_verb_to_all(TR_KEY_torrent_start);
    ASSERT_TRUE(loop_.pump_one(10s));
    rpc_.stop();

    std::ignore = loop_.quiet_for(50ms);
    EXPECT_EQ(2U, session_.torrents().size());
}

// The user hears of each torrent they add, even one that the session's first list already has.
TEST_F(AppSessionRpcTest, anAddMadeBeforeTheFirstListIsReportedAsAdded)
{
    auto added = std::vector<tr_torrent_id_t>{};
    auto const tag = session_.torrents().changed.connect_scoped([&added](TorrentList::Changes const& changes) {
        added.insert(std::end(added), std::begin(changes.added), std::end(changes.added));
    });

    session_.add_torrent(AddData{ copy_asset(Arch) });
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([&added] { return !std::empty(added); }));
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    pump_replies();
    EXPECT_EQ(1U, std::size(added));
}

TEST_F(AppSessionRpcTest, queueMoveReFetchesEachPositionItShifts)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));
    ASSERT_LT(session_.torrents().find(id1)->queue_position(), session_.torrents().find(id2)->queue_position());

    session_.send_torrent_verb(TR_KEY_queue_move_top, { id2 });
    EXPECT_TRUE(loop_.pump_until([this, id2] { return session_.torrents().find(id2)->queue_position() == 0U; }));
    EXPECT_EQ(1U, session_.torrents().find(id1)->queue_position());
}

TEST_F(AppSessionRpcTest, removeDropsTheRowsAtOnce)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));

    session_.remove_torrents({ session_.torrents().find(id2)->hash() }, false);
    EXPECT_TRUE(loop_.pump_until([this, id2] { return session_.torrents().find(id2) == nullptr; }));
    EXPECT_NE(nullptr, session_.torrents().find(id1));
    EXPECT_FALSE(session_has(id2));
}

// The session moves asynchronously and marks the torrent edited when done; `edited` fetches `MainAll`.
TEST_F(AppSessionRpcTest, setLocationReachesTheListThroughEdited)
{
    auto const id = add_torrent(Debian);
    seed_unedited_row(id);

    auto const location = fmt::format("{:s}/b", sandbox_dir());
    session_.set_torrent_location({ id }, location, false);
    ASSERT_TRUE(loop_.pump_until([this, id, &location] { return session_download_dir(id) == location; }));
    EXPECT_NE(location, session_.torrents().find(id)->download_dir().sv());

    // `download_dir` is in `MainAll`, not `MainStats`
    session_.refresh_torrents({ id }, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id, &location] { return session_.torrents().find(id)->download_dir() == location; }));
}

TEST_F(AppSessionRpcTest, renameFailureFiresTheSignal)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "no-such", "x");
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    ASSERT_EQ(1U, std::size(failures));
    auto const& failure = failures.front();
    EXPECT_EQ("no-such", failure.old_path);
    EXPECT_EQ("x", failure.new_name);
    EXPECT_EQ(RequestError::Kind::Refused, failure.error.kind);
    EXPECT_FALSE(std::empty(failure.error.message));
    EXPECT_EQ(nullptr, session_.torrents().find(id));
}

// Neither path exists, so a sent rename would fail.
TEST_F(AppSessionRpcTest, aRenameThatKeepsTheNameSendsNothing)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "no-such", "no-such");
    session_.rename_torrent_path({ id }, "no-such/dir", "dir");
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_TRUE(std::empty(failures));

    session_.rename_torrent_path({ id }, "no-such/dir", "no-such");
    EXPECT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(1U, std::size(failures));
}

// `name` is in `Rename` but not `MainStats`, and the list's row is seeded, so only the re-fetch updates it.
TEST_F(AppSessionRpcTest, renameReFetchesTheTorrent)
{
    auto const id = add_torrent(Debian);
    seed_unedited_row(id);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "debian-11.2.0-amd64-DVD-1.iso", "renamed.iso");
    EXPECT_TRUE(loop_.pump_until([this, id] { return session_.torrents().find(id)->name() == "renamed.iso"; }));
    EXPECT_TRUE(std::empty(failures));
}

TEST_F(AppSessionRpcTest, setLocationFailureFiresTheSignal)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_location_failed };

    session_.set_torrent_location({ id }, "relative/path", true);
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    ASSERT_EQ(1U, std::size(failures));
    EXPECT_EQ("relative/path", failures.front().location);
    EXPECT_EQ(RequestError::Kind::Refused, failures.front().error.kind);
    EXPECT_FALSE(std::empty(failures.front().error.message));
}

// Torrents that share a dir start there, whatever the recent locations hold.
TEST_F(AppSessionRpcTest, locationChoicesStartAtTheTorrentsSharedDir)
{
    auto const dir = fmt::format("{:s}/shared", sandbox_dir());
    auto const id1 = add_torrent(Debian, dir);
    auto const id2 = add_torrent(Arch, dir);
    ASSERT_TRUE(list_all(2U));

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_relocate_paths, tr::serializer::to_variant(std::vector<std::string>{ "/other" }));
    session_.import_session_settings(settings);

    auto const choices = session_.location_choices(Session::Ids{ id1, id2, 999 });
    EXPECT_EQ(std::vector<std::string>{ "/other" }, choices.recent_paths);
    EXPECT_EQ(dir, choices.location);
    EXPECT_TRUE(choices.move);
}

// Torrents in different dirs start at the newest recent location.
TEST_F(AppSessionRpcTest, locationChoicesFallBackToTheNewestRecentPath)
{
    auto const id1 = add_torrent(Debian, fmt::format("{:s}/a", sandbox_dir()));
    auto const id2 = add_torrent(Arch, fmt::format("{:s}/b", sandbox_dir()));

    // the session records a location once the torrent is there
    auto const recent = fmt::format("{:s}/c", sandbox_dir());
    session_.set_torrent_location({ id1 }, recent, false);
    ASSERT_TRUE(loop_.pump_until([this, id1, &recent] { return session_download_dir(id1) == recent; }));
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    session_.refresh_session_info();
    auto const ids = Session::Ids{ id1, id2 };
    ASSERT_TRUE(loop_.pump_until([this, &ids, &recent] {
        auto const paths = session_.location_choices(ids).recent_paths;
        return session_.torrents().size() == 2U && !std::empty(paths) && paths.front() == recent;
    }));

    auto const choices = session_.location_choices(ids);
    EXPECT_EQ(recent, choices.recent_paths.front());
    EXPECT_EQ(recent, choices.location);
    EXPECT_FALSE(choices.move); // as the last set_torrent_location() chose
}

// The session records a new torrent's folder as it adds it, and reports it in its info.
TEST_F(AppSessionRpcTest, theSessionInfoReportsAnAddedTorrentsFolder)
{
    auto const download_dir = fmt::format("{:s}/dl", sandbox_dir());
    auto options = AddOptions{};
    options.download_dir = download_dir;
    session_.add_torrent(AddData{ copy_asset(Arch) }, std::move(options));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));

    session_.refresh_session_info();
    EXPECT_TRUE(loop_.pump_until([this, &download_dir] {
        auto const& paths = session_.recent_download_paths();
        return !std::empty(paths) && paths.front() == download_dir;
    }));
}

// `peer_limit` is in `DetailPoll` but not `MainAll`, so only the set's re-fetch can bring it.
TEST_F(AppSessionRpcTest, setTorrentsFiresItsTagAfterTheReFetchLands)
{
    auto const id = add_torrent(Debian);

    auto peer_limit_at_done = std::optional<uint16_t>{};
    auto const tag = session_.torrent_set_done.connect_scoped(
        [this, id, &peer_limit_at_done](Session::Tag /*set*/, Session::SetResult const& /*result*/) {
            if (auto const* const tor = session_.torrents().find(id); tor != nullptr) {
                peer_limit_at_done = tor->peer_limit();
            }
        });

    auto const set = session_.set_torrents({ id, id }, TR_KEY_peer_limit, 7);
    EXPECT_NE(Session::Tag{}, set);
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    ASSERT_EQ(1U, std::size(set_done_));
    auto const& [done, result] = set_done_.front();
    EXPECT_EQ(set, done);
    EXPECT_TRUE(result.success());
    EXPECT_FALSE(result.error);
    EXPECT_EQ(7U, peer_limit_at_done);
}

TEST_F(AppSessionRpcTest, setTorrentsIssuesADistinctTagPerCall)
{
    auto const id = add_torrent(Debian);

    auto const first = session_.set_torrents({ id }, TR_KEY_peer_limit, 7);
    auto const second = session_.set_torrents({ id }, TR_KEY_peer_limit, 8);
    EXPECT_NE(first, second);
    EXPECT_NE(Session::Tag{}, first);
    EXPECT_NE(Session::Tag{}, second);

    ASSERT_TRUE(loop_.pump_until([this] { return std::size(set_done_) == 2U; }));
    std::ignore = loop_.quiet_for(50ms); // the new row's `MainAll` fetch lands here
    auto done = std::vector{ std::get<Session::Tag>(set_done_[0]), std::get<Session::Tag>(set_done_[1]) };
    std::ranges::sort(done);
    EXPECT_EQ((std::vector{ std::min(first, second), std::max(first, second) }), done);
}

// A failed set ends the chain before the re-fetch, so the list stays empty.
TEST_F(AppSessionRpcTest, setTorrentsFiresItsTagOnFailure)
{
    auto const id = add_torrent(Debian);

    // file indices must be integers
    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_files_wanted, make_list("not-an-index"sv));
    auto const set = session_.set_torrents({ id }, std::move(params));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    ASSERT_EQ(1U, std::size(set_done_));
    auto const& [done, result] = set_done_.front();
    EXPECT_EQ(set, done);
    EXPECT_FALSE(result.success());
    ASSERT_TRUE(result.error);
    EXPECT_EQ(RequestError::Kind::Refused, result.error->kind);
    EXPECT_FALSE(std::empty(result.error->message));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(0U, session_.torrents().size());
}

TEST_F(AppSessionRpcTest, setTorrentsReportsAnInvalidTrackerList)
{
    auto const id = add_torrent(Debian);

    std::ignore = session_.set_torrents({ id }, TR_KEY_tracker_list, "not a url"s);

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    auto const& result = std::get<Session::SetResult>(set_done_.front());
    EXPECT_FALSE(result.success());
    ASSERT_TRUE(result.error);
    EXPECT_FALSE(result.error->is_network_error());
}

TEST_F(AppSessionRpcTest, refreshSessionStatsImportsTheReply)
{
    auto updates = Emissions{ session_.stats_updated };

    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return !std::empty(updates); }));
    EXPECT_EQ(1U, std::size(updates));
    EXPECT_GE(session_.stats().sessionCount, 1U);
    EXPECT_GE(session_.cumulative_stats().sessionCount, 1U);
}

TEST_F(AppSessionRpcTest, resetSessionStatsZeroesThemAndRefreshes)
{
    auto updates = Emissions{ session_.stats_updated };
    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return std::size(updates) == 1U; }));
    ASSERT_GE(session_.cumulative_stats().sessionCount, 1U);

    session_.reset_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return std::size(updates) == 2U; }));
    EXPECT_EQ(0U, session_.stats().sessionCount);
    EXPECT_EQ(0U, session_.cumulative_stats().sessionCount);
}

TEST_F(AppSessionRpcTest, refreshSessionInfoImportsTheReply)
{
    auto const session_limit = uint16_t{ 99 };
    ASSERT_NE(session_limit, prefs_.get<size_t>(TR_KEY_peer_limit_global));
    tr_sessionSetPeerLimit(core_, session_limit);
    ASSERT_TRUE(loop_.pump_until([this] { return tr_sessionGetPeerLimit(core_) == session_limit; }));

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(session_.session_version()); }));
    EXPECT_EQ(session_limit, prefs_.get<size_t>(TR_KEY_peer_limit_global));
    EXPECT_FALSE(session_.is_embedded());
}

// A daemon is Local while this machine holds the lock file its session id names,
// which only a process sharing this machine's temp dir can hold. Any other daemon
// is Remote, so a client can be wrong only by offering too little.
TEST_F(AppSessionRpcTest, aSessionOnThisMachineReachedOverRpcIsLocal)
{
#ifdef __sun
    // tr_session_id::is_local() relies on file locking that Solaris lacks
    GTEST_SKIP();
#endif

    EXPECT_FALSE(session_.is_local_filesystem()); // unknown until the session reports its id

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.is_local_filesystem(); }));
    EXPECT_FALSE(session_.is_embedded());
}

} // namespace
