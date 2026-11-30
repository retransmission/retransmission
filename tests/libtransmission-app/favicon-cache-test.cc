// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t
#include <cstdlib> // setenv(), unsetenv()
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#define setenv(key, value, unused) SetEnvironmentVariableA(key, value)
#define unsetenv(key) SetEnvironmentVariableA(key, nullptr)
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <libtransmission/net.h>
#include <libtransmission/types.h> // tr_port
#include <libtransmission/utils.h> // tr_lib_init()
#include <libtransmission/web.h> // tr_web::MaxTotalConnections

#include "libtransmission-app/favicon-cache.h"

#include "../libtransmission/loopback-server.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace
{

// the body that test servers send for an icon
auto constexpr IconData = "icon"sv;

// only IconData decodes; a default-constructed one is the no-icon placeholder
struct TestIcon {
    bool decoded = false;

    explicit constexpr operator bool() const noexcept
    {
        return decoded;
    }
};

// Stands in for the UI thread's event loop.
class UiQueue
{
public:
    // When set, post() returns only after the UI thread has run and destroyed the task.
    bool wait_for_run = false;

    void post(std::function<void()> func)
    {
        auto ran = std::future<void>{};

        {
            auto const lock = std::scoped_lock{ mutex_ };
            if (closed_) {
                return;
            }

            auto task = Task{ std::move(func), {} };
            if (wait_for_run) {
                ran = task.ran.get_future();
            }
            tasks_.emplace_back(std::move(task));
        }

        cv_.notify_one();

        if (ran.valid()) {
            ran.wait();
        }
    }

    // Runs tasks until `done()` holds. Returns false if `timeout` passes first.
    [[nodiscard]] bool run_until(std::function<bool()> const& done, std::chrono::seconds const timeout)
    {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (!done()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            run_one(100ms);
        }
        return true;
    }

    // Runs the queued tasks and drops any posted later.
    size_t close()
    {
        auto tasks = std::deque<Task>{};

        {
            auto const lock = std::scoped_lock{ mutex_ };
            closed_ = true;
            std::swap(tasks, tasks_);
        }

        for (auto& task : tasks) {
            run(task);
        }

        return std::size(tasks);
    }

private:
    struct Task {
        std::function<void()> func;
        std::promise<void> ran;
    };

    void run_one(std::chrono::milliseconds const timeout)
    {
        auto task = Task{};

        {
            auto lock = std::unique_lock{ mutex_ };
            if (!cv_.wait_for(lock, timeout, [this] { return !std::empty(tasks_); })) {
                return;
            }

            task = std::move(tasks_.front());
            tasks_.pop_front();
        }

        run(task);
    }

    static void run(Task& task)
    {
        task.func();
        task.func = {};
        task.ran.set_value();
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    bool closed_ = false;
};

std::string g_cache_dir;
UiQueue* g_ui_queue = nullptr;

class FaviconCacheTest : public SandboxedTest
{
protected:
    void SetUp() override
    {
        g_cache_dir = sandbox_dir();
        g_ui_queue = &ui_queue_;

        // No test site speaks TLS. Verifying would load the CA certs for each https fetch.
        // That runs on the curl thread and can take seconds, stalling every other fetch.
        setenv("TR_CURL_SSL_NO_VERIFY", "1", 1);
    }

    void TearDown() override
    {
        unsetenv("TR_CURL_SSL_NO_VERIFY");
        unsetenv("http_proxy");
        g_ui_queue = nullptr;
    }

    UiQueue ui_queue_;
};

// the test servers listen elsewhere, so no fetch here finds an icon
auto constexpr AnnounceUrl = "http://127.0.0.1:80/announce"sv;

// Never accepts a connection, so its fetches hang until they time out.
// The kernel still completes each handshake, so each fetch holds a connection.
class SilentServer
{
public:
    explicit SilentServer(tr_address const& address)
        : fd_{ tr_netBindTCP(address, {}, true) }
    {
    }

    SilentServer(SilentServer const&) = delete;
    SilentServer(SilentServer&&) = delete;
    SilentServer& operator=(SilentServer const&) = delete;
    SilentServer& operator=(SilentServer&&) = delete;

    ~SilentServer()
    {
        if (is_valid_socket(fd_)) {
            tr_net_close_socket(fd_);
        }
    }

    [[nodiscard]] std::optional<tr_port> port() const
    {
        auto ss = sockaddr_storage{};
        auto sslen = socklen_t{ sizeof(ss) };
        if (!is_valid_socket(fd_) || getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &sslen) != 0) {
            return {};
        }

        auto const socket_address = tr_socket_address::from_sockaddr(reinterpret_cast<sockaddr const*>(&ss));
        if (!socket_address) {
            return {};
        }

        return socket_address->port();
    }

private:
    tr_socket_t const fd_;
};

} // namespace

namespace tr::app
{

template<>
TestIcon FaviconCache<TestIcon>::create_from_file(std::string_view /*filename*/) const
{
    return { .decoded = true };
}

template<>
TestIcon FaviconCache<TestIcon>::create_from_data(void const* const data, size_t const datalen) const
{
    return { .decoded = std::string_view{ static_cast<char const*>(data), datalen } == IconData };
}

template<>
std::string FaviconCache<TestIcon>::app_cache_dir() const
{
    return g_cache_dir;
}

template<>
void FaviconCache<TestIcon>::add_to_ui_thread(std::function<void()> idlefunc)
{
    g_ui_queue->post(std::move(idlefunc));
}

// keeps tests with hanging fetches short
template<>
constexpr std::chrono::seconds FaviconCache<TestIcon>::fetch_timeout() noexcept
{
    return std::chrono::seconds{ 1 };
}

} // namespace tr::app

TEST_F(FaviconCacheTest, callbackRunsOnUiThreadWhenNoIconFound)
{
    // The curl thread releases each fetch callback after its UI task is gone.
    // Anything the two share is destroyed on the curl thread.
    ui_queue_.wait_for_run = true;

    auto const ui_thread_id = std::this_thread::get_id();
    auto n_calls = 0;
    auto callback_thread_id = std::thread::id{};
    auto got_icon = true;

    auto cache = tr::app::FaviconCache<TestIcon>{};
    cache.load(AnnounceUrl, [&](TestIcon const* const icon) {
        ++n_calls;
        callback_thread_id = std::this_thread::get_id();
        got_icon = icon != nullptr;
    });

    EXPECT_TRUE(ui_queue_.run_until([&n_calls] { return n_calls > 0; }, 30s));
    ui_queue_.close();

    EXPECT_EQ(1, n_calls);
    EXPECT_EQ(ui_thread_id, callback_thread_id);
    EXPECT_FALSE(got_icon);
}

TEST_F(FaviconCacheTest, loadWhileFetchingWaitsForTheAnswer)
{
    // two trackers on one site
    static auto constexpr Urls = std::array{ AnnounceUrl, "udp://127.0.0.1:80/announce"sv };

    auto const ui_thread_id = std::this_thread::get_id();
    auto n_calls = std::array<int, std::size(Urls)>{};
    auto callback_thread_ids = std::array<std::thread::id, std::size(Urls)>{};
    auto got_icon = std::array<bool, std::size(Urls)>{};

    auto cache = tr::app::FaviconCache<TestIcon>{};
    for (size_t i = 0; i < std::size(Urls); ++i) {
        cache.load(Urls[i], [&, i](TestIcon const* const icon) {
            ++n_calls[i];
            callback_thread_ids[i] = std::this_thread::get_id();
            got_icon[i] = icon != nullptr;
        });
    }

    // no fetch has been answered yet
    EXPECT_EQ(decltype(n_calls){}, n_calls);

    EXPECT_TRUE(ui_queue_.run_until([&n_calls] { return std::ranges::count(n_calls, 0) == 0; }, 30s));
    ui_queue_.close();

    auto expected_calls = decltype(n_calls){};
    expected_calls.fill(1);
    EXPECT_EQ(expected_calls, n_calls);
    auto expected_thread_ids = decltype(callback_thread_ids){};
    expected_thread_ids.fill(ui_thread_id);
    EXPECT_EQ(expected_thread_ids, callback_thread_ids);
    EXPECT_EQ(decltype(got_icon){}, got_icon);
}

TEST_F(FaviconCacheTest, destroyWhileFetching)
{
    auto n_calls = 0;
    auto cache = std::make_unique<tr::app::FaviconCache<TestIcon>>();
    cache->load(AnnounceUrl, [&n_calls](TestIcon const* /*icon*/) { ++n_calls; });

    // destruction cancels the fetches, which still queue their UI tasks
    cache.reset();

    EXPECT_LT(0U, ui_queue_.close());
    EXPECT_EQ(0, n_calls);
}

TEST_F(FaviconCacheTest, sitesAreMarkedScrapedWhenAnswered)
{
    // a new cache answers a site marked scraped at once, with its placeholder
    auto const is_marked_scraped = [] {
        auto answered = false;
        auto cache = tr::app::FaviconCache<TestIcon>{};
        cache.load(AnnounceUrl, [&answered](TestIcon const* /*icon*/) { answered = true; });
        return answered;
    };

    // quit before the site is answered
    auto cache = std::make_unique<tr::app::FaviconCache<TestIcon>>();
    cache->load(AnnounceUrl, [](TestIcon const* /*icon*/) {});
    cache.reset();
    EXPECT_FALSE(is_marked_scraped());

    auto answered = false;
    cache = std::make_unique<tr::app::FaviconCache<TestIcon>>();
    cache->load(AnnounceUrl, [&answered](TestIcon const* /*icon*/) { answered = true; });
    EXPECT_TRUE(ui_queue_.run_until([&answered] { return answered; }, 30s));
    EXPECT_TRUE(is_marked_scraped());

    ui_queue_.close();
}

TEST_F(FaviconCacheTest, sitesQueuedForAConnectionAreAnswered)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    // 8 http and 8 https fetches per site; enough sites that both kinds wait
    static auto constexpr NumSites = (tr_web::MaxTotalConnections - tr_web::MaxHostConnections) / 8U + 1U;

    auto n_calls = std::array<int, NumSites>{};
    auto cache = tr::app::FaviconCache<TestIcon>{};
    for (size_t i = 0; i < NumSites; ++i) {
        cache.load(fmt::format("http://127.0.0.{:d}:81/announce", i + 1U), [&n_calls, i](TestIcon const* /*icon*/) {
            ++n_calls[i];
        });
    }

    EXPECT_TRUE(ui_queue_.run_until([&n_calls] { return std::ranges::count(n_calls, 0) == 0; }, 60s));
    ui_queue_.close();

    auto expected = decltype(n_calls){};
    expected.fill(1);
    EXPECT_EQ(expected, n_calls);
#endif
}

TEST_F(FaviconCacheTest, fetchesWaitingForAConnectionKeepTheirTimeout)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    tr_lib_init(); // sockets need it on Windows

    auto answered = false;
    auto got_icon = false;

    // Each silent site sends at least 8 fetches that hang until they time out:
    // http and https, 4 suffixes each, on its port. Its port-80 fetches find no server.
    // Without the cache's limits, together they would take every connection that tr_web allows.
    // With them, only the http limit binds: this site's http fetches wait behind the silent ones'.
    static auto constexpr NumSilentSites = (tr_web::MaxTotalConnections + 7U) / 8U;
    auto silent_servers = std::deque<SilentServer>{};
    auto cache = tr::app::FaviconCache<TestIcon>{};
    for (size_t i = 0; i < NumSilentSites; ++i) {
        auto const host = fmt::format("127.0.0.{:d}", i + 2U);
        auto const port = silent_servers.emplace_back(*tr_address::from_string(host)).port();
        ASSERT_TRUE(port);
        cache.load(fmt::format("http://{:s}:{:d}/announce", host, port->host()), [](TestIcon const* /*icon*/) {});
    }

    // This site's fetches wait for the silent ones to time out.
    // A fetch that waited in curl's queue would time out before the first reply, sent after 200 ms.
    // Only that reply waits: the server answers in turn, so 4 waits would delay it to 800 ms.
    auto first_reply = std::once_flag{};
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([&first_reply](evhttp_request* const req) {
        std::call_once(first_reply, [] { std::this_thread::sleep_for(200ms); });
        tr::test::LoopbackServer::reply(req, HTTP_OK, "OK", IconData);
    });
    cache.load(server->url("/announce"), [&](TestIcon const* const icon) {
        answered = true;
        got_icon = icon != nullptr;
    });

    EXPECT_TRUE(ui_queue_.run_until([&answered] { return answered; }, 30s));
    EXPECT_TRUE(got_icon);
    ui_queue_.close();
#endif
}

TEST_F(FaviconCacheTest, fetchesWaitingForAProxyConnectionKeepTheirTimeout)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    tr_lib_init(); // sockets need it on Windows

    // Each silent site sends 8 plain-http fetches through the proxy: 4 suffixes on each of its 2 ports.
    // Together they need every connection that curl allows the proxy.
    // Their https fetches skip the proxy and find no server.
    static auto constexpr NumSilentSites = (tr_web::MaxHostConnections + 7U) / 8U;
    auto const icon_host = fmt::format("127.0.0.{:d}", NumSilentSites + 2U);

    // The proxy never answers the silent sites, so their fetches hold its connections until they time out.
    // A fetch that waited in curl's queue would time out before the icon host's first reply, sent after 200 ms.
    // Only that reply waits. The proxy answers in turn, so waits would add up past the timeout.
    auto first_reply = std::once_flag{};
    auto proxy = tr::test::LoopbackServer::create();
    ASSERT_TRUE(proxy);
    proxy->setHandler([&first_reply, icon_host](evhttp_request* const req) {
        if (auto const* const host = evhttp_request_get_host(req); host != nullptr && host == icon_host) {
            std::call_once(first_reply, [] { std::this_thread::sleep_for(200ms); });
            tr::test::LoopbackServer::reply(req, HTTP_OK, "OK", IconData);
        }
    });
    // a no_proxy that covers loopback would bypass the proxy
    setenv("http_proxy", proxy->url("").c_str(), 1);
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    auto cache = tr::app::FaviconCache<TestIcon>{};
    for (size_t i = 0; i < NumSilentSites; ++i) {
        cache.load(fmt::format("http://127.0.0.{:d}:81/announce", i + 2U), [](TestIcon const* /*icon*/) {});
    }

    auto answered = false;
    auto got_icon = false;
    cache.load(fmt::format("http://{:s}:81/announce", icon_host), [&](TestIcon const* const icon) {
        answered = true;
        got_icon = icon != nullptr;
    });

    EXPECT_TRUE(ui_queue_.run_until([&answered] { return answered; }, 30s));
    EXPECT_TRUE(got_icon);
    ui_queue_.close();
#endif
}
