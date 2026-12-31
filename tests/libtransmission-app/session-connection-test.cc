// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>

#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session-source.h"

#include "session-test-fixtures.h"

namespace
{

using namespace std::literals;
using namespace tr::app;
using namespace app_session_test;

TEST_F(AppSessionLifecycleTest, aPortTestReportsEachProtocol)
{
    using Status = Session::PortStatus;

    auto server = replying(R"({"port_is_open":true})");
    start_on(server);
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));

    auto changes = Emissions{ session_.port_test_changed };
    session_.test_port();
    EXPECT_EQ(1U, std::size(changes));
    EXPECT_EQ(Status::Checking, session_.port_status(TR_AF_INET));
    EXPECT_EQ(Status::Checking, session_.port_status(TR_AF_INET6));
    EXPECT_TRUE(session_.port_test_pending());

    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(3U, std::size(changes));
    EXPECT_EQ(Status::Open, session_.port_status(TR_AF_INET));
    EXPECT_EQ(Status::Open, session_.port_status(TR_AF_INET6));

    // the two agree, so a UI shows one status
    auto const summary = session_.port_status_summary();
    EXPECT_EQ(Status::Open, summary.ipv4);
    EXPECT_FALSE(summary.ipv6.has_value());
}

TEST_F(AppSessionLifecycleTest, aClosedPortAndAnErrorEachHaveAStatus)
{
    using Status = Session::PortStatus;

    for (
        auto const& [body, expected] :
        { std::pair{ R"({"jsonrpc":"2.0","id":1,"result":{"port_is_open":false}})"sv, Status::Closed },
          std::pair{ ErrorBody, Status::Error } }) {
        auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ body } };
        start_on(server);
        session_.test_port();
        EXPECT_TRUE(pump_until_port_tested());
        EXPECT_EQ(expected, session_.port_status(TR_AF_INET));
        session_.stop();
        loop_.drain();
    }
}

// e.g. Test Port in an open Prefs dialog after a cancelled credentials prompt
TEST_F(AppSessionLifecycleTest, aStartForgetsAPortTestFromWhileStopped)
{
    using Status = Session::PortStatus;

    session_.test_port();
    ASSERT_TRUE(pump_until_port_tested());
    ASSERT_EQ(Status::Error, session_.port_status(TR_AF_INET));

    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET6));
}

TEST_F(AppSessionLifecycleTest, aPortTestWhileOneIsPendingSendsNothing)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the CSRF handshake, so a request reaches the server once

    session_.test_port();
    session_.test_port();

    EXPECT_TRUE(pump_until_port_tested());
    loop_.drain();

    auto const bodies = server.request_bodies();
    auto const is_port_test = [](std::string const& body) {
        return body.contains(R"("port_test")");
    };
    EXPECT_EQ(2, std::ranges::count_if(bodies, is_port_test));
}

// An answer that arrives after the change is about the old port.
TEST_F(AppSessionLifecycleTest, aPeerPortChangeForgetsTheStatus)
{
    using Status = Session::PortStatus;

    auto server = replying(R"({"port_is_open":true})");
    start_on(server);

    session_.test_port();
    prefs_.set(TR_KEY_peer_port, 12345);
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));
    EXPECT_TRUE(session_.port_test_pending());

    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));

    session_.test_port();
    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(Status::Open, session_.port_status(TR_AF_INET));

    prefs_.set(TR_KEY_peer_port, 12346);
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));
}

TEST_F(AppSessionLifecycleTest, forgettingThePortStatusLeavesAPendingTestPending)
{
    using Status = Session::PortStatus;

    auto server = replying(R"({"port_is_open":true})");
    start_on(server);

    session_.test_port();
    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(Status::Open, session_.port_status(TR_AF_INET));

    auto changes = Emissions{ session_.port_test_changed };
    session_.forget_port_status();
    EXPECT_EQ(1U, std::size(changes));
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));

    session_.test_port();
    session_.forget_port_status();
    EXPECT_TRUE(session_.port_test_pending());
    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(Status::Unknown, session_.port_status(TR_AF_INET));
}

TEST_F(AppSessionLifecycleTest, aStopEndsAPendingPortTest)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);

    session_.test_port();
    session_.stop();

    EXPECT_EQ(Session::PortStatus::Unknown, session_.port_status(TR_AF_INET));
    EXPECT_TRUE(pump_until_port_tested());
    EXPECT_EQ(Session::PortStatus::Unknown, session_.port_status(TR_AF_INET));
}

// --- the connection to a daemon

TEST_F(AppSessionLifecycleTest, daemonEndpointNamesTheDaemon)
{
    EXPECT_EQ(std::nullopt, session_.daemon_endpoint());

    session_.start();
    EXPECT_EQ(std::nullopt, session_.daemon_endpoint());
    session_.stop();
    ASSERT_TRUE(pump_until_closed());

    static auto constexpr Hosts = std::array{
        std::pair{ "example.com"sv, "example.com"sv },
        std::pair{ "::1"sv, "[::1]"sv },
        std::pair{ "bücher.example"sv, "bücher.example"sv }, // an internationalized domain name
    };

    for (auto const& [host, expected] : Hosts) {
        set_remote_prefs(host, 9092);
        session_.start();

        auto const endpoint = session_.daemon_endpoint();
        ASSERT_TRUE(endpoint);
        EXPECT_EQ(expected, endpoint->host);
        EXPECT_EQ(9092, endpoint->port);

        session_.stop();
        EXPECT_EQ(std::nullopt, session_.daemon_endpoint());
    }
}

TEST_F(AppSessionLifecycleTest, remoteSessionVersionRequiresARemoteSessionWithAKnownVersion)
{
    auto changes = Emissions{ session_.remote_session_version_changed };
    EXPECT_EQ(std::nullopt, session_.remote_session_version());

    auto args = tr_variant::Map{ 2U };
    args.try_emplace(TR_KEY_version, "4.1.0 (abc1234)"sv);
    args.try_emplace(TR_KEY_blocklist_size, 42);
    session_.import_session_info(args);
    EXPECT_EQ(std::nullopt, session_.remote_session_version());
    EXPECT_TRUE(std::empty(changes));

    // embedded sessions never expose a remote version or fire the signal
    session_.start();
    session_.import_session_info(args);
    EXPECT_EQ(std::nullopt, session_.remote_session_version());
    session_.stop();
    ASSERT_TRUE(pump_until_closed());
    EXPECT_TRUE(std::empty(changes));

    // a stale pre-start version does not leak into a newly started remote session
    session_.import_session_info(args);
    set_remote_prefs("example.com"sv, 9092);
    session_.start();
    EXPECT_EQ(std::nullopt, session_.remote_session_version());
    EXPECT_TRUE(std::empty(changes));

    // listeners see updated session info and type when the signal fires
    session_.set_session_type(Session::Type::Local);
    ASSERT_TRUE(session_.is_local_filesystem());
    auto observed_blocklist_rules = std::optional<int64_t>{};
    auto observed_local_filesystem = true;
    auto const observer = session_.remote_session_version_changed.connect_scoped(
        [this, &observed_blocklist_rules, &observed_local_filesystem] {
            observed_blocklist_rules = session_.blocklist_info().rule_count;
            observed_local_filesystem = session_.is_local_filesystem();
        });

    auto remote_args = tr_variant::Map{ 3U };
    remote_args.try_emplace(TR_KEY_version, "4.1.0 (abc1234)"sv);
    remote_args.try_emplace(TR_KEY_session_id, "not-a-local-session"sv);
    remote_args.try_emplace(TR_KEY_blocklist_size, 99);
    session_.import_session_info(remote_args);
    EXPECT_EQ("4.1.0 (abc1234)"sv, session_.remote_session_version());
    EXPECT_EQ(1U, std::size(changes));
    EXPECT_EQ(99, observed_blocklist_rules);
    EXPECT_FALSE(observed_local_filesystem);

    // unchanged or omitted version does not fire again
    session_.import_session_info(remote_args);
    session_.import_session_info(tr_variant::Map{});
    EXPECT_EQ(1U, std::size(changes));

    // clearing session info finishes resetting fields before notifying
    session_.clear_session_info();
    EXPECT_EQ(std::nullopt, session_.remote_session_version());
    EXPECT_EQ(2U, std::size(changes));
    EXPECT_EQ(std::nullopt, observed_blocklist_rules);

    // clearing an already-empty version does not fire again
    session_.clear_session_info();
    EXPECT_EQ(2U, std::size(changes));

    session_.import_session_info(remote_args);
    EXPECT_EQ("4.1.0 (abc1234)"sv, session_.remote_session_version());
    EXPECT_EQ(3U, std::size(changes));
    EXPECT_EQ(99, observed_blocklist_rules);

    session_.stop();
    EXPECT_EQ(std::nullopt, session_.remote_session_version());
    EXPECT_EQ(4U, std::size(changes));
}

TEST_F(AppSessionLifecycleTest, connectionStatusFollowsTheReplies)
{
    using Health = Session::ConnectionStatus::Health;

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    EXPECT_EQ(Health::NoReplyYet, session_.connection_status().health);

    auto replied = false;
    session_.send(TR_KEY_session_stats, {}, [&replied](RpcResponse const& /*response*/) { replied = true; });
    ASSERT_TRUE(loop_.pump_until([&replied] { return replied; }));
    EXPECT_EQ(Health::Responding, session_.connection_status().health);

    session_.stop();
    EXPECT_EQ(Health::NoReplyYet, session_.connection_status().health);
}

TEST_F(AppSessionLifecycleTest, connectionStatusChangedFollowsTheTraffic)
{
    using Activity = Session::ConnectionStatus::Activity;

    auto changes = std::vector<Session::ConnectionStatus>{};
    auto const tag = session_.connection_status_changed.connect_scoped(
        [this, &changes] { changes.push_back(session_.connection_status()); });

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    ASSERT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
    ASSERT_FALSE(std::empty(changes));
    EXPECT_EQ(Activity::Sending, changes.front().activity);
    EXPECT_EQ(Activity::SendingAndReceiving, changes.back().activity);

    // the Session's first timer, armed for the activity's decay
    auto const& timer = *toolkit_.timer_maker().timers().front();
    EXPECT_TRUE(timer.isRunning());
    EXPECT_FALSE(timer.is_repeating());
    EXPECT_GT(timer.interval(), 0ms);
    EXPECT_LE(timer.interval(), 3s);

    // the timer reports a change only if the status changed by then, e.g. on a slow runner
    auto const n_changes = std::size(changes);
    auto const before = session_.connection_status();
    timer.fire();
    EXPECT_EQ(n_changes + (session_.connection_status() == before ? 0U : 1U), std::size(changes));
    EXPECT_TRUE(timer.isRunning());

    session_.stop();
    ASSERT_EQ(n_changes + 1U, std::size(changes));
    EXPECT_EQ(Activity::Idle, changes.back().activity);
    EXPECT_FALSE(timer.isRunning());
}

TEST_F(AppSessionLifecycleTest, connectionStatusChangedReportsANewNetworkError)
{
    using Health = Session::ConnectionStatus::Health;

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto healths = std::vector<Health>{};
    auto const tag = session_.connection_status_changed.connect_scoped(
        [this, &healths] { healths.push_back(session_.connection_status().health); });

    // an unparsable reply is a network error
    server.set_body_override("not json");
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());
    ASSERT_FALSE(std::empty(healths));
    EXPECT_EQ(Health::Error, healths.back());
    EXPECT_FALSE(toolkit_.timer_maker().timers().front()->isRunning()); // an error shows until the next reply

    // the same error again changes nothing
    auto const n_changes = std::size(healths);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    EXPECT_EQ(n_changes, std::size(healths));

    server.set_body_override({});
    ASSERT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
    EXPECT_EQ(Health::Responding, healths.back());
}

TEST(AppConnectionStatusTest, picksTheIconAndTheSentence)
{
    using Status = Session::ConnectionStatus;
    using Activity = Status::Activity;
    using Health = Status::Health;

    struct LocalTest {
        bool network_error;
        std::optional<std::chrono::seconds> reply_age;
        std::optional<std::chrono::seconds> send_age;
        Activity activity;
        Health health;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .network_error = false,
          .reply_age = std::nullopt,
          .send_age = std::nullopt,
          .activity = Activity::Idle,
          .health = Health::NoReplyYet },
        { .network_error = false,
          .reply_age = std::nullopt,
          .send_age = 1s,
          .activity = Activity::Sending,
          .health = Health::NoReplyYet },
        { .network_error = false,
          .reply_age = 1s,
          .send_age = 1s,
          .activity = Activity::SendingAndReceiving,
          .health = Health::Responding },
        { .network_error = false,
          .reply_age = 2s,
          .send_age = 10s,
          .activity = Activity::Receiving,
          .health = Health::Responding },
        { .network_error = false, .reply_age = 3s, .send_age = 3s, .activity = Activity::Idle, .health = Health::Responding },
        { .network_error = false,
          .reply_age = 30s,
          .send_age = 1s,
          .activity = Activity::Sending,
          .health = Health::LastResponded },
        { .network_error = false,
          .reply_age = 119s,
          .send_age = 1s,
          .activity = Activity::Sending,
          .health = Health::LastResponded },
        { .network_error = false,
          .reply_age = 120s,
          .send_age = 1s,
          .activity = Activity::Sending,
          .health = Health::NotResponding },
        { .network_error = true,
          .reply_age = std::nullopt,
          .send_age = 1s,
          .activity = Activity::Error,
          .health = Health::Error },
        { .network_error = true, .reply_age = 1s, .send_age = 1s, .activity = Activity::Error, .health = Health::Error },
    });

    auto const now = Status::Clock::now();
    auto const at = [now](std::optional<std::chrono::seconds> const age) {
        return age ? std::optional{ now - *age } : std::nullopt;
    };

    for (auto const& test : Tests) {
        auto const status = tr::app::detail::make_connection_status(
                                test.network_error,
                                at(test.reply_age),
                                at(test.send_age),
                                now)
                                .status;
        EXPECT_EQ(test.activity, status.activity);
        EXPECT_EQ(test.health, status.health);
        EXPECT_EQ(test.health == Health::LastResponded ? *test.reply_age : 0s, status.since_last_reply);
    }
}

TEST(AppConnectionStatusTest, namesTheNextChange)
{
    using Clock = Session::ConnectionStatus::Clock;

    static auto constexpr Ages = std::array<std::optional<Clock::duration>, 11>{
        std::nullopt, 0ms, 1500ms, 3s, 10s, 29999ms, 30s, 45500ms, 119s, 2min, 1h,
    };

    auto const now = Clock::now();
    auto const at = [now](std::optional<Clock::duration> const age) {
        return age ? std::optional{ now - *age } : std::nullopt;
    };

    for (auto const network_error : { false, true }) {
        for (auto const reply_age : Ages) {
            for (auto const send_age : Ages) {
                auto const status_at = [&](Clock::time_point const when) {
                    return tr::app::detail::make_connection_status(network_error, at(reply_age), at(send_age), when).status;
                };
                auto const next = tr::app::detail::make_connection_status(network_error, at(reply_age), at(send_age), now)
                                      .next_change;

                auto const description = fmt::format(
                    "error {} reply {} send {}",
                    network_error,
                    reply_age ? std::chrono::duration_cast<std::chrono::milliseconds>(*reply_age).count() : -1,
                    send_age ? std::chrono::duration_cast<std::chrono::milliseconds>(*send_age).count() : -1);
                if (!next) {
                    EXPECT_EQ(status_at(now), status_at(now + 24h)) << description;
                    continue;
                }

                EXPECT_GT(*next, now) << description;
                EXPECT_EQ(status_at(now), status_at(*next - 1ns)) << description;
                EXPECT_NE(status_at(now), status_at(*next)) << description;
            }
        }
    }

    auto const next_change =
        [&at, now](std::optional<Clock::duration> const reply_age, std::optional<Clock::duration> const send_age) {
            return tr::app::detail::make_connection_status(false, at(reply_age), at(send_age), now).next_change;
        };
    // a reply 45.5 s ago reads "45 s" until 46 s
    EXPECT_EQ(now + 500ms, next_change(45500ms, std::nullopt));
    // the activity decays before the health
    EXPECT_EQ(now + 2s, next_change(1s, 5s));
    EXPECT_EQ(now + 1s, next_change(10s, 2s));
}

} // namespace
