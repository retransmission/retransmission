// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t
#include <ctime> // time_t
#include <initializer_list>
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

#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using tr::app::Session;
using tr::app::TorrentActions;

namespace tr::app
{
// so failures name the actions that are on instead of printing bytes
void PrintTo(TorrentActions const& actions, std::ostream* os)
{
    auto const print = [os](bool const on, char const* const name) {
        if (on) {
            *os << ' ' << name;
        }
    };
    *os << '{';
    print(actions.any_selected, "any_selected");
    print(actions.start, "start");
    print(actions.start_now, "start_now");
    print(actions.pause, "pause");
    print(actions.verify, "verify");
    print(actions.reannounce, "reannounce");
    print(actions.open_folder, "open_folder");
    print(actions.copy_magnet_link, "copy_magnet_link");
    print(actions.start_all, "start_all");
    print(actions.pause_all, "pause_all");
    print(actions.select_all, "select_all");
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
        auto rows = tr_variant::Vector{};
        for (auto const& spec : specs) {
            rows.emplace_back(make_row(
                spec.id,
                kv(TR_KEY_status, static_cast<int64_t>(spec.status)),
                kv(TR_KEY_metadata_percent_complete, spec.has_metadata ? 1.0 : 0.0),
                kv(TR_KEY_manual_announce_time, static_cast<int64_t>(spec.manual_announce_time))));
        }
        session_.torrents().update(make_args(std::move(rows)), tr::app::TorrentList::Coverage::Complete, Now);
    }

    [[nodiscard]] TorrentActions actions(std::vector<tr_torrent_id_t> const& selected) const
    {
        return tr::app::torrent_actions(session_, selected, Now);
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

    auto expected = TorrentActions{};
    expected.start_all = true;
    expected.pause_all = true;
    expected.select_all = true;
    EXPECT_EQ(expected, actions({}));
}

TEST_F(AppTorrentActionsTest, selectAllStaysOnWhenEveryTorrentIsSelected)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    EXPECT_TRUE(actions({ 1, 2 }).select_all);
}

TEST_F(AppTorrentActionsTest, startAndPauseFollowTheSelectedTorrents)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_DOWNLOAD } });

    auto const paused = actions({ 1 });
    EXPECT_TRUE(paused.start);
    EXPECT_FALSE(paused.pause);

    auto const running = actions({ 2 });
    EXPECT_FALSE(running.start);
    EXPECT_TRUE(running.pause);

    auto const both = actions({ 1, 2 });
    EXPECT_TRUE(both.start);
    EXPECT_TRUE(both.pause);
}

TEST_F(AppTorrentActionsTest, startNowAlsoTakesAQueuedTorrent)
{
    set_torrents(
        { { .id = 1, .status = TR_STATUS_DOWNLOAD_WAIT },
          { .id = 2, .status = TR_STATUS_SEED_WAIT },
          { .id = 3, .status = TR_STATUS_SEED } });

    for (auto const id : { 1, 2 }) {
        auto const queued = actions({ id });
        EXPECT_TRUE(queued.start_now) << id;
        EXPECT_FALSE(queued.start) << id;
    }

    EXPECT_FALSE(actions({ 3 }).start_now);
}

TEST_F(AppTorrentActionsTest, startAllAndPauseAllReadEveryTorrent)
{
    set_torrents({ { .id = 1, .status = TR_STATUS_STOPPED }, { .id = 2, .status = TR_STATUS_STOPPED } });
    EXPECT_TRUE(actions({}).start_all);
    EXPECT_FALSE(actions({}).pause_all);

    set_torrents({ { .id = 1, .status = TR_STATUS_SEED }, { .id = 2, .status = TR_STATUS_DOWNLOAD_WAIT } });
    EXPECT_FALSE(actions({ 1 }).start_all);
    EXPECT_TRUE(actions({ 1 }).pause_all);
}

TEST_F(AppTorrentActionsTest, verifyNeedsMetadata)
{
    set_torrents({ { .id = 1, .has_metadata = false }, { .id = 2, .has_metadata = true } });

    EXPECT_FALSE(actions({ 1 }).verify);
    EXPECT_TRUE(actions({ 1, 2 }).verify);
}

TEST_F(AppTorrentActionsTest, reannounceNeedsOneTorrentThatCanAnnounceNow)
{
    set_torrents(
        {
            { .id = 1, .status = TR_STATUS_SEED, .manual_announce_time = Now },
            { .id = 2, .status = TR_STATUS_SEED, .manual_announce_time = Now + 1 },
            { .id = 3, .status = TR_STATUS_STOPPED, .manual_announce_time = 0 },
        });

    EXPECT_TRUE(actions({ 1 }).reannounce);
    EXPECT_FALSE(actions({ 2 }).reannounce); // too soon
    EXPECT_FALSE(actions({ 3 }).reannounce); // paused
    EXPECT_TRUE(actions({ 1, 2, 3 }).reannounce);
}

TEST_F(AppTorrentActionsTest, openFolderAndCopyMagnetLinkNeedExactlyOneTorrent)
{
    set_torrents({ { .id = 1 }, { .id = 2 } });

    auto const one = actions({ 1 });
    EXPECT_TRUE(one.open_folder);
    EXPECT_TRUE(one.copy_magnet_link);

    auto const two = actions({ 1, 2 });
    EXPECT_FALSE(two.open_folder);
    EXPECT_FALSE(two.copy_magnet_link);
}

TEST_F(AppTorrentActionsTest, openFolderNeedsAnOpenablePath)
{
    set_torrents({ { .id = 1, .has_metadata = false }, { .id = 2 } });

    EXPECT_FALSE(actions({ 1 }).open_folder);
    EXPECT_TRUE(actions({ 1 }).copy_magnet_link);

    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(actions({ 2 }).open_folder);
}

TEST_F(AppTorrentActionsTest, skipsUnlistedIdsAndCountsARepeatedIdOnce)
{
    set_torrents({ { .id = 1 } });

    EXPECT_FALSE(actions({ 9 }).any_selected);

    auto const repeated = actions({ 1, 9, 1 });
    EXPECT_TRUE(repeated.any_selected);
    EXPECT_TRUE(repeated.open_folder);
    EXPECT_TRUE(repeated.copy_magnet_link);
}
