// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <thread>

#include "libtransmission-app/rpc-client.h"

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

TEST_F(AppSessionLifecycleTest, startsAnEmbeddedSessionWhenPrefsNameNoRemote)
{
    session_.start();

    EXPECT_TRUE(session_.is_embedded());
    EXPECT_TRUE(std::empty(session_.remote_url()));
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
}

TEST_F(AppSessionLifecycleTest, appliesRpcServerPrefsWithTheCApi)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const new_port = 54321;
    ASSERT_NE(new_port, tr_sessionGetRPCPort(core));
    prefs_.set(TR_KEY_rpc_port, new_port);
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetRPCPort(core) == new_port; }));

    prefs_.set(TR_KEY_rpc_username, "alice"s);
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetRPCUsername(core) == "alice"; }));
}

TEST_F(AppSessionLifecycleTest, importingSettingsDoesNotEchoBackToTheSession)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const session_limit = uint16_t{ 99 };
    tr_sessionSetPeerLimit(core, session_limit);
    ASSERT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerLimit(core) == session_limit; }));

    // an imported value lands in prefs but must not be pushed to the session
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_limit_global, 250);
    session_.import_session_settings(settings);
    EXPECT_EQ(250U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    // give any stray session_set echo a chance to land before checking
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(session_limit, tr_sessionGetPeerLimit(core));

    // ...and syncing works again once the import is done
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerLimit(core) == 111U; }));
}

// With a random port on start, the session's settings map still holds the configured port;
// the bound one is only available from the session itself. The map's port must not
// land in Prefs on the way, or every import would announce two port changes.
TEST_F(AppSessionLifecycleTest, importingSettingsReadsTheBoundPeerPortWhenEmbedded)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const bound_port = uint16_t{ 51999 };
    tr_sessionSetPeerPort(core, bound_port);
    ASSERT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerPort(core) == bound_port; }));

    auto port_changes = 0;
    auto const tag = prefs_.observe_changes([&port_changes](tr_quark const key) {
        if (key == TR_KEY_peer_port) {
            ++port_changes;
        }
    });

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_port, 12345);
    session_.import_session_settings(settings);
    EXPECT_EQ(bound_port, prefs_.get<uint16_t>(TR_KEY_peer_port));
    EXPECT_EQ(1, port_changes);
}

// The session id can't make an embedded session look like a daemon.
TEST_F(AppSessionLifecycleTest, importingInfoKeepsAnEmbeddedSessionEmbedded)
{
    session_.start();

    auto args = tr_variant::Map{ 1U };
    args.insert_or_assign(TR_KEY_session_id, "not-a-local-session"sv);
    session_.import_session_info(args);
    EXPECT_TRUE(session_.is_embedded());

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(session_.is_embedded());
}

// e.g. one added through the web client, which this client learns of only from the list
TEST_F(AppSessionLifecycleTest, theFirstTorrentInAnEmptyEmbeddedSessionIsReportedAsAdded)
{
    session_.start();
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().is_loaded(); }));
    ASSERT_TRUE(session_.torrents().empty());

    auto added = std::vector<tr_torrent_id_t>{};
    auto const tag = session_.torrents().changed.connect_scoped([&added](TorrentList::Changes const& changes) {
        added.insert(std::end(added), std::begin(changes.added), std::end(changes.added));
    });
    auto builder = tr_torrent_builder{ session_.embedded_session() };
    ASSERT_TRUE(builder.set_metainfo_from_file(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, Arch)));
    builder.set_paused(true);
    auto const* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    // not just the active ones, which leave out a torrent added in the second that the session loaded
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents().empty(); }));
    EXPECT_EQ(std::vector{ tr_torrentId(tor) }, added);
}

// An add prompt can open before the first `session_get` reply.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartReadsTheRecentDownloadPaths)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_recent_download_paths, tr::serializer::to_variant(paths));
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);

    session_.start();
    EXPECT_EQ(paths, session_.recent_download_paths());
}

TEST_F(AppSessionLifecycleTest, anEmbeddedSessionLoadsItsTorrents)
{
    session_.start();
    ASSERT_TRUE(add_over_rpc(Debian, true));

    session_.restart();
    ASSERT_TRUE(pump_until_closed());
    ASSERT_TRUE(session_.is_embedded());

    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    EXPECT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
}

TEST_F(AppSessionLifecycleTest, startsARemoteSessionAtTheUrlInPrefs)
{
    struct LocalTest {
        std::string_view host;
        bool https = false;
        std::string_view base_path;
        std::string_view expected;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .host = "example.com"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://example.com:9091/transmission/rpc"sv },
        { .host = "example.com"sv,
          .https = true,
          .base_path = "/custom/"sv,
          .expected = "https://example.com:9091/custom/rpc"sv },
        { .host = "::1"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://[::1]:9091/transmission/rpc"sv },
        { .host = "[::1]"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://[::1]:9091/transmission/rpc"sv },
    });

    prefs_.set(TR_KEY_remote_session_username, "alice"s);
    prefs_.set(TR_KEY_remote_session_requires_authentication, true);

    for (auto const& test : Tests) {
        set_remote_prefs(test.host, 9091);
        prefs_.set(TR_KEY_remote_session_https, test.https);
        prefs_.set(TR_KEY_remote_session_url_base_path, std::string{ test.base_path });

        auto const changes = source_changes_;
        session_.start();
        EXPECT_EQ(test.expected, session_.remote_url());
        EXPECT_FALSE(session_.is_embedded());
        EXPECT_EQ(changes + 1, source_changes_);

        session_.stop();
        EXPECT_TRUE(std::empty(session_.remote_url()));
    }
}

TEST_F(AppSessionLifecycleTest, sendsCredentialsOnlyWhenPrefsRequireThem)
{
    for (auto const requires_auth : { false, true }) {
        auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/requires_auth };
        set_remote_prefs("127.0.0.1"sv, server.port());
        prefs_.set(TR_KEY_remote_session_requires_authentication, requires_auth);
        prefs_.set(TR_KEY_remote_session_username, "alice"s);
        prefs_.set(TR_KEY_remote_session_password, "secret"s);

        session_.start();
        EXPECT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
        EXPECT_EQ(requires_auth, server.saw_authorization());

        session_.stop();
        loop_.drain();
    }
}

TEST_F(AppSessionLifecycleTest, webClientUrlFollowsTheSource)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_rpc_port, int64_t{ 12345 });
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    session_.start();
    EXPECT_EQ("http://localhost:12345"sv, session_.web_client_url());
    session_.stop();
    ASSERT_TRUE(pump_until_closed());

    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    EXPECT_EQ("http://example.com:9091/transmission/web/"sv, session_.web_client_url());

    prefs_.set(TR_KEY_remote_session_requires_authentication, true);
    prefs_.set(TR_KEY_remote_session_username, "a b"s);
    prefs_.set(TR_KEY_remote_session_password, "p@ss"s);
    EXPECT_EQ("http://a%20b:p%40ss@example.com:9091/transmission/web/"sv, session_.web_client_url());
}

// An embedded session serves its web client from its own RPC server; a remote one from its url.
TEST_F(AppSessionLifecycleTest, canOpenTheWebClientWhereOneIsServed)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_rpc_enabled, false);
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    auto changes = 0;
    auto const tag = session_.web_client_changed.connect_scoped([&changes] { ++changes; });

    session_.start();
    EXPECT_FALSE(session_.can_open_web_client());
    EXPECT_LT(0, std::exchange(changes, 0));
    prefs_.set(TR_KEY_rpc_enabled, true);
    EXPECT_TRUE(session_.can_open_web_client());
    EXPECT_LT(0, std::exchange(changes, 0));
    session_.stop();
    ASSERT_TRUE(pump_until_closed());
    EXPECT_LT(0, std::exchange(changes, 0));

    // the pref is the embedded session's, so it says nothing about a remote one
    prefs_.set(TR_KEY_rpc_enabled, false);
    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    EXPECT_TRUE(session_.can_open_web_client());
    session_.stop();
    EXPECT_FALSE(session_.can_open_web_client());
}

TEST_F(AppSessionLifecycleTest, aContendedConfigDirStartsNothing)
{
    auto holder = hold_config_dir();

    session_.start();
    EXPECT_EQ(1, contentions_);
    EXPECT_TRUE(session_.is_config_dir_contended());
    EXPECT_EQ(0, source_changes_);
    EXPECT_FALSE(session_.is_embedded());

    holder.reset();

    session_.start();
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_config_dir_contended());
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
}

// The settings.json in a contended config dir belongs to the process that holds the dir.
TEST_F(AppSessionLifecycleTest, aShutDownLeavesAContendedConfigDirsSettingsAlone)
{
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    session_.start();
    ASSERT_TRUE(session_.is_config_dir_contended());
    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// e.g. the connection dialog's advice after a launch found the dir held: connect to that daemon
TEST_F(AppSessionLifecycleTest, aStartElsewhereStillLeavesAContendedConfigDirsSettingsAlone)
{
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    session_.start();
    ASSERT_TRUE(session_.is_config_dir_contended());
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    EXPECT_FALSE(session_.is_config_dir_contended()) << "the last start found no dir held";
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// A random peer port is the commonest such setting: the file can't know it.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartReadsBackTheSettingsItChanged)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_peer_port_random_on_start, true);
    settings.insert_or_assign(TR_KEY_peer_port_random_low, int64_t{ 50001 });
    settings.insert_or_assign(TR_KEY_peer_port_random_high, int64_t{ 50999 });
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    auto port_at_source_change = 0;
    auto const tag = session_.source_changed.connect_scoped(
        [this, &port_at_source_change] { port_at_source_change = prefs_.get<int>(TR_KEY_peer_port); });

    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto const port = tr_sessionGetPeerPort(session_.embedded_session());
    EXPECT_LE(50001, port);
    EXPECT_GE(50999, port);
    EXPECT_EQ(port, port_at_source_change);
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_port)); // read back, not sent back
}

// The incomplete dir only when it is in use.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartCreatesItsDownloadDirs)
{
    auto const download_dir = fmt::format("{:s}/new/downloads", sandbox_dir());
    auto const incomplete_dir = fmt::format("{:s}/new/incomplete", sandbox_dir());
    auto const unused_dir = fmt::format("{:s}/unused/incomplete", sandbox_dir());
    auto const save_with_incomplete_dir = [&](std::string_view const dir, bool const enabled) {
        auto settings = offline_settings(download_dir);
        settings.insert_or_assign(TR_KEY_incomplete_dir, dir);
        settings.insert_or_assign(TR_KEY_incomplete_dir_enabled, enabled);
        tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    };

    save_with_incomplete_dir(unused_dir, false);
    session_.start();
    ASSERT_TRUE(session_.is_embedded());
    EXPECT_TRUE(tr_sys_path_exists(download_dir));
    EXPECT_FALSE(tr_sys_path_exists(unused_dir));

    session_.stop();
    save_with_incomplete_dir(incomplete_dir, true);
    session_.start();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.is_embedded(); }));
    EXPECT_TRUE(tr_sys_path_exists(incomplete_dir));
}

// A daemon's `session_close` ends the daemon; an embedded session leaves that to its client.
TEST_F(AppSessionLifecycleTest, aSessionCloseFromAnotherClientFiresCloseRequested)
{
    auto requests = Emissions{ session_.close_requested };

    session_.start();
    auto* const session = session_.embedded_session();
    ASSERT_NE(nullptr, session);

    auto other = RpcClient{ loop_.marshaler() };
    other.start(session);
    ASSERT_TRUE(exec_and_wait(other, loop_, TR_KEY_session_close).success());
    EXPECT_TRUE(loop_.pump_until([&requests] { return std::size(requests) == 1U; }));
    EXPECT_TRUE(session_.is_embedded());
    other.stop();
}

// The close happens on another thread, so stop() returns while it's under way.
TEST_F(AppSessionLifecycleTest, stopForgetsTheSessionNowAndClosesItLater)
{
    session_.start();
    session_.stop();

    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(1, stops_);
    EXPECT_TRUE(session_.is_closing());

    EXPECT_TRUE(pump_until_closed());
}

TEST_F(AppSessionLifecycleTest, stoppingWithoutAnEmbeddedSessionHasNothingToClose)
{
    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_FALSE(session_.is_closing());

    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    session_.stop();
    EXPECT_EQ(2, stops_);
    EXPECT_FALSE(session_.is_closing());

    loop_.drain();
    EXPECT_FALSE(session_.is_closing());
}

// The closing session holds the config dir, so a start must wait or it would find the dir contended.
TEST_F(AppSessionLifecycleTest, aStartDuringACloseWaitsForIt)
{
    session_.start();
    session_.restart();
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(1, source_changes_);

    EXPECT_TRUE(loop_.pump_until([this] { return source_changes_ == 2; }));
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_FALSE(session_.is_closing());
    EXPECT_EQ(0, contentions_);
}

// The start that replaces the pending one has no session to stop.
TEST_F(AppSessionLifecycleTest, aRestartDuringACloseStopsOnce)
{
    session_.start();
    session_.restart();
    session_.restart();
    EXPECT_EQ(1, stops_);

    EXPECT_TRUE(loop_.pump_until([this] { return source_changes_ == 2; }));
    loop_.drain();
    EXPECT_EQ(2, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_EQ(1, stops_);
}

// A remote session doesn't need the config dir that the closing session holds.
TEST_F(AppSessionLifecycleTest, aRemoteStartDuringACloseDoesNotWait)
{
    session_.start();
    set_remote_prefs("example.com"sv, 9091);
    session_.restart();

    EXPECT_TRUE(session_.is_closing());
    EXPECT_EQ(2, source_changes_);
    EXPECT_FALSE(std::empty(session_.remote_url()));

    EXPECT_TRUE(pump_until_closed());
    EXPECT_EQ(2, source_changes_);
}

TEST_F(AppSessionLifecycleTest, aStopCancelsAStartWaitingOnAClose)
{
    session_.start();
    session_.restart();
    session_.stop();

    EXPECT_TRUE(pump_until_closed());
    loop_.drain();
    EXPECT_EQ(1, source_changes_);
    EXPECT_FALSE(session_.is_embedded());
}

} // namespace
