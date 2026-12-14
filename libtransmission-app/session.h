// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>
#include <chrono>
#include <compare>
#include <cstddef> // size_t
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator> // std::data(), std::size()
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant> // std::monostate
#include <vector>

#include <sigslot/signal.hpp>

#include <woke/woke.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/serializer.h"
#include "libtransmission/transmission.h"
#include "libtransmission/types.h" // tr_address_type, tr_session_stats
#include "libtransmission/variant.h"

#include "libtransmission-app/add-data.h"
#include "libtransmission-app/rpc-client.h"
#include "libtransmission-app/session-source.h"
#include "libtransmission-app/torrent-keys.h"
#include "libtransmission-app/torrent-list.h"

struct tr_error;
struct tr_session;

namespace tr::interop
{
class Instance;
class StartupCoordinator;
} // namespace tr::interop

namespace tr::app
{

class Prefs;
class SessionPoller;
class Toolkit;
class WatchDir;

// a `torrent_get` or `session_get` `fields` list: `keys` as unmanaged strings
[[nodiscard]] tr_variant::Vector make_fields(std::span<tr_quark const> keys);

[[nodiscard]] inline tr_variant::Vector make_fields(std::initializer_list<tr_quark> const keys)
{
    return make_fields(std::span{ std::data(keys), std::size(keys) });
}

// How long a client that has left the screen lets its shutdown run. Long enough for a slow
// close, and shorter than a waiting launch's patience, so that launch still gets to start.
inline constexpr auto ShutdownGracePeriod = std::chrono::seconds{ 60 };

// Ends the process after `delay`, whatever it's doing then. `tr_sessionClose()` limits its
// wait on trackers but not on a stuck disk, and a user with no window has no way to quit.
void exit_process_after(std::chrono::milliseconds delay = ShutdownGracePeriod);

class Session
{
public:
    // How the app reaches its `tr_session`:
    enum class Type : uint8_t {
        Embedded, // the session runs inside this process
        Local, // a separate daemon process on this machine
        Remote, // a daemon on another machine
    };

    // ascending unique torrent ids; a method that takes them sorts what it is given
    using Ids = TorrentList::Ids;

    // `start()` creates an embedded session in `config_dir`, which moves removed torrents'
    // files to `toolkit`'s trash. The Session polls the session it starts, and adds the
    // torrents that the `watch_dir` pref's directory gains. A subclass that creates its own
    // `tr_session`, e.g. a test's, reports it with `set_embedded_session()` instead of calling
    // `start()`, and closes it itself: `stop()` only forgets it.
    Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit);

    Session(Session&&) = delete;
    Session(Session const&) = delete;
    Session& operator=(Session&&) = delete;
    Session& operator=(Session const&) = delete;

    // Blocks until an embedded session has finished closing.
    virtual ~Session();

    // --- lifecycle

    // Connects to the session that prefs name: `remote_session_*`, or else an embedded one.
    // An embedded session loads its saved torrents paused when `paused`, and reads back the
    // settings its start changed, e.g. a random peer port, before anything can show them.
    // Fires `source_changed`, or `config_dir_contended` if the embedded session can't have
    // its config dir. An embedded session started during a close waits until that close has
    // finished, since the closing session holds that dir until then.
    // A started Session must `stop()` before it starts again.
    void start(bool paused = false);

    // The start a client makes at launch: as `start()`, unless this is the first run, with
    // no settings.json in `config_dir()`. Then it starts nothing and returns false, and the
    // client asks the user which session to use, e.g. with its connection dialog, whose
    // `change_source()` starts it.
    [[nodiscard]] bool launch(bool paused = false);

    // Disconnects from the session, forgets its info, stats and torrents, and fires `stopped`.
    // First fires `stopping`, while edits can still reach the session,
    // then saves settings.json when it ends an embedded session;
    // libtransmission never saves an embedded session's settings.
    // `tr_sessionClose()` can wait on trackers for seconds, so an embedded session
    // closes on another thread, and `closing_progress` reports on it until it finishes.
    // Cancels a start that is waiting on an earlier close. Does nothing after `shut_down()`.
    void stop();

    // Stops the session if one is started, then starts the one prefs name.
    void restart();

    // Applies a connection dialog's `source`: saves it to the `remote_session_*` prefs, then
    // restarts, unless this Session has started the session that `source` starts.
    // Returns false, and changes nothing, when `source.problem()`.
    [[nodiscard]] bool change_source(SessionSource const& source);

    // Takes the coordinator that launched this client, and makes this process reachable
    // through it to later launches, until `shut_down()` withdraws it. A later launch's
    // torrents are added with `handed_options`, then `on_handed_add` runs for each accepted one.
    // Its request to show the window, which this Session refuses once shutting down,
    // calls `present_window`.
    void publish(
        std::unique_ptr<tr::interop::StartupCoordinator> coordinator,
        std::function<void(std::string_view activation_token)> present_window,
        AddOptions handed_options = {},
        std::function<void()> on_handed_add = {});

    // The exit every client shares, for one that is quitting. On the first call only:
    // 1. `is_shutting_down()` from here on, and no request gets a reply, so nothing fails in
    //    front of a user who has quit, e.g. a blocklist update or dialog request that `stop()`
    //    answers with "session stopped".
    // 2. The process ends if it is still running after `ShutdownGracePeriod`,
    //    since a stuck close would otherwise leave a process the user can't see or quit.
    // 3. The coordinator from `publish()` withdraws, so a later launch waits for this process to exit.
    // 4. `leave_screen` runs: the client hides its windows, then `stopping` fires. The edits a dialog
    //    commits at either one reach the session and the save below.
    // 5. Saves settings.json unless `is_config_dir_contended()` — the settings there are the other
    //    process's — and stops the session.
    // 6. `shut_down_finished` fires once nothing is left to wait for: when an embedded session's
    //    close finishes, else on the UI loop's next turn. The client ends its process then.
    // The Session can't start again.
    void shut_down(std::function<void()> const& leave_screen = {});

    [[nodiscard]] constexpr bool is_started() const noexcept
    {
        return rpc_.is_started();
    }

    [[nodiscard]] constexpr bool is_shutting_down() const noexcept
    {
        return shutting_down_;
    }

    // Whether `shut_down_finished` has fired.
    [[nodiscard]] constexpr bool has_shut_down() const noexcept
    {
        return shut_down_finished_;
    }

    // Whether the last `start()` found the config dir held by another process.
    [[nodiscard]] constexpr bool is_config_dir_contended() const noexcept
    {
        return config_dir_contended_;
    }

    // Blocks until a close has finished, then fires `shut_down_finished` if this is a shut-down.
    // For a process that can't get back to its event loop, e.g. during an OS shutdown.
    void wait_for_close();

    sigslot::signal<> source_changed;
    sigslot::signal<> reconnected; // a remote reply ended a network error; caches are cleared
    // as `stop()` or `shut_down()` begins to end the session: the last moment to send it an edit
    sigslot::signal<> stopping;
    // The session has ended, e.g. for a switch to another (`change_source()`). The next one
    // numbers its torrents anew and may be on another machine, so a dialog that holds this
    // session's torrent ids or folders closes, as does a file chooser picking one of its paths.
    // Preferences stay open, and `PrefsForm` shows the next session's values as they arrive.
    // A daemon that restarts doesn't stop the session.
    sigslot::signal<> stopped;
    // what an embedded session's close is waiting for, about twice a second until it finishes
    sigslot::signal<tr_disk_activity const&> closing_progress;
    sigslot::signal<> config_dir_contended;
    sigslot::signal<> shut_down_finished;

    // Another RPC client sent the embedded session `session_close`. A client quits, as the
    // daemon does. Never fires for a daemon, which closes itself.
    sigslot::signal<> close_requested;

    // A daemon refused this Session's credentials, or asked for some. This Session has
    // stopped, so it doesn't keep asking; a client asks the user, e.g. with its connection
    // dialog, whose `change_source()` starts it again.
    sigslot::signal<> credentials_rejected;

    // where an embedded session keeps its settings and torrents
    [[nodiscard]] constexpr std::string const& config_dir() const noexcept
    {
        return config_dir_;
    }

    // the remote session's url without credentials, or empty when not connected to one
    [[nodiscard]] constexpr std::string const& remote_url() const noexcept
    {
        return rpc_.url();
    }

    // where a browser finds the session's web client, with any credentials the session needs
    [[nodiscard]] std::string web_client_url() const;

    // whether `web_client_url()` serves a web client: an embedded session's while its RPC server
    // is enabled, a remote session's once its url is known
    [[nodiscard]] bool can_open_web_client() const;

    // when `can_open_web_client()` may answer differently: as the session starts, stops or
    // learns its type, and as the `rpc_enabled` pref changes
    sigslot::signal<> web_client_changed;

    // --- the connection to a daemon, which a client shows while it has one:
    // e.g. in its window title, and with an indicator. It changes with `source_changed`
    // and `stopped`.

    struct DaemonEndpoint {
        std::string host; // as a URL writes it, so an IPv6 address is in brackets
        int port = 0;
    };

    // the daemon this Session is connected to; nullopt for an embedded session, or none
    [[nodiscard]] constexpr std::optional<DaemonEndpoint> const& daemon_endpoint() const noexcept
    {
        return daemon_endpoint_;
    }

    // What the indicator shows: an icon for `activity`, and a sentence for `health`.
    struct ConnectionStatus {
        using Clock = std::chrono::steady_clock;

        // the traffic of the last few seconds
        enum class Activity : uint8_t {
            Error, // the last reply was a network error
            Idle,
            Receiving,
            Sending,
            SendingAndReceiving,
        };

        enum class Health : uint8_t {
            Error, // the last reply was a network error, which `network_error()` describes
            NoReplyYet,
            Responding,
            LastResponded, // `since_last_reply` ago
            NotResponding,
        };

        Activity activity = Activity::Idle;
        Health health = Health::NoReplyYet;
        std::chrono::seconds since_last_reply = {};
    };

    // Counts a daemon's requests and replies since the last `stop()`.
    // A client refreshes its indicator about once a second.
    [[nodiscard]] ConnectionStatus connection_status() const noexcept;

    // after each remote reply, which may set or clear `network_error()`
    [[nodiscard]] constexpr sigslot::signal<>& network_response() noexcept
    {
        return rpc_.network_response;
    }

    // --- torrents

    // The session's torrents as last fetched. Views connect to its signals.
    // `stop()` and `reconnected` clear it: a daemon that restarted may have renumbered its torrents.
    [[nodiscard]] TorrentList& torrents() noexcept
    {
        return torrents_;
    }

    [[nodiscard]] TorrentList const& torrents() const noexcept
    {
        return torrents_;
    }

    // Fetches `keys` for every torrent into `torrents()`. A complete fetch, so the
    // torrents the reply omits leave the list. `MainStats` is the periodic poll;
    // `MainAll` rebuilds the list, e.g. after connecting.
    void refresh_all_torrents(TorrentKeySet keys);

    // Fetches `MainStats` for the torrents active in the last minute, plus the
    // session's `removed` list. The poll between full refreshes.
    void refresh_active_torrents();

    // Fetches `keys` for `ids`. Sends nothing when `ids` is empty.
    void refresh_torrents(Ids ids, TorrentKeySet keys);

    // --- verbs. Each sends its request, then re-fetches `MainStats` for the same
    // ids so `torrents()` shows the new state without waiting for a poll. A verb
    // given no ids sends nothing: "every torrent" is the explicit `_all` call.

    void start_torrents(Ids ids);
    void start_torrents_now(Ids ids);
    void stop_torrents(Ids ids);
    void start_all_torrents();
    void stop_all_torrents();
    // Leaves out a listed torrent unless it `Torrent::can_verify()`:
    // sessions before 4.0.1 stop such a torrent and verify it anyway.
    void verify_torrents(Ids ids);
    void reannounce_torrents(Ids ids);
    void queue_move_top(Ids ids);
    void queue_move_up(Ids ids);
    void queue_move_down(Ids ids);
    void queue_move_bottom(Ids ids);

    // Removes `ids` from the session, with their data when `delete_local_data`. On
    // success the rows leave `torrents()` at once, as if a poll had named them
    // `removed`; nothing is fetched. After a failure the next poll decides.
    void remove_torrents(Ids ids, bool delete_local_data);

    // Moves `ids` to `location`, moving their files when `move`. No re-fetch: the
    // session moves asynchronously, so a reply-time fetch would still carry the old
    // `download_dir`. The move marks the torrent edited, and `edited` fetches `MainAll`.
    // A request the session refuses or never answers fires `torrent_location_failed`,
    // unless `stop()` came first. A move that fails later sets the torrent's error instead.
    void set_torrent_location(Ids ids, std::string location, bool move);

    struct LocationError {
        std::string location;
        RequestError error;
    };

    sigslot::signal<LocationError const&> torrent_location_failed;

    // What a "set location" dialog for some torrents starts with.
    struct LocationChoices {
        // the session's recent locations, newest first, as last read from it;
        // none from a session that doesn't report them
        std::vector<std::string> recent_paths;

        // the torrents' shared `download_dir`, else the newest recent location,
        // else the session's `download_dir`
        std::string location;

        // as the last `set_torrent_location()` chose; true before the first
        bool move = true;
    };

    // The choices for `ids`. Torrents that have left the list don't count.
    [[nodiscard]] LocationChoices location_choices(std::span<tr_torrent_id_t const> ids) const;

    // Renames `old_path`, relative to the torrent root, to `new_name`, then
    // re-fetches `Rename`. On failure fires `torrent_rename_failed` instead,
    // unless `stop()` came first.
    // Sends nothing if `new_name` is already `old_path`'s last name.
    void rename_torrent_path(Ids ids, std::string old_path, std::string new_name);

    struct RenameError {
        std::string old_path;
        std::string new_name;
        RequestError error;

        // whether editing the name might help: a network error isn't the name's fault
        [[nodiscard]] constexpr bool may_fix_by_editing() const noexcept
        {
            return !error.is_network_error();
        }
    };

    sigslot::signal<RenameError const&> torrent_rename_failed;

    // --- adding torrents

    // The session's recent download folders, newest first, as last read from it;
    // none from a session that doesn't report them
    [[nodiscard]] constexpr std::vector<std::string> const& recent_download_paths() const noexcept
    {
        return recent_download_paths_;
    }

    // when `recent_download_paths()` changes
    sigslot::signal<> recent_download_paths_changed;

    // Whether to ask the user about a torrent before adding it.
    enum class AddPrompt : uint8_t {
        FromPrefs, // as `show_options_window` says
        Always,
        Never,
    };

    // Takes a request to add a torrent from anywhere in the client, and is the one place that
    // applies `show_options_window` and `trash_original_torrent_files`.
    //
    // With no prompt, calls `add_torrent()`. With one, calls `resolve_add()` and fires
    // `torrent_add_prompt` for the torrent it hands back, if any. The slot shows the toolkit's
    // dialog and calls `add_torrent()` if the user accepts.
    //
    // `options` go to `add_torrent()`, or to the prompt as the choices it starts with.
    //
    // Returns false if it ignored the request: shutting down, or a `Type::None` one
    // unless `AddPrompt::Always` asks the user to fill it in.
    bool request_add(AddData add, AddPrompt prompt = AddPrompt::FromPrefs, AddOptions options = {});

    // the request's options, with `download_dir` and `paused` filled in from the prefs if it left them unset
    sigslot::signal<AddData const&, AddOptions const&> torrent_add_prompt;

    // Readies a torrent for a prompt, and again whenever the prompt's user names another source:
    // - A URL is fetched here so the prompt can show its files. If that fails, it stays a URL for
    //   the session to fetch, which may be able to reach what this client can't.
    // - A torrent already in `torrents()` is dropped. Its source file is disposed of as
    //   `add_torrent()` would, and `torrent_add_report` reports it unless it came from the watch dir.
    // - A local file that isn't a torrent is dropped too: there is nothing to ask about it.
    //   `torrent_add_report` reports it as a failed add.
    // `on_resolved` gets the readied torrent, or nullopt if it was dropped. It runs inside this
    // call unless `add` is a URL, and never after `shut_down()`.
    // `wanted` belongs to whoever waits for the answer, e.g. the prompt. A fetch that lands after
    // it expires, after `stop()` or after this Session is destroyed does nothing with `add`: no
    // disposal, no report, no `on_resolved`. So the user can accept or cancel during a fetch.
    void resolve_add(AddData add, std::weak_ptr<void const> wanted, std::function<void(std::optional<AddData>)> on_resolved);

    // Reports `text`, which a prompt's user named as a source, as a failed add in the next
    // `torrent_add_report`: it names nothing `AddData` can add.
    void report_unrecognized_add(std::string_view text);

    // Whether an add is waiting on a URL fetch, e.g. for a busy cursor:
    // `resolve_add()`'s own, or the session's for a URL that `add_torrent()` sent it.
    [[nodiscard]] constexpr bool add_fetch_pending() const noexcept
    {
        return add_fetches_in_flight_ > 0U;
    }

    // when `add_fetch_pending()` changes
    sigslot::signal<> add_fetch_changed;

    // Sends `torrent_add` for `add`. Once the session has the torrent, or says it already has
    // one, disposes of `add`'s source file as `add` says, unless that file is the session's own
    // copy. A new torrent is fetched into `torrents()` at once.
    void add_torrent(AddData add, AddOptions options = {});

    // Adds a torrent this client just created from `top`, the file or folder it shares, to seed it.
    // No prompt, and `torrent_file` is kept whatever `trash_original_torrent_files` says.
    void add_created_torrent(std::string_view torrent_file, std::string_view top);

    // The adds of one batch that the user should hear about, ready to list:
    // each list is in name order, ignoring ASCII case, and holds no entry twice.
    struct AddReport {
        struct Failure {
            std::string name; // the add's `readable_name()`
            RequestError error;

            [[nodiscard]] auto operator<=>(Failure const&) const = default;
        };

        struct Duplicate {
            std::string name; // the add's `readable_short_name()`
            std::string hash_string; // the listed torrent's

            // the hash as a list shows it
            [[nodiscard]] constexpr std::string_view short_hash() const noexcept
            {
                return std::string_view{ hash_string }.substr(0U, 7U);
            }

            [[nodiscard]] auto operator<=>(Duplicate const&) const = default;
        };

        std::vector<Failure> failed;
        std::vector<Duplicate> duplicates; // never a watch dir's

        [[nodiscard]] bool empty() const noexcept
        {
            return std::empty(failed) && std::empty(duplicates);
        }
    };

    // Fires once no add is pending: no `torrent_add` awaits its reply and no `resolve_add()`
    // fetch is in flight. Never inside the call that ends the batch, so a burst of adds makes
    // one report. Nothing from before a `stop()` is reported, and an empty batch fires nothing.
    sigslot::signal<AddReport const&> torrent_add_report;

    // --- torrent_set

    // Identifies one `set_torrents()` call to `torrent_set_done`. A call that sent
    // nothing returns 0, which `torrent_set_done` never names: a set of pending tags
    // must not store it, or it waits forever.
    using Tag = uint64_t;

    // How the session answered a `set_torrents()` call's `torrent_set`.
    struct SetResult {
        std::optional<RequestError> error; // set when it failed

        [[nodiscard]] constexpr bool success() const noexcept
        {
            return !error;
        }
    };

    // Sends `torrent_set` with `params` for `ids` (this adds `ids` to `params`),
    // then re-fetches `DetailStats` for them, then fires `torrent_set_done` with the
    // returned tag and the `SetResult`. A dialog that keeps the pending tags can hold
    // its widgets steady until then: by the time the tag fires, `torrents()` holds
    // what the set changed, and a fetch that was in flight before the set can no
    // longer appear to undo it.
    // The tag fires on failure and network error too, without the re-fetch, and
    // never inside this call: `RpcClient::UiThreadFunc` queues every reply.
    // It never fires after `shut_down()`, which drops every reply.
    // Sends nothing when `ids` is empty.
    [[nodiscard]] Tag set_torrents(Ids ids, tr_variant::Map params);

    // one field; `val` goes through `tr::serializer::to_variant()`, so a toolkit
    // type works wherever its converter is visible
    template<typename Val>
    [[nodiscard]] Tag set_torrents(Ids ids, tr_quark const key, Val const& val)
    {
        auto params = tr_variant::Map{ 2U };
        params.insert_or_assign(key, tr::serializer::to_variant(val));
        return set_torrents(std::move(ids), std::move(params));
    }

    sigslot::signal<Tag, SetResult const&> torrent_set_done;

    // --- session stats

    // Asks the session for `session_stats`, then `import_session_stats()`.
    void refresh_session_stats();

    // Zeroes the session's statistics, this run's and every run's, then refreshes them.
    // A failure, e.g. from a session that predates `session_stats_reset`, fires
    // `session_stats_reset_failed` instead.
    void reset_session_stats();

    sigslot::signal<RequestError const&> session_stats_reset_failed;

    // Applies a `session_stats` reply's arguments: `stats()`, `cumulative_stats()` and
    // the `busy` flag behind `should_inhibit_sleep()`. Fires `stats_updated`.
    void import_session_stats(tr_variant::Map const& args);

    // this run of the session, as of the last import; `stop()` clears it
    [[nodiscard]] constexpr tr_session_stats const& stats() const noexcept
    {
        return stats_;
    }

    // every run of the session, as of the last import; `stop()` clears it
    [[nodiscard]] constexpr tr_session_stats const& cumulative_stats() const noexcept
    {
        return cumulative_stats_;
    }

    sigslot::signal<> stats_updated;

    // --- session info

    // Asks the session for every `session_get` field, then `import_session_info()`.
    void refresh_session_info();

    // Applies a full `session_get` reply: `import_session_settings()`, the session's
    // `version`, and its type from `session_id` (Embedded while an embedded session is
    // set, else Local or Remote by `tr_session_id::is_local()`, else unknown).
    // Fires `session_updated`.
    void import_session_info(tr_variant::Map const& args);

    // the session's version string, empty until a `session_get` reports it
    [[nodiscard]] constexpr std::string const& session_version() const noexcept
    {
        return session_version_;
    }

    // after `import_session_info()`
    sigslot::signal<> session_updated;

    // --- blocklist

    // Asks the session to download its blocklist. One of the two signals below answers
    // each call. A success also refreshes the session info, for the new size and date.
    // Sends nothing while an update is pending.
    void update_blocklist();

    // Whether an update awaits its reply. A UI holds its Update control on this.
    [[nodiscard]] constexpr bool blocklist_update_pending() const noexcept
    {
        return blocklist_update_pending_;
    }

    // when `blocklist_update_pending()` changes, before the signal that answers the update
    sigslot::signal<> blocklist_update_changed;

    sigslot::signal<int64_t /*rule_count*/> blocklist_updated;
    sigslot::signal<std::optional<RequestError> const& /*why, unless the reply just lacked the count*/> blocklist_update_failed;

    // --- port test

    enum class PortStatus : uint8_t {
        Unknown,
        Checking,
        Open,
        Closed,
        Error,
    };

    // Asks the session whether its peer port is reachable over IPv4 and over IPv6.
    // Sends nothing while a test is pending.
    void test_port();

    // `Unknown` until a test, and again after the peer port changes, a start, `stop()`
    // or `forget_port_status()`.
    [[nodiscard]] constexpr PortStatus port_status(tr_address_type const ip_protocol) const noexcept
    {
        return port_status_[ip_protocol];
    }

    // back to `Unknown`
    void forget_port_status();

    // What a UI shows for the port test: one status when IPv4 and IPv6 agree, else both
    struct PortStatusSummary {
        PortStatus ipv4 = PortStatus::Unknown;
        std::optional<PortStatus> ipv6; // only when it differs from `ipv4`
    };

    [[nodiscard]] constexpr PortStatusSummary port_status_summary() const noexcept
    {
        auto const ipv4 = port_status(TR_AF_INET);
        auto const ipv6 = port_status(TR_AF_INET6);
        return { .ipv4 = ipv4, .ipv6 = ipv6 == ipv4 ? std::nullopt : std::optional{ ipv6 } };
    }

    // Whether a test awaits its replies. It can outlast a `Checking` status, since
    // the peer port can change in the meantime. A UI holds the port's widgets on this.
    [[nodiscard]] constexpr bool port_test_pending() const noexcept
    {
        return port_test_pending_[TR_AF_INET] || port_test_pending_[TR_AF_INET6];
    }

    // when `port_status()` or `port_test_pending()` changes
    sigslot::signal<> port_test_changed;

    // --- session type, and the features it allows. Each is false while the type is unknown:
    // an embedded session is Embedded from its start, and a daemon's type arrives with its
    // first `session_get` reply. `stop()` makes it unknown again.

    // when the session's type changes, and with it what the session allows
    sigslot::signal<> type_changed;

    // keep the machine awake: `can_inhibit_sleep()`, active transfers, and the pref allows it
    [[nodiscard]] bool should_inhibit_sleep() const;

    // returns true iff the session runs inside this process
    [[nodiscard]] constexpr bool is_embedded() const noexcept
    {
        return session_type_ == Type::Embedded;
    }

    // keep this process un-throttled: only when it hosts the session itself
    [[nodiscard]] constexpr bool should_inhibit_nap() const noexcept
    {
        return is_embedded();
    }

    // Whether the session's files are on this machine. Only then may a client open a
    // torrent's files, browse for a path the session uses, or seed a torrent it created.
    [[nodiscard]] constexpr bool is_local_filesystem() const noexcept
    {
        return session_type_.value_or(Type::Remote) != Type::Remote;
    }

    // The message log shows this process's log, which holds the session's messages only
    // when the session runs in this process.
    [[nodiscard]] constexpr bool has_message_log() const noexcept
    {
        return is_embedded();
    }

    // `session_get` withholds the RPC server's settings, so only an embedded
    // session's can be shown or changed.
    [[nodiscard]] constexpr bool has_rpc_server_settings() const noexcept
    {
        return is_embedded();
    }

    // Keeping this machine awake helps only a session whose transfers run on it,
    // so only then is `inhibit_desktop_hibernation` offered or applied.
    [[nodiscard]] constexpr bool can_inhibit_sleep() const noexcept
    {
        return is_local_filesystem();
    }

    // the network error of the newest remote request answered, if it had one
    [[nodiscard]] constexpr std::optional<RequestError> const& network_error() const noexcept
    {
        return rpc_.network_error();
    }

    [[nodiscard]] constexpr bool has_network_error() const noexcept
    {
        return rpc_.has_network_error();
    }

    // Issues `method` and runs `on_done` with the reply unless this Session has
    // been destroyed or shut down by then. A dialog's last edit, sent from `shut_down()`'s
    // `leave_screen`, still goes out, though a daemon may not get it before the process
    // ends; once `shut_down()` returns, nothing is sent.
    // Every RPC goes through here or through `send_for_session()`, so no reply
    // ever reaches a dead Session.
    void send(tr_quark method, tr_variant::Map params = {}, RpcClient::ResponseFunc on_done = {});

    // Copy all the session's settings, e.g. a full `session_get` response, into Prefs without echoing them back to the session.
    // Leaves alone a key with a `session_set` of ours in flight: a `session_get`
    // queued before that set carries the value it is replacing.
    // Also refreshes the blocklist info and recent paths that `settings` reports; a recent list it
    // lacks is one the session doesn't report, so it is empty.
    // Also refreshes the RPC server settings when the session is embedded.
    // For security reasons, an embedded session is the only place to read them.
    void import_session_settings(tr_variant::Map const& settings);

    // Asks the session for `id`'s magnet link and hands it to `on_link` on the UI thread.
    // Calls nothing when the reply has no link, e.g. once the torrent is gone.
    void fetch_magnet_link(tr_torrent_id_t id, std::function<void(std::string_view)> on_link);

    // The session's blocklist, as it last reported it
    struct BlocklistInfo {
        enum class Updated : uint8_t {
            Unknown, // the session hasn't said, which daemons older than 4.2 never do
            Never,
            At, // `updated_at`
        };

        std::optional<int64_t> rule_count; // nullopt until the session reports it
        Updated updated = Updated::Unknown;
        std::chrono::sys_seconds updated_at;

        [[nodiscard]] bool operator==(BlocklistInfo const&) const noexcept = default;
    };

    [[nodiscard]] constexpr BlocklistInfo const& blocklist_info() const noexcept
    {
        return blocklist_info_;
    }

    // when `blocklist_info()` changes, e.g. with a poll or as the session stops
    sigslot::signal<> blocklist_info_changed;

    // The embedded session's settings, e.g. for `Prefs::save()`;
    // nullopt when there is no embedded session.
    [[nodiscard]] std::optional<tr::Settings> embedded_settings() const;

protected:
    // Whether an embedded session's close is under way. A client waits on
    // `shut_down_finished` instead, which fires for a daemon's session too.
    [[nodiscard]] bool is_closing() const noexcept
    {
        return close_thread_.joinable();
    }

    void set_session_type(std::optional<Type> type);
    void set_busy(bool busy);

    // For a test that drives the client itself.
    [[nodiscard]] constexpr RpcClient& rpc() noexcept
    {
        return rpc_;
    }

    // The embedded session, or nullptr when there isn't one, e.g. after `stop()`.
    // For a test that drives it with the C API: a client goes through RPC.
    [[nodiscard]] constexpr tr_session* embedded_session() const noexcept
    {
        return embedded_session_;
    }

    // Setting an embedded session makes the type Embedded;
    // clearing it leaves the type to `set_session_type()`.
    // Some settings, e.g. the RPC server's, can only be applied to an embedded session.
    void set_embedded_session(tr_session* const session)
    {
        embedded_session_ = session;
        if (session != nullptr) {
            set_session_type(Type::Embedded);
        }
    }

    // Forget the previous session's blocklist info and version, e.g. after disconnecting from it.
    void clear_session_info();

    // how many `session_set` requests for `key` await their reply
    [[nodiscard]] size_t pending_session_sets(tr_quark key) const noexcept;

    // `shut_down()`'s exit timer. A test overrides it to keep its process.
    virtual void exit_if_shutdown_hangs();

private:
    // forgets what the session reported: its torrents, info and port status
    void clear_caches();

    // A stopped session's recent paths are no session's. A reconnect keeps them.
    void forget_recent_paths();

    // Writes settings.json in `config_dir()`: the app prefs, plus the embedded session's
    // own settings, unless the dir is contended. Sends nothing: a daemon got each change as
    // a `session_set` when it was made, and saves its settings itself. So while connected to
    // one, the file keeps the session settings it had, and the next embedded session starts
    // from them.
    void save_prefs() const;
    void stop_session();
    void finish_shut_down(); // fires `shut_down_finished`, once
    void send(tr_quark method, tr_variant::Map params, RpcClient::ResponseFunc on_done, std::weak_ptr<void const> alive);

    // `send()` for a request about this session: its reply is dropped once the session stops.
    void send_for_session(tr_quark method, tr_variant::Map params, RpcClient::ResponseFunc on_done);

    // Which torrents a `torrent_get` names. Owned, so it can ride in a reply closure.
    struct TorrentScope;

    // `torrent_get` params: `format: "table"`, the `fields` of `keys`, and `scope`'s ids
    [[nodiscard]] static tr_variant::Map make_torrent_get_params(TorrentKeySet keys, TorrentScope const& scope);

    // `torrent_get` for `scope`, applied to `torrents_`; `on_done` runs after the apply
    void fetch_torrents(TorrentKeySet keys, TorrentScope const& scope, RpcClient::ResponseFunc on_done = {});

    // sends `method` for `scope`, then fetches `MainStats` for it
    void send_torrent_verb(tr_quark method, TorrentScope scope);

    // sends `method` for `ids`, as above; sends nothing when `ids` is empty
    void send_torrent_verb(tr_quark method, Ids ids);

    // `add` if a prompt can ask about it. Else nullopt, after `drop_duplicate()` for a torrent that
    // `torrents()` already has, or a failure in `add_report_` for a local file that isn't a torrent.
    [[nodiscard]] std::optional<AddData> drop_unless_promptable(AddData add);
    void on_torrent_add_reply(AddData const& add, RpcResponse const& response);
    void drop_duplicate(AddData const& add, std::string_view hash_string);
    void dispose_source_file(AddData const& add) const;

    [[nodiscard]] constexpr bool adds_pending() const noexcept
    {
        return adds_in_flight_ > 0U || add_fetches_in_flight_ > 0U;
    }

    // queues `torrent_add_report` for the UI loop's next turn, if the batch has ended
    void schedule_add_report();

    void set_add_fetches_in_flight(size_t n);

    // the list's own needs: `MainAll` for the torrents that lack info or were edited
    void on_torrents_changed(TorrentList::Changes const& changes);

    void import_recent_paths(tr_variant::Map const& settings);

    // Local or Remote by `tr_session_id::is_local()`, which opens the daemon's
    // lock file; every poll repeats the id, so it is probed once
    [[nodiscard]] Type probe_session_type(std::string_view id);

    void on_port_tested(tr_address_type ip_protocol, RpcResponse const& response);
    void set_blocklist_update_pending(bool pending);
    void update_sleep_inhibit();
    void update_nap_inhibit();
    void sync_pref_to_session(tr_quark key);

    void start_remote();
    void start_embedded(bool paused);

    // moves `path` to the toolkit's trash, else deletes it
    [[nodiscard]] bool trash_or_remove(std::string_view path, tr_error* error) const;

    std::string const config_dir_;
    Prefs& prefs_;
    Toolkit& toolkit_;
    RpcClient rpc_;
    TorrentList torrents_{ prefs_ }; // after prefs_: constructed from it
    tr_session* embedded_session_ = nullptr;
    tr_session* started_session_ = nullptr; // the embedded session, when this class started it
    std::thread close_thread_;

    // an embedded start that waits for the close to finish: its `paused`
    std::optional<bool> start_after_close_;
    std::unique_ptr<tr::interop::Instance> local_instance_; // what `publish()` publishes; outlives the coordinator
    std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator_;
    woke::SleepInhibitor sleep_inhibitor_;
    woke::NapInhibitor nap_inhibitor_;
    BlocklistInfo blocklist_info_;
    std::optional<Type> session_type_;

    // the last `session_id` probed and its answer
    struct ProbedId {
        std::string id;
        Type type = Type::Remote;
    };
    std::optional<ProbedId> probed_id_;

    std::array<PortStatus, NUM_TR_AF_INET_TYPES> port_status_ = {};
    std::array<bool, NUM_TR_AF_INET_TYPES> port_test_pending_ = {};
    bool blocklist_update_pending_ = false;
    tr_session_stats stats_ = {};
    tr_session_stats cumulative_stats_ = {};
    std::string session_version_;
    std::vector<std::string> recent_download_paths_; // as the session last reported them
    std::vector<std::string> recent_relocate_paths_; // as the session last reported them
    Tag next_tag_ = 1; // 0 is never issued
    bool busy_ = false;
    std::optional<ConnectionStatus::Clock::time_point> last_reply_; // that wasn't a network error, from a daemon
    std::optional<ConnectionStatus::Clock::time_point> last_send_; // to a daemon
    std::optional<DaemonEndpoint> daemon_endpoint_; // from `start_remote()` until `stop()`
    bool importing_settings_ = false;
    bool shutting_down_ = false;
    bool shut_down_finished_ = false;
    bool config_dir_contended_ = false;
    bool last_location_move_ = true;

    // the core prefs with a `session_set` in flight, one entry per request
    std::vector<tr_quark> session_sets_in_flight_;

    AddReport add_report_;
    size_t adds_in_flight_ = 0U; // `torrent_add` requests
    size_t add_fetches_in_flight_ = 0U; // URL fetches: `resolve_add()`'s, and the session's for a URL sent to it

    // Like `alive_`, but replaced by each stop: a reply that captured it before the stop does nothing.
    std::shared_ptr<std::monostate const> session_alive_ = std::make_shared<std::monostate const>();

    // Reply closures hold a weak_ptr to this token, so a reply the UI thread
    // delivers after this Session is destroyed does nothing.
    std::shared_ptr<std::monostate const> const alive_ = std::make_shared<std::monostate const>();

    sigslot::scoped_connection prefs_connection_;
    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection reconnected_connection_;
    sigslot::scoped_connection auth_required_connection_;
    sigslot::scoped_connection data_send_connection_;
    sigslot::scoped_connection data_read_connection_;

    // last: they observe this Session
    std::unique_ptr<SessionPoller> poller_;
    std::unique_ptr<WatchDir> watch_dir_;
};

namespace detail
{

// `Session::connection_status()`'s rule, public for tests: clients call that instead.
// `last_reply` is the time of the last reply that wasn't a network error.
[[nodiscard]] Session::ConnectionStatus make_connection_status(
    bool network_error,
    std::optional<Session::ConnectionStatus::Clock::time_point> last_reply,
    std::optional<Session::ConnectionStatus::Clock::time_point> last_send,
    Session::ConnectionStatus::Clock::time_point now) noexcept;

} // namespace detail

} // namespace tr::app
