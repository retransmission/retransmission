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

#include "libtransmission/digest.h" // tr_sha1_digest_t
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

namespace tr
{
class Timer;
} // namespace tr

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

// long enough for a slow close, and shorter than a waiting launch's patience, so that launch still gets to start
inline constexpr auto ShutdownGracePeriod = std::chrono::seconds{ 60 };

// `tr_sessionClose()` can hang on a stuck disk, and a user with no window can't quit
void exit_process_after(std::chrono::milliseconds delay = ShutdownGracePeriod);

class Session
{
public:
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

    // Connects to the session the `remote_session_*` prefs name, else starts an embedded one.
    // Fires `source_changed`, or `config_dir_contended` if another process holds the config dir.
    // An embedded session:
    // - loads its torrents paused when `paused`
    // - waits for an earlier close to finish, since the closing session holds the config dir until then
    // - reads back the settings its start changed, e.g. a random peer port, before anything can show them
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

    // what `change_source()` did
    enum class SourceChange : uint8_t {
        Applied,
        Invalid, // `source.problem()`
        ConfigDirBusy, // another process holds `config_dir()`, which an embedded session needs
        // applied, but the start found `config_dir()` taken after the check: no session runs,
        // and `config_dir_contended` has fired, so the client has already said why
        ConfigDirTaken,
    };

    // Saves `source` to the `remote_session_*` prefs, then restarts unless already on that session.
    // `Invalid` and `ConfigDirBusy` leave the prefs and the running session alone.
    [[nodiscard]] SourceChange change_source(SessionSource const& source);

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

    // The exit every client shares; the Session can't start again. On the first call only:
    // - no request gets a reply, so nothing fails in front of a user who has quit; the process ends
    //   after `ShutdownGracePeriod`
    // - `publish()`'s coordinator withdraws, so a later launch waits for this process to exit
    // - `leave_screen` runs, then `stopping` fires; edits made at either still reach the session
    // - saves settings.json unless a start or `change_source()` found the config dir held by another
    //   process and no embedded session has held it since, when the settings there are that
    //   process's; stops the session
    // - `shut_down_finished` fires once an embedded session's close finishes, else on the UI loop's
    //   next turn; the client ends its process then
    void shut_down(std::function<void()> const& leave_screen = {});

    [[nodiscard]] constexpr bool is_started() const noexcept
    {
        return rpc_.is_started();
    }

    [[nodiscard]] constexpr bool is_shutting_down() const noexcept
    {
        return shutting_down_;
    }

    [[nodiscard]] constexpr bool has_shut_down() const noexcept
    {
        return shut_down_finished_;
    }

    [[nodiscard]] constexpr bool is_config_dir_contended() const noexcept
    {
        return config_dir_contended_;
    }

    // Blocks until a close has finished, then fires `shut_down_finished` if this is a shut-down.
    // For a process that can't get back to its event loop, e.g. during an OS shutdown.
    void wait_for_close();

    sigslot::signal<> source_changed;
    sigslot::signal<> reconnected; // a remote reply ended a network error
    // A reply showed that the session renumbered its torrents, as a daemon may when it restarts,
    // so an id from before may name another torrent now. `torrents()` and the session info are
    // cleared by then. `TorrentDetails` forgets its ids and dialogs holding ids close on it.
    sigslot::signal<> renumbered;
    // as `stop()` or `shut_down()` begins to end the session: the last moment to send it an edit
    sigslot::signal<> stopping;
    // The next session renumbers its torrents and may be on another machine,
    // so dialogs holding torrent ids or paths close; a details window empties instead
    // (`TorrentDetails::ids_changed`). A daemon restart doesn't fire this, but may fire `renumbered`.
    // Preferences stay open: `PrefsForm` shows the next session's values as they arrive.
    sigslot::signal<> stopped;
    // what an embedded session's close is waiting for, about twice a second until it finishes
    sigslot::signal<tr_disk_activity const&> closing_progress;
    // another process holds the config dir, so no embedded session runs; a client says why
    sigslot::signal<> config_dir_contended;
    sigslot::signal<> shut_down_finished;

    // another RPC client sent the embedded session `session_close`; the client quits
    sigslot::signal<> close_requested;

    // A daemon refused or asked for credentials. This Session has stopped, so it doesn't keep asking;
    // the client asks the user, e.g. with its connection dialog, whose `change_source()` starts it again.
    sigslot::signal<> credentials_rejected;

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

    // an embedded session's while its RPC server is enabled; a remote one's once its url is known
    [[nodiscard]] bool can_open_web_client() const;

    // when `can_open_web_client()` may answer differently
    sigslot::signal<> web_client_changed;

    struct DaemonEndpoint {
        std::string host; // as a URL writes it, so an IPv6 address is in brackets
        int port = 0;
    };

    // nullopt for an embedded session, or none; it changes with `source_changed` and `stopped`
    [[nodiscard]] constexpr std::optional<DaemonEndpoint> const& daemon_endpoint() const noexcept
    {
        return daemon_endpoint_;
    }

    // What the client's network indicator shows: an icon for `activity`, and a sentence for `health`.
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
        std::chrono::seconds since_last_reply = {}; // zero unless `LastResponded`

        [[nodiscard]] constexpr bool operator==(ConnectionStatus const&) const noexcept = default;
    };

    // From the last request to a daemon and its last reply, since the last `stop()`.
    [[nodiscard]] constexpr ConnectionStatus const& connection_status() const noexcept
    {
        return reported_status_;
    }

    // When `connection_status()` or the `network_error()` it describes answers differently:
    // after a request or a reply, as the activity and then the health age past their
    // thresholds, and each second of `LastResponded`.
    sigslot::signal<> connection_status_changed;

    // The session's torrents as last fetched. Views connect to its signals.
    // `stop()` and `renumbered` clear it.
    [[nodiscard]] TorrentList& torrents() noexcept
    {
        return torrents_;
    }

    [[nodiscard]] TorrentList const& torrents() const noexcept
    {
        return torrents_;
    }

    // a complete fetch: torrents the reply omits leave the list
    void refresh_all_torrents(TorrentKeySet keys);

    // the poll between full refreshes: `MainStats` for recently active torrents, plus `removed`
    void refresh_active_torrents();

    // Fetches `keys` for `ids`. Sends nothing when `ids` is empty.
    void refresh_torrents(Ids ids, TorrentKeySet keys);

    // Sends a torrent verb such as `TR_KEY_torrent_start`, then re-fetches `MainStats` for the same
    // ids so `torrents()` shows the new state without waiting for a poll. A verb given no ids sends
    // nothing: "every torrent" is `send_torrent_verb_to_all()`. `run_torrent_action()` picks the verb.
    void send_torrent_verb(tr_quark method, Ids ids);
    void send_torrent_verb_to_all(tr_quark method);

    // By info hash, e.g. `RemovePrompt::hashes`: an id taken before the user answered may name
    // another torrent by then. On success the rows leave `torrents()` at once, unless a renumbering
    // cleared it meanwhile; otherwise the next poll decides.
    void remove_torrents(std::vector<tr_sha1_digest_t> hashes, bool delete_local_data);

    // No re-fetch: the move is asynchronous. It marks the torrent edited, and
    // `TorrentList::Changes::edited` fetches `MainAll`.
    // A failed request fires `torrent_location_failed`, unless `stop()` came first;
    // a later failure sets the torrent's error.
    void set_torrent_location(Ids ids, std::string location, bool move);

    struct LocationError {
        std::string location;
        RequestError error;
    };

    sigslot::signal<LocationError const&> torrent_location_failed;

    struct LocationChoices {
        // newest first; empty from a session that doesn't report them
        std::vector<std::string> recent_paths;

        // the torrents' shared `download_dir`, else the newest recent path, else the session's
        std::string location;

        // as the last `set_torrent_location()` chose; true before the first
        bool move = true;
    };

    // The choices for `ids`. Torrents that have left the list don't count.
    [[nodiscard]] LocationChoices location_choices(std::span<tr_torrent_id_t const> ids) const;

    // `old_path` is relative to the torrent root. Re-fetches `Rename` on success; on failure fires
    // `torrent_rename_failed`, unless `stop()` came first.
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

    // newest first; empty from a session that doesn't report them
    [[nodiscard]] constexpr std::vector<std::string> const& recent_download_paths() const noexcept
    {
        return recent_download_paths_;
    }

    sigslot::signal<> recent_download_paths_changed;

    enum class AddPrompt : uint8_t {
        FromPrefs, // as `show_options_window` says
        Always,
        Never,
    };

    // The one place that applies `show_options_window` and `trash_original_torrent_files`.
    // A prompt fires `torrent_add_prompt` for what `resolve_add()` hands back, if anything; its slot
    // shows a dialog that calls `add_torrent()` if the user accepts.
    // Returns false if it ignored the request: shutting down, or `Type::None` without `AddPrompt::Always`.
    bool request_add(AddData add, AddPrompt prompt = AddPrompt::FromPrefs, AddOptions options = {});

    // `request_add()` for one thing the user chose, e.g. a launch argument or a dropped file.
    // If `AddData` can't add `key`, reports that instead of prompting, and returns false.
    bool request_add_key(std::string_view key, AddPrompt prompt = AddPrompt::FromPrefs, AddOptions options = {});

    // the request's options, with `download_dir` and `paused` filled in from the prefs if it left them unset
    sigslot::signal<AddData const&, AddOptions const&> torrent_add_prompt;

    // Readies a torrent for a prompt, and again whenever the prompt's user names another source:
    // - fetches a URL so the prompt can show its files; on failure it stays a URL for the session,
    //   which may be able to reach what this client can't
    // - drops a torrent that `torrents()` has, disposing of its source file as `add_torrent()` would,
    //   or a local file that isn't a torrent, and reports it, unless a duplicate came from the watch dir
    // `on_resolved` gets nullopt for a dropped add. It runs inside this call unless `add` is a URL,
    // and never after `shut_down()`.
    // `wanted` belongs to whoever waits for the answer, e.g. the prompt, so the user can accept or
    // cancel during a fetch: one that lands after `wanted` expires, `stop()` or this Session's end
    // does nothing with `add`.
    void resolve_add(AddData add, std::weak_ptr<void const> wanted, std::function<void(std::optional<AddData>)> on_resolved);

    // text that `AddData` can't add: a failed add in the next `torrent_add_report`
    void report_unrecognized_add(std::string_view text);

    // e.g. for a busy cursor; includes the session's fetch of a URL that `add_torrent()` sent
    [[nodiscard]] constexpr bool add_fetch_pending() const noexcept
    {
        return add_fetches_in_flight_ > 0U;
    }

    sigslot::signal<> add_fetch_changed;

    // Once the session has the torrent, or says it already has one, disposes of `add`'s source file
    // as `add` says, unless that file is the session's own copy.
    void add_torrent(AddData add, AddOptions options = {});

    // seeds `top` with no prompt; keeps `torrent_file` whatever `trash_original_torrent_files` says
    void add_created_torrent(std::string_view torrent_file, std::string_view top);

    // each list is in name order, ignoring ASCII case, with no entry twice
    struct AddReport {
        struct Failure {
            std::string name; // the add's `readable_name()`
            RequestError error;

            [[nodiscard]] auto operator<=>(Failure const&) const = default;
        };

        struct Duplicate {
            std::string name; // the add's `readable_short_name()`
            std::string hash_string; // the listed torrent's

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

    // Fires once no add is pending, never inside the call that ends the batch,
    // so a burst of adds makes one report. Nothing from before a `stop()` is reported, and an empty batch fires nothing.
    sigslot::signal<AddReport const&> torrent_add_report;

    // 0 when no `torrent_set_done` will name the call: it sent nothing, or `shut_down()` has begun.
    // Don't wait on it.
    using Tag = uint64_t;

    struct SetResult {
        std::optional<RequestError> error; // set when it failed

        [[nodiscard]] constexpr bool success() const noexcept
        {
            return !error;
        }
    };

    // On success re-fetches `DetailStats` for `ids`, then fires `torrent_set_done` with the returned tag.
    // By then `torrents()` holds what the set changed, so a dialog can hold its widgets until then.
    // The tag fires on failure too, without the re-fetch, but never inside this call,
    // after `stop()`, or after `shut_down()`.
    [[nodiscard]] Tag set_torrents(Ids ids, tr_variant::Map params);

    // `val` goes through `tr::serializer::to_variant()`, so a toolkit type needs its converter visible
    template<typename Val>
    [[nodiscard]] Tag set_torrents(Ids ids, tr_quark const key, Val const& val)
    {
        auto params = tr_variant::Map{ 2U };
        params.insert_or_assign(key, tr::serializer::to_variant(val));
        return set_torrents(std::move(ids), std::move(params));
    }

    sigslot::signal<Tag, SetResult const&> torrent_set_done;

    // Once no `set_torrents()` awaits its answer, if the session refused one: the first refusal,
    // so a burst makes one report. A network error isn't one. Leaves out a set of the tracker list,
    // which `TrackerEditor` reports.
    sigslot::signal<RequestError const&> torrent_edit_failed;

    // as `torrent_edit_failed`, for the prefs sent to the session
    sigslot::signal<RequestError const&> session_set_failed;

    void refresh_session_stats();

    // Zeroes this run's and every run's stats, then refreshes them; a failure, e.g. from a session that
    // predates `session_stats_reset`, fires `session_stats_reset_failed` instead.
    void reset_session_stats();

    sigslot::signal<RequestError const&> session_stats_reset_failed;

    // also sets the `busy` flag behind `should_inhibit_sleep()`; fires `stats_updated`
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

    void refresh_session_info();

    // Applies a full `session_get` reply: `import_session_settings()`, the session's
    // `version`, and its type from `session_id` (Embedded while an embedded session is
    // set, else Local or Remote by `tr_session_id::is_local()`, else unknown).
    void import_session_info(tr_variant::Map const& args);

    [[nodiscard]] constexpr std::string const& session_version() const noexcept
    {
        return session_version_;
    }

    enum class ListKind : uint8_t {
        Blocklist,
        DefaultTrackers,
    };
    static constexpr auto ListKinds = std::array{ ListKind::Blocklist, ListKind::DefaultTrackers };

    struct ListKeys {
        tr_quark enabled = TR_KEY_NONE;
        tr_quark url = TR_KEY_NONE;
        tr_quark updates_enabled = TR_KEY_NONE;
        tr_quark update_method = TR_KEY_NONE;
        tr_quark size = TR_KEY_NONE;
        tr_quark date = TR_KEY_NONE;
    };

    [[nodiscard]] static constexpr ListKeys list_keys(ListKind const kind) noexcept
    {
        switch (kind) {
        case ListKind::Blocklist:
            return {
                .enabled = TR_KEY_blocklist_enabled,
                .url = TR_KEY_blocklist_url,
                .updates_enabled = TR_KEY_blocklist_updates_enabled,
                .update_method = TR_KEY_blocklist_update,
                .size = TR_KEY_blocklist_size,
                .date = TR_KEY_blocklist_date,
            };
        case ListKind::DefaultTrackers:
            return {
                .enabled = TR_KEY_default_trackers_url_enabled,
                .url = TR_KEY_default_trackers_url,
                .updates_enabled = TR_KEY_default_trackers_updates_enabled,
                .update_method = TR_KEY_default_trackers_update,
                .size = TR_KEY_default_trackers_size,
                .date = TR_KEY_default_trackers_date,
            };
        }

        return {};
    }

    // Asks the session to download a list, unless an update for it is pending already.
    // One of the two signals below answers each update sent, unless the session stops first,
    // which ends the update unreported. A success also refreshes the session info, for the new size and date.
    void update_list(ListKind kind);

    [[nodiscard]] constexpr bool list_update_pending(ListKind const kind) const noexcept
    {
        return list_updates_[static_cast<size_t>(kind)].pending;
    }

    // when `list_update_pending(kind)` changes: before the signal that answers the update, or as the session stops
    sigslot::signal<ListKind> list_update_changed;

    sigslot::signal<ListKind, int64_t /*count*/> list_updated;
    sigslot::signal<ListKind, std::optional<RequestError> const& /*why, unless the reply just lacked the count*/>
        list_update_failed;

    enum class PortStatus : uint8_t {
        Unknown,
        Checking,
        Open,
        Closed,
        Error,
    };

    // over IPv4 and IPv6; sends nothing while a test is pending
    void test_port();

    // `Unknown` until a test, and again after the peer port changes, a start, `stop()`
    // or `forget_port_status()`.
    [[nodiscard]] constexpr PortStatus port_status(tr_address_type const ip_protocol) const noexcept
    {
        return port_status_[ip_protocol];
    }

    void forget_port_status();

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

    // can outlast a `Checking` status, since the peer port can change in the meantime
    [[nodiscard]] constexpr bool port_test_pending() const noexcept
    {
        return port_test_pending_[TR_AF_INET] || port_test_pending_[TR_AF_INET6];
    }

    sigslot::signal<> port_test_changed;

    // The type is unknown until a daemon's first `session_get` reply, and after a `stop()`.
    // While it is, `is_embedded()` and what follows from the type are false.
    sigslot::signal<> type_changed;

    // keep the machine awake: `can_inhibit_sleep()`, active transfers, and the pref allows it
    [[nodiscard]] bool should_inhibit_sleep() const;

    [[nodiscard]] constexpr bool is_embedded() const noexcept
    {
        return session_type_ == Type::Embedded;
    }

    // keep this process un-throttled: only when it hosts the session itself
    [[nodiscard]] constexpr bool should_inhibit_nap() const noexcept
    {
        return is_embedded();
    }

    // only then may a client open a torrent's files, browse for a session path, or seed what it created
    [[nodiscard]] constexpr bool is_local_filesystem() const noexcept
    {
        return session_type_.value_or(Type::Remote) != Type::Remote;
    }

    // the log is this process's, which holds the session's messages only when embedded
    [[nodiscard]] constexpr bool has_message_log() const noexcept
    {
        return is_embedded();
    }

    // `session_get` withholds the RPC server's settings
    [[nodiscard]] constexpr bool has_rpc_server_settings() const noexcept
    {
        return is_embedded();
    }

    // keeping this machine awake helps only a session whose transfers run on it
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

    // Every RPC goes through here or `send_for_session()`, so no reply reaches a dead or shut-down Session.
    // A dialog's last edit, sent from `shut_down()`'s `leave_screen`, still goes out, though a daemon
    // may not get it before the process ends; once `shut_down()` returns, nothing is sent.
    void send(tr_quark method, tr_variant::Map params = {}, RpcClient::ResponseFunc on_done = {});

    // Copies `settings` into Prefs without echoing them back to the session.
    // Skips a key with a `session_set` of ours in flight: a `session_get` sent before it has the old value.
    // Also refreshes the downloaded lists' info, recent paths, and an embedded session's bound peer port.
    // A recent list `settings` lacks is one the session doesn't report, so it is empty.
    void import_session_settings(tr_variant::Map const& settings);

    // `on_link` runs on the UI thread, and not at all when the reply has no link, e.g. once the torrent is gone
    void fetch_magnet_link(tr_torrent_id_t id, std::function<void(std::string_view)> on_link);

    struct ListInfo {
        enum class Updated : uint8_t {
            Unknown, // the session hasn't said, which daemons older than 4.2 never do
            Never,
            At, // `updated_at`
        };

        std::optional<int64_t> count; // nullopt until the session reports it
        Updated updated = Updated::Unknown;
        std::chrono::sys_seconds updated_at;

        [[nodiscard]] bool operator==(ListInfo const&) const noexcept = default;
    };

    [[nodiscard]] constexpr ListInfo const& list_info(ListKind const kind) const noexcept
    {
        return list_info_[static_cast<size_t>(kind)];
    }

    sigslot::signal<ListKind> list_info_changed;

    [[nodiscard]] std::optional<tr::Settings> embedded_settings() const;

protected:
    // Skips constructing `poller_`, for a test that starts a remote session
    // without a server to answer RPCs.
    struct WithoutPoller {};
    Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit, WithoutPoller /*tag*/);

    // a client waits on `shut_down_finished` instead, which fires for a daemon too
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

    void set_embedded_session(tr_session* const session)
    {
        embedded_session_ = session;
        if (session != nullptr) {
            set_session_type(Type::Embedded);
        }
    }

    void clear_session_info();

    [[nodiscard]] size_t pending_session_sets(tr_quark key) const noexcept;

    // `shut_down()`'s exit timer. A test overrides it to keep its process.
    virtual void exit_if_shutdown_hangs();

private:
    Session(std::string config_dir, Prefs& prefs, Toolkit& toolkit, bool with_poller);

    void clear_caches();

    // A stopped session's recent paths are no session's. A renumbering keeps them.
    void forget_recent_paths();

    // Writes the app prefs and the embedded session's settings, unless the dir is contended.
    // Sends nothing: a daemon got each change as a `session_set`, and saves its settings itself.
    // So while connected to one, the file keeps its session settings for the next embedded session.
    void save_prefs() const;
    void stop_session();
    void finish_shut_down(); // fires `shut_down_finished`, once
    void send(tr_quark method, tr_variant::Map params, RpcClient::ResponseFunc on_done, std::weak_ptr<void const> alive);

    // `send()` for a request about this session: its reply is dropped once the session stops.
    void send_for_session(tr_quark method, tr_variant::Map params, RpcClient::ResponseFunc on_done);

    // Which torrents a `torrent_get` names. Owned, so it can ride in a reply closure.
    struct TorrentScope;

    // `torrent_get` for `scope`, applied to `torrents_`; if the reply renumbers them, the caches are
    // cleared and `renumbered` fires instead. `on_done` runs after either.
    void fetch_torrents(TorrentKeySet keys, TorrentScope const& scope, RpcClient::ResponseFunc on_done = {});

    // Not an overload of `send_torrent_verb()`: `{}` also makes a `TorrentScope`,
    // so GCC 12 finds `send_torrent_verb(method, {})` ambiguous.
    void send_torrent_verb_to(tr_quark method, TorrentScope scope);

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

    // `tr_session_id::is_local()` opens the daemon's lock file, and every poll repeats the id, so it is probed once
    [[nodiscard]] Type probe_session_type(std::string_view id);

    // fires `connection_status_changed` if it has, then arms its timer for the next change
    void update_connection_status();

    void on_port_tested(tr_address_type ip_protocol, RpcResponse const& response);
    void send_list_update(ListKind kind);
    void set_list_update_pending(ListKind kind, bool pending);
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
    std::array<ListInfo, std::size(ListKinds)> list_info_;
    std::optional<Type> session_type_;

    struct ProbedId {
        std::string id;
        Type type = Type::Remote;
    };
    std::optional<ProbedId> probed_id_;

    struct ListUpdateState {
        bool pending = false;
        bool waiting_for_url = false;
        uint64_t latest_url_seq = 0U;
        std::optional<RequestError> latest_url_error;
    };

    std::array<PortStatus, NUM_TR_AF_INET_TYPES> port_status_ = {};
    std::array<bool, NUM_TR_AF_INET_TYPES> port_test_pending_ = {};
    std::array<ListUpdateState, std::size(ListKinds)> list_updates_ = {};
    tr_session_stats stats_ = {};
    tr_session_stats cumulative_stats_ = {};
    std::string session_version_;
    std::vector<std::string> recent_download_paths_; // as the session last reported them
    std::vector<std::string> recent_relocate_paths_; // as the session last reported them
    Tag next_tag_ = 1; // 0 is never issued
    uint64_t next_fetch_seq_ = 0U; // numbers each `fetch_torrents()`
    uint64_t min_fetch_seq_ = 0U; // replies with seq < this predate a reconnect and are dropped
    uint64_t reply_fetch_seq_ = 0U; // `next_fetch_seq_` at the start of the current remote reply
    uint64_t reply_torrents_generation_ = 0U; // `torrents_.generation()` at the start of the current remote reply
    bool busy_ = false;
    std::array<bool, NUM_TR_AF_INET_TYPES>
        port_tested_in_reply_ = {}; // set per protocol when the current reply answered `port_test`
    std::optional<ConnectionStatus::Clock::time_point> last_reply_; // that wasn't a network error, from a daemon
    std::optional<ConnectionStatus::Clock::time_point> last_send_; // to a daemon
    std::optional<DaemonEndpoint> daemon_endpoint_; // from `start_remote()` until `stop()`

    // what `connection_status_changed` last reported
    ConnectionStatus reported_status_;
    std::optional<RequestError> reported_error_;

    tr_quark importing_key_ = TR_KEY_NONE; // the pref that `import_session_settings()` is setting
    bool shutting_down_ = false;
    bool shut_down_finished_ = false;
    bool config_dir_contended_ = false; // by the last start
    bool settings_are_elsewhere_ = false; // see `shut_down()`'s save
    bool last_location_move_ = true;

    // edits that overlap in flight, for one report of the first that the session refuses
    class EditBurst
    {
    public:
        constexpr void on_sent() noexcept
        {
            ++n_in_flight_;
        }

        // the refusal to report, once the last edit is answered
        [[nodiscard]] std::optional<RequestError> on_reply(RpcResponse const& response);

    private:
        size_t n_in_flight_ = 0U;
        std::optional<RequestError> refusal_;
    };
    EditBurst torrent_edits_;
    EditBurst session_edits_;

    // the core prefs with a `session_set` in flight, one entry per request
    std::vector<tr_quark> session_sets_in_flight_;

    AddReport add_report_;
    size_t adds_in_flight_ = 0U; // `torrent_add` requests
    size_t add_fetches_in_flight_ = 0U; // URL fetches: `resolve_add()`'s, and the session's for a URL sent to it

    // Like `alive_`, but replaced by each stop: a reply that captured it before the stop does nothing.
    std::shared_ptr<std::monostate const> session_alive_ = std::make_shared<std::monostate const>();

    // reply closures hold a weak_ptr to this, so a reply after this Session is destroyed does nothing
    std::shared_ptr<std::monostate const> const alive_ = std::make_shared<std::monostate const>();

    sigslot::scoped_connection prefs_connection_;
    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection reconnected_connection_;
    sigslot::scoped_connection auth_required_connection_;
    sigslot::scoped_connection data_send_connection_;
    sigslot::scoped_connection data_read_connection_;
    sigslot::scoped_connection network_response_connection_;

    std::unique_ptr<tr::Timer> const connection_status_timer_; // `update_connection_status()` at the next change

    // last: they observe this Session
    std::unique_ptr<SessionPoller> poller_;
    std::unique_ptr<WatchDir> watch_dir_;
};

namespace detail
{

struct ConnectionStatusAt {
    Session::ConnectionStatus status;

    // when a later `now` first gets another `status`; nullopt if none does
    std::optional<Session::ConnectionStatus::Clock::time_point> next_change;
};

// public for tests; `last_reply` is the last reply that wasn't a network error
[[nodiscard]] ConnectionStatusAt make_connection_status(
    bool network_error,
    std::optional<Session::ConnectionStatus::Clock::time_point> last_reply,
    std::optional<Session::ConnectionStatus::Clock::time_point> last_send,
    Session::ConnectionStatus::Clock::time_point now) noexcept;

} // namespace detail

} // namespace tr::app
