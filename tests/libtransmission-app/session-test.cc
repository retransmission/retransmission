// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <ctime> // std::time()
#include <functional>

#include <libtransmission/log.h>
#include <libtransmission/session-id.h>

#include "libtransmission-app/rpc-client.h"

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

// Run RpcClient continuations inline, for a Session whose client is never
// started: its only reply is the "not connected" error, which then runs inside
// exec() itself, on the test thread. A started client answers on the session
// thread, which UiThreadFunc forbids, so those tests pump a UiLoop instead.
// Not for set_torrents(): `torrent_set_done` would fire inside the call,
// before the caller holds the tag.
[[nodiscard]] RpcClient::UiThreadFunc inline_marshaler()
{
    return [](std::function<void()> const& fn) {
        fn();
    };
}

// A Session whose client is never started, so every reply is the inline "not connected" error.
class AppSessionTest : public TransmissionTest
{
protected:
    TestToolkit toolkit_{ inline_marshaler() };
    Prefs prefs_;
    TestSession session_{ std::string{}, prefs_, toolkit_ };
};

TEST_F(AppSessionTest, inhibitsSleepOnlyWhenLocalActiveAndEnabled)
{
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);

    EXPECT_FALSE(session_.should_inhibit_sleep()); // unknown type, nothing active

    session_.set_session_type(Session::Type::Local); // a local daemon
    EXPECT_FALSE(session_.should_inhibit_sleep()); // still nothing active

    session_.set_busy(true);
    EXPECT_TRUE(session_.should_inhibit_sleep()); // local + busy + enabled

    // toggling the preference is honored immediately
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, false);
    EXPECT_FALSE(session_.should_inhibit_sleep());
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    // a remote session never inhibits, even with active transfers
    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(session_.should_inhibit_sleep());

    // going non-local also forgets the busy state, so returning to a local
    // session starts clean instead of inheriting the earlier activity
    session_.set_session_type(Session::Type::Local);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// What a client may offer, by where the session runs. An unknown type offers nothing.
TEST_F(AppSessionTest, featuresFollowTheSessionType)
{
    struct Expected {
        std::string_view name;
        std::optional<Session::Type> type;
        bool local_filesystem;
        bool message_log;
        bool rpc_server_settings;
        bool sleep_inhibit;
    };

    static auto constexpr Rows = std::to_array<Expected>({
        { .name = "unknown",
          .type = std::nullopt,
          .local_filesystem = false,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = false },
        { .name = "embedded",
          .type = Session::Type::Embedded,
          .local_filesystem = true,
          .message_log = true,
          .rpc_server_settings = true,
          .sleep_inhibit = true },
        { .name = "local daemon",
          .type = Session::Type::Local,
          .local_filesystem = true,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = true },
        { .name = "remote daemon",
          .type = Session::Type::Remote,
          .local_filesystem = false,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = false },
    });

    for (auto const& row : Rows) {
        SCOPED_TRACE(row.name);
        session_.set_session_type(row.type);
        EXPECT_EQ(row.local_filesystem, session_.is_local_filesystem());
        EXPECT_EQ(row.message_log, session_.has_message_log());
        EXPECT_EQ(row.rpc_server_settings, session_.has_rpc_server_settings());
        EXPECT_EQ(row.sleep_inhibit, session_.can_inhibit_sleep());
    }
}

TEST_F(AppSessionTest, typeChangedFiresOncePerChange)
{
    auto changes = Emissions{ session_.type_changed };

    session_.set_session_type(Session::Type::Local);
    session_.set_session_type(Session::Type::Local);
    EXPECT_EQ(1U, std::size(changes));

    session_.set_session_type(Session::Type::Remote);
    EXPECT_EQ(2U, std::size(changes));

    // stop() forgets the session, so its type is unknown until the next one reports
    session_.stop();
    EXPECT_EQ(3U, std::size(changes));
    EXPECT_FALSE(session_.is_local_filesystem());
}

// so a pending edit can still reach the session that the user made it for
TEST_F(AppSessionTest, stoppingFiresWhileTheSessionIsStillKnown)
{
    session_.set_session_type(Session::Type::Local);

    auto was_local = std::optional<bool>{};
    auto const tag = session_.stopping.connect_scoped([this, &was_local] { was_local = session_.is_local_filesystem(); });
    session_.stop();

    EXPECT_EQ(true, was_local);
    EXPECT_FALSE(session_.is_local_filesystem());
}

// message_level applies to this process's logger rather than being
// sent over RPC, so it works without any session at all.
TEST_F(AppSessionTest, appliesMessageLevelToTheProcessLogger)
{
    auto const old_level = tr_logGetLevel();
    auto const new_level = old_level == TR_LOG_DEBUG ? TR_LOG_INFO : TR_LOG_DEBUG;

    prefs_.set(TR_KEY_message_level, new_level);
    EXPECT_EQ(new_level, tr_logGetLevel());

    tr_logSetLevel(old_level);
}

// Importing only covers the session's own settings; an app pref that
// happens to be in the imported map must be left alone.
TEST_F(AppSessionTest, importingSettingsIgnoresAppPrefs)
{
    auto const old_statusbar = prefs_.get<bool>(TR_KEY_show_statusbar);

    auto settings = tr_variant::Map{ 2U };
    settings.insert_or_assign(TR_KEY_show_statusbar, !old_statusbar);
    settings.insert_or_assign(TR_KEY_peer_limit_global, 123);
    session_.import_session_settings(settings);

    EXPECT_EQ(old_statusbar, prefs_.get<bool>(TR_KEY_show_statusbar));
    EXPECT_EQ(123U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

// A session_get response reports the blocklist info;
// a response without it keeps the info from before.
TEST_F(AppSessionTest, importingSettingsReadsBlocklistInfo)
{
    using Updated = Session::BlocklistInfo::Updated;
    auto changes = Emissions{ session_.blocklist_info_changed };
    EXPECT_FALSE(session_.blocklist_info().rule_count.has_value());
    EXPECT_EQ(Updated::Unknown, session_.blocklist_info().updated);

    auto settings = tr_variant::Map{ 2U };
    settings.insert_or_assign(TR_KEY_blocklist_size, 42);
    settings.insert_or_assign(TR_KEY_blocklist_date, 1700000000);
    session_.import_session_settings(settings);
    session_.import_session_settings(tr_variant::Map{});
    EXPECT_EQ(1U, std::size(changes));

    auto const& info = session_.blocklist_info();
    EXPECT_EQ(info.rule_count, 42);
    EXPECT_EQ(Updated::At, info.updated);
    // Compare the counts, not the sys_seconds.
    // Printing a sys_seconds on failure needs std::to_chars for floating point, which old macOS lacks.
    EXPECT_EQ(info.updated_at.time_since_epoch().count(), 1700000000);

    settings.insert_or_assign(TR_KEY_blocklist_date, 0);
    session_.import_session_settings(settings);
    EXPECT_EQ(Updated::Never, session_.blocklist_info().updated);
    EXPECT_EQ(2U, std::size(changes));

    session_.clear_session_info();
    EXPECT_FALSE(session_.blocklist_info().rule_count.has_value());
    EXPECT_EQ(Updated::Unknown, session_.blocklist_info().updated);
    EXPECT_EQ(3U, std::size(changes));
}

// The recent download folders are the session's, so a forgotten session, or one that doesn't
// report them, leaves none, and they never land in the prefs, which outlive the session.
TEST_F(AppSessionTest, recentDownloadPathsAreTheSessions)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_download_paths, tr::serializer::to_variant(paths));
    session_.import_session_info(settings);
    EXPECT_EQ(paths, session_.recent_download_paths());
    EXPECT_FALSE(tr::app::prefs_is_core(TR_KEY_recent_download_paths));

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(std::empty(session_.recent_download_paths()));

    session_.import_session_info(settings);
    session_.stop();
    EXPECT_TRUE(std::empty(session_.recent_download_paths()));
}

// The recent locations are the session's: a session that doesn't report them, or a stopped one,
// leaves none, and torrents in no shared dir start at the download dir.
TEST_F(AppSessionTest, locationChoicesTakeTheRecentPathsTheSessionReported)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_relocate_paths, tr::serializer::to_variant(paths));
    session_.import_session_info(settings);
    EXPECT_EQ(paths, session_.location_choices({}).recent_paths);
    EXPECT_EQ("/a", session_.location_choices({}).location);

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(std::empty(session_.location_choices({}).recent_paths));

    session_.import_session_info(settings);
    session_.stop();
    EXPECT_TRUE(std::empty(session_.location_choices({}).recent_paths));
    EXPECT_EQ(prefs_.get<std::string>(TR_KEY_download_dir), session_.location_choices({}).location);
}

TEST_F(AppSessionTest, importingStatsReadsBothRunsAndBusy)
{
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);
    session_.set_session_type(Session::Type::Local);

    auto updates = Emissions{ session_.stats_updated };

    auto args = tr_variant::Map{ 3U };
    args.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    args.insert_or_assign(TR_KEY_cumulative_stats, make_stats_map(9000U, 3000U, 7U));
    args.insert_or_assign(TR_KEY_busy, true);
    session_.import_session_stats(args);

    EXPECT_EQ(1U, std::size(updates));
    EXPECT_EQ(300U, session_.stats().uploadedBytes);
    EXPECT_EQ(100U, session_.stats().downloadedBytes);
    EXPECT_EQ(1U, session_.stats().sessionCount);
    EXPECT_EQ(3.0, session_.stats().ratio.to_double());
    EXPECT_EQ(9000U, session_.cumulative_stats().uploadedBytes);
    EXPECT_EQ(7U, session_.cumulative_stats().sessionCount);
    EXPECT_EQ(3.0, session_.cumulative_stats().ratio.to_double());
    EXPECT_TRUE(session_.should_inhibit_sleep());

    // a reply without `busy` leaves it alone
    auto idle = tr_variant::Map{ 1U };
    idle.insert_or_assign(TR_KEY_current_stats, make_stats_map(301U, 100U, 1U));
    session_.import_session_stats(idle);
    EXPECT_EQ(2U, std::size(updates));
    EXPECT_EQ(301U, session_.stats().uploadedBytes);
    EXPECT_EQ(7U, session_.cumulative_stats().sessionCount);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    idle.insert_or_assign(TR_KEY_busy, false);
    session_.import_session_stats(idle);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// e.g. the statusbar after a switch to a daemon whose credentials prompt was cancelled
TEST_F(AppSessionTest, stopForgetsTheStats)
{
    auto args = tr_variant::Map{ 2U };
    args.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    args.insert_or_assign(TR_KEY_cumulative_stats, make_stats_map(9000U, 3000U, 7U));
    session_.import_session_stats(args);

    auto updates = 0;
    auto const tag = session_.stats_updated.connect_scoped([&updates] { ++updates; });
    session_.stop();

    EXPECT_EQ(1, updates);
    EXPECT_EQ(tr_session_stats{}.ratio, session_.stats().ratio);
    EXPECT_EQ(0U, session_.stats().uploadedBytes);
    EXPECT_EQ(0U, session_.stats().sessionCount);
    EXPECT_EQ(tr_session_stats{}.ratio, session_.cumulative_stats().ratio);
    EXPECT_EQ(0U, session_.cumulative_stats().uploadedBytes);
    EXPECT_EQ(0U, session_.cumulative_stats().sessionCount);
}

TEST_F(AppSessionTest, importingInfoReadsTheVersionAndType)
{
#ifdef __sun
    // tr_session_id::is_local() relies on file locking that Solaris lacks
    GTEST_SKIP();
#endif

    auto remote_version_changes = Emissions{ session_.remote_session_version_changed };
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_EQ(std::nullopt, session_.remote_session_version());

    // a session id is local while this machine holds its lock file
    auto const local_id = tr_session_id{ [] { return std::time(nullptr); } };
    auto args = tr_variant::Map{ 3U };
    args.insert_or_assign(TR_KEY_version, "4.2.0"sv);
    args.insert_or_assign(TR_KEY_session_id, local_id.sv());
    args.insert_or_assign(TR_KEY_peer_limit_global, 123);
    session_.import_session_info(args);

    EXPECT_EQ("4.2.0", session_.session_version());
    EXPECT_TRUE(session_.is_local_filesystem());
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(123U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    args.insert_or_assign(TR_KEY_session_id, "not-a-local-session"sv);
    session_.import_session_info(args);
    EXPECT_FALSE(session_.is_local_filesystem());

    // without a session id the type is unknown, and a reply without a version keeps the old one
    session_.set_session_type(Session::Type::Local);
    session_.import_session_info(tr_variant::Map{});
    EXPECT_FALSE(session_.is_local_filesystem());
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ("4.2.0", session_.session_version());

    session_.clear_session_info();
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_TRUE(std::empty(remote_version_changes));
}

// A daemon's is for its own watch folder. This client's says what happens to the files that the user opens.
TEST_F(AppSessionTest, importLeavesTheTrashSettingAlone)
{
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_trash_original_torrent_files, true);
    session_.import_session_settings(settings);
    EXPECT_FALSE(prefs_.get<bool>(TR_KEY_trash_original_torrent_files));
}

// The next session's settings replace it, so say so. It fails at once, so it can't pin its key.
TEST_F(AppSessionTest, aSessionSetWithNoSessionIsReported)
{
    auto failures = Emissions{ session_.session_set_failed };
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    ASSERT_EQ(1U, std::size(failures));
    EXPECT_EQ(RequestError::Kind::NotConnected, failures.front().kind);

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_limit_global, 50);
    session_.import_session_settings(settings);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

} // namespace
