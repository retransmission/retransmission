// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/session-source.h"

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

// --- changing the source

TEST_F(AppSessionLifecycleTest, changeSourceRefusesAProblemAndChangesNothing)
{
    session_.start();
    auto source = SessionSource::from_prefs(prefs_);
    source.remote = true;
    source.host = {};

    EXPECT_FALSE(session_.change_source(source));
    EXPECT_FALSE(prefs_.get<bool>(TR_KEY_remote_session_enabled));
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_EQ(0, stops_);
}

TEST_F(AppSessionLifecycleTest, changeSourceRestartsOnlyForAnotherSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const url = session_.remote_url();

    // the password isn't used without authentication
    auto source = SessionSource::from_prefs(prefs_);
    source.password = "unused";
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, source_changes_);
    EXPECT_EQ("unused"sv, prefs_.get<std::string>(TR_KEY_remote_session_password));

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(2, source_changes_);
    EXPECT_TRUE(session_.is_embedded());

    source.remote = true;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(2, stops_);
    EXPECT_EQ(3, source_changes_);
    EXPECT_EQ(url, session_.remote_url());
    EXPECT_TRUE(pump_until_closed());
}

// e.g. after `credentials_rejected`: applying the same source starts it again
TEST_F(AppSessionLifecycleTest, changeSourceStartsAStoppedSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    session_.stop();

    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(2, source_changes_);
    EXPECT_FALSE(std::empty(session_.remote_url()));
}

// e.g. a daemon on the same config dir: the session in use keeps running, and the dialog says why
TEST_F(AppSessionLifecycleTest, changeSourceRefusesALocalSessionWhileAnotherProcessHoldsTheConfigDir)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const url = session_.remote_url();
    auto holder = hold_config_dir();

    auto source = SessionSource::from_prefs(prefs_);
    source.remote = false;
    EXPECT_FALSE(session_.change_source(source));
    EXPECT_TRUE(prefs_.get<bool>(TR_KEY_remote_session_enabled));
    EXPECT_EQ(url, session_.remote_url());
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_config_dir_contended()) << "the session in use needs no dir";

    // a remote source needs no config dir
    source.remote = true;
    source.port = server.port() + 1;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(1, stops_);

    holder.reset();

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_TRUE(session_.is_embedded());
}

// e.g. a daemon started on the dir while this client ran a remote session: its settings.json is the daemon's
TEST_F(AppSessionLifecycleTest, aRefusedSwitchLeavesTheHeldConfigDirsSettingsAlone)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    auto source = SessionSource::from_prefs(prefs_);
    source.remote = false;
    ASSERT_FALSE(session_.change_source(source));
    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// e.g. a first launch's connection dialog: nothing starts
TEST_F(AppSessionLifecycleTest, changeSourceRefusesALocalSessionWithNoSessionRunning)
{
    auto const holder = hold_config_dir();

    EXPECT_FALSE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_started());
    EXPECT_EQ(0, source_changes_);
    EXPECT_EQ(0, stops_);
}

// This process's own closing session holds the dir until its close ends; the start waits for it.
TEST_F(AppSessionLifecycleTest, changeSourceTakesALocalSessionWhileItsOwnCloses)
{
    session_.start();
    auto source = SessionSource::from_prefs(prefs_);
    source.remote = true;
    source.host = "example.com";
    ASSERT_TRUE(session_.change_source(source));

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_TRUE(pump_until_closed());
    EXPECT_TRUE(loop_.pump_until([this] { return session_.is_embedded(); }));
    EXPECT_EQ(0, contentions_);
}

// e.g. a first launch's connection dialog, with an add prompt that follows `stopped` already open
TEST_F(AppSessionLifecycleTest, changeSourceDoesNotStopASessionThatNeverStarted)
{
    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
}

TEST_F(AppSessionLifecycleTest, aRemoteStartReadsTheSourceNormalized)
{
    set_remote_prefs(" example.com "sv, 9091);
    prefs_.set(TR_KEY_remote_session_url_base_path, "custom"s);
    session_.start();

    EXPECT_EQ("http://example.com:9091/custom/rpc"sv, session_.remote_url());
}

TEST_F(AppSessionLifecycleTest, rejectedCredentialsStopTheSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/true };
    auto rejections = 0;
    auto const tag = session_.credentials_rejected.connect_scoped([this, &rejections] {
        EXPECT_TRUE(std::empty(session_.remote_url())); // stopped first
        ++rejections;
    });
    start_on(server);

    session_.refresh_session_stats();

    EXPECT_TRUE(loop_.pump_until([&rejections] { return rejections > 0; }));
    EXPECT_EQ(1, rejections);
    EXPECT_EQ(1, stops_);
    loop_.drain();
    EXPECT_EQ(1, rejections);
}

TEST_F(AppSessionLifecycleTest, aLaunchStartsTheSessionThatPrefsName)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    set_remote_prefs("127.0.0.1"sv, server.port());

    EXPECT_TRUE(session_.launch());
    EXPECT_TRUE(session_.is_started());
    EXPECT_EQ(1, source_changes_);
}

// with no settings.json, the user picks a session before any starts
TEST_F(AppSessionLifecycleTest, aFirstLaunchStartsNothing)
{
    ASSERT_TRUE(tr_sys_path_remove(tr_sessionGetSettingsFilename(sandbox_dir())));

    EXPECT_FALSE(session_.launch());
    EXPECT_FALSE(session_.is_started());
    EXPECT_EQ(0, source_changes_);

    // the connection dialog's choice starts it
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    set_remote_prefs("127.0.0.1"sv, server.port());
    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_TRUE(session_.is_started());
    EXPECT_EQ(0, stops_);
}

} // namespace
