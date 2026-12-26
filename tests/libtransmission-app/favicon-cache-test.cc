// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef> // size_t
#include <cstdlib> // setenv(), unsetenv()
#include <ctime> // time_t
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
#include <vector>

#ifdef _WIN32
#include <windows.h>
#define setenv(key, value, unused) SetEnvironmentVariableA(key, value)
#define unsetenv(key) SetEnvironmentVariableA(key, nullptr)
#endif

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/env.h>
#include <libtransmission/file-utils.h> // tr_file_save()
#include <libtransmission/file.h> // tr_sys_dir_create()
#include <libtransmission/macros.h> // TR_PROJ_APPNAME
#include <libtransmission/net.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h> // tr_port, tr_torrent_id_t
#include <libtransmission/variant.h>
#include <libtransmission/web-utils.h> // tr_urlParse()
#include <libtransmission/web.h> // tr_web::MaxTotalConnections

#include "libtransmission-app/favicon-cache.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/torrent-list.h"

#include "../libtransmission/loopback-server.h"
#include "test-fixtures.h"
#include "torrent-get-helpers.h"

using namespace std::literals;

namespace
{

// the body that test servers send for an icon
auto constexpr IconData = "icon"sv;

// a test server's handler that sends an icon
void reply_icon(evhttp_request* const req)
{
    tr::test::LoopbackServer::reply(req, HTTP_OK, "OK", IconData);
}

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

            auto task = Task{ .func = std::move(func), .ran = {} };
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

    // Runs the queued tasks. Returns how many ran.
    size_t run_queued()
    {
        auto tasks = std::deque<Task>{};

        {
            auto const lock = std::scoped_lock{ mutex_ };
            std::swap(tasks, tasks_);
        }

        for (auto& task : tasks) {
            run(task);
        }

        return std::size(tasks);
    }

    // Runs the queued tasks and drops any posted later.
    size_t close()
    {
        {
            auto const lock = std::scoped_lock{ mutex_ };
            closed_ = true;
        }

        return run_queued();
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

// Puts an environment variable back as it was, set or unset, when destroyed.
class EnvRestore
{
public:
    explicit EnvRestore(char const* const name)
        : name_{ name }
        , value_{ tr_env_key_exists(name) ? std::optional{ tr_env_get_string(name) } : std::nullopt }
    {
    }

    EnvRestore(EnvRestore const&) = delete;
    EnvRestore(EnvRestore&&) = delete;
    EnvRestore& operator=(EnvRestore const&) = delete;
    EnvRestore& operator=(EnvRestore&&) = delete;

    ~EnvRestore()
    {
        if (value_) {
            setenv(name_, value_->c_str(), 1);
        } else {
            unsetenv(name_);
        }
    }

private:
    char const* const name_;
    std::optional<std::string> const value_;
};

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
        g_ui_queue = nullptr;
    }

    // lists torrent `id` with a tracker at each of `announce_urls`; the other torrents stay listed
    void list(tr_torrent_id_t const id, std::vector<std::string> const& announce_urls)
    {
        auto trackers = tr_variant::Vector{};
        for (auto const& url : announce_urls) {
            trackers.emplace_back(make_tracker(url));
        }

        auto args = make_args(make_list(make_row(id, kv(TR_KEY_trackers, std::move(trackers)))));
        torrents_.update(args, tr::app::TorrentList::Coverage::Partial, now_++);
    }

    // records in `answers_` each site that `cache` answers
    [[nodiscard]] sigslot::scoped_connection record_answers(tr::app::FaviconCache<TestIcon>& cache)
    {
        return cache.site_answered.connect_scoped([this](std::string_view const sitename) { answers_.emplace_back(sitename); });
    }

    // runs UI tasks until `sitename` is answered; false if `timeout` passes first
    [[nodiscard]] bool wait_for_answer(std::string_view const sitename, std::chrono::seconds const timeout = 30s)
    {
        return ui_queue_.run_until(
            [this, sitename] { return std::ranges::find(answers_, sitename) != std::end(answers_); },
            timeout);
    }

    // the variables these tests change, put back after each test
    EnvRestore const restore_ssl_no_verify_{ "TR_CURL_SSL_NO_VERIFY" };
    EnvRestore const restore_http_proxy_{ "http_proxy" };
    EnvRestore const restore_no_proxy_{ "no_proxy" };
    EnvRestore const restore_upper_no_proxy_{ "NO_PROXY" };

    UiQueue ui_queue_;
    std::vector<std::string> answers_;
    tr::app::Prefs prefs_;
    tr::app::TorrentList torrents_{ prefs_ };
    time_t now_ = 1;
};

// the sitename of a tracker at `url`, which `FaviconCache` files its icon under
[[nodiscard]] std::string sitename_of(std::string_view const url)
{
    auto const parsed = tr_urlParse(url);
    return parsed ? std::string{ parsed->sitename } : std::string{};
}

// the test servers listen elsewhere, so no fetch here finds an icon
auto constexpr AnnounceUrl = "http://127.0.0.1:80/announce";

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

namespace
{

// a cache in the sandbox, whose UI tasks run on `g_ui_queue`, and whose fetches time out soon,
// which keeps tests with hanging fetches short
class TestFaviconCache : public tr::app::FaviconCache<TestIcon>
{
public:
    explicit TestFaviconCache(tr::app::TorrentList& torrents)
        : FaviconCache{ torrents,
                        g_cache_dir,
                        [](std::function<void()> task) { g_ui_queue->post(std::move(task)); },
                        [](std::string_view const bytes) { return TestIcon{ .decoded = bytes == IconData }; },
                        std::chrono::seconds{ 1 } }
    {
    }
};

} // namespace

TEST_F(FaviconCacheTest, answersOnUiThreadWhenNoIconFound)
{
    // The curl thread releases each fetch callback after its UI task is gone.
    // Anything the two share is destroyed on the curl thread.
    ui_queue_.wait_for_run = true;

    auto const ui_thread_id = std::this_thread::get_id();
    auto answers = std::vector<std::string>{};
    auto answer_thread_id = std::thread::id{};

    auto cache = TestFaviconCache{ torrents_ };
    auto const connection = cache.site_answered.connect_scoped([&](std::string_view const sitename) {
        answers.emplace_back(sitename);
        answer_thread_id = std::this_thread::get_id();
    });
    list(1, { AnnounceUrl });

    EXPECT_TRUE(ui_queue_.run_until([&answers] { return !std::empty(answers); }, 30s));
    ui_queue_.close();

    EXPECT_EQ(std::vector{ sitename_of(AnnounceUrl) }, answers);
    EXPECT_EQ(ui_thread_id, answer_thread_id);
    EXPECT_FALSE(cache.find(sitename_of(AnnounceUrl)));
}

// a launch doesn't decode the icons it has on disk until a view asks for one
TEST_F(FaviconCacheTest, anIconOnDiskIsDecodedWhenFirstFound)
{
    auto const icons_dir = fmt::format("{:s}/{:s}/favicons", g_cache_dir, TR_PROJ_APPNAME);
    ASSERT_TRUE(tr_sys_dir_create(icons_dir, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_file_save(fmt::format("{:s}/example", icons_dir), IconData));

    auto decodes = 0;
    auto const cache = tr::app::FaviconCache<TestIcon>{
        torrents_,
        g_cache_dir,
        [](std::function<void()> task) { g_ui_queue->post(std::move(task)); },
        [&decodes](std::string_view const bytes) {
            ++decodes;
            return TestIcon{ .decoded = bytes == IconData };
        },
    };
    EXPECT_EQ(0, decodes);

    EXPECT_TRUE(cache.find("example"));
    EXPECT_TRUE(cache.find("example"));
    EXPECT_EQ(1, decodes);

    EXPECT_FALSE(cache.find("elsewhere"));
    EXPECT_EQ(1, decodes);
}

TEST_F(FaviconCacheTest, anIconFileThatIsGoneIsReadOnce)
{
    auto const icons_dir = fmt::format("{:s}/{:s}/favicons", g_cache_dir, TR_PROJ_APPNAME);
    auto const filename = fmt::format("{:s}/example", icons_dir);
    ASSERT_TRUE(tr_sys_dir_create(icons_dir, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_file_save(filename, IconData));
    auto const cache = TestFaviconCache{ torrents_ };

    ASSERT_TRUE(tr_sys_path_remove(filename));
    EXPECT_FALSE(cache.find("example"));

    // back again, but not read again
    ASSERT_TRUE(tr_file_save(filename, IconData));
    EXPECT_FALSE(cache.find("example"));
}

TEST_F(FaviconCacheTest, destroyWhileFetching)
{
    auto cache = std::make_unique<TestFaviconCache>(torrents_);
    auto const recording = record_answers(*cache);
    list(1, { AnnounceUrl });

    // destruction cancels the fetches, which still queue their UI tasks
    cache.reset();

    EXPECT_LT(0U, ui_queue_.close());
    EXPECT_EQ(std::vector<std::string>{}, answers_);
}

TEST_F(FaviconCacheTest, sitesAreMarkedScrapedWhenAnswered)
{
    list(1, { AnnounceUrl });

    // A new cache fetches the listed site unless it is marked scraped.
    // Destroying a cache that is fetching queues its fetches' UI tasks.
    auto const is_marked_scraped = [this] {
        ui_queue_.run_queued();
        {
            auto const cache = TestFaviconCache{ torrents_ };
        }
        return ui_queue_.run_queued() == 0U;
    };

    // quit before the site is answered
    {
        auto const cache = TestFaviconCache{ torrents_ };
    }
    EXPECT_FALSE(is_marked_scraped());

    {
        auto cache = TestFaviconCache{ torrents_ };
        auto const recording = record_answers(cache);
        EXPECT_TRUE(wait_for_answer(sitename_of(AnnounceUrl)));
    }
    EXPECT_TRUE(is_marked_scraped());

    ui_queue_.close();
}

TEST_F(FaviconCacheTest, sitesQueuedForAConnectionAreAnswered)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    // 8 http and 8 https fetches per site; enough sites that both kinds wait
    static auto constexpr NumSites = ((tr_web::MaxTotalConnections - tr_web::MaxHostConnections) / 8U) + 1U;

    auto urls = std::vector<std::string>{};
    auto expected = std::vector<std::string>{};
    for (size_t i = 0; i < NumSites; ++i) {
        expected.emplace_back(sitename_of(urls.emplace_back(fmt::format("http://127.0.0.{:d}:81/announce", i + 1U))));
    }

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);
    list(1, urls);

    EXPECT_TRUE(ui_queue_.run_until([&] { return std::size(answers_) >= std::size(expected); }, 60s));
    ui_queue_.close();

    std::ranges::sort(answers_);
    std::ranges::sort(expected);
    EXPECT_EQ(expected, answers_);
#endif
}

TEST_F(FaviconCacheTest, fetchesWaitingForAConnectionKeepTheirTimeout)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    // Each silent site sends at least 8 fetches that hang until they time out:
    // http and https, 4 suffixes each, on its port. Its port-80 fetches find no server.
    // Without the cache's limits, together they would take every connection that tr_web allows.
    // With them, the http limit binds: this site's http fetches wait behind the silent ones'.
    static auto constexpr NumSilentSites = (tr_web::MaxTotalConnections + 7U) / 8U;
    auto silent_servers = std::deque<SilentServer>{};
    auto silent_urls = std::vector<std::string>{};
    for (size_t i = 0; i < NumSilentSites; ++i) {
        auto const host = fmt::format("127.0.0.{:d}", i + 2U);
        auto const port = silent_servers.emplace_back(*tr_address::from_string(host)).port();
        ASSERT_TRUE(port);
        silent_urls.emplace_back(fmt::format("http://{:s}:{:d}/announce", host, port->host()));
    }

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);
    list(1, silent_urls);

    // This site's fetches wait for the silent ones to time out.
    // A fetch that waited in curl's queue would time out before the first reply, sent after 200 ms.
    // Only that reply waits: the server answers in turn, so 4 waits would delay it to 800 ms.
    auto first_reply = std::once_flag{};
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([&first_reply](evhttp_request* const req) {
        std::call_once(first_reply, [] { std::this_thread::sleep_for(200ms); });
        reply_icon(req);
    });
    auto const icon_url = server->url("/announce");
    list(2, { icon_url });

    auto const sitename = sitename_of(icon_url);
    EXPECT_TRUE(wait_for_answer(sitename));
    EXPECT_TRUE(cache.find(sitename));
    ui_queue_.close();
#endif
}

TEST_F(FaviconCacheTest, fetchesWaitingForAProxyConnectionKeepTheirTimeout)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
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
    proxy->setHandler([&first_reply, icon_host = icon_host](evhttp_request* const req) {
        if (auto const* const host = evhttp_request_get_host(req); host != nullptr && host == icon_host) {
            std::call_once(first_reply, [] { std::this_thread::sleep_for(200ms); });
            reply_icon(req);
        }
    });
    // a no_proxy that covers loopback would bypass the proxy
    setenv("http_proxy", proxy->url("").c_str(), 1);
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    auto silent_urls = std::vector<std::string>{};
    for (size_t i = 0; i < NumSilentSites; ++i) {
        silent_urls.emplace_back(fmt::format("http://127.0.0.{:d}:81/announce", i + 2U));
    }

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);
    list(1, silent_urls);
    auto const icon_url = fmt::format("http://{:s}:81/announce", icon_host);
    list(2, { icon_url });

    auto const sitename = sitename_of(icon_url);
    EXPECT_TRUE(wait_for_answer(sitename));
    EXPECT_TRUE(cache.find(sitename));
    ui_queue_.close();
#endif
}

TEST_F(FaviconCacheTest, fetchesTheSitesOfListedTrackers)
{
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler(reply_icon);
    auto const announce_url = server->url("/announce");
    auto const sitename = sitename_of(announce_url);

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);

    // a torrent without trackers, then the same torrent with one
    list(1, {});
    list(1, { announce_url });

    EXPECT_TRUE(wait_for_answer(sitename));
    ui_queue_.close();

    EXPECT_EQ(std::vector{ sitename }, answers_);
    EXPECT_TRUE(cache.find(sitename));
}

TEST_F(FaviconCacheTest, fetchesTheSitesListedBeforeConstruction)
{
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler(reply_icon);
    auto const announce_url = server->url("/announce");
    auto const sitename = sitename_of(announce_url);
    list(1, { announce_url });

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);

    EXPECT_TRUE(wait_for_answer(sitename));
    ui_queue_.close();

    EXPECT_EQ(std::vector{ sitename }, answers_);
    EXPECT_TRUE(cache.find(sitename));
}

TEST_F(FaviconCacheTest, fetchesASiteFromTheFirstTrackerListedOnIt)
{
    // two trackers on one site; only the second one's host has an icon
    auto first = tr::test::LoopbackServer::create();
    ASSERT_TRUE(first);
    auto second = tr::test::LoopbackServer::create();
    ASSERT_TRUE(second);
    second->setHandler(reply_icon);
    auto const first_url = first->url("/announce");
    auto const second_url = second->url("/announce");
    auto const sitename = sitename_of(first_url);
    ASSERT_EQ(sitename, sitename_of(second_url));

    auto cache = TestFaviconCache{ torrents_ };
    auto const recording = record_answers(cache);
    list(1, { first_url });
    list(2, { second_url });

    // the site's one fetch, from the first tracker's host
    EXPECT_TRUE(wait_for_answer(sitename));
    ui_queue_.close();

    EXPECT_EQ(std::vector{ sitename }, answers_);
    EXPECT_FALSE(cache.find(sitename));
}
