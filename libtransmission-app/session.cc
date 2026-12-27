// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/session.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint>
#include <cstdio> // stderr
#include <cstdlib> // std::_Exit(), EXIT_FAILURE
#include <ctime> // std::time()
#include <functional>
#include <iterator> // std::back_inserter(), std::end()
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "libtransmission/constants.h" // TrHttpServerRpcRelativePath, TrHttpServerWebRelativePath
#include "libtransmission/converters.h"
#include "libtransmission/crypto-utils.h" // tr_base64_encode()
#include "libtransmission/digest.h" // tr_sha1_digest_t
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/macros.h"
#include "libtransmission/quark.h"
#include "libtransmission/serializer.h"
#include "libtransmission/session-id.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/timer.h"
#include "libtransmission/torrent-builder.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/transmission.h"
#include "libtransmission/types.h"
#include "libtransmission/values.h"
#include "libtransmission/variant.h"
#include "libtransmission/web-utils.h"
#include "libtransmission/web.h" // tr_web::FetchResponse

#include "libtransmission-app/interop.h"
#include "libtransmission-app/prefs.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session-poller.h"
#include "libtransmission-app/startup-coordinator.h"
#include "libtransmission-app/toolkit.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/trash.h"
#include "libtransmission-app/uniform-value.h"
#include "libtransmission-app/watch-dir.h"

using namespace std::chrono_literals;
using namespace std::string_view_literals;

namespace tr::app
{

tr_variant::Vector make_fields(std::span<tr_quark const> const keys)
{
    auto fields = tr_variant::Vector{};
    fields.reserve(std::size(keys));
    std::ranges::transform(keys, std::back_inserter(fields), [](tr_quark const key) {
        return tr_variant::unmanaged_string(key);
    });
    return fields;
}

void exit_process_after(std::chrono::milliseconds const delay)
{
    std::thread{ [delay] {
        std::this_thread::sleep_for(delay);
        fmt::print(stderr, "Still shutting down after {:d} ms; exiting anyway.\n", delay.count());
        std::_Exit(EXIT_FAILURE);
    } }.detach();
}

namespace
{

// how long after a request or a reply the connection shows traffic
auto constexpr ActivityPeriod = 3s;

// how long after the last reply the connection is `Responding`; `LastResponded` follows until `NotRespondingAfter`
auto constexpr RespondingPeriod = 30s;
auto constexpr NotRespondingAfter = 2min;

[[nodiscard]] SessionSource remote_source(Prefs const& prefs)
{
    return SessionSource::from_prefs(prefs).normalized();
}

[[nodiscard]] bool sends_credentials(SessionSource const& source) noexcept
{
    return source.requires_authentication && !std::empty(source.username);
}

[[nodiscard]] std::string url_host(SessionSource const& source)
{
    if (source.host.contains(':') && !source.host.starts_with('[')) {
        return fmt::format("[{:s}]", source.host); // a bare IPv6 literal
    }

    return source.host;
}

// `relative_path` on the remote session. `userinfo` is empty or ends with '@'.
[[nodiscard]] std::string remote_url_for(
    SessionSource const& source,
    std::string_view const relative_path,
    std::string_view const userinfo = {})
{
    return fmt::format(
        "{:s}://{:s}{:s}:{:d}{:s}{:s}",
        source.https ? "https"sv : "http"sv,
        userinfo,
        url_host(source),
        source.port,
        source.url_base_path,
        relative_path);
}

[[nodiscard]] constexpr std::optional<Session::ListKind> list_kind_for_url(tr_quark const key) noexcept
{
    for (auto const kind : Session::ListKinds) {
        if (Session::list_keys(kind).url == key) {
            return kind;
        }
    }

    return {};
}

} // namespace

namespace
{

// This process, as a later launch reaches it through the startup coordinator
class LocalInstance final : public tr::interop::ThisProcess
{
public:
    LocalInstance(
        Session& session,
        std::function<void(std::string_view)> present_window,
        AddOptions handed_options,
        std::function<void()> on_handed_add)
        : ThisProcess{ session.config_dir() }
        , session_{ session }
        , present_window_{ std::move(present_window) }
        , handed_options_{ std::move(handed_options) }
        , on_handed_add_{ std::move(on_handed_add) }
    {
    }

    [[nodiscard]] tr::interop::Reply present_window(std::string_view const activation_token) override
    {
        // COM can still call in through an object it handed out before `withdraw()`.
        if (session_.is_shutting_down() || !present_window_) {
            return tr::interop::Reply::No;
        }

        present_window_(activation_token);
        return tr::interop::Reply::Yes;
    }

    [[nodiscard]] tr::interop::Reply add_metainfo(std::string_view const metainfo) override
    {
        if (!session_.request_add(AddData::from_wire_metainfo(metainfo), Session::AddPrompt::FromPrefs, handed_options_)) {
            return tr::interop::Reply::No;
        }

        if (on_handed_add_) {
            on_handed_add_();
        }

        return tr::interop::Reply::Yes;
    }

private:
    Session& session_;
    std::function<void(std::string_view)> const present_window_;
    AddOptions const handed_options_;
    std::function<void()> const on_handed_add_;
};

} // namespace

Session::Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit)
    : Session{ std::move(config_dir), prefs, toolkit, /*with_poller=*/true }
{
}

Session::Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit, WithoutPoller /*tag*/)
    : Session{ std::move(config_dir), prefs, toolkit, /*with_poller=*/false }
{
}

Session::Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit, bool const with_poller)
    : config_dir_{ std::move(config_dir) }
    , prefs_{ prefs }
    , toolkit_{ toolkit }
    , rpc_{ [&toolkit](std::function<void()> fn) { toolkit.run_on_ui_thread(std::move(fn)); } }
    , connection_status_timer_{ toolkit.timer_maker().create([this] { update_connection_status(); }) }
    , poller_{ with_poller ? std::make_unique<SessionPoller>(*this, toolkit.timer_maker()) : nullptr }
    , watch_dir_{ std::make_unique<WatchDir>(*this, prefs, toolkit) }
{
    torrents_connection_ = torrents_.changed.connect_scoped(&Session::on_torrents_changed, this);
    reconnected_connection_ = rpc_.reconnected.connect_scoped([this] {
        // Drop pre-outage `torrent_get` replies while keeping follow-up fetches sent during this reply.
        min_fetch_seq_ = std::max(min_fetch_seq_, reply_fetch_seq_ + 1U);

        if (torrents_.generation() != reply_torrents_generation_) {
            // `clear_caches()` and `renumbered()` already ran during this reply, so `poller_` already refreshed
            if (poller_) {
                auto const blocker = poller_->reconnected_connection_.blocker();
                reconnected();
            } else {
                reconnected();
            }
            return;
        }

        auto forgot = false;
        for (size_t i = 0U; i < NUM_TR_AF_INET_TYPES; ++i) {
            if (!port_tested_in_reply_[i] && port_status_[i] != PortStatus::Unknown &&
                port_status_[i] != PortStatus::Checking) {
                port_status_[i] = PortStatus::Unknown;
                forgot = true;
            }
        }
        if (forgot) {
            port_test_changed();
        }
        reconnected();
    });
    auth_required_connection_ = rpc_.auth_required.connect_scoped([this] {
        stop();
        credentials_rejected();
    });
    data_send_connection_ = rpc_.data_send_progress.connect_scoped([this] {
        last_send_ = ConnectionStatus::Clock::now();
        update_connection_status();
    });
    // `network_response` follows, and updates the status
    data_read_connection_ = rpc_.data_read_progress.connect_scoped([this] { last_reply_ = ConnectionStatus::Clock::now(); });
    network_response_connection_ = rpc_.network_response.connect_scoped([this] {
        reply_fetch_seq_ = next_fetch_seq_;
        reply_torrents_generation_ = torrents_.generation();
        port_tested_in_reply_.fill(false);
        update_connection_status();
    });

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) {
        if (key == TR_KEY_inhibit_desktop_hibernation) {
            update_sleep_inhibit();
        }

        if (key == TR_KEY_peer_port) {
            forget_port_status();
        }

        if (key == TR_KEY_rpc_enabled) {
            web_client_changed();
        }

        if (prefs_is_core(key) && key != importing_key_) {
            sync_pref_to_session(key);
        }
    });
}

bool Session::trash_or_remove(std::string_view const path, tr_error* const error) const
{
    return tr::app::trash_or_remove(path, error, [this](std::string_view const target, std::string& why) {
        return toolkit_.trash(target, why);
    });
}

// NOLINTNEXTLINE(bugprone-exception-escape): stop() allocates
Session::~Session()
{
    if (startup_coordinator_) {
        startup_coordinator_->withdraw();
    }

    if (started_session_ != nullptr) {
        stop();
    }

    if (is_closing()) {
        close_thread_.join();
    }
}

void Session::start(bool const paused)
{
    TR_ASSERT(started_session_ == nullptr && std::empty(rpc_.url()));
    if (shutting_down_) {
        return;
    }

    config_dir_contended_ = false;

    if (prefs_.get<bool>(TR_KEY_remote_session_enabled)) {
        start_remote();
    } else {
        start_embedded(paused);
    }
}

bool Session::launch(bool const paused)
{
    if (!tr_sys_path_exists(tr_sessionGetSettingsFilename(config_dir_))) {
        return false;
    }

    start(paused);
    return true;
}

void Session::start_remote()
{
    start_after_close_.reset(); // the latest start wins

    auto source = remote_source(prefs_);
    daemon_endpoint_ = DaemonEndpoint{ .host = url_host(source), .port = source.port };
    auto url = remote_url_for(source, TrHttpServerRpcRelativePath);
    if (sends_credentials(source)) {
        rpc_.start(std::move(url), std::move(source.username), std::move(source.password));
    } else {
        rpc_.start(std::move(url));
    }

    forget_port_status(); // this session's port is untested
    source_changed();
    web_client_changed();
}

namespace
{
// a client shows its dirs and their free space before the session first writes there
void create_download_dirs(tr_session const* const session)
{
    auto const create = [](std::string_view const dir) {
        if (!std::empty(dir)) {
            tr_sys_dir_create(dir, TR_SYS_DIR_CREATE_PARENTS, 0777);
        }
    };

    create(tr_sessionGetDownloadDir(session));
    if (tr_sessionIsIncompleteDirEnabled(session)) {
        create(tr_sessionGetIncompleteDir(session));
    }
}
} // namespace

void Session::start_embedded(bool const paused)
{
    if (is_closing()) {
        start_after_close_ = paused;
        return;
    }

    TR_ASSERT(!std::empty(config_dir_));

    auto* const session = tr_sessionInit(
        config_dir_,
        true,
        tr_sessionLoadSettings(config_dir_),
        [this](std::string_view const path, tr_error* const error) { return trash_or_remove(path, error); });

    if (tr_sessionConfigDirIsContended(session)) {
        tr_sessionClose(session, 1); // it has loaded no torrents, so no tracker to wait on
        config_dir_contended_ = true;
        settings_are_elsewhere_ = true;
        config_dir_contended();
        return;
    }

    // Runs on whichever thread handles the request, e.g. the session thread for the RPC server's.
    // `session_alive_` ignores a `session_close` that arrives after `stop()`.
    auto on_rpc = [this, alive = std::weak_ptr{ session_alive_ }](tr_rpc_callback_type const type, auto /*tor_id*/) {
        if (type == TR_RPC_SESSION_CLOSE) {
            toolkit_.run_on_ui_thread([this, alive] {
                if (!alive.expired()) {
                    close_requested();
                }
            });
        }

        return TR_RPC_OK;
    };
    tr_sessionSetRPCCallback(session, std::move(on_rpc));

    create_download_dirs(session);
    started_session_ = session;
    settings_are_elsewhere_ = false;
    set_embedded_session(session);
    rpc_.start(session);

    import_session_settings(tr_sessionGetSettings(session));

    auto builder = tr_torrent_builder{ session };
    if (paused) {
        builder.set_paused(true);
    }
    tr_sessionLoadTorrents(session, &builder);

    forget_port_status(); // this session's port is untested
    source_changed();
    web_client_changed();
}

void Session::stop()
{
    if (shutting_down_) {
        return;
    }

    stopping();

    if (started_session_ != nullptr) {
        save_prefs();
    }

    stop_session();
}

void Session::stop_session()
{
    start_after_close_.reset();
    rpc_.stop();
    daemon_endpoint_.reset();
    last_reply_.reset();
    last_send_.reset();
    update_connection_status(); // `rpc_.stop()` cleared the network error
    set_embedded_session(nullptr);

    session_alive_ = std::make_shared<std::monostate const>();
    add_report_ = {};
    adds_in_flight_ = 0U;
    set_add_fetches_in_flight(0U); // nothing from before the stop will end one
    port_test_pending_.fill(false);
    auto const prev_updates = std::exchange(list_updates_, {});
    torrent_edits_ = {};
    session_edits_ = {};
    session_sets_in_flight_.clear();

    if (auto* const session = std::exchange(started_session_, nullptr); session != nullptr) {
        close_thread_ = std::thread{ [this, session] {
            tr_sessionClose(
                session,
                TrSessionCloseTimeoutSecs,
                [this, alive = std::weak_ptr{ alive_ }](tr_disk_activity const& activity) {
                    // A plain `activity` capture would be const, so moving the lambda would copy it, which can throw.
                    toolkit_.run_on_ui_thread([this, alive, activity = activity] {
                        if (alive.lock()) {
                            closing_progress(activity);
                        }
                    });
                });

            toolkit_.run_on_ui_thread([this, alive = std::weak_ptr{ alive_ }] {
                if (alive.lock()) {
                    wait_for_close();
                }
            });
        } };
    }

    set_session_type({});
    forget_recent_paths();
    clear_caches();
    for (auto const kind : ListKinds) {
        if (prev_updates[static_cast<size_t>(kind)].pending) {
            list_update_changed(kind);
        }
    }
    stats_ = {};
    cumulative_stats_ = {};
    stats_updated();
    stopped();
    web_client_changed();
}

void Session::clear_caches()
{
    torrents_.clear();
    clear_session_info();
    forget_port_status();
}

void Session::forget_recent_paths()
{
    recent_relocate_paths_.clear();
    if (!std::empty(recent_download_paths_)) {
        recent_download_paths_.clear();
        recent_download_paths_changed();
    }
}

void Session::restart()
{
    // `stop()` fires `stopped` even with nothing to stop, and `start()` replaces a pending start
    if (is_started()) {
        stop();
    }

    start();
}

Session::SourceChange Session::change_source(SessionSource const& source)
{
    if (source.problem()) {
        return SourceChange::Invalid;
    }

    auto const unchanged = is_started() && source.starts_same_session_as(SessionSource::from_prefs(prefs_));

    // Asked before the stop, so that a refusal leaves the running session alone. While this
    // Session's own embedded session closes, it holds the dir, and the start waits for the close.
    if (!unchanged && !source.remote && !is_closing() && tr_configDirIsContended(config_dir_)) {
        settings_are_elsewhere_ = true;
        return SourceChange::ConfigDirBusy;
    }

    source.save(prefs_);

    if (!unchanged) {
        restart();
    }

    return is_config_dir_contended() ? SourceChange::ConfigDirTaken : SourceChange::Applied;
}

void Session::publish(
    std::unique_ptr<tr::interop::StartupCoordinator> coordinator,
    std::function<void(std::string_view)> present_window,
    AddOptions handed_options,
    std::function<void()> on_handed_add)
{
    TR_ASSERT(coordinator != nullptr && present_window && startup_coordinator_ == nullptr);

    startup_coordinator_ = std::move(coordinator);
    if (shutting_down_) {
        startup_coordinator_->withdraw();
        return;
    }

    local_instance_ = std::make_unique<LocalInstance>(
        *this,
        std::move(present_window),
        std::move(handed_options),
        std::move(on_handed_add));
    startup_coordinator_->publish(*local_instance_);
}

void Session::shut_down(std::function<void()> const& leave_screen)
{
    if (std::exchange(shutting_down_, true)) {
        return;
    }

    exit_if_shutdown_hangs();

    if (startup_coordinator_) {
        startup_coordinator_->withdraw();
    }

    watch_dir_.reset(); // no new adds once the user has quit

    if (leave_screen) {
        leave_screen();
    }

    // while prefs still reach the session
    stopping();

    prefs_connection_.disconnect();
    reconnected_connection_.disconnect();
    save_prefs();
    stop_session();
    torrents_connection_.disconnect();

    // An embedded session's close finishes in `wait_for_close()`.
    if (!is_closing()) {
        toolkit_.run_on_ui_thread([this, alive = std::weak_ptr{ alive_ }] {
            if (alive.lock()) {
                finish_shut_down();
            }
        });
    }
}

void Session::finish_shut_down()
{
    if (!std::exchange(shut_down_finished_, true)) {
        shut_down_finished();
    }
}

void Session::exit_if_shutdown_hangs()
{
    exit_process_after();
}

void Session::wait_for_close()
{
    if (!is_closing()) {
        return;
    }

    close_thread_.join();

    if (shutting_down_) {
        finish_shut_down();
    } else if (auto const pending = std::exchange(start_after_close_, {})) {
        start_embedded(*pending);
    }
}

bool Session::can_open_web_client() const
{
    return is_embedded() ? prefs_.get<bool>(TR_KEY_rpc_enabled) : !std::empty(remote_url());
}

std::string Session::web_client_url() const
{
    if (is_embedded()) {
        return fmt::format("http://localhost:{:d}", prefs_.get<int>(TR_KEY_rpc_port));
    }

    auto const source = remote_source(prefs_);
    auto userinfo = std::string{};
    if (sends_credentials(source)) {
        tr_urlPercentEncode(userinfo, source.username);
        userinfo += ':';
        tr_urlPercentEncode(userinfo, source.password);
        userinfo += '@';
    }

    return remote_url_for(source, TrHttpServerWebRelativePath, userinfo);
}

void Session::update_connection_status()
{
    auto const now = ConnectionStatus::Clock::now();
    auto const [status, next_change] = detail::make_connection_status(has_network_error(), last_reply_, last_send_, now);
    auto const changed = status != reported_status_ || network_error() != reported_error_;
    reported_status_ = status;
    reported_error_ = network_error();

    // a running timer ignores `start()`
    connection_status_timer_->stop();
    if (next_change) {
        connection_status_timer_->start_single_shot(std::chrono::ceil<std::chrono::milliseconds>(*next_change - now));
    }

    if (changed) {
        connection_status_changed();
    }
}

detail::ConnectionStatusAt detail::make_connection_status(
    bool const network_error,
    std::optional<Session::ConnectionStatus::Clock::time_point> const last_reply,
    std::optional<Session::ConnectionStatus::Clock::time_point> const last_send,
    Session::ConnectionStatus::Clock::time_point const now) noexcept
{
    using Activity = Session::ConnectionStatus::Activity;
    using Health = Session::ConnectionStatus::Health;
    using TimePoint = Session::ConnectionStatus::Clock::time_point;

    auto ret = ConnectionStatusAt{};
    auto& status = ret.status;

    // each part of the answer holds until a time it names here, if any
    auto const until = [&ret](TimePoint const when) {
        if (!ret.next_change || when < *ret.next_change) {
            ret.next_change = when;
        }
    };

    // until the next reply
    if (network_error) {
        status.activity = Activity::Error;
        status.health = Health::Error;
        return ret;
    }

    auto const sending = last_send && now < *last_send + ActivityPeriod;
    if (sending) {
        until(*last_send + ActivityPeriod);
    }

    auto const receiving = last_reply && now < *last_reply + ActivityPeriod;
    if (receiving) {
        until(*last_reply + ActivityPeriod);
    }

    if (sending && receiving) {
        status.activity = Activity::SendingAndReceiving;
    } else if (sending) {
        status.activity = Activity::Sending;
    } else if (receiving) {
        status.activity = Activity::Receiving;
    } else {
        status.activity = Activity::Idle;
    }

    if (!last_reply) {
        status.health = Health::NoReplyYet;
    } else if (auto const reply_age = now - *last_reply; reply_age < RespondingPeriod) {
        status.health = Health::Responding;
        until(*last_reply + RespondingPeriod);
    } else if (reply_age < NotRespondingAfter) {
        status.health = Health::LastResponded;
        status.since_last_reply = std::chrono::floor<std::chrono::seconds>(reply_age);
        until(*last_reply + status.since_last_reply + 1s); // the next whole second, or `NotRespondingAfter`
    } else {
        status.health = Health::NotResponding;
    }

    return ret;
}

void Session::send(tr_quark const method, tr_variant::Map params, RpcClient::ResponseFunc on_done)
{
    send(method, std::move(params), std::move(on_done), alive_);
}

void Session::send_for_session(tr_quark const method, tr_variant::Map params, RpcClient::ResponseFunc on_done)
{
    send(method, std::move(params), std::move(on_done), session_alive_);
}

void Session::send(
    tr_quark const method,
    tr_variant::Map params,
    RpcClient::ResponseFunc on_done,
    std::weak_ptr<void const> alive)
{
    auto wrapped = on_done ?
        RpcClient::ResponseFunc{ [this, alive = std::move(alive), on_done = std::move(on_done)](RpcResponse response) {
            if (!alive.expired() && !shutting_down_) {
                on_done(std::move(response));
            }
        } } :
        RpcClient::ResponseFunc{};
    rpc_.exec(method, std::move(params), std::move(wrapped));
}

// Only `All` lets the reply remove by absence.
struct Session::TorrentScope {
    enum class Kind : uint8_t {
        All,
        RecentlyActive,
        Listed,
    };

    Kind kind = Kind::All;
    Ids ids; // `Listed` only; never empty

    [[nodiscard]] static TorrentScope all() noexcept
    {
        return {};
    }

    [[nodiscard]] static TorrentScope recently_active() noexcept
    {
        return { .kind = Kind::RecentlyActive, .ids = {} };
    }

    // `ids` may be in selection order, with repeats; nullopt when none are left
    [[nodiscard]] static std::optional<TorrentScope> of(Ids ids) noexcept
    {
        TorrentList::normalize(ids);
        if (std::empty(ids)) {
            return {};
        }

        return TorrentScope{ .kind = Kind::Listed, .ids = std::move(ids) };
    }

    [[nodiscard]] constexpr TorrentList::Coverage coverage() const noexcept
    {
        return kind == Kind::All ? TorrentList::Coverage::Complete : TorrentList::Coverage::Partial;
    }

    // sets `ids`: omitted for `All`, "recently_active", or the list
    void add_to(tr_variant::Map& params) const
    {
        if (kind == Kind::RecentlyActive) {
            params.insert_or_assign(TR_KEY_ids, tr_variant::unmanaged_string(TR_KEY_recently_active));
        } else if (kind == Kind::Listed) {
            params.insert_or_assign(TR_KEY_ids, tr::serializer::to_variant(ids));
        }
    }
};

void Session::fetch_torrents(TorrentKeySet const keys, TorrentScope const& scope, RpcClient::ResponseFunc on_done)
{
    auto const coverage = scope.coverage();
    auto const generation = torrents_.generation();
    auto const seq = ++next_fetch_seq_;

    auto params = tr_variant::Map{ 3U };
    params.try_emplace(TR_KEY_format, tr_variant::unmanaged_string("table"sv));
    params.try_emplace(TR_KEY_fields, make_fields(torrent_keys(keys)));
    scope.add_to(params);
    send_for_session(
        TR_KEY_torrent_get,
        std::move(params),
        [this, coverage, generation, seq, on_done = std::move(on_done)](RpcResponse response) {
            // a reply to a fetch sent before the list was cleared or reconnected may be stale or renumbered
            if (generation == torrents_.generation() && seq >= min_fetch_seq_) {
                // The reply, not `reconnected`, shows a renumbering: a network error can end with
                // the daemon still running, and a daemon can restart between two polls without one.
                if (auto const* const args = response.result_map();
                    args != nullptr && !torrents_.update(*args, coverage, std::time(nullptr), seq)) {
                    clear_caches();
                    renumbered();
                }
            }

            if (on_done) {
                on_done(std::move(response));
            }
        });
}

void Session::refresh_all_torrents(TorrentKeySet const keys)
{
    fetch_torrents(keys, TorrentScope::all());
}

void Session::refresh_active_torrents()
{
    fetch_torrents(TorrentKeySet::MainStats, TorrentScope::recently_active());
}

void Session::refresh_torrents(Ids ids, TorrentKeySet const keys)
{
    if (auto const scope = TorrentScope::of(std::move(ids))) {
        fetch_torrents(keys, *scope);
    }
}

// A slot of `changed` must not call `update()`. This one only sends a request,
// whose reply RpcClient delivers on a later UI-thread turn.
void Session::on_torrents_changed(TorrentList::Changes const& changes)
{
    auto ids = Ids{};
    std::ranges::set_union(changes.need_info, changes.edited, std::back_inserter(ids));
    if (auto const scope = TorrentScope::of(std::move(ids))) {
        fetch_torrents(TorrentKeySet::MainAll, *scope);
    }
}

void Session::send_torrent_verb_to(tr_quark const method, TorrentScope scope)
{
    auto params = tr_variant::Map{ 1U };
    scope.add_to(params);

    send(
        method,
        std::move(params),
        [this, generation = torrents_.generation(), scope = std::move(scope)](RpcResponse const& response) {
            if (generation == torrents_.generation() && response.success()) {
                fetch_torrents(TorrentKeySet::MainStats, scope);
            }
        });
}

void Session::send_torrent_verb(tr_quark const method, Ids ids)
{
    if (auto scope = TorrentScope::of(std::move(ids))) {
        send_torrent_verb_to(method, std::move(*scope));
    }
}

void Session::send_torrent_verb_to_all(tr_quark const method)
{
    send_torrent_verb_to(method, TorrentScope::all());
}

void Session::remove_torrents(std::vector<tr_sha1_digest_t> hashes, bool const delete_local_data)
{
    std::erase(hashes, tr_sha1_digest_t{});
    std::ranges::sort(hashes);
    auto const [dupes_begin, dupes_end] = std::ranges::unique(hashes);
    hashes.erase(dupes_begin, dupes_end);
    if (std::empty(hashes)) {
        return;
    }

    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_ids, tr::serializer::to_variant(hashes));
    params.try_emplace(TR_KEY_delete_local_data, delete_local_data);
    // the ids they have as the request goes, so a torrent added again under a new id meanwhile stays
    send_for_session(
        TR_KEY_torrent_remove,
        std::move(params),
        [this, generation = torrents_.generation(), ids = torrents_.ids_of(std::move(hashes))](RpcResponse const& response) {
            if (generation == torrents_.generation() && response.success()) {
                torrents_.remove(ids); // the rows go now rather than on the next poll
            }
        });
}

void Session::set_torrent_location(Ids ids, std::string location, bool const move)
{
    auto const scope = TorrentScope::of(std::move(ids));
    if (!scope) {
        return;
    }

    last_location_move_ = move;

    auto params = tr_variant::Map{ 3U };
    scope->add_to(params);
    params.try_emplace(TR_KEY_location, location);
    params.try_emplace(TR_KEY_move, move);
    send_for_session(
        TR_KEY_torrent_set_location,
        std::move(params),
        [this, location = std::move(location)](RpcResponse const& response) {
            if (response.error) {
                torrent_location_failed(LocationError{ .location = location, .error = *response.error });
            }
        });
}

Session::LocationChoices Session::location_choices(std::span<tr_torrent_id_t const> const ids) const
{
    auto choices = LocationChoices{
        .recent_paths = recent_relocate_paths_,
        .location = {},
        .move = last_location_move_,
    };

    if (auto const shared = uniform_value(torrents_.find(ids), &Torrent::download_dir); shared && !std::empty(*shared)) {
        choices.location = shared->sv();
    } else if (!std::empty(choices.recent_paths)) {
        choices.location = choices.recent_paths.front();
    } else {
        choices.location = prefs_.get<std::string>(TR_KEY_download_dir);
    }

    return choices;
}

void Session::rename_torrent_path(Ids ids, std::string old_path, std::string new_name)
{
    // the session would accept it, and mark the torrent edited for nothing
    if (auto const slash = old_path.rfind('/'); std::string_view{ old_path }.substr(slash + 1U) == new_name) {
        return;
    }

    auto scope = TorrentScope::of(std::move(ids));
    if (!scope) {
        return;
    }

    auto params = tr_variant::Map{ 3U };
    scope->add_to(params);
    params.try_emplace(TR_KEY_path, old_path);
    params.try_emplace(TR_KEY_name, new_name);
    auto failure = RenameError{
        .old_path = std::move(old_path),
        .new_name = std::move(new_name),
        .error = {},
    };

    send_for_session(
        TR_KEY_torrent_rename_path,
        std::move(params),
        [this, generation = torrents_.generation(), scope = std::move(*scope), failure = std::move(failure)](
            RpcResponse const& response) mutable {
            if (response.error) {
                failure.error = *response.error;
                torrent_rename_failed(failure);
                return;
            }

            if (generation == torrents_.generation()) {
                fetch_torrents(TorrentKeySet::Rename, scope);
            }
        });
}

namespace
{

template<typename Entry>
void sort_and_dedupe(std::vector<Entry>& entries)
{
    // No toolkit's collation is at hand here, so only ASCII case is ignored.
    // The whole entry breaks ties, so that equal ones meet.
    std::ranges::sort(entries, {}, [](Entry const& entry) {
        return std::pair<std::string, Entry const&>{ tr_strlower(entry.name), entry };
    });

    auto const repeats = std::ranges::unique(entries);
    entries.erase(std::begin(repeats), std::end(repeats));
}

} // namespace

bool Session::request_add(AddData add, AddPrompt const prompt, AddOptions options)
{
    if (shutting_down_ || (add.type == AddData::Type::None && prompt != AddPrompt::Always)) {
        return false;
    }

    add.trash_source = prefs_.get<bool>(TR_KEY_trash_original_torrent_files);

    if (prompt == AddPrompt::Never || (prompt == AddPrompt::FromPrefs && !prefs_.get<bool>(TR_KEY_show_options_window))) {
        add_torrent(std::move(add), std::move(options));
        return true;
    }

    // the prompt shows both, so it needs the defaults that `add_torrent()` and the session would apply
    if (std::empty(options.download_dir)) {
        options.download_dir = prefs_.get<std::string>(TR_KEY_download_dir);
    }
    if (!options.paused) {
        options.paused = !prefs_.get<bool>(TR_KEY_start_added_torrents);
    }

    resolve_add(std::move(add), alive_, [this, options = std::move(options)](std::optional<AddData> const& resolved) {
        if (resolved) {
            torrent_add_prompt(*resolved, options);
        }
    });
    return true;
}

bool Session::request_add_key(std::string_view const key, AddPrompt const prompt, AddOptions options)
{
    auto add = AddData{ key };
    if (add.type == AddData::Type::None) {
        report_unrecognized_add(key);
        return false;
    }

    return request_add(std::move(add), prompt, std::move(options));
}

void Session::resolve_add(
    AddData add,
    std::weak_ptr<void const> wanted,
    std::function<void(std::optional<AddData>)> on_resolved)
{
    if (shutting_down_) {
        return;
    }

    if (add.type != AddData::Type::Url) {
        on_resolved(drop_unless_promptable(std::move(add)));
        schedule_add_report();
        return;
    }

    // The user is waiting, with nothing on screen yet. If time runs out, the session gets to try.
    static auto constexpr Timeout = std::chrono::seconds{ 30 };

    auto url = add.source;

    set_add_fetches_in_flight(add_fetches_in_flight_ + 1U);
    rpc_.fetch(
        std::move(url),
        Timeout,
        [this,
         alive = std::weak_ptr{ session_alive_ },
         wanted = std::move(wanted),
         add = std::move(add),
         on_resolved = std::move(on_resolved)](tr_web::FetchResponse const& response) mutable {
            if (alive.expired()) {
                return;
            }

            set_add_fetches_in_flight(add_fetches_in_flight_ - 1U);

            if (!wanted.expired()) {
                if (response.status == 200 && tr_torrent_metainfo{}.parse_benc(response.body)) {
                    add.type = AddData::Type::Metainfo;
                    add.metainfo = response.body;
                }

                on_resolved(drop_unless_promptable(std::move(add)));
            }

            schedule_add_report();
        });
}

void Session::report_unrecognized_add(std::string_view const text)
{
    if (shutting_down_) {
        return;
    }

    // `AddData` takes a magnet link only with a BitTorrent hash
    auto const url = tr_urlParse(text);
    auto const is_magnet = url && url->scheme == "magnet"sv;
    auto const kind = is_magnet ? RequestError::Kind::NotBitTorrent : RequestError::Kind::NotATorrent;
    add_report_.failed.emplace_back(std::string{ text }, RequestError{ .kind = kind });
    schedule_add_report();
}

std::optional<AddData> Session::drop_unless_promptable(AddData add)
{
    auto const tm = add.parsed();

    if (!tm) {
        // Reported here, not by sending it: resolving must not add anything, and the file may be huge.
        if (add.type == AddData::Type::File) {
            add_report_.failed.emplace_back(add.readable_name(), RequestError{ .kind = RequestError::Kind::NotATorrent });
            return {};
        }

        return add;
    }

    if (auto const* const tor = torrents_.find(tm->info_hash()); tor != nullptr) {
        drop_duplicate(add, tor->hash_string().sv());
        return {};
    }

    return add;
}

void Session::add_torrent(AddData add, AddOptions options)
{
    if (shutting_down_) {
        return;
    }

    auto args = tr_variant::Map{ 8U };

    switch (add.type) {
    case AddData::Type::Magnet:
    case AddData::Type::Url:
        args.insert_or_assign(TR_KEY_filename, add.source);
        break;

    case AddData::Type::File:
    case AddData::Type::Metainfo:
        args.insert_or_assign(TR_KEY_metainfo, tr_base64_encode(add.metainfo));
        break;

    case AddData::Type::None:
        // the session's error tells the user this can't be added
        break;
    }

    if (options.paused) {
        args.try_emplace(TR_KEY_paused, *options.paused);
    }

    if (!std::empty(options.download_dir)) {
        args.try_emplace(TR_KEY_download_dir, std::move(options.download_dir));
    }

    if (options.bandwidth_priority) {
        args.try_emplace(TR_KEY_bandwidth_priority, tr::serializer::to_variant(*options.bandwidth_priority));
    }

    auto const add_file_indices = [&args](tr_quark const key, std::vector<int> const& indices) {
        if (!std::empty(indices)) {
            args.try_emplace(key, tr::serializer::to_variant(indices));
        }
    };
    add_file_indices(TR_KEY_files_unwanted, options.files_unwanted);
    add_file_indices(TR_KEY_priority_low, options.priority_low);
    add_file_indices(TR_KEY_priority_high, options.priority_high);

    // the session fetches a URL before it replies
    if (add.type == AddData::Type::Url) {
        set_add_fetches_in_flight(add_fetches_in_flight_ + 1U);
    }

    ++adds_in_flight_;
    send_for_session(TR_KEY_torrent_add, std::move(args), [this, add = std::move(add)](RpcResponse const& response) {
        --adds_in_flight_;
        if (add.type == AddData::Type::Url) {
            set_add_fetches_in_flight(add_fetches_in_flight_ - 1U);
        }

        on_torrent_add_reply(add, response);
        schedule_add_report();
    });
}

void Session::add_created_torrent(std::string_view const torrent_file, std::string_view const top)
{
    auto const dir = tr_sys_path_dirname(top);
    auto options = AddOptions{};
    if (tr_sys_path_is_relative(top) || tr_sys_path_is_relative(dir)) {
        options.download_dir = tr_sys_path_resolve(dir);
    }

    if (std::empty(options.download_dir)) {
        options.download_dir = dir;
    }

    add_torrent(AddData{ torrent_file }, std::move(options));
}

void Session::on_torrent_add_reply(AddData const& add, RpcResponse const& response)
{
    if (response.error) {
        add_report_.failed.emplace_back(add.readable_name(), *response.error);
        return;
    }

    auto const* const result = response.result_map();
    if (result == nullptr) {
        return;
    }

    if (auto const* const added = result->find_if<tr_variant::Map>(TR_KEY_torrent_added)) {
        dispose_source_file(add);

        if (auto const id = added->value_if<int64_t>(TR_KEY_id)) {
            refresh_torrents({ static_cast<tr_torrent_id_t>(*id) }, TorrentKeySet::MainAll);
        }
    } else if (auto const* const duplicate = result->find_if<tr_variant::Map>(TR_KEY_torrent_duplicate)) {
        drop_duplicate(add, duplicate->value_if<std::string_view>(TR_KEY_hash_string).value_or(std::string_view{}));
    }
}

void Session::drop_duplicate(AddData const& add, std::string_view const hash_string)
{
    dispose_source_file(add);

    if (!add.from_watch_dir) {
        add_report_.duplicates.emplace_back(add.readable_short_name(), std::string{ hash_string });
    }
}

void Session::set_add_fetches_in_flight(size_t const n)
{
    auto const was_pending = add_fetch_pending();
    add_fetches_in_flight_ = n;

    if (was_pending != add_fetch_pending()) {
        add_fetch_changed();
    }
}

void Session::schedule_add_report()
{
    if (adds_pending() || add_report_.empty()) {
        return;
    }

    toolkit_.run_on_ui_thread([this, alive = std::weak_ptr{ session_alive_ }] {
        // Nothing to report if an add started since then, which ends the batch later,
        // or if another of these already fired the report.
        if (!alive.expired() && !adds_pending() && !add_report_.empty()) {
            auto report = std::exchange(add_report_, {});
            sort_and_dedupe(report.failed);
            sort_and_dedupe(report.duplicates);
            torrent_add_report(report);
        }
    });
}

void Session::dispose_source_file(AddData const& add) const
{
    if (add.type != AddData::Type::File || (!add.trash_source && !add.from_watch_dir) || !tr_sys_path_exists(add.source)) {
        return;
    }

    // The session keeps its own copy of each torrent in a directory directly under its config dir.
    // A watch dir's file is never that copy, even if the watch dir is there too.
    if (!add.from_watch_dir && tr_sys_path_is_same(tr_sys_path_dirname(tr_sys_path_dirname(add.source)), config_dir_)) {
        return;
    }

    if (add.trash_source) {
        std::ignore = trash_or_remove(add.source, nullptr);
    } else if (add.from_watch_dir) {
        tr_sys_path_rename(add.source, fmt::format("{:s}.added", add.source));
    }
}

Session::Tag Session::set_torrents(Ids ids, tr_variant::Map params)
{
    auto scope = TorrentScope::of(std::move(ids));
    if (!scope) {
        return {};
    }

    scope->add_to(params);
    if (shutting_down_) {
        send(TR_KEY_torrent_set, std::move(params)); // no reply comes, so nothing to tag or re-fetch
        return {};
    }

    auto const tag = next_tag_++;
    auto const is_tracker_edit = params.contains(TR_KEY_tracker_list);
    if (!is_tracker_edit) {
        torrent_edits_.on_sent();
    }

    // `torrent_set_done` fires after the re-fetch is applied, so a listener reads the new values
    send_for_session(
        TR_KEY_torrent_set,
        std::move(params),
        [this, tag, is_tracker_edit, generation = torrents_.generation(), scope = std::move(*scope)](
            RpcResponse const& response) {
            auto const refusal = is_tracker_edit ? std::nullopt : torrent_edits_.on_reply(response);

            if (!response.success()) {
                torrent_set_done(tag, SetResult{ .error = response.error });
            } else if (generation != torrents_.generation()) {
                torrent_set_done(tag, SetResult{});
            } else {
                fetch_torrents(TorrentKeySet::DetailStats, scope, [this, tag](RpcResponse const& /*fetched*/) {
                    torrent_set_done(tag, SetResult{});
                });
            }

            if (refusal) {
                torrent_edit_failed(*refusal);
            }
        });

    return tag;
}

namespace
{
void load_stats(tr_variant::Map const& map, tr_session_stats& stats)
{
    static constexpr auto Fields = std::tuple{
        tr::serializer::Field<&tr_session_stats::downloadedBytes>{ TR_KEY_downloaded_bytes },
        tr::serializer::Field<&tr_session_stats::filesAdded>{ TR_KEY_files_added },
        tr::serializer::Field<&tr_session_stats::secondsActive>{ TR_KEY_seconds_active },
        tr::serializer::Field<&tr_session_stats::sessionCount>{ TR_KEY_session_count },
        tr::serializer::Field<&tr_session_stats::uploadedBytes>{ TR_KEY_uploaded_bytes },
    };
    tr::serializer::load(map, stats, Fields);

    stats.ratio = tr::Values::Ratio{ stats.uploadedBytes, stats.downloadedBytes };
}
} // namespace

void Session::refresh_session_stats()
{
    send(TR_KEY_session_stats, {}, [this](RpcResponse const& response) {
        if (auto const* const args = response.result_map()) {
            import_session_stats(*args);
        }
    });
}

void Session::reset_session_stats()
{
    send_for_session(TR_KEY_session_stats_reset, {}, [this](RpcResponse const& response) {
        if (response.error) {
            session_stats_reset_failed(*response.error);
            return;
        }

        refresh_session_stats();
    });
}

void Session::import_session_stats(tr_variant::Map const& args)
{
    if (auto const* const current = args.find_if<tr_variant::Map>(TR_KEY_current_stats)) {
        load_stats(*current, stats_);
    }

    if (auto const* const cumulative = args.find_if<tr_variant::Map>(TR_KEY_cumulative_stats)) {
        load_stats(*cumulative, cumulative_stats_);
    }

    if (auto const busy = args.value_if<bool>(TR_KEY_busy)) {
        set_busy(*busy);
    }

    stats_updated();
}

void Session::refresh_session_info()
{
    send(TR_KEY_session_get, {}, [this](RpcResponse const& response) {
        if (auto const* const args = response.result_map()) {
            import_session_info(*args);
        }
    });
}

void Session::import_session_info(tr_variant::Map const& args)
{
    import_session_settings(args);

    if (auto const version = args.value_if<std::string_view>(TR_KEY_version)) {
        session_version_ = *version;
    }

    // an embedded session is Embedded whatever its id says: `set_embedded_session()` set that
    if (embedded_session_ == nullptr) {
        set_session_type(args.value_if<std::string_view>(TR_KEY_session_id).transform([this](std::string_view const id) {
            return probe_session_type(id);
        }));
    }
}

Session::Type Session::probe_session_type(std::string_view const id)
{
    if (!probed_id_ || probed_id_->id != id) {
        probed_id_ = ProbedId{ .id = std::string{ id }, .type = tr_session_id::is_local(id) ? Type::Local : Type::Remote };
    }

    return probed_id_->type;
}

void Session::update_list(ListKind const kind)
{
    if (list_update_pending(kind) || shutting_down_) {
        return;
    }

    auto const alive = std::weak_ptr{ session_alive_ };
    set_list_update_pending(kind, true);
    if (alive.expired() || shutting_down_) {
        return;
    }

    // Wait for any in-flight URL change to reach the session first so a remote
    // daemon fetches the URL just saved rather than the previous one.
    if (pending_session_sets(list_keys(kind).url) > 0U) {
        list_updates_[static_cast<size_t>(kind)].waiting_for_url = true;
        return;
    }

    send_list_update(kind);
}

void Session::send_list_update(ListKind const kind)
{
    auto const keys = list_keys(kind);
    send_for_session(keys.update_method, {}, [this, kind, size_key = keys.size](RpcResponse const& response) {
        auto const alive = std::weak_ptr{ session_alive_ };
        set_list_update_pending(kind, false);
        if (alive.expired() || shutting_down_) {
            return;
        }

        auto const* const args = response.result_map();
        auto const count = args != nullptr ? args->value_if<int64_t>(size_key) : std::nullopt;
        if (!count || *count < 0) {
            list_update_failed(kind, response.error);
            return;
        }

        refresh_session_info();
        list_updated(kind, *count);
    });
}

void Session::set_list_update_pending(ListKind const kind, bool const pending)
{
    if (std::exchange(list_updates_[static_cast<size_t>(kind)].pending, pending) != pending) {
        list_update_changed(kind);
    }
}

void Session::test_port()
{
    static auto constexpr IpStr = std::array{ "ipv4"sv, "ipv6"sv };

    if (port_test_pending() || shutting_down_) {
        return;
    }

    port_status_.fill(PortStatus::Checking);
    port_test_pending_.fill(true);
    port_test_changed();

    for (auto const ip_protocol : { TR_AF_INET, TR_AF_INET6 }) {
        auto params = tr_variant::Map{ 1U };
        params.try_emplace(TR_KEY_ip_protocol, tr_variant::unmanaged_string(IpStr[ip_protocol]));
        send_for_session(TR_KEY_port_test, std::move(params), [this, ip_protocol](RpcResponse const& response) {
            on_port_tested(ip_protocol, response);
        });
    }
}

void Session::clear_session_info()
{
    session_version_.clear();
    probed_id_.reset();
    for (auto const kind : ListKinds) {
        if (auto& info = list_info_[static_cast<size_t>(kind)]; info != ListInfo{}) {
            info = {};
            list_info_changed(kind);
        }
    }
}

void Session::forget_port_status()
{
    port_status_.fill(PortStatus::Unknown);
    port_test_changed();
}

void Session::on_port_tested(tr_address_type const ip_protocol, RpcResponse const& response)
{
    port_test_pending_[ip_protocol] = false;
    port_tested_in_reply_[ip_protocol] = true;

    // Otherwise the peer port changed during the test, so its answer is about an old port.
    if (auto& status = port_status_[ip_protocol]; status == PortStatus::Checking) {
        auto const* const args = response.result_map();
        auto const is_open = args != nullptr ? args->value_if<bool>(TR_KEY_port_is_open) : std::nullopt;
        if (!is_open) {
            status = PortStatus::Error;
        } else {
            status = *is_open ? PortStatus::Open : PortStatus::Closed;
        }
    }

    port_test_changed();
}

std::optional<RequestError> Session::EditBurst::on_reply(RpcResponse const& response)
{
    if (!refusal_ && response.error && !response.error->is_network_error()) {
        refusal_ = response.error;
    }

    return --n_in_flight_ == 0U ? std::exchange(refusal_, {}) : std::nullopt;
}

size_t Session::pending_session_sets(tr_quark const key) const noexcept
{
    return static_cast<size_t>(std::ranges::count(session_sets_in_flight_, key));
}

void Session::sync_pref_to_session(tr_quark const key)
{
    auto const set = [this](auto const setter, auto const& value) {
        if (embedded_session_ != nullptr) {
            setter(embedded_session_, value);
        }
    };

    switch (key) {
    // for security, RPC can't change the RPC server's own settings, so apply them directly
    case TR_KEY_rpc_authentication_required:
        set(tr_sessionSetRPCPasswordEnabled, prefs_.get<bool>(key));
        break;

    case TR_KEY_rpc_enabled:
        set(tr_sessionSetRPCEnabled, prefs_.get<bool>(key));
        break;

    case TR_KEY_rpc_password:
        set(tr_sessionSetRPCPassword, prefs_.get<std::string>(key));
        break;

    case TR_KEY_rpc_port:
        set(tr_sessionSetRPCPort, static_cast<uint16_t>(prefs_.get<int>(key)));
        break;

    case TR_KEY_rpc_username:
        set(tr_sessionSetRPCUsername, prefs_.get<std::string>(key));
        break;

    case TR_KEY_rpc_whitelist:
        set(tr_sessionSetRPCWhitelist, prefs_.get<std::string>(key));
        break;

    case TR_KEY_rpc_whitelist_enabled:
        set(tr_sessionSetRPCWhitelistEnabled, prefs_.get<bool>(key));
        break;

    // this process's logger, not the session's: nothing to send
    case TR_KEY_message_level:
        tr_logSetLevel(prefs_.get<tr_log_level>(key));
        break;

    default:
        {
            if (!rpc_.is_started()) {
                return;
            }

            auto const list_kind = list_kind_for_url(key);
            auto seq = uint64_t{ 0U };
            if (list_kind) {
                auto& state = list_updates_[static_cast<size_t>(*list_kind)];
                seq = ++state.latest_url_seq;
                state.latest_url_error.reset();
            }

            auto params = tr_variant::Map{ 1U };
            params.insert_or_assign(key, prefs_.get<tr_variant>(key));
            session_sets_in_flight_.push_back(key);
            session_edits_.on_sent();
            send_for_session(TR_KEY_session_set, std::move(params), [this, key, list_kind, seq](RpcResponse const& response) {
                // one entry per request: another set of the same key may still be in flight
                if (auto const iter = std::ranges::find(session_sets_in_flight_, key);
                    iter != std::end(session_sets_in_flight_)) {
                    session_sets_in_flight_.erase(iter);
                }

                auto const alive = std::weak_ptr{ session_alive_ };
                if (auto const refusal = session_edits_.on_reply(response)) {
                    session_set_failed(*refusal);
                    if (alive.expired() || shutting_down_) {
                        return;
                    }
                }

                if (!list_kind) {
                    return;
                }

                auto& state = list_updates_[static_cast<size_t>(*list_kind)];
                if (seq == state.latest_url_seq) {
                    state.latest_url_error = response.error;
                }

                if (pending_session_sets(key) > 0U) {
                    return;
                }

                auto const error = std::exchange(state.latest_url_error, {});
                if (!std::exchange(state.waiting_for_url, false)) {
                    return;
                }

                if (error) {
                    set_list_update_pending(*list_kind, false);
                    if (!alive.expired() && !shutting_down_) {
                        list_update_failed(*list_kind, error);
                    }
                } else {
                    send_list_update(*list_kind);
                }
            });
        }
        break;
    }
}

void Session::import_session_settings(tr_variant::Map const& settings)
{
    // Setting one pref can commit an edit of another, which must still reach the session:
    // e.g. a text field commits its text when the new value disables it.
    auto const set_pref = [this](tr_quark const key, auto const& value) {
        importing_key_ = key;
        prefs_.set(key, value);
        importing_key_ = TR_KEY_NONE;
    };

    auto const* const embedded = embedded_session_;

    for (auto const& [key, value] : settings) {
        auto const quark = tr_quark_lookup(key.sv());
        if (!quark) {
            continue;
        }

        // read from the session below: tr_sessionGetSettings() carries the configured port,
        // and `session_get` the advertised one, which port forwarding can remap
        if (*quark == TR_KEY_peer_port && embedded != nullptr) {
            continue;
        }

        // a reply from before our own set carries the value that set replaced
        if (prefs_is_core(*quark) && pending_session_sets(*quark) == 0U) {
            set_pref(*quark, value);
        }
    }

    for (auto const kind : ListKinds) {
        auto const keys = list_keys(kind);
        auto& current = list_info_[static_cast<size_t>(kind)];
        auto next = current;
        if (auto const size = settings.value_if<int64_t>(keys.size)) {
            next.count = *size < 0 ? std::nullopt : size;
        }
        if (auto const date = settings.value_if<int64_t>(keys.date)) {
            next.updated_at = {};
            if (*date > 0) {
                next.updated = ListInfo::Updated::At;
                next.updated_at = std::chrono::sys_seconds{ std::chrono::seconds{ *date } };
            } else {
                next.updated = *date == 0 ? ListInfo::Updated::Never : ListInfo::Updated::Unknown;
            }
        }
        if (next != current) {
            current = next;
            list_info_changed(kind);
        }
    }

    import_recent_paths(settings);

    // the port the session listens on, which neither settings source above reports
    if (embedded != nullptr && pending_session_sets(TR_KEY_peer_port) == 0U) {
        set_pref(TR_KEY_peer_port, tr_sessionGetPeerPort(embedded));
    }
}

void Session::import_recent_paths(tr_variant::Map const& settings)
{
    // returns true iff `paths` changed
    auto const import_paths = [&settings](tr_quark const key, std::vector<std::string>& paths) {
        auto next = std::vector<std::string>{};
        if (auto const iter = settings.find(key); iter != std::end(settings)) {
            next = tr::serializer::to_value<std::vector<std::string>>(iter->second).value_or(std::vector<std::string>{});
        }

        if (next == paths) {
            return false;
        }
        paths = std::move(next);
        return true;
    };
    import_paths(TR_KEY_recent_relocate_paths, recent_relocate_paths_);
    if (import_paths(TR_KEY_recent_download_paths, recent_download_paths_)) {
        recent_download_paths_changed();
    }
}

void Session::fetch_magnet_link(tr_torrent_id_t const id, std::function<void(std::string_view)> on_link)
{
    auto params = tr_variant::Map{ 2U };
    params.try_emplace(TR_KEY_ids, tr::serializer::to_variant(Ids{ id }));
    params.try_emplace(TR_KEY_fields, make_fields({ TR_KEY_magnet_link }));

    send(TR_KEY_torrent_get, std::move(params), [on_link = std::move(on_link)](RpcResponse const& response) {
        auto const* const args = response.result_map();
        auto const* const torrents = args != nullptr ? args->find_if<tr_variant::Vector>(TR_KEY_torrents) : nullptr;
        auto const* const row = torrents != nullptr && !std::empty(*torrents) ? torrents->front().get_if<tr_variant::Map>() :
                                                                                nullptr;
        if (auto const link = row != nullptr ? row->value_if<std::string_view>(TR_KEY_magnet_link) : std::nullopt) {
            on_link(*link);
        }
    });
}

std::optional<tr::Settings> Session::embedded_settings() const
{
    if (embedded_session_ != nullptr) {
        return tr_sessionGetSettings(embedded_session_);
    }

    return {};
}

void Session::save_prefs() const
{
    if (!std::empty(config_dir_) && !settings_are_elsewhere_) {
        prefs_.save(config_dir_, embedded_settings());
    }
}

void Session::set_session_type(std::optional<Type> const type)
{
    auto const changed = session_type_ != type;
    session_type_ = type;

    // should_inhibit_sleep() ignores busyness while the session can't inhibit sleep, so drop it
    // before notifying: a later switch to a session that can starts from a clean slate
    if (!can_inhibit_sleep()) {
        busy_ = false;
    }

    if (changed) {
        update_sleep_inhibit();
        update_nap_inhibit();
        type_changed();
        web_client_changed();
    }
}

void Session::set_busy(bool const busy)
{
    if (busy_ != busy) {
        busy_ = busy;
        update_sleep_inhibit();
    }
}

bool Session::should_inhibit_sleep() const
{
    return can_inhibit_sleep() && busy_ && prefs_.get<bool>(TR_KEY_inhibit_desktop_hibernation);
}

void Session::update_sleep_inhibit()
{
    if (should_inhibit_sleep()) {
        sleep_inhibitor_.inhibit(TR_PROJ_APPNAME_TITLECASE, "Torrents are active");
    } else {
        sleep_inhibitor_.uninhibit();
    }
}

void Session::update_nap_inhibit()
{
    if (should_inhibit_nap()) {
        nap_inhibitor_.inhibit(TR_PROJ_APPNAME_TITLECASE, "Application is running");
    } else {
        nap_inhibitor_.uninhibit();
    }
}

} // namespace tr::app
