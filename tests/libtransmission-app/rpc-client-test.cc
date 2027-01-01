// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <functional>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple> // std::ignore
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <libtransmission/api-compat.h>
#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/session.h>
#include <libtransmission/transmission.h> // tr_sessionInit()
#include <libtransmission/utils.h> // tr_lib_init()
#include <libtransmission/variant.h>
#include <libtransmission/version.h>
#include <libtransmission/web.h>

#include <libtransmission-app/rpc-client.h>

#include <gtest/gtest.h>

#include "../libtransmission/loopback-server.h"
#include "mock-rpc-server.h"
#include "session-fixtures.h"

namespace api_compat = tr::api_compat;
using tr::app::RequestError;
using tr::app::RpcClient;
using tr::app::RpcResponse;
using namespace std::literals;

namespace
{

class AppRpcClientTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tr_lib_init(); // start up Winsock on Windows before the mock server binds
        saved_style_ = api_compat::default_style();
    }

    void TearDown() override
    {
        api_compat::set_default_style(saved_style_);
    }

private:
    api_compat::Style saved_style_ = api_compat::Style::Tr4;
};

// Sends a request that a signal handler answers by stopping `client`, so no reply comes.
void expect_a_stop_ends_the_request(RpcClient& client, UiLoop& loop)
{
    auto replies = 0;
    client.exec(TR_KEY_session_get, tr_variant::Map{}, [&replies](RpcResponse const& /*response*/) { ++replies; });
    ASSERT_TRUE(loop.pump_until([&client] { return !client.is_started(); }));
    loop.drain();
    EXPECT_EQ(0, replies);
}

// A caller that counts replies, e.g. a dialog holding its widgets until a
// torrent_set completes, needs one reply per exec() whether or not the client
// is connected yet.
TEST_F(AppRpcClientTest, answersARequestMadeBeforeStart)
{
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto network_responses = 0;
    auto const tag = client.network_response.connect_scoped(
        [&network_responses](bool const /*answered*/) { ++network_responses; });

    auto fut = exec_async(client, TR_KEY_session_get);
    EXPECT_NE(fut.wait_for(0s), std::future_status::ready); // answered on the UI thread, not inside exec()

    auto const response = loop.pump_until_ready(fut);
    EXPECT_FALSE(response.success());
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotConnected }, response.error);
    EXPECT_EQ(0, network_responses);
}

TEST_F(AppRpcClientTest, firstPostUsesDefaultStyleTr4)
{
    api_compat::set_default_style(api_compat::Style::Tr4);

    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_FALSE(response.error);

    auto const bodies = server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    EXPECT_NE(std::string::npos, bodies.front().find(R"("method":"session-get")")) << bodies.front();
    EXPECT_EQ(std::string::npos, bodies.front().find("jsonrpc")) << bodies.front();

    // headers look right
    EXPECT_NE(std::string::npos, server.last_content_type().find("application/json"));
    EXPECT_EQ(TR_USER_AGENT, server.last_user_agent());
}

TEST_F(AppRpcClientTest, firstPostUsesDefaultStyleTr5)
{
    api_compat::set_default_style(api_compat::Style::Tr5);

    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    auto const bodies = server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    EXPECT_NE(std::string::npos, bodies.front().find(R"("jsonrpc":"2.0")")) << bodies.front();
    EXPECT_NE(std::string::npos, bodies.front().find(R"("method":"session_get")")) << bodies.front();
}

TEST_F(AppRpcClientTest, switchesToTr5AfterA409ThatAdvertisesTheVersion)
{
    api_compat::set_default_style(api_compat::Style::Tr4);

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    // first request drives the 409 handshake; the server advertises Tr5 on it.
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    // the subsequent request should now be serialized in Tr5.
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    auto const bodies = server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    EXPECT_NE(std::string::npos, bodies.back().find(R"("jsonrpc":"2.0")")) << bodies.back();
    EXPECT_NE(std::string::npos, bodies.back().find(R"("method":"session_get")")) << bodies.back();
}

TEST_F(AppRpcClientTest, staysTr4AfterA409WithoutTheVersionHeader)
{
    api_compat::set_default_style(api_compat::Style::Tr4);

    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    // first request drives the 409 handshake; no version header is advertised.
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    // the subsequent request should still be serialized in Tr4.
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    auto const bodies = server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    EXPECT_NE(std::string::npos, bodies.back().find(R"("method":"session-get")")) << bodies.back();
    EXPECT_EQ(std::string::npos, bodies.back().find("jsonrpc")) << bodies.back();
}

// e.g. a daemon rolled back to a release that predates the version header
TEST_F(AppRpcClientTest, returnsToTr4AfterA409WithoutTheVersionHeader)
{
    api_compat::set_default_style(api_compat::Style::Tr4);

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    server.restart(/*advertise_tr5=*/false);
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());

    // the older daemon would refuse a resend that kept the Tr5 style
    auto const bodies = server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    EXPECT_NE(std::string::npos, bodies.back().find(R"("method":"session-get")")) << bodies.back();
}

TEST_F(AppRpcClientTest, resendsAfterA409OnlyOnce)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.reject_session_ids();
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_EQ((RequestError{ .kind = RequestError::Kind::UnexpectedReply, .http_status = 409 }), response.error);
    EXPECT_EQ(2U, std::size(server.request_bodies()));
}

TEST_F(AppRpcClientTest, reportsNetworkErrorWhenServerIsUnreachable)
{
    // bind a port, then shut the server down so connecting to it fails
    auto url_str = std::string{};
    {
        auto const server = MockRpcServer{ /*advertise_tr5=*/false };
        url_str = server.url();
    }

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(url_str);

    auto signaled_error = std::optional<RequestError>{};
    auto const tag = client.network_response.connect_scoped(
        [&](bool const /*answered*/) { signaled_error = client.network_error(); });

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_FALSE(response.success());
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::CouldNotConnect }, response.error);

    EXPECT_TRUE(client.has_network_error());
    EXPECT_EQ(response.error, signaled_error);
    EXPECT_EQ(response.error, client.network_error());
}

TEST_F(AppRpcClientTest, aReplyEndsTheNetworkError)
{
    // an unparsable reply is a network error, without a closed port's slow refusal
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/false };

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto reconnects = 0;
    auto const tag = client.reconnected.connect_scoped([&reconnects] { ++reconnects; });
    auto answers = std::vector<bool>{};
    auto const response_tag = client.network_response.connect_scoped([&](bool const answered) {
        EXPECT_NE(answered, client.has_network_error());
        answers.push_back(answered);
    });

    client.start(garbled.url());
    std::ignore = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(client.has_network_error());
    EXPECT_EQ(std::vector{ false }, answers);

    client.start(server.url());
    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    EXPECT_FALSE(client.has_network_error());
    EXPECT_EQ(1, reconnects);
    EXPECT_EQ((std::vector{ false, true }), answers);

    // stop() ends it too, so the next reply is no reconnect
    client.start(garbled.url());
    std::ignore = exec_and_wait(client, loop, TR_KEY_session_get);
    ASSERT_TRUE(client.has_network_error());
    client.stop();
    EXPECT_FALSE(client.has_network_error());
    client.start(server.url());
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());
    EXPECT_EQ(1, reconnects);
}

// A refusal is the session's answer, not a network error, so it ends one too.
TEST_F(AppRpcClientTest, aRefusalEndsTheNetworkError)
{
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const refusing = MockRpcServer{ /*advertise_tr5=*/true,
                                         /*require_auth=*/false,
                                         R"({"jsonrpc":"2.0","id":1,"error":{"code":-32601,"message":"Method not found"}})" };

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto reconnects = 0;
    auto const tag = client.reconnected.connect_scoped([&reconnects] { ++reconnects; });

    client.start(garbled.url());
    std::ignore = exec_and_wait(client, loop, TR_KEY_session_get);
    ASSERT_TRUE(client.has_network_error());

    client.start(refusing.url());
    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_EQ((RequestError{ .kind = RequestError::Kind::Refused, .message = "Method not found" }), response.error);
    EXPECT_FALSE(client.has_network_error());
    EXPECT_EQ(1, reconnects);
}

// e.g. a request that timed out while the server was down, answered after later ones got through
TEST_F(AppRpcClientTest, anOlderRequestsReplyLeavesTheNetworkStateAlone)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto reconnects = 0;
    auto const tag = client.reconnected.connect_scoped([&reconnects] { ++reconnects; });

    client.start(server.url());
    ASSERT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success()); // the session-id handshake

    // queues the reply to a request that the server answers with `body`
    auto const send = [&](std::string body, size_t const queued) {
        server.set_body_override(std::move(body));
        client.exec(TR_KEY_session_get, tr_variant::Map{}, {});
        return loop.wait_for_queued(queued);
    };

    ASSERT_TRUE(send("not json", 1U));
    ASSERT_TRUE(send({}, 2U));
    loop.pump_at(1U);
    loop.pump_at(0U);
    EXPECT_FALSE(client.has_network_error());

    // nor does an older request's success end a newer one's error
    ASSERT_TRUE(send({}, 1U));
    ASSERT_TRUE(send("not json", 2U));
    loop.pump_at(1U);
    ASSERT_TRUE(client.has_network_error());
    loop.pump_at(0U);
    EXPECT_TRUE(client.has_network_error());
    EXPECT_EQ(0, reconnects);
}

TEST_F(AppRpcClientTest, aStopOnNetworkResponseEndsTheReply)
{
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/false };

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(garbled.url());
    std::ignore = exec_and_wait(client, loop, TR_KEY_session_get);
    ASSERT_TRUE(client.has_network_error());

    auto reconnects = 0;
    auto const reconnected_tag = client.reconnected.connect_scoped([&reconnects] { ++reconnects; });
    auto const response_tag = client.network_response.connect_scoped([&client](bool const /*answered*/) { client.stop(); });

    client.start(server.url());
    expect_a_stop_ends_the_request(client, loop);
    EXPECT_EQ(0, reconnects);
    EXPECT_FALSE(client.has_network_error());
}

// Whoever waits on a reply hears from the Session that it stopped.
TEST_F(AppRpcClientTest, stopDropsEachPendingRequest)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    server.answer_nothing();
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto replies = 0;
    auto const send = [&] {
        client.exec(TR_KEY_session_get, tr_variant::Map{}, [&replies](RpcResponse const& /*response*/) { ++replies; });
    };

    send(); // not started, so its answer is queued
    client.start(server.url());
    send();
    ASSERT_TRUE(loop.pump_until([&] { return replies == 1 && std::size(server.request_bodies()) == 1U; }));

    client.stop();
    send();
    client.stop();
    loop.drain();
    EXPECT_EQ(1, replies);
}

// A stop() inside data_send_progress ends the request without dispatching the HTTP fetch.
TEST_F(AppRpcClientTest, aStopOnDataSendProgressEndsTheRequest)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto network_responses = 0;
    auto const response_tag = client.network_response.connect_scoped(
        [&network_responses](bool const /*answered*/) { ++network_responses; });
    auto const send_tag = client.data_send_progress.connect_scoped([&client] { client.stop(); });

    expect_a_stop_ends_the_request(client, loop);
    EXPECT_FALSE(client.has_network_error());
    EXPECT_EQ(0, network_responses);
    EXPECT_TRUE(std::empty(server.request_bodies()));
}

// A client stopped while its server hangs works with the next server it starts on.
TEST_F(AppRpcClientTest, aRestartAfterStopWorksNormally)
{
    auto lost = MockRpcServer{ /*advertise_tr5=*/false };
    lost.answer_nothing();
    auto const server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(lost.url());

    client.exec(TR_KEY_session_get, tr_variant::Map{}, {});
    ASSERT_TRUE(loop.pump_until([&lost] { return std::size(lost.request_bodies()) == 1U; }));
    client.stop();
    client.start(server.url());

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    EXPECT_FALSE(client.has_network_error());
    EXPECT_EQ(2U, std::size(server.request_bodies())); // the handshake, then the request
}

TEST_F(AppRpcClientTest, stopDropsRepliesToEarlierRequests)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto network_responses = 0;
    auto const tag = client.network_response.connect_scoped(
        [&network_responses](bool const /*answered*/) { ++network_responses; });

    auto replies = 0;
    client.exec(TR_KEY_session_get, tr_variant::Map{}, [&replies](RpcResponse const& /*response*/) { ++replies; });
    client.stop();
    client.start(server.url());

    // the server's 409 handshake, which the client must not resend
    ASSERT_TRUE(loop.wait_for_queued(1U));
    loop.drain();
    EXPECT_EQ(0, replies);
    EXPECT_EQ(0, network_responses);
    EXPECT_EQ(1U, std::size(server.request_bodies()));

    // The stale 409 didn't hand its session id to the restarted client,
    // so the next request repeats the handshake.
    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    EXPECT_EQ(3U, std::size(server.request_bodies()));
}

// A reply to a request sent before stop() doesn't set the restarted client's RPC style.
TEST_F(AppRpcClientTest, stopDropsTheRpcStyleOfEarlierReplies)
{
    api_compat::set_default_style(api_compat::Style::Tr4);

    auto tr5_server = MockRpcServer{ /*advertise_tr5=*/true };
    auto tr4_server = MockRpcServer{ /*advertise_tr5=*/false };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(tr5_server.url());

    // The Tr5 server answers with a 409 that advertises its RPC version.
    client.exec(TR_KEY_session_get, tr_variant::Map{}, {});
    client.stop();
    client.start(tr4_server.url());
    ASSERT_TRUE(loop.wait_for_queued(1U));
    loop.drain();

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    auto const bodies = tr4_server.request_bodies();
    ASSERT_FALSE(std::empty(bodies));
    for (auto const& body : bodies) {
        EXPECT_NE(std::string::npos, body.find(R"("method":"session-get")")) << body;
        EXPECT_EQ(std::string::npos, body.find("jsonrpc")) << body;
    }
}

TEST_F(AppRpcClientTest, signalsAuthRequiredOn401)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/true };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto auth_signals = 0;
    auto const tag = client.auth_required.connect_scoped([&auth_signals] { ++auth_signals; });

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_FALSE(response.success());
    EXPECT_EQ((RequestError{ .kind = RequestError::Kind::UnexpectedReply, .http_status = 401 }), response.error);
    EXPECT_EQ(response.error, client.network_error());
    EXPECT_EQ(1, auth_signals);
}

TEST_F(AppRpcClientTest, aStopOnAuthRequiredEndsTheReply)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/true };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url());

    auto network_responses = 0;
    auto const auth_tag = client.auth_required.connect_scoped([&client] { client.stop(); });
    auto const response_tag = client.network_response.connect_scoped(
        [&network_responses](bool const /*answered*/) { ++network_responses; });

    expect_a_stop_ends_the_request(client, loop);
    EXPECT_EQ(0, network_responses);
    EXPECT_FALSE(client.has_network_error());
}

TEST_F(AppRpcClientTest, authenticatesWithSuppliedCredentials)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/true };
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(server.url(), "alice", "sekrit");

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    EXPECT_TRUE(server.saw_authorization());
}

// A reply that isn't a JSON-RPC response fails its request with a network error,
// and sets the client's too.
TEST_F(AppRpcClientTest, reportsABodyThatIsNotJsonRpcAsANetworkError)
{
    static auto constexpr Bodies = std::array{ "this is not json"sv, R"({"jsonrpc":"2.0","id":1})"sv };

    for (auto const body : Bodies) {
        auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ body } };
        auto loop = UiLoop{};
        auto client = RpcClient{ loop.marshaler() };
        client.start(server.url());

        auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
        EXPECT_FALSE(response.success()) << body;
        EXPECT_EQ((RequestError{ .kind = RequestError::Kind::UnexpectedReply, .http_status = 200 }), response.error) << body;
        EXPECT_EQ(response.error, client.network_error()) << body;
    }
}

// An HTTP 413 is the server turning one request down, not a network error, so it ends one.
TEST_F(AppRpcClientTest, aTooLargeRequestEndsTheNetworkError)
{
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/false, /*require_auth=*/false, "not json" };
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([](evhttp_request* const req) { tr::test::LoopbackServer::reply(req, 413, "Payload Too Large", {}); });

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    auto reconnects = 0;
    auto const tag = client.reconnected.connect_scoped([&reconnects] { ++reconnects; });

    client.start(garbled.url());
    std::ignore = exec_and_wait(client, loop, TR_KEY_session_get);
    ASSERT_TRUE(client.has_network_error());

    client.start(server->url());
    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::RequestTooLarge }, response.error);
    EXPECT_FALSE(client.has_network_error());
    EXPECT_EQ(1, reconnects);
}

TEST_F(AppRpcClientTest, transportErrorNamesHowTheExchangeFailed)
{
    using Kind = RequestError::Kind;
    using tr::app::detail::transport_error;

    auto response = tr_web::FetchResponse{};
    response.status = 200;
    EXPECT_EQ(std::nullopt, transport_error(response));

    // a timeout comes with curl's message, but has a kind of its own
    response = {};
    response.errmsg = "curl error: Timeout was reached (28)";
    response.did_connect = true;
    response.did_timeout = true;
    EXPECT_EQ((RequestError{ .kind = Kind::TimedOut }), transport_error(response));

    // tr_web's own timeout
    response = {};
    response.status = 408;
    response.did_timeout = true;
    EXPECT_EQ((RequestError{ .kind = Kind::TimedOut }), transport_error(response));

    response = {};
    response.errmsg = "curl error: Couldn't resolve host name (6)";
    EXPECT_EQ((RequestError{ .kind = Kind::Transport, .message = *response.errmsg }), transport_error(response));

    // these come with curl's message too
    response.failure = tr_web::FetchResponse::Failure::CouldNotConnect;
    EXPECT_EQ((RequestError{ .kind = Kind::CouldNotConnect }), transport_error(response));
    response.failure = tr_web::FetchResponse::Failure::ConnectionLost;
    EXPECT_EQ((RequestError{ .kind = Kind::ConnectionLost }), transport_error(response));
}

// exec against a real tr_session, exercising the tr_rpc_request_exec_async dispatch
class AppRpcClientSessionTest : public EmbeddedSessionTest
{
protected:
    // Calls `fn` while the session thread holds the session lock.
    // Returns whether `fn` returned without waiting for the session to let go.
    template<typename Fn>
    [[nodiscard]] bool returns_while_session_is_busy(Fn fn)
    {
        auto locked = std::promise<void>{};
        auto release = std::promise<void>{};
        auto released = std::promise<bool>{};
        core_->run_in_session_thread([this, &locked, &release, &released] {
            auto const lock = core_->unique_lock();
            locked.set_value();
            released.set_value(release.get_future().wait_for(5s) == std::future_status::ready);
        });
        locked.get_future().wait();

        fn();
        release.set_value();
        return released.get_future().get();
    }
};

TEST_F(AppRpcClientSessionTest, execParsesSuccessResponse)
{
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(core_);

    auto const response = exec_and_wait(client, loop, TR_KEY_session_get);
    EXPECT_TRUE(response.success());
    EXPECT_FALSE(response.error);

    auto const* const args = response.result_map();
    ASSERT_NE(nullptr, args);
    EXPECT_TRUE(args->contains(TR_KEY_version));
}

// The session can hold its lock for a while, and the UI thread mustn't freeze until it lets go.
TEST_F(AppRpcClientSessionTest, execDoesNotWaitForABusySession)
{
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(core_);

    auto reply = std::future<RpcResponse>{};
    EXPECT_TRUE(returns_while_session_is_busy([&client, &reply] { reply = exec_async(client, TR_KEY_session_get); }));
    EXPECT_TRUE(loop.pump_until_ready(reply).success());
}

TEST_F(AppRpcClientSessionTest, fetchDoesNotWaitForABusySession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("contents");
    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());

    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(core_);

    auto body = std::optional<std::string>{};
    EXPECT_TRUE(returns_while_session_is_busy([&client, &url, &body] {
        client.fetch(url, 10s, [&body](tr_web::FetchResponse const& response) { body = response.body; });
    }));
    EXPECT_TRUE(loop.pump_until([&body] { return body.has_value(); }));
    EXPECT_EQ("contents", body);
}

TEST_F(AppRpcClientSessionTest, stopDropsRepliesToEarlierRequests)
{
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(core_);

    auto replies = 0;
    client.exec(TR_KEY_session_get, tr_variant::Map{}, [&replies](RpcResponse const& /*response*/) { ++replies; });
    ASSERT_TRUE(loop.wait_for_queued(1U));
    client.stop();
    client.start(core_);
    loop.drain();
    EXPECT_EQ(0, replies);

    // the restarted client answers as before
    EXPECT_TRUE(exec_and_wait(client, loop, TR_KEY_session_get).success());
}

TEST_F(AppRpcClientSessionTest, execReportsAnUnknownMethodAsAnError)
{
    auto loop = UiLoop{};
    auto client = RpcClient{ loop.marshaler() };
    client.start(core_);

    // any quark that isn't an RPC method name will do
    auto const response = exec_and_wait(client, loop, TR_KEY_compact_view);
    EXPECT_FALSE(response.success());
    ASSERT_TRUE(response.error);
    EXPECT_EQ(RequestError::Kind::Refused, response.error->kind);
    EXPECT_FALSE(std::empty(response.error->message));
}

} // namespace
