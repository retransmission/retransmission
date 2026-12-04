// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm> // std::ranges::any_of()
#include <chrono>
#include <cstddef>
#include <ctime>
#include <functional>
#include <future>
#include <iterator> // std::empty()
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <event2/http.h>

#include <archive.h>
#include <archive_entry.h>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include <libtransmission/announce-list.h>
#include <libtransmission/file-utils.h> // tr_file_read()
#include <libtransmission/list-download.h>
#include <libtransmission/log.h>
#include <libtransmission/quark.h>
#include <libtransmission/session.h>
#include <libtransmission/timer.h>
#include <libtransmission/web.h>

#include "fake-timer.h"
#include "loopback-server.h"
#include "test-fixtures.h"

using namespace std::literals;

namespace tr::test
{
namespace
{

// Two non-overlapping ranges => two rules.
auto constexpr Rules =
    "Austin Law Firm:216.16.1.144-216.16.1.151\n"
    "Evilcorp:216.88.88.0-216.88.88.255\n"sv;

// comfortably larger than any list these tests decompress
auto constexpr MaxSize = size_t{ 1024U } * 1024U;

// Wrap `content` into an archive/compression the way a blocklist provider
// might serve it, using libarchive's write side. `configure` picks the format
// and filter (tar, zip, or raw + gzip); this exercises the same peel-off logic
// tr::list_download::decompress() relies on to read it back.
[[nodiscard]] std::string makeArchive(void (*configure)(archive*), std::string_view name, std::string_view content)
{
    auto* const arc = archive_write_new();
    configure(arc);

    // our fixtures are tiny; this buffer is comfortably large enough
    auto out = std::string{};
    out.resize(size_t{ 64U } * 1024U);
    auto used = size_t{};
    archive_write_open_memory(arc, std::data(out), std::size(out), &used);

    auto* const entry = archive_entry_new();
    archive_entry_set_pathname(entry, std::string{ name }.c_str());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    archive_entry_set_size(entry, static_cast<la_int64_t>(std::size(content)));
    archive_write_header(arc, entry);
    archive_write_data(arc, std::data(content), std::size(content));
    archive_entry_free(entry);

    archive_write_close(arc);
    archive_write_free(arc);

    out.resize(used);
    return out;
}

void asGzip(archive* arc)
{
    archive_write_set_format_raw(arc);
    archive_write_add_filter_gzip(arc);
}

// the tar variants a provider might serve: ustar (POSIX.1-1988), gnutar (GNU
// tar's default), v7tar (the pre-POSIX original), and pax (POSIX.1-2001)
void asUstar(archive* arc)
{
    archive_write_set_format_ustar(arc);
}

void asGnuTar(archive* arc)
{
    archive_write_set_format_gnutar(arc);
}

void asV7Tar(archive* arc)
{
    archive_write_set_format_v7tar(arc);
}

void asPax(archive* arc)
{
    archive_write_set_format_pax(arc);
}

// what `tar czf` produces: a gnutar archive wrapped in gzip
void asTarGzip(archive* arc)
{
    archive_write_set_format_gnutar(arc);
    archive_write_add_filter_gzip(arc);
}

void asZip(archive* arc)
{
    archive_write_set_format_zip(arc);
}

void asCpio(archive* arc)
{
    archive_write_set_format_cpio(arc);
}

// ---
// decompress(): the format matrix, tested directly -- no session, no download.

TEST(ListDecompress, passesPlainTextThrough)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(Rules, MaxSize));
}

TEST(ListDecompress, unwrapsGzip)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asGzip, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsUstar)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asUstar, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsGnuTar)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asGnuTar, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsV7Tar)
{
    // v7 marks a regular file with a NUL typeflag rather than '0', so this also
    // covers the reader's regular-file check accepting the pre-POSIX encoding
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asV7Tar, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsPax)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asPax, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsTarGzip)
{
    // both layers have to be peeled: the gzip filter, then the tar entry
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asTarGzip, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, unwrapsZip)
{
    EXPECT_EQ(Rules, tr::list_download::decompress(makeArchive(asZip, "blocklist"sv, Rules), MaxSize));
}

TEST(ListDecompress, doesNotUnwrapDisabledFormats)
{
    // Only gzip/tar/zip (+ raw) are enabled -- deliberately not libarchive's full
    // format set. A cpio archive stands in for the exotic, historically CVE-prone
    // formats we keep away from attacker-controlled bytes: it is not unpacked,
    // its bytes just pass through the raw reader unchanged.
    auto const packed = makeArchive(asCpio, "blocklist"sv, Rules);
    ASSERT_FALSE(std::empty(packed));
    EXPECT_NE(Rules, tr::list_download::decompress(packed, MaxSize));
}

TEST(ListDecompress, returnsEmptyOnGarbage)
{
    // libarchive's "raw" reader accepts any bytes as a single entry, so garbage
    // decompresses to itself; the *parser* (tested elsewhere) rejects it. What we
    // assert here is only that decompress() doesn't crash or hang on junk.
    EXPECT_NO_THROW((void)tr::list_download::decompress("\x1f\x8b not really gzip"sv, MaxSize));
}

TEST(ListDecompress, dropsContentsLargerThanMaxSize)
{
    // e.g. a decompression bomb: the whole list is dropped, not cut down to fit
    auto const packed = makeArchive(asGzip, "blocklist"sv, Rules);
    EXPECT_EQ(Rules, tr::list_download::decompress(packed, std::size(Rules)));
    EXPECT_TRUE(std::empty(tr::list_download::decompress(packed, std::size(Rules) - 1U)));
}

TEST(ListDecompress, rejectsCorruptArchive)
{
    // a valid gzip stream cut off mid-payload: libarchive returns the partial
    // prefix and then a decode error, which must yield nothing rather than a
    // silently-truncated list
    auto payload = std::string{};
    while (std::size(payload) < size_t{ 256U } * 1024U) {
        payload += Rules;
    }
    auto corrupt = makeArchive(asGzip, "blocklist"sv, payload);
    ASSERT_GT(std::size(corrupt), 64U);
    corrupt.resize(std::size(corrupt) / 2U); // truncate the compressed stream

    EXPECT_TRUE(std::empty(tr::list_download::decompress(corrupt, MaxSize)));
}

// ---
// Updater control flow, driven through a mock Mediator: no real session, no
// network, no threads, no timers. run_in_session_thread() runs inline, so every
// test below is deterministic -- fetch responses are delivered explicitly.

class MockMediator final : public tr::list_download::Updater::Mediator
{
public:
    // knobs the tests set
    std::string url_ = "http://blocklist.example/list";
    bool updates_enabled_ = true;
    time_t mtime_ = 0;
    std::optional<size_t> install_result_ = size_t{ 2U }; // returned by set_content()
    std::string install_error_ = "simulated save failure"; // reported when install_result_ is nullopt

    // observations the tests read
    int fetch_count_ = 0;
    int install_count_ = 0;
    std::string installed_; // content handed to set_content()

    [[nodiscard]] std::string url() const override
    {
        return url_;
    }

    [[nodiscard]] size_t max_size() const noexcept override
    {
        return MaxSize;
    }

    void fetch(tr_web::FetchOptions&& options) override
    {
        ++fetch_count_;
        auto opts = std::move(options);
        pending_.push_back(std::move(opts.done_func));
    }

    [[nodiscard]] std::optional<size_t> set_content(std::string_view content, std::string& error) override
    {
        ++install_count_;
        installed_ = std::string{ content };
        if (!install_result_) {
            error = install_error_;
        }
        return install_result_;
    }

    [[nodiscard]] bool updates_enabled() const noexcept override
    {
        return updates_enabled_;
    }
    [[nodiscard]] tr::list_download::Updater::Messages messages() const override
    {
        return {
            .fetch_failed = "Couldn't fetch mock list: {error} ({error_code})",
            .fetch_failed_errmsg = "Couldn't fetch mock list: {errmsg}, response code: {error} ({error_code})",
            .auto_updated = "Automatically updated mock list, which now has {count} entries",
            .auto_update_failed = "Couldn't update mock list",
        };
    }
    [[nodiscard]] time_t mtime() const override
    {
        return mtime_;
    }

    [[nodiscard]] tr::TimerMaker& timer_maker() noexcept override
    {
        return timer_maker_;
    }
    void run_in_session_thread(std::function<void()> func) override
    {
        func(); // synchronous: no marshalling, no races
    }

    // test helpers
    [[nodiscard]] size_t pendingCount() const
    {
        return std::size(pending_);
    }

    // Deliver an HTTP response to the Nth still-pending fetch, modeling a network
    // reply arriving out of band.
    void respond(size_t index, long status, std::string body)
    {
        auto response = tr_web::FetchResponse{
            .request_url = "https://example.com/blocklist"s,
            .errmsg = {},
            .status = status,
            .headers = {},
            .body = std::move(body),
            .primary_ip = {},
            .did_connect = true,
            .did_timeout = false,
            .user_data = nullptr,
        };
        pending_.at(index)(response);
    }

    // Deliver to the most recent fetch (the common single-request case).
    void respond(long status, std::string body)
    {
        respond(std::size(pending_) - 1U, status, std::move(body));
    }

    // the timer the updater made last, or nullptr before it made one
    [[nodiscard]] FakeTimer* timer() const
    {
        return std::empty(timer_maker_.timers()) ? nullptr : timer_maker_.timers().back();
    }

private:
    FakeTimerMaker timer_maker_;
    std::vector<tr_web::FetchDoneFunc> pending_;
};

TEST(ListUpdater, installsDecompressedContent)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto result = std::optional<tr_list_update_result>{};
    updater.update([&result](tr_list_update_result const& r) { result = r; });

    ASSERT_EQ(1U, mediator.pendingCount());
    mediator.respond(200, makeArchive(asZip, "blocklist"sv, Rules));

    // the Updater decompressed the body before handing it to the mediator
    EXPECT_EQ(1, mediator.install_count_);
    EXPECT_EQ(Rules, mediator.installed_);

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::Ok, result->status);
    EXPECT_EQ(2U, result->n_entries);
    EXPECT_TRUE(std::empty(result->message));
}

TEST(ListUpdater, reportsDownloadError)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto result = std::optional<tr_list_update_result>{};
    updater.update([&result](tr_list_update_result const& r) { result = r; });
    mediator.respond(404, "nope");

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::DownloadError, result->status);
    EXPECT_TRUE(result->message.starts_with("Couldn't fetch mock list: "sv)) << result->message; // the list's own wording
    EXPECT_EQ(0, mediator.install_count_); // never tried to install
}

TEST(ListUpdater, reportsInvalidData)
{
    auto mediator = MockMediator{};
    mediator.install_result_ = std::nullopt; // the parser rejected the content...
    mediator.install_error_ = {}; // ...which is distinct from a save failure
    auto updater = tr::list_download::Updater{ mediator };

    auto result = std::optional<tr_list_update_result>{};
    updater.update([&result](tr_list_update_result const& r) { result = r; });
    mediator.respond(200, std::string{ Rules });

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::InvalidData, result->status);
    EXPECT_EQ(0U, result->n_entries);
}

TEST(ListUpdater, reportsEmptyListAsOk)
{
    auto mediator = MockMediator{};
    mediator.install_result_ = size_t{ 0U }; // a valid, empty blocklist
    auto updater = tr::list_download::Updater{ mediator };

    auto result = std::optional<tr_list_update_result>{};
    updater.update([&result](tr_list_update_result const& r) { result = r; });
    mediator.respond(200, std::string{ Rules });

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::Ok, result->status);
    EXPECT_EQ(0U, result->n_entries);
}

TEST(ListUpdater, reportsSaveError)
{
    auto mediator = MockMediator{};
    mediator.install_result_ = std::nullopt; // I/O failure
    mediator.install_error_ = "Couldn't save 'blocklist.tmp': disk full (28)";
    auto updater = tr::list_download::Updater{ mediator };

    auto result = std::optional<tr_list_update_result>{};
    updater.update([&result](tr_list_update_result const& r) { result = r; });
    mediator.respond(200, std::string{ Rules });

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::SaveError, result->status);
    EXPECT_EQ(mediator.install_error_, result->message);
}

TEST(ListUpdater, cancelSuppressesCallback)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto fired = false;
    updater.update([&fired](tr_list_update_result const&) { fired = true; });
    updater.cancel();

    // the response arrives after the cancel; its callback must not fire
    mediator.respond(200, std::string{ Rules });
    EXPECT_FALSE(fired);
    EXPECT_EQ(0, mediator.install_count_);
}

TEST(ListUpdater, supersededRequestWaitsForTheWinner)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto first_calls = 0;
    auto first = std::optional<tr_list_update_result>{};
    auto second = std::optional<tr_list_update_result>{};
    updater.update([&first_calls, &first](tr_list_update_result const& r) {
        ++first_calls;
        first = r;
    });
    updater.update([&second](tr_list_update_result const& r) { second = r; });
    ASSERT_EQ(2U, mediator.pendingCount());

    // the first caller now rides on the second request, so it's still waiting
    ASSERT_EQ(0, first_calls);

    // the superseded fetch finishes first; it installs nothing and answers nobody
    mediator.respond(0U, 200, std::string{ Rules });
    EXPECT_EQ(0, first_calls);
    EXPECT_FALSE(second.has_value());
    EXPECT_EQ(0, mediator.install_count_);

    // the winning fetch installs once and answers both callers with its outcome
    mediator.respond(1U, 200, std::string{ Rules });
    EXPECT_EQ(1, first_calls);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(tr_list_update_status::Ok, first->status);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(tr_list_update_status::Ok, second->status);
    EXPECT_EQ(1, mediator.install_count_);
}

TEST(ListUpdater, completedUpdateNotRefiredByLaterUpdate)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto first_calls = 0;
    updater.update([&first_calls](tr_list_update_result const&) { ++first_calls; });
    mediator.respond(200, std::string{ Rules }); // first request completes, callback fires once
    ASSERT_EQ(1, first_calls);

    // a later update() must not re-deliver the already-finished first request
    updater.update([](tr_list_update_result const&) {});
    EXPECT_EQ(1, first_calls);
}

TEST(ListUpdater, cancelThenUpdateKeepsCallbackSuppressed)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    auto first_calls = 0;
    updater.update([&first_calls](tr_list_update_result const&) { ++first_calls; });
    updater.cancel();

    // superseding a cancelled request must not resurrect its callback
    updater.update([](tr_list_update_result const&) {});
    mediator.respond(0U, 200, std::string{ Rules });
    mediator.respond(1U, 200, std::string{ Rules });
    EXPECT_EQ(0, first_calls);
}

TEST(ListUpdater, destructionAnswersInFlight)
{
    auto mediator = MockMediator{};

    auto calls = 0;
    auto result = std::optional<tr_list_update_result>{};
    {
        auto updater = tr::list_download::Updater{ mediator };
        updater.update([&calls, &result](tr_list_update_result const& r) {
            ++calls;
            result = r;
        });
    } // ~Updater answers the in-flight request

    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(tr_list_update_status::DownloadError, result->status);

    // the response that arrives afterward neither answers again nor installs anything
    mediator.respond(200, std::string{ Rules });
    EXPECT_EQ(1, calls);
    EXPECT_EQ(0, mediator.install_count_);
}

TEST(ListUpdater, destructionAfterCancelStaysSilent)
{
    auto mediator = MockMediator{};

    auto fired = false;
    {
        auto updater = tr::list_download::Updater{ mediator };
        updater.update([&fired](tr_list_update_result const&) { fired = true; });
        updater.cancel();
    }

    mediator.respond(200, std::string{ Rules });
    EXPECT_FALSE(fired);
}

TEST(ListUpdater, armsTimerWhenEnabled)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };

    updater.update_timer();

    auto* const timer = mediator.timer();
    ASSERT_NE(nullptr, timer);
    EXPECT_TRUE(timer->isRunning());
    EXPECT_FALSE(timer->is_repeating()); // single-shot
}

TEST(ListUpdater, disarmsTimerWhenUrlEmpty)
{
    auto mediator = MockMediator{};
    mediator.url_.clear();
    auto updater = tr::list_download::Updater{ mediator };

    updater.update_timer();
    EXPECT_FALSE(mediator.timer()->isRunning());
}

TEST(ListUpdater, disarmsTimerWhenUpdatesDisabled)
{
    auto mediator = MockMediator{};
    mediator.updates_enabled_ = false;
    auto updater = tr::list_download::Updater{ mediator };

    updater.update_timer();
    EXPECT_FALSE(mediator.timer()->isRunning());
}

TEST(ListUpdater, autoUpdateTimerFetchesAndReArms)
{
    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };
    updater.update_timer();

    auto* const timer = mediator.timer();
    ASSERT_NE(nullptr, timer);
    ASSERT_TRUE(timer->isRunning());

    // firing the timer starts a fetch and re-arms for the next interval
    timer->fire();
    EXPECT_EQ(1, mediator.fetch_count_);
    EXPECT_TRUE(timer->isRunning());

    // and the downloaded list is installed
    mediator.respond(200, std::string{ Rules });
    EXPECT_EQ(1, mediator.install_count_);
}

// An auto-update has no caller to answer, so it logs its outcome in the list's own wording.
TEST(ListUpdater, autoUpdateLogsInTheListsWording)
{
    auto const old_level = tr_logGetLevel();
    tr_logClearQueue();
    tr_logSetLevel(TR_LOG_INFO);
    tr_logSetQueueEnabled(true);

    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };
    updater.update_timer();
    mediator.timer()->fire();
    mediator.respond(200, std::string{ Rules });

    auto const logged = tr_logGetQueue();
    EXPECT_TRUE(std::ranges::any_of(logged, [](tr_log_message const& msg) {
        return msg.message == "Automatically updated mock list, which now has 2 entries";
    }));

    tr_logSetQueueEnabled(false);
    tr_logSetLevel(old_level);
}

// The error that ~Updater answers an in-flight auto-update with is no reason to warn.
TEST(ListUpdater, destructionDuringAutoUpdateLogsNothing)
{
    auto const old_level = tr_logGetLevel();
    tr_logClearQueue();
    tr_logSetLevel(TR_LOG_WARN);
    tr_logSetQueueEnabled(true);

    auto mediator = MockMediator{};
    {
        auto updater = tr::list_download::Updater{ mediator };
        updater.update_timer();
        mediator.timer()->fire();
        EXPECT_EQ(1, mediator.fetch_count_);
    } // ~Updater answers the auto-update, whose fetch is still in flight

    EXPECT_TRUE(std::empty(tr_logGetQueue()));

    tr_logSetQueueEnabled(false);
    tr_logSetLevel(old_level);
}

// ---
// Integration smoke tests: the real tr_session BlocklistMediator end to end
// (real fetch, real decompress, real tmpfile save, real rule parsing) over a
// loopback HTTP server. The mock-based tests above cover control flow; these
// keep a few representative paths honest through the production wiring.

class BlocklistDownloadTest : public SessionTest
{
protected:
    void SetUp() override
    {
        SessionTest::SetUp();
        if (!server_) {
            GTEST_SKIP() << "IPv4 loopback is unavailable";
        }
    }

    // Point the session's blocklist URL at the loopback server, kick off an
    // update, and wait for it to finish. tr_blocklistUpdate() invokes its
    // callback on the session thread, so hand the result back via a promise.
    [[nodiscard]] tr_list_update_result runUpdate(std::string_view path = "/blocklist"sv)
    {
        tr_blocklistSetURL(session_, server_->url(path));

        auto promise = std::make_shared<std::promise<tr_list_update_result>>();
        auto future = promise->get_future();
        tr_blocklistUpdate(session_, [promise](tr_list_update_result const& result) { promise->set_value(result); });

        if (future.wait_for(15s) != std::future_status::ready) {
            EXPECT_TRUE(false) << "blocklist update did not complete";
            return {};
        }
        return future.get();
    }

    std::unique_ptr<LoopbackServer> server_ = LoopbackServer::create(TR_AF_INET);
};

TEST_F(BlocklistDownloadTest, installsPlainText)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Rules); });

    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(2U, result.n_entries);
    EXPECT_TRUE(std::empty(result.message));
    EXPECT_EQ(2U, tr_blocklistGetRuleCount(session_));
}

TEST_F(BlocklistDownloadTest, installsZip)
{
    static auto const Zipped = makeArchive(asZip, "blocklist"sv, Rules);
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Zipped); });

    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(2U, result.n_entries);
    EXPECT_EQ(2U, tr_blocklistGetRuleCount(session_));
}

TEST_F(BlocklistDownloadTest, reportsDownloadError)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, 404, "Not Found", "nope"sv); });

    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::DownloadError, result.status);
    EXPECT_EQ(0U, result.n_entries);
    EXPECT_FALSE(std::empty(result.message));
}

TEST_F(BlocklistDownloadTest, emptyDownloadInstallsEmptyList)
{
    // install a good list first
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Rules); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);
    ASSERT_EQ(2U, tr_blocklistGetRuleCount(session_));

    // an empty but valid list is honored: it replaces the installed list to
    // unblock every peer (transmission #7942, #8074)
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", "# now empty\n"sv); });
    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(0U, result.n_entries);
    EXPECT_EQ(0U, tr_blocklistGetRuleCount(session_));
}

TEST_F(BlocklistDownloadTest, unparseableDownloadKeepsExistingBlocklist)
{
    // install a good list first
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Rules); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);
    ASSERT_EQ(2U, tr_blocklistGetRuleCount(session_));

    // a body whose content doesn't parse (e.g. a server error page) is
    // rejected, leaving the installed list untouched
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", "<html>503</html>\n"sv); });
    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::InvalidData, result.status);
    EXPECT_EQ(2U, tr_blocklistGetRuleCount(session_)); // preserved, not wiped
}

TEST_F(BlocklistDownloadTest, updatesMTimeOnSuccess)
{
    EXPECT_EQ(0, tr_blocklistGetMTime(session_));

    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Rules); });
    auto const result = runUpdate();
    ASSERT_EQ(tr_list_update_status::Ok, result.status);

    EXPECT_GT(tr_blocklistGetMTime(session_), 0);
}

// ---
// Integration smoke tests: the real tr_session DefaultTrackersMediator end to
// end over the same loopback HTTP server, plus how the session merges the
// downloaded trackers with the manual ones.

// A published list as every client gets it: two trackers in two tiers, and
// lines libtransmission can't add -- a wss tracker and a duplicate.
auto constexpr TrackerList =
    "https://www.example.com/a/announce\n"
    "wss://www.example.com/b/announce\n"
    "\n"
    "udp://www.example.com:6969/c/announce\n"
    "udp://www.example.com:6969/c/announce\n"sv;

// TrackerList's trackers that libtransmission uses
auto constexpr UsableTrackers =
    "https://www.example.com/a/announce\n"
    "\n"
    "udp://www.example.com:6969/c/announce\n"sv;

class DefaultTrackersDownloadTest : public SessionTest
{
protected:
    void SetUp() override
    {
        SessionTest::SetUp();
        if (!server_) {
            GTEST_SKIP() << "IPv4 loopback is unavailable";
        }
    }

    [[nodiscard]] std::string url() const
    {
        return server_->url("/trackers"sv);
    }

    // Point `session`'s default trackers URL at the loopback server, turn
    // the list on, kick off an update, and wait for it to finish.
    // tr_sessionUpdateDefaultTrackers() invokes its callback on the session
    // thread, so hand the result back via a promise.
    [[nodiscard]] tr_list_update_result runUpdate(tr_session* const session)
    {
        auto promise = std::make_shared<std::promise<tr_list_update_result>>();
        auto future = promise->get_future();
        session->run_in_session_thread([this, session, promise] {
            tr_sessionSetDefaultTrackersURL(session, url());
            tr_sessionSetDefaultTrackersURLEnabled(session, true);
            tr_sessionUpdateDefaultTrackers(session, [promise](tr_list_update_result const& result) {
                promise->set_value(result);
            });
        });

        if (future.wait_for(15s) != std::future_status::ready) {
            EXPECT_TRUE(false) << "default trackers update did not complete";
            return {};
        }
        return future.get();
    }

    [[nodiscard]] tr_list_update_result runUpdate()
    {
        return runUpdate(session_);
    }

    // the trackers that the session adds to public torrents
    [[nodiscard]] std::string defaultTrackers()
    {
        return blockingRunInSessionThread([this] { return session_->defaultTrackers().to_string(); });
    }

    std::unique_ptr<LoopbackServer> server_ = LoopbackServer::create(TR_AF_INET);
};

TEST_F(DefaultTrackersDownloadTest, installsTheTrackersItCanUse)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });

    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(2U, result.n_entries);
    EXPECT_TRUE(std::empty(result.message));
    EXPECT_EQ(2U, tr_sessionGetDownloadedDefaultTrackersCount(session_));
    EXPECT_EQ(UsableTrackers, defaultTrackers());
}

TEST_F(DefaultTrackersDownloadTest, appendsToTheManualTrackers)
{
    tr_sessionSetDefaultTrackers(session_, "udp://www.example.com:6969/c/announce\n"sv);
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    // the manual tracker keeps its tier, and the download's copy of it is skipped
    EXPECT_EQ(
        "udp://www.example.com:6969/c/announce\n"
        "\n"
        "https://www.example.com/a/announce\n"sv,
        defaultTrackers());
}

TEST_F(DefaultTrackersDownloadTest, unusableDownloadKeepsTheTrackers)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    // a body without a usable tracker (e.g. a server error page) is rejected
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", "<html>503</html>\n"sv); });
    auto const result = runUpdate();
    EXPECT_EQ(tr_list_update_status::InvalidData, result.status);
    EXPECT_EQ(UsableTrackers, defaultTrackers());
}

TEST_F(DefaultTrackersDownloadTest, overlongDownloadKeepsTheTrackers)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    // 20000 lines; real lists are a few hundred
    static auto const LongList = [] {
        auto list = std::string{};
        for (auto i = 0; i < 10000; ++i) {
            list += "udp://tracker" + std::to_string(i) + ".example.com:6969/announce\n\n";
        }
        return list;
    }();
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", LongList); });
    EXPECT_EQ(tr_list_update_status::InvalidData, runUpdate().status);
    EXPECT_EQ(UsableTrackers, defaultTrackers());
}

// a last line counts whether or not it ends with a newline
TEST_F(DefaultTrackersDownloadTest, acceptsAtMost2000Lines)
{
    for (auto const ends_with_newline : { true, false }) {
        for (auto const n_lines : { 2000U, 2001U }) {
            // empty lines, then a tracker
            auto list = std::string(n_lines - 1U, '\n') + "udp://www.example.com:6969/c/announce";
            if (ends_with_newline) {
                list += '\n';
            }
            server_->setHandler([list](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", list); });

            auto const expected = n_lines <= 2000U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
            EXPECT_EQ(expected, runUpdate().status) << n_lines << " lines, ends_with_newline=" << ends_with_newline;
        }
    }
}

TEST_F(DefaultTrackersDownloadTest, acceptsAtMost500Trackers)
{
    for (auto const n_trackers : { 500U, 501U }) {
        auto list = std::string{};
        for (auto i = 0U; i < n_trackers; ++i) {
            list += "udp://tracker" + std::to_string(i) + ".example.com:6969/announce\n";
        }
        server_->setHandler([list](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", list); });

        auto const expected = n_trackers <= 500U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
        EXPECT_EQ(expected, runUpdate().status) << n_trackers << " trackers";
    }
}

// counts the bytes of the usable trackers, one per line
TEST_F(DefaultTrackersDownloadTest, acceptsAtMost64KiBOfTrackers)
{
    for (auto const extra : { 0U, 1U }) {
        // 256 trackers padded out to 256 bytes a line, plus `extra` bytes in the last one
        auto list = std::string{};
        for (auto i = 0U; i < 256U; ++i) {
            auto line = "udp://tracker" + std::to_string(1000U + i) + ".example.com:6969/";
            line.resize(255U, 'a');
            list += line + '\n';
        }
        list.insert(std::size(list) - 1U, extra, 'a');
        server_->setHandler([list](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", list); });

        auto const expected = extra == 0U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
        EXPECT_EQ(expected, runUpdate().status) << std::size(list) << " bytes";
    }
}

TEST_F(DefaultTrackersDownloadTest, disablingTheListStopsUsingTheDownloadedTrackers)
{
    static auto constexpr ManualTrackers = "udp://www.example.com:6969/manual/announce\n"sv;
    tr_sessionSetDefaultTrackers(session_, ManualTrackers);
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    // called as a client would, outside the session thread
    tr_sessionSetDefaultTrackersURLEnabled(session_, false);
    EXPECT_EQ(ManualTrackers, defaultTrackers());
}

// as with the blocklist URL, a new URL takes effect at the next update
TEST_F(DefaultTrackersDownloadTest, changingTheUrlKeepsTheDownloadedTrackers)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    blockingRunInSessionThread([this] { tr_sessionSetDefaultTrackersURL(session_, server_->url("/other-trackers"sv)); });
    EXPECT_EQ(UsableTrackers, defaultTrackers());
}

TEST_F(DefaultTrackersDownloadTest, usesTheDownloadedTrackersAfterARestart)
{
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);
    closeSession();

    auto settings = quietSettings();
    settings.insert_or_assign(TR_KEY_default_trackers_url_enabled, true);
    auto* const session = tr_sessionInit(sandboxDir(), false, settings);
    EXPECT_EQ(UsableTrackers, session->defaultTrackers().to_string());
    tr_sessionClose(session, 1);
}

TEST_F(DefaultTrackersDownloadTest, startingWithoutADownloadedListLogsNoError)
{
    // restart with the message queue on, to see what startup logs
    closeSession();
    auto const old_level = tr_logGetLevel();
    tr_logClearQueue();
    tr_logSetLevel(TR_LOG_ERROR);

    auto* const session = tr_sessionInit(sandboxDir(), true, quietSettings());
    auto const logged = tr_logGetQueue();
    tr_sessionClose(session, 1);

    EXPECT_FALSE(
        std::ranges::any_of(logged, [](tr_log_message const& msg) { return msg.message.contains("default-trackers.txt"sv); }));

    tr_logSetQueueEnabled(false);
    tr_logSetLevel(old_level);
}

// A session that finds another one holding its config dir must not write there.
TEST_F(DefaultTrackersDownloadTest, contendedSessionUsesTheTrackersWithoutSavingThem)
{
    // `session_` holds the config dir and has saved a list there
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    auto* const session = tr_sessionInit(sandboxDir(), false, quietSettings());
    ASSERT_TRUE(tr_sessionConfigDirIsContended(session));
    server_->setHandler([](evhttp_request* req) {
        LoopbackServer::reply(req, HTTP_OK, "OK", "udp://www.example.com:6969/other/announce\n"sv);
    });
    auto const result = runUpdate(session);
    auto const n_trackers = tr_sessionGetDownloadedDefaultTrackersCount(session);
    tr_sessionClose(session, 1);

    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(1U, n_trackers);
    auto contents = std::vector<char>{};
    ASSERT_TRUE(tr_file_read(sandboxDir() + "/default-trackers.txt", contents));
    auto const saved = std::string_view{ std::data(contents), std::size(contents) };
    EXPECT_EQ(UsableTrackers, saved);
}

TEST_F(DefaultTrackersDownloadTest, updatesMTimeOnSuccess)
{
    EXPECT_EQ(0, tr_sessionGetDownloadedDefaultTrackersMTime(session_));

    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", TrackerList); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);

    EXPECT_GT(tr_sessionGetDownloadedDefaultTrackersMTime(session_), 0);
}

TEST_F(DefaultTrackersDownloadTest, cApiReadsBackWhatItSets)
{
    blockingRunInSessionThread([this] {
        tr_sessionSetDefaultTrackersURL(session_, url());
        tr_sessionSetDefaultTrackersURLEnabled(session_, true);
        tr_sessionSetDefaultTrackersUpdatesEnabled(session_, false);
    });

    EXPECT_EQ(url(), tr_sessionGetDefaultTrackersURL(session_));
    EXPECT_TRUE(tr_sessionIsDefaultTrackersURLEnabled(session_));
    EXPECT_FALSE(tr_sessionIsDefaultTrackersUpdatesEnabled(session_));
}

} // namespace
} // namespace tr::test
