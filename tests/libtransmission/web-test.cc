// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <event2/http.h>

#include <fmt/format.h>

#include <libtransmission/constants.h>
#include <libtransmission/crypto-utils.h> // tr_base64_encode()
#include <libtransmission/env.h>
#include <libtransmission/net.h> // tr_net_interface_refuses_sockets()
#include <libtransmission/utils.h> // tr_num_parse()
#include <libtransmission/web.h>

#include "loopback-server.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace
{

// LoopbackServer is shared via loopback-server.h.
using tr::test::LoopbackServer;

// Releasing on scope exit keeps failed assertions from stranding a worker.
class ThreadGate
{
public:
    ThreadGate() = default;

    ThreadGate(ThreadGate const&) = delete;
    ThreadGate(ThreadGate&&) = delete;
    ThreadGate& operator=(ThreadGate const&) = delete;
    ThreadGate& operator=(ThreadGate&&) = delete;

    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~ThreadGate()
    {
        open();
    }

    void open()
    {
        if (!open_) {
            promise_.set_value();
            open_ = true;
        }
    }

    [[nodiscard]] std::shared_future<void> future() const
    {
        return future_;
    }

private:
    std::promise<void> promise_;
    std::shared_future<void> const future_ = promise_.get_future().share();
    bool open_ = false;
};

// curl's error, for failure messages
[[nodiscard]] std::string errorOf(tr_web::FetchResponse const& response)
{
    return response.errmsg.value_or("no error");
}

TEST(FetchOptionsTest, effectiveMaxFileSize)
{
    auto options = tr_web::FetchOptions{ "http://example.invalid/"s, nullptr, nullptr };

    EXPECT_EQ(TrWebDefaultMaxBodyBytes, options.effective_max_file_size());

    options.max_file_size = 123U;
    EXPECT_EQ(123U, options.effective_max_file_size());
    EXPECT_NE(TrWebDefaultMaxBodyBytes, options.effective_max_file_size());

    options.range = std::make_pair(uint64_t{ 100 }, uint64_t{ 199 });
    EXPECT_EQ(100U, options.effective_max_file_size());
    EXPECT_NE(TrWebDefaultMaxBodyBytes, options.effective_max_file_size());
}

// tr_web needs a Mediator; this one overrides only what tests set:
// the user-agent so a test can confirm the header reaches the server,
// the session-level bind addresses and bind interface, and the cookie file.
class TestMediator final : public tr_web::Mediator
{
public:
    [[nodiscard]] tr_web::BindAddresses bind_addresses() const override
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return bind_addresses_;
    }

    void setBindAddress(tr_address_type const type, std::optional<std::string> address)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        bind_addresses_[type] = std::move(address);
    }

    [[nodiscard]] std::optional<std::string> proxyUrl() const override
    {
        auto const lock = std::scoped_lock{ mutex_ };
        return proxy_url_;
    }

    void setProxyUrl(std::optional<std::string> url)
    {
        auto const lock = std::scoped_lock{ mutex_ };
        proxy_url_ = std::move(url);
    }

    [[nodiscard]] std::optional<std::string_view> userAgent() const override
    {
        if (user_agent_) {
            return std::string_view{ *user_agent_ };
        }
        return std::nullopt;
    }

    // fetch() reads this on the caller's thread, so tests set it without a lock
    [[nodiscard]] std::optional<std::string> bind_interface() const override
    {
        return bind_interface_;
    }

    [[nodiscard]] std::optional<std::string> cookieFile() const override
    {
        return cookie_file_;
    }

    [[nodiscard]] tr_web::Binding binding() const override
    {
        return { .bind_addresses = bind_addresses(), .bind_interface = bind_interface(), .generation = generation_ };
    }

    std::optional<std::string> user_agent_;
    std::optional<std::string> bind_interface_;
    uint64_t generation_ = 0U; // as bind_interface_, read on the caller's thread
    std::optional<std::string> cookie_file_; // read when a tr_web is created

private:
    mutable std::mutex mutex_;
    tr_web::BindAddresses bind_addresses_;
    std::optional<std::string> proxy_url_;
};

class WebTest : public ::tr::test::SandboxedTest
{
protected:
    void SetUp() override
    {
        ::tr::test::SandboxedTest::SetUp();
        if (!server4_) {
            GTEST_SKIP() << "IPv4 loopback is unavailable";
        }
    }

    // Run a fetch asynchronously and return a future for the response.
    std::future<tr_web::FetchResponse> fetchAsync(tr_web::FetchOptions options)
    {
        return fetchAsync(*web_, std::move(options));
    }

    // Returns true if a test should ignore this response because its connection was reset.
    // Each reset counts toward MaxResets, and the test fails if there are more.
    // The response doesn't say why curl couldn't connect, so any such failure counts.
    [[nodiscard]] bool wasReset(tr_web::FetchResponse const& response)
    {
        if constexpr (MaxResets > 0U) {
            if (response.failure == tr_web::FetchResponse::Failure::CouldNotConnect && !response.did_connect) {
                ++n_resets_;
                EXPECT_LE(n_resets_, MaxResets) << errorOf(response);
                return true;
            }
        }

        return false;
    }

    void expectUnfinished(std::vector<std::future<tr_web::FetchResponse>>& fetches)
    {
        for (auto& future : fetches) {
            if (future.wait_for(0s) == std::future_status::timeout) {
                continue;
            }
            if (auto const response = future.get(); !wasReset(response)) {
                ADD_FAILURE() << "fetch ended early with status " << response.status << ": " << errorOf(response);
            }
        }
    }

    // Run a fetch synchronously and return the response. done_func is invoked
    // from tr_web's own thread, so hand the result back through a promise.
    tr_web::FetchResponse fetch(tr_web::FetchOptions options)
    {
        return fetch(*web_, std::move(options));
    }

    static std::future<tr_web::FetchResponse> fetchAsync(tr_web& web, tr_web::FetchOptions options)
    {
        auto promise = std::make_shared<std::promise<tr_web::FetchResponse>>();
        auto future = promise->get_future();
        options.done_func = [promise](tr_web::FetchResponse const& response) {
            promise->set_value(response);
        };

        web.fetch(std::move(options));

        return future;
    }

    // Fetches again if the first connection was reset.
    tr_web::FetchResponse fetch(tr_web& web, tr_web::FetchOptions options)
    {
        auto response = fetchOnce(web, options);
        if (wasReset(response)) {
            response = fetchOnce(web, std::move(options));
        }
        return response;
    }

    [[nodiscard]] static tr_web::FetchResponse fetchOnce(tr_web& web, tr_web::FetchOptions options)
    {
        auto future = fetchAsync(web, std::move(options));
        if (future.wait_for(15s) != std::future_status::ready) {
            EXPECT_TRUE(false) << "fetch did not complete";
            return {};
        }
        return future.get();
    }

    // the response, and when it arrived
    using TimedResponse = std::pair<tr_web::FetchResponse, std::chrono::steady_clock::time_point>;

    // Like fetchAsync(), but also records when the response arrived.
    [[nodiscard]] std::future<TimedResponse> fetchTimed(tr_web::FetchOptions options)
    {
        auto const promise = std::make_shared<std::promise<TimedResponse>>();
        auto future = promise->get_future();
        options.done_func = [promise](tr_web::FetchResponse const& response) {
            promise->set_value({ response, std::chrono::steady_clock::now() });
        };

        web_->fetch(std::move(options));

        return future;
    }

    [[nodiscard]] tr_web::FetchOptions options(std::string_view path = "/"sv, void* user_data = nullptr) const
    {
        auto options = tr_web::FetchOptions{ server4_->url(path), nullptr, user_data };
        options.max_file_size = TestMaxFileSize;
        return options;
    }

    std::future<void> pauseWebThread(std::shared_future<void> resume)
    {
        auto paused = std::make_shared<std::promise<void>>();
        auto future = paused->get_future();
        auto opts = options();
        opts.done_func = [paused, resume = std::move(resume)](tr_web::FetchResponse const& response) {
            EXPECT_EQ(200, response.status);
            paused->set_value();
            resume.wait();
        };
        web_->fetch(std::move(opts));
        return future;
    }

    std::unique_ptr<LoopbackServer> server4_ = LoopbackServer::create(TR_AF_INET);
    std::unique_ptr<LoopbackServer> server6_ = LoopbackServer::create(TR_AF_INET6);
    TestMediator mediator_;
    std::unique_ptr<tr_web> web_ = tr_web::create(mediator_);

    static auto constexpr TestMaxFileSize = 128U;

    // How many reset connections a test may ignore. A test that needs every
    // connection in use starts this many extra fetches to take their places.
#ifdef __NetBSD__
    // NetBSD sometimes resets a loopback connection as it opens.
    // More than a few in one test are too many to be chance.
    static auto constexpr MaxResets = size_t{ 4U };
#else
    static auto constexpr MaxResets = size_t{ 0U };
#endif

    size_t n_resets_ = 0U;
};

class WebTestIPv6 : public WebTest
{
protected:
    void SetUp() override
    {
        WebTest::SetUp();
        if (!server6_) {
            GTEST_SKIP() << "IPv6 loopback is unavailable";
        }
    }

    [[nodiscard]] tr_web::FetchOptions options6(std::string_view path = "/"sv, void* user_data = nullptr) const
    {
        auto options = tr_web::FetchOptions{ server6_->url(path), nullptr, user_data };
        options.max_file_size = TestMaxFileSize;
        return options;
    }
};

TEST_F(WebTest, getReturnsBody)
{
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", "hello world"sv); });

    auto const response = fetch(options());
    EXPECT_EQ(200, response.status);
    EXPECT_EQ("hello world"sv, response.body);
    EXPECT_TRUE(response.did_connect);
    EXPECT_FALSE(response.did_timeout);
    EXPECT_FALSE(response.errmsg);
    EXPECT_EQ("127.0.0.1"sv, response.primary_ip);
}

TEST_F(WebTest, requestUrlIsCaptured)
{
    static constexpr auto Path = "/request-url"sv;
    auto const response = fetch(options(Path));

    EXPECT_EQ(server4_->url(Path), response.request_url);
}

TEST_F(WebTest, noBodyIsGet)
{
    auto const response = fetch(options());
    EXPECT_EQ(200, response.status);
    EXPECT_EQ("GET"sv, server4_->lastRequest().method);
}

TEST_F(WebTest, httpErrorStatusIsSurfaced)
{
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, 404, "Not Found", "nope"sv); });

    auto const response = fetch(options());
    EXPECT_EQ(404, response.status);
    EXPECT_TRUE(response.did_connect);
    EXPECT_FALSE(response.errmsg);
}

TEST_F(WebTest, curlErrorIsReported)
{
    // curl rejects an unknown scheme before it resolves or connects, so this error
    // never waits on the system resolver the way an unresolvable host does
    auto const response = fetch(tr_web::FetchOptions{ "unsupported-scheme://127.0.0.1/", nullptr, nullptr });
    EXPECT_EQ(0, response.status);
    EXPECT_FALSE(response.did_timeout);
    ASSERT_TRUE(response.errmsg);
    EXPECT_NE(std::string::npos, response.errmsg->find("curl error: "));
}

TEST_F(WebTest, postSendsBody)
{
    auto opts = options();
    opts.body = "the request body";

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(200, response.status);

    auto const req = server4_->lastRequest();
    EXPECT_EQ("POST"sv, req.method);
    EXPECT_EQ("the request body"sv, req.body);
}

TEST_F(WebTest, requestHeadersAreSent)
{
    auto opts = options();
    opts.headers.insert_or_assign("X-Custom-Header", "custom-value");
    opts.headers.insert_or_assign("Content-Type", "application/json");

    fetch(std::move(opts));

    auto const req = server4_->lastRequest();
    EXPECT_EQ("custom-value"sv, req.headers.at("x-custom-header"));
    EXPECT_EQ("application/json"sv, req.headers.at("content-type"));
}

TEST_F(WebTest, responseHeadersAreCaptured)
{
    server4_->setHandler([](evhttp_request* req) {
        auto* const out = evhttp_request_get_output_headers(req);
        evhttp_add_header(out, "X-Reply-Header", "reply-value");
        LoopbackServer::reply(req, HTTP_OK, "OK", "body"sv);
    });

    auto const response = fetch(options());

    // lookup is case-insensitive
    ASSERT_TRUE(response.header("x-reply-header"));
    EXPECT_EQ("reply-value"sv, *response.header("x-reply-header"));
    EXPECT_EQ("reply-value"sv, *response.header("X-REPLY-HEADER"));

    // a missing header is nullopt
    EXPECT_FALSE(response.header("X-Does-Not-Exist"));
}

TEST_F(WebTest, basicAuthSendsCredentials)
{
    auto opts = options();
    opts.username = "aladdin";
    opts.password = "opensesame";

    fetch(std::move(opts));

    auto const expected = fmt::format("Basic {:s}", tr_base64_encode("aladdin:opensesame"sv));
    EXPECT_EQ(expected, server4_->lastRequest().headers.at("authorization"));
}

TEST_F(WebTest, basicAuthEmptyPassword)
{
    auto opts = options();
    opts.username = "user";
    // no password

    fetch(std::move(opts));

    auto const expected = fmt::format("Basic {:s}", tr_base64_encode("user:"sv));
    EXPECT_EQ(expected, server4_->lastRequest().headers.at("authorization"));
}

TEST_F(WebTest, netrcCredentialsAreSent)
{
    auto const netrc_path = fmt::format("{:s}/netrc", sandboxDir());
    createFileWithContents(netrc_path, "machine 127.0.0.1 login aladdin password opensesame\n"sv);

    auto opts = options();
    opts.netrc_file = netrc_path;

    fetch(std::move(opts));

    auto const expected = fmt::format("Basic {:s}", tr_base64_encode("aladdin:opensesame"sv));
    EXPECT_EQ(expected, server4_->lastRequest().headers.at("authorization"));
}

TEST_F(WebTest, authSchemeAnyDefersCredentials)
{
    auto opts = options();
    opts.username = "aladdin";
    opts.password = "opensesame";
    opts.auth_scheme = tr_web::FetchOptions::AuthScheme::Any;

    fetch(std::move(opts));

    // Under CURLAUTH_ANY curl waits for a challenge before sending credentials,
    // so a server that answers 200 immediately never sees an Authorization header.
    auto const& headers = server4_->lastRequest().headers;
    EXPECT_EQ(headers.end(), headers.find("authorization"));
}

TEST_F(WebTest, userDataRoundTrips)
{
    auto sentinel = 42;
    auto const response = fetch(options("/"sv, &sentinel));
    EXPECT_EQ(&sentinel, response.user_data);
}

TEST_F(WebTest, rangeRequestSetsHeader)
{
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, 206, "Partial Content", "data"sv); });

    auto opts = options();
    opts.range = std::make_pair(uint64_t{ 0 }, uint64_t{ 3 });

    auto const response = fetch(std::move(opts));

    EXPECT_EQ(206, response.status);
    EXPECT_FALSE(response.errmsg);
    EXPECT_EQ("data"sv, response.body);
    EXPECT_EQ("bytes=0-3"sv, server4_->lastRequest().headers.at("range"));
}

TEST_F(WebTest, rangeLengthTakesPrecedenceOverMaxFileSize)
{
    static auto constexpr Body = "data"sv;
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, 206, "Partial Content", Body); });

    auto opts = options();
    opts.max_file_size = 1U;
    opts.range = std::make_pair(uint64_t{ 0 }, uint64_t{ 3 });

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(206, response.status);
    EXPECT_FALSE(response.errmsg);
    EXPECT_EQ(Body, response.body);
}

TEST_F(WebTest, cookiesAreSent)
{
    auto opts = options();
    opts.cookies = "a=b; c=d";

    fetch(std::move(opts));

    EXPECT_EQ("a=b; c=d"sv, server4_->lastRequest().headers.at("cookie"));
}

TEST_F(WebTest, userAgentFromMediatorIsSent)
{
    // the mediator's user agent is read once when the tr_web is created, so
    // set it before building a dedicated tr_web for this test
    mediator_.user_agent_ = "TestAgent/1.0";
    auto web = tr_web::create(mediator_);

    fetch(*web, options());

    EXPECT_EQ("TestAgent/1.0"sv, server4_->lastRequest().headers.at("user-agent"));
}

TEST_F(WebTest, bindAddressChangeLetsInFlightFetchesComplete)
{
    auto destination = LoopbackServer::create();
    if (!destination) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    destination->setHandler([&destination](evhttp_request* req) {
        LoopbackServer::reply(req, HTTP_OK, "OK", std::to_string(destination->lastRequest().peer_port));
    });
    auto gate = ThreadGate{};
    auto started = std::make_shared<std::promise<void>>();
    auto started_future = started->get_future();
    server4_->setHandler([started, resume = gate.future(), target = destination->url()](evhttp_request* req) {
        started->set_value();
        resume.wait();
        LoopbackServer::reply(req, HTTP_MOVETEMP, "Found", {}, { { { "Location", target } } });
    });

    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    auto first_fetch = fetchAsync(options("/slow"sv));
    ASSERT_EQ(std::future_status::ready, started_future.wait_for(15s));

    mediator_.setBindAddress(TR_AF_INET, std::nullopt);
    auto const second_response = fetch({ destination->url(), nullptr, nullptr });
    ASSERT_EQ(200, second_response.status);

    gate.open();
    ASSERT_EQ(std::future_status::ready, first_fetch.wait_for(15s));
    auto const first_response = first_fetch.get();

    EXPECT_EQ(200, first_response.status);
    EXPECT_FALSE(first_response.errmsg);
    EXPECT_NE(second_response.body, first_response.body);

    auto const third_response = fetch({ destination->url(), nullptr, nullptr });
    EXPECT_EQ(200, third_response.status);
    EXPECT_EQ(second_response.body, third_response.body);
}

TEST_F(WebTest, stalledBindAddressDoesNotDelayNewBindAddress)
{
    server4_->setHandler([](evhttp_request* req) {
        if (evhttp_request_get_uri(req) == "/live"sv) {
            LoopbackServer::reply(req, HTTP_OK, "OK", "live"sv);
        }
    });

    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxTotalConnections; ++i) {
        auto opts = options("/stalled"sv);
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    // A new bind-address pair gets its own multi and connection budget, so even
    // the same host answers immediately instead of waiting behind the old pair.
    mediator_.setBindAddress(TR_AF_INET, std::nullopt);
    auto const response = fetch(options("/live"sv));
    EXPECT_EQ(200, response.status);
    EXPECT_EQ("live"sv, response.body);

    expectUnfinished(stalled);
}

TEST_F(WebTest, connectionsNotReusedAcrossBindAddresses)
{
    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    auto const response = fetch(options());
    EXPECT_EQ(200, response.status);
    EXPECT_EQ("127.0.0.1"sv, response.primary_ip);

    mediator_.setBindAddress(TR_AF_INET, "192.0.2.1");

    auto const failure = fetch(options());
    EXPECT_EQ(0, failure.status);
    EXPECT_FALSE(failure.did_connect);
    ASSERT_TRUE(failure.errmsg);
    EXPECT_NE(std::string::npos, failure.errmsg->find("curl error: "));
    EXPECT_EQ(tr_web::FetchResponse::Failure::CouldNotConnect, failure.failure);
}

TEST_F(WebTest, bindAddressesCapturedWhenQueued)
{
    auto destination = LoopbackServer::create();
    if (!destination) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    auto gate = ThreadGate{};
    auto paused = pauseWebThread(gate.future());
    ASSERT_EQ(std::future_status::ready, paused.wait_for(15s));

    auto response = fetchAsync({ destination->url(), nullptr, nullptr });
    mediator_.setBindAddress(TR_AF_INET, "192.0.2.1");
    gate.open();

    ASSERT_EQ(std::future_status::ready, response.wait_for(15s));
    EXPECT_EQ(200, response.get().status);
    EXPECT_EQ("127.0.0.1", destination->lastRequest().peer_address);
}

TEST_F(WebTestIPv6, connectionsPartitionedWhenMatchingFamilyBindAddressChanges)
{
    ASSERT_EQ(200, fetch(options()).status);
    auto const ipv4_unbound = server4_->lastRequest();
    ASSERT_EQ(200, fetch(options()).status);
    EXPECT_EQ(ipv4_unbound.peer_port, server4_->lastRequest().peer_port);

    ASSERT_EQ(200, fetch(options6()).status);
    auto const ipv6_unbound = server6_->lastRequest();
    ASSERT_EQ(200, fetch(options6()).status);
    EXPECT_EQ(ipv6_unbound.peer_port, server6_->lastRequest().peer_port);

    mediator_.setBindAddress(TR_AF_INET6, "::1");
    ASSERT_EQ(200, fetch(options6()).status);
    auto const ipv6_bound = server6_->lastRequest();
    EXPECT_EQ("::1", ipv6_bound.peer_address);
    EXPECT_NE(ipv6_unbound.peer_port, ipv6_bound.peer_port);

    ASSERT_EQ(200, fetch(options()).status);
    auto const ipv4_unbound_v6_bound = server4_->lastRequest();

    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    ASSERT_EQ(200, fetch(options()).status);
    auto const bound = server4_->lastRequest();
    EXPECT_EQ("127.0.0.1", bound.peer_address);
    EXPECT_NE(ipv4_unbound_v6_bound.peer_port, bound.peer_port);

    mediator_.setBindAddress(TR_AF_INET, std::nullopt);
    ASSERT_EQ(200, fetch(options()).status);
    EXPECT_NE(bound.peer_port, server4_->lastRequest().peer_port);
}

TEST_F(WebTest, mixedQueuedBindSnapshotsComplete)
{
    auto gate = ThreadGate{};
    auto paused = pauseWebThread(gate.future());
    ASSERT_EQ(std::future_status::ready, paused.wait_for(15s));

    static auto constexpr Addresses = std::array{ "127.0.0.1", "192.0.2.1", "127.0.0.1", "192.0.2.1" };
    auto futures = std::array<std::future<tr_web::FetchResponse>, Addresses.size()>{};
    for (size_t i = 0; i < Addresses.size(); ++i) {
        mediator_.setBindAddress(TR_AF_INET, Addresses[i]);
        futures[i] = fetchAsync(options());
    }
    gate.open();

    for (size_t i = 0; i < futures.size(); ++i) {
        ASSERT_EQ(std::future_status::ready, futures[i].wait_for(15s));
        auto const response = futures[i].get();
        EXPECT_EQ(i % 2 == 0 ? 200 : 0, response.status);
        EXPECT_EQ(i % 2 != 0, response.errmsg.has_value());
    }
}

TEST_F(WebTest, bindAddressUsesResolvedIPv4Family)
{
    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    mediator_.setBindAddress(TR_AF_INET6, "2001:db8::1");

    EXPECT_EQ(200, fetch(options()).status);
    EXPECT_EQ("127.0.0.1", server4_->lastRequest().peer_address);
}

TEST_F(WebTestIPv6, bindAddressUsesResolvedIPv6Family)
{
    mediator_.setBindAddress(TR_AF_INET, "192.0.2.1");
    mediator_.setBindAddress(TR_AF_INET6, "::1");

    EXPECT_EQ(200, fetch(options6()).status);
    EXPECT_EQ("::1", server6_->lastRequest().peer_address);
}

TEST_F(WebTest, bindSnapshotSurvivesRedirect)
{
    auto destination = LoopbackServer::create();
    if (!destination) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    server4_->setHandler([this, target = destination->url()](evhttp_request* req) {
        mediator_.setBindAddress(TR_AF_INET, "192.0.2.1");
        LoopbackServer::reply(req, HTTP_MOVETEMP, "Found", {}, { { { "Location", target } } });
    });

    EXPECT_EQ(200, fetch(options()).status);
    EXPECT_EQ("127.0.0.1", destination->lastRequest().peer_address);
}

TEST_F(WebTest, onDataReceivedReportsByteCount)
{
    static auto constexpr Body = "0123456789abcdef"sv;
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Body); });

    auto total = std::size_t{ 0 };
    auto opts = options();
    opts.on_data_received = [&total](std::size_t n_bytes) {
        total += n_bytes;
    };

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(std::size(Body), std::size(response.body));
    EXPECT_EQ(std::size(Body), total);
}

TEST_F(WebTest, responseBodyLimitReportsCurlError)
{
    static auto constexpr Body = "0123456789"sv;
    static auto constexpr MaxFileSize = std::size_t{ 4 };
    server4_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Body); });

    auto opts = options();
    opts.max_file_size = MaxFileSize;

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(200, response.status);
    EXPECT_TRUE(response.did_connect);
    ASSERT_TRUE(response.errmsg);
    EXPECT_FALSE(std::empty(*response.errmsg));
    EXPECT_LT(std::size(response.body), std::size(Body));
    EXPECT_LE(std::size(response.body), MaxFileSize);
}

TEST_F(WebTest, defaultResponseBodyLimitReportsCurlError)
{
    auto body = std::string(TestMaxFileSize + 1U, 'x');
    server4_->setHandler([&body](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", body); });

    auto const response = fetch(options());
    EXPECT_EQ(200, response.status);
    EXPECT_TRUE(response.did_connect);
    ASSERT_TRUE(response.errmsg);
    EXPECT_FALSE(std::empty(*response.errmsg));
    EXPECT_LE(std::size(response.body), TestMaxFileSize);
}

TEST_F(WebTest, zeroMaxFileSizeDisablesLimit)
{
    auto body = std::string(TestMaxFileSize + 1U, 'x');
    server4_->setHandler([&body](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", body); });

    auto opts = options();
    opts.max_file_size = 0U;

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(200, response.status);
    EXPECT_FALSE(response.errmsg);
    EXPECT_EQ(std::size(body), std::size(response.body));
}

TEST_F(WebTest, aServerThatClosesBeforeItRepliesIsAConnectionLost)
{
    server4_->setHandler([](evhttp_request* const req) { evhttp_connection_free(evhttp_request_get_connection(req)); });

    auto const response = fetch(options());
    EXPECT_EQ(0, response.status);
    EXPECT_TRUE(response.errmsg);
    EXPECT_EQ(tr_web::FetchResponse::Failure::ConnectionLost, response.failure);
}

TEST_F(WebTest, timeoutIsReported)
{
    // Handler that never replies, so the transfer exceeds the timeout.
    server4_->setHandler([](evhttp_request* /*req*/) {});

    auto opts = options();
    opts.timeout_secs = 1s;

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(0, response.status);
    ASSERT_TRUE(response.errmsg);
    EXPECT_TRUE(response.did_timeout) << *response.errmsg;
    EXPECT_NE(std::string::npos, response.errmsg->find("curl error: ")) << *response.errmsg;
}

#ifdef __APPLE__
auto constexpr LoopbackInterface = "lo0"sv;
#else
auto constexpr LoopbackInterface = "lo"sv;
#endif

TEST_F(WebTest, interfaceBindingKeepsBindAddress)
{
    if (tr_net_interface_refuses_sockets(LoopbackInterface)) {
        GTEST_SKIP() << "this platform can't bind a socket to an interface";
    }

    // the loopback interface reaches the server, but 192.0.2.1 isn't
    // its address, so a fetch that dropped the bind address would succeed
    mediator_.setBindAddress(TR_AF_INET, "192.0.2.1");
    mediator_.bind_interface_ = std::string{ LoopbackInterface };
    auto const failure = fetch(options());
    EXPECT_EQ(0, failure.status);
    EXPECT_FALSE(failure.did_connect);

    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    auto const response = fetch(options());
    EXPECT_EQ(200, response.status) << response.errmsg.value_or("");
    EXPECT_EQ("127.0.0.1"sv, response.primary_ip);
}

TEST_F(WebTest, blockedInterfaceIsRefused)
{
    // a "blocked" binding completes the fetch as a failed connection
    // without a request ever reaching the server
    auto gate = ThreadGate{};
    auto paused = pauseWebThread(gate.future());
    ASSERT_EQ(std::future_status::ready, paused.wait_for(15s));

    mediator_.bind_interface_ = "blocked";
    auto user_data = int{};
    auto future = fetchAsync(options("/blocked"sv, &user_data));

    // the callback runs on tr_web's thread, never inside fetch()
    EXPECT_EQ(std::future_status::timeout, future.wait_for(0s));
    gate.open();
    ASSERT_EQ(std::future_status::ready, future.wait_for(15s));

    auto const response = future.get();
    EXPECT_EQ(0, response.status);
    EXPECT_FALSE(response.did_connect);
    EXPECT_FALSE(response.did_timeout);
    EXPECT_EQ(&user_data, response.user_data);
    ASSERT_TRUE(response.errmsg);
    EXPECT_TRUE(response.errmsg->contains("blocked"sv)) << *response.errmsg;
    EXPECT_NE("/blocked"sv, server4_->lastRequest().uri);
}

TEST_F(WebTest, bindingChangeCancelsQueuedFetches)
{
    auto gate = ThreadGate{};
    auto paused = pauseWebThread(gate.future());
    ASSERT_EQ(std::future_status::ready, paused.wait_for(15s));

    auto plain = fetchAsync(options("/plain"sv));
    auto opts = options("/stopped"sv);
    opts.finish_at_shutdown = true;
    auto stopped = fetchAsync(std::move(opts));

    mediator_.bind_interface_ = "blocked";
    web_->binding_changed(++mediator_.generation_);
    gate.open();

    ASSERT_EQ(std::future_status::ready, plain.wait_for(15s));
    auto const response = plain.get();
    EXPECT_EQ(0, response.status);
    EXPECT_FALSE(response.did_connect);
    EXPECT_FALSE(response.did_timeout);
    EXPECT_TRUE(response.errmsg);

    // the other keeps the binding it was queued with
    ASSERT_EQ(std::future_status::ready, stopped.wait_for(15s));
    EXPECT_EQ(200, stopped.get().status);
}

TEST_F(WebTest, bindingChangeCancelsRunningFetches)
{
    // neither early fetch gets a reply until the gate opens
    auto gate = ThreadGate{};
    auto n_requests = std::atomic<int>{};
    server4_->setHandler([&n_requests, resume = gate.future()](evhttp_request* req) {
        ++n_requests;
        if (evhttp_request_get_uri(req) == "/plain"sv) {
            return;
        }
        resume.wait();
        LoopbackServer::reply(req, HTTP_OK, "OK", "late"sv);
    });

    auto plain = fetchAsync(options("/plain"sv));
    ASSERT_TRUE(tr::test::waitFor([&n_requests] { return n_requests == 1; }, 5s));
    auto opts = options("/stopped"sv);
    opts.finish_at_shutdown = true;
    auto stopped = fetchAsync(std::move(opts));
    ASSERT_TRUE(tr::test::waitFor([&n_requests] { return n_requests == 2; }, 5s));

    web_->binding_changed(++mediator_.generation_);

    // the change wakes the curl thread rather than waiting out its 1s poll
    ASSERT_EQ(std::future_status::ready, plain.wait_for(500ms));
    auto const response = plain.get();
    EXPECT_FALSE(response.did_connect);
    EXPECT_FALSE(response.did_timeout);

    // the "stopped" and a fetch made after the change run on
    auto later = fetchAsync(options("/later"sv));
    EXPECT_EQ(std::future_status::timeout, stopped.wait_for(300ms));
    gate.open();
    ASSERT_EQ(std::future_status::ready, stopped.wait_for(15s));
    EXPECT_EQ(200, stopped.get().status);
    ASSERT_EQ(std::future_status::ready, later.wait_for(15s));
    EXPECT_EQ(200, later.get().status);
}

TEST_F(WebTest, bindingChangeCancelsFetchesWaitingForAConnection)
{
    // never replies, so the first fetches keep every connection the host may have
    auto n_requests = std::atomic<size_t>{};
    server4_->setHandler([&n_requests](evhttp_request* /*req*/) { ++n_requests; });

    auto fetches = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxHostConnections * 2U; ++i) {
        auto opts = options();
        opts.timeout_secs = 60s;
        fetches.push_back(fetchAsync(std::move(opts)));
    }
    ASSERT_TRUE(tr::test::waitFor([&n_requests] { return n_requests + MaxResets >= tr_web::MaxHostConnections; }, 5s));

    web_->binding_changed(++mediator_.generation_);

    for (auto& future : fetches) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        auto const response = future.get();
        EXPECT_EQ(0, response.status);
        EXPECT_FALSE(response.did_connect);
        EXPECT_FALSE(response.did_timeout);
    }
    EXPECT_LE(n_requests, tr_web::MaxHostConnections + MaxResets);
}

TEST_F(WebTest, fetchAfterIdleBindingChangeCompletes)
{
    EXPECT_EQ(200, fetch(options()).status);
    ASSERT_TRUE(tr::test::waitFor([this] { return web_->is_idle(); }, 5s));

    for (auto i = 0; i < 20; ++i) {
        // let the web thread go back to sleep before the next fetch must wake it
        web_->binding_changed(++mediator_.generation_);
        std::this_thread::sleep_for(5ms);
        EXPECT_EQ(200, fetch(options()).status);
    }
}

// fetch() can read the binding just before it changes, and queue just after
TEST_F(WebTest, fetchMadeWithAnOldBindingIsCanceled)
{
    web_->binding_changed(mediator_.generation_ + 1U);

    auto const response = fetchOnce(*web_, options("/old"sv));
    EXPECT_EQ(0, response.status);
    EXPECT_FALSE(response.did_connect);
    EXPECT_TRUE(response.errmsg);
    EXPECT_NE("/old"sv, server4_->lastRequest().uri);

    auto opts = options("/stopped"sv);
    opts.finish_at_shutdown = true;
    EXPECT_EQ(200, fetch(std::move(opts)).status);

    ++mediator_.generation_;
    EXPECT_EQ(200, fetch(options()).status);
}

TEST_F(WebTest, connectionsNotReusedAcrossBindInterfaces)
{
    auto const response = fetch(options());
    EXPECT_EQ(200, response.status);

    // no socket can bind to a missing interface, so only a reused
    // connection from the unbound fetch could carry this one
    mediator_.bind_interface_ = "tr-no-such-interface";
    auto const failure = fetch(options());
    EXPECT_EQ(0, failure.status);
    EXPECT_FALSE(failure.did_connect);
}

TEST_F(WebTest, cookiesNotSharedAcrossBindings)
{
    // every reply sets a cookie, which curl sends back on requests that share it
    server4_->setHandler([](evhttp_request* req) {
        static auto const SetCookie = std::array{ std::pair{ "Set-Cookie"s, "id=1; Path=/"s } };
        LoopbackServer::reply(req, HTTP_OK, "OK", ""sv, SetCookie);
    });
    mediator_.cookie_file_ = fmt::format("{}/cookies.txt", sandboxDir());
    auto const web = tr_web::create(mediator_);

    mediator_.setBindAddress(TR_AF_INET, "127.0.0.1");
    EXPECT_EQ(200, fetch(*web, options()).status);
    EXPECT_EQ(200, fetch(*web, options()).status);
    EXPECT_TRUE(server4_->lastRequest().headers.contains("cookie"));

    // a network change replaces the connections but not the binding's cookies
    web->network_changed();
    EXPECT_EQ(200, fetch(*web, options()).status);
    EXPECT_TRUE(server4_->lastRequest().headers.contains("cookie"));

    mediator_.setBindAddress(TR_AF_INET, {});
    EXPECT_EQ(200, fetch(*web, options()).status);
    EXPECT_FALSE(server4_->lastRequest().headers.contains("cookie"));
}

TEST_F(WebTest, fetchWaitingForConnectionTimesOutFromFetch)
{
    // never replies, so every fetch holds its connection until it times out
    server4_->setHandler([](evhttp_request* /*req*/) {});

    static auto constexpr ShortTimeout = 1s;
    static auto constexpr LongTimeout = 2s;
    static auto constexpr ClockSlack = 50ms;
    static auto constexpr Slack = 800ms;

    // more fetches than the host may have connections, so the last ones wait for one
    auto const start = std::chrono::steady_clock::now();
    auto short_fetches = std::vector<std::future<TimedResponse>>{};
    for (size_t i = 0; i < tr_web::MaxHostConnections + MaxResets + 2U; ++i) {
        auto opts = options();
        opts.timeout_secs = ShortTimeout;
        short_fetches.push_back(fetchTimed(std::move(opts)));
    }
    auto opts = options();
    opts.timeout_secs = LongTimeout;
    auto long_fetch = fetchTimed(std::move(opts));

    // the wait counts toward each fetch's timeout
    for (auto& future : short_fetches) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        auto const [response, done_at] = future.get();
        if (wasReset(response)) {
            continue;
        }
        EXPECT_TRUE(response.did_timeout);
        EXPECT_EQ(0, response.status);
        ASSERT_TRUE(response.errmsg);
        EXPECT_NE(std::string::npos, response.errmsg->find("curl error: ")) << *response.errmsg;
        EXPECT_GE(done_at - start, ShortTimeout - ClockSlack);
        EXPECT_LT(done_at - start, ShortTimeout + Slack);
    }

    // a fetch that gets a connection late has only the rest of its timeout left
    ASSERT_EQ(std::future_status::ready, long_fetch.wait_for(15s));
    if (auto const [response, done_at] = long_fetch.get(); !wasReset(response)) {
        EXPECT_TRUE(response.did_timeout);
        EXPECT_GE(done_at - start, LongTimeout - ClockSlack);
        EXPECT_LT(done_at - start, LongTimeout + Slack);
    }
}

TEST_F(WebTest, hostWithBacklogDoesNotDelayOtherHosts)
{
    auto const other = LoopbackServer::create();
    if (!other) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    // more fetches than every host together may have connections, none of which finishes
    server4_->setHandler([](evhttp_request* /*req*/) {});
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxTotalConnections * 2U; ++i) {
        auto opts = options("/stalled"sv);
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    auto const response = fetch({ other->url(), nullptr, nullptr });
    EXPECT_EQ(200, response.status);
    EXPECT_FALSE(response.errmsg);

    expectUnfinished(stalled);
}

TEST_F(WebTest, nonAsciiAndUserinfoUrlsShareTheirHost)
{
    auto const other = LoopbackServer::create();
    if (!other) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    // Distinct non-ASCII paths and user:pass@ credentials on one host still share
    // its per-host limit, and matching user:123pass@ credentials on another host
    // do not collide with it.
    server4_->setHandler([](evhttp_request* /*req*/) {});
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxTotalConnections + MaxResets; ++i) {
        auto opts = tr_web::FetchOptions{
            fmt::format("http://admin:123pass@127.0.0.1:{:d}/caf\xC3\xA9/{:d}", server4_->port(), i),
            nullptr,
            nullptr
        };
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    auto const other_url = fmt::format("http://admin:123pass@127.0.0.1:{:d}/", other->port());
    auto const response = fetch({ other_url, nullptr, nullptr });
    EXPECT_EQ(200, response.status);
    EXPECT_FALSE(response.errmsg);

    expectUnfinished(stalled);
}

#ifndef _WIN32
TEST_F(WebTest, envProxyAndNoProxyMatchCurl)
{
    class EnvRestore
    {
    public:
        EnvRestore(std::unique_ptr<tr_web>& web, char const* const name)
            : web_{ web }
            , name_{ name }
            , had_value_{ tr_env_key_exists(name) }
            , old_value_{ tr_env_get_string(name) }
        {
        }

        EnvRestore(EnvRestore const&) = delete;
        EnvRestore(EnvRestore&&) = delete;
        EnvRestore& operator=(EnvRestore const&) = delete;
        EnvRestore& operator=(EnvRestore&&) = delete;

        ~EnvRestore()
        {
            if (web_) {
                web_->stop();
            }
            if (had_value_) {
                setenv(name_, old_value_.c_str(), 1);
            } else {
                unsetenv(name_);
            }
        }

    private:
        std::unique_ptr<tr_web>& web_;
        char const* const name_;
        bool const had_value_;
        std::string const old_value_;
    };

    auto const other = LoopbackServer::create();
    if (!other) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    auto const restore_http_proxy = EnvRestore{ web_, "http_proxy" };
    auto const restore_no_proxy = EnvRestore{ web_, "no_proxy" };
    auto const restore_upper_no_proxy = EnvRestore{ web_, "NO_PROXY" };
    web_->stop();
    setenv("http_proxy", fmt::format("127.0.0.1:{:d}", server4_->port()).c_str(), 1);
    setenv("no_proxy", "127.0.0.1", 1);
    unsetenv("NO_PROXY");
    web_ = tr_web::create(mediator_);

    // Plain-http fetches through http_proxy share the proxy's limit, while a
    // host listed in no_proxy bypasses the stalled proxy directly.
    server4_->setHandler([](evhttp_request* /*req*/) {});
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxTotalConnections + MaxResets; ++i) {
        auto opts = tr_web::FetchOptions{ fmt::format("http://host{:d}.invalid/", i), nullptr, nullptr };
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    auto const response = fetch({ other->url(), nullptr, nullptr });
    EXPECT_EQ(200, response.status);
    EXPECT_FALSE(response.errmsg);

    expectUnfinished(stalled);
}
#endif

TEST_F(WebTest, plainHttpThroughProxyDoesNotDelayTunnels)
{
    for (auto const* const key : { "NO_PROXY", "no_proxy" }) {
        if (auto const hosts = tr_env_get_string(key); hosts == "*" || hosts.contains("invalid")) {
            GTEST_SKIP() << key << " makes curl bypass the proxy";
        }
    }

    // the proxy never answers plain-http requests, and refuses CONNECT
    server4_->setHandler([](evhttp_request* /*req*/) {});
    mediator_.setProxyUrl(server4_->url());

    // more hosts than may have connections, if each had its own
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxTotalConnections + MaxResets; ++i) {
        auto opts = tr_web::FetchOptions{ fmt::format("http://host{:d}.invalid/", i), nullptr, nullptr };
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    // all of those share the proxy's connections, so a tunnel still gets one
    auto opts = tr_web::FetchOptions{ "https://tunnel.invalid/", nullptr, nullptr };
    opts.timeout_secs = 5s;
    // (not fetch(): curl can report the refusal as a failure to connect, which looks like a reset)
    auto const response = fetchOnce(*web_, std::move(opts));
    EXPECT_FALSE(response.did_timeout);
    EXPECT_TRUE(response.errmsg);

    expectUnfinished(stalled);
}

TEST_F(WebTest, emptyProxyUrlMeansNoProxy)
{
    auto const other = LoopbackServer::create();
    if (!other) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }

    // curl connects directly, so each host keeps its own connections
    mediator_.setProxyUrl("");

    // enough fetches to use all of a host's connections, none of which finishes
    server4_->setHandler([](evhttp_request* /*req*/) {});
    auto stalled = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < tr_web::MaxHostConnections + MaxResets; ++i) {
        auto opts = options("/stalled"sv);
        opts.timeout_secs = 60s;
        stalled.push_back(fetchAsync(std::move(opts)));
    }

    auto const response = fetch({ other->url(), nullptr, nullptr });
    EXPECT_EQ(200, response.status);
    EXPECT_FALSE(response.errmsg);

    expectUnfinished(stalled);
}

TEST_F(WebTest, waitingFetchesKeepTheirProxyWhenProxyChanges)
{
    for (auto const* const key : { "NO_PROXY", "no_proxy" }) {
        if (auto const hosts = tr_env_get_string(key); hosts == "*" || hosts.contains("invalid")) {
            GTEST_SKIP() << key << " makes curl bypass the proxy";
        }
    }

    auto const proxy = LoopbackServer::create();
    if (!proxy) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    proxy->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", "proxy"sv); });

    auto direct_gate = ThreadGate{};
    server4_->setHandler([resume = direct_gate.future()](evhttp_request* req) {
        resume.wait();
        LoopbackServer::reply(req, HTTP_OK, "OK", "direct"sv);
    });

    // fill server4_'s connections, even if some are reset, so one more direct fetch has to wait
    static auto constexpr NHeld = tr_web::MaxHostConnections + MaxResets;
    mediator_.setProxyUrl("");
    auto held_direct = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < NHeld; ++i) {
        held_direct.push_back(fetchAsync(options("/held"sv)));
    }
    auto waiting_direct = fetchAsync(options("/waiting"sv));
    ASSERT_TRUE(fetch({ "unsupported://127.0.0.1:1/", nullptr, nullptr }).errmsg);

    // setting a proxy afterwards applies to new fetches, not the waiting direct one
    mediator_.setProxyUrl(proxy->url());
    auto const proxied = fetch({ "http://example.invalid/proxied", nullptr, nullptr });
    EXPECT_EQ(200, proxied.status);
    EXPECT_EQ("proxy"sv, proxied.body);

    direct_gate.open();
    ASSERT_EQ(std::future_status::ready, waiting_direct.wait_for(15s));
    auto const direct_response = waiting_direct.get();
    EXPECT_EQ(200, direct_response.status) << errorOf(direct_response);
    EXPECT_EQ("direct"sv, direct_response.body);
    for (auto& future : held_direct) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        if (auto const response = future.get(); !wasReset(response)) {
            EXPECT_EQ(200, response.status) << errorOf(response);
        }
    }

    // now fill the proxy's connections so one more proxied fetch has to wait
    auto proxy_gate = ThreadGate{};
    proxy->setHandler([resume = proxy_gate.future()](evhttp_request* req) {
        resume.wait();
        LoopbackServer::reply(req, HTTP_OK, "OK", "proxy"sv);
    });
    auto held_proxied = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < NHeld; ++i) {
        held_proxied.push_back(fetchAsync({ fmt::format("http://host{:d}.invalid/", i), nullptr, nullptr }));
    }
    auto waiting_proxied = fetchAsync({ "http://waiting.invalid/", nullptr, nullptr });
    ASSERT_TRUE(fetch({ "unsupported://127.0.0.1:1/", nullptr, nullptr }).errmsg);

    // clearing the proxy applies to new fetches, while the waiting proxied one still uses the proxy
    mediator_.setProxyUrl("");
    auto const direct_after = fetch(options("/direct-after"sv));
    EXPECT_EQ(200, direct_after.status);
    EXPECT_EQ("direct"sv, direct_after.body);

    proxy_gate.open();
    ASSERT_EQ(std::future_status::ready, waiting_proxied.wait_for(15s));
    auto const waiting_proxied_response = waiting_proxied.get();
    EXPECT_EQ(200, waiting_proxied_response.status) << errorOf(waiting_proxied_response);
    EXPECT_EQ("proxy"sv, waiting_proxied_response.body);
    for (auto& future : held_proxied) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        if (auto const response = future.get(); !wasReset(response)) {
            EXPECT_EQ(200, response.status) << errorOf(response);
        }
    }
}

TEST_F(WebTest, fetchesThatFailAtOnceDoNotHoldUpTheirHost)
{
    // curl fails these as soon as it runs them, with no socket to wait on
    static auto constexpr N = tr_web::MaxHostConnections * 8U;
    auto const start = std::chrono::steady_clock::now();
    auto futures = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < N; ++i) {
        futures.push_back(fetchAsync({ "unsupported://127.0.0.1:1/", nullptr, nullptr }));
    }

    for (auto& future : futures) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        EXPECT_TRUE(future.get().errmsg);
    }

    // each group of MaxHostConnections starts as soon as the group before it fails,
    // not after the 1 s poll timeout
    EXPECT_LT(std::chrono::steady_clock::now() - start, 3s);
}

TEST_F(WebTest, shutdownStartsWaitingFetchesToFinish)
{
    auto const dead = LoopbackServer::create();
    if (!dead) {
        GTEST_SKIP() << "IPv4 loopback is unavailable";
    }
    dead->setHandler([](evhttp_request* /*req*/) {});

    // queue everything while the web thread is busy, so that shutdown
    // begins with all of it still waiting for a connection
    auto gate = ThreadGate{};
    auto const paused = pauseWebThread(gate.future());
    ASSERT_EQ(std::future_status::ready, paused.wait_for(15s));

    static auto constexpr N = tr_web::MaxTotalConnections * 2U;
    auto live_stops = std::vector<std::future<tr_web::FetchResponse>>{};
    auto dead_stops = std::vector<std::future<tr_web::FetchResponse>>{};
    auto others = std::vector<std::future<tr_web::FetchResponse>>{};
    for (size_t i = 0; i < N; ++i) {
        auto opts = options("/announce"sv);
        opts.finish_at_shutdown = true;
        live_stops.push_back(fetchAsync(std::move(opts)));

        opts = tr_web::FetchOptions{ dead->url("/announce"), nullptr, nullptr };
        opts.finish_at_shutdown = true;
        dead_stops.push_back(fetchAsync(std::move(opts)));

        others.push_back(fetchAsync(options("/scrape"sv)));
    }

    static auto constexpr Deadline = 3s;
    auto const start = std::chrono::steady_clock::now();
    web_->startShutdown(Deadline);
    gate.open();

    // fetches that needn't finish are cancelled without being sent
    for (auto& future : others) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        auto const response = future.get();
        EXPECT_EQ(0, response.status);
        EXPECT_FALSE(response.did_connect);
        EXPECT_TRUE(response.errmsg);
    }

    // every fetch to finish reaches a live host before the deadline,
    // although a host that never answers holds some of the connections
    for (auto& future : live_stops) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        if (auto const response = future.get(); !wasReset(response)) {
            EXPECT_FALSE(response.did_timeout);
            EXPECT_EQ(200, response.status) << errorOf(response);
        }
    }

    // the deadline ends the rest, whether or not they got a connection
    for (auto& future : dead_stops) {
        ASSERT_EQ(std::future_status::ready, future.wait_for(15s));
        if (auto const response = future.get(); !wasReset(response)) {
            EXPECT_TRUE(response.did_timeout) << errorOf(response);
        }
    }
    EXPECT_GE(std::chrono::steady_clock::now() - start, Deadline - 50ms);
    EXPECT_TRUE(tr::test::waitFor([this]() { return web_->is_idle(); }, 5s));
}

TEST_F(WebTest, shutdownCancelsAllButFetchesToFinish)
{
    // the plain fetch never gets a reply; the announce gets one once the gate opens
    auto gate = ThreadGate{};
    server4_->setHandler([resume = gate.future()](evhttp_request* req) {
        if (evhttp_request_get_uri(req) != "/announce"sv) {
            return;
        }
        resume.wait();
        LoopbackServer::reply(req, HTTP_OK, "OK", "late"sv);
    });

    auto plain = fetchAsync(options("/plain"sv));
    auto opts = options("/announce"sv);
    opts.finish_at_shutdown = true;
    auto announce = fetchAsync(std::move(opts));
    ASSERT_TRUE(tr::test::waitFor([this]() { return !std::empty(server4_->lastRequest().method); }, 5s));

    web_->startShutdown(10s);

    // the shutdown wakes the curl thread rather than waiting out its 1s poll
    ASSERT_EQ(std::future_status::ready, plain.wait_for(500ms));
    auto const response = plain.get();
    EXPECT_FALSE(response.did_connect);
    EXPECT_FALSE(response.did_timeout);

    // a fetch started after shutdown begins is answered as a failure
    auto refused = fetchAsync(options("/refused"sv));
    ASSERT_EQ(std::future_status::ready, refused.wait_for(5s));
    auto const refused_response = refused.get();
    EXPECT_EQ(0, refused_response.status);
    EXPECT_TRUE(refused_response.errmsg);

    // the other runs on until it ends or the deadline comes
    EXPECT_EQ(std::future_status::timeout, announce.wait_for(300ms));
    EXPECT_FALSE(web_->is_idle());

    // and its reply still reaches the caller
    gate.open();
    ASSERT_EQ(std::future_status::ready, announce.wait_for(15s));
    EXPECT_EQ(200, announce.get().status);
}

TEST_F(WebTest, destroyRightAfterFetchDoesNotHang)
{
    // Stress the shutdown path: destroying a tr_web immediately after a
    // fetch completes races the destructor's deadline against the curl
    // thread returning to its condition-variable wait. A lost wakeup there
    // hangs the destructor's join() forever, so this test times out.
    for (auto i = 0; i < 50; ++i) {
        auto web = tr_web::create(mediator_);
        fetch(*web, options());
    }
}

TEST_F(WebTest, redirectBodyBiggerThanRangeDoesNotAbort)
{
    static auto constexpr Body = "0123456789"sv;
    static auto constexpr First = uint64_t{ 0 };
    static auto constexpr Last = uint64_t{ 3 };

    server4_->setHandler([this](evhttp_request* req) {
        if (auto const& path = server4_->lastRequest().uri; path.ends_with("/redirect"sv)) {
            static auto constexpr RedirectBody = "Moved permanently to /bigfile"sv;
            static_assert(std::size(RedirectBody) > Last + 1U - First);
            LoopbackServer::reply(
                req,
                HTTP_MOVEPERM,
                "Moved Permanently",
                RedirectBody,
                { { { "Location", server4_->url("/bigfile") } } });
        } else if (path.ends_with("/bigfile"sv)) {
            auto const range = server4_->lastRequest().headers.at("range");
            auto constexpr Prefix = "bytes="sv;
            if (!range.starts_with(Prefix)) {
                LoopbackServer::reply(req, HTTP_BADREQUEST, "Bad Request", {});
                return;
            }

            auto const range_values = std::string_view{ range }.substr(Prefix.size());
            auto const separator = range_values.find('-');
            if (separator == std::string_view::npos) {
                LoopbackServer::reply(req, HTTP_BADREQUEST, "Bad Request", {});
                return;
            }

            auto first_remainder = std::string_view{};
            auto const first = tr_num_parse<uint64_t>(range_values.substr(0, separator), &first_remainder);
            auto last_remainder = std::string_view{};
            auto const last = tr_num_parse<uint64_t>(range_values.substr(separator + 1U), &last_remainder);
            if (!first || !last || !first_remainder.empty() || !last_remainder.empty() || *last < *first) {
                LoopbackServer::reply(req, HTTP_BADREQUEST, "Bad Request", {});
                return;
            }

            LoopbackServer::reply(req, 206, "Partial Content", Body.substr(*first, *last + 1U - *first));
        } else {
            LoopbackServer::reply(req, HTTP_NOTFOUND, "Not Found", ""sv);
        }
    });

    auto opts = options("/redirect");
    opts.range = std::make_pair(First, Last);

    auto const response = fetch(std::move(opts));
    EXPECT_EQ(206, response.status);
    EXPECT_TRUE(response.did_connect);
    EXPECT_FALSE(response.errmsg) << *response.errmsg;
    EXPECT_EQ(Body.substr(First, Last + 1U - First), response.body);
}

} // namespace
