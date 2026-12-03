// This file Copyright © Retransmission authors and contributors.
// It may be used under the 3-Clause BSD (SPDX: BSD-3-Clause),
// GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

// This file defines the public API for the libtransmission library.

#pragma once

// --- Basic Types

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "libtransmission/types.h"
#include "libtransmission/variant.h"

struct tr_torrent_builder;
struct tr_session;
struct tr_torrent;
struct tr_torrent_metainfo;

namespace tr::platform
{

// return the env var 'TRANSMISSION_HOME' if it is set.
// otherwise, return `${HOME}/Library/Application Support/${appname}` on macOS
// otherwise, return `${FOLDERID_LocalAppData}/${appname}` on Windows
// otherwise, return `${XDG_CONFIG_HOME:-{$HOME}/.config}/${appname}`
[[nodiscard]] std::string get_default_config_dir(std::string_view appname);

// return the env var 'XDG_DOWNLOAD_DIR' if it is set and exists.
// otherwise, returns FOLDERID_Downloads if we're on Windows and it's set and exists
// otherwise, returns `${HOME}/Desktop` if we're on Haiku
// otherwise, returns `${HOME}/Downloads`
[[nodiscard]] std::string get_download_dir();

// return the env var 'HOME' if it is set.
// otherwise, return FOLDERID_Profile if we're on Windows and it's set.
// otherwise, return getpwuid_r(getuid())
[[nodiscard]] std::string get_home_dir();

} // namespace tr::platform

// --- Startup & Shutdown

/**
 * @addtogroup tr_session Session
 *
 * A libtransmission session is created by calling `tr_sessionInit()`.
 * libtransmission creates a thread for itself so that it can operate
 * independently of the caller's event loop. The session will continue
 * until `tr_sessionClose()` is called.
 *
 * @{
 */

// Get a session's default settings
[[nodiscard]] tr::Settings tr_sessionGetDefaultSettings();

// Get `session`'s current settings
[[nodiscard]] tr::Settings tr_sessionGetSettings(tr_session const* session);

// The settings file in `config_dir`, which tr_sessionLoadSettings() reads and tr_sessionSaveSettings() writes.
[[nodiscard]] std::string tr_sessionGetSettingsFilename(std::string_view config_dir);

// Load settings from disk.
// Fills in any missing settings with `app_defaults`,
// then with defaults from `tr_sessionGetDefaultSettings()`.
[[nodiscard]] tr::Settings tr_sessionLoadSettings(std::string_view config_dir, tr::Settings const& app_defaults = {});

// Save `session`'s settings to disk.
void tr_sessionSaveSettings(tr_session* session, std::string_view config_dir, tr::Settings const& app_settings);

/**
 * @brief Initialize a libtransmission session.
 *
 * For example, this will instantiate a session with all the default values:
 * @code
 *     auto settings = tr_sessionGetDefaultSettings();
 *     char const* const configDir = tr_getDefaultConfigDir(TR_PROJ_APPNAME_TITLECASE);
 *     tr_session* const session = tr_sessionInit(configDir, true, &settings);
 * @endcode
 *
 * @param config_dir where Transmission will look for resume files, blocklists, etc.
 * @param message_queueing_enabled if false, messages will be dumped to stderr
 * @param settings libtransmission settings
 * @param remove_func how `tr_torrentRemove()` deletes a torrent's local data,
 *                    e.g. by moving it to a recycle bin.
 *                    Empty means `tr_sys_path_remove()`.
 *                    It may be called on a background thread, though never by two at once,
 *                    and the filename view is only valid for the duration of the call.
 *                    It must not call back into the session, which can be waiting for it
 *                    to return while holding the session's lock.
 * @see `tr_sessionGetDefaultSettings()`
 * @see `tr_sessionLoadSettings()`
 * @see `tr_getDefaultConfigDir()`
 */
[[nodiscard]] tr_session* tr_sessionInit(
    std::string_view config_dir,
    bool message_queueing_enabled,
    tr::Settings const& settings,
    tr_torrent_remove_func remove_func = {});

/** @brief Update a session's settings from a benc dictionary
           like to the one used in `tr_sessionInit()` */
void tr_sessionSet(tr_session* session, tr::Settings const& settings);

/** @brief Rescan the blocklists directory and
           reload whatever blocklist files are found there */
void tr_sessionReloadBlocklists(tr_session* session);

// How far `tr_sessionClose()` has got.
enum class tr_close_phase : uint8_t {
    None, // not closing
    Quiescing, // stopping the torrents
    DrainingDisk, // finishing the disk writes, moves, removals, and renames in flight
    Finalizing, // saving the torrents' resume files
    WaitingTrackers, // waiting for trackers to answer "stopped"
    TearingDown, // closing the peer connections, files, and sockets
};

/**
 * What a session's disk IO is doing, and how far a close has got.
 * A client shows it when quitting takes a while.
 */
struct tr_disk_activity {
    // what one disk thread is doing
    struct Op {
        enum class Kind : uint8_t { Write, Move, Remove, Rename, Close };

        Kind kind = Kind::Write;
        std::string torrent_name;
        std::string file_name; // the file a move is on, or the file a rename renames
        std::string destination; // the dir a move puts the files in, or a rename's new name

        // bytes for a write or a move; files for a removal
        uint64_t done = 0;
        uint64_t total = 0;

        // a move's files: the one it's on, counting from 0, and how many move
        size_t file_index = 0;
        size_t file_count = 0;
    };

    tr_close_phase phase = tr_close_phase::None;
    uint64_t queued_write_bytes = 0;
    size_t queued_admin_count = 0; // moves, removals, and renames waiting their turn
    size_t trackers_pending = 0; // "stopped" announces not yet answered
    size_t trackers_total = 0;
    std::chrono::seconds trackers_time_left = {};
    std::vector<Op> in_flight;
};

/**
 * @brief What the session's disk IO is doing, and how far a close has got.
 *
 * Callable from any thread until `tr_sessionClose()` is called, which frees
 * the session. During the close, its `on_progress` gets the same report.
 */
[[nodiscard]] tr_disk_activity tr_sessionGetDiskActivity(tr_session const* session);

// how long `tr_sessionClose()` waits for trackers, unless told otherwise
inline constexpr auto TrSessionCloseTimeoutSecs = 5.0;

/**
 * @brief End a libtransmission session.
 * @see `tr_sessionInit()`
 *
 * This may take some time. Disk writes, moves, and removals in flight
 * finish first, however long they take. Meanwhile, &event=stopped
 * announces are sent to trackers.
 *
 * @param timeout_secs specifies how long to wait on these announces,
 *        counted from when they're sent.
 * @param on_progress if set, called on the calling thread about twice a
 *        second until the close finishes.
 */
void tr_sessionClose(
    tr_session* session,
    double timeout_secs = TrSessionCloseTimeoutSecs,
    std::function<void(tr_disk_activity const&)> const& on_progress = {});

/**
 * @brief Return the session's configuration directory.
 *
 * This is where transmission stores its torrent files, .resume files,
 * blocklists, etc. It's set in `tr_transmissionInit()`.
 */
[[nodiscard]] std::string tr_sessionGetConfigDir(tr_session const* session);

/**
 * @brief Return whether another session holds the lock on this session's config dir.
 *
 * True does not stop the session. It keeps running, but never writes the config dir,
 * so nothing it does is saved.
 *
 * False means either this session acquired the lock or locking was unavailable.
 * It does not prove that this session has exclusive ownership of the directory.
 */
[[nodiscard]] bool tr_sessionConfigDirIsContended(tr_session const* session);

/**
 * @brief Return whether another process holds the lock on `config_dir` right now.
 *
 * Asks without starting a session, for a caller deciding whether to start one at all.
 * The answer describes the instant it was taken. A caller that goes on to start a session
 * should still check `tr_sessionConfigDirIsContended()`. That is the answer that counts.
 */
[[nodiscard]] bool tr_configDirIsContended(std::string_view config_dir);

/**
 * @brief Get the default download folder for new torrents.
 *
 * This is set by `tr_sessionInit()` or `tr_sessionSetDownloadDir()`,
 * and can be overridden on a per-torrent basis by `tr_torrent_builder::set_download_dir()`.
 */
[[nodiscard]] std::string tr_sessionGetDownloadDir(tr_session const* session);

/**
 * @brief Set the per-session default download folder for new torrents.
 * @see `tr_sessionInit()`
 * @see `tr_sessionGetDownloadDir()`
 * @see `tr_torrent_builder::set_download_dir()`
 */
void tr_sessionSetDownloadDir(tr_session* session, std::string_view download_dir);

/** @brief get the per-session incomplete download folder */
[[nodiscard]] std::string tr_sessionGetIncompleteDir(tr_session const* session);

/**
 * @brief set the per-session incomplete download folder.
 *
 * When you add a new torrent and the session's incomplete directory is enabled,
 * the new torrent will start downloading into that directory, and then be moved
 * to `tr_torrent.downloadDir` when the torrent is finished downloading.
 *
 * Torrents aren't moved as a result of changing the session's incomplete dir --
 * it's applied to new torrents, not existing ones.
 *
 * `tr_torrentSetLocation()` overrules the incomplete dir: when a user specifies
 * a new location, that becomes the torrent's new `download_dir` and the torrent
 * is moved there immediately regardless of whether or not it's complete.
 *
 * @see `tr_sessionInit()`
 * @see `tr_sessionGetIncompleteDir()`
 * @see `tr_sessionSetIncompleteDirEnabled()`
 * @see `tr_sessionGetIncompleteDirEnabled()`
 */
void tr_sessionSetIncompleteDir(tr_session* session, std::string_view dir);

/** @brief get whether or not the incomplete download folder is enabled */
[[nodiscard]] bool tr_sessionIsIncompleteDirEnabled(tr_session const* session);

/** @brief enable or disable use of the incomplete download folder */
void tr_sessionSetIncompleteDirEnabled(tr_session* session, bool enabled);

/** @brief return true if files will end in ".part" until they're complete */
[[nodiscard]] bool tr_sessionIsIncompleteFileNamingEnabled(tr_session const* session);

/**
 * @brief When enabled, newly-created files will have ".part" appended
 *        to their filename until the file is fully downloaded
 *
 * This is not retroactive -- toggling this will not rename existing files.
 * It only applies to new files created by Transmission after this API call.
 *
 * @see `tr_sessionIsIncompleteFileNamingEnabled()`
 */
void tr_sessionSetIncompleteFileNamingEnabled(tr_session* session, bool enabled);

/** @brief Get whether or not RPC calls are allowed in this session.
    @see `tr_sessionInit()`
    @see `tr_sessionSetRPCEnabled()` */
[[nodiscard]] bool tr_sessionIsRPCEnabled(tr_session const* session);

/**
 * @brief Set whether or not RPC calls are allowed in this session.
 *
 * @details If true, libtransmission will open a server socket to listen
 * for incoming http RPC requests as described in docs/rpc-spec.md.
 *
 * This is initially set by `tr_sessionInit()` and can be
 * queried by `tr_sessionIsRPCEnabled()`.
 */
void tr_sessionSetRPCEnabled(tr_session* session, bool is_enabled);

/** @brief Get which port to listen for RPC requests on.
    @see `tr_sessionInit()`
    @see `tr_sessionSetRPCPort` */
[[nodiscard]] uint16_t tr_sessionGetRPCPort(tr_session const* session);

/** @brief Specify which port to listen for RPC requests on.
    @see `tr_sessionInit()`
    @see `tr_sessionGetRPCPort` */
void tr_sessionSetRPCPort(tr_session* session, uint16_t port);

/** @brief get the Access Control List for allowing/denying RPC requests.
    @return a comma-separated string of whitelist domains.
    @see `tr_sessionInit`
    @see `tr_sessionSetRPCWhitelist` */
[[nodiscard]] std::string tr_sessionGetRPCWhitelist(tr_session const* session);

/**
 * @brief Specify a whitelist for remote RPC access
 *
 * The whitelist is a comma-separated list of dotted-quad IP addresses
 * to be allowed. Wildmat notation is supported, meaning that
 * `'?'` is interpreted as a single-character wildcard and
 * `'*'` is interpreted as a multi-character wildcard.
 */
void tr_sessionSetRPCWhitelist(tr_session* session, std::string_view whitelist);

[[nodiscard]] bool tr_sessionGetRPCWhitelistEnabled(tr_session const* session);
void tr_sessionSetRPCWhitelistEnabled(tr_session* session, bool is_enabled);

// TODO(ckerr): rename function to indicate it returns the salted value
/** @brief get the salted version of the password used to restrict RPC requests.
    @return the password string.
    @see `tr_sessionInit()`
    @see `tr_sessionSetRPCPassword()` */
[[nodiscard]] std::string tr_sessionGetRPCPassword(tr_session const* session);
void tr_sessionSetRPCPassword(tr_session* session, std::string_view password);

[[nodiscard]] std::string tr_sessionGetRPCUsername(tr_session const* session);
void tr_sessionSetRPCUsername(tr_session* session, std::string_view username);

[[nodiscard]] bool tr_sessionIsRPCPasswordEnabled(tr_session const* session);
void tr_sessionSetRPCPasswordEnabled(tr_session* session, bool is_enabled);

void tr_sessionSetDefaultTrackers(tr_session* session, std::string_view trackers);

/** @brief How many trackers the downloaded tracker list has */
[[nodiscard]] size_t tr_sessionGetDownloadedDefaultTrackersCount(tr_session const* session);

/** @brief Whether public torrents also get the downloaded tracker list's trackers */
[[nodiscard]] bool tr_sessionIsDefaultTrackersURLEnabled(tr_session const* session);

void tr_sessionSetDefaultTrackersURLEnabled(tr_session* session, bool enabled);

/** @brief Where tr_sessionUpdateDefaultTrackers() downloads the tracker list from */
[[nodiscard]] std::string tr_sessionGetDefaultTrackersURL(tr_session const* session);

void tr_sessionSetDefaultTrackersURL(tr_session* session, std::string_view url);

/**
 * Download the tracker list at tr_sessionGetDefaultTrackersURL(), install it,
 * and report the outcome.
 *
 * `on_done` is invoked exactly once, on the session thread, with the outcome of
 * the update that installs a list: if a newer tr_sessionUpdateDefaultTrackers()
 * takes over before this one completes, `on_done` waits for that one instead.
 * It is not invoked at all if tr_sessionUpdateDefaultTrackersCancel() is called first.
 * If the session closes first, `on_done` gets a DownloadError.
 */
void tr_sessionUpdateDefaultTrackers(tr_session* session, tr_list_update_func on_done);

/** @brief Abandon an in-flight tr_sessionUpdateDefaultTrackers(): its callback won't fire. */
void tr_sessionUpdateDefaultTrackersCancel(tr_session* session);

/** @brief When the tracker list was last successfully downloaded (its file's mtime),
           or 0 if none has been downloaded yet. */
[[nodiscard]] time_t tr_sessionGetDownloadedDefaultTrackersMTime(tr_session const* session);

/** @brief Whether the tracker list is periodically re-downloaded on its own. */
[[nodiscard]] bool tr_sessionIsDefaultTrackersUpdatesEnabled(tr_session const* session);

void tr_sessionSetDefaultTrackersUpdatesEnabled(tr_session* session, bool enabled);

/**
 * Register to be notified whenever something is changed via RPC,
 * such as a torrent being added, removed, started, stopped, etc.
 *
 * func is invoked FROM LIBTRANSMISSION'S THREAD!
 * This means func must be fast (to avoid blocking peers),
 * shouldn't call libtransmission functions (to avoid deadlock),
 * and shouldn't modify client-level memory without using a mutex!
 */
void tr_sessionSetRPCCallback(tr_session* session, tr_rpc_func func);

// ---

/** @brief Get bandwidth use statistics for the current session */
[[nodiscard]] tr_session_stats tr_sessionGetStats(tr_session const* session);

/** @brief Get cumulative bandwidth statistics for current and past sessions */
[[nodiscard]] tr_session_stats tr_sessionGetCumulativeStats(tr_session const* session);

void tr_sessionClearStats(tr_session* session);

/**
 * @brief Set whether or not torrents are allowed to do peer exchanges.
 *
 * PEX is always disabled in private torrents regardless of this.
 * In public torrents, PEX is enabled by default.
 */
[[nodiscard]] bool tr_sessionIsPexEnabled(tr_session const* session);
void tr_sessionSetPexEnabled(tr_session* session, bool is_enabled);

[[nodiscard]] bool tr_sessionIsDHTEnabled(tr_session const* session);
void tr_sessionSetDHTEnabled(tr_session* session, bool is_enabled);

[[nodiscard]] bool tr_sessionIsUTPEnabled(tr_session const* session);
void tr_sessionSetUTPEnabled(tr_session* session, bool is_enabled);

[[nodiscard]] bool tr_sessionIsLPDEnabled(tr_session const* session);
void tr_sessionSetLPDEnabled(tr_session* session, bool is_enabled);

[[nodiscard]] tr_encryption_mode tr_sessionGetEncryption(tr_session const* session);
void tr_sessionSetEncryption(tr_session* session, tr_encryption_mode mode);

// --- Incoming Peer Connections Port

[[nodiscard]] bool tr_sessionIsPortForwardingEnabled(tr_session const* session);
void tr_sessionSetPortForwardingEnabled(tr_session* session, bool enabled);

[[nodiscard]] uint16_t tr_sessionGetPeerPort(tr_session const* session);
void tr_sessionSetPeerPort(tr_session* session, uint16_t port);

[[nodiscard]] uint16_t tr_sessionSetPeerPortRandom(tr_session* session);

[[nodiscard]] bool tr_sessionGetPeerPortRandomOnStart(tr_session const* session);
void tr_sessionSetPeerPortRandomOnStart(tr_session* session, bool random);

[[nodiscard]] tr_port_forwarding_state tr_sessionGetPortForwarding(tr_session const* session);

// --- Session primary speed limits

[[nodiscard]] size_t tr_sessionGetSpeedLimit_KBps(tr_session const* session, tr_direction dir);
void tr_sessionSetSpeedLimit_KBps(tr_session* session, tr_direction dir, size_t limit_kbyps);

[[nodiscard]] bool tr_sessionIsSpeedLimited(tr_session const* session, tr_direction dir);
void tr_sessionLimitSpeed(tr_session* session, tr_direction dir, bool limited);

// --- Session alt speed limits

[[nodiscard]] size_t tr_sessionGetAltSpeed_KBps(tr_session const* session, tr_direction dir);
void tr_sessionSetAltSpeed_KBps(tr_session* session, tr_direction dir, size_t limit_kbyps);

[[nodiscard]] bool tr_sessionUsesAltSpeed(tr_session const* session);
void tr_sessionUseAltSpeed(tr_session* session, bool enabled);

[[nodiscard]] bool tr_sessionUsesAltSpeedTime(tr_session const* session);
void tr_sessionUseAltSpeedTime(tr_session* session, bool enabled);

[[nodiscard]] size_t tr_sessionGetAltSpeedBegin(tr_session const* session);
void tr_sessionSetAltSpeedBegin(tr_session* session, size_t minutes_since_midnight);

[[nodiscard]] size_t tr_sessionGetAltSpeedEnd(tr_session const* session);
void tr_sessionSetAltSpeedEnd(tr_session* session, size_t minutes_since_midnight);

[[nodiscard]] tr_sched_day tr_sessionGetAltSpeedDay(tr_session const* session);
void tr_sessionSetAltSpeedDay(tr_session* session, tr_sched_day day);

void tr_sessionSetAltSpeedFunc(tr_session* session, tr_altSpeedFunc func);

// ---

[[nodiscard]] double tr_sessionGetRawSpeed_KBps(tr_session const* session, tr_direction dir);

[[nodiscard]] bool tr_sessionIsRatioLimited(tr_session const* session);
void tr_sessionSetRatioLimited(tr_session* session, bool is_limited);

[[nodiscard]] double tr_sessionGetRatioLimit(tr_session const* session);
void tr_sessionSetRatioLimit(tr_session* session, double desired_ratio);

[[nodiscard]] bool tr_sessionIsIdleLimited(tr_session const* session);
void tr_sessionSetIdleLimited(tr_session* session, bool is_limited);

[[nodiscard]] uint16_t tr_sessionGetIdleLimit(tr_session const* session);
void tr_sessionSetIdleLimit(tr_session* session, uint16_t idle_minutes);

[[nodiscard]] uint16_t tr_sessionGetPeerLimit(tr_session const* session);
void tr_sessionSetPeerLimit(tr_session* session, uint16_t max_global_peers);

[[nodiscard]] uint16_t tr_sessionGetPeerLimitPerTorrent(tr_session const* session);
void tr_sessionSetPeerLimitPerTorrent(tr_session* session, uint16_t max_peers);

[[nodiscard]] bool tr_sessionGetPaused(tr_session const* session);
void tr_sessionSetPaused(tr_session* session, bool is_paused);

[[nodiscard]] bool tr_sessionGetDeleteSource(tr_session const* session);
void tr_sessionSetDeleteSource(tr_session* session, bool delete_source);

[[nodiscard]] tr_priority_t tr_torrentGetPriority(tr_torrent const* tor);
void tr_torrentSetPriority(tr_torrent* tor, tr_priority_t priority);

// ---

/**
 * Torrent Queueing
 *
 * There are independent queues for seeding (`tr_direction::Up`) and leeching (`tr_direction::Down`).
 *
 * If the session already has enough non-stalled seeds/leeches when
 * `tr_torrentStart()` is called, the torrent will be moved into the
 * appropriate queue and its state will be `TR_STATUS_{DOWNLOAD,SEED}_WAIT`.
 *
 * To bypass the queue and unconditionally start the torrent use
 * `tr_torrentStartNow()`.
 *
 * Torrents can be moved to arbitrary points in the queue with
 * `tr_torrentSetQueuePosition()`.
 */

/** @brief Like `tr_torrentStart()`, but resumes right away regardless of the queues. */
void tr_torrentStartNow(tr_torrent* tor);

/** @brief Set the queued torrent's position in the queue it's in.
 * Edge cases: `pos <= 0` moves to the front; `pos >= queue's length` moves to the back */
void tr_torrentSetQueuePosition(tr_torrent* tor, size_t queue_position);

// ---

/** @brief Return the number of torrents allowed to download (if direction is `tr_direction::Down`) or seed (if direction is `tr_direction::Up`) at the same time */
[[nodiscard]] size_t tr_sessionGetQueueSize(tr_session const* session, tr_direction dir);

/** @brief Set the number of torrents allowed to download (if direction is `tr_direction::Down`) or seed (if direction is `tr_direction::Up`) at the same time */
void tr_sessionSetQueueSize(tr_session* session, tr_direction dir, size_t max_simultaneous_torrents);

/** @brief Return true if we're limiting how many torrents can concurrently download (`tr_direction::Down`) or seed (`tr_direction::Up`) at the same time */
[[nodiscard]] bool tr_sessionGetQueueEnabled(tr_session const* session, tr_direction dir);

/** @brief Set whether or not to limit how many torrents can download (`tr_direction::Down`) or seed (`tr_direction::Up`) at the same time */
void tr_sessionSetQueueEnabled(tr_session* session, tr_direction dir, bool do_limit_simultaneous_torrents);

// ---

/** @return the number of minutes a torrent can be idle before being considered as stalled */
[[nodiscard]] size_t tr_sessionGetQueueStalledMinutes(tr_session const* session);

/** @brief Consider torrent as 'stalled' when it's been inactive for N minutes.
    Stalled torrents are left running but are not counted by `tr_sessionGetQueueSize()`. */
void tr_sessionSetQueueStalledMinutes(tr_session* session, size_t minutes);

/** @return true if torrents idle for over N minutes will be flagged as 'stalled' */
[[nodiscard]] bool tr_sessionGetQueueStalledEnabled(tr_session const* session);

/** @brief Set whether or not to count torrents idle for over N minutes as 'stalled' */
void tr_sessionSetQueueStalledEnabled(tr_session* session, bool enabled);

/** @return true while torrents are running or verifying and any has been
    active recently, where "recently" honors the queue-stalled settings above.
    GUI clients use this to decide whether to inhibit desktop sleep.
    Lock-free and safe to call from any thread. */
[[nodiscard]] bool tr_sessionIsBusy(tr_session const* session);

/** @brief Set a callback that is invoked when the queue starts a torrent */
void tr_sessionSetQueueStartCallback(tr_session* session, tr_session_queue_start_func callback);

// ---

/** @brief Set whether or not to verify data when torrent download is complete */
void tr_sessionSetCompleteVerifyEnabled(tr_session* session, bool enabled);

// ---

/**
 * Load all the torrents in the session's torrent folder.
 * This can be used at startup to kickstart all the torrents from the previous session.
 *
 * @return the number of torrents in the session
 */
size_t tr_sessionLoadTorrents(tr_session* session, tr_torrent_builder* builder);

/**
 * Get pointers to all the torrents in a session.
 */
[[nodiscard]] std::vector<tr_torrent*> tr_sessionGetAllTorrents(tr_session* session);

// ---

[[nodiscard]] std::string tr_sessionGetScript(tr_session const* session, TrScript type);

void tr_sessionSetScript(tr_session* session, TrScript type, std::string_view script_filename);

[[nodiscard]] bool tr_sessionIsScriptEnabled(tr_session const* session, TrScript type);

void tr_sessionSetScriptEnabled(tr_session* session, TrScript type, bool enabled);

/** @} */

// ---

/** @addtogroup Blocklists
    @{ */

/**
 * Specify a range of IPs for Transmission to block.
 *
 * Filename must be an uncompressed ascii file.
 *
 * libtransmission does not keep a handle to `filename`
 * after this call returns, so the caller is free to
 * keep or delete `filename` as it wishes.
 * libtransmission makes its own copy of the file
 * massaged into a binary format easier to search.
 *
 * The caller only needs to invoke this when the blocklist
 * has changed.
 */
[[nodiscard]] std::optional<size_t> tr_blocklistSetContent(tr_session* session, std::string_view content_filename);

[[nodiscard]] size_t tr_blocklistGetRuleCount(tr_session const* session);

[[nodiscard]] bool tr_blocklistExists(tr_session const* session);

[[nodiscard]] bool tr_blocklistIsEnabled(tr_session const* session);

void tr_blocklistSetEnabled(tr_session* session, bool is_enabled);

[[nodiscard]] std::string tr_blocklistGetURL(tr_session const* session);

/** @brief The blocklist that gets updated when an RPC client
           invokes the "blocklist_update" method */
void tr_blocklistSetURL(tr_session* session, std::string_view url);

/**
 * Download the session's blocklist URL, decompress it (gzip, tar, zip, or
 * plain text are all handled transparently), install it, and report the
 * outcome.
 *
 * `on_done` is invoked exactly once, on the session thread, with the outcome of
 * the update that installs a list: if a newer tr_blocklistUpdate() takes over
 * before this one completes, `on_done` waits for that one instead. It is not
 * invoked at all if tr_blocklistUpdateCancel() is called first.
 * If the session closes first, `on_done` gets a DownloadError.
 */
void tr_blocklistUpdate(tr_session* session, tr_list_update_func on_done);

/** @brief Abandon an in-flight tr_blocklistUpdate(): its callback won't fire. */
void tr_blocklistUpdateCancel(tr_session* session);

/** @brief When the blocklist was last successfully updated (its file's mtime),
           or 0 if no blocklist has been installed yet. */
[[nodiscard]] time_t tr_blocklistGetMTime(tr_session const* session);

/** @brief Whether the blocklist is periodically re-downloaded on its own. */
[[nodiscard]] bool tr_blocklistUpdatesEnabled(tr_session const* session);

void tr_blocklistSetUpdatesEnabled(tr_session* session, bool enabled);

/**
 * Instantiating tr_torrents and wrangling torrent file metadata
 *
 * 1. Torrent metadata is handled in the `tr_torrent_metadata` class.
 *
 * 2. Torrents should be instantiated using a torrent builder (`tr_torrent_builder`).
 * Calling one of its `set_metainfo*()` methods is required.
 * Other settings, e.g. torrent priority, are optional.
 * When ready, pass the builder object to `tr_torrentNew()`.
 */

/**
 * Instantiate a single torrent.
 *
 * Returns a pointer to the torrent on success, or nullptr on failure.
 *
 * @param builder               the builder struct
 * @param setme_duplicate_of If the torrent couldn't be created because it's a duplicate,
 *                           this is set to point to the original torrent.
 */
[[nodiscard]] tr_torrent* tr_torrentNew(tr_torrent_builder* builder, tr_torrent** setme_duplicate_of);

/** @} */

// --- Torrents

/** @addtogroup tr_torrent Torrents
    @{ */

/**
 * @brief Removes our torrent and .resume files for this torrent
 * @param delete_flag also delete the torrent's local data,
 *                    using the remove func given to `tr_sessionInit()`
 */
void tr_torrentRemove(tr_torrent* tor, bool delete_flag);

/** @brief Start a torrent */
void tr_torrentStart(tr_torrent* torrent);

/** @brief Stop (pause) a torrent */
void tr_torrentStop(tr_torrent* torrent);

/**
 * @brief Rename a file or directory in a torrent.
 *
 * @param tor           the torrent whose path will be renamed
 * @param oldpath       the path to the file or folder that will be renamed
 * @param newname       the file or folder's new name
 * @param callback      the callback invoked when the renaming finishes, or nullptr
 *
 * As a special case, renaming the root file in a torrent will also
 * update tr_torrentName().
 *
 * EXAMPLES
 *
 *   Consider a tr_torrent where its
 *   tr_torrentFile(tor, 0).name is "frobnitz-linux/checksum" and
 *   tr_torrentFile(tor, 1).name is "frobnitz-linux/frobnitz.iso".
 *
 *   1. tr_torrentRenamePath(tor, "frobnitz-linux", "foo") will rename
 *      the "frotbnitz-linux" folder as "foo", and update both
 *      tr_torrentName(tor) and tr_torrentFile(tor, *).name.
 *
 *   2. tr_torrentRenamePath(tor, "frobnitz-linux/checksum", "foo") will
 *      rename the "frobnitz-linux/checksum" file as "foo" and update
 *      files[0].name to "frobnitz-linux/foo".
 *
 * RETURN
 *
 *   Changing the torrent's internal fields requires a session thread lock,
 *   so this function returns asynchronously to avoid blocking. If you don't
 *   want to be notified when the function has finished, you can pass nullptr
 *   as the callback arg.
 *
 *   On success, the callback's error argument will be 0.
 *
 *   If oldpath can't be found in files[*].name, or if newname is already
 *   in files[*].name, or contains a directory separator, or is nullptr, "",
 *   ".", or "..", the error argument will be EINVAL.
 *
 *   If the path exists on disk but can't be renamed, the callback's `error`
 *   argument will hold the system's code and message from the rename. The
 *   code is errno on POSIX and GetLastError() on Windows.
 */
void tr_torrentRenamePath(
    tr_torrent* tor,
    std::string_view oldpath,
    std::string_view newname,
    tr_torrent_rename_done_func callback);

/**
 * @brief Tell transmission where to find this torrent's local data.
 *
 * if `move_from_old_path` is `true`, the torrent's incompleteDir
 * will be clobbered s.t. additional files being added will be saved
 * to the torrent's downloadDir.
 */
void tr_torrentSetLocation(tr_torrent* torrent, std::string_view location, bool move_from_old_path, int volatile* setme_state);

[[nodiscard]] uint64_t tr_torrentGetBytesLeftToAllocate(tr_torrent const* torrent);

/**
 * @brief Returns this torrent's unique ID.
 *
 * IDs are fast lookup keys, but are not persistent between sessions.
 * If you need that, use `tr_torrentView().hash_string`.
 */
[[nodiscard]] tr_torrent_id_t tr_torrentId(tr_torrent const* torrent);

[[nodiscard]] tr_torrent* tr_torrentFindFromId(tr_session* session, tr_torrent_id_t id);

[[nodiscard]] tr_torrent* tr_torrentFindFromMetainfo(tr_session* session, tr_torrent_metainfo const* metainfo);

[[nodiscard]] tr_torrent* tr_torrentFindFromMagnetLink(tr_session* session, std::string_view magnet_link);

/**
 * @brief Set metainfo if possible.
 * @return True if given metainfo was set.
 *
 */
[[nodiscard]] bool tr_torrentSetMetainfoFromFile(
    tr_torrent* torrent,
    tr_torrent_metainfo const* metainfo,
    char const* filename);

/**
 * @return this torrent's name.
 */
[[nodiscard]] std::string tr_torrentName(tr_torrent const* tor);

/**
 * @brief find the location of a torrent's file by looking with and without
 *        the ".part" suffix, looking in downloadDir and incompleteDir, etc.
 * @return the path of this file, or an empty string if no file exists yet.
 * @param tor the torrent whose file we're looking for
 * @param file_num the fileIndex, in [0...tr_torrentFileCount())
 */
[[nodiscard]] std::string tr_torrentFindFile(tr_torrent const* tor, tr_file_index_t file_num);

// --- Torrent speed limits

[[nodiscard]] size_t tr_torrentGetSpeedLimit_KBps(tr_torrent const* tor, tr_direction dir);
void tr_torrentSetSpeedLimit_KBps(tr_torrent* tor, tr_direction dir, size_t limit_kbyps);

[[nodiscard]] bool tr_torrentUsesSpeedLimit(tr_torrent const* tor, tr_direction dir);
void tr_torrentUseSpeedLimit(tr_torrent* tor, tr_direction dir, bool enabled);

[[nodiscard]] bool tr_torrentUsesSessionLimits(tr_torrent const* tor);
void tr_torrentUseSessionLimits(tr_torrent* tor, bool enabled);

// --- Ratio Limits

[[nodiscard]] tr_ratiolimit tr_torrentGetRatioMode(tr_torrent const* tor);
void tr_torrentSetRatioMode(tr_torrent* tor, tr_ratiolimit mode);

[[nodiscard]] double tr_torrentGetRatioLimit(tr_torrent const* tor);
void tr_torrentSetRatioLimit(tr_torrent* tor, double desired_ratio);

[[nodiscard]] bool tr_torrentGetSeedRatio(tr_torrent const* tor, double* ratio);

// --- Idle Time Limits

[[nodiscard]] tr_idlelimit tr_torrentGetIdleMode(tr_torrent const* tor);
void tr_torrentSetIdleMode(tr_torrent* tor, tr_idlelimit mode);

[[nodiscard]] uint16_t tr_torrentGetIdleLimit(tr_torrent const* tor);
void tr_torrentSetIdleLimit(tr_torrent* tor, uint16_t idle_minutes);

// --- Peer Limits

[[nodiscard]] uint16_t tr_torrentGetPeerLimit(tr_torrent const* tor);
void tr_torrentSetPeerLimit(tr_torrent* tor, uint16_t max_connected_peers);

// --- File Priorities

/**
 * @brief Set a batch of files to a particular priority.
 *
 * @param priority must be one of TR_PRI_NORMAL, _HIGH, or _LOW
 */
void tr_torrentSetFilePriorities(tr_torrent* torrent, std::span<tr_file_index_t const> files, tr_priority_t priority);

/** @brief Set a batch of files to be downloaded or not. */
void tr_torrentSetFileDLs(tr_torrent* tor, std::span<tr_file_index_t const> files, bool wanted);

/**
 * Returns the torrent's download directory.
 */
[[nodiscard]] std::string tr_torrentGetDownloadDir(tr_torrent const* torrent);

/* Raw function to change the torrent's downloadDir field.
   This should only be used by libtransmission or to bootstrap
   a newly-instantiated tr_torrent object. */
void tr_torrentSetDownloadDir(tr_torrent* torrent, std::string_view path);

/**
 * Returns the directory that the torrent's file names are relative to.
 *
 * Without an incomplete dir, this is the download dir.
 * Otherwise it is whichever of the two held the first file found on disk
 * when libtransmission last looked, or the incomplete dir if none was found.
 */
[[nodiscard]] std::string tr_torrentGetCurrentDir(tr_torrent const* tor);

/**
 * Returns a the magnet link to the torrent.
 */
[[nodiscard]] std::string tr_torrentGetMagnetLink(tr_torrent const* tor);

// ---

/**
 * Returns a string listing its tracker's announce URLs.
 * One URL per line, with a blank line between tiers.
 *
 * NOTE: this only includes the trackers included in the torrent and,
 * along with `tr_torrentSetTrackerList()`, is intended for import/export
 * and user editing. It does *not* include the "default trackers" that
 * are applied to all public torrents. If you want a full display of all
 * trackers, use `tr_torrentTracker()` and `tr_torrentTrackerCount()`
 */
[[nodiscard]] std::string tr_torrentGetTrackerList(tr_torrent const* tor);

/**
 * Sets a torrent's tracker list from a list of announce URLs with one
 * URL per line and a blank line between tiers.
 *
 * This updates both the `torrent` object's tracker list
 * and the metainfo file in `tr_sessionGetConfigDir()`'s torrent subdirectory.
 */
[[nodiscard]] bool tr_torrentSetTrackerList(tr_torrent* tor, std::string_view txt);

// ---

/**
 * Register to be notified whenever a torrent's "completeness"
 * changes. This will be called, for example, when a torrent
 * finishes downloading and changes from `TR_LEECH` to
 * either `TR_SEED` or `TR_PARTIAL_SEED`.
 *
 * callback is invoked FROM LIBTRANSMISSION'S THREAD!
 * This means callback must be fast (to avoid blocking peers),
 * shouldn't call libtransmission functions (to avoid deadlock),
 * and shouldn't modify client-level memory without using a mutex!
 *
 * @see `tr_completeness`
 */
void tr_sessionSetCompletenessCallback(tr_session* session, tr_torrent_completeness_func callback);

/**
 * Register to be notified whenever a torrent changes from
 * having incomplete metadata to having complete metadata.
 * This happens when a magnet link finishes downloading
 * metadata from its peers.
 */
void tr_sessionSetMetadataCallback(tr_session* session, tr_session_metadata_func callback);

/**
 * Register to be notified whenever a torrent's ratio limit
 * has been hit. This will be called when the torrent's
 * ul/dl ratio has met or exceeded the designated ratio limit.
 *
 * Has the same restrictions as `tr_sessionSetCompletenessCallback`
 */
void tr_sessionSetRatioLimitHitCallback(tr_session* session, tr_session_ratio_limit_hit_func callback);

/**
 * Register to be notified whenever a torrent's idle limit
 * has been hit. This will be called when the seeding torrent's
 * idle time has met or exceeded the designated idle limit.
 *
 * Has the same restrictions as `tr_sessionSetCompletenessCallback`
 */
void tr_sessionSetIdleLimitHitCallback(tr_session* session, tr_session_idle_limit_hit_func callback);

/**
 * MANUAL ANNOUNCE
 *
 * Trackers usually set an announce interval of 15 or 30 minutes.
 * Users can send one-time announce requests that override this
 * interval by calling `tr_torrentManualUpdate()`.
 *
 * The wait interval for `tr_torrentManualUpdate()` is much smaller.
 * You can test whether or not a manual update is possible
 * (for example, to desensitize the button) by calling
 * `tr_torrentCanManualUpdate()`.
 */

void tr_torrentManualUpdate(tr_torrent* torrent);

[[nodiscard]] bool tr_torrentCanManualUpdate(tr_torrent const* torrent);

[[nodiscard]] std::vector<tr_peer_stat> tr_torrentPeers(tr_torrent const* torrent);

// Passes `torrent`'s peer stats to `callback` on libtransmission's thread,
// or an empty vector if the torrent is gone by then.
// Called from another thread, it runs after any work already queued there.
// Has the same restrictions as `tr_sessionSetCompletenessCallback`.
void tr_torrentPeersAsync(tr_torrent* torrent, tr_torrent_peers_func callback);

// --- tr_tracker_stat

[[nodiscard]] struct tr_tracker_view tr_torrentTracker(tr_torrent const* torrent, size_t i);

/**
 * Count all the trackers (both active and backup) this torrent is using.
 *
 * NOTE: this is for a status display only and may include trackers from
 * the default tracker list if this is a public torrent. If you want a
 * list of trackers the  user can edit, see `tr_torrentGetTrackerList()`.
 */
[[nodiscard]] size_t tr_torrentTrackerCount(tr_torrent const* torrent);

[[nodiscard]] tr_file_view tr_torrentFile(tr_torrent const* torrent, tr_file_index_t file);

[[nodiscard]] size_t tr_torrentFileCount(tr_torrent const* torrent);

[[nodiscard]] std::string_view tr_torrentPrimaryMimeType(tr_torrent const* torrent);

[[nodiscard]] struct tr_webseed_view tr_torrentWebseed(tr_torrent const* torrent, size_t nth);

[[nodiscard]] size_t tr_torrentWebseedCount(tr_torrent const* torrent);

[[nodiscard]] struct tr_torrent_view tr_torrentView(tr_torrent const* tor);

/*
 * Get the filename of Transmission's internal copy of the torrent file.
 */
[[nodiscard]] std::string tr_torrentFilename(tr_torrent const* tor);

/**
 * Use this to draw an advanced progress bar which is 'size' pixels
 * wide. Fills 'tab' which you must have allocated: each byte is set
 * to either -1 if we have the piece, otherwise it is set to the number
 * of connected peers who have the piece.
 */
void tr_torrentAvailability(tr_torrent const* torrent, std::span<int8_t> tab);

void tr_torrentAmountFinished(tr_torrent const* torrent, std::span<float> tab);

/**
 * Queue a torrent for verification.
 */
void tr_torrentVerify(tr_torrent* torrent);

[[nodiscard]] bool tr_torrentHasMetadata(tr_torrent const* tor);

// Return a `tr_stat` structure with updated information on the torrent.
// This is typically called by the GUI clients every
// second or so to get a new snapshot of the torrent's status.
[[nodiscard]] tr_stat tr_torrentStat(tr_torrent* torrent);

// Batch version of tr_torrentStat().
// Prefer calling this over calling the single-torrent version in a loop.
[[nodiscard]] std::vector<tr_stat> tr_torrentStat(std::span<tr_torrent* const> torrents);

// Stats every torrent on libtransmission's thread after any work already
// queued there, e.g. the stop queued by tr_torrentStop(), then passes the
// results to `callback` on that thread.
// Has the same restrictions as `tr_sessionSetCompletenessCallback`.
void tr_torrentStatAsync(tr_session* session, tr_torrent_stats_func callback);
