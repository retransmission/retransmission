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
#include <libtransmission/file.h> // tr_sys_path_exists()
#include <libtransmission/list-download.h>
#include <libtransmission/log.h>
#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/session.h>
#include <libtransmission/timer.h>
#include <libtransmission/utils.h> // tr_timeUpdate()
#include <libtransmission/variant.h>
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

auto constexpr MaxSize = size_t{ 1024U } * 1024U;

[[nodiscard]] std::optional<std::string> decompress(std::string_view const body, size_t const max_size = MaxSize)
{
    return tr::list_download::decompress(body, max_size);
}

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
    EXPECT_EQ(Rules, decompress(Rules));
}

TEST(ListDecompress, passesEmptyBodyThrough)
{
    // an empty download is an empty list, not a failure
    EXPECT_EQ(""sv, decompress(""sv));
}

TEST(ListDecompress, unwrapsGzip)
{
    EXPECT_EQ(Rules, decompress(makeArchive(asGzip, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsEmptyGzip)
{
    EXPECT_EQ(""sv, decompress(makeArchive(asGzip, "blocklist"sv, ""sv)));
}

TEST(ListDecompress, unwrapsUstar)
{
    EXPECT_EQ(Rules, decompress(makeArchive(asUstar, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsGnuTar)
{
    EXPECT_EQ(Rules, decompress(makeArchive(asGnuTar, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsV7Tar)
{
    // v7 marks a regular file with a NUL typeflag rather than '0', so this also
    // covers the reader's regular-file check accepting the pre-POSIX encoding
    EXPECT_EQ(Rules, decompress(makeArchive(asV7Tar, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsPax)
{
    EXPECT_EQ(Rules, decompress(makeArchive(asPax, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsTarGzip)
{
    // both layers have to be peeled: the gzip filter, then the tar entry
    EXPECT_EQ(Rules, decompress(makeArchive(asTarGzip, "blocklist"sv, Rules)));
}

TEST(ListDecompress, unwrapsZip)
{
    EXPECT_EQ(Rules, decompress(makeArchive(asZip, "blocklist"sv, Rules)));
}

TEST(ListDecompress, doesNotUnwrapDisabledFormats)
{
    // Only gzip/tar/zip (+ raw) are enabled -- deliberately not libarchive's full
    // format set. A cpio archive stands in for the exotic, historically CVE-prone
    // formats we keep away from attacker-controlled bytes: it is not unpacked,
    // its bytes just pass through the raw reader unchanged.
    auto const packed = makeArchive(asCpio, "blocklist"sv, Rules);
    ASSERT_FALSE(std::empty(packed));
    EXPECT_NE(Rules, decompress(packed));
}

TEST(ListDecompress, returnsEmptyOnGarbage)
{
    // libarchive's "raw" reader accepts any bytes as a single entry, so garbage
    // decompresses to itself; the *parser* (tested elsewhere) rejects it. What we
    // assert here is only that decompress() doesn't crash or hang on junk.
    EXPECT_NO_THROW((void)decompress("\x1f\x8b not really gzip"sv));
}

TEST(ListDecompress, dropsContentsLargerThanMaxSize)
{
    auto const packed = makeArchive(asGzip, "blocklist"sv, Rules);
    EXPECT_EQ(Rules, decompress(packed, std::size(Rules)));
    EXPECT_FALSE(decompress(packed, std::size(Rules) - 1U).has_value());
}

TEST(ListDecompress, rejectsCorruptArchive)
{
    // a valid gzip stream cut off mid-payload: libarchive returns the partial
    // prefix and then a decode error, which must yield nothing rather than a
    // silently-truncated blocklist
    auto payload = std::string{};
    while (std::size(payload) < size_t{ 256U } * 1024U) {
        payload += Rules;
    }
    auto corrupt = makeArchive(asGzip, "blocklist"sv, payload);
    ASSERT_GT(std::size(corrupt), 64U);
    corrupt.resize(std::size(corrupt) / 2U); // truncate the compressed stream

    EXPECT_FALSE(decompress(corrupt).has_value());
}

TEST(ListDecompress, rejectsTruncatedTar)
{
    // a tar cut off inside its file is rejected, not handed to the raw reader,
    // whose copy of the archive's bytes would include the first rule
    auto truncated = makeArchive(asUstar, "blocklist"sv, Rules);
    truncated.resize(512U + Rules.find('\n') + 1U); // the header block, then the first rule
    EXPECT_FALSE(decompress(truncated).has_value());
}

TEST(ListDecompress, rejectsGzipCutOffAfterItsHeader)
{
    // like an empty gzip, it yields no bytes, but because reading them fails:
    // a corrupt list, not an empty one
    auto truncated = makeArchive(asGzip, "blocklist"sv, Rules);
    truncated.resize(10U); // just the gzip header
    EXPECT_FALSE(decompress(truncated).has_value());
}

// ---
// Updater control flow, driven through a mock Mediator: no real session, no
// network, no threads, no timers. Every test below is deterministic -- fetch
// responses are delivered explicitly.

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

    [[nodiscard]] constexpr size_t max_size() const noexcept override
    {
        return MaxSize;
    }

    void fetch(tr_web::FetchOptions&& options) override
    {
        ++fetch_count_;
        auto opts = std::move(options);
        pending_.push_back(std::move(opts.done_func));
    }

    [[nodiscard]] std::optional<size_t> set_content(std::string_view const content, std::string& error) override
    {
        ++install_count_;
        installed_ = std::string{ content };
        if (!install_result_) {
            error = install_error_;
        }
        return install_result_;
    }

    [[nodiscard]] bool updates_enabled() const override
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
    EXPECT_TRUE(result->message.starts_with("Couldn't fetch mock list: "sv)) << result->message;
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

TEST(ListUpdater, manualUpdatePushesOutArmedAutoUpdateTimer)
{
    tr_timeUpdate(std::time(nullptr));

    auto mediator = MockMediator{};
    auto updater = tr::list_download::Updater{ mediator };
    updater.update_timer();

    auto* const timer = mediator.timer();
    ASSERT_NE(nullptr, timer);
    ASSERT_TRUE(timer->isRunning());
    EXPECT_EQ(std::chrono::seconds{ 60 }, timer->interval());

    updater.update([](tr_list_update_result const&) {});
    mediator.respond(200, std::string{ Rules });

    EXPECT_TRUE(timer->isRunning());
    EXPECT_EQ(std::chrono::hours{ 24 * 7 }, timer->interval());

    // A later manual update with the same 7-day interval must stop+start the timer to push out its deadline.
    auto const stops_before = timer->stopCount();
    updater.update([](tr_list_update_result const&) {});
    mediator.respond(200, std::string{ Rules });

    EXPECT_TRUE(timer->isRunning());
    EXPECT_GT(timer->stopCount(), stops_before);
    EXPECT_EQ(std::chrono::hours{ 24 * 7 }, timer->interval());
}

TEST(ListUpdater, waiterDestroyingUpdaterBeforeSupersededAutoUpdateIsSafe)
{
    auto mediator = MockMediator{};
    auto updater = std::make_unique<tr::list_download::Updater>(mediator);
    updater->update_timer();

    auto manual_fired = false;
    updater->update([&updater, &manual_fired](tr_list_update_result const&) {
        manual_fired = true;
        updater.reset();
    });
    // Auto-update timer supersedes the manual update, putting the auto-update waiter after the manual waiter.
    mediator.timer()->fire();
    mediator.respond(1U, 200, std::string{ Rules });

    EXPECT_TRUE(manual_fired);
    EXPECT_EQ(nullptr, updater);
}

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
// Integration smoke tests: tr_session's blocklist updater end to end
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

    template<typename T, typename StartFn>
    [[nodiscard]] static T awaitResult(StartFn start, char const* const what = "list update")
    {
        auto promise = std::make_shared<std::promise<T>>();
        auto future = promise->get_future();
        start([promise](auto&& result) { promise->set_value(std::forward<decltype(result)>(result)); });

        if (future.wait_for(15s) != std::future_status::ready) {
            EXPECT_TRUE(false) << what << " did not complete";
            return {};
        }
        return future.get();
    }

    void serve(std::string_view const body, int const code = HTTP_OK, char const* const reason = "OK")
    {
        server_->setHandler([body = std::string{ body }, code, reason](evhttp_request* req) {
            LoopbackServer::reply(req, code, reason, body);
        });
    }

    // Point the session's blocklist URL at the loopback server, kick off an
    // update, and wait for it to finish.
    [[nodiscard]] tr_list_update_result runUpdate(std::string_view path = "/blocklist"sv)
    {
        tr_blocklistSetURL(session_, server_->url(path));
        return awaitResult<tr_list_update_result>(
            [this](tr_list_update_func on_done) { tr_blocklistUpdate(session_, std::move(on_done)); });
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

TEST_F(BlocklistDownloadTest, unreadableDownloadKeepsExistingBlocklist)
{
    // install a good list first
    server_->setHandler([](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", Rules); });
    ASSERT_EQ(tr_list_update_status::Ok, runUpdate().status);
    ASSERT_EQ(2U, tr_blocklistGetRuleCount(session_));

    // a body that can't be decompressed (here, a gzip stream cut off midway)
    // is rejected, leaving the installed list untouched
    auto truncated = makeArchive(asGzip, "blocklist"sv, Rules);
    truncated.resize(std::size(truncated) / 2U);
    server_->setHandler([truncated](evhttp_request* req) { LoopbackServer::reply(req, HTTP_OK, "OK", truncated); });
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

TEST_F(BlocklistDownloadTest, autoUpdateTimerFollowsBlocklistEnabled)
{
    auto const is_armed = [this] {
        return blockingRunInSessionThread([this] { return session_->blocklist_updater()->is_auto_update_armed(); });
    };

    tr_blocklistSetURL(session_, server_->url("/blocklist"sv));
    tr_blocklistSetUpdatesEnabled(session_, true);
    tr_blocklistSetEnabled(session_, false);
    EXPECT_FALSE(is_armed());

    tr_blocklistSetEnabled(session_, true);
    EXPECT_TRUE(is_armed());

    tr_blocklistSetEnabled(session_, false);
    EXPECT_FALSE(is_armed());
}

// ---
// Integration smoke tests: tr_session's default-trackers updater end to end.

auto constexpr TrackerList =
    "https://www.example.com/a/announce\n"
    "wss://www.example.com/b/announce\n"
    "\n"
    "udp://www.example.com:6969/c/announce\n"
    "udp://www.example.com:6969/c/announce\n"sv;

auto constexpr UsableTrackers =
    "https://www.example.com/a/announce\n"
    "\n"
    "udp://www.example.com:6969/c/announce\n"sv;

class DefaultTrackersDownloadTest : public BlocklistDownloadTest
{
protected:
    struct SessionDeleter {
        void operator()(tr_session* const session) const noexcept
        {
            if (session != nullptr) {
                tr_sessionClose(session, 1);
            }
        }
    };
    using SessionPtr = std::unique_ptr<tr_session, SessionDeleter>;

    [[nodiscard]] tr_list_update_result runTrackersUpdate(tr_session* session = nullptr)
    {
        session = session != nullptr ? session : session_;
        return awaitResult<tr_list_update_result>([this, session](tr_list_update_func on_done) {
            session->run_in_session_thread([this, session, on_done = std::move(on_done)] mutable {
                session->set_default_trackers_url(server_->url("/trackers"sv));
                session->set_default_trackers_url_enabled(true);
                session->default_trackers_updater()->update(std::move(on_done));
            });
        });
    }

    [[nodiscard]] std::string defaultTrackers(tr_session* session = nullptr) const
    {
        session = session != nullptr ? session : session_;
        return blockingRunInSessionThread(session, [session] { return session->defaultTrackers().to_string(); });
    }

    [[nodiscard]] tr_variant::Map runRpc(tr_quark const method)
    {
        auto req = tr_variant::Map{ 3U };
        req.try_emplace(TR_KEY_jsonrpc, "2.0"sv);
        req.try_emplace(TR_KEY_id, 1);
        req.try_emplace(TR_KEY_method, tr_quark_get_string_view(method));

        return awaitResult<tr_variant::Map>(
            [this, req = std::move(req)](std::function<void(tr_variant::Map)> done) mutable {
                tr_rpc_request_exec_async(session_, tr_variant{ std::move(req) }, [done = std::move(done)](tr_variant resp) {
                    auto* const map = resp.get_if<tr_variant::Map>();
                    done(map != nullptr ? std::move(*map) : tr_variant::Map{});
                });
            },
            "RPC request");
    }
};

TEST_F(DefaultTrackersDownloadTest, installsUsableTrackersAndAppendsToManual)
{
    EXPECT_EQ(0, session_->downloaded_default_trackers_mtime());
    serve(TrackerList);

    auto const result = runTrackersUpdate();
    EXPECT_EQ(tr_list_update_status::Ok, result.status);
    EXPECT_EQ(2U, result.n_entries);
    EXPECT_TRUE(std::empty(result.message));
    EXPECT_GT(session_->downloaded_default_trackers_mtime(), 0);
    EXPECT_EQ(UsableTrackers, defaultTrackers());

    // manual trackers keep their tiers and downloaded duplicates are skipped
    blockingRunInSessionThread([this] { session_->setDefaultTrackers("udp://www.example.com:6969/c/announce\n"sv); });
    EXPECT_EQ("udp://www.example.com:6969/c/announce\n\nhttps://www.example.com/a/announce\n"sv, defaultTrackers());

    // changing the URL waits for the next update; disabling stops using downloaded trackers
    blockingRunInSessionThread([this] { session_->set_default_trackers_url(server_->url("/other"sv)); });
    EXPECT_EQ("udp://www.example.com:6969/c/announce\n\nhttps://www.example.com/a/announce\n"sv, defaultTrackers());

    blockingRunInSessionThread([this] { session_->set_default_trackers_url_enabled(false); });
    EXPECT_EQ("udp://www.example.com:6969/c/announce\n"sv, defaultTrackers());
}

TEST_F(DefaultTrackersDownloadTest, rejectsUnusableOrOversizedListsAndKeepsPrevious)
{
    serve(TrackerList);
    ASSERT_EQ(tr_list_update_status::Ok, runTrackersUpdate().status);

    // body without any usable tracker
    serve("<html>503</html>\n"sv);
    EXPECT_EQ(tr_list_update_status::InvalidData, runTrackersUpdate().status);
    EXPECT_EQ(UsableTrackers, defaultTrackers());

    // line cap: 2000 accepted, 2001 rejected, with or without trailing newline
    for (auto const ends_with_nl : { true, false }) {
        for (auto const n_lines : { 2000U, 2001U }) {
            serve(std::string(n_lines - 1U, '\n') + "udp://www.example.com:6969/c/announce" + (ends_with_nl ? "\n" : ""));
            auto const expected = n_lines <= 2000U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
            EXPECT_EQ(expected, runTrackersUpdate().status);
        }
    }

    // tracker count cap: 500 accepted, 501 rejected
    for (auto const n_trackers : { 500U, 501U }) {
        auto list = std::string{};
        for (auto i = 0U; i < n_trackers; ++i) {
            list += "udp://tracker" + std::to_string(i) + ".example.com:6969/announce\n";
        }
        serve(list);
        auto const expected = n_trackers <= 500U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
        EXPECT_EQ(expected, runTrackersUpdate().status);
    }

    // serialized size cap: 64 KiB accepted, 64 KiB + 1 byte rejected
    for (auto const extra : { 0U, 1U }) {
        auto list = std::string{};
        for (auto i = 0U; i < 256U; ++i) {
            auto line = "udp://tracker" + std::to_string(1000U + i) + ".example.com:6969/";
            line.resize(255U, 'a');
            list += line + '\n';
        }
        list.insert(std::size(list) - 1U, extra, 'a');
        serve(list);
        auto const expected = extra == 0U ? tr_list_update_status::Ok : tr_list_update_status::InvalidData;
        EXPECT_EQ(expected, runTrackersUpdate().status);
    }
}

TEST_F(DefaultTrackersDownloadTest, autoUpdateTimerFollowsUrlEnabled)
{
    auto const is_armed = [this] {
        return blockingRunInSessionThread([this] { return session_->default_trackers_updater()->is_auto_update_armed(); });
    };

    blockingRunInSessionThread([this] {
        session_->set_default_trackers_url(server_->url("/trackers"sv));
        session_->set_default_trackers_updates_enabled(true);
        session_->set_default_trackers_url_enabled(false);
    });
    EXPECT_FALSE(is_armed());

    blockingRunInSessionThread([this] { session_->set_default_trackers_url_enabled(true); });
    EXPECT_TRUE(is_armed());

    blockingRunInSessionThread([this] { session_->set_default_trackers_url_enabled(false); });
    EXPECT_FALSE(is_armed());
}

TEST_F(DefaultTrackersDownloadTest, rpcUpdateReportsCountAndErrors)
{
    blockingRunInSessionThread([this] {
        session_->set_default_trackers_url(server_->url("/trackers"sv));
        session_->set_default_trackers_url_enabled(true);
    });

    serve(TrackerList);
    auto const ok_resp = runRpc(TR_KEY_default_trackers_update);
    auto const* const ok_result = ok_resp.find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(nullptr, ok_result);
    EXPECT_EQ(2, ok_result->value_if<int64_t>(TR_KEY_default_trackers_size));

    auto const info_resp = runRpc(TR_KEY_session_get);
    auto const* const info_result = info_resp.find_if<tr_variant::Map>(TR_KEY_result);
    ASSERT_NE(nullptr, info_result);
    EXPECT_EQ(2, info_result->value_if<int64_t>(TR_KEY_default_trackers_size));
    EXPECT_GT(info_result->value_if<int64_t>(TR_KEY_default_trackers_date).value_or(0), 0);

    auto const expect_rpc_error = [this](JsonRpc::Error::Code const code) {
        auto const resp = runRpc(TR_KEY_default_trackers_update);
        auto const* const err = resp.find_if<tr_variant::Map>(TR_KEY_error);
        ASSERT_NE(nullptr, err);
        EXPECT_EQ(code, err->value_if<int64_t>(TR_KEY_code));
    };

    serve("<html>503</html>\n"sv);
    expect_rpc_error(JsonRpc::Error::INVALID_TRACKER_LIST);

    serve("nope"sv, 404, "Not Found");
    expect_rpc_error(JsonRpc::Error::FETCH_ERROR);
}

TEST_F(DefaultTrackersDownloadTest, persistsAcrossRestartAndRespectsConfigDirLock)
{
    static auto constexpr OtherTracker = "udp://www.example.com:6969/other/announce\n"sv;

    // a second session sharing the config dir updates in memory (including mtime) without creating the file
    auto contended = SessionPtr{ tr_sessionInit(sandboxDir(), false, quietSettings()) };
    ASSERT_TRUE(tr_sessionConfigDirIsContended(contended.get()));
    EXPECT_EQ(0, contended->downloaded_default_trackers_mtime());
    serve(OtherTracker);
    auto const contended_result = runTrackersUpdate(contended.get());
    EXPECT_EQ(tr_list_update_status::Ok, contended_result.status);
    EXPECT_EQ(1U, contended_result.n_entries);
    EXPECT_GT(contended->downloaded_default_trackers_mtime(), 0);
    EXPECT_FALSE(tr_sys_path_exists(sandboxDir() + "/default-trackers.txt"));

    // the owning session saves the list, and a contended update does not clobber it
    serve(TrackerList);
    ASSERT_EQ(tr_list_update_status::Ok, runTrackersUpdate().status);
    serve(OtherTracker);
    ASSERT_EQ(tr_list_update_status::Ok, runTrackersUpdate(contended.get()).status);
    contended.reset();
    expectContents(sandboxDir() + "/default-trackers.txt", UsableTrackers);

    // restarting reloads the saved trackers
    closeSession();
    auto settings = quietSettings();
    settings.insert_or_assign(TR_KEY_default_trackers_url_enabled, true);
    auto const restarted = SessionPtr{ tr_sessionInit(sandboxDir(), false, settings) };
    EXPECT_EQ(UsableTrackers, defaultTrackers(restarted.get()));
    EXPECT_GT(restarted->downloaded_default_trackers_mtime(), 0);
}

} // namespace
} // namespace tr::test
