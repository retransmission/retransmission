// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef> // size_t
#include <cstdlib> // setenv(), unsetenv()
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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
#include <libtransmission/quark.h>
#include <libtransmission/transmission.h> // tr_sessionInit()
#include <libtransmission/types.h> // tr_torrent_id_t
#include <libtransmission/variant.h>
#include <libtransmission/web-utils.h> // tr_urlParse()
#include <libtransmission/web.h> // tr_web::MaxHostConnections

#include "libtransmission-app/favicon-cache.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-list.h"

#include "../libtransmission/loopback-server.h"
#include "session-fixtures.h"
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

// a cache in `user_cache_dir` whose fetches time out soon, which keeps tests with hanging fetches short
class TestFaviconCache : public tr::app::FaviconCache<TestIcon>
{
public:
    TestFaviconCache(tr::app::Session& session, std::string_view const user_cache_dir)
        : FaviconCache{ session,
                        user_cache_dir,
                        [](std::string_view const bytes) { return TestIcon{ .decoded = bytes == IconData }; },
                        std::chrono::seconds{ 1 } }
    {
    }
};

// The Session isn't started, so its fetches go out directly, as with a daemon.
class FaviconCacheTest
    : public SandboxedTest
    , public SessionUnderTest<>
{
protected:
    void SetUp() override
    {
        // No test site speaks TLS. Verifying would load the CA certs for each https fetch.
        // That runs on the curl thread and can take seconds, stalling every other fetch.
        setenv("TR_CURL_SSL_NO_VERIFY", "1", 1);
    }

    // lists torrent `id` with a tracker at each of `announce_urls`; the other torrents stay listed
    void list(tr_torrent_id_t const id, std::vector<std::string> const& announce_urls)
    {
        auto trackers = tr_variant::Vector{};
        for (auto const& url : announce_urls) {
            trackers.emplace_back(make_tracker(url));
        }

        auto args = make_args(make_list(make_row(id, kv(TR_KEY_trackers, std::move(trackers)))));
        session_.torrents().update(args, tr::app::TorrentList::Coverage::Partial);
    }

    // records in `answers_` each site that `cache` answers
    [[nodiscard]] sigslot::scoped_connection record_answers(tr::app::FaviconCache<TestIcon>& cache)
    {
        return cache.site_answered.connect_scoped([this](std::string_view const sitename) { answers_.emplace_back(sitename); });
    }

    // pumps the UI loop until `sitename` is answered; false if `timeout` passes first
    [[nodiscard]] bool wait_for_answer(std::string_view const sitename, std::chrono::seconds const timeout = 30s)
    {
        return loop_.pump_until(
            [this, sitename] { return std::ranges::find(answers_, sitename) != std::end(answers_); },
            timeout);
    }

    // the variables these tests change, put back after each test
    EnvRestore const restore_ssl_no_verify_{ "TR_CURL_SSL_NO_VERIFY" };
    EnvRestore const restore_http_proxy_{ "http_proxy" };
    EnvRestore const restore_https_proxy_{ "https_proxy" };
    EnvRestore const restore_no_proxy_{ "no_proxy" };
    EnvRestore const restore_upper_no_proxy_{ "NO_PROXY" };

    std::vector<std::string> answers_;
};

// the sitename of a tracker at `url`, which `FaviconCache` files its icon under
[[nodiscard]] std::string sitename_of(std::string_view const url)
{
    auto const parsed = tr_urlParse(url);
    return parsed ? std::string{ parsed->sitename } : std::string{};
}

// the test servers listen elsewhere, so no direct fetch here finds an icon
auto constexpr AnnounceUrl = "http://127.0.0.1:80/announce";

} // namespace

TEST_F(FaviconCacheTest, answersWhenNoIconIsFound)
{
    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    list(1, { AnnounceUrl });

    EXPECT_TRUE(wait_for_answer(sitename_of(AnnounceUrl)));
    loop_.drain();

    EXPECT_EQ(std::vector{ sitename_of(AnnounceUrl) }, answers_);
    EXPECT_FALSE(cache.find(sitename_of(AnnounceUrl)));
}

// a launch doesn't decode the icons it has on disk until a view asks for one
TEST_F(FaviconCacheTest, anIconOnDiskIsDecodedWhenFirstFound)
{
    auto const icons_dir = fmt::format("{:s}/{:s}/favicons", sandbox_dir(), TR_PROJ_APPNAME);
    ASSERT_TRUE(tr_sys_dir_create(icons_dir, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_file_save(fmt::format("{:s}/example", icons_dir), IconData));

    auto decodes = 0;
    auto const cache = tr::app::FaviconCache<TestIcon>{
        session_,
        sandbox_dir(),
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
    auto const icons_dir = fmt::format("{:s}/{:s}/favicons", sandbox_dir(), TR_PROJ_APPNAME);
    auto const filename = fmt::format("{:s}/example", icons_dir);
    ASSERT_TRUE(tr_sys_dir_create(icons_dir, TR_SYS_DIR_CREATE_PARENTS, 0700));
    ASSERT_TRUE(tr_file_save(filename, IconData));
    auto const cache = TestFaviconCache{ session_, sandbox_dir() };

    ASSERT_TRUE(tr_sys_path_remove(filename));
    EXPECT_FALSE(cache.find("example"));

    // back again, but not read again
    ASSERT_TRUE(tr_file_save(filename, IconData));
    EXPECT_FALSE(cache.find("example"));
}

TEST_F(FaviconCacheTest, destroyWhileFetching)
{
    auto cache = std::make_unique<TestFaviconCache>(session_, sandbox_dir());
    auto const recording = record_answers(*cache);
    list(1, { AnnounceUrl });

    // the fetch outlives the cache, and its reply finds nobody
    cache.reset();

    loop_.drain();
    EXPECT_EQ(std::vector<std::string>{}, answers_);
}

TEST_F(FaviconCacheTest, anAnsweredSiteIsNotAskedAgain)
{
    auto n_requests = std::atomic<int>{ 0 };
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([&n_requests](evhttp_request* const req) {
        ++n_requests;
        tr::test::LoopbackServer::reply(req, HTTP_NOTFOUND, "Not Found", {});
    });
    auto const announce_url = server->url("/announce");
    list(1, { announce_url });

    // quit before the site is answered
    {
        auto const cache = TestFaviconCache{ session_, sandbox_dir() };
    }
    loop_.drain();

    {
        auto cache = TestFaviconCache{ session_, sandbox_dir() };
        auto const recording = record_answers(cache);
        EXPECT_TRUE(wait_for_answer(sitename_of(announce_url)));
    }
    loop_.drain();
    EXPECT_LT(0, n_requests.exchange(0));

    {
        auto const cache = TestFaviconCache{ session_, sandbox_dir() };
        loop_.drain();
    }
    EXPECT_EQ(0, n_requests);
}

// e.g. after a launch without a network
TEST_F(FaviconCacheTest, aSiteThatNeverRepliedIsAskedAgainAtTheNextLaunch)
{
    // The proxy keeps these fetches away from any web server on this machine.
    // GitHub's Windows runners have one on port 80.
    auto proxy = tr::test::LoopbackServer::create();
    ASSERT_TRUE(proxy);
    proxy->setHandler(
        [](evhttp_request* const req) { tr::test::LoopbackServer::reply(req, HTTP_SERVUNAVAIL, "Service Unavailable", {}); });
    setenv("http_proxy", proxy->url("").c_str(), 1);
    setenv("https_proxy", proxy->url("").c_str(), 1);
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    list(1, { AnnounceUrl });
    {
        auto cache = TestFaviconCache{ session_, sandbox_dir() };
        auto const recording = record_answers(cache);
        EXPECT_TRUE(wait_for_answer(sitename_of(AnnounceUrl)));
    }
    answers_.clear();

    proxy->setHandler(reply_icon);
    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    EXPECT_TRUE(wait_for_answer(sitename_of(AnnounceUrl)));
    EXPECT_TRUE(cache.find(sitename_of(AnnounceUrl)));
    loop_.drain();
}

// The sites past the limit on how many are asked at once wait, and a stop leaves them for the next session.
TEST_F(FaviconCacheTest, asksEverySiteAndAgainAfterAStop)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    auto urls = std::vector<std::string>{};
    auto expected = std::vector<std::string>{};
    for (size_t i = 0; i < tr_web::MaxHostConnections * 2U; ++i) {
        expected.emplace_back(sitename_of(urls.emplace_back(fmt::format("http://127.0.0.{:d}:81/announce", i + 1U))));
    }
    std::ranges::sort(expected);

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    list(1, urls);
    session_.stop();
    loop_.drain();
    EXPECT_EQ(std::vector<std::string>{}, answers_);

    list(1, urls);
    EXPECT_TRUE(loop_.pump_until([&] { return std::size(answers_) >= std::size(expected); }, 60s));
    loop_.drain();

    std::ranges::sort(answers_);
    EXPECT_EQ(expected, answers_);
#endif
}

TEST_F(FaviconCacheTest, fetchesWaitingForAProxyConnectionKeepTheirTimeout)
{
#if !defined(__linux__) && !defined(_WIN32)
    GTEST_SKIP() << "127.0.0.2 and up are not loopback addresses here";
#else
    // Asked all at once, the silent sites would hold every connection that curl allows the proxy
    // until their fetches time out. The icon host's fetch, waiting in curl's queue, would time out too.
    static auto constexpr NumSilentSites = tr_web::MaxHostConnections;
    auto const icon_host = fmt::format("127.0.0.{:d}", NumSilentSites + 2U);

    auto proxy = tr::test::LoopbackServer::create();
    ASSERT_TRUE(proxy);
    proxy->setHandler([icon_host = icon_host](evhttp_request* const req) {
        if (auto const* const host = evhttp_request_get_host(req); host != nullptr && host == icon_host) {
            reply_icon(req);
        }
    });
    // a no_proxy that covers loopback would bypass the proxy
    setenv("http_proxy", proxy->url("").c_str(), 1);
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    auto urls = std::vector<std::string>{};
    for (size_t i = 0; i < NumSilentSites; ++i) {
        urls.emplace_back(fmt::format("http://127.0.0.{:d}:80/announce", i + 2U));
    }
    auto const icon_url = urls.emplace_back(fmt::format("http://{:s}:80/announce", icon_host));

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    list(1, urls);

    auto const sitename = sitename_of(icon_url);
    EXPECT_TRUE(wait_for_answer(sitename));
    EXPECT_TRUE(cache.find(sitename));
    loop_.drain();
#endif
}

TEST_F(FaviconCacheTest, fetchesGoThroughAnEmbeddedSessionsProxy)
{
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    auto n_direct = std::atomic<int>{ 0 };
    auto tracker = tr::test::LoopbackServer::create();
    ASSERT_TRUE(tracker);
    tracker->setHandler([&n_direct](evhttp_request* const req) {
        ++n_direct;
        reply_icon(req);
    });
    auto proxy = tr::test::LoopbackServer::create();
    ASSERT_TRUE(proxy);
    proxy->setHandler(reply_icon);

    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_proxy_url, proxy->url(""));
    auto* const core = tr_sessionInit(sandbox_dir(), false, settings);
    rpc_.start(core);

    auto const announce_url = tracker->url("/announce");
    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    list(1, { announce_url });
    EXPECT_TRUE(wait_for_answer(sitename_of(announce_url)));
    EXPECT_TRUE(cache.find(sitename_of(announce_url)));
    EXPECT_EQ(0, n_direct);

    loop_.drain();
    rpc_.stop();
    tr_sessionClose(core, 0.5);
}

// Only a tracker that is itself on plain http has its site asked that way.
TEST_F(FaviconCacheTest, asksOverPlainHttpOnlyForAnHttpTracker)
{
    // the proxy sees every request, so none reaches a web server on this machine
    auto n_plain = std::atomic<int>{ 0 };
    auto proxy = tr::test::LoopbackServer::create();
    ASSERT_TRUE(proxy);
    proxy->setHandler([&n_plain](evhttp_request* const req) {
        if (evhttp_request_get_command(req) == EVHTTP_REQ_GET) {
            ++n_plain;
        }
        tr::test::LoopbackServer::reply(req, HTTP_NOTFOUND, "Not Found", {});
    });
    setenv("http_proxy", proxy->url("").c_str(), 1);
    setenv("https_proxy", proxy->url("").c_str(), 1);
    unsetenv("no_proxy");
    unsetenv("NO_PROXY");

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    for (auto const* const url : { "udp://127.0.0.1:6969/announce", "https://127.0.0.2:6969/announce" }) {
        list(1, { url });
        EXPECT_TRUE(wait_for_answer(sitename_of(url))) << url;
        EXPECT_EQ(0, n_plain) << url;
    }

    static auto constexpr HttpUrl = "http://127.0.0.3:6969/announce";
    list(1, { HttpUrl });
    EXPECT_TRUE(wait_for_answer(sitename_of(HttpUrl)));
    EXPECT_LT(0, n_plain);
    loop_.drain();
}

TEST_F(FaviconCacheTest, fetchesTheSitesOfListedTrackers)
{
    auto server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler(reply_icon);
    auto const announce_url = server->url("/announce");
    auto const sitename = sitename_of(announce_url);

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);

    // a torrent without trackers, then the same torrent with one
    list(1, {});
    list(1, { announce_url });

    EXPECT_TRUE(wait_for_answer(sitename));
    loop_.drain();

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

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);

    EXPECT_TRUE(wait_for_answer(sitename));
    loop_.drain();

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

    auto cache = TestFaviconCache{ session_, sandbox_dir() };
    auto const recording = record_answers(cache);
    list(1, { first_url });
    list(2, { second_url });

    // the site's one fetch, from the first tracker's host
    EXPECT_TRUE(wait_for_answer(sitename));
    loop_.drain();

    EXPECT_EQ(std::vector{ sitename }, answers_);
    EXPECT_FALSE(cache.find(sitename));
}
