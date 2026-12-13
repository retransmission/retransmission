// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <libtransmission/ip-cache.h>
#include <libtransmission/log.h>
#include <libtransmission/net.h>
#include <libtransmission/timer.h>
#include <libtransmission/web.h>

#include "fake-timer.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace
{
class IPCacheTest : public ::tr::test::TransmissionTest
{
protected:
    class MockMediator : public tr_ip_cache::Mediator
    {
    public:
        [[nodiscard]] tr::TimerMaker& timer_maker() override
        {
            return timer_maker_;
        }

    private:
        tr::test::FakeTimerMaker timer_maker_;
    };

    void TearDown() override
    {
        if (ip_cache_) {
            ip_cache_->try_shutdown();
        }
        ::testing::Test::TearDown();
    }

    // To be created within the test body
    std::shared_ptr<tr_ip_cache> ip_cache_;
};
} // namespace

TEST_F(IPCacheTest, bindAddr)
{
    static constexpr auto AddrTests = std::array{
        std::to_array<std::pair<std::string_view, std::string_view>>({
            { "8.8.8.8"sv, "8.8.8.8"sv },
            { "192.168.133.133"sv, "192.168.133.133"sv },
            { "2001:1890:1112:1::20"sv, "0.0.0.0"sv },
            { "asdasd"sv, "0.0.0.0"sv },
        }) /* IPv4 */,
        std::to_array<std::pair<std::string_view, std::string_view>>({
            { "fd12:3456:789a:1::1"sv, "fd12:3456:789a:1::1"sv },
            { "192.168.133.133"sv, "::"sv },
            { "2001:1890:1112:1::20"sv, "2001:1890:1112:1::20"sv },
            { "asdasd"sv, "::"sv },
        }) /* IPv6 */
    };
    static_assert(TR_AF_INET == 0);
    static_assert(TR_AF_INET6 == 1);
    static_assert(NUM_TR_AF_INET_TYPES == 2);

    struct LocalMockMediator final : public MockMediator {
        [[nodiscard]] std::string_view settings_bind_addr(tr_address_type type) override
        {
            return AddrTests[type][j_].first;
        }

        std::size_t j_{};
    };

    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    for (std::size_t i = 0; i < NUM_TR_AF_INET_TYPES; ++i) {
        mediator.j_ = 0;
        for (std::size_t& j = mediator.j_; j < std::size(AddrTests[i]); ++j) {
            auto const addr = ip_cache_->bind_addr(static_cast<tr_address_type>(i));
            EXPECT_EQ(addr.display_name(), AddrTests[i][j].second);
        }
    }
}

TEST_F(IPCacheTest, setGlobalAddr)
{
    static auto constexpr AddrStr = std::array{
        "8.8.8.8"sv, "192.168.133.133"sv, "172.16.241.133"sv, "2001:1890:1112:1::20"sv, "fd12:3456:789a:1::1"sv,
    };
    static auto constexpr AddrTests = std::array{ true, false, false, true, true };
    static_assert(TR_AF_INET == 0);
    static_assert(TR_AF_INET6 == 1);
    static_assert(NUM_TR_AF_INET_TYPES == 2);
    static_assert(std::size(AddrStr) == std::size(AddrTests));

    auto mediator = MockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    for (std::size_t i = 0; i < std::size(AddrStr); ++i) {
        auto const addr = tr_address::from_string(AddrStr[i]);
        ASSERT_TRUE(addr.has_value());
        EXPECT_EQ(ip_cache_->set_global_addr(*addr), AddrTests[i]) << AddrStr[i];
        if (auto const val = ip_cache_->global_addr(addr->type); val && AddrTests[i]) {
            EXPECT_EQ(val->display_name(), AddrStr[i]);
        }
    }
}

TEST_F(IPCacheTest, globalSourceIPv4)
{
    struct LocalMockMediator final : public MockMediator {
        [[nodiscard]] std::string_view settings_bind_addr(tr_address_type /* type */) override
        {
            return "0.0.0.0"sv;
        }
    };
    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    ip_cache_->update_source_addr(TR_AF_INET);
    auto const addr = ip_cache_->source_addr(TR_AF_INET);
    EXPECT_EQ(addr.has_value(), ip_cache_->has_source_addr(TR_AF_INET));
    if (!addr) {
        GTEST_SKIP() << "globalSourceIPv4 did not return an address, either:\n"
                     << "1. globalSourceIPv4 is broken\n"
                     << "2. Your system does not support IPv4\n"
                     << "3. You don't have an IPv4 address to your interface";
    }
    EXPECT_TRUE(addr->is_ipv4());
}

TEST_F(IPCacheTest, globalSourceIPv6)
{
    struct LocalMockMediator final : public MockMediator {
        [[nodiscard]] std::string_view settings_bind_addr(tr_address_type /* type */) override
        {
            return "::"sv;
        }
    };
    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    ip_cache_->update_source_addr(TR_AF_INET6);
    auto const addr = ip_cache_->source_addr(TR_AF_INET6);
    EXPECT_EQ(addr.has_value(), ip_cache_->has_source_addr(TR_AF_INET6));
    if (!addr) {
        GTEST_SKIP() << "globalSourceIPv6 did not return an address, either:\n"
                     << "1. globalSourceIPv6 is broken\n"
                     << "2. Your system does not support IPv6\n"
                     << "3. You don't have an IPv6 address to your interface";
    }
    EXPECT_TRUE(addr->is_ipv6());
}

TEST_F(IPCacheTest, blockedBindingHasNoSourceAddress)
{
    struct LocalMockMediator final : public MockMediator {
        [[nodiscard]] std::string_view settings_bind_addr(tr_address_type /* type */) override
        {
            return "0.0.0.0"sv;
        }

        [[nodiscard]] std::string_view settings_bind_interface() override
        {
            return bind_interface_;
        }

        std::string_view bind_interface_;
    };
    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    // the unbound probe must work, or the blocked one proves nothing
    ip_cache_->update_source_addr(TR_AF_INET);
    if (!ip_cache_->source_addr(TR_AF_INET)) {
        GTEST_SKIP() << "no IPv4 source address on this machine";
    }

    auto const old_level = tr_logGetLevel();
    tr_logSetLevel(TR_LOG_ERROR);
    tr_logSetQueueEnabled(true);
    tr_logClearQueue();

    // a refused interface binding must not fall back to the default route
    mediator.bind_interface_ = "blocked"sv;
    ip_cache_->invalidate(TR_AF_INET);
    ip_cache_->update_source_addr(TR_AF_INET);
    EXPECT_FALSE(ip_cache_->source_addr(TR_AF_INET));

    // with neither protocol probed successfully, the session's own report of
    // the binding stands in for an error on every retry
    ip_cache_->update_source_addr(TR_AF_INET6);
    EXPECT_FALSE(ip_cache_->source_addr(TR_AF_INET6));
    for (auto const& msg : tr_logGetQueue()) {
        ADD_FAILURE() << msg.message;
    }

    tr_logSetQueueEnabled(false);
    tr_logClearQueue();
    tr_logSetLevel(old_level);
}

TEST_F(IPCacheTest, onResponseIPQuery)
{
    static auto constexpr AddrStr = std::array{
        "8.8.8.8"sv,      "192.168.133.133"sv,      "172.16.241.133"sv, "2001:1890:1112:1::20"sv, "fd12:3456:789a:1::1"sv,
        "91.121.74.28"sv, "2001:1890:1112:1::20"sv,
    };
    static auto constexpr AddrTests = std::array{
        std::array{ true, false, false, false, false, true, false /* IPv4 */ },
        std::array{ false, false, false, true, true, false, true /* IPv6 */ },
    };
    static_assert(TR_AF_INET == 0);
    static_assert(TR_AF_INET6 == 1);
    static_assert(NUM_TR_AF_INET_TYPES == 2);
    static_assert(std::size(AddrStr) == std::size(AddrTests[TR_AF_INET]));
    static_assert(std::size(AddrStr) == std::size(AddrTests[TR_AF_INET6]));

    struct LocalMockMediator final : public MockMediator {
        void fetch(tr_web::FetchOptions&& options) override // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
        {
            auto response = tr_web::FetchResponse{
                .request_url = options.url,
                .errmsg = {},
                .status = http_code,
                .headers = {},
                .body = std::string{ AddrStr[k_] },
                .primary_ip = std::string{},
                .did_connect = true,
                .did_timeout = false,
                .user_data = options.done_func_user_data,
            };
            options.done_func(response);
        }

        [[nodiscard]] std::span<std::string const> settings_ip_endpoint(tr_address_type /*type*/) noexcept override
        {
            return ip_endpoints;
        }

        std::size_t address_type{};
        long http_code{};
        std::size_t k_{};

        std::array<std::string, 1U> const ip_endpoints = { { "dummy url"s } };
    };

    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    mediator.address_type = 0;
    for (std::size_t& i = mediator.address_type; i < NUM_TR_AF_INET_TYPES; ++i) {
        // https://developer.mozilla.org/en-US/docs/Web/HTTP/Status
        mediator.http_code = 100;
        for (long& j = mediator.http_code; j <= 599; ++j) {
            mediator.k_ = 0;
            for (std::size_t& k = mediator.k_; k < std::size(AddrStr); ++k) {
                auto const type = static_cast<tr_address_type>(i);

                ip_cache_->update_global_addr(type);

                auto const global_addr = ip_cache_->global_addr(type);
                EXPECT_EQ(!!global_addr, j == 200 /* HTTP_OK */ && AddrTests[i][k])
                    << "i = " << i << ", j = "sv << j << ", addr = "sv << AddrStr[k];
                if (global_addr) {
                    EXPECT_EQ(global_addr->display_name(), AddrStr[k]);
                }
            }
        }
    }
}

TEST_F(IPCacheTest, invalidateForgetsAddressesAndIgnoresStaleResponse)
{
    // fetch() parks the callback so the test decides when each probe answers
    struct LocalMockMediator final : public MockMediator {
        void fetch(tr_web::FetchOptions&& options) override // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
        {
            pending.emplace_back(std::move(options.done_func));
        }

        [[nodiscard]] std::span<std::string const> settings_ip_endpoint(tr_address_type /*type*/) noexcept override
        {
            return ip_endpoints;
        }

        std::vector<tr_web::FetchDoneFunc> pending;
        std::vector<std::string> ip_endpoints = { "https://ip.example.invalid/" };
    };

    auto const respond = [](tr_web::FetchDoneFunc const& done, std::string_view body) {
        auto const response = tr_web::FetchResponse{
            .request_url = {},
            .errmsg = {},
            .status = 200,
            .headers = {},
            .body = std::string{ body },
            .primary_ip = std::string{},
            .did_connect = true,
            .did_timeout = false,
            .user_data = nullptr,
        };
        done(response);
    };

    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    // cache an address, then start a probe that stays in flight
    EXPECT_TRUE(ip_cache_->set_global_addr(*tr_address::from_string("8.8.8.8"sv)));
    ip_cache_->update_global_addr(TR_AF_INET);
    ASSERT_EQ(1U, std::size(mediator.pending));
    EXPECT_TRUE(ip_cache_->global_addr(TR_AF_INET));

    // a binding change forgets the cached address and abandons the probe
    ip_cache_->invalidate(TR_AF_INET);
    EXPECT_FALSE(ip_cache_->global_addr(TR_AF_INET));

    // the abandoned probe's reply must not refill the cache
    respond(mediator.pending[0], "1.1.1.1"sv);
    EXPECT_FALSE(ip_cache_->global_addr(TR_AF_INET));

    // a new probe can start right away, and its reply is cached
    ip_cache_->update_global_addr(TR_AF_INET);
    ASSERT_EQ(2U, std::size(mediator.pending));
    respond(mediator.pending[1], "1.1.1.1"sv);
    ASSERT_TRUE(ip_cache_->global_addr(TR_AF_INET));
    EXPECT_EQ("1.1.1.1"sv, ip_cache_->global_addr(TR_AF_INET)->display_name());
}

TEST_F(IPCacheTest, refusedQueriesEndFallbackChain)
{
    // Like tr_web once shutdown has begun: refused fetches fail at once
    struct LocalMockMediator final : public MockMediator {
        void fetch(tr_web::FetchOptions&& options) override // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
        {
            ++fetch_count;
            options.done_func(
                tr_web::FetchResponse{
                    .request_url = options.url,
                    .errmsg = {},
                    .status = 0,
                    .headers = {},
                    .body = {},
                    .primary_ip = {},
                    .did_connect = false,
                    .did_timeout = false,
                    .user_data = options.done_func_user_data,
                });
        }

        [[nodiscard]] std::span<std::string const> settings_ip_endpoint(tr_address_type /*type*/) noexcept override
        {
            return ip_endpoints;
        }

        std::size_t fetch_count = 0U;

        std::array<std::string, 2U> const ip_endpoints = { { "first url"s, "second url"s } };
    };

    auto mediator = LocalMockMediator{};
    ip_cache_ = tr_ip_cache::create(mediator);

    ip_cache_->update_global_addr(TR_AF_INET);
    EXPECT_EQ(mediator.fetch_count, 2U); // both endpoints tried, then the chain ends
    EXPECT_TRUE(ip_cache_->try_shutdown());
}
