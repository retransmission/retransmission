// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <cstdlib> // EXIT_FAILURE
#include <ctime> // std::time()
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple> // std::ignore
#include <type_traits> // std::invoke_result_t
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <gtest/gtest.h>

#include <sigslot/signal.hpp>

#include <libtransmission/crypto-utils.h>
#include <libtransmission/digest.h>
#include <libtransmission/file-utils.h>
#include <libtransmission/file.h>
#include <libtransmission/log.h>
#include <libtransmission/quark.h>
#include <libtransmission/session-id.h>
#include <libtransmission/serializer.h>
#include <libtransmission/session.h>
#include <libtransmission/torrent-builder.h>
#include <libtransmission/transmission.h>
#include <libtransmission/types.h>
#include <libtransmission/variant.h>

#include "libtransmission-app/add-data.h"
#include "libtransmission-app/interop.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session.h"
#include "libtransmission-app/startup-coordinator.h"
#include "libtransmission-app/session-source.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"

#include "mock-rpc-server.h"
#include "mock-rpc-session-test.h"
#include "session-fixtures.h"
#include "torrent-get-helpers.h"

namespace
{

using namespace std::literals;
using namespace tr::app;

// Run RpcClient continuations inline, for a Session whose client is never
// started: its only reply is the "not connected" error, which then runs inside
// exec() itself, on the test thread. A started client answers on the session
// thread, which UiThreadFunc forbids, so those tests pump a UiLoop instead.
// Not for set_torrents(): `torrent_set_done` would fire inside the call,
// before the caller holds the tag.
[[nodiscard]] RpcClient::UiThreadFunc inline_marshaler()
{
    return [](std::function<void()> const& fn) {
        fn();
    };
}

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

// A Session whose client is never started, so every reply is the inline "not connected" error.
class AppSessionTest : public TransmissionTest
{
protected:
    TestToolkit toolkit_{ inline_marshaler() };
    Prefs prefs_;
    TestSession session_{ std::string{}, prefs_, toolkit_ };
};

TEST_F(AppSessionTest, inhibitsSleepOnlyWhenLocalActiveAndEnabled)
{
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);

    EXPECT_FALSE(session_.should_inhibit_sleep()); // unknown type, nothing active

    session_.set_session_type(Session::Type::Local); // a local daemon
    EXPECT_FALSE(session_.should_inhibit_sleep()); // still nothing active

    session_.set_busy(true);
    EXPECT_TRUE(session_.should_inhibit_sleep()); // local + busy + enabled

    // toggling the preference is honored immediately
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, false);
    EXPECT_FALSE(session_.should_inhibit_sleep());
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    // a remote session never inhibits, even with active transfers
    session_.set_session_type(Session::Type::Remote);
    EXPECT_FALSE(session_.should_inhibit_sleep());

    // going non-local also forgets the busy state, so returning to a local
    // session starts clean instead of inheriting the earlier activity
    session_.set_session_type(Session::Type::Local);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// What a client may offer, by where the session runs. An unknown type offers nothing.
TEST_F(AppSessionTest, featuresFollowTheSessionType)
{
    struct Expected {
        std::string_view name;
        std::optional<Session::Type> type;
        bool local_filesystem;
        bool message_log;
        bool rpc_server_settings;
        bool sleep_inhibit;
    };

    static auto constexpr Rows = std::to_array<Expected>({
        { .name = "unknown",
          .type = std::nullopt,
          .local_filesystem = false,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = false },
        { .name = "embedded",
          .type = Session::Type::Embedded,
          .local_filesystem = true,
          .message_log = true,
          .rpc_server_settings = true,
          .sleep_inhibit = true },
        { .name = "local daemon",
          .type = Session::Type::Local,
          .local_filesystem = true,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = true },
        { .name = "remote daemon",
          .type = Session::Type::Remote,
          .local_filesystem = false,
          .message_log = false,
          .rpc_server_settings = false,
          .sleep_inhibit = false },
    });

    for (auto const& row : Rows) {
        SCOPED_TRACE(row.name);
        session_.set_session_type(row.type);
        EXPECT_EQ(row.local_filesystem, session_.is_local_filesystem());
        EXPECT_EQ(row.message_log, session_.has_message_log());
        EXPECT_EQ(row.rpc_server_settings, session_.has_rpc_server_settings());
        EXPECT_EQ(row.sleep_inhibit, session_.can_inhibit_sleep());
    }
}

TEST_F(AppSessionTest, typeChangedFiresOncePerChange)
{
    auto changes = Emissions{ session_.type_changed };

    session_.set_session_type(Session::Type::Local);
    session_.set_session_type(Session::Type::Local);
    EXPECT_EQ(1U, std::size(changes));

    session_.set_session_type(Session::Type::Remote);
    EXPECT_EQ(2U, std::size(changes));

    // stop() forgets the session, so its type is unknown until the next one reports
    session_.stop();
    EXPECT_EQ(3U, std::size(changes));
    EXPECT_FALSE(session_.is_local_filesystem());
}

// so a pending edit can still reach the session that the user made it for
TEST_F(AppSessionTest, stoppingFiresWhileTheSessionIsStillKnown)
{
    session_.set_session_type(Session::Type::Local);

    auto was_local = std::optional<bool>{};
    auto const tag = session_.stopping.connect_scoped([this, &was_local] { was_local = session_.is_local_filesystem(); });
    session_.stop();

    EXPECT_EQ(true, was_local);
    EXPECT_FALSE(session_.is_local_filesystem());
}

// message_level applies to this process's logger rather than being
// sent over RPC, so it works without any session at all.
TEST_F(AppSessionTest, appliesMessageLevelToTheProcessLogger)
{
    auto const old_level = tr_logGetLevel();
    auto const new_level = old_level == TR_LOG_DEBUG ? TR_LOG_INFO : TR_LOG_DEBUG;

    prefs_.set(TR_KEY_message_level, new_level);
    EXPECT_EQ(new_level, tr_logGetLevel());

    tr_logSetLevel(old_level);
}

// Importing only covers the session's own settings; an app pref that
// happens to be in the imported map must be left alone.
TEST_F(AppSessionTest, importingSettingsIgnoresAppPrefs)
{
    auto const old_statusbar = prefs_.get<bool>(TR_KEY_show_statusbar);

    auto settings = tr_variant::Map{ 2U };
    settings.insert_or_assign(TR_KEY_show_statusbar, !old_statusbar);
    settings.insert_or_assign(TR_KEY_peer_limit_global, 123);
    session_.import_session_settings(settings);

    EXPECT_EQ(old_statusbar, prefs_.get<bool>(TR_KEY_show_statusbar));
    EXPECT_EQ(123U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

// A session_get response reports the blocklist info;
// a response without it keeps the info from before.
TEST_F(AppSessionTest, importingSettingsReadsBlocklistInfo)
{
    using Updated = Session::BlocklistInfo::Updated;
    auto changes = Emissions{ session_.blocklist_info_changed };
    EXPECT_FALSE(session_.blocklist_info().rule_count.has_value());
    EXPECT_EQ(Updated::Unknown, session_.blocklist_info().updated);

    auto settings = tr_variant::Map{ 2U };
    settings.insert_or_assign(TR_KEY_blocklist_size, 42);
    settings.insert_or_assign(TR_KEY_blocklist_date, 1700000000);
    session_.import_session_settings(settings);
    session_.import_session_settings(tr_variant::Map{});
    EXPECT_EQ(1U, std::size(changes));

    auto const& info = session_.blocklist_info();
    EXPECT_EQ(info.rule_count, 42);
    EXPECT_EQ(Updated::At, info.updated);
    // Compare the counts, not the sys_seconds.
    // Printing a sys_seconds on failure needs std::to_chars for floating point, which old macOS lacks.
    EXPECT_EQ(info.updated_at.time_since_epoch().count(), 1700000000);

    settings.insert_or_assign(TR_KEY_blocklist_date, 0);
    session_.import_session_settings(settings);
    EXPECT_EQ(Updated::Never, session_.blocklist_info().updated);
    EXPECT_EQ(2U, std::size(changes));

    session_.clear_session_info();
    EXPECT_FALSE(session_.blocklist_info().rule_count.has_value());
    EXPECT_EQ(Updated::Unknown, session_.blocklist_info().updated);
    EXPECT_EQ(3U, std::size(changes));
}

// The recent download folders are the session's, so a forgotten session, or one that doesn't
// report them, leaves none, and they never land in the prefs, which outlive the session.
TEST_F(AppSessionTest, recentDownloadPathsAreTheSessions)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_download_paths, tr::serializer::to_variant(paths));
    session_.import_session_info(settings);
    EXPECT_EQ(paths, session_.recent_download_paths());
    EXPECT_FALSE(tr::app::prefs_is_core(TR_KEY_recent_download_paths));

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(std::empty(session_.recent_download_paths()));

    session_.import_session_info(settings);
    session_.stop();
    EXPECT_TRUE(std::empty(session_.recent_download_paths()));
}

// The recent locations are the session's: a session that doesn't report them, or a stopped one,
// leaves none, and torrents in no shared dir start at the download dir.
TEST_F(AppSessionTest, locationChoicesTakeTheRecentPathsTheSessionReported)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_relocate_paths, tr::serializer::to_variant(paths));
    session_.import_session_info(settings);
    EXPECT_EQ(paths, session_.location_choices({}).recent_paths);
    EXPECT_EQ("/a", session_.location_choices({}).location);

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(std::empty(session_.location_choices({}).recent_paths));

    session_.import_session_info(settings);
    session_.stop();
    EXPECT_TRUE(std::empty(session_.location_choices({}).recent_paths));
    EXPECT_EQ(prefs_.get<std::string>(TR_KEY_download_dir), session_.location_choices({}).location);
}

[[nodiscard]] tr_variant::Map make_stats_map(uint64_t const uploaded, uint64_t const downloaded, uint64_t const session_count)
{
    auto map = tr_variant::Map{ 3U };
    map.insert_or_assign(TR_KEY_uploaded_bytes, uploaded);
    map.insert_or_assign(TR_KEY_downloaded_bytes, downloaded);
    map.insert_or_assign(TR_KEY_session_count, session_count);
    return map;
}

TEST_F(AppSessionTest, importingStatsReadsBothRunsAndBusy)
{
    prefs_.set(TR_KEY_inhibit_desktop_hibernation, true);
    session_.set_session_type(Session::Type::Local);

    auto updates = Emissions{ session_.stats_updated };

    auto args = tr_variant::Map{ 3U };
    args.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    args.insert_or_assign(TR_KEY_cumulative_stats, make_stats_map(9000U, 3000U, 7U));
    args.insert_or_assign(TR_KEY_busy, true);
    session_.import_session_stats(args);

    EXPECT_EQ(1U, std::size(updates));
    EXPECT_EQ(300U, session_.stats().uploadedBytes);
    EXPECT_EQ(100U, session_.stats().downloadedBytes);
    EXPECT_EQ(1U, session_.stats().sessionCount);
    EXPECT_EQ(3.0, session_.stats().ratio.to_double());
    EXPECT_EQ(9000U, session_.cumulative_stats().uploadedBytes);
    EXPECT_EQ(7U, session_.cumulative_stats().sessionCount);
    EXPECT_EQ(3.0, session_.cumulative_stats().ratio.to_double());
    EXPECT_TRUE(session_.should_inhibit_sleep());

    // a reply without `busy` leaves it alone
    auto idle = tr_variant::Map{ 1U };
    idle.insert_or_assign(TR_KEY_current_stats, make_stats_map(301U, 100U, 1U));
    session_.import_session_stats(idle);
    EXPECT_EQ(2U, std::size(updates));
    EXPECT_EQ(301U, session_.stats().uploadedBytes);
    EXPECT_EQ(7U, session_.cumulative_stats().sessionCount);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    idle.insert_or_assign(TR_KEY_busy, false);
    session_.import_session_stats(idle);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// e.g. the statusbar after a switch to a daemon whose credentials prompt was cancelled
TEST_F(AppSessionTest, stopForgetsTheStats)
{
    auto args = tr_variant::Map{ 2U };
    args.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    args.insert_or_assign(TR_KEY_cumulative_stats, make_stats_map(9000U, 3000U, 7U));
    session_.import_session_stats(args);

    auto updates = 0;
    auto const tag = session_.stats_updated.connect_scoped([&updates] { ++updates; });
    session_.stop();

    EXPECT_EQ(1, updates);
    EXPECT_EQ(tr_session_stats{}.ratio, session_.stats().ratio);
    EXPECT_EQ(0U, session_.stats().uploadedBytes);
    EXPECT_EQ(0U, session_.stats().sessionCount);
    EXPECT_EQ(tr_session_stats{}.ratio, session_.cumulative_stats().ratio);
    EXPECT_EQ(0U, session_.cumulative_stats().uploadedBytes);
    EXPECT_EQ(0U, session_.cumulative_stats().sessionCount);
}

TEST_F(AppSessionTest, importingInfoReadsTheVersionAndType)
{
#ifdef __sun
    // tr_session_id::is_local() relies on file locking that Solaris lacks
    GTEST_SKIP();
#endif

    auto remote_version_changes = Emissions{ session_.remote_session_version_changed };
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_EQ(std::nullopt, session_.remote_session_version());

    // a session id is local while this machine holds its lock file
    auto const local_id = tr_session_id{ [] { return std::time(nullptr); } };
    auto args = tr_variant::Map{ 3U };
    args.insert_or_assign(TR_KEY_version, "4.2.0"sv);
    args.insert_or_assign(TR_KEY_session_id, local_id.sv());
    args.insert_or_assign(TR_KEY_peer_limit_global, 123);
    session_.import_session_info(args);

    EXPECT_EQ("4.2.0", session_.session_version());
    EXPECT_TRUE(session_.is_local_filesystem());
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(123U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    args.insert_or_assign(TR_KEY_session_id, "not-a-local-session"sv);
    session_.import_session_info(args);
    EXPECT_FALSE(session_.is_local_filesystem());

    // without a session id the type is unknown, and a reply without a version keeps the old one
    session_.set_session_type(Session::Type::Local);
    session_.import_session_info(tr_variant::Map{});
    EXPECT_FALSE(session_.is_local_filesystem());
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ("4.2.0", session_.session_version());

    session_.clear_session_info();
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_TRUE(std::empty(remote_version_changes));
}

// Session tests against a real embedded session, its replies pumped through a UiLoop.
auto constexpr Debian = "debian-11.2.0-amd64-DVD-1.iso.torrent"sv;
auto constexpr MagnetLink = "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567"sv;
auto constexpr Arch = "archlinux-2025.05.01-x86_64.iso.torrent"sv;

[[nodiscard]] std::string asset_contents(std::string_view const asset)
{
    auto contents = std::vector<char>{};
    EXPECT_TRUE(tr_file_read(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), contents));
    return std::string{ std::data(contents), std::size(contents) };
}

// `server` serves the test asset `asset` at the returned URL
[[nodiscard]] std::string serve_asset(MockRpcServer& server, std::string_view const asset)
{
    server.serve_on_get(asset_contents(asset));
    return fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
}

class AppSessionRpcTest : public EmbeddedRpcSessionTest<TestSession>
{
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

TEST_F(AppSessionRpcTest, aTorrentNamedLikeAnRpcKeyKeepsItsName)
{
    session_.add_torrent(AddData{ "magnet:?xt=urn:btih:0000000000000000000000000000000000000001&dn=peer-limit" });
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents().empty() && session_.torrents()[0].has_name(); }));
    EXPECT_EQ("peer-limit", session_.torrents()[0].name());
}

TEST_F(AppSessionRpcTest, syncsCorePrefsToTheSessionOverRpc)
{
    auto const new_limit = size_t{ 111 };
    ASSERT_NE(new_limit, tr_sessionGetPeerLimit(core_));

    prefs_.set(TR_KEY_peer_limit_global, new_limit);
    EXPECT_TRUE(loop_.pump_until([this]() { return tr_sessionGetPeerLimit(core_) == new_limit; }));
}

// session_set ignores a `uint16_t` setting unless it arrives as an int.
TEST_F(AppSessionRpcTest, syncsUint16PrefsToTheSessionOverRpc)
{
    auto const new_limit = uint16_t{ 45 };
    ASSERT_NE(new_limit, tr_sessionGetIdleLimit(core_));

    prefs_.set(TR_KEY_idle_seeding_limit, new_limit);
    EXPECT_TRUE(loop_.pump_until([this]() { return tr_sessionGetIdleLimit(core_) == new_limit; }));
}

TEST_F(AppSessionRpcTest, fetchesAMagnetLinkFromTheSession)
{
    auto const id = add_torrent(Debian);

    auto link = std::string{};
    session_.fetch_magnet_link(id, [&link](std::string_view const value) { link = value; });
    ASSERT_TRUE(loop_.pump_until([&link] { return !std::empty(link); }));
    EXPECT_TRUE(link.starts_with("magnet:?xt=urn:btih:")) << link;

    // a torrent the session lacks has no link to hand over
    auto called = false;
    session_.fetch_magnet_link(id + 1, [&called](std::string_view const /*value*/) { called = true; });
    pump_replies();
    EXPECT_FALSE(called);
}

// A session_get queued before our session_set carries the value being replaced;
// importing it would revert the pref until the next poll.
TEST_F(AppSessionRpcTest, importSkipsAKeyWithASessionSetInFlight)
{
    auto stale = tr_variant::Map{ 1U };
    stale.insert_or_assign(TR_KEY_peer_limit_global, 50);

    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 }); // its reply is queued until pumped
    EXPECT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    session_.import_session_settings(stale);
    EXPECT_EQ(111U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 0U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

// e.g. a text field commits its text when the imported value disables it
TEST_F(AppSessionRpcTest, anEditMadeDuringAnImportReachesTheSession)
{
    auto const tag = prefs_.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_speed_limit_up_enabled) {
            prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
        }
    });

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_speed_limit_up_enabled, !prefs_.get<bool>(TR_KEY_speed_limit_up_enabled));
    session_.import_session_settings(settings);
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_speed_limit_up_enabled));
    EXPECT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
}

// A spin box stepped twice has two sets in flight; the key stays guarded until both are answered.
TEST_F(AppSessionRpcTest, importSkipsAKeyUntilEverySessionSetIsAnswered)
{
    auto stale = tr_variant::Map{ 1U };
    stale.insert_or_assign(TR_KEY_peer_limit_global, 50);

    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 112 });
    EXPECT_EQ(2U, session_.pending_session_sets(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 1U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(112U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.pending_session_sets(TR_KEY_peer_limit_global) == 0U; }));
    session_.import_session_settings(stale);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

TEST_F(AppSessionRpcTest, aStopClearsTheGuardOfASessionSetInFlight)
{
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    ASSERT_EQ(1U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    session_.stop();
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
}

// A daemon's is for its own watch folder. This client's says what happens to the files that the user opens.
TEST_F(AppSessionTest, importLeavesTheTrashSettingAlone)
{
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_trash_original_torrent_files, true);
    session_.import_session_settings(settings);
    EXPECT_FALSE(prefs_.get<bool>(TR_KEY_trash_original_torrent_files));
}

// The next session's settings replace it, so say so. It fails at once, so it can't pin its key.
TEST_F(AppSessionTest, aSessionSetWithNoSessionIsReported)
{
    auto failures = Emissions{ session_.session_set_failed };
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    ASSERT_EQ(1U, std::size(failures));
    EXPECT_EQ(RequestError::Kind::NotConnected, failures.front().kind);

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_limit_global, 50);
    session_.import_session_settings(settings);
    EXPECT_EQ(50U, prefs_.get<size_t>(TR_KEY_peer_limit_global));
}

// A toolkit's event queue outlives the Session, so a reply may be delivered after it is gone.
TEST_F(AppSessionRpcTest, aReplyToADestroyedSessionDoesNothing)
{
    auto prefs = Prefs{};
    auto session = std::make_unique<TestSession>(std::string{}, prefs, toolkit_);
    session->rpc().start(core_);

    prefs.set(TR_KEY_peer_limit_global, size_t{ 111 });
    session.reset();

    // the reply comes once the Session's client is gone, which drops it
    EXPECT_TRUE(loop_.pump_until([this] { return tr_sessionGetPeerLimit(core_) == 111U; }));
    std::ignore = loop_.quiet_for(100ms);
}

TEST_F(AppSessionRpcTest, refreshAllTorrentsFetchesEveryTorrent)
{
    auto const id1 = add_torrent(Debian);
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
    EXPECT_TRUE(has_name(id1));

    // a listed refresh only reaches the torrents it names
    auto const id2 = add_torrent(Arch);
    session_.refresh_torrents({ id1 }, TorrentKeySet::MainStats);
    pump_replies();
    EXPECT_EQ(1U, session_.torrents().size());

    session_.refresh_all_torrents(TorrentKeySet::MainStats);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 2U; }));
    EXPECT_NE(nullptr, session_.torrents().find(id2));
}

TEST_F(AppSessionRpcTest, refreshActiveTorrentsIsPartialAndAppliesRemoved)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));

    // the session marks the removal on its own thread, so one poll may be too early to carry it
    tr_torrentRemove(tr_torrentFindFromId(core_, id2), false);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_active_torrents(); },
        [this, id2] { return session_.torrents().find(id2) == nullptr; }));
    EXPECT_NE(nullptr, session_.torrents().find(id1));
}

TEST_F(AppSessionRpcTest, refreshTorrentsWithNoIdsSendsNothing)
{
    session_.refresh_torrents({}, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.quiet_for(50ms));
}

// A stats-only row has no name, so the list asks for its info; the Session fetches it.
TEST_F(AppSessionRpcTest, aTorrentThatNeedsInfoGetsMainAll)
{
    auto need_info = TorrentList::Ids{};
    auto const tag = session_.torrents().changed.connect_scoped([&need_info](TorrentList::Changes const& changes) {
        need_info.insert(std::end(need_info), std::begin(changes.need_info), std::end(changes.need_info));
    });

    auto const id = add_torrent(Debian);
    session_.refresh_all_torrents(TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id] { return has_name(id); }));
    EXPECT_EQ(TorrentList::Ids{ id }, need_info);
}

// `labels` is in `MainAll` but not `MainStats`, so only the Session's reaction to `edited` can fetch it.
TEST_F(AppSessionRpcTest, anEditedTorrentGetsMainAll)
{
    auto const id = add_torrent(Debian);

    // another client labels the torrent
    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_ids, make_list(id));
    params.try_emplace(TR_KEY_labels, make_list("linux"sv));
    rpc_.exec(TR_KEY_torrent_set, std::move(params), {});

    // the list's copy predates that edit
    seed_unedited_row(id);
    ASSERT_TRUE(has_name(id));
    ASSERT_TRUE(std::empty(session_.torrents().find(id)->labels()));

    session_.refresh_torrents({ id }, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id] {
        auto const& fetched = session_.torrents().find(id)->labels();
        return std::size(fetched) == 1U && fetched.front() == "linux";
    }));
}

// TransmissionTest's suite setup brings up networking (Winsock on Windows) before the mock server binds.
class AppSessionErrorReplyTest
    : public TransmissionTest
    , public SessionUnderTest<>
{
};

// `hash_string` values, for the tests that list torrents by info hash
auto constexpr AlphaHash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv;
auto constexpr BravoHash = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"sv;

// An error reply may carry a partial `data.result`; applied as a complete list, it would empty the list.
TEST_F(AppSessionErrorReplyTest, leavesTheListAlone)
{
    static auto constexpr ErrorBody =
        R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"bad fields","data":{"result":{"torrents":[]}}}})"sv;
    auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ ErrorBody } };
    rpc_.start(server.url());

    auto const row = make_row(1, kv(TR_KEY_name, "kept"sv));
    session_.torrents().update(make_args(make_list(row.clone())), TorrentList::Coverage::Partial);
    ASSERT_EQ(1U, session_.torrents().size());

    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the fetch's reply landed before this one
    loop_.drain();
    EXPECT_EQ(1U, session_.torrents().size());
}

// A network error can end with the daemon still running, its torrents numbered as before.
TEST_F(AppSessionErrorReplyTest, aReplyAfterANetworkErrorKeepsTheList)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    auto info = tr_variant::Map{ 1U };
    info.try_emplace(TR_KEY_version, "4.0"sv);
    session_.import_session_info(info);
    session_.test_port();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.port_status(TR_AF_INET) == Session::PortStatus::Error; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto reconnects = Emissions{ session_.reconnected };
    auto renumberings = Emissions{ session_.renumbered };
    auto removals = Emissions{ session_.torrents().rows_removing };

    rpc_.start(server.url());
    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&reconnects] { return std::size(reconnects) == 1U; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the reconnect's own refresh landed before this one
    loop_.drain();

    EXPECT_TRUE(std::empty(renumberings));
    EXPECT_TRUE(std::empty(removals)) << "a view keeps its selection";
    ASSERT_EQ(1U, session_.torrents().size());
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ("listed"sv, tor->name());
    EXPECT_EQ("4.0"sv, session_.session_version());
    EXPECT_EQ(Session::PortStatus::Unknown, session_.port_status(TR_AF_INET));
}

// A daemon that restarted may have renumbered its torrents and changed its settings, and its replies
// show it whether or not a network error came between, e.g. after a restart between two polls.
TEST_F(AppSessionErrorReplyTest, aReplyThatRenumbersTheTorrentsClearsTheListAndTheSessionInfo)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(server.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    auto const recent = std::vector<std::string>{ "/a" };
    auto info = tr_variant::Map{ 3U };
    info.try_emplace(TR_KEY_version, "4.0"sv);
    info.try_emplace(TR_KEY_session_id, "not-a-local-session"sv);
    info.try_emplace(TR_KEY_recent_download_paths, tr::serializer::to_variant(recent));
    session_.import_session_info(info);
    auto stats = tr_variant::Map{ 1U };
    stats.insert_or_assign(TR_KEY_current_stats, make_stats_map(300U, 100U, 1U));
    session_.import_session_stats(stats);

    auto reconnects = Emissions{ session_.reconnected };
    auto type_changes = Emissions{ session_.type_changed };
    auto listed_at_renumbering = std::vector<size_t>{};
    auto version_at_renumbering = std::string{};
    auto const tag = session_.renumbered.connect_scoped([&] {
        listed_at_renumbering.push_back(session_.torrents().size());
        version_at_renumbering = session_.session_version();
    });

    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&listed_at_renumbering] { return !std::empty(listed_at_renumbering); }));
    EXPECT_EQ(std::vector<size_t>{ 0U }, listed_at_renumbering);
    EXPECT_TRUE(std::empty(version_at_renumbering));
    EXPECT_TRUE(std::empty(reconnects));
    // a renumbering keeps the type, recent paths and stats, so the dialogs that follow them don't flicker
    EXPECT_TRUE(std::empty(type_changes));
    EXPECT_EQ(recent, session_.recent_download_paths());
    EXPECT_EQ(300U, session_.stats().uploadedBytes);

    // the refetch lists the torrent the session numbers 1 now
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().find(1) != nullptr; }));
    loop_.drain();
    EXPECT_EQ(std::vector<size_t>{ 0U }, listed_at_renumbering);
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_FALSE(tor->has_name());
}

// e.g. the first reply from a daemon that restarted
TEST_F(AppSessionErrorReplyTest, aRenumberingReplyMayEndANetworkError)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"bravo","hash_string":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"}]}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto reconnects = Emissions{ session_.reconnected };
    auto renumberings = Emissions{ session_.renumbered };

    rpc_.start(server.url());
    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&reconnects] { return std::size(reconnects) == 1U; }));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().find(1) != nullptr; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    loop_.drain();

    EXPECT_EQ(1U, std::size(renumberings));
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ("bravo"sv, tor->name());
}

// A reply that ends a network error is applied like any other, as is the re-fetch it leads to.
TEST_F(AppSessionErrorReplyTest, aReconnectingSetKeepsItsFollowUpRefetch)
{
    static auto constexpr DetailBody =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"listed","hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","peer_limit":42}]}})"sv;
    static auto constexpr EmptyBody = R"({"jsonrpc":"2.0","id":1,"result":{}})"sv;
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get()](evhttp_request* const req) {
        auto const body = srv->lastRequest().body;
        // only `DetailPoll` asks for `peer_limit`; `MainAll` gets an empty result so it cannot mask a dropped refetch
        auto const reply = body.contains("\"peer_limit\"") && body.contains("\"torrent_get\"") ? DetailBody : EmptyBody;
        tr::test::LoopbackServer::reply(req, 200, "OK", reply);
    });
    rpc_.start(garbled.url());

    session_.torrents().update(
        make_args(
            make_list(make_row(1, kv(TR_KEY_name, "listed"sv), kv(TR_KEY_hash_string, AlphaHash), kv(TR_KEY_peer_limit, 7)))),
        TorrentList::Coverage::Partial);
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    ASSERT_TRUE(session_.has_network_error());

    auto done_tags = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done_tags](Session::Tag const tag, Session::SetResult const& /*result*/) { done_tags.push_back(tag); });

    rpc_.start(server->url("/transmission/rpc"));
    auto const tag = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 42);
    ASSERT_NE(Session::Tag{}, tag);
    ASSERT_TRUE(loop_.pump_until([&done_tags] { return !std::empty(done_tags); }));
    loop_.drain();
    auto const* const tor = session_.torrents().find(1);
    ASSERT_NE(nullptr, tor);
    EXPECT_EQ(42U, tor->peer_limit());
}

// A fetch sent before a renumbering cleared the list is dropped when its reply arrives.
TEST_F(AppSessionErrorReplyTest, aFetchFromBeforeAClearIsDropped)
{
    static auto constexpr Body =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"name":"stale","hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ Body } };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    session_.refresh_active_torrents();
    session_.torrents().clear();

    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    loop_.drain();
    EXPECT_EQ(0U, session_.torrents().size());
}

// e.g. a folder of .torrent files dropped on the window
TEST_F(AppSessionErrorReplyTest, aBurstOfAddsIsFetchedInOneGo)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true,
                                       /*require_auth=*/false,
                                       R"({"jsonrpc":"2.0","id":1,"result":{"torrent_added":{"id":3}}})" };
    rpc_.start(server.url());
    for (int i = 0; i < 3; ++i) {
        session_.add_torrent(AddData{ MagnetLink });
    }

    auto const n_requests = [&server](std::string_view const method) {
        return std::ranges::count_if(server.request_bodies(), [method](auto const& body) {
            return parse_request(body).method == method;
        });
    };
    ASSERT_TRUE(loop_.pump_until([&n_requests] { return n_requests("torrent_get"sv) != 0; }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // so a second fetch would have been sent
    EXPECT_LE(3, n_requests("torrent_add"sv)); // the first try may get a 409
    EXPECT_EQ(1, n_requests("torrent_get"sv));
}

// On a slow link, a poll's long reply may arrive after the short one to a later removal.
TEST_F(AppSessionErrorReplyTest, aPollFromBeforeARemovalDoesNotReviveTheTorrent)
{
    static auto constexpr PollBody =
        R"({"jsonrpc":"2.0","id":1,"result":{"torrents":[{"id":1,"hash_string":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}]}})"sv;
    static auto constexpr EmptyBody = R"({"jsonrpc":"2.0","id":1,"result":{}})"sv;
    auto poll = std::atomic<evhttp_request*>{ nullptr };
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get(), &poll](evhttp_request* const req) {
        auto const body = srv->lastRequest().body;
        if (body.contains("recently")) { // `recently_active`, in either style of name
            poll = req; // answered along with a request for the stats
            return;
        }
        if (auto* const held = body.contains("stats") ? poll.exchange(nullptr) : nullptr; held != nullptr) {
            tr::test::LoopbackServer::reply(held, 200, "OK", PollBody);
        }
        tr::test::LoopbackServer::reply(req, 200, "OK", EmptyBody);
    });
    rpc_.start(server->url("/transmission/rpc"));
    session_.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);

    session_.refresh_active_torrents();
    ASSERT_TRUE(loop_.pump_until([&poll] { return poll != nullptr; }));
    session_.remove_torrents({ session_.torrents().find(1)->hash() }, false);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().empty(); }));

    auto n_replies = 0;
    auto const conn = rpc_.network_response.connect_scoped([&n_replies](bool const /*answered*/) { ++n_replies; });
    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&n_replies] { return n_replies == 2; }));
    EXPECT_EQ(0U, session_.torrents().size());
}

// e.g. a tracker added to many torrents, each with a list of its own
TEST_F(AppSessionErrorReplyTest, aBurstOfEditsIsReFetchedInOneGo)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };
    auto tags = std::vector<Session::Tag>{};
    for (auto const id : { 1, 2, 3 }) {
        tags.push_back(session_.set_torrents({ id }, TR_KEY_peer_limit, 7));
    }
    ASSERT_TRUE(loop_.pump_until([&done] { return std::size(done) == 3U; }));
    loop_.drain();

    auto n_gets = 0;
    for (auto const& body : server.request_bodies()) {
        if (auto const request = parse_request(body); request.method == "torrent_get"sv) {
            ++n_gets;
            EXPECT_EQ((std::vector<tr_torrent_id_t>{ 1, 2, 3 }), request.ids);
        }
    }
    EXPECT_EQ(1, n_gets);
}

// A reply that never comes holds up only the edits that share its re-fetch.
TEST_F(AppSessionErrorReplyTest, aStalledEditHoldsUpNoEditOfAnotherKind)
{
    auto const server = tr::test::LoopbackServer::create();
    ASSERT_TRUE(server);
    server->setHandler([srv = server.get()](evhttp_request* const req) {
        auto body = srv->lastRequest().body;
        std::ranges::replace(body, '-', '_'); // the client may use either style of name
        if (!body.contains("torrent_set") || !body.contains("peer_limit")) {
            tr::test::LoopbackServer::reply(req, 200, "OK", R"({"jsonrpc":"2.0","id":1,"result":{}})");
        }
    });
    rpc_.start(server->url("/transmission/rpc"));

    auto done = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done](Session::Tag const tag, Session::SetResult const& /*result*/) { done.push_back(tag); });
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    auto const tag = session_.set_torrents({ 1 }, TR_KEY_tracker_list, "a"s, TorrentKeySet::DetailPollTrackers);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    EXPECT_EQ(std::vector{ tag }, done);
}

// e.g. a local daemon that has quit, so sleep would interrupt nothing
TEST_F(AppSessionErrorReplyTest, aNetworkErrorLetsTheMachineSleep)
{
    auto const garbled = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not json" };
    rpc_.start(garbled.url());
    session_.set_session_type(Session::Type::Local);
    auto stats = tr_variant::Map{ 1U };
    stats.insert_or_assign(TR_KEY_busy, true);
    session_.import_session_stats(stats);
    EXPECT_TRUE(session_.should_inhibit_sleep());

    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);
    EXPECT_FALSE(session_.should_inhibit_sleep());
}

// A pre-renumbering `set_torrents()` still fires `torrent_set_done` without re-fetching its stale ids.
TEST_F(AppSessionErrorReplyTest, aSetFromBeforeAClearSkipsItsRefetch)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true };
    rpc_.start(server.url());
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats);

    auto done_tags = std::vector<Session::Tag>{};
    auto const conn = session_.torrent_set_done.connect_scoped(
        [&done_tags](Session::Tag const tag, Session::SetResult const& /*result*/) { done_tags.push_back(tag); });

    auto const tag = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_NE(Session::Tag{}, tag);
    session_.torrents().clear();

    ASSERT_TRUE(loop_.pump_until([&done_tags] { return !std::empty(done_tags); }));
    loop_.drain();
    EXPECT_EQ((std::vector{ tag }), done_tags);

    for (auto const& body : server.request_bodies()) {
        EXPECT_NE("torrent_get"sv, parse_request(body).method);
    }
}

class AppSessionRemoveTest : public MockRpcSessionTest
{
protected:
    void SetUp() override
    {
        connect();
    }

    void list(tr_torrent_id_t const alpha_id, tr_torrent_id_t const bravo_id)
    {
        session_.torrents().update(
            make_args(make_list(
                make_row(alpha_id, kv(TR_KEY_name, "alpha"sv), kv(TR_KEY_hash_string, AlphaHash)),
                make_row(bravo_id, kv(TR_KEY_name, "bravo"sv), kv(TR_KEY_hash_string, BravoHash)))),
            TorrentList::Coverage::Complete);
    }

    // waits until a `torrent_remove` is answered, then returns every `torrent_remove` sent since the previous call
    [[nodiscard]] std::vector<Request> answered_removes()
    {
        auto const removes = [this] {
            auto requests = std::vector<Request>{};
            auto const bodies = server_.request_bodies();
            for (auto iter = std::begin(bodies) + static_cast<std::ptrdiff_t>(seen_); iter != std::end(bodies); ++iter) {
                if (auto request = parse_request(*iter); request.method == "torrent_remove"sv) {
                    requests.push_back(std::move(request));
                }
            }
            return requests;
        };
        EXPECT_TRUE(loop_.pump_until([&removes] { return !std::empty(removes()); }));
        std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the remove's reply landed before this one
        loop_.drain();
        auto result = removes();
        seen_ = std::size(server_.request_bodies());
        return result;
    }
};

// A prompt takes the hashes before the user answers, and a daemon that restarts meanwhile
// may give a torrent's id to another.
TEST_F(AppSessionRemoveTest, removeNamesItsTorrentsByHash)
{
    list(1, 2);

    session_.remove_torrents({ tr_sha1_from_string(AlphaHash).value_or(tr_sha1_digest_t{}) }, true);

    // the restart renumbers the list before the session answers
    session_.torrents().clear();
    list(2, 1);

    auto const requests = answered_removes();
    ASSERT_EQ(1U, std::size(requests));
    auto const& request = requests.front();
    EXPECT_EQ(std::optional{ true }, request.params.value_if<bool>(TR_KEY_delete_local_data));
    EXPECT_EQ(
        std::optional{ std::vector{ std::string{ AlphaHash } } },
        tr::serializer::to_value<std::vector<std::string>>(request.params, TR_KEY_ids));

    // the renumbering cleared the list since, so the next poll decides
    EXPECT_NE(nullptr, session_.torrents().find(2));
}

// e.g. another client adds it again before the session answers
TEST_F(AppSessionRemoveTest, aRemoveLeavesTheTorrentAddedAgainMeanwhile)
{
    list(1, 2);

    session_.remove_torrents({ tr_sha1_from_string(AlphaHash).value_or(tr_sha1_digest_t{}) }, false);
    session_.torrents().update(
        make_args(make_list(make_row(3, kv(TR_KEY_hash_string, AlphaHash)))),
        TorrentList::Coverage::Partial);
    ASSERT_EQ(nullptr, session_.torrents().find(1));

    ASSERT_EQ(1U, std::size(answered_removes()));
    EXPECT_NE(nullptr, session_.torrents().find(3));
    EXPECT_NE(nullptr, session_.torrents().find(2));
}

// e.g. a session that predates the method
TEST_F(AppSessionErrorReplyTest, aFailedStatsResetFiresTheSignal)
{
    static auto constexpr ErrorBody = R"({"jsonrpc":"2.0","id":1,"error":{"code":-32601,"message":"Method not found"}})"sv;
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, std::string{ ErrorBody } };
    rpc_.start(server.url());

    auto failures = Emissions{ session_.session_stats_reset_failed };
    auto updates = Emissions{ session_.stats_updated };

    session_.reset_session_stats();
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_EQ("Method not found"sv, failures.front().message);
    loop_.drain();
    EXPECT_TRUE(std::empty(updates));
}

// e.g. Preferences sends several as it closes
TEST_F(AppSessionErrorReplyTest, aBurstOfRefusedEditsMakesOneReport)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true,
                                       /*require_auth=*/false,
                                       R"({"jsonrpc":"2.0","id":1,"error":{"code":-32602,"message":"no"}})" };
    rpc_.start(server.url());
    auto set_failures = Emissions{ session_.session_set_failed };
    auto edit_failures = Emissions{ session_.torrent_edit_failed };

    for (auto const n_bursts : { 1U, 2U }) {
        prefs_.set(TR_KEY_download_dir, fmt::format("relative/{:d}", n_bursts));
        prefs_.set(TR_KEY_peer_limit_global, 100U + n_bursts);
        std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
        std::ignore = session_.set_torrents({ 1 }, TR_KEY_labels, std::vector{ "a"s });
        ASSERT_TRUE(
            loop_.pump_until([&] { return std::size(set_failures) == n_bursts && std::size(edit_failures) == n_bursts; }));
        loop_.drain();
        EXPECT_EQ(n_bursts, std::size(set_failures));
        EXPECT_EQ(n_bursts, std::size(edit_failures));
    }
    EXPECT_EQ("no"sv, set_failures.front().message);
    EXPECT_EQ("no"sv, edit_failures.front().message);

    // the caller reports it
    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };
    std::ignore = session_.set_torrents(
        { 1 },
        TR_KEY_tracker_list,
        "http://example.com/announce"s,
        TorrentKeySet::DetailPollTrackers,
        Session::RefusalReport::Caller);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    EXPECT_EQ(2U, std::size(edit_failures));
}

// The connection's own indicator says that the daemon is unreachable.
TEST_F(AppSessionErrorReplyTest, anEditThatNeverArrivesMakesNoReport)
{
    auto const server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/false, "not a reply" };
    rpc_.start(server.url());
    auto set_failures = Emissions{ session_.session_set_failed };
    auto edit_failures = Emissions{ session_.torrent_edit_failed };
    auto done = Emissions<Session::Tag, Session::SetResult const&>{ session_.torrent_set_done };

    prefs_.set(TR_KEY_peer_limit_global, 101U);
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_TRUE(loop_.pump_until([&done] { return !std::empty(done); }));
    std::ignore = exec_and_wait(rpc_, loop_, TR_KEY_session_stats); // the pref's reply landed before this one
    EXPECT_TRUE(session_.has_network_error());
    EXPECT_TRUE(std::empty(set_failures));
    EXPECT_TRUE(std::empty(edit_failures));
}

// A toolkit's event queue outlives the Session, so a torrent_get reply may be delivered after it is gone.
TEST_F(AppSessionRpcTest, aTorrentReplyToADestroyedSessionDoesNothing)
{
    std::ignore = add_torrent(Debian);

    auto session = std::make_unique<TestSession>(std::string{}, prefs_, toolkit_);
    session->rpc().start(core_);
    session->refresh_all_torrents(TorrentKeySet::MainAll);
    session.reset();

    // the reply comes once the Session's client is gone, which drops it
    pump_replies();
}

TEST_F(AppSessionRpcTest, verbsWithNoIdsSendNothing)
{
    session_.send_torrent_verb(TR_KEY_torrent_start, {});
    session_.remove_torrents({}, false);
    session_.set_torrent_location({}, sandbox_dir(), false);
    session_.rename_torrent_path({}, "old", "new");

    EXPECT_EQ(Session::Tag{}, session_.set_torrents({}, TR_KEY_peer_limit, 7));

    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_TRUE(std::empty(set_done_));
}

// No poller exists, so only the verb's own re-fetch can update the list.
TEST_F(AppSessionRpcTest, startReFetchesItsTorrents)
{
    // a new torrent may verify first; start from one the list sees plainly stopped
    auto const id = add_torrent(Debian);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainAll); },
        [this, id] { return has_name(id) && activity(id) == TR_STATUS_STOPPED; }));

    session_.send_torrent_verb(TR_KEY_torrent_start, { id });
    EXPECT_TRUE(loop_.pump_until([this, id] { return activity(id) != TR_STATUS_STOPPED; }));
}

// The list starts empty each time, so the row can only come from the verb's re-fetch.
TEST_F(AppSessionRpcTest, everyVerbReFetchesItsTorrents)
{
    auto const id = add_torrent(Debian);

    for (
        auto const method : { TR_KEY_torrent_stop,
                              TR_KEY_torrent_verify,
                              TR_KEY_torrent_reannounce,
                              TR_KEY_queue_move_top,
                              TR_KEY_queue_move_up,
                              TR_KEY_queue_move_down,
                              TR_KEY_queue_move_bottom,
                              TR_KEY_torrent_start_now }) {
        session_.torrents().clear();
        session_.send_torrent_verb(method, { id, id });
        // the stats-only row needs info, so a `MainAll` fetch follows; let it land before the next clear()
        EXPECT_TRUE(loop_.pump_until([this, id] { return has_name(id); }));
    }
}

TEST_F(AppSessionRpcTest, startAllReachesEveryTorrent)
{
    // new torrents may verify first; start from two the list sees plainly stopped
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainAll); },
        [this, id1, id2] {
            return session_.torrents().size() == 2U && activity(id1) == TR_STATUS_STOPPED && activity(id2) == TR_STATUS_STOPPED;
        }));

    // A torrent that is still verifying starts when its check ends, which can be after
    // the verb's own re-fetch, so ask again until both have started.
    session_.send_torrent_verb_to_all(TR_KEY_torrent_start);
    EXPECT_TRUE(refresh_until(
        [this] { session_.refresh_all_torrents(TorrentKeySet::MainStats); },
        [this, id1, id2] { return activity(id1) != TR_STATUS_STOPPED && activity(id2) != TR_STATUS_STOPPED; }));
}

// The `_all` verbs re-fetch every torrent, a complete fetch, so the list also learns of removals.
TEST_F(AppSessionRpcTest, theAllVerbsDropTheTorrentsTheSessionLacks)
{
    auto const kept = add_torrent(Debian);

    // a torrent per verb: the first `gone` may still be closing when the second is added
    for (auto const& [method, filename] : { std::pair{ TR_KEY_torrent_start, Arch }, std::pair{ TR_KEY_torrent_stop, Gimp } }) {
        auto const gone = add_torrent(filename);
        ASSERT_TRUE(list_all(2U));

        tr_torrentRemove(tr_torrentFindFromId(core_, gone), false);

        session_.send_torrent_verb_to_all(method);
        EXPECT_TRUE(loop_.pump_until([this, gone] { return session_.torrents().find(gone) == nullptr; }));
        EXPECT_NE(nullptr, session_.torrents().find(kept));
    }
}

// A complete re-fetch answered after stop() is a network error, so it removes nothing.
TEST_F(AppSessionRpcTest, startAllAfterStopRemovesNothing)
{
    auto const id2 = add_torrent(Arch);
    std::ignore = add_torrent(Debian);
    ASSERT_TRUE(list_all(2U));

    tr_torrentRemove(tr_torrentFindFromId(core_, id2), false);

    // the start's reply is the only one in flight; running it sends the re-fetch
    session_.send_torrent_verb_to_all(TR_KEY_torrent_start);
    ASSERT_TRUE(loop_.pump_one(10s));
    rpc_.stop();

    std::ignore = loop_.quiet_for(50ms);
    EXPECT_EQ(2U, session_.torrents().size());
}

// The user hears of each torrent they add, even one that the session's first list already has.
TEST_F(AppSessionRpcTest, anAddMadeBeforeTheFirstListIsReportedAsAdded)
{
    auto added = std::vector<tr_torrent_id_t>{};
    auto const tag = session_.torrents().changed.connect_scoped([&added](TorrentList::Changes const& changes) {
        added.insert(std::end(added), std::begin(changes.added), std::end(changes.added));
    });

    session_.add_torrent(AddData{ copy_asset(Arch) });
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([&added] { return !std::empty(added); }));
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    pump_replies();
    EXPECT_EQ(1U, std::size(added));
}

TEST_F(AppSessionRpcTest, queueMoveReFetchesEachPositionItShifts)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));
    ASSERT_LT(session_.torrents().find(id1)->queue_position(), session_.torrents().find(id2)->queue_position());

    session_.send_torrent_verb(TR_KEY_queue_move_top, { id2 });
    EXPECT_TRUE(loop_.pump_until([this, id2] { return session_.torrents().find(id2)->queue_position() == 0U; }));
    EXPECT_EQ(1U, session_.torrents().find(id1)->queue_position());
}

TEST_F(AppSessionRpcTest, removeDropsTheRowsAtOnce)
{
    auto const id1 = add_torrent(Debian);
    auto const id2 = add_torrent(Arch);
    ASSERT_TRUE(list_all(2U));

    session_.remove_torrents({ session_.torrents().find(id2)->hash() }, false);
    EXPECT_TRUE(loop_.pump_until([this, id2] { return session_.torrents().find(id2) == nullptr; }));
    EXPECT_NE(nullptr, session_.torrents().find(id1));
    EXPECT_FALSE(session_has(id2));
}

// The session moves asynchronously and marks the torrent edited when done; `edited` fetches `MainAll`.
TEST_F(AppSessionRpcTest, setLocationReachesTheListThroughEdited)
{
    auto const id = add_torrent(Debian);
    seed_unedited_row(id);

    auto const location = fmt::format("{:s}/b", sandbox_dir());
    session_.set_torrent_location({ id }, location, false);
    ASSERT_TRUE(loop_.pump_until([this, id, &location] { return session_download_dir(id) == location; }));
    EXPECT_NE(location, session_.torrents().find(id)->download_dir().sv());

    // `download_dir` is in `MainAll`, not `MainStats`
    session_.refresh_torrents({ id }, TorrentKeySet::MainStats);
    EXPECT_TRUE(loop_.pump_until([this, id, &location] { return session_.torrents().find(id)->download_dir() == location; }));
}

TEST_F(AppSessionRpcTest, renameFailureFiresTheSignal)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "no-such", "x");
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    ASSERT_EQ(1U, std::size(failures));
    auto const& failure = failures.front();
    EXPECT_EQ("no-such", failure.old_path);
    EXPECT_EQ("x", failure.new_name);
    EXPECT_EQ(RequestError::Kind::Refused, failure.error.kind);
    EXPECT_FALSE(std::empty(failure.error.message));
    EXPECT_EQ(nullptr, session_.torrents().find(id));
}

// Neither path exists, so a sent rename would fail.
TEST_F(AppSessionRpcTest, aRenameThatKeepsTheNameSendsNothing)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "no-such", "no-such");
    session_.rename_torrent_path({ id }, "no-such/dir", "dir");
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_TRUE(std::empty(failures));

    session_.rename_torrent_path({ id }, "no-such/dir", "no-such");
    EXPECT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(1U, std::size(failures));
}

// `name` is in `Rename` but not `MainStats`, and the list's row is seeded, so only the re-fetch updates it.
TEST_F(AppSessionRpcTest, renameReFetchesTheTorrent)
{
    auto const id = add_torrent(Debian);
    seed_unedited_row(id);

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ id }, "debian-11.2.0-amd64-DVD-1.iso", "renamed.iso");
    EXPECT_TRUE(loop_.pump_until([this, id] { return session_.torrents().find(id)->name() == "renamed.iso"; }));
    EXPECT_TRUE(std::empty(failures));
}

TEST_F(AppSessionRpcTest, setLocationFailureFiresTheSignal)
{
    auto const id = add_torrent(Debian);

    auto failures = Emissions{ session_.torrent_location_failed };

    session_.set_torrent_location({ id }, "relative/path", true);
    ASSERT_TRUE(loop_.pump_until([&failures] { return !std::empty(failures); }));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    ASSERT_EQ(1U, std::size(failures));
    EXPECT_EQ("relative/path", failures.front().location);
    EXPECT_EQ(RequestError::Kind::Refused, failures.front().error.kind);
    EXPECT_FALSE(std::empty(failures.front().error.message));
}

// Torrents that share a dir start there, whatever the recent locations hold.
TEST_F(AppSessionRpcTest, locationChoicesStartAtTheTorrentsSharedDir)
{
    auto const dir = fmt::format("{:s}/shared", sandbox_dir());
    auto const id1 = add_torrent(Debian, dir);
    auto const id2 = add_torrent(Arch, dir);
    ASSERT_TRUE(list_all(2U));

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_recent_relocate_paths, tr::serializer::to_variant(std::vector<std::string>{ "/other" }));
    session_.import_session_settings(settings);

    auto const choices = session_.location_choices(Session::Ids{ id1, id2, 999 });
    EXPECT_EQ(std::vector<std::string>{ "/other" }, choices.recent_paths);
    EXPECT_EQ(dir, choices.location);
    EXPECT_TRUE(choices.move);
}

// Torrents in different dirs start at the newest recent location.
TEST_F(AppSessionRpcTest, locationChoicesFallBackToTheNewestRecentPath)
{
    auto const id1 = add_torrent(Debian, fmt::format("{:s}/a", sandbox_dir()));
    auto const id2 = add_torrent(Arch, fmt::format("{:s}/b", sandbox_dir()));

    // the session records a location once the torrent is there
    auto const recent = fmt::format("{:s}/c", sandbox_dir());
    session_.set_torrent_location({ id1 }, recent, false);
    ASSERT_TRUE(loop_.pump_until([this, id1, &recent] { return session_download_dir(id1) == recent; }));
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    session_.refresh_session_info();
    auto const ids = Session::Ids{ id1, id2 };
    ASSERT_TRUE(loop_.pump_until([this, &ids, &recent] {
        auto const paths = session_.location_choices(ids).recent_paths;
        return session_.torrents().size() == 2U && !std::empty(paths) && paths.front() == recent;
    }));

    auto const choices = session_.location_choices(ids);
    EXPECT_EQ(recent, choices.recent_paths.front());
    EXPECT_EQ(recent, choices.location);
    EXPECT_FALSE(choices.move); // as the last set_torrent_location() chose
}

// The session records a new torrent's folder as it adds it, and reports it in its info.
TEST_F(AppSessionRpcTest, theSessionInfoReportsAnAddedTorrentsFolder)
{
    auto const download_dir = fmt::format("{:s}/dl", sandbox_dir());
    auto options = AddOptions{};
    options.download_dir = download_dir;
    session_.add_torrent(AddData{ copy_asset(Arch) }, std::move(options));
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));

    session_.refresh_session_info();
    EXPECT_TRUE(loop_.pump_until([this, &download_dir] {
        auto const& paths = session_.recent_download_paths();
        return !std::empty(paths) && paths.front() == download_dir;
    }));
}

TEST_F(AppSessionRpcTest, addTorrentListsTheNewTorrent)
{
    session_.add_torrent(AddData{ copy_asset(Arch) });
    EXPECT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
}

TEST_F(AppSessionRpcTest, addTorrentDisposesOfTheSourceFileOnceAdded)
{
    struct LocalTest {
        std::string_view asset;
        bool trash_source;
        bool from_watch_dir;
        bool source_stays;
        bool renamed;
    };

    static constexpr auto Tests = std::to_array<LocalTest>({
        { .asset = Debian, .trash_source = false, .from_watch_dir = false, .source_stays = true, .renamed = false },
        { .asset = Arch, .trash_source = true, .from_watch_dir = false, .source_stays = false, .renamed = false },
        { .asset = Gimp, .trash_source = false, .from_watch_dir = true, .source_stays = false, .renamed = true },
        { .asset = "ubuntu-20.04.4-desktop-amd64.iso.torrent"sv,
          .trash_source = true,
          .from_watch_dir = true,
          .source_stays = false,
          .renamed = false },
    });

    auto n_listed = size_t{};
    for (auto const& test : Tests) {
        auto add = AddData{ copy_asset(test.asset) };
        add.trash_source = test.trash_source;
        add.from_watch_dir = test.from_watch_dir;
        auto const source = add.source;

        session_.add_torrent(std::move(add));
        ++n_listed;
        ASSERT_TRUE(loop_.pump_until([this, n_listed] { return session_.torrents().size() == n_listed; }));

        EXPECT_EQ(test.source_stays, tr_sys_path_exists(source)) << test.asset;
        EXPECT_EQ(test.renamed, tr_sys_path_exists(fmt::format("{:s}.added", source))) << test.asset;
    }
}

TEST_F(AppSessionRpcTest, aCreatedTorrentKeepsItsFileAndSeedsItsData)
{
    prefs_.set(TR_KEY_trash_original_torrent_files, true);
    prefs_.set(TR_KEY_show_options_window, true);

    auto const source = copy_asset(Arch);
    auto const data_dir = fmt::format("{:s}/data", sandbox_dir());
    session_.add_created_torrent(source, fmt::format("{:s}/what-it-shares", data_dir));

    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    EXPECT_EQ(data_dir, session_.torrents()[0].download_dir());
    EXPECT_TRUE(tr_sys_path_exists(source));
    EXPECT_TRUE(std::empty(prompts_));
}

TEST_F(AppSessionRpcTest, aCreatedTorrentAnchorsARelativeTopPathWithoutFollowingItsLeafSymlink)
{
    auto const data_dir = fmt::format("{:s}/data", sandbox_dir());
    ASSERT_TRUE(tr_sys_dir_create(data_dir, TR_SYS_DIR_CREATE_PARENTS, 0777));

#ifndef _WIN32
    auto const top = fmt::format("{:s}/what-it-shares", data_dir);
    auto const target_dir = fmt::format("{:s}/elsewhere", sandbox_dir());
    ASSERT_TRUE(tr_sys_dir_create(target_dir, TR_SYS_DIR_CREATE_PARENTS, 0777));
    auto const target = fmt::format("{:s}/raw", target_dir);
    ASSERT_TRUE(tr_file_save(target, "data"sv));
    std::filesystem::create_symlink(target, top);
#endif

    auto const data_path = std::filesystem::path{ std::u8string{ std::begin(data_dir), std::end(data_dir) } };
    auto const relative_dir_u8 = std::filesystem::relative(data_path).generic_u8string();
    if (std::empty(relative_dir_u8)) {
        GTEST_SKIP() << "the sandbox has no path relative to the working directory";
    }

    auto const relative = fmt::format(
        "{:s}/what-it-shares",
        std::string{ std::begin(relative_dir_u8), std::end(relative_dir_u8) });

    session_.add_created_torrent(copy_asset(Arch), relative);

    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U && session_.torrents()[0].has_name(); }));
    auto const download_dir = session_.torrents()[0].download_dir().sv();
    EXPECT_FALSE(tr_sys_path_is_relative(download_dir));
    EXPECT_TRUE(tr_sys_path_is_same(data_dir, download_dir)) << download_dir;
}

TEST_F(AppSessionRpcTest, addTorrentReportsADuplicateAndDisposesOfItsSourceFile)
{
    add_and_list(Arch);
    auto const hash_string = std::string{ session_.torrents()[0].hash_string().sv() };

    auto add = AddData{ copy_asset(Arch, "again.torrent"sv) };
    add.trash_source = true;
    auto const source = add.source;
    session_.add_torrent(std::move(add));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_));
    auto const& duplicates = reports_.front().duplicates;
    ASSERT_EQ(1U, std::size(duplicates));
    EXPECT_EQ(hash_string, duplicates.front().hash_string);
    EXPECT_EQ(std::string_view{ hash_string }.substr(0U, 7U), duplicates.front().short_hash());
    EXPECT_EQ("again"sv, duplicates.front().name);
    EXPECT_TRUE(std::empty(reports_.front().failed));
    EXPECT_FALSE(tr_sys_path_exists(source));
}

TEST_F(AppSessionRpcTest, aPromptedDuplicateIsReportedInsteadOfPrompting)
{
    add_and_list(Arch);

    prefs_.set(TR_KEY_trash_original_torrent_files, true);
    auto const source = copy_asset(Arch, "again.torrent"sv);
    session_.request_add(AddData{ source }, Session::AddPrompt::Always);

    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_FALSE(tr_sys_path_exists(source));
    EXPECT_TRUE(std::empty(reports_)); // not inside the call

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().duplicates));
}

TEST_F(AppSessionRpcTest, requestAddFromClipboardSkipsListedTorrents)
{
    add_and_list(Arch);
    prefs_.set(TR_KEY_trash_original_torrent_files, true);
    auto const listed = copy_asset(Arch, "listed.torrent"sv);
    auto const unlisted = copy_asset(Debian, "unlisted.torrent"sv);

    session_.request_add_from_clipboard(unlisted, listed);
    session_.request_add_from_clipboard(listed, unlisted);
    session_.request_add_from_clipboard(listed, listed);
    ASSERT_EQ(3U, std::size(prompts_));
    EXPECT_EQ(unlisted, std::get<AddData>(prompts_[0]).source);
    EXPECT_EQ(unlisted, std::get<AddData>(prompts_[1]).source);
    EXPECT_EQ(AddData::Type::None, std::get<AddData>(prompts_[2]).type);

    loop_.drain();
    EXPECT_TRUE(std::empty(reports_));
    EXPECT_TRUE(tr_sys_path_exists(listed));
}

// e.g. a user who opens several listed torrents at once
TEST_F(AppSessionRpcTest, aBurstOfPromptedDuplicatesMakesOneReport)
{
    add_and_list(Arch);
    add_and_list(Debian);

    session_.request_add(AddData{ copy_asset(Arch, "a.torrent"sv) }, Session::AddPrompt::Always);
    session_.request_add(AddData{ copy_asset(Debian, "b.torrent"sv) }, Session::AddPrompt::Always);
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
}

TEST_F(AppSessionRpcTest, aBatchOfRepliesMakesOneReport)
{
    add_and_list(Arch);
    add_and_list(Debian);

    session_.add_torrent(AddData{ copy_asset(Arch, "a.torrent"sv) });
    session_.add_torrent(AddData{ copy_asset(Debian, "b.torrent"sv) });
    session_.add_torrent(AddData{});
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
}

// e.g. a folder of files that was dropped twice
TEST_F(AppSessionRpcTest, aReportListsEachEntryOnceInNameOrder)
{
    add_and_list(Arch);
    add_and_list(Debian);

    // names that only sort this way if case is ignored, and one that differs from another only by case;
    // that pair needs two dirs, since macOS and Windows filesystems ignore case
    auto const zeta = copy_asset(Arch, "Zeta.torrent"sv);
    EXPECT_TRUE(tr_sys_dir_create(fmt::format("{:s}/other", sandbox_dir()), 0, 0700));
    auto const zeta_lower = copy_asset(Arch, "other/zeta.torrent"sv);
    auto const alpha = copy_asset(Debian, "alpha.torrent"sv);
    auto const upper = save_junk("B.torrent"sv);
    auto const lower = save_junk("a.torrent"sv);

    for (auto const& source : { zeta, upper, alpha, zeta_lower, lower, zeta, upper }) {
        session_.add_torrent(AddData{ source });
    }
    loop_.drain();

    ASSERT_EQ(1U, std::size(reports_));
    auto const& report = reports_.front();
    ASSERT_EQ(3U, std::size(report.duplicates));
    EXPECT_EQ("alpha"sv, report.duplicates[0].name);
    EXPECT_EQ("Zeta"sv, report.duplicates[1].name);
    EXPECT_EQ("zeta"sv, report.duplicates[2].name);
    ASSERT_EQ(2U, std::size(report.failed));
    EXPECT_EQ(lower, report.failed[0].name);
    EXPECT_EQ(upper, report.failed[1].name);
}

TEST_F(AppSessionRpcTest, aBatchOfWatchDirDuplicatesReportsNothing)
{
    add_and_list(Arch);
    add_and_list(Debian);

    auto sources = std::vector<std::string>{};
    for (auto const asset : { Arch, Debian }) {
        auto add = AddData{ sources.emplace_back(copy_asset(asset, fmt::format("again-{:s}", asset))) };
        add.from_watch_dir = true;
        session_.add_torrent(std::move(add));
    }
    loop_.drain();

    EXPECT_TRUE(std::empty(reports_));
    for (auto const& source : sources) {
        EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}.added", source))) << source;
    }
}

TEST_F(AppSessionRpcTest, anAddFromBeforeAStopIsNotReported)
{
    add_and_list(Arch);

    session_.request_add(AddData{ copy_asset(Arch, "a.torrent"sv) }, Session::AddPrompt::Always); // a duplicate, dropped now
    session_.add_torrent(AddData{}); // a failure, replied to after the stop
    session_.stop();
    loop_.drain();

    EXPECT_TRUE(std::empty(reports_));

    // nor does it hold up or join the next batch: with no session, this add fails at once
    session_.add_torrent(AddData{});
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_TRUE(std::empty(reports_.front().duplicates));
}

TEST_F(AppSessionRpcTest, aPromptedWatchDirDuplicateIsNeitherReportedNorPrompted)
{
    add_and_list(Arch);

    prefs_.set(TR_KEY_trash_original_torrent_files, false);
    auto add = AddData{ copy_asset(Arch, "again.torrent"sv) };
    add.from_watch_dir = true;
    auto const source = add.source;
    session_.request_add(std::move(add), Session::AddPrompt::Always);
    loop_.drain();

    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_TRUE(std::empty(reports_));
    EXPECT_FALSE(tr_sys_path_exists(source));
    EXPECT_TRUE(tr_sys_path_exists(fmt::format("{:s}.added", source)));
}

TEST_F(AppSessionRpcTest, addTorrentReportsWhatCanNotBeAdded)
{
    session_.add_torrent(AddData{});

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(RequestError::Kind::Refused, reports_.front().failed.front().error.kind);
    EXPECT_FALSE(std::empty(reports_.front().failed.front().error.message));
}

TEST_F(AppSessionRpcTest, aPromptedUrlIsFetchedByAnEmbeddedSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    session_.request_add(AddData{ serve_asset(server, Arch) }, Session::AddPrompt::Always);

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(prompts_); }));
    auto const& prompted = std::get<AddData>(prompts_.front());
    EXPECT_EQ(AddData::Type::Metainfo, prompted.type);
    EXPECT_EQ(asset_contents(Arch), prompted.metainfo);
}

TEST_F(AppSessionRpcTest, resolveAddReturnsAFileUnchangedInsideTheCall)
{
    auto const add = AddData{ copy_asset(Arch) };
    resolve(add);

    ASSERT_TRUE(resolved_.has_value());
    ASSERT_TRUE(resolved_->has_value());
    EXPECT_EQ(AddData::Type::File, (*resolved_)->type);
    EXPECT_EQ(add.source, (*resolved_)->source);
    EXPECT_EQ(add.metainfo, (*resolved_)->metainfo);
}

TEST_F(AppSessionRpcTest, resolveAddFetchesAUrl)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Arch);
    resolve(AddData{ url });

    ASSERT_TRUE(loop_.pump_until([this] { return resolved_.has_value(); }));
    ASSERT_TRUE(resolved_->has_value());
    EXPECT_EQ(AddData::Type::Metainfo, (*resolved_)->type);
    EXPECT_EQ(asset_contents(Arch), (*resolved_)->metainfo);
    EXPECT_EQ(url, (*resolved_)->source);
}

TEST_F(AppSessionRpcTest, resolveAddDropsAListedTorrent)
{
    add_and_list(Arch);

    resolve(AddData{ copy_asset(Arch, "again.torrent"sv) });

    ASSERT_TRUE(resolved_.has_value());
    EXPECT_FALSE(resolved_->has_value());
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().duplicates));
}

// e.g. a prompted URL that turns out to be a torrent the session has, opened along with a listed .torrent
TEST_F(AppSessionRpcTest, resolveAddReportsAFetchedTorrentThatIsListed)
{
    add_and_list(Arch);
    add_and_list(Debian);
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Arch);

    // dropped inside the call; its report must wait for the fetch that starts next
    session_.request_add(AddData{ copy_asset(Debian, "b.torrent"sv) }, Session::AddPrompt::Always);
    resolve(AddData{ url });

    ASSERT_TRUE(loop_.pump_until([this] { return resolved_.has_value(); }));
    EXPECT_FALSE(resolved_->has_value());
    loop_.drain();
    ASSERT_EQ(1U, std::size(reports_));
    EXPECT_EQ(2U, std::size(reports_.front().duplicates));
}

// e.g. a user who accepts the prompt while its URL is fetched, and whose add lists the torrent first
TEST_F(AppSessionRpcTest, resolveAddDropsAFetchNobodyWantsAnyMore)
{
    add_and_list(Arch);
    auto server = MockRpcServer{ /*advertise_tr5=*/true };

    resolve(AddData{ serve_asset(server, Arch) });
    wanted_.reset();

    ASSERT_TRUE(loop_.pump_until([&server] { return !std::empty(server.request_bodies()); }));
    loop_.drain(std::chrono::milliseconds{ 200 });
    EXPECT_FALSE(resolved_.has_value());
    EXPECT_TRUE(std::empty(reports_));
}

// The user will want the file to try again.
TEST_F(AppSessionRpcTest, aRejectedAddReportsTheErrorAndKeepsTheSourceFile)
{
    auto const source = save_junk();

    auto add = AddData{ source };
    add.trash_source = true;
    session_.add_torrent(std::move(add));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotATorrent }, reports_.front().failed.front().error);
    EXPECT_TRUE(tr_sys_path_exists(source));
}

TEST_F(AppSessionRpcTest, aFileThatIsNotATorrentIsReportedInsteadOfPrompting)
{
    auto const source = save_junk();

    EXPECT_TRUE(session_.request_add(AddData{ source }, Session::AddPrompt::Always));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    EXPECT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_TRUE(std::empty(prompts_));
    EXPECT_TRUE(tr_sys_path_exists(source));
}

// e.g. the file a prompt's user names as another source
TEST_F(AppSessionRpcTest, resolveAddDropsAFileThatIsNotATorrent)
{
    auto const source = save_junk();
    resolve(AddData{ source });

    ASSERT_TRUE(resolved_.has_value());
    EXPECT_FALSE(resolved_->has_value());
    EXPECT_TRUE(std::empty(reports_)); // not inside the call

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(reports_); }));
    ASSERT_EQ(1U, std::size(reports_.front().failed));
    EXPECT_EQ(source, reports_.front().failed.front().name);
    EXPECT_EQ(RequestError{ .kind = RequestError::Kind::NotATorrent }, reports_.front().failed.front().error);
}

// `peer_limit` is in `DetailPoll` but not `MainAll`, so only the set's re-fetch can bring it.
TEST_F(AppSessionRpcTest, setTorrentsFiresItsTagAfterTheReFetchLands)
{
    auto const id = add_torrent(Debian);

    auto peer_limit_at_done = std::optional<uint16_t>{};
    auto const tag = session_.torrent_set_done.connect_scoped(
        [this, id, &peer_limit_at_done](Session::Tag /*set*/, Session::SetResult const& /*result*/) {
            if (auto const* const tor = session_.torrents().find(id); tor != nullptr) {
                peer_limit_at_done = tor->peer_limit();
            }
        });

    auto const set = session_.set_torrents({ id, id }, TR_KEY_peer_limit, 7);
    EXPECT_NE(Session::Tag{}, set);
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    ASSERT_EQ(1U, std::size(set_done_));
    auto const& [done, result] = set_done_.front();
    EXPECT_EQ(set, done);
    EXPECT_TRUE(result.success());
    EXPECT_FALSE(result.error);
    EXPECT_EQ(7U, peer_limit_at_done);
}

TEST_F(AppSessionRpcTest, setTorrentsIssuesADistinctTagPerCall)
{
    auto const id = add_torrent(Debian);

    auto const first = session_.set_torrents({ id }, TR_KEY_peer_limit, 7);
    auto const second = session_.set_torrents({ id }, TR_KEY_peer_limit, 8);
    EXPECT_NE(first, second);
    EXPECT_NE(Session::Tag{}, first);
    EXPECT_NE(Session::Tag{}, second);

    ASSERT_TRUE(loop_.pump_until([this] { return std::size(set_done_) == 2U; }));
    std::ignore = loop_.quiet_for(50ms); // the new row's `MainAll` fetch lands here
    auto done = std::vector{ std::get<Session::Tag>(set_done_[0]), std::get<Session::Tag>(set_done_[1]) };
    std::ranges::sort(done);
    EXPECT_EQ((std::vector{ std::min(first, second), std::max(first, second) }), done);
}

// A failed set ends the chain before the re-fetch, so the list stays empty.
TEST_F(AppSessionRpcTest, setTorrentsFiresItsTagOnFailure)
{
    auto const id = add_torrent(Debian);

    // file indices must be integers
    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_files_wanted, make_list("not-an-index"sv));
    auto const set = session_.set_torrents({ id }, std::move(params));

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    ASSERT_EQ(1U, std::size(set_done_));
    auto const& [done, result] = set_done_.front();
    EXPECT_EQ(set, done);
    EXPECT_FALSE(result.success());
    ASSERT_TRUE(result.error);
    EXPECT_EQ(RequestError::Kind::Refused, result.error->kind);
    EXPECT_FALSE(std::empty(result.error->message));
    EXPECT_TRUE(loop_.quiet_for(50ms));
    EXPECT_EQ(0U, session_.torrents().size());
}

TEST_F(AppSessionRpcTest, setTorrentsReportsAnInvalidTrackerList)
{
    auto const id = add_torrent(Debian);

    std::ignore = session_.set_torrents({ id }, TR_KEY_tracker_list, "not a url"s);

    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(set_done_); }));
    auto const& result = std::get<Session::SetResult>(set_done_.front());
    EXPECT_FALSE(result.success());
    ASSERT_TRUE(result.error);
    EXPECT_FALSE(result.error->is_network_error());
}

TEST_F(AppSessionRpcTest, refreshSessionStatsImportsTheReply)
{
    auto updates = Emissions{ session_.stats_updated };

    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return !std::empty(updates); }));
    EXPECT_EQ(1U, std::size(updates));
    EXPECT_GE(session_.stats().sessionCount, 1U);
    EXPECT_GE(session_.cumulative_stats().sessionCount, 1U);
}

TEST_F(AppSessionRpcTest, resetSessionStatsZeroesThemAndRefreshes)
{
    auto updates = Emissions{ session_.stats_updated };
    session_.refresh_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return std::size(updates) == 1U; }));
    ASSERT_GE(session_.cumulative_stats().sessionCount, 1U);

    session_.reset_session_stats();
    ASSERT_TRUE(loop_.pump_until([&updates] { return std::size(updates) == 2U; }));
    EXPECT_EQ(0U, session_.stats().sessionCount);
    EXPECT_EQ(0U, session_.cumulative_stats().sessionCount);
}

TEST_F(AppSessionRpcTest, refreshSessionInfoImportsTheReply)
{
    auto const session_limit = uint16_t{ 99 };
    ASSERT_NE(session_limit, prefs_.get<size_t>(TR_KEY_peer_limit_global));
    tr_sessionSetPeerLimit(core_, session_limit);
    ASSERT_TRUE(loop_.pump_until([this] { return tr_sessionGetPeerLimit(core_) == session_limit; }));

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(session_.session_version()); }));
    EXPECT_EQ(session_limit, prefs_.get<size_t>(TR_KEY_peer_limit_global));
    EXPECT_FALSE(session_.is_embedded());
}

// A daemon is Local while this machine holds the lock file its session id names,
// which only a process sharing this machine's temp dir can hold. Any other daemon
// is Remote, so a client can be wrong only by offering too little.
TEST_F(AppSessionRpcTest, aSessionOnThisMachineReachedOverRpcIsLocal)
{
#ifdef __sun
    // tr_session_id::is_local() relies on file locking that Solaris lacks
    GTEST_SKIP();
#endif

    EXPECT_FALSE(session_.is_local_filesystem()); // unknown until the session reports its id

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.is_local_filesystem(); }));
    EXPECT_FALSE(session_.is_embedded());
}

TEST(AppExitTest, exitProcessAtEndsTheProcessOnceItsDeadlineStays)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    EXPECT_EXIT(
        {
            auto const start = std::chrono::steady_clock::now();
            auto const deadline = std::make_shared<ExitDeadline>(start + 20ms);
            exit_process_at(deadline);
            *deadline = start + 200ms;
            std::this_thread::sleep_until(start + 100ms);
            fmt::print(stderr, "still here; ");
            std::this_thread::sleep_for(1min);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE),
        "still here;.*exiting anyway");

    // e.g. once the files that were moving have moved
    EXPECT_EXIT(
        {
            auto const start = std::chrono::steady_clock::now();
            auto const deadline = std::make_shared<ExitDeadline>(start + 1min);
            exit_process_at(deadline);
            std::this_thread::sleep_until(start + 100ms);
            *deadline = start;
            std::this_thread::sleep_for(10s);
            std::_Exit(EXIT_SUCCESS);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE),
        "exiting anyway");
}

// A Session that runs its own session, kept off the network if it's an embedded one
// in the sandbox, and what its signals report.
class AppSessionLifecycleTest
    : public SandboxedTest
    , public SessionUnderTest<TestSession>
{
protected:
    static constexpr auto ErrorBody = R"({"jsonrpc":"2.0","id":1,"error":{"code":-32603,"message":"nope"}})"sv;

    AppSessionLifecycleTest()
        : SessionUnderTest<TestSession>{ sandbox_dir() }
    {
    }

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

TEST_F(AppSessionLifecycleTest, startsAnEmbeddedSessionWhenPrefsNameNoRemote)
{
    session_.start();

    EXPECT_TRUE(session_.is_embedded());
    EXPECT_TRUE(std::empty(session_.remote_url()));
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
}

TEST_F(AppSessionLifecycleTest, appliesRpcServerPrefsWithTheCApi)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const new_port = 54321;
    ASSERT_NE(new_port, tr_sessionGetRPCPort(core));
    prefs_.set(TR_KEY_rpc_port, new_port);
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetRPCPort(core) == new_port; }));

    prefs_.set(TR_KEY_rpc_username, "alice"s);
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetRPCUsername(core) == "alice"; }));
}

TEST_F(AppSessionLifecycleTest, importingSettingsDoesNotEchoBackToTheSession)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const session_limit = uint16_t{ 99 };
    tr_sessionSetPeerLimit(core, session_limit);
    ASSERT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerLimit(core) == session_limit; }));

    // an imported value lands in prefs but must not be pushed to the session
    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_limit_global, 250);
    session_.import_session_settings(settings);
    EXPECT_EQ(250U, prefs_.get<size_t>(TR_KEY_peer_limit_global));

    // give any stray session_set echo a chance to land before checking
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(session_limit, tr_sessionGetPeerLimit(core));

    // ...and syncing works again once the import is done
    prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
    EXPECT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerLimit(core) == 111U; }));
}

// With a random port on start, the session's settings map still holds the configured port;
// the bound one is only available from the session itself. The map's port must not
// land in Prefs on the way, or every import would announce two port changes.
TEST_F(AppSessionLifecycleTest, importingSettingsReadsTheBoundPeerPortWhenEmbedded)
{
    session_.start();
    auto* const core = session_.embedded_session();

    auto const bound_port = uint16_t{ 51999 };
    tr_sessionSetPeerPort(core, bound_port);
    ASSERT_TRUE(loop_.pump_until([core] { return tr_sessionGetPeerPort(core) == bound_port; }));

    auto port_changes = 0;
    auto const tag = prefs_.observe_changes([&port_changes](tr_quark const key) {
        if (key == TR_KEY_peer_port) {
            ++port_changes;
        }
    });

    auto settings = tr_variant::Map{ 1U };
    settings.insert_or_assign(TR_KEY_peer_port, 12345);
    session_.import_session_settings(settings);
    EXPECT_EQ(bound_port, prefs_.get<uint16_t>(TR_KEY_peer_port));
    EXPECT_EQ(1, port_changes);
}

// The session id can't make an embedded session look like a daemon.
TEST_F(AppSessionLifecycleTest, importingInfoKeepsAnEmbeddedSessionEmbedded)
{
    session_.start();

    auto args = tr_variant::Map{ 1U };
    args.insert_or_assign(TR_KEY_session_id, "not-a-local-session"sv);
    session_.import_session_info(args);
    EXPECT_TRUE(session_.is_embedded());

    session_.import_session_info(tr_variant::Map{});
    EXPECT_TRUE(session_.is_embedded());
}

// e.g. one added through the web client, which this client learns of only from the list
TEST_F(AppSessionLifecycleTest, theFirstTorrentInAnEmptyEmbeddedSessionIsReportedAsAdded)
{
    session_.start();
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return session_.torrents().is_loaded(); }));
    ASSERT_TRUE(session_.torrents().empty());

    auto added = std::vector<tr_torrent_id_t>{};
    auto const tag = session_.torrents().changed.connect_scoped([&added](TorrentList::Changes const& changes) {
        added.insert(std::end(added), std::begin(changes.added), std::end(changes.added));
    });
    auto builder = tr_torrent_builder{ session_.embedded_session() };
    ASSERT_TRUE(builder.set_metainfo_from_file(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, Arch)));
    builder.set_paused(true);
    auto const* const tor = tr_torrentNew(&builder, nullptr);
    ASSERT_NE(nullptr, tor);

    // not just the active ones, which leave out a torrent added in the second that the session loaded
    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents().empty(); }));
    EXPECT_EQ(std::vector{ tr_torrentId(tor) }, added);
}

// An add prompt can open before the first `session_get` reply.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartReadsTheRecentDownloadPaths)
{
    auto const paths = std::vector<std::string>{ "/a", "/b" };
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_recent_download_paths, tr::serializer::to_variant(paths));
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);

    session_.start();
    EXPECT_EQ(paths, session_.recent_download_paths());
}

TEST_F(AppSessionLifecycleTest, anEmbeddedSessionLoadsItsTorrents)
{
    session_.start();
    ASSERT_TRUE(add_over_rpc(Debian, true));

    session_.restart();
    ASSERT_TRUE(pump_until_closed());
    ASSERT_TRUE(session_.is_embedded());

    session_.refresh_all_torrents(TorrentKeySet::MainAll);
    EXPECT_TRUE(loop_.pump_until([this] { return session_.torrents().size() == 1U; }));
}

TEST_F(AppSessionLifecycleTest, startsARemoteSessionAtTheUrlInPrefs)
{
    struct LocalTest {
        std::string_view host;
        bool https = false;
        std::string_view base_path;
        std::string_view expected;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .host = "example.com"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://example.com:9091/transmission/rpc"sv },
        { .host = "example.com"sv,
          .https = true,
          .base_path = "/custom/"sv,
          .expected = "https://example.com:9091/custom/rpc"sv },
        { .host = "::1"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://[::1]:9091/transmission/rpc"sv },
        { .host = "[::1]"sv,
          .https = false,
          .base_path = "/transmission/"sv,
          .expected = "http://[::1]:9091/transmission/rpc"sv },
    });

    prefs_.set(TR_KEY_remote_session_username, "alice"s);
    prefs_.set(TR_KEY_remote_session_requires_authentication, true);

    for (auto const& test : Tests) {
        set_remote_prefs(test.host, 9091);
        prefs_.set(TR_KEY_remote_session_https, test.https);
        prefs_.set(TR_KEY_remote_session_url_base_path, std::string{ test.base_path });

        auto const changes = source_changes_;
        session_.start();
        EXPECT_EQ(test.expected, session_.remote_url());
        EXPECT_FALSE(session_.is_embedded());
        EXPECT_EQ(changes + 1, source_changes_);

        session_.stop();
        EXPECT_TRUE(std::empty(session_.remote_url()));
    }
}

TEST_F(AppSessionLifecycleTest, sendsCredentialsOnlyWhenPrefsRequireThem)
{
    for (auto const requires_auth : { false, true }) {
        auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/requires_auth };
        set_remote_prefs("127.0.0.1"sv, server.port());
        prefs_.set(TR_KEY_remote_session_requires_authentication, requires_auth);
        prefs_.set(TR_KEY_remote_session_username, "alice"s);
        prefs_.set(TR_KEY_remote_session_password, "secret"s);

        session_.start();
        EXPECT_TRUE(exec_and_wait(rpc_, loop_, TR_KEY_session_stats).success());
        EXPECT_EQ(requires_auth, server.saw_authorization());

        session_.stop();
        loop_.drain();
    }
}

TEST_F(AppSessionLifecycleTest, webClientUrlFollowsTheSource)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_rpc_port, int64_t{ 12345 });
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    session_.start();
    EXPECT_EQ("http://localhost:12345"sv, session_.web_client_url());
    session_.stop();
    ASSERT_TRUE(pump_until_closed());

    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    EXPECT_EQ("http://example.com:9091/transmission/web/"sv, session_.web_client_url());

    prefs_.set(TR_KEY_remote_session_requires_authentication, true);
    prefs_.set(TR_KEY_remote_session_username, "a b"s);
    prefs_.set(TR_KEY_remote_session_password, "p@ss"s);
    EXPECT_EQ("http://a%20b:p%40ss@example.com:9091/transmission/web/"sv, session_.web_client_url());
}

// An embedded session serves its web client from its own RPC server; a remote one from its url.
TEST_F(AppSessionLifecycleTest, canOpenTheWebClientWhereOneIsServed)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_rpc_enabled, false);
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    auto changes = 0;
    auto const tag = session_.web_client_changed.connect_scoped([&changes] { ++changes; });

    session_.start();
    EXPECT_FALSE(session_.can_open_web_client());
    EXPECT_LT(0, std::exchange(changes, 0));
    prefs_.set(TR_KEY_rpc_enabled, true);
    EXPECT_TRUE(session_.can_open_web_client());
    EXPECT_LT(0, std::exchange(changes, 0));
    session_.stop();
    ASSERT_TRUE(pump_until_closed());
    EXPECT_LT(0, std::exchange(changes, 0));

    // the pref is the embedded session's, so it says nothing about a remote one
    prefs_.set(TR_KEY_rpc_enabled, false);
    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    EXPECT_TRUE(session_.can_open_web_client());
    session_.stop();
    EXPECT_FALSE(session_.can_open_web_client());
}

TEST_F(AppSessionLifecycleTest, aContendedConfigDirStartsNothing)
{
    auto holder = hold_config_dir();

    session_.start();
    EXPECT_EQ(1, contentions_);
    EXPECT_TRUE(session_.is_config_dir_contended());
    EXPECT_EQ(0, source_changes_);
    EXPECT_FALSE(session_.is_embedded());

    holder.reset();

    session_.start();
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_config_dir_contended());
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
}

// The settings.json in a contended config dir belongs to the process that holds the dir.
TEST_F(AppSessionLifecycleTest, aShutDownLeavesAContendedConfigDirsSettingsAlone)
{
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    session_.start();
    ASSERT_TRUE(session_.is_config_dir_contended());
    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// e.g. the connection dialog's advice after a launch found the dir held: connect to that daemon
TEST_F(AppSessionLifecycleTest, aStartElsewhereStillLeavesAContendedConfigDirsSettingsAlone)
{
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    session_.start();
    ASSERT_TRUE(session_.is_config_dir_contended());
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    EXPECT_FALSE(session_.is_config_dir_contended()) << "the last start found no dir held";
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// A random peer port is the commonest such setting: the file can't know it.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartReadsBackTheSettingsItChanged)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_peer_port_random_on_start, true);
    settings.insert_or_assign(TR_KEY_peer_port_random_low, int64_t{ 50001 });
    settings.insert_or_assign(TR_KEY_peer_port_random_high, int64_t{ 50999 });
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    auto port_at_source_change = 0;
    auto const tag = session_.source_changed.connect_scoped(
        [this, &port_at_source_change] { port_at_source_change = prefs_.get<int>(TR_KEY_peer_port); });

    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto const port = tr_sessionGetPeerPort(session_.embedded_session());
    EXPECT_LE(50001, port);
    EXPECT_GE(50999, port);
    EXPECT_EQ(port, port_at_source_change);
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_port)); // read back, not sent back
}

// The incomplete dir only when it is in use.
TEST_F(AppSessionLifecycleTest, anEmbeddedStartCreatesItsDownloadDirs)
{
    auto const download_dir = fmt::format("{:s}/new/downloads", sandbox_dir());
    auto const incomplete_dir = fmt::format("{:s}/new/incomplete", sandbox_dir());
    auto const unused_dir = fmt::format("{:s}/unused/incomplete", sandbox_dir());
    auto const save_with_incomplete_dir = [&](std::string_view const dir, bool const enabled) {
        auto settings = offline_settings(download_dir);
        settings.insert_or_assign(TR_KEY_incomplete_dir, dir);
        settings.insert_or_assign(TR_KEY_incomplete_dir_enabled, enabled);
        tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);
    };

    save_with_incomplete_dir(unused_dir, false);
    session_.start();
    ASSERT_TRUE(session_.is_embedded());
    EXPECT_TRUE(tr_sys_path_exists(download_dir));
    EXPECT_FALSE(tr_sys_path_exists(unused_dir));

    session_.stop();
    save_with_incomplete_dir(incomplete_dir, true);
    session_.start();
    ASSERT_TRUE(loop_.pump_until([this] { return session_.is_embedded(); }));
    EXPECT_TRUE(tr_sys_path_exists(incomplete_dir));
}

// A daemon's `session_close` ends the daemon; an embedded session leaves that to its client.
TEST_F(AppSessionLifecycleTest, aSessionCloseFromAnotherClientFiresCloseRequested)
{
    auto requests = Emissions{ session_.close_requested };

    session_.start();
    auto* const session = session_.embedded_session();
    ASSERT_NE(nullptr, session);

    auto other = RpcClient{ loop_.marshaler() };
    other.start(session);
    ASSERT_TRUE(exec_and_wait(other, loop_, TR_KEY_session_close).success());
    EXPECT_TRUE(loop_.pump_until([&requests] { return std::size(requests) == 1U; }));
    EXPECT_TRUE(session_.is_embedded());
    other.stop();
}

// The close happens on another thread, so stop() returns while it's under way.
TEST_F(AppSessionLifecycleTest, stopForgetsTheSessionNowAndClosesItLater)
{
    session_.start();
    session_.stop();

    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(1, stops_);
    EXPECT_TRUE(session_.is_closing());

    EXPECT_TRUE(pump_until_closed());
}

TEST_F(AppSessionLifecycleTest, stoppingWithoutAnEmbeddedSessionHasNothingToClose)
{
    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_FALSE(session_.is_closing());

    set_remote_prefs("example.com"sv, 9091);
    session_.start();
    session_.stop();
    EXPECT_EQ(2, stops_);
    EXPECT_FALSE(session_.is_closing());

    loop_.drain();
    EXPECT_FALSE(session_.is_closing());
}

// The closing session holds the config dir, so a start must wait or it would find the dir contended.
TEST_F(AppSessionLifecycleTest, aStartDuringACloseWaitsForIt)
{
    session_.start();
    session_.restart();
    EXPECT_FALSE(session_.is_embedded());
    EXPECT_EQ(1, source_changes_);

    EXPECT_TRUE(loop_.pump_until([this] { return source_changes_ == 2; }));
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_FALSE(session_.is_closing());
    EXPECT_EQ(0, contentions_);
}

// The start that replaces the pending one has no session to stop.
TEST_F(AppSessionLifecycleTest, aRestartDuringACloseStopsOnce)
{
    session_.start();
    session_.restart();
    session_.restart();
    EXPECT_EQ(1, stops_);

    EXPECT_TRUE(loop_.pump_until([this] { return source_changes_ == 2; }));
    loop_.drain();
    EXPECT_EQ(2, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_EQ(1, stops_);
}

// A remote session doesn't need the config dir that the closing session holds.
TEST_F(AppSessionLifecycleTest, aRemoteStartDuringACloseDoesNotWait)
{
    session_.start();
    set_remote_prefs("example.com"sv, 9091);
    session_.restart();

    EXPECT_TRUE(session_.is_closing());
    EXPECT_EQ(2, source_changes_);
    EXPECT_FALSE(std::empty(session_.remote_url()));

    EXPECT_TRUE(pump_until_closed());
    EXPECT_EQ(2, source_changes_);
}

TEST_F(AppSessionLifecycleTest, aStopCancelsAStartWaitingOnAClose)
{
    session_.start();
    session_.restart();
    session_.stop();

    EXPECT_TRUE(pump_until_closed());
    loop_.drain();
    EXPECT_EQ(1, source_changes_);
    EXPECT_FALSE(session_.is_embedded());
}

// Under the config dir, the session's own copy of a torrent stays even if trashed, but a watch dir's file is renamed.
TEST_F(AppSessionLifecycleTest, addTorrentKeepsTheSessionsOwnCopyAndRenamesAWatchDirFile)
{
    session_.start();

    for (
        auto const& [subdir, asset, from_watch_dir] :
        { std::tuple{ "torrents"sv, Arch, false }, std::tuple{ "watch"sv, Debian, true } }) {
        auto const dir = fmt::format("{:s}/{:s}", session_.config_dir(), subdir);
        ASSERT_TRUE(tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777));
        auto const source = fmt::format("{:s}/{:s}", dir, asset);
        ASSERT_TRUE(tr_sys_path_copy(fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, asset), source));

        auto add = AddData{ source };
        add.trash_source = !from_watch_dir;
        add.from_watch_dir = from_watch_dir;
        auto const n_listed = session_.torrents().size() + 1U;
        session_.add_torrent(std::move(add));

        ASSERT_TRUE(loop_.pump_until([this, n_listed] { return session_.torrents().size() == n_listed; }));
        EXPECT_EQ(!from_watch_dir, tr_sys_path_exists(source)) << subdir;
        EXPECT_EQ(from_watch_dir, tr_sys_path_exists(fmt::format("{:s}.added", source))) << subdir;
    }
}

TEST_F(AppSessionLifecycleTest, addTorrentSendsLinksByNameAndFilesByContents)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    session_.add_torrent(AddData{ MagnetLink });
    auto const magnet_body = next_add_body(server);
    EXPECT_TRUE(magnet_body.contains(R"("filename":"magnet:)")) << magnet_body;
    EXPECT_FALSE(magnet_body.contains(R"("metainfo")")) << magnet_body;

    session_.add_torrent(AddData{ fmt::format("{:s}/{:s}", LIBTRANSMISSION_TEST_ASSETS_DIR, Debian) });
    auto const file_body = next_add_body(server);
    EXPECT_TRUE(file_body.contains(R"("metainfo")")) << file_body;
    EXPECT_FALSE(file_body.contains(R"("filename")")) << file_body;
}

TEST_F(AppSessionLifecycleTest, addTorrentSendsOnlyTheOptionsThatAreSet)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    session_.add_torrent(AddData{ MagnetLink });
    auto const bare = next_add_body(server);
    for (
        auto const* const key :
        { "download_dir", "paused", "bandwidth_priority", "files_unwanted", "priority_low", "priority_high" }) {
        EXPECT_FALSE(bare.contains(key)) << key;
    }

    auto options = AddOptions{};
    options.download_dir = "/some/dir";
    options.paused = false;
    options.bandwidth_priority = TR_PRI_HIGH;
    options.files_unwanted = { 1, 2 };
    options.priority_low = { 3 };
    options.priority_high = { 4 };
    session_.add_torrent(AddData{ MagnetLink }, std::move(options));
    auto const full = next_add_body(server);
    EXPECT_TRUE(full.contains(R"("download_dir":"/some/dir")")) << full;
    EXPECT_TRUE(full.contains(R"("paused":false)")) << full;
    EXPECT_TRUE(full.contains(R"("bandwidth_priority":1)")) << full;
    EXPECT_TRUE(full.contains(R"("files_unwanted":[1,2])")) << full;
    EXPECT_TRUE(full.contains(R"("priority_low":[3])")) << full;
    EXPECT_TRUE(full.contains(R"("priority_high":[4])")) << full;
}

TEST_F(AppSessionLifecycleTest, requestAddPromptsOrAddsAsItIsTold)
{
    struct LocalTest {
        bool show_options_window;
        Session::AddPrompt prompt;
        bool expect_prompt;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .show_options_window = false, .prompt = Session::AddPrompt::FromPrefs, .expect_prompt = false },
        { .show_options_window = true, .prompt = Session::AddPrompt::FromPrefs, .expect_prompt = true },
        { .show_options_window = false, .prompt = Session::AddPrompt::Always, .expect_prompt = true },
        { .show_options_window = true, .prompt = Session::AddPrompt::Never, .expect_prompt = false },
    });

    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto prompts = Emissions{ session_.torrent_add_prompt };

    for (auto const& test : Tests) {
        prompts.clear();
        prefs_.set(TR_KEY_show_options_window, test.show_options_window);
        EXPECT_TRUE(session_.request_add(AddData{ MagnetLink }, test.prompt));

        EXPECT_EQ(test.expect_prompt ? 1U : 0U, std::size(prompts));
        if (!test.expect_prompt) {
            EXPECT_TRUE(next_add_body(server).contains("magnet:"));
        }
    }
}

TEST_F(AppSessionLifecycleTest, requestAddAppliesTheTrashPref)
{
    auto trash_source = std::optional<bool>{};
    auto const tag = session_.torrent_add_prompt.connect_scoped(
        [&trash_source](AddData const& add, AddOptions const& /*options*/) { trash_source = add.trash_source; });

    for (auto const trash_pref : { false, true }) {
        trash_source.reset();
        prefs_.set(TR_KEY_trash_original_torrent_files, trash_pref);
        session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always);
        EXPECT_EQ(trash_pref, trash_source);
    }
}

TEST_F(AppSessionLifecycleTest, requestAddPassesItsOptionsOn)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto preset = std::optional<AddOptions>{};
    auto const tag = session_.torrent_add_prompt.connect_scoped(
        [&preset](AddData const& /*add*/, AddOptions const& options) { preset = options; });

    prefs_.set(TR_KEY_start_added_torrents, true);
    auto options = AddOptions{};
    options.paused = true;
    options.download_dir = "/somewhere/else";

    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always, options);
    ASSERT_TRUE(preset.has_value());
    EXPECT_EQ(true, preset->paused);
    EXPECT_EQ("/somewhere/else", preset->download_dir);

    // a prompt gets what the request left unset from the prefs
    preset.reset();
    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Always);
    ASSERT_TRUE(preset.has_value());
    EXPECT_EQ(false, preset->paused);
    EXPECT_FALSE(std::empty(preset->download_dir));
    EXPECT_EQ(prefs_.get<std::string>(TR_KEY_download_dir), preset->download_dir);

    session_.request_add(AddData{ MagnetLink }, Session::AddPrompt::Never, options);
    auto const body = next_add_body(server);
    EXPECT_TRUE(body.contains("/somewhere/else"));
    EXPECT_TRUE(body.contains(R"("paused":true)"));
}

TEST_F(AppSessionLifecycleTest, requestAddOnlyPromptsForNothingWhenAskedTo)
{
    auto prompts = Emissions{ session_.torrent_add_prompt };

    prefs_.set(TR_KEY_show_options_window, true);
    EXPECT_FALSE(session_.request_add(AddData{}));
    EXPECT_TRUE(std::empty(prompts));

    EXPECT_TRUE(session_.request_add(AddData{}, Session::AddPrompt::Always));
    EXPECT_EQ(1U, std::size(prompts));
}

TEST_F(AppSessionLifecycleTest, requestAddKeyReportsWhatItCannotAdd)
{
    auto prompts = Emissions{ session_.torrent_add_prompt };
    auto reports = Emissions<Session::AddReport const&>{ session_.torrent_add_report };

    EXPECT_FALSE(session_.request_add_key("/no/such/file.torrent"sv));
    EXPECT_FALSE(session_.request_add_key("/nor/this.torrent"sv, Session::AddPrompt::Always));

    ASSERT_TRUE(loop_.pump_until([&reports] { return !std::empty(reports); }));
    auto const& failed = reports.front().failed;
    ASSERT_EQ(2U, std::size(failed));
    EXPECT_EQ("/no/such/file.torrent"sv, failed[0].name);
    EXPECT_EQ("/nor/this.torrent"sv, failed[1].name);
    EXPECT_TRUE(std::empty(prompts));

    EXPECT_TRUE(session_.request_add_key(MagnetLink, Session::AddPrompt::Always));
    EXPECT_EQ(1U, std::size(prompts));
}

TEST_F(AppSessionLifecycleTest, aPromptedUrlBringsItsMetainfo)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const url = serve_asset(server, Debian);
    auto const prompted = prompted_add_for(url);

    ASSERT_TRUE(prompted.has_value());
    EXPECT_EQ(AddData::Type::Metainfo, prompted->type);
    EXPECT_EQ(asset_contents(Debian), prompted->metainfo);
    EXPECT_EQ(url, prompted->source);
}

// Resolving adds nothing, and a remote session would be sent the whole file.
TEST_F(AppSessionLifecycleTest, resolveAddSendsNoFileThatIsNotATorrent)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto const source = fmt::format("{:s}/corrupt.torrent", sandbox_dir());
    ASSERT_TRUE(tr_file_save(source, "this is not a torrent"sv));

    auto n_failed = size_t{};
    auto const tag = session_.torrent_add_report.connect_scoped(
        [&n_failed](Session::AddReport const& report) { n_failed += std::size(report.failed); });

    auto const wanted = std::make_shared<int const>();
    session_.resolve_add(AddData{ source }, wanted, [](std::optional<AddData> const& /*result*/) {});

    ASSERT_TRUE(loop_.pump_until([&n_failed] { return n_failed != 0U; }));
    loop_.drain();
    EXPECT_EQ(1U, n_failed);
    EXPECT_TRUE(std::ranges::none_of(server.request_bodies(), [](auto const& body) {
        return body.contains("torrent_add") || body.contains("torrent-add");
    }));
}

// The session may be able to reach what this client can't.
TEST_F(AppSessionLifecycleTest, aPromptedUrlThatCantBeFetchedStaysAUrl)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    auto const prompted = prompted_add_for(url);

    ASSERT_TRUE(prompted.has_value());
    EXPECT_EQ(AddData::Type::Url, prompted->type);
    EXPECT_EQ(url, prompted->source);
}

TEST_F(AppSessionLifecycleTest, aUrlFetchedAcrossAStopPromptsNothing)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto prompts = Emissions{ session_.torrent_add_prompt };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    session_.request_add(AddData{ url }, Session::AddPrompt::Always);
    session_.stop();

    auto done = false;
    rpc_.fetch(url, std::chrono::seconds{ 30 }, [&done](tr_web::FetchResponse const& /*response*/) { done = true; });
    ASSERT_TRUE(loop_.pump_until([&done] { return done; }));
    loop_.drain();

    EXPECT_TRUE(std::empty(prompts));
}

TEST_F(AppSessionLifecycleTest, aFetchIsPendingUntilItLands)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto changes = Emissions{ session_.add_fetch_changed };

    auto const wanted = std::make_shared<int const>();
    auto resolved = false;
    session_.resolve_add(
        AddData{ fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()) },
        wanted,
        [&resolved](std::optional<AddData> const& /*result*/) { resolved = true; });
    EXPECT_TRUE(session_.add_fetch_pending());
    EXPECT_EQ(1U, std::size(changes));

    ASSERT_TRUE(loop_.pump_until([&resolved] { return resolved; }));
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));
}

// the session fetches a URL it is sent before it replies
TEST_F(AppSessionLifecycleTest, aUrlSentToTheSessionIsPendingUntilItReplies)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto changes = Emissions{ session_.add_fetch_changed };

    session_.add_torrent(AddData{ MagnetLink });
    EXPECT_FALSE(session_.add_fetch_pending());

    session_.add_torrent(AddData{ "https://example.com/x.torrent"sv });
    session_.add_torrent(AddData{ "https://example.com/y.torrent"sv }); // a second fetch changes nothing
    EXPECT_TRUE(session_.add_fetch_pending());
    EXPECT_EQ(1U, std::size(changes));

    EXPECT_TRUE(loop_.pump_until([this] { return !session_.add_fetch_pending(); }));
    EXPECT_EQ(2U, std::size(changes));
}

TEST_F(AppSessionLifecycleTest, aFetchNobodyWantsStillEndsItsPending)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto wanted = std::make_shared<int const>();
    session_.resolve_add(
        AddData{ fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port()) },
        wanted,
        [](std::optional<AddData> const& /*result*/) {});
    wanted.reset();
    EXPECT_TRUE(session_.add_fetch_pending());

    EXPECT_TRUE(loop_.pump_until([this] { return !session_.add_fetch_pending(); }));
}

TEST_F(AppSessionLifecycleTest, aStopEndsAPendingFetch)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    server.serve_on_get("not a torrent");

    auto changes = Emissions{ session_.add_fetch_changed };

    auto const url = fmt::format("http://127.0.0.1:{:d}/x.torrent", server.port());
    session_.request_add(AddData{ url }, Session::AddPrompt::Always);
    ASSERT_TRUE(session_.add_fetch_pending());

    session_.stop();
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));

    // a fetch sent after the stop lands after the one sent before it
    auto done = false;
    rpc_.fetch(url, std::chrono::seconds{ 30 }, [&done](tr_web::FetchResponse const& /*response*/) { done = true; });
    ASSERT_TRUE(loop_.pump_until([&done] { return done; }));
    loop_.drain();
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_EQ(2U, std::size(changes));
}

// Arch has no trackers or webseeds, so running it stays off the network.
TEST_F(AppSessionLifecycleTest, startCanLoadTheTorrentsPaused)
{
    // whether the session's one torrent is paused, once a fetch brings it back
    auto const fetch_paused = [this] -> std::optional<bool> {
        session_.refresh_all_torrents(TorrentKeySet::MainAll);
        if (!loop_.pump_until([this] { return session_.torrents().size() == 1U; })) {
            return {};
        }
        return session_.torrents()[0].is_paused();
    };

    session_.start();
    ASSERT_TRUE(add_over_rpc(Arch, false));

    session_.stop();
    ASSERT_TRUE(pump_until_closed());
    session_.start(true);
    EXPECT_EQ(std::optional{ true }, fetch_paused());

    session_.send_torrent_verb(TR_KEY_torrent_start, { session_.torrents()[0].id() });
    ASSERT_TRUE(loop_.pump_until([this] { return !session_.torrents()[0].is_paused(); }));

    // these starts wait for the close
    session_.stop();
    session_.start(false);
    ASSERT_TRUE(loop_.pump_until([this] { return source_changes_ == 3; }));

    // a loaded torrent starts once the session has looked at its files
    auto const deadline = std::chrono::steady_clock::now() + 10s;
    auto paused = fetch_paused();
    while (paused == std::optional{ true } && std::chrono::steady_clock::now() < deadline) {
        loop_.drain();
        paused = fetch_paused();
    }
    loop_.drain();
    EXPECT_EQ(std::optional{ false }, paused);

    session_.stop();
    session_.start(true);
    ASSERT_TRUE(loop_.pump_until([this] { return source_changes_ == 4; }));
    EXPECT_EQ(std::optional{ true }, fetch_paused());
}

TEST_F(AppSessionLifecycleTest, waitForCloseFinishesTheCloseOnce)
{
    session_.start();
    session_.stop();

    session_.wait_for_close();
    EXPECT_FALSE(session_.is_closing());

    loop_.drain(); // the thread's own report of the finished close
    EXPECT_FALSE(session_.is_closing());
}

// The config dir is free again as soon as the destructor returns.
TEST_F(AppSessionLifecycleTest, destroyingASessionFinishesItsClose)
{
    {
        auto started = Session{ sandbox_dir(), prefs_, toolkit_ };
        started.start();
        ASSERT_TRUE(started.is_embedded());
    }

    {
        auto closing = TestSession{ sandbox_dir(), prefs_, toolkit_ };
        closing.start();
        ASSERT_TRUE(closing.is_embedded());
        closing.stop();
        ASSERT_TRUE(closing.is_closing());
    }

    loop_.drain();
    session_.start();
    EXPECT_EQ(0, contentions_);
    EXPECT_TRUE(session_.is_embedded());
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateReportsTheRuleCountAndRefreshesTheInfo)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.set_body_override(R"({"jsonrpc":"2.0","id":1,"result":{"blocklist_size":42}})");

    auto changes = Emissions{ session_.blocklist_update_changed };
    session_.update_blocklist();
    EXPECT_TRUE(session_.blocklist_update_pending());
    EXPECT_EQ(1U, std::size(changes));

    EXPECT_TRUE(loop_.pump_until([this] { return session_.blocklist_info().rule_count.has_value(); }));
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(2U, std::size(changes));
    EXPECT_EQ(std::vector<int64_t>{ 42 }, updated_);
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_EQ(42, session_.blocklist_info().rule_count);
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateErrorReportsItsMessage)
{
    struct LocalTest {
        bool advertise_tr5 = false;
        std::string_view body;
        std::string_view expected;
    };

    static auto constexpr Tests = std::to_array<LocalTest>({
        { .advertise_tr5 = true, .body = ErrorBody, .expected = "nope"sv },
        { .advertise_tr5 = false, .body = R"({"result":"Not Found","arguments":{}})"sv, .expected = "Not Found"sv },
    });

    for (auto const& test : Tests) {
        auto server = MockRpcServer{ test.advertise_tr5, /*require_auth=*/false, std::string{ test.body } };
        start_on(server);
        failed_.clear();

        session_.update_blocklist();

        EXPECT_TRUE(loop_.pump_until([this] { return !std::empty(failed_); }));
        EXPECT_EQ(std::vector<std::string>{ std::string{ test.expected } }, failed_);
        EXPECT_TRUE(std::empty(updated_));

        session_.stop();
        loop_.drain();
    }
}

TEST_F(AppSessionLifecycleTest, aBlocklistUpdateWithoutARuleCountFails)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);

    session_.update_blocklist();

    EXPECT_TRUE(loop_.pump_until([this] { return !std::empty(failed_); }));
    EXPECT_TRUE(std::empty(updated_));
}

// The update was the stopped session's, so the next one may start its own.
TEST_F(AppSessionLifecycleTest, aStopEndsAPendingBlocklistUpdateUnreported)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    session_.update_blocklist();
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](auto const& body) { return body.contains("blocklist_update"); });
    }));

    auto changes = Emissions{ session_.blocklist_update_changed };
    session_.stop();
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(1U, std::size(changes));

    loop_.drain();
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_TRUE(std::empty(updated_));
    EXPECT_EQ(1U, std::size(changes));
}

// Stopping or switching sessions cancels an in-flight relocate's or stats reset's error signal.
TEST_F(AppSessionLifecycleTest, aStopIgnoresAPendingSetLocationOrStatsResetFailure)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    auto location_failures = Emissions{ session_.torrent_location_failed };
    auto reset_failures = Emissions{ session_.session_stats_reset_failed };

    session_.set_torrent_location({ 1 }, "/elsewhere", true);
    session_.reset_session_stats();
    session_.stop();

    for (auto const* const method : { "torrent_set_location", "session_stats_reset" }) {
        ASSERT_TRUE(loop_.pump_until([&server, method] {
            return std::ranges::any_of(server.request_bodies(), [method](auto const& body) { return body.contains(method); });
        })) << method;
    }
    loop_.drain();
    EXPECT_TRUE(std::empty(location_failures));
    EXPECT_TRUE(std::empty(reset_failures));
}

// Stopping or switching sessions cancels an in-flight rename's error signal.
TEST_F(AppSessionLifecycleTest, aStopIgnoresAPendingRenameFailure)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    auto failures = Emissions{ session_.torrent_rename_failed };

    session_.rename_torrent_path({ 1 }, "old", "new");
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](std::string const& body) {
            return body.contains("torrent_rename_path");
        });
    }));

    session_.stop();
    loop_.drain();
    EXPECT_TRUE(std::empty(failures));
}

// Stopping or switching sessions drops pending `torrent_set_done` replies, whether cut short
// during `torrent_set` or during its follow-up re-fetch.
TEST_F(AppSessionLifecycleTest, aStopDropsPendingTorrentSetDone)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    // first set succeeds so its re-fetch hangs; second set hangs directly
    server.answer_only({ std::string{} });

    auto done = Emissions{ session_.torrent_set_done };
    std::ignore = session_.set_torrents({ 1 }, TR_KEY_peer_limit, 7);
    ASSERT_TRUE(loop_.pump_until([&server] {
        return std::ranges::any_of(server.request_bodies(), [](std::string const& body) {
            return parse_request(body).method == "torrent_get"sv;
        });
    }));
    std::ignore = session_.set_torrents({ 2 }, TR_KEY_peer_limit, 8);

    session_.stop();
    loop_.drain();
    EXPECT_TRUE(std::empty(done));
}

// Nothing listens on port 1, so the download fails without leaving this machine.
// The failure arrives once the old session closes, and is the old session's.
TEST_F(AppSessionLifecycleTest, aRestartEndsAPendingEmbeddedBlocklistUpdateUnreported)
{
    auto settings = offline_settings(sandbox_dir());
    settings.insert_or_assign(TR_KEY_blocklist_url, "http://127.0.0.1:1/blocklist"sv);
    tr::settings::save(tr_sessionGetSettingsFilename(sandbox_dir()), settings);

    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.update_blocklist();
    session_.restart();
    EXPECT_FALSE(session_.blocklist_update_pending());

    ASSERT_TRUE(pump_until_closed());
    loop_.drain();
    EXPECT_TRUE(std::empty(failed_));
    EXPECT_TRUE(std::empty(updated_));
}

// libtransmission never saves an embedded session's settings, so switching to another session must.
TEST_F(AppSessionLifecycleTest, stoppingAnEmbeddedSessionSavesItsSettings)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto params = tr_variant::Map{ 1U };
    params.try_emplace(TR_KEY_peer_limit_global, int64_t{ 77 });
    auto applied = false;
    session_.send(TR_KEY_session_set, std::move(params), [&applied](RpcResponse const& response) {
        EXPECT_TRUE(response.success());
        applied = true;
    });
    ASSERT_TRUE(loop_.pump_until([&applied] { return applied; }));
    prefs_.set(TR_KEY_show_toolbar, false);

    session_.stop();
    auto const saved = saved_settings();
    EXPECT_EQ(77, saved.value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_EQ(std::optional{ false }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_TRUE(pump_until_closed());
}

// The session may not have applied the newest change yet when the user quits.
TEST_F(AppSessionLifecycleTest, stoppingAnEmbeddedSessionSavesAChangeStillOnItsWay)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.embedded_session()->run_in_session_thread([] { std::this_thread::sleep_for(200ms); });
    prefs_.set(TR_KEY_peer_limit_global, 77);

    session_.stop();
    EXPECT_EQ(77, saved_settings().value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_TRUE(pump_until_closed());
}

// A daemon saves its own settings, so the file keeps the local ones for the next embedded session.
TEST_F(AppSessionLifecycleTest, shuttingDownOnADaemonSavesOnlyTheAppPrefs)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);

    auto remote = tr_variant::Map{ 1U };
    remote.try_emplace(TR_KEY_download_dir, "/the/daemons/downloads"sv);
    session_.import_session_settings(remote);
    ASSERT_EQ("/the/daemons/downloads", prefs_.get<std::string>(TR_KEY_download_dir));
    prefs_.set(TR_KEY_show_toolbar, false);
    auto const n_requests = std::size(server.request_bodies());

    session_.shut_down();
    loop_.drain();

    EXPECT_EQ(1, session_.exit_timers_);
    auto const saved = saved_settings();
    EXPECT_EQ(sandbox_dir(), saved.value_if<std::string_view>(TR_KEY_download_dir));
    EXPECT_EQ(std::optional{ false }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_EQ(n_requests, std::size(server.request_bodies()));

    // A later `stop()` does nothing once `shut_down()` has already saved and stopped the session.
    prefs_.set(TR_KEY_show_toolbar, true);
    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(std::optional{ false }, saved_settings().value_if<bool>(TR_KEY_show_toolbar));
}

// The user has quit, so in-flight requests don't fail and new work after `shut_down()` is ignored.
TEST_F(AppSessionLifecycleTest, nothingFailsAfterAShutDown)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    server.answer_nothing();

    auto failures = 0;
    auto prompts = 0;
    auto const rename_tag = session_.torrent_rename_failed.connect_scoped(
        [&failures](Session::RenameError const& /*error*/) { ++failures; });
    auto const location_tag = session_.torrent_location_failed.connect_scoped(
        [&failures](Session::LocationError const& /*error*/) { ++failures; });
    auto const add_tag = session_.torrent_add_report.connect_scoped(
        [&failures](Session::AddReport const& /*report*/) { ++failures; });
    auto const prompt_tag = session_.torrent_add_prompt.connect_scoped(
        [&prompts](AddData const& /*add*/, AddOptions const& /*options*/) { ++prompts; });
    session_.add_torrent(AddData{ MagnetLink });
    session_.update_blocklist();
    session_.rename_torrent_path({ 1 }, "old", "new");
    session_.set_torrent_location({ 1 }, "/new/location", true);
    session_.test_port();
    prefs_.set(TR_KEY_peer_limit_global, int64_t{ 88 });
    session_.send(TR_KEY_session_stats, {}, [&failures](RpcResponse const& /*response*/) { ++failures; });

    session_.shut_down();
    loop_.drain();

    EXPECT_FALSE(session_.port_test_pending());
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(std::empty(failed_));

    // Work issued after `shut_down()` is ignored rather than stranding state or reporting errors.
    auto bad_file = AddData{};
    bad_file.type = AddData::Type::File;
    bad_file.source = "/bad.torrent";
    bad_file.metainfo = "not bencode";
    EXPECT_FALSE(session_.request_add(bad_file, Session::AddPrompt::Always));
    EXPECT_FALSE(session_.request_add_key("/no/such/file.torrent"sv));
    auto const wanted = std::make_shared<int>(0);
    session_.resolve_add(bad_file, wanted, [&failures](std::optional<AddData> const& /*resolved*/) { ++failures; });
    session_.add_torrent(AddData{ "http://127.0.0.1:1/a.torrent" });
    session_.test_port();
    session_.update_blocklist();
    prefs_.set(TR_KEY_peer_limit_global, int64_t{ 99 });
    session_.send(TR_KEY_session_stats, {}, [&failures](RpcResponse const& /*response*/) { ++failures; });
    EXPECT_EQ(Session::Tag{}, session_.set_torrents({ 1 }, {}));
    session_.restart();
    loop_.drain();

    EXPECT_FALSE(session_.is_started());
    EXPECT_FALSE(session_.add_fetch_pending());
    EXPECT_FALSE(session_.port_test_pending());
    EXPECT_FALSE(session_.blocklist_update_pending());
    EXPECT_EQ(0U, session_.pending_session_sets(TR_KEY_peer_limit_global));
    EXPECT_EQ(0, prompts);
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(std::empty(failed_));
}

// A client ends its process on `shut_down_finished`, so it fires once whatever the source,
// and only when nothing is left to wait for.
TEST_F(AppSessionLifecycleTest, aShutDownFinishesAfterTheEmbeddedSessionsClose)
{
    auto finishes = 0;
    auto closing_at_finish = true;
    auto const tag = session_.shut_down_finished.connect_scoped([this, &finishes, &closing_at_finish] {
        ++finishes;
        closing_at_finish = session_.is_closing();
    });
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.shut_down();
    EXPECT_FALSE(session_.has_shut_down());
    ASSERT_TRUE(loop_.pump_until([&finishes] { return finishes != 0; }));
    EXPECT_FALSE(closing_at_finish);
    EXPECT_TRUE(session_.has_shut_down());
    loop_.drain();
    EXPECT_EQ(1, finishes);
}

TEST_F(AppSessionLifecycleTest, aShutDownFinishesOnTheNextTurnWithNoCloseToWaitFor)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_negotiated(server);
    auto finishes = 0;
    auto const tag = session_.shut_down_finished.connect_scoped([&finishes] { ++finishes; });

    session_.shut_down();
    EXPECT_EQ(0, finishes); // not while the client is still in its call
    EXPECT_FALSE(session_.has_shut_down());
    EXPECT_FALSE(session_.is_closing());
    loop_.drain();
    EXPECT_EQ(1, finishes);
    EXPECT_TRUE(session_.has_shut_down());
}

// A process that can't get back to its event loop finishes its exit by waiting.
TEST_F(AppSessionLifecycleTest, waitForCloseFinishesAShutDown)
{
    auto finishes = 0;
    auto const tag = session_.shut_down_finished.connect_scoped([&finishes] { ++finishes; });
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    session_.shut_down();
    session_.wait_for_close();
    EXPECT_EQ(1, finishes);
    EXPECT_TRUE(session_.has_shut_down());

    loop_.drain(); // the thread's own report of the finished close
    EXPECT_EQ(1, finishes);
}

TEST_F(AppSessionLifecycleTest, aSecondShutDownDoesNothing)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto screens_left = 0;
    session_.shut_down([&screens_left] { ++screens_left; });
    session_.shut_down([&screens_left] { ++screens_left; });
    EXPECT_EQ(1, session_.exit_timers_);
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(1, screens_left);
    EXPECT_TRUE(pump_until_closed());
}

// A quit gives a pending edit the same last chance as a switch: after the windows hide,
// while a pref set still reaches the session.
TEST_F(AppSessionLifecycleTest, shuttingDownFiresStoppingOnceTheScreenIsLeft)
{
    session_.start();
    ASSERT_TRUE(session_.is_embedded());

    auto left_screen = false;
    auto stoppings = 0;
    auto after_leaving_screen = false;
    auto sets_in_flight = size_t{};
    auto const tag = session_.stopping.connect_scoped([this, &left_screen, &stoppings, &after_leaving_screen, &sets_in_flight] {
        ++stoppings;
        after_leaving_screen = left_screen;
        prefs_.set(TR_KEY_peer_limit_global, size_t{ 111 });
        sets_in_flight = session_.pending_session_sets(TR_KEY_peer_limit_global);
    });
    session_.shut_down([&left_screen] { left_screen = true; });
    session_.stop(); // does nothing after shut_down()

    EXPECT_EQ(1, stoppings);
    EXPECT_TRUE(after_leaving_screen);
    EXPECT_EQ(1U, sets_in_flight);
    EXPECT_TRUE(pump_until_closed());
}

namespace
{

struct TransportLog {
    tr::interop::Instance* published = nullptr;
    bool withdrawn = false; // the coordinator let go of the transport, as `withdraw()` does
};

class LoggingTransport final : public tr::interop::Transport
{
public:
    explicit LoggingTransport(TransportLog& log) noexcept
        : log_{ log }
    {
    }

    LoggingTransport(LoggingTransport&&) = delete;
    LoggingTransport(LoggingTransport const&) = delete;
    LoggingTransport& operator=(LoggingTransport&&) = delete;
    LoggingTransport& operator=(LoggingTransport const&) = delete;

    ~LoggingTransport() override
    {
        log_.withdrawn = true;
    }

    void publish(tr::interop::Instance& self) noexcept override
    {
        log_.published = &self;
    }

    [[nodiscard]] std::unique_ptr<tr::interop::Instance> find_other_instance() noexcept override
    {
        return {};
    }

private:
    TransportLog& log_;
};

[[nodiscard]] std::unique_ptr<tr::interop::StartupCoordinator> make_coordinator(std::string config_dir, TransportLog& log)
{
    return std::make_unique<tr::interop::StartupCoordinator>(std::move(config_dir), std::make_unique<LoggingTransport>(log));
}

} // namespace

// Another product's launch may compare the answer, as text, with its own canonical dir.
TEST_F(AppSessionLifecycleTest, publishesItsCanonicalConfigDir)
{
    auto log = TransportLog{};
    auto prefs = Prefs{ sandbox_dir() };
    auto session = TestSession{ fmt::format("{:s}/./", sandbox_dir()), prefs, toolkit_ };

    session.publish(make_coordinator(sandbox_dir(), log), [](std::string_view /*activation_token*/) {});
    ASSERT_NE(nullptr, log.published);
    EXPECT_EQ(tr::interop::canonical_config_dir(sandbox_dir()), log.published->config_dir());
}

// A launch that arrives while the client leaves the screen waits for this process to exit,
// and a dialog that commits its edits as it hides gets them into the save.
TEST_F(AppSessionLifecycleTest, shutDownWithdrawsThenLeavesTheScreenThenSaves)
{
    auto log = TransportLog{};
    auto prefs = Prefs{ sandbox_dir() };
    auto session = TestSession{ sandbox_dir(), prefs, toolkit_ };
    auto stops = 0;
    auto const stop_tag = session.stopped.connect_scoped([&stops] { ++stops; });

    session.start();
    session.publish(make_coordinator(sandbox_dir(), log), [](std::string_view /*activation_token*/) {});
    ASSERT_FALSE(log.withdrawn);

    auto const old_toolbar = prefs.get<bool>(TR_KEY_show_toolbar);
    auto const new_peer_limit = prefs.get<int64_t>(TR_KEY_peer_limit_global) + 1;
    auto left_screen = false;
    session.shut_down([&] {
        left_screen = true;
        EXPECT_TRUE(log.withdrawn);
        EXPECT_TRUE(session.is_shutting_down());
        EXPECT_EQ(0, stops);
        prefs.set(TR_KEY_show_toolbar, !old_toolbar); // an app pref committed as a dialog hides
        prefs.set(TR_KEY_peer_limit_global, new_peer_limit); // a core session pref committed as a dialog hides
    });

    EXPECT_TRUE(left_screen);
    EXPECT_EQ(1, stops);
    auto const saved = saved_settings();
    EXPECT_EQ(std::optional{ !old_toolbar }, saved.value_if<bool>(TR_KEY_show_toolbar));
    EXPECT_EQ(std::optional{ new_peer_limit }, saved.value_if<int64_t>(TR_KEY_peer_limit_global));
    EXPECT_TRUE(loop_.pump_until([&session] { return !session.is_closing(); }));
}

// The next session never shows the previous one's values, and numbers its torrents from 1 too.
TEST_F(AppSessionLifecycleTest, stopForgetsTheSessionsInfoAndTorrents)
{
    auto server = replying(R"({"blocklist_date":1700000000,"blocklist_size":42,"version":"9.9.9"})");
    start_on(server);

    session_.refresh_session_info();
    ASSERT_TRUE(loop_.pump_until([this] { return !std::empty(session_.session_version()); }));
    EXPECT_EQ(42, session_.blocklist_info().rule_count);
    EXPECT_EQ(Session::BlocklistInfo::Updated::At, session_.blocklist_info().updated);
    EXPECT_EQ("9.9.9"sv, session_.session_version());

    auto row = make_row(1, kv(TR_KEY_name, "kept"sv));
    session_.torrents().update(make_args(make_list(std::move(row))), TorrentList::Coverage::Partial);
    ASSERT_EQ(1U, session_.torrents().size());

    session_.stop();
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(Session::BlocklistInfo{}, session_.blocklist_info());
    EXPECT_TRUE(std::empty(session_.session_version()));
    EXPECT_EQ(0U, session_.torrents().size());
}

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

// --- changing the source

TEST_F(AppSessionLifecycleTest, changeSourceRefusesAProblemAndChangesNothing)
{
    session_.start();
    auto source = SessionSource::from_prefs(prefs_);
    source.remote = true;
    source.host = {};

    EXPECT_FALSE(session_.change_source(source));
    EXPECT_FALSE(prefs_.get<bool>(TR_KEY_remote_session_enabled));
    EXPECT_TRUE(session_.is_embedded());
    EXPECT_EQ(0, stops_);
}

TEST_F(AppSessionLifecycleTest, changeSourceRestartsOnlyForAnotherSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const url = session_.remote_url();

    // the password isn't used without authentication
    auto source = SessionSource::from_prefs(prefs_);
    source.password = "unused";
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, source_changes_);
    EXPECT_EQ("unused"sv, prefs_.get<std::string>(TR_KEY_remote_session_password));

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(2, source_changes_);
    EXPECT_TRUE(session_.is_embedded());

    source.remote = true;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(2, stops_);
    EXPECT_EQ(3, source_changes_);
    EXPECT_EQ(url, session_.remote_url());
    EXPECT_TRUE(pump_until_closed());
}

// e.g. after `credentials_rejected`: applying the same source starts it again
TEST_F(AppSessionLifecycleTest, changeSourceStartsAStoppedSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    session_.stop();

    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(1, stops_);
    EXPECT_EQ(2, source_changes_);
    EXPECT_FALSE(std::empty(session_.remote_url()));
}

// e.g. a daemon on the same config dir: the session in use keeps running, and the dialog says why
TEST_F(AppSessionLifecycleTest, changeSourceRefusesALocalSessionWhileAnotherProcessHoldsTheConfigDir)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const url = session_.remote_url();
    auto holder = hold_config_dir();

    auto source = SessionSource::from_prefs(prefs_);
    source.remote = false;
    EXPECT_FALSE(session_.change_source(source));
    EXPECT_TRUE(prefs_.get<bool>(TR_KEY_remote_session_enabled));
    EXPECT_EQ(url, session_.remote_url());
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_config_dir_contended()) << "the session in use needs no dir";

    // a remote source needs no config dir
    source.remote = true;
    source.port = server.port() + 1;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_EQ(1, stops_);

    holder.reset();

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_TRUE(session_.is_embedded());
}

// e.g. a daemon started on the dir while this client ran a remote session: its settings.json is the daemon's
TEST_F(AppSessionLifecycleTest, aRefusedSwitchLeavesTheHeldConfigDirsSettingsAlone)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    start_on(server);
    auto const holder = hold_config_dir();
    auto const before = settings_file();

    auto source = SessionSource::from_prefs(prefs_);
    source.remote = false;
    ASSERT_FALSE(session_.change_source(source));
    prefs_.set(TR_KEY_show_toolbar, !prefs_.get<bool>(TR_KEY_show_toolbar));
    session_.shut_down();

    EXPECT_EQ(before, settings_file());
}

// e.g. a first launch's connection dialog: nothing starts
TEST_F(AppSessionLifecycleTest, changeSourceRefusesALocalSessionWithNoSessionRunning)
{
    auto const holder = hold_config_dir();

    EXPECT_FALSE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(1, contentions_);
    EXPECT_FALSE(session_.is_started());
    EXPECT_EQ(0, source_changes_);
    EXPECT_EQ(0, stops_);
}

// This process's own closing session holds the dir until its close ends; the start waits for it.
TEST_F(AppSessionLifecycleTest, changeSourceTakesALocalSessionWhileItsOwnCloses)
{
    session_.start();
    auto source = SessionSource::from_prefs(prefs_);
    source.remote = true;
    source.host = "example.com";
    ASSERT_TRUE(session_.change_source(source));

    source.remote = false;
    EXPECT_TRUE(session_.change_source(source));
    EXPECT_TRUE(pump_until_closed());
    EXPECT_TRUE(loop_.pump_until([this] { return session_.is_embedded(); }));
    EXPECT_EQ(0, contentions_);
}

// e.g. a first launch's connection dialog, with an add prompt that follows `stopped` already open
TEST_F(AppSessionLifecycleTest, changeSourceDoesNotStopASessionThatNeverStarted)
{
    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_EQ(0, stops_);
    EXPECT_EQ(1, source_changes_);
    EXPECT_TRUE(session_.is_embedded());
}

TEST_F(AppSessionLifecycleTest, aRemoteStartReadsTheSourceNormalized)
{
    set_remote_prefs(" example.com "sv, 9091);
    prefs_.set(TR_KEY_remote_session_url_base_path, "custom"s);
    session_.start();

    EXPECT_EQ("http://example.com:9091/custom/rpc"sv, session_.remote_url());
}

TEST_F(AppSessionLifecycleTest, rejectedCredentialsStopTheSession)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true, /*require_auth=*/true };
    auto rejections = 0;
    auto const tag = session_.credentials_rejected.connect_scoped([this, &rejections] {
        EXPECT_TRUE(std::empty(session_.remote_url())); // stopped first
        ++rejections;
    });
    start_on(server);

    session_.refresh_session_stats();

    EXPECT_TRUE(loop_.pump_until([&rejections] { return rejections > 0; }));
    EXPECT_EQ(1, rejections);
    EXPECT_EQ(1, stops_);
    loop_.drain();
    EXPECT_EQ(1, rejections);
}

TEST_F(AppSessionLifecycleTest, aLaunchStartsTheSessionThatPrefsName)
{
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    set_remote_prefs("127.0.0.1"sv, server.port());

    EXPECT_TRUE(session_.launch());
    EXPECT_TRUE(session_.is_started());
    EXPECT_EQ(1, source_changes_);
}

// with no settings.json, the user picks a session before any starts
TEST_F(AppSessionLifecycleTest, aFirstLaunchStartsNothing)
{
    ASSERT_TRUE(tr_sys_path_remove(tr_sessionGetSettingsFilename(sandbox_dir())));

    EXPECT_FALSE(session_.launch());
    EXPECT_FALSE(session_.is_started());
    EXPECT_EQ(0, source_changes_);

    // the connection dialog's choice starts it
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    set_remote_prefs("127.0.0.1"sv, server.port());
    EXPECT_TRUE(session_.change_source(SessionSource::from_prefs(prefs_)));
    EXPECT_TRUE(session_.is_started());
    EXPECT_EQ(0, stops_);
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
