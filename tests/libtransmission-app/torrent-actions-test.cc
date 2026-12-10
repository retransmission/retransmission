// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdint> // int64_t
#include <ctime> // time_t
#include <initializer_list>
#include <iterator> // std::size()
#include <optional>
#include <ostream>
#include <utility> // std::move
#include <vector>

#include <gtest/gtest.h>

#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_torrent_activity, tr_torrent_id_t
#include <libtransmission/variant.h>

#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-actions.h"
#include "libtransmission-app/torrent-list.h"

#include "mock-rpc-server.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using tr::app::Session;
using tr::app::TorrentAction;
using tr::app::TorrentActions;

namespace tr::app
{
// so failures name the actions that are on instead of printing bytes
void PrintTo(TorrentActions const& actions, std::ostream* os)
{
    static auto constexpr Names = std::to_array<char const*>({
        "Start",         "StartNow",        "Pause",      "Verify",         "Reannounce", "QueueMoveTop", "QueueMoveUp",
        "QueueMoveDown", "QueueMoveBottom", "StartAll",   "PauseAll",       "Remove",     "Delete",       "SetLocation",
        "Properties",    "DeselectAll",     "OpenFolder", "CopyMagnetLink", "SelectAll",
    });
    static_assert(std::size(Names) == TorrentActionCount);

    *os << '{';
    for (auto i = 0U; i < TorrentActionCount; ++i) {
        if (actions.enabled(static_cast<TorrentAction>(i))) {
            *os << ' ' << Names[i];
        }
    }
    *os << " }";
}
} // namespace tr::app

namespace
{

auto constexpr Now = time_t{ 1'000'000 };

// a torrent in the list
struct Spec {
    tr_torrent_id_t id = 0;
    tr_torrent_activity status = TR_STATUS_STOPPED;
    bool has_metadata = true;
    time_t manual_announce_time = 0;
};

// lists `specs` in `session.torrents()`, as a complete fetch would
void list_torrents(Session& session, std::initializer_list<Spec> const specs)
{
    auto rows = tr_variant::Vector{};
    for (auto const& spec : specs) {
        rows.emplace_back(make_row(
            spec.id,
            kv(TR_KEY_status, static_cast<int64_t>(spec.status)),
            kv(TR_KEY_metadata_percent_complete, spec.has_metadata ? 1.0 : 0.0),
            kv(TR_KEY_manual_announce_time, static_cast<int64_t>(spec.manual_announce_time))));
    }
    session.torrents().update(make_args(std::move(rows)), tr::app::TorrentList::Coverage::Complete, Now);
}

[[nodiscard]] TorrentActions enabling(std::initializer_list<TorrentAction> const actions)
{
    auto enabled = TorrentActions{};
    for (auto const action : actions) {
        enabled.set_enabled(action, true);
    }
    return enabled;
}

class AppTorrentActionsTest
    : public TransmissionTest
    , public SessionUnderTest<TypedSession>
{
protected:
    void SetUp() override
    {
        session_.set_session_type(Session::Type::Local);
    }

    void set_torrents(std::initializer_list<Spec> const specs)
    {
        list_torrents(session_, specs);
    }

    [[nodiscard]] TorrentActions actions(std::vector<tr_torrent_id_t> const& selected) const
    {
        return tr::app::torrent_actions(session_, selected, Now);
    }

    // the ids `action` handed the client, or nullopt if it didn't run there
    [[nodiscard]] std::optional<Session::Ids> run_in_client(
        TorrentAction const action,
        std::vector<tr_torrent_id_t> const& selected)
    {
        auto handed = std::optional<Session::Ids>{};
        auto const ran = tr::app::run_torrent_action(session_, action, selected, Now, [&handed](Session::Ids ids) {
            handed = std::move(ids);
        });
        EXPECT_EQ(ran, handed.has_value());
        return handed;
    }
};

} // namespace

TEST_F(AppTorrentActionsTest, anEmptyListEnablesNothing)
{
    EXPECT_EQ(TorrentActions{}, actions({}));
}

TEST_F(AppTorrentActionsTest, noSelectionEnablesOnlyTheListActions)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_SEED } });

    EXPECT_EQ(enabling({ TorrentAction::StartAll, TorrentAction::PauseAll, TorrentAction::SelectAll }), actions({}));
}

TEST_F(AppTorrentActionsTest, aSelectionEnablesItsActions)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_SEED } });

    auto const one = actions({ 1 });
    for (
        auto const action : { TorrentAction::QueueMoveTop,
                              TorrentAction::QueueMoveUp,
                              TorrentAction::QueueMoveDown,
                              TorrentAction::QueueMoveBottom,
                              TorrentAction::Remove,
                              TorrentAction::Delete,
                              TorrentAction::SetLocation,
                              TorrentAction::Properties,
                              TorrentAction::DeselectAll }) {
        EXPECT_TRUE(one.enabled(action)) << static_cast<int>(action);
    }
}

TEST_F(AppTorrentActionsTest, selectAllStaysOnWhenEveryTorrentIsSelected)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    EXPECT_TRUE(actions({ 1, 2 }).enabled(TorrentAction::SelectAll));
}

TEST_F(AppTorrentActionsTest, startAndPauseFollowTheSelectedTorrents)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_DOWNLOAD } });

    auto const paused = actions({ 1 });
    EXPECT_TRUE(paused.enabled(TorrentAction::Start));
    EXPECT_FALSE(paused.enabled(TorrentAction::Pause));

    auto const running = actions({ 2 });
    EXPECT_FALSE(running.enabled(TorrentAction::Start));
    EXPECT_TRUE(running.enabled(TorrentAction::Pause));

    auto const both = actions({ 1, 2 });
    EXPECT_TRUE(both.enabled(TorrentAction::Start));
    EXPECT_TRUE(both.enabled(TorrentAction::Pause));
}

TEST_F(AppTorrentActionsTest, startNowAlsoTakesAQueuedTorrent)
{
    set_torrents(
        { { .id = 1, .status = TR_STATUS_DOWNLOAD_WAIT },
          { .id = 2, .status = TR_STATUS_SEED_WAIT },
          { .id = 3, .status = TR_STATUS_SEED } });

    for (auto const id : { 1, 2 }) {
        auto const queued = actions({ id });
        EXPECT_TRUE(queued.enabled(TorrentAction::StartNow)) << id;
        EXPECT_FALSE(queued.enabled(TorrentAction::Start)) << id;
    }

    EXPECT_FALSE(actions({ 3 }).enabled(TorrentAction::StartNow));
}

TEST_F(AppTorrentActionsTest, startAllAndPauseAllReadEveryTorrent)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_STOPPED } });
    EXPECT_TRUE(actions({}).enabled(TorrentAction::StartAll));
    EXPECT_FALSE(actions({}).enabled(TorrentAction::PauseAll));

    set_torrents({ { .id = 1, .status = TR_STATUS_SEED }, { .id = 2, .status = TR_STATUS_DOWNLOAD_WAIT } });
    EXPECT_FALSE(actions({ 1 }).enabled(TorrentAction::StartAll));
    EXPECT_TRUE(actions({ 1 }).enabled(TorrentAction::PauseAll));
}

TEST_F(AppTorrentActionsTest, verifyNeedsMetadata)
{
    set_torrents({ { .id = 1, .has_metadata = false }, { .id = 2, .has_metadata = true } });

    EXPECT_FALSE(actions({ 1 }).enabled(TorrentAction::Verify));
    EXPECT_TRUE(actions({ 1, 2 }).enabled(TorrentAction::Verify));
}

TEST_F(AppTorrentActionsTest, reannounceNeedsOneTorrentThatCanAnnounceNow)
{
    set_torrents(
        {
            { .id = 1, .status = TR_STATUS_SEED, .manual_announce_time = Now },
            { .id = 2, .status = TR_STATUS_SEED, .manual_announce_time = Now + 1 },
            { .id = 3, .status = TR_STATUS_STOPPED, .manual_announce_time = 0 },
        });

    EXPECT_TRUE(actions({ 1 }).enabled(TorrentAction::Reannounce));
    EXPECT_FALSE(actions({ 2 }).enabled(TorrentAction::Reannounce)); // too soon
    EXPECT_FALSE(actions({ 3 }).enabled(TorrentAction::Reannounce)); // paused
    EXPECT_TRUE(actions({ 1, 2, 3 }).enabled(TorrentAction::Reannounce));
}

TEST_F(AppTorrentActionsTest, openFolderAndCopyMagnetLinkNeedExactlyOneTorrent)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    auto const one = actions({ 1 });
    EXPECT_TRUE(one.enabled(TorrentAction::OpenFolder));
    EXPECT_TRUE(one.enabled(TorrentAction::CopyMagnetLink));

    auto const two = actions({ 1, 2 });
    EXPECT_FALSE(two.enabled(TorrentAction::OpenFolder));
    EXPECT_FALSE(two.enabled(TorrentAction::CopyMagnetLink));
}

TEST_F(AppTorrentActionsTest, openFolderNeedsAnOpenablePath)
{
    set_torrents({ { .id = 1, .has_metadata = false }, { .id = 2 } });

    EXPECT_FALSE(actions({ 1 }).enabled(TorrentAction::OpenFolder));
    EXPECT_TRUE(actions({ 1 }).enabled(TorrentAction::CopyMagnetLink));

    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(actions({ 2 }).enabled(TorrentAction::OpenFolder));
}

TEST_F(AppTorrentActionsTest, skipsUnlistedIdsAndCountsARepeatedIdOnce)
{
    set_torrents({ { .id = 1 } });

    EXPECT_FALSE(actions({ 9 }).enabled(TorrentAction::Remove));

    auto const repeated = actions({ 1, 9, 1 });
    EXPECT_TRUE(repeated.enabled(TorrentAction::Remove));
    EXPECT_TRUE(repeated.enabled(TorrentAction::OpenFolder));
    EXPECT_TRUE(repeated.enabled(TorrentAction::CopyMagnetLink));
}

// --- run_torrent_action()

TEST_F(AppTorrentActionsTest, aClientActionGetsTheListedSelection)
{
    set_torrents({ { .id = 1 }, { .id = 3 } });

    EXPECT_EQ((Session::Ids{ 1, 3 }), run_in_client(TorrentAction::Remove, { 3, 9, 1, 3 }));
    EXPECT_EQ(Session::Ids{}, run_in_client(TorrentAction::SelectAll, {}));
}

// e.g. a shortcut that fires before the client disables the action
TEST_F(AppTorrentActionsTest, aDisabledClientActionDoesNotRun)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    EXPECT_EQ(std::nullopt, run_in_client(TorrentAction::CopyMagnetLink, {}));
    EXPECT_EQ(std::nullopt, run_in_client(TorrentAction::OpenFolder, { 1, 2 }));
    EXPECT_EQ(std::nullopt, run_in_client(TorrentAction::Properties, { 9 }));
}

class AppRunTorrentActionTest : public MockRpcSessionTest
{
protected:
    // whether `action` ran; fails if it went to the client
    [[nodiscard]] bool run(TorrentAction const action, std::vector<tr_torrent_id_t> const& selected)
    {
        return tr::app::run_torrent_action(session_, action, selected, Now, [](Session::Ids const& /*ids*/) {
            ADD_FAILURE() << "a session verb went to the client";
        });
    }
};

TEST_F(AppRunTorrentActionTest, aVerbRunsOnTheListedSelection)
{
    list_torrents(session_, { { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_DOWNLOAD } });
    connect();

    EXPECT_TRUE(run(TorrentAction::Start, { 2, 9, 1 }));
    auto const requests = take_requests(2U); // the verb, then its re-fetch
    ASSERT_EQ(2U, std::size(requests));
    EXPECT_EQ("torrent_start", requests.front().method);
    EXPECT_EQ((Session::Ids{ 1, 2 }), requests.front().ids);
}

TEST_F(AppRunTorrentActionTest, aDisabledVerbSendsNothing)
{
    list_torrents(session_, { { .id = 1, .status = TR_STATUS_DOWNLOAD } });
    connect();

    EXPECT_FALSE(run(TorrentAction::Start, { 1 }));
    EXPECT_FALSE(run(TorrentAction::Pause, {}));
    EXPECT_TRUE(no_requests());
}

// A torrent without metadata has no data to verify.
TEST_F(AppRunTorrentActionTest, verifySkipsTorrentsWithoutMetadata)
{
    list_torrents(session_, { { .id = 1, .has_metadata = false }, { .id = 2 } });
    connect();

    EXPECT_TRUE(run(TorrentAction::Verify, { 1, 2 }));
    auto const requests = take_requests(2U); // the verb, then its re-fetch
    ASSERT_EQ(2U, std::size(requests));
    EXPECT_EQ("torrent_verify", requests.front().method);
    EXPECT_EQ(Session::Ids{ 2 }, requests.front().ids);
}

TEST_F(AppRunTorrentActionTest, theAllVerbsNameEveryTorrent)
{
    list_torrents(session_, { { .id = 1, .status = TR_STATUS_STOPPED } });
    connect();

    EXPECT_TRUE(run(TorrentAction::StartAll, {}));
    auto const requests = take_requests(2U); // the verb, then its re-fetch
    ASSERT_EQ(2U, std::size(requests));
    EXPECT_EQ("torrent_start", requests.front().method);
    EXPECT_TRUE(std::empty(requests.front().ids));
}
