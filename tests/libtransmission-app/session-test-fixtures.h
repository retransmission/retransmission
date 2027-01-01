// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple> // std::ignore
#include <type_traits> // std::invoke_result_t
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/quark.h>
#include <libtransmission/serializer.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/transmission.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/add-data.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

#include "mock-rpc-server.h"
#include "session-fixtures.h"
#include "torrent-get-helpers.h"
#include "test-fixtures.h"

// Fixtures and helpers that the session-*-test.cc files share.
namespace app_session_test
{

using namespace std::literals;
using namespace tr::app;

// Exposes protected members so the test can drive the inputs directly and watch the close.
// Leaves the poller unconstructed so starting a remote session without a server sends no RPCs.
// Its `shut_down()` keeps the test's process, and counts the exit timers it would have started.
class TestSession : public TypedSession
{
public:
    TestSession(std::string config_dir, Prefs& prefs, Toolkit& toolkit)
        : TypedSession{ std::move(config_dir), prefs, toolkit, /*with_poller=*/false }
    {
    }

    using Session::clear_session_info;
    using Session::embedded_session;
    using Session::is_closing;
    using Session::pending_session_sets;
    using Session::set_busy;

    int exit_timers_ = 0;

protected:
    void exit_if_shutdown_hangs() noexcept override
    {
        ++exit_timers_;
    }
};

[[nodiscard]] inline tr_variant::Map make_stats_map(
    uint64_t const uploaded,
    uint64_t const downloaded,
    uint64_t const session_count)
{
    auto map = tr_variant::Map{ 3U };
    map.insert_or_assign(TR_KEY_uploaded_bytes, uploaded);
    map.insert_or_assign(TR_KEY_downloaded_bytes, downloaded);
    map.insert_or_assign(TR_KEY_session_count, session_count);
    return map;
}

// Session tests against a real embedded session, its replies pumped through a UiLoop.
auto constexpr Debian = "debian-11.2.0-amd64-DVD-1.iso.torrent"sv;
auto constexpr MagnetLink = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"sv;
auto constexpr Arch = "archlinux-2025.05.01-x86_64.iso.torrent"sv;

[[nodiscard]] inline std::string asset_contents(std::string_view const asset)
{
    auto contents = std::vector<char>{};
    EXPECT_TRUE(tr_file_read(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), contents));
    return std::string{ std::data(contents), std::size(contents) };
}

// `server` serves the test asset `asset` at the returned URL
[[nodiscard]] inline std::string serve_asset(MockRpcServer& server, std::string_view const asset)
{
    server.serve_on_get(asset_contents(asset));
    return fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
}

class AppSessionRpcTest : public EmbeddedRpcSessionTest<TestSession>
{
public:
    // out of line: clang-analyzer would otherwise inline setup and teardown into every test
    AppSessionRpcTest();
    ~AppSessionRpcTest() override;

protected:
    static constexpr auto Gimp = "gimp-2.10.32-1-arm64.dmg.torrent"sv;

    // adds a paused torrent to the session directly, as another client would
    [[nodiscard]] tr_torrent_id_t add_torrent(std::string_view const filename, std::string_view const download_dir = {})
    {
        auto builder = tr_torrent_builder{ core_ };
        EXPECT_TRUE(builder.set_metainfo_from_file(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, filename)));
        if (!std::empty(download_dir)) {
            builder.set_download_dir(download_dir);
        }
        builder.set_paused(true);
        auto const* const tor = tr_torrentNew(&builder, nullptr);
        EXPECT_NE(nullptr, tor);

        // wait until the session thread has marked the verify that tr_torrentNew() queued
        auto done_promise = std::promise<void>{};
        auto done_future = done_promise.get_future();
        core_->run_in_session_thread([&done_promise] { done_promise.set_value(); });
        done_future.wait();

        return tor != nullptr ? tr_torrentId(tor) : tr_torrent_id_t{};
    }

    // Copies a test asset into the sandbox and returns the copy's path,
    // for a test that looks at what becomes of the file.
    [[nodiscard]] std::string copy_asset(std::string_view const asset, std::string_view const name = {}) const
    {
        auto path = fmt::format("{:s}/{:s}", sandbox_dir(), std::empty(name) ? asset : name);
        EXPECT_TRUE(tr_sys_path_copy(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), path));
        return path;
    }

    // writes a file that isn't a torrent into the sandbox and returns its path
    [[nodiscard]] std::string save_junk(std::string_view const name = "corrupt.torrent"sv) const
    {
        auto path = fmt::format("{:s}/{:s}", sandbox_dir(), name);
        EXPECT_TRUE(tr_file_save(path, "this is not a torrent"sv));
        return path;
    }

    // `resolve_add()`s `add` into `resolved_`, while `wanted_` lives
    void resolve(AddData const& add)
    {
        session_.resolve_add(add, wanted_, [this](std::optional<AddData> result) { resolved_ = std::move(result); });
    }

    // fetches every torrent and waits until the list has `n`
    [[nodiscard]] bool list_all(size_t const n)
    {
        session_.refresh_all_torrents(TorrentKeySet::MainAll);
        return loop_.pump_until([this, n] { return session_.torrents().size() == n; });
    }

    // Pumps until the session has answered every request sent so far.
    // It runs requests in order and answers `torrent_get` and `session_stats` as it runs them,
    // so their replies queue in order.
    void pump_replies()
    {
        std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    }

    // Repeats `refresh` and waits for its reply until `pred` holds, for state the
    // session reaches on its own thread after a request returns, e.g. a new torrent's
    // verify finishing or a removal being marked. Returns false if `timeout` passes first.
    template<typename Refresh, typename Pred>
    [[nodiscard]] bool refresh_until(
        Refresh refresh,
        Pred pred,
        std::chrono::milliseconds const timeout = std::chrono::seconds{ 10 })
    {
        auto const deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            refresh();
            pump_replies();
            std::ignore = loop_.quiet_for(std::chrono::milliseconds{ 20 }); // give the session thread a turn
        }

        return true;
    }

    // Asks the session for `id`'s `key` and returns `read(row)`, where `row` is
    // nullptr when the session lacks `id`. Some changes, e.g. tr_torrentRemove(),
    // finish on the session thread, so the session is the one to ask.
    template<typename Read>
    [[nodiscard]] auto read_session_row(tr_torrent_id_t const id, tr_quark const key, Read read)
    {
        auto params = tr_variant::Map{ 2U };
        params.try_emplace(TR_KEY_ids, make_list(id));
        params.try_emplace(TR_KEY_fields, make_list(tr_quark_get_string_view(key)));

        auto promise = std::promise<std::invoke_result_t<Read, tr_variant::Map const*>>{};
        auto future = promise.get_future();
        rpc_.exec(TR_KEY_torrent_get, std::move(params), [&promise, &read](RpcResponse const& response) {
            auto const* const args = response.result_map();
            auto const* const torrents = args != nullptr ? args->find_if<tr_variant::Vector>(TR_KEY_torrents) : nullptr;
            auto const* const row = torrents != nullptr && !std::empty(*torrents) ?
                torrents->front().get_if<tr_variant::Map>() :
                nullptr;
            promise.set_value(read(row));
        });
        return loop_.pump_until_ready(future);
    }

    [[nodiscard]] bool session_has(tr_torrent_id_t const id)
    {
        return read_session_row(id, TR_KEY_id, [](tr_variant::Map const* const row) { return row != nullptr; });
    }

    [[nodiscard]] std::string session_download_dir(tr_torrent_id_t const id)
    {
        return read_session_row(id, TR_KEY_download_dir, [](tr_variant::Map const* const row) {
            auto const dir = row != nullptr ? row->value_if<std::string_view>(TR_KEY_download_dir) : std::nullopt;
            return std::string{ dir.value_or(""sv) };
        });
    }

    // Gives the list a row for `id` that predates every edit. Seeded by hand: `edit_date`
    // has one-second resolution, so a fetch just before an edit could carry the same date.
    void seed_unedited_row(tr_torrent_id_t const id)
    {
        auto row = make_row(id, kv(TR_KEY_edit_date, 0), kv(TR_KEY_name, "unedited"sv));
        session_.torrents().update(make_args(make_list(std::move(row))), TorrentList::Coverage::Partial);
    }

    [[nodiscard]] tr_torrent_activity activity(tr_torrent_id_t const id) const
    {
        auto const* const tor = session_.torrents().find(id);
        return tor != nullptr ? tor->activity() : TR_STATUS_STOPPED;
    }

    [[nodiscard]] bool has_name(tr_torrent_id_t const id) const
    {
        auto const* const tor = session_.torrents().find(id);
        return tor != nullptr && tor->has_name();
    }

    // adds `asset` and waits until the list has it with its name
    void add_and_list(std::string_view const asset)
    {
        auto const n_listed = session_.torrents().size() + 1U;
        session_.add_torrent(AddData{ copy_asset(asset) });
        ASSERT_TRUE(loop_.pump_until([this, n_listed] {
            return session_.torrents().size() == n_listed && session_.torrents()[n_listed - 1U].has_name();
        }));
    }

    Emissions<Session::AddReport const&> reports_{ session_.torrent_add_report };
    Emissions<AddData const&, AddOptions const&> prompts_{ session_.torrent_add_prompt };
    Emissions<Session::Tag, Session::SetResult const&> set_done_{ session_.torrent_set_done };
    std::shared_ptr<int const> wanted_ = std::make_shared<int const>();
    std::optional<std::optional<AddData>> resolved_;
};

// A Session that runs its own session, kept off the network if it's an embedded one
// in the sandbox, and what its signals report.
class AppSessionLifecycleTest
    : public SandboxedTest
    , public SessionUnderTest<TestSession>
{
public:
    // out of line, as ~AppSessionRpcTest()
    AppSessionLifecycleTest();
    ~AppSessionLifecycleTest() override;

protected:
    static constexpr auto ErrorBody = R"({"jsonrpc":"2.0","id":1,"error":{"code":-32603,"message":"nope"}})"sv;

    // a daemon that answers every request with `result`
    [[nodiscard]] static MockRpcServer replying(std::string_view const result)
    {
        return MockRpcServer{ true, false, fmt::format(R"({{"jsonrpc":"2.0","id":1,"result":{:s}}})", result) };
    }

    void SetUp() override
    {
        tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), offline_settings(sandbox_dir()));
    }

    void set_remote_prefs(std::string_view const host, int const port)
    {
        prefs_.set(TR_KEY_remote_session_enabled, true);
        prefs_.set(TR_KEY_remote_session_host, std::string{ host });
        prefs_.set(TR_KEY_remote_session_port, port);
    }

    void start_on(MockRpcServer const& server)
    {
        set_remote_prefs("127.0.0.1"sv, server.port());
        session_.start();
    }

    // Starts on `server` and finishes the CSRF handshake, so each later request reaches it once.
    void start_negotiated(MockRpcServer const& server)
    {
        start_on(server);
        ASSERT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
    }

    // The next `torrent_add` that `server` receives, as sent. For use after `start_negotiated()`.
    [[nodiscard]] std::string next_add_body(MockRpcServer const& server)
    {
        auto adds = std::vector<std::string>{};
        auto const found = loop_.pump_until([this, &server, &adds] {
            adds.clear();
            std::ranges::copy_if(server.request_bodies(), std::back_inserter(adds), [](auto const& body) {
                return body.contains("torrent_add") || body.contains("torrent-add");
            });
            return std::size(adds) > n_adds_seen_;
        });
        EXPECT_TRUE(found);
        n_adds_seen_ = std::size(adds);
        return found ? adds.back() : std::string{};
    }

    // What `torrent_add_prompt` fires with once `url` has been requested with a prompt.
    [[nodiscard]] std::optional<AddData> prompted_add_for(std::string const& url)
    {
        auto prompted = std::optional<AddData>{};
        auto const tag = session_.torrent_add_prompt.connect_scoped(
            [&prompted](AddData const& add, AddOptions const& /*options*/) { prompted = add; });

        session_.request_add(AddData{ url }, Session::AddPrompt::Always);
        EXPECT_TRUE(loop_.pump_until([&prompted] { return prompted.has_value(); }));
        return prompted;
    }

    [[nodiscard]] bool pump_until_closed()
    {
        return loop_.pump_until([this] { return !session_.is_closing(); });
    }

    // the config dir's settings.json, byte for byte
    [[nodiscard]] std::vector<char> settings_file() const
    {
        auto bytes = std::vector<char>{};
        EXPECT_TRUE(tr_file_read(tr_sessionGetSettingsFilename(sandbox_dir()), bytes));
        return bytes;
    }

    // Holds the config dir as another process, e.g. a daemon on it, would. Destroying it lets go.
    [[nodiscard]] auto hold_config_dir() const
    {
        auto const close = [](tr_session* const holder) {
            tr_sessionClose(holder, 0.5);
        };
        return std::unique_ptr<tr_session, decltype(close)>{
            tr_sessionInit(sandbox_dir(), false, offline_settings(sandbox_dir())),
            close,
        };
    }

    [[nodiscard]] bool pump_until_port_tested()
    {
        return loop_.pump_until([this] { return !session_.port_test_pending(); });
    }

    // adds the test asset `filename` over RPC; true once the session has replied
    [[nodiscard]] bool add_over_rpc(std::string_view const filename, bool const paused)
    {
        auto params = tr_variant::Map{ 2U };
        params.try_emplace(TR_KEY_filename, fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, filename));
        params.try_emplace(TR_KEY_paused, paused);
        auto added = false;
        session_.send(TR_KEY_torrent_add, std::move(params), [&added](RpcResponse const& response) {
            EXPECT_TRUE(response.success());
            added = true;
        });
        return loop_.pump_until([&added] { return added; });
    }

    [[nodiscard]] tr::Settings saved_settings() const
    {
        return tr::settings::load(tr_sessionGetSettingsFilename(sandbox_dir()));
    }

    size_t n_adds_seen_ = 0U;
    int source_changes_ = 0;
    int stops_ = 0;
    int contentions_ = 0;
    std::vector<int64_t> updated_;
    std::vector<std::string> failed_;

private:
    sigslot::scoped_connection source_changed_connection_ = session_.source_changed.connect_scoped(
        [this] { ++source_changes_; });
    sigslot::scoped_connection stopped_connection_ = session_.stopped.connect_scoped([this] { ++stops_; });
    sigslot::scoped_connection contended_connection_ = session_.config_dir_contended.connect_scoped([this] { ++contentions_; });
    sigslot::scoped_connection updated_connection_ = session_.blocklist_updated.connect_scoped(
        [this](int64_t const n) { updated_.push_back(n); });
    sigslot::scoped_connection failed_connection_ = session_.blocklist_update_failed.connect_scoped(
        [this](std::optional<RequestError> const& error) { failed_.emplace_back(error ? error->message : std::string{}); });
};

} // namespace app_session_test
