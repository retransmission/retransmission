// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdlib> // EXIT_FAILURE
#include <thread>

#include "libtransmission-app/interop.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/startup-coordinator.h"

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

TEST(AppExitTest, exitProcessAtEndsTheProcessOnceItsDeadlineStays)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    EXPECT_EXIT(
        {
            auto const start = std::chrono::steady_clock::now();
            auto const deadline = std::make_shared<ExitDeadline>(start + 20ms);
            exit_process_at(deadline);
            *deadline = start + 200ms;
            std::this_thread::sleep_until(start + 100ms);
            fmt::print(stderr, "still here; ");
            std::this_thread::sleep_for(1min);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE),
        "still here;.*exiting anyway");

    // e.g. once the files that were moving have moved
    EXPECT_EXIT(
        {
            auto const start = std::chrono::steady_clock::now();
            auto const deadline = std::make_shared<ExitDeadline>(start + 1min);
            exit_process_at(deadline);
            std::this_thread::sleep_until(start + 100ms);
            *deadline = start;
            std::this_thread::sleep_for(10s);
            std::_Exit(EXIT_SUCCESS);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE),
        "exiting anyway");
}

TEST_F(AppSessionLifecycleTest, waitForCloseFinishesTheCloseOnce)
{
    session_.start();
    session_.stop();

    session_.wait_for_close();
    EXPECT_FALSE(session_.is_closing());

    loop_.drain(); // the thread's own report of the finished close
    EXPECT_FALSE(session_.is_closing());
}

// The config dir is free again as soon as the destructor returns.
TEST_F(AppSessionLifecycleTest, destroyingASessionFinishesItsClose)
{
    {
        auto started = Session{ sandbox_dir(), prefs_, toolkit_ };
        started.start();
        ASSERT_TRUE(started.is_embedded());
    }

    {
        auto closing = TestSession{ sandbox_dir(), prefs_, toolkit_ };
        closing.start();
        ASSERT_TRUE(closing.is_embedded());
        closing.stop();
        ASSERT_TRUE(closing.is_closing());
    }

    loop_.drain();
    session_.start();
    EXPECT_EQ(0, contentions_);
    EXPECT_TRUE(session_.is_embedded());
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateReportsTheRuleCountAndRefreshesTheInfo)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.set_body_override(R"({"jsonrpc":"2.0","id":1,"result":{"blocklist_size":42}})");

    auto changes = Emissions{ session_.blocklist_update_changed };
    session_.update_blocklist();
    EXPECT_TRUE(session_.blocklist_update_pending());
    EXPECT_EQ(1U, std::size(changes));

    EXPECT_TRUE(loop_.pump_until([this] { return session_.blocklist_info().rule_count.has_value(); }));
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(2U, std::size(changes));
    EXPECT_EQ(std::vector<int64_t>{ 42 }, updated_);
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_EQ(42, session_.blocklist_info().rule_count);
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateErrorReportsItsMessage)
{
    struct LocalTest {
        bool advertise_tr5 = false;
        std::string_view body;
        std::string_view expected;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .advertise_tr5 = true, .body = ErrorBody, .expected = "nope"sv },
        { .advertise_tr5 = false, .body = R"({"result":"Not Found","arguments":{}})"sv, .expected = "Not Found"sv },
    });

    for (auto const& test : Tests) {
        auto server = MockRpcServer{ test.advertise_tr5, /*require_auth=*/false, std::string{ test.body } };
        start_on(server);
        failed_.clear();

        session_.update_blocklist();

        EXPECT_TRUE(loop_.pump_until([this] { return !std::empty(failed_); }));
        EXPECT_EQ(std::vector<std::string>{ std::string{ test.expected } }, failed_);
        EXPECT_TRUE(std::empty(updated_));

        session_.stop();
        loop_.drain();
    }
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateWithoutARuleCountFails)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);

    session_.update_blocklist();

    EXPECT_TRUE(loop_.pump_until([this] { return !std::empty(failed_); }));
    EXPECT_TRUE(std::empty(updated_));
}

// The update was the stopped session's, so the next one may start its own.
TEST_F(AppSessionLifecycleTest, aStopEndsAPendingBlocklistUpdateUnreported)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    session_.update_blocklist();
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](auto const& body) { return body.contains("blocklist_update"); });
    }));

    auto changes = Emissions{ session_.blocklist_update_changed };
    session_.stop();
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(1U, std::size(changes));

    loop_.drain();
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_TRUE(std::empty(updated_));
    EXPECT_EQ(1U, std::size(changes));
}

// Stopping or switching sessions cancels an in-flight relocate's or stats reset's error signal.
TEST_F(AppSessionLifecycleTest, aStopIgnoresAPendingSetLocationOrStatsResetFailure)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    auto location_failures = Emissions{ session_.torrent_location_failed };
    auto reset_failures = Emissions{ session_.session_stats_reset_failed };

    session_.set_torrent_location({ 1 }, "/elsewhere", true);
    session_.reset_session_stats();
    session_.stop();

    for (auto const* const method : { "torrent_set_location", "session_stats_reset" }) {
        ASSERT_TRUE(loop_.pump_until([&server, method] {
            return std::ranges::any_of(server.request_bodies(), [method](auto const& body) { return body.contains(method); });
        })) << method;
    }
    loop_.drain();
    EXPECT_TRUE(std::empty(location_failures));
    EXPECT_TRUE(std::empty(reset_failures));
}

// Stopping or switching sessions cancels an in-flight rename's error signal.
TEST_F(AppSessionLifecycleTest, aStopIgnoresAPendingRenameFailure)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ 1 }, "old", "new");
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](std::string const& body) {
            return body.contains("torrent_rename_path");
        });
    }));

    session_.stop();
    loop_.drain();
    EXPECT_TRUE(std::empty(failures));
}

// Stopping or switching sessions drops pending `torrent_set_done` replies, whether cut short
// during `torrent_set` or during its follow-up re-fetch.
TEST_F(AppSessionLifecycleTest, aStopDropsPendingTorrentSetDone)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    // first set succeeds so its re-fetch hangs; second set hangs directly
    server.answer_only({ std::string{} });

    auto done = Emissions{ session_.torrent_set_done };
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](std::string const& body) {
            return parse_request(body).method == "torrent_get"sv;
        });
    }));
    std::ignore = session_.set_torrents({ 2 }, TR_KEY_peer_limit, 8);

    session_.stop();
    loop_.drain();
    EXPECT_TRUE(std::empty(done));
}

// Nothing listens on port 1, so the download fails without leaving this machine.
// The failure arrives once the old session closes, and is the old session's.
TEST_F(AppSessionLifecycleTest, aRestartEndsAPendingEmbeddedBlocklistUpdateUnreported)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_blocklist_url, "http://127.0.0.1:1/blocklist"sv);
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);

    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.update_blocklist();
    session_.restart();
    EXPECT_FALSE(session_.blocklist_update_pending());

    ASSERT_TRUE(pump_until_closed());
    loop_.drain();
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_TRUE(std::empty(updated_));
}

// libtransmission never saves an embedded session's settings, so switching to another session must.
TEST_F(AppSessionLifecycleTest, stoppingAnEmbeddedSessionSavesItsSettings)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_peer_limit_global, int64_t{ 77 });
    auto applied = false;
    session_.send(TR_KEY_session_set, std::move(params), [&applied](RpcResponse const& response) {
        EXPECT_TRUE(response.success());
        applied = true;
    });
    ASSERT_TRUE(loop_.pump_until([&applied] { return applied; }));
    prefs_.set(TR_KEY_show_toolbar, false);

    session_.stop();
    auto const saved = saved_settings();
    EXPECT_EQ(77, saved.value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_EQ(std::optional{ false }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_TRUE(pump_until_closed());
}

// The session may not have applied the newest change yet when the user quits.
TEST_F(AppSessionLifecycleTest, stoppingAnEmbeddedSessionSavesAChangeStillOnItsWay)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.embedded_session()->run_in_session_thread([] { std::this_thread::sleep_for(200ms); });
    prefs_.set(TR_KEY_peer_limit_global, 77);

    session_.stop();
    EXPECT_EQ(77, saved_settings().value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_TRUE(pump_until_closed());
}

// A daemon saves its own settings, so the file keeps the local ones for the next embedded session.
TEST_F(AppSessionLifecycleTest, shuttingDownOnADaemonSavesOnlyTheAppPrefs)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto remote = tr_variant::Map{ 1U };
    remote.try_emplace(TR_KEY_download_dir, "/the/daemons/downloads"sv);
    session_.import_session_settings(remote);
    ASSERT_EQ("/the/daemons/downloads", prefs_.get<std::string>(TR_KEY_download_dir));
    prefs_.set(TR_KEY_show_toolbar, false);
    auto const n_requests = std::size(server.request_bodies());

    session_.shut_down();
    loop_.drain();

    EXPECT_EQ(1, session_.exit_timers_);
    auto const saved = saved_settings();
    EXPECT_EQ(sandbox_dir(), saved.value_if<std::string_view>(TR_KEY_download_dir));
    EXPECT_EQ(std::optional{ false }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_EQ(n_requests, std::size(server.request_bodies()));

    // A later `stop()` does nothing once `shut_down()` has already saved and stopped the session.
    prefs_.set(TR_KEY_show_toolbar, true);
    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(std::optional{ false }, saved_settings().value_if<bool>(TR_KEY_show_toolbar));
}

// The user has quit, so in-flight requests don't fail and new work after `shut_down()` is ignored.
TEST_F(AppSessionLifecycleTest, nothingFailsAfterAShutDown)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    auto failures = 0;
    auto prompts = 0;
    auto const rename_tag = session_.torrent_rename_failed.connect_scoped(
        [&failures](Session::RenameError const& /*error*/) { ++failures; });
    auto const location_tag = session_.torrent_location_failed.connect_scoped(
        [&failures](Session::LocationError const& /*error*/) { ++failures; });
    auto const add_tag = session_.torrent_add_report.connect_scoped(
        [&failures](Session::AddReport const& /*report*/) { ++failures; });
    auto const prompt_tag = session_.torrent_add_prompt.connect_scoped(
        [&prompts](AddData const& /*add*/, AddOptions const& /*options*/) { ++prompts; });
    session_.add_torrent(AddData{ MagnetLink });
    session_.update_blocklist();
    session_.rename_torrent_path({ 1 }, "old", "new");
    session_.set_torrent_location({ 1 }, "/new/location", true);
    session_.test_port();
    prefs_.set(TR_KEY_peer_limit_global, int64_t{ 88 });
    session_.send(TR_KEY_session_stats, {}, [&failures](RpcResponse const& /*response*/) { ++failures; });

    session_.shut_down();
    loop_.drain();

    EXPECT_FALSE(session_.port_test_pending());
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(std::empty(failed_));

    // Work issued after `shut_down()` is ignored rather than stranding state or reporting errors.
    auto bad_file = AddData{};
    bad_file.type = AddData::Type::File;
    bad_file.source = "/bad.torrent";
    bad_file.metainfo = "not bencode";
    EXPECT_FALSE(session_.request_add(bad_file, Session::AddPrompt::Always));
    EXPECT_FALSE(session_.request_add_key("/no/such/file.torrent"sv));
    auto const wanted = std::make_shared<int>(0);
    session_.resolve_add(bad_file, wanted, [&failures](std::optional<AddData> const& /*resolved*/) { ++failures; });
    session_.add_torrent(AddData{ "http://127.0.0.1:1/a.torrent" });
    session_.test_port();
    session_.update_blocklist();
    prefs_.set(TR_KEY_peer_limit_global, int64_t{ 99 });
    session_.send(TR_KEY_session_stats, {}, [&failures](RpcResponse const& /*response*/) { ++failures; });
    EXPECT_EQ(Session::Tag{}, session_.set_torrents({ 1 }, {}));
    session_.restart();
    loop_.drain();

    EXPECT_FALSE(session_.is_started());
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_FALSE(session_.port_test_pending());
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    EXPECT_EQ(0, prompts);
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(std::empty(failed_));
}

// A client ends its process on `shut_down_finished`, so it fires once whatever the source,
// and only when nothing is left to wait for.
TEST_F(AppSessionLifecycleTest, aShutDownFinishesAfterTheEmbeddedSessionsClose)
{
    auto finishes = 0;
    auto closing_at_finish = true;
    auto const tag = session_.shut_down_finished.connect_scoped([this, &finishes, &closing_at_finish] {
        ++finishes;
        closing_at_finish = session_.is_closing();
    });
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.shut_down();
    EXPECT_FALSE(session_.has_shut_down());
    ASSERT_TRUE(loop_.pump_until([&finishes] { return finishes != 0; }));
    EXPECT_FALSE(closing_at_finish);
    EXPECT_TRUE(session_.has_shut_down());
    loop_.drain();
    EXPECT_EQ(1, finishes);
}

TEST_F(AppSessionLifecycleTest, aShutDownFinishesOnTheNextTurnWithNoCloseToWaitFor)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    auto finishes = 0;
    auto const tag = session_.shut_down_finished.connect_scoped([&finishes] { ++finishes; });

    session_.shut_down();
    EXPECT_EQ(0, finishes); // not while the client is still in its call
    EXPECT_FALSE(session_.has_shut_down());
    EXPECT_FALSE(session_.is_closing());
    loop_.drain();
    EXPECT_EQ(1, finishes);
    EXPECT_TRUE(session_.has_shut_down());
}

// A process that can't get back to its event loop finishes its exit by waiting.
TEST_F(AppSessionLifecycleTest, waitForCloseFinishesAShutDown)
{
    auto finishes = 0;
    auto const tag = session_.shut_down_finished.connect_scoped([&finishes] { ++finishes; });
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.shut_down();
    session_.wait_for_close();
    EXPECT_EQ(1, finishes);
    EXPECT_TRUE(session_.has_shut_down());

    loop_.drain(); // the thread's own report of the finished close
    EXPECT_EQ(1, finishes);
}

TEST_F(AppSessionLifecycleTest, aSecondShutDownDoesNothing)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto screens_left = 0;
    session_.shut_down([&screens_left] { ++screens_left; });
    session_.shut_down([&screens_left] { ++screens_left; });
    EXPECT_EQ(1, session_.exit_timers_);
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(1, screens_left);
    EXPECT_TRUE(pump_until_closed());
}

// A quit gives a pending edit the same last chance as a switch: after the windows hide,
// while a pref set still reaches the session.
TEST_F(AppSessionLifecycleTest, shuttingDownFiresStoppingOnceTheScreenIsLeft)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto left_screen = false;
    auto stoppings = 0;
    auto after_leaving_screen = false;
    auto sets_in_flight = size_t{};
    auto const tag = session_.stopping.connect_scoped([this, &left_screen, &stoppings, &after_leaving_screen, &sets_in_flight] {
        ++stoppings;
        after_leaving_screen = left_screen;
        prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
        sets_in_flight = session_.pending_session_sets(TR_KEY_peer_limit_global);
    });
    session_.shut_down([&left_screen] { left_screen = true; });
    session_.stop(); // does nothing after shut_down()

    EXPECT_EQ(1, stoppings);
    EXPECT_TRUE(after_leaving_screen);
    EXPECT_EQ(1U, sets_in_flight);
    EXPECT_TRUE(pump_until_closed());
}

namespace
{

struct TransportLog {
    tr::interop::Instance* published = nullptr;
    bool withdrawn = false; // the coordinator let go of the transport, as `withdraw()` does
};

class LoggingTransport final : public tr::interop::Transport
{
public:
    explicit LoggingTransport(TransportLog& log) noexcept
        : log_{ log }
    {
    }

    LoggingTransport(LoggingTransport&&) = delete;
    LoggingTransport(LoggingTransport const&) = delete;
    LoggingTransport& operator=(LoggingTransport&&) = delete;
    LoggingTransport& operator=(LoggingTransport const&) = delete;

    ~LoggingTransport() override
    {
        log_.withdrawn = true;
    }

    void publish(tr::interop::Instance& self) noexcept override
    {
        log_.published = &self;
    }

    [[nodiscard]] std::unique_ptr<tr::interop::Instance> find_other_instance() noexcept override
    {
        return {};
    }

private:
    TransportLog& log_;
};

[[nodiscard]] std::unique_ptr<tr::interop::StartupCoordinator> make_coordinator(std::string config_dir, TransportLog& log)
{
    return std::make_unique<tr::interop::StartupCoordinator>(std::move(config_dir), std::make_unique<LoggingTransport>(log));
}

} // namespace

// Another product's launch may compare the answer, as text, with its own canonical dir.
TEST_F(AppSessionLifecycleTest, publishesItsCanonicalConfigDir)
{
    auto log = TransportLog{};
    auto prefs = Prefs{ sandbox_dir() };
    auto session = TestSession{ fmt::format("{:s}/./", sandbox_dir()), prefs, toolkit_ };

    session.publish(make_coordinator(sandbox_dir(), log), [](std::string_view /*activation_token*/) {});
    ASSERT_NE(nullptr, log.published);
    EXPECT_EQ(tr::interop::canonical_config_dir(sandbox_dir()), log.published->config_dir());
}

// A launch that arrives while the client leaves the screen waits for this process to exit,
// and a dialog that commits its edits as it hides gets them into the save.
TEST_F(AppSessionLifecycleTest, shutDownWithdrawsThenLeavesTheScreenThenSaves)
{
    auto log = TransportLog{};
    auto prefs = Prefs{ sandbox_dir() };
    auto session = TestSession{ sandbox_dir(), prefs, toolkit_ };
    auto stops = 0;
    auto const stop_tag = session.stopped.connect_scoped([&stops] { ++stops; });

    session.start();
    session.publish(make_coordinator(sandbox_dir(), log), [](std::string_view /*activation_token*/) {});
    ASSERT_FALSE(log.withdrawn);

    auto const old_toolbar = prefs.get<bool>(TR_KEY_show_toolbar);
    auto const new_peer_limit = prefs.get<int64_t>(TR_KEY_peer_limit_global) + 1;
    auto left_screen = false;
    session.shut_down([&] {
        left_screen = true;
        EXPECT_TRUE(log.withdrawn);
        EXPECT_TRUE(session.is_shutting_down());
        EXPECT_EQ(0, stops);
        prefs.set(TR_KEY_show_toolbar, !old_toolbar); // an app pref committed as a dialog hides
        prefs.set(TR_KEY_peer_limit_global, new_peer_limit); // a core session pref committed as a dialog hides
    });

    EXPECT_TRUE(left_screen);
    EXPECT_EQ(1, stops);
    auto const saved = saved_settings();
    EXPECT_EQ(std::optional{ !old_toolbar }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_EQ(std::optional{ new_peer_limit }, saved.value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_TRUE(loop_.pump_until([&session] { return !session.is_closing(); }));
}

// The next session never shows the previous one's values, and numbers its torrents from 1 too.
TEST_F(AppSessionLifecycleTest, stopForgetsTheSessionsInfoAndTorrents)
{
    auto server = replying(R"({"blocklist_date":1700000000,"blocklist_size":42,"version":"9.9.9"})");
    start_on(server);

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(session_.session_version()); }));
    EXPECT_EQ(42, session_.blocklist_info().rule_count);
    EXPECT_EQ(Session::BlocklistInfo::Updated::At, session_.blocklist_info().updated);
    EXPECT_EQ("9.9.9"sv, session_.session_version());

    auto row = make_row(1, kv(TR_KEY_name, "kept"sv));
    session_.torrents().update(make_args(make_list(std::move(row))), TorrentList::Coverage::Partial);
    ASSERT_EQ(1U, session_.torrents().size());

    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(Session::BlocklistInfo{}, session_.blocklist_info());
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_EQ(0U, session_.torrents().size());
}

} // namespace
