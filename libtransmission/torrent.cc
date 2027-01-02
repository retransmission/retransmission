// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cerrno> // ECANCELED, EINVAL, EIO
#include <cstddef> // size_t
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>

#include "libtransmission/transmission.h"

#include "libtransmission/announcer.h"
#include "libtransmission/bandwidth.h"
#include "libtransmission/block-data.h"
#include "libtransmission/completion.h"
#include "libtransmission/crypto-utils.h" // for tr_rand_obj(), tr_sha1()
#include "libtransmission/error.h"
#include "libtransmission/file-utils.h"
#include "libtransmission/file.h"
#include "libtransmission/log.h"
#include "libtransmission/magnet-metainfo.h"
#include "libtransmission/peer-common.h"
#include "libtransmission/peer-mgr.h"
#include "libtransmission/profile.h"
#include "libtransmission/resume.h"
#include "libtransmission/session.h"
#include "libtransmission/storage-descriptor.h"
#include "libtransmission/string-utils.h"
#include "libtransmission/subprocess.h"
#include "libtransmission/torrent-builder.h"
#include "libtransmission/torrent-magnet.h"
#include "libtransmission/torrent-metainfo.h"
#include "libtransmission/torrent.h"
#include "libtransmission/tr-assert.h"
#include "libtransmission/tr-strbuf.h"
#include "libtransmission/types.h"
#include "libtransmission/utils.h"
#include "libtransmission/verify.h"
#include "libtransmission/version.h"
#include "libtransmission/web-utils.h"

struct tr_torrent_builder;

using namespace std::literals;
using namespace tr::Values;

#define tr_return_if_fail(expr) \
    do { \
        if (expr) [[likely]] { \
        } else { \
            tr_logAddWarn(#expr); \
            return; \
        } \
    } while (0)
#define tr_return_val_if_fail(expr, val) \
    do { \
        if (expr) [[likely]] { \
        } else { \
            tr_logAddWarn(#expr); \
            return val; \
        } \
    } while (0)

namespace
{
// Runs `work(tor)` in the session thread, or `on_gone()` if the torrent is freed before then.
// The queued work holds the torrent's id, not `tor`.
// A removal queued ahead of it may free the torrent first.
// Called from the session thread, it runs the work before returning.
template<typename Work, typename OnGone>
void run_in_session_thread_by_id(tr_torrent& tor, Work&& work, OnGone&& on_gone)
{
    tor.session->run_in_session_thread([session = tor.session,
                                        tor_id = tor.id(),
                                        work = std::forward<Work>(work),
                                        on_gone = std::forward<OnGone>(on_gone)] mutable {
        // Other threads add torrents under the session lock.
        auto* const torrent = [session, tor_id] {
            auto const lock = session->unique_lock();
            return session->torrents().get(tor_id);
        }();
        if (torrent == nullptr) {
            on_gone();
            return;
        }

        std::invoke(work, torrent);
    });
}

template<typename Work>
void run_in_session_thread_by_id(tr_torrent& tor, Work&& work)
{
    run_in_session_thread_by_id(tor, std::forward<Work>(work), [] {});
}
} // namespace

// ---

void tr_torrent::Error::set_tracker_warning(tr::shared_string announce_url, std::string_view errmsg)
{
    if (is_local_error()) {
        return;
    }

    announce_url_ = std::move(announce_url);
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::TrackerWarning;
}

void tr_torrent::Error::set_tracker_error(tr::shared_string announce_url, std::string_view errmsg)
{
    if (is_local_error()) {
        return;
    }

    announce_url_ = std::move(announce_url);
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::TrackerError;
}

void tr_torrent::Error::set_local_error(std::string_view errmsg)
{
    announce_url_.clear();
    errmsg_.assign(errmsg);
    error_type_ = tr_stat::Error::LocalError;
}

void tr_torrent::Error::clear() noexcept
{
    announce_url_.clear();
    errmsg_.clear();
    error_type_ = tr_stat::Error::Ok;
}

void tr_torrent::Error::clear_if_tracker() noexcept
{
    if (is_tracker()) {
        clear();
    }
}

// ---

std::string tr_torrentName(tr_torrent const* tor)
{
    return tor != nullptr ? tor->name() : ""s;
}

tr_torrent_id_t tr_torrentId(tr_torrent const* tor)
{
    return tor != nullptr ? tor->id() : -1;
}

tr_torrent* tr_torrentFindFromId(tr_session* session, tr_torrent_id_t id)
{
    return session != nullptr ? session->torrents().get(id) : nullptr;
}

tr_torrent* tr_torrentFindFromMetainfo(tr_session* session, tr_torrent_metainfo const* metainfo)
{
    if (session == nullptr || metainfo == nullptr) {
        return nullptr;
    }

    return session->torrents().get(metainfo->info_hash());
}

tr_torrent* tr_torrentFindFromMagnetLink(tr_session* session, std::string_view const magnet_link)
{
    return session->torrents().get(magnet_link);
}

bool tr_torrentSetMetainfoFromFile(tr_torrent* tor, tr_torrent_metainfo const* metainfo, char const* filename)
{
    tr_return_val_if_fail(tr_isTorrent(tor), false);

    auto const lock = tor->unique_lock();
    if (tor->has_metainfo()) {
        return false;
    }

    auto error = tr_error{};
    tor->use_metainfo_from_file(metainfo, filename, &error);
    if (error) {
        tor->error().set_local_error(
            fmt::format(
                fmt::runtime(_("Couldn't use metainfo from '{path}' for '{magnet}': {error} ({error_code})")),
                fmt::arg("path", filename),
                fmt::arg("magnet", tor->magnet()),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
        return false;
    }

    return true;
}

// ---

namespace
{
[[nodiscard]] bool did_files_disappear(tr_torrent* tor, std::optional<bool> has_any_local_data = {})
{
    // nothing to lose before we have any of it
    if (tor->has_total() == 0U) {
        return false;
    }

    return !(has_any_local_data ? *has_any_local_data : tor->has_any_local_data());
}

bool set_local_error_if_files_disappeared(tr_torrent* tor, std::optional<bool> has_any_local_data = {})
{
    auto const files_disappeared = did_files_disappear(tor, has_any_local_data);

    if (files_disappeared) {
        tr_logAddTraceTor(tor, "[LAZY] uh oh, the files disappeared");
        tor->error().set_local_error(
            _("No data found! Ensure your drives are connected or use \"Set Location\". "
              "To re-download, use \"Verify Local Data\" and start the torrent afterwards."));
    }

    return files_disappeared;
}

/* returns true if the seed ratio applies --
 * it applies if the torrent's a seed AND it has a seed ratio set */
[[nodiscard]] bool tr_torrentGetSeedRatioBytes(tr_torrent const* tor, uint64_t* setme_left, uint64_t* setme_goal)
{
    bool seed_ratio_applies = false;

    TR_ASSERT(tr_isTorrent(tor));

    if (auto const seed_ratio = tor->effective_seed_ratio(); seed_ratio) {
        auto const uploaded = tor->bytes_uploaded_.ever();
        auto const baseline = tor->size_when_done();
        auto const goal = static_cast<uint64_t>(static_cast<double>(baseline) * *seed_ratio);

        if (setme_left != nullptr) {
            *setme_left = goal > uploaded ? goal - uploaded : 0;
        }

        if (setme_goal != nullptr) {
            *setme_goal = goal;
        }

        seed_ratio_applies = tor->is_done();
    }

    return seed_ratio_applies;
}

[[nodiscard]] bool tr_torrentIsSeedRatioDone(tr_torrent const* tor)
{
    auto bytes_left = uint64_t{};
    return tr_torrentGetSeedRatioBytes(tor, &bytes_left, nullptr) && bytes_left == 0;
}
} // namespace

// --- PER-TORRENT UL / DL SPEEDS

void tr_torrentSetSpeedLimit_KBps(tr_torrent* const tor, tr_direction const dir, size_t const limit_kbyps)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_speed_limit(dir, Speed{ limit_kbyps, Speed::Units::KByps });
}

size_t tr_torrentGetSpeedLimit_KBps(tr_torrent const* const tor, tr_direction const dir)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return static_cast<size_t>(tor->speed_limit(dir).count(Speed::Units::KByps));
}

void tr_torrentUseSpeedLimit(tr_torrent* const tor, tr_direction const dir, bool const enabled)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->use_speed_limit(dir, enabled);
}

bool tr_torrentUsesSpeedLimit(tr_torrent const* const tor, tr_direction const dir)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->uses_speed_limit(dir);
}

void tr_torrentUseSessionLimits(tr_torrent* const tor, bool const enabled)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->use_session_limits(enabled);
}

bool tr_torrentUsesSessionLimits(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->uses_session_limits();
}

// --- Download Ratio

void tr_torrentSetRatioMode(tr_torrent* const tor, tr_ratiolimit mode)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_seed_ratio_mode(mode);
}

tr_ratiolimit tr_torrentGetRatioMode(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->seed_ratio_mode();
}

void tr_torrentSetRatioLimit(tr_torrent* const tor, double desired_ratio)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_seed_ratio(desired_ratio);
}

double tr_torrentGetRatioLimit(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->seed_ratio();
}

bool tr_torrentGetSeedRatio(tr_torrent const* const tor, double* ratio)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const val = tor->effective_seed_ratio();

    if (ratio != nullptr && val) {
        *ratio = *val;
    }

    return val.has_value();
}

// ---

void tr_torrentSetIdleMode(tr_torrent* const tor, tr_idlelimit mode)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_idle_limit_mode(mode);
}

tr_idlelimit tr_torrentGetIdleMode(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->idle_limit_mode();
}

void tr_torrentSetIdleLimit(tr_torrent* const tor, uint16_t idle_minutes)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_idle_limit_minutes(idle_minutes);
}

uint16_t tr_torrentGetIdleLimit(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->idle_limit_minutes();
}

namespace
{
namespace script_helpers
{
[[nodiscard]] std::string build_labels_string(tr_labels_t const& labels)
{
    auto buf = std::stringstream{};

    for (auto it = std::begin(labels), end = std::end(labels); it != end;) {
        buf << it->sv();

        if (++it != end) {
            buf << ',';
        }
    }

    return buf.str();
}

[[nodiscard]] std::string buildTrackersString(tr_torrent const* tor)
{
    auto buf = std::stringstream{};

    for (size_t i = 0, n = tr_torrentTrackerCount(tor); i < n; ++i) {
        buf << tr_torrentTracker(tor, i).host_and_port;

        if (i < n) {
            buf << ',';
        }
    }

    return buf.str();
}

void torrentCallScript(tr_torrent const* tor, std::string const& script)
{
    if (std::empty(script)) {
        return;
    }

    auto const now = tr_time();

    auto torrent_dir = tr_pathbuf{ tor->current_dir().sv() };
    tr_sys_path_native_separators(std::data(torrent_dir));

    auto const cmd = std::to_array<char const*>({ script.c_str(), nullptr });

    auto const id_str = std::to_string(tr_torrentId(tor));
    auto const labels_str = build_labels_string(tor->labels());
    auto const trackers_str = buildTrackersString(tor);
    auto const bytes_downloaded_str = std::to_string(tor->bytes_downloaded_.ever());
    auto const localtime_str = fmt::format("{:%a %b %d %T %Y%n}", *std::localtime(&now));
    auto const priority_str = std::to_string(tor->get_priority());

    auto const env = std::map<std::string_view, std::string_view>{
        { "TR_APP_VERSION"sv, SHORT_VERSION_STRING },
        { "TR_TIME_LOCALTIME"sv, localtime_str },
        { "TR_TORRENT_BYTES_DOWNLOADED"sv, bytes_downloaded_str },
        { "TR_TORRENT_DIR"sv, torrent_dir.c_str() },
        { "TR_TORRENT_HASH"sv, tor->info_hash_string() },
        { "TR_TORRENT_ID"sv, id_str },
        { "TR_TORRENT_LABELS"sv, labels_str },
        { "TR_TORRENT_NAME"sv, tor->name() },
        { "TR_TORRENT_PRIORITY"sv, priority_str },
        { "TR_TORRENT_TRACKERS"sv, trackers_str },
    };

    tr_logAddInfoTor(tor, fmt::format("Calling script '{path}'", fmt::arg("path", script)));

    auto error = tr_error{};
    if (!tr_spawn_async(std::data(cmd), env, TR_IF_WIN32("\\", "/"), &error)) {
        tr_logAddWarnTor(
            tor,
            fmt::format(
                "Couldn't call script '{path}': {error} ({error_code})",
                fmt::arg("path", script),
                fmt::arg("error", error.message()),
                fmt::arg("error_code", error.code())));
    }
}
} // namespace script_helpers

void callScriptIfEnabled(tr_torrent const* tor, TrScript type)
{
    using namespace script_helpers;

    auto const* session = tor->session;

    if (tr_sessionIsScriptEnabled(session, type)) {
        torrentCallScript(tor, session->script(type));
    }
}

} // namespace

// ---

void tr_torrent::stop_if_seed_limit_reached()
{
    if (!is_running() || is_stopping_ || !is_done()) {
        return;
    }

    /* if we're seeding and reach our seed ratio limit, stop the torrent */
    if (tr_torrentIsSeedRatioDone(this)) {
        tr_logAddInfoTor(this, "Seed ratio reached; pausing torrent");
        stop_soon();
        session->onRatioLimitHit(id());
    }
    /* if we're seeding and reach our inactivity limit, stop the torrent */
    else if (auto const secs_left = idle_seconds_left(tr_time()); secs_left && *secs_left <= time_t{}) {
        tr_logAddInfoTor(this, "Seeding idle limit reached; pausing torrent");

        stop_soon();
        finished_seeding_by_idle_ = true;
        session->onIdleLimitHit(id());
    }

    if (is_stopping_) {
        callScriptIfEnabled(this, TR_SCRIPT_ON_TORRENT_DONE_SEEDING);
    }
}

// --- Queue

void tr_torrentSetQueuePosition(tr_torrent* tor, size_t queue_position)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_queue_position(queue_position);
}

void tr_torrent::queue_move_top(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(std::views::reverse(torrents), tr_torrent::CompareQueuePosition);
    for (auto* const tor : torrents) {
        tor->set_queue_position(tr_torrent_queue::MinQueuePosition);
    }
}

void tr_torrent::queue_move_up(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(torrents, tr_torrent::CompareQueuePosition);
    for (auto last_consecutive_pos = tr_torrent_queue::MinQueuePosition; auto* const tor : torrents) {
        if (auto const pos = tor->queue_position(); pos != last_consecutive_pos) {
            tor->set_queue_position(pos - 1U);
        } else {
            ++last_consecutive_pos;
        }
    }
}

void tr_torrent::queue_move_down(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(!torrents_in.empty() && std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(std::views::reverse(torrents), tr_torrent::CompareQueuePosition);
    for (
        auto last_consecutive_pos = torrents.front()->session->torrent_queue().size() - 1U + tr_torrent_queue::MinQueuePosition;
        auto* const tor : torrents) {
        if (auto const pos = tor->queue_position(); pos != last_consecutive_pos) {
            tor->set_queue_position(pos + 1U);
        } else {
            --last_consecutive_pos;
        }
    }
}

void tr_torrent::queue_move_bottom(std::span<tr_torrent* const> const torrents_in)
{
    tr_return_if_fail(std::ranges::all_of(torrents_in, tr_isTorrent));

    auto torrents = std::vector<tr_torrent*>(std::begin(torrents_in), std::end(torrents_in));
    std::ranges::sort(torrents, tr_torrent::CompareQueuePosition);
    for (auto* const tor : torrents) {
        tor->set_queue_position(tr_torrent_queue::MaxQueuePosition);
    }
}

// --- Start, Stop

namespace
{
namespace start_stop_helpers
{
[[nodiscard]] bool torrentShouldQueue(tr_torrent const* const tor)
{
    tr_direction const dir = tor->queue_direction();

    return tor->session->count_queue_free_slots(dir) == 0;
}

void freeTorrent(tr_torrent* tor)
{
    auto const lock = tor->unique_lock();

    TR_ASSERT(!tor->is_running());

    tr_session* session = tor->session;

    tor->doomed_(tor);

    session->announcer_->removeTorrent(tor);

    session->torrents().remove(tor);

    if (!session->isClosing()) {
        session->torrent_queue().remove(tor->id());
    }

    delete tor;
}
} // namespace start_stop_helpers
} // namespace

// has_any_local_data is true or false if we know whether or not local data exists,
// or unset if we don't know and start_in_session_thread() needs to look
void tr_torrent::start(bool bypass_queue, std::optional<bool> has_any_local_data)
{
    using namespace start_stop_helpers;

    auto const lock = unique_lock();

    // a torrent being removed, or a closing session's, stays stopped
    if (is_deleting_ || session->isClosing()) {
        return;
    }

    switch (activity()) {
    case TR_STATUS_SEED:
    case TR_STATUS_DOWNLOAD:
        return; /* already started */

    case TR_STATUS_SEED_WAIT:
    case TR_STATUS_DOWNLOAD_WAIT:
        if (!bypass_queue) {
            return; /* already queued */
        }

        break;

    case TR_STATUS_CHECK:
    case TR_STATUS_CHECK_WAIT:
        /* verifying right now... wait until that's done so
         * we'll know what completeness to use/announce */
        return;

    case TR_STATUS_STOPPED:
        if (!bypass_queue && torrentShouldQueue(this)) {
            set_is_queued();
            return;
        }

        break;
    }

    /* don't allow the torrent to be started if the files disappeared */
    if (has_any_local_data && set_local_error_if_files_disappeared(this, has_any_local_data)) {
        return;
    }

    /* allow finished torrents to be resumed */
    auto undo = StartUndo{ .ratio_mode = {}, .date_started = date_started_ };
    if (tr_torrentIsSeedRatioDone(this)) {
        tr_logAddInfoTor(this, "Restarted manually -- disabling its seed ratio");
        undo.ratio_mode = seed_ratio_mode();
        set_seed_ratio_mode(TR_RATIOLIMIT_UNLIMITED);
    }

    TR_ASSERT(!is_running_); // every running activity() returns early above, keeping add_started_torrent() balanced
    is_running_ = true;
    // Running and idle times count from here, as is_running_ does, though
    // start_in_session_thread() may look for the files before it goes on.
    date_started_ = tr_time();
    ++start_token_;
    session->add_started_torrent();
    set_dirty();
    pending_start_ = PendingStart{ .has_any_local_data = has_any_local_data, .undo = undo };
    run_in_session_thread_by_id(*this, [token = start_token_, has_any_local_data, undo](tr_torrent* const tor) {
        tor->start_in_session_thread(token, has_any_local_data, undo);
    });
}

void tr_torrent::start_in_session_thread(
    uint64_t const token,
    std::optional<bool> const has_any_local_data,
    StartUndo const undo)
{
    using namespace start_stop_helpers;

    TR_ASSERT(session->am_in_session_thread());
    auto const lock = unique_lock();

    // start() queued this from another thread, and a stop has run since,
    // such as a closing session's. That stop wins, as does a later start.
    if (!is_running_ || start_token_ != token) {
        return;
    }

    // The torrent shows as running while the short lane looks for its files.
    if (!has_any_local_data && has_total() > 0U) {
        session->local_data.find_files(
            id(),
            true,
            [session = session, token, undo](tr_torrent_id_t const tor_id, auto const found) {
                if (auto* const tor = session->torrents().get(tor_id); tor != nullptr) {
                    auto const has_data = std::ranges::any_of(found, [](auto const& file) { return file.has_value(); });
                    tor->start_in_session_thread(token, has_data, undo);
                }
            });
        return;
    }

    pending_start_.reset();

    // Undo start(), which would have refused, had it known.
    if (set_local_error_if_files_disappeared(this, has_any_local_data)) {
        is_running_ = false;
        session->remove_started_torrent();
        if (undo.ratio_mode) {
            set_seed_ratio_mode(*undo.ratio_mode);
        }
        date_started_ = undo.date_started;
        mark_changed();
        return;
    }

    // We are after `torrentStart` and before announcing to trackers/peers,
    // so now is the best time to create wanted empty files.
    if (has_metainfo()) {
        session->local_data.create_empty_files(id());
    }

    recheck_completeness();
    set_is_queued(false);

    time_t const now = tr_time();

    mark_changed();
    session->set_date_active(now);
    error().clear();
    finished_seeding_by_idle_ = false;

    bytes_uploaded_.start_new_session();
    bytes_downloaded_.start_new_session();
    bytes_corrupt_.start_new_session();
    set_dirty();

    session->announcer_->startTorrent(this);
    lpdAnnounceAt = now;
    started_(this);
}

bool tr_torrent::stop_for_restart()
{
    TR_ASSERT(session->am_in_session_thread());

    if (!is_running()) {
        return false;
    }

    // stop_now() clears both
    auto const was_stopping = is_stopping();
    auto const pending_start = pending_start_;

    stop_now();
    if (was_stopping) {
        return false;
    }

    pending_start_ = pending_start;
    return true;
}

void tr_torrent::start_after_restart()
{
    TR_ASSERT(session->am_in_session_thread());
    TR_ASSERT(!is_running());

    auto const pending_start = std::exchange(pending_start_, {});

    // tr_torrentRemove() sets this on its caller's thread, at any time.
    // Don't announce a torrent that its queued removal is about to stop.
    if (is_deleting_) {
        return;
    }

    // start() would re-check the queue and local data and, for a torrent
    // that has just reached its seed ratio, disable the ratio limit. This
    // torrent was running a moment ago, so it keeps its slot and its limits.
    is_running_ = true;
    date_started_ = tr_time();
    ++start_token_; // a file search from an earlier start() must not start it again
    session->add_started_torrent();
    set_dirty();

    if (pending_start) {
        // the stop came before start() had checked for missing files
        pending_start_ = pending_start;
        start_in_session_thread(start_token_, pending_start->has_any_local_data, pending_start->undo);
    } else {
        // that check passed, so the files count as present without a search
        start_in_session_thread(start_token_, true, StartUndo{});
    }
}

void tr_torrent::stop_now()
{
    TR_ASSERT(session->am_in_session_thread());
    auto const lock = unique_lock();

    auto const now = tr_time();
    seconds_downloading_before_current_start_ = seconds_downloading(now);
    seconds_seeding_before_current_start_ = seconds_seeding(now);

    // guarded: stop_now() is also called on torrents that are not running
    if (is_running_) {
        session->remove_started_torrent();
    }

    is_running_ = false;
    is_stopping_ = false;
    pending_start_.reset();
    mark_changed();

    if (!session->isClosing()) {
        tr_logAddInfoTor(this, "Pausing torrent");
    }

    cancel_verify();

    stopped_(this);
    // Cancel pending lazy piece checks after peers disconnect so an in-flight
    // check can't enqueue a read behind the close barrier and reopen a file.
    cancel_piece_checks();
    session->announcer_->stopTorrent(this);

    // Close files and save the resume file once in-flight writes and any
    // piece hashes they trigger have settled, so those hashes can use
    // retained block buffers and no newly opened fd is left behind.
    // The times above changed without marking the torrent dirty.
    set_dirty();
    pending_stop_close_ = true;
    if (!std::empty(blocks_pending_write_)) {
        session->local_data.end_write_hold();
    }
    maybe_finish_stop_close();

    set_is_queued(false);
}

void tr_torrent::maybe_finish_stop_close()
{
    if (!pending_stop_close_ || is_running_ || is_deleting_) {
        return;
    }

    // stop_now() ends any verify before arming the close, and a new
    // verify disarms it.
    TR_ASSERT(verify_state_ == VerifyState::None);

    if (!std::empty(blocks_pending_write_) || !std::empty(hash_tokens_)) {
        return;
    }

    pending_stop_close_ = false;
    session->local_data.close_torrent(id(), [session = this->session](tr_torrent_id_t const tor_id) {
        if (auto* const tor = session->torrents().get(tor_id); tor != nullptr && !tor->is_deleting_) {
            tor->save_resume_file();
        }
    });
}

void tr_torrentRemoveInSessionThread(tr_torrent* const tor, bool const delete_flag)
{
    auto const lock = tor->unique_lock();

    // The first request's keep-or-delete choice stands.
    if (tor->removal_queued_) {
        return;
    }
    tor->removal_queued_ = true;
    tor->session->torrents().mark_removed(tor->id(), tr_time());

    tor->stop_now();

    // Free the torrent once its disk IO has drained.
    auto free_torrent = [session = tor->session](tr_torrent_id_t const tor_id) {
        if (auto* const torrent = session->torrents().get(tor_id); torrent != nullptr) {
            tr_torrentFreeInSessionThread(torrent);
        }
    };

    if (delete_flag && tor->has_metainfo()) {
        tor->session->local_data.remove(
            tor->id(),
            tor->session->remove_func,
            [session = tor->session, free_torrent](tr_torrent_id_t const tor_id, tr_error const& error) {
                if (auto const* const torrent = session->torrents().get(tor_id); torrent != nullptr && error) {
                    tr_logAddWarnTor(
                        torrent,
                        fmt::format(
                            "Couldn't remove all torrent files: {error} ({error_code})",
                            fmt::arg("error", error.message()),
                            fmt::arg("error_code", error.code())));
                }

                free_torrent(tor_id);
            });
        return;
    }

    tor->session->local_data.close_torrent(tor->id(), std::move(free_torrent));
}

void tr_torrentStop(tr_torrent* tor)
{
    if (!tr_isTorrent(tor)) {
        return;
    }

    auto const lock = tor->unique_lock();

    tor->start_when_stable_ = false;
    run_in_session_thread_by_id(*tor, &tr_torrent::stop_now);
}

void tr_torrentRemove(tr_torrent* const tor, bool const delete_flag)
{
    using namespace start_stop_helpers;

    tr_return_if_fail(tr_isTorrent(tor));

    tor->is_deleting_ = true;

    run_in_session_thread_by_id(*tor, [delete_flag](tr_torrent* const torrent) {
        tr_torrentRemoveInSessionThread(torrent, delete_flag);
    });
}

void tr_torrentFreeInSessionThread(tr_torrent* tor)
{
    using namespace start_stop_helpers;

    TR_ASSERT(tr_isTorrent(tor));
    TR_ASSERT(tor->session->am_in_session_thread());

    if (!tor->session->isClosing()) {
        tr_logAddInfoTor(tor, "Removing torrent");
    }

    // A removal or a closing session stopped the torrent first.
    TR_ASSERT(!tor->is_running());

    if (tor->is_deleting_) {
        // The config dir's files belong to the session that holds it.
        if (tor->session->mayWriteConfigDir()) {
            tr_torrent_metainfo::remove_file(tor->session->torrentDir(), tor->name(), tor->info_hash_string(), ".torrent"sv);
            tr_torrent_metainfo::remove_file(tor->session->torrentDir(), tor->name(), tor->info_hash_string(), ".magnet"sv);
            tr_torrent_metainfo::remove_file(tor->session->resumeDir(), tor->name(), tor->info_hash_string(), ".resume"sv);
        }
    } else {
        // The close's stop saved it once its writes landed. Save what
        // changed since, such as a piece hashed after that save.
        tor->save_resume_file();
    }

    freeTorrent(tor);
}

// ---

void tr_torrent::on_metainfo_updated()
{
    completion_ = tr_completion{ this, &block_info() };
    fpm_ = std::empty(metainfo_) ? tr_file_piece_map::empty_shared() : std::make_shared<tr_file_piece_map const>(metainfo_);
    file_mtimes_.resize(file_count());
    file_priorities_ = tr_file_priorities{ fpm_.get() };
    files_wanted_ = tr_files_wanted{ fpm_.get() };
    checked_pieces_ = tr_bitfield{ static_cast<size_t>(piece_count()) };
    blocks_pending_write_.clear();
    blocks_awaiting_hash_.clear();
    cancel_piece_checks();
    invalidate_storage_descriptor();
}

void tr_torrent::on_metainfo_completed()
{
    // Potentially, we are in `tr_torrent::init`,
    // and we don't want any file created before `tr_torrent::start`
    // so we Verify but we don't Create files.
    queue_verify(VerifyReason::NewTorrent, true);
}

namespace
{
// Applies what the caller set on the builder and returns the resume fields it covered,
// so that tr_resume::load() can leave those alone.
[[nodiscard]] tr_resume::fields_t apply_builder(
    tr_torrent* const tor,
    tr_torrent::ResumeHelper& helper,
    tr_resume::fields_t const fields,
    tr_torrent_builder const& builder)
{
    auto ret = tr_resume::fields_t{};

    if ((fields & tr_resume::Run) != 0) {
        if (auto const val = builder.paused(); val) {
            helper.load_start_when_stable(!*val);
            ret |= tr_resume::Run;
        }
    }

    if ((fields & tr_resume::MaxPeers) != 0) {
        if (auto const val = builder.peer_limit(); val) {
            tor->set_peer_limit(*val);
            ret |= tr_resume::MaxPeers;
        }
    }

    if ((fields & tr_resume::DownloadDir) != 0) {
        if (auto const& val = builder.download_dir(); !std::empty(val)) {
            helper.load_download_dir(val);
            ret |= tr_resume::DownloadDir;
        }
    }

    if ((fields & tr_resume::SequentialDownload) != 0) {
        if (auto const val = builder.sequential_download(); val) {
            tor->set_sequential_download(*val);
            ret |= tr_resume::SequentialDownload;
        }
    }

    if ((fields & tr_resume::SequentialDownloadFromPiece) != 0) {
        if (auto const val = builder.sequential_download_from_piece(); val) {
            tor->set_sequential_download_from_piece(*val);
            ret |= tr_resume::SequentialDownloadFromPiece;
        }
    }

    return ret;
}
} // namespace

tr_torrent::tr_torrent(tr_torrent_metainfo&& tm)
    : metainfo_{ std::move(tm) }
    , completion_{ this, &metainfo_.block_info() }
    , announce_key_{ tr_rand_obj<tr_announce_key_t>() }
{
}

void tr_torrent::init(tr_torrent_builder const& builder)
{
    session = builder.session();
    TR_ASSERT(session != nullptr);
    auto const lock = unique_lock();

    auto const now_sec = tr_time();

    on_metainfo_updated();

    if (tr_sessionIsIncompleteDirEnabled(session)) {
        auto const& dir = builder.incomplete_dir();
        incomplete_dir_ = !std::empty(dir) ? dir : session->incompleteDir();
    }

    bandwidth().set_parent(&session->top_bandwidth_);
    bandwidth().set_priority(builder.bandwidth_priority());
    error().clear();
    finished_seeding_by_idle_ = false;

    set_labels(builder.labels());

    session->addTorrent(this);

    TR_ASSERT(bytes_downloaded_.during_this_session() == 0U);
    TR_ASSERT(bytes_uploaded_.during_this_session() == 0);

    mark_changed();

    // these are defaults that will be overwritten by the resume file
    date_added_ = now_sec;
    download_dir_ = session->downloadDir();
    start_when_stable_ = !session->shouldPauseAddedTorrents();
    set_sequential_download(session->sequential_download());

    auto const file_path = store_file();
    auto const& source_filename = builder.source_filename();
    // A file that Transmission 3.00 named is the stored file once it's renamed.
    auto const migrated = session->mayWriteConfigDir() &&
        source_filename == metainfo_.legacy_torrent_file(session->torrentDir()) &&
        tr_torrent_metainfo::migrate_file(session->torrentDir(), name(), info_hash_string(), ".torrent"sv);
    auto const from_stored_file = source_filename == file_path || migrated;

    tr_resume::fields_t loaded = {};
    auto resume_helper = ResumeHelper{ *this };

    {
        // tr_resume::load() calls a lot of setters
        // that set things as dirty, but... these settings being loaded are
        // the same ones that would be saved back again, so don't let them
        // affect the 'is dirty' flag.
        auto const was_dirty = is_dirty();
        // another default for the resume file to overwrite; it sits inside this guard because it dirties the torrent
        set_peer_limit(static_cast<uint16_t>(session->peerLimitPerTorrent()));

        // Settings arrive in three layers, each overwriting the one before it:
        // the session defaults above, then what the caller asked for, then the
        // resume file for whatever the caller left unset.
        auto const from_builder = apply_builder(this, resume_helper, tr_resume::All, builder);
        loaded = from_builder | tr_resume::load(this, resume_helper, tr_resume::All & ~from_builder);
        set_dirty(was_dirty);
    }

    completeness_ = completion_.status();

    builder.init_torrent_priorities(*this);
    builder.init_torrent_wanted(*this);

    // A torrent loaded with its progress picks its dir once check_files_at_startup() has looked.
    auto const check_files = (loaded & tr_resume::Progress) != 0;
    refresh_current_dir(check_files ? std::optional{ tr::shared_string{} } : std::nullopt);

    if ((loaded & tr_resume::Speedlimit) == 0) {
        use_speed_limit(tr_direction::Up, false);
        set_speed_limit(tr_direction::Up, session->speed_limit(tr_direction::Up));
        use_speed_limit(tr_direction::Down, false);
        set_speed_limit(tr_direction::Down, session->speed_limit(tr_direction::Down));
        tr_torrentUseSessionLimits(this, true);
    }

    if ((loaded & tr_resume::Ratiolimit) == 0) {
        set_seed_ratio_mode(TR_RATIOLIMIT_GLOBAL);
        set_seed_ratio(session->desiredRatio());
    }

    if ((loaded & tr_resume::Idlelimit) == 0) {
        set_idle_limit_mode(TR_IDLELIMIT_GLOBAL);
        set_idle_limit_minutes(session->idleLimitMinutes());
    }

    // if we don't have a local .torrent or .magnet file already,
    // assume the torrent is new.
    // A builder that read the stored file has already shown that it exists.
    bool const is_new_torrent = !from_stored_file && !tr_sys_path_exists(file_path);

    if (is_new_torrent) {
        session->add_recent_download_dir(download_dir_.sv());
    }

    // The copy lands in the config dir, so leave it to the session that holds the dir.
    // is_new_torrent still stands. It describes the torrent, not what this session may write.
    if (is_new_torrent && session->mayWriteConfigDir()) {
        auto error = tr_error{};

        if (has_metainfo()) // torrent file
        {
            has_torrent_file_ = builder.save(file_path, &error);
        } else // magnet link
        {
            auto const magnet_link = magnet();
            tr_file_save(file_path, magnet_link, &error);
        }

        if (error) {
            this->error().set_local_error(
                fmt::format(
                    fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                    fmt::arg("path", file_path),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));
        }
    }

    // The stored file is the one parsed, so its piece hashes are where the metainfo says.
    if (from_stored_file && session->mayWriteConfigDir()) {
        has_torrent_file_ = has_metainfo();
    }

    // The builder parsed no piece hashes. A seed reads them from its
    // .torrent file when a piece check or a verify first asks.
    if (has_metainfo() && !(has_torrent_file_ && has_all())) {
        metainfo_.set_piece_hashes(metainfo_.piece_hashes_in(builder.contents()));
    }

    torrent_announcer = session->announcer_->addTorrent(this, &tr_torrent::on_tracker_response);

    auto const has_metainfo = this->has_metainfo();
    auto const bypass_queue = !has_metainfo; // to fetch metainfo from peers
    auto const start_if_stable = [bypass_queue](tr_torrent* const tor, std::optional<bool> const has_any_local_data) {
        if (tor->start_when_stable_) {
            tor->start(bypass_queue, has_any_local_data);
        } else {
            set_local_error_if_files_disappeared(tor, has_any_local_data);
        }
    };

    // A new torrent's verify decides its start.
    if (is_new_torrent && has_metainfo) {
        if (check_files) {
            check_files_at_startup({});
        }
        on_metainfo_completed();
    } else if (check_files) {
        check_files_at_startup(start_if_stable);
    } else {
        start_if_stable(this, {});
    }

    // A kill interrupted this torrent's completion move, so finish it once loading is done.
    // That's up to the session that holds the config dir.
    if (completion_move_pending_ && is_done() && session->mayWriteConfigDir()) {
        session->queue_session_thread([session = this->session, tor_id = id()] {
            auto const session_lock = session->unique_lock();
            if (auto* const tor = session->torrents().get(tor_id);
                tor != nullptr && !tor->is_deleting_ && tor->completion_move_pending_ && tor->is_done()) {
                tor->finish_completion(false, false, true);
            }
        });
    } else {
        completion_move_pending_ = false;
    }

    // Recover from the bug reported at https://github.com/transmission/transmission/issues/6899
    if (is_done() && date_done_ == time_t{}) {
        date_done_ = now_sec;
    }
}

void tr_torrent::set_metainfo(tr_torrent_metainfo tm)
{
    TR_ASSERT(!has_metainfo());
    metainfo_ = std::move(tm);
    has_torrent_file_ = session->mayWriteConfigDir(); // callers that may write it saved it
    on_metainfo_updated();

    got_metainfo_(this);
    session->onMetadataCompleted(id());
    set_dirty();
    mark_edited();

    // init() already refreshes regular torrents; magnets can only search after receiving metainfo.
    refresh_current_dir();
    on_metainfo_completed();
    this->on_announce_list_changed();
}

tr_torrent* tr_torrentNew(tr_torrent_builder* builder, tr_torrent** setme_duplicate_of)
{
    TR_ASSERT(builder != nullptr);
    auto* const session = builder->session();
    TR_ASSERT(session != nullptr);

    // is the metainfo valid?
    auto metainfo = builder->steal_metainfo();
    if (std::empty(metainfo.info_hash_string())) {
        return nullptr;
    }

    // is it a duplicate?
    if (auto* const duplicate_of = session->torrents().get(metainfo.info_hash()); duplicate_of != nullptr) {
        if (setme_duplicate_of != nullptr) {
            *setme_duplicate_of = duplicate_of;
        }

        return nullptr;
    }

    auto* const tor = new tr_torrent{ std::move(metainfo) };
    tor->init(*builder);
    return tor;
}

// --- Location

void tr_torrent::set_location_in_session_thread(
    std::function<std::string()> get_path,
    bool const move_from_old_path,
    int volatile* setme_state,
    bool const clear_killed_move,
    std::function<void(tr_torrent_id_t, tr_error const&)> on_finished)
{
    TR_ASSERT(session->am_in_session_thread());
    auto const lock = unique_lock();

    auto on_placed = [session = this->session, move_from_old_path](tr_torrent_id_t const tor_id, std::string_view const path) {
        auto* const tor = session->torrents().get(tor_id);
        if (tor == nullptr || std::empty(path)) {
            return;
        }

        if (move_from_old_path) {
            // set_download_dir() then makes `path` the current dir
            tor->incomplete_dir_.clear();
        }

        // tell the torrent where the files are
        tor->set_download_dir(path);
        session->add_recent_relocate_dir(path);

        // Saved before the old location is cleared, so a restart always finds the files.
        tor->save_resume_file();
    };

    // Analyzer false positive: the std::function moved into `on_done` still owns the closure.
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    auto on_done = [session = this->session, setme_state, on_finished = std::move(on_finished)](
                       tr_torrent_id_t const tor_id,
                       std::string_view const path,
                       tr_error const& error) {
        if (auto* const tor = session->torrents().get(tor_id); tor != nullptr && error) {
            tor->error().set_local_error(
                fmt::format(
                    fmt::runtime(_("Couldn't move torrent files to '{path}': {error} ({error_code})")),
                    fmt::arg("path", path),
                    fmt::arg("error", error.message()),
                    fmt::arg("error_code", error.code())));
            tr_torrentStop(tor);
        }

        if (setme_state != nullptr) {
            *setme_state = error ? TR_LOC_ERROR : TR_LOC_DONE;
        }

        if (on_finished) {
            on_finished(tor_id, error);
        }
    };

    if (!move_from_old_path) {
        // Cancel in-flight lazy checks against the old directory so their
        // results cannot mark pieces checked or queue reads for the new one.
        cancel_piece_checks();

        // The files already live at the new path, but changing the dirs
        // still changes where ops resolve their paths. Wait for the
        // ops in flight like any other storage change, and let the
        // now-stale fds close with them.
        session->local_data.close_torrent(
            id(),
            [get_path = std::move(get_path), on_placed = std::move(on_placed), on_done = std::move(on_done)](
                tr_torrent_id_t const tor_id) {
                auto const dir = get_path();
                on_placed(tor_id, dir);
                on_done(tor_id, dir, {});
            });

        // A verify under way checked other files than these. Start it over.
        // It waits behind the barrier above, so it sees the new dirs.
        if (verify_state_ != VerifyState::None) {
            tr_torrentVerify(this);
        }
        return;
    }

    if (setme_state != nullptr) {
        *setme_state = TR_LOC_MOVING;
    }

    auto target = [get_path = std::move(get_path), clear_killed_move] {
        return tr::LocalData::MoveTarget{ .parent = get_path(), .clear_killed_move = clear_killed_move };
    };

    // A verify under way carries on at the new location: the move keeps the bytes.
    session->local_data.move(
        id(),
        { .parent = std::move(target), .on_placed = std::move(on_placed), .on_done = std::move(on_done) });
}

small::max_size_vector<std::string_view, 2> tr_torrent::search_paths() const
{
    return tr::search_paths(download_dir().sv(), incomplete_dir().sv());
}

void tr_torrent::set_location(std::string_view location, bool move_from_old_path, int volatile* setme_state)
{
    if (setme_state != nullptr) {
        *setme_state = TR_LOC_MOVING;
    }

    run_in_session_thread_by_id(
        *this,
        [loc = std::string(location), move_from_old_path, setme_state](tr_torrent* const tor) {
            tor->set_location_in_session_thread([loc] { return loc; }, move_from_old_path, setme_state);
            // Analyzer false positive: the std::function moved into the move's barrier still owns the closure.
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        },
        [setme_state] {
            if (setme_state != nullptr) {
                *setme_state = TR_LOC_ERROR;
            }
        });
}

void tr_torrentSetLocation(
    tr_torrent* tor,
    std::string_view const location,
    bool const move_from_old_path,
    int volatile* setme_state)
{
    tr_return_if_fail(tr_isTorrent(tor));
    tr_return_if_fail(!location.empty());

    tor->set_location(location, move_from_old_path, setme_state);
}

std::optional<tr_torrent_files::FoundFile> tr_torrent::find_file(tr_file_index_t file_index) const
{
    return files().find(file_index, search_paths());
}

std::shared_ptr<tr::StorageDescriptor const> tr_torrent::storage_descriptor() const
{
    auto const lock = unique_lock();

    if (!storage_descriptor_) {
        storage_descriptor_ = std::make_shared<tr::StorageDescriptor const>(
            tr::StorageDescriptor{ .id = id(),
                                   .block_info = block_info(),
                                   .files = metainfo_.shared_files(),
                                   .fpm = fpm_,
                                   .files_wanted = files_wanted_.wanted_files(),
                                   .name = std::string{ std::string_view{ name() } },
                                   .download_dir = download_dir(),
                                   .incomplete_dir = incomplete_dir(),
                                   .current_dir = current_dir(),
                                   .preallocation = session->preallocationMode(),
                                   .partial_file_naming = session->isIncompleteFileNamingEnabled() });
    }

    return storage_descriptor_;
}

void tr_torrent::invalidate_storage_descriptor()
{
    auto const lock = unique_lock();
    storage_descriptor_.reset();
}

bool tr_torrent::has_any_local_data() const
{
    return files().has_any_local_data(search_paths());
}

void tr_torrentSetDownloadDir(tr_torrent* tor, std::string_view const path)
{
    tr_return_if_fail(tr_isTorrent(tor));

    auto const lock = tor->unique_lock();
    if (tor->download_dir() != path) {
        tor->set_download_dir(path, true);
    }
}

std::string tr_torrentGetDownloadDir(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), "");

    return std::string{ tor->download_dir().sv() };
}

std::string tr_torrentGetCurrentDir(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), "");

    return std::string{ tor->current_dir().sv() };
}

void tr_torrentChangeMyPort(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (tor->is_running()) {
        tr_announcerChangeMyPort(tor);
    }
}

// ---

namespace
{
namespace manual_update_helpers
{
void torrentManualUpdateImpl(tr_torrent* const tor)
{
    TR_ASSERT(tr_isTorrent(tor));

    if (tor->is_running()) {
        tr_announcerManualAnnounce(tor);
    }
}
} // namespace manual_update_helpers
} // namespace

void tr_torrentManualUpdate(tr_torrent* tor)
{
    using namespace manual_update_helpers;

    tr_return_if_fail(tr_isTorrent(tor));

    run_in_session_thread_by_id(*tor, torrentManualUpdateImpl);
}

bool tr_torrentCanManualUpdate(tr_torrent const* tor)
{
    return tr_isTorrent(tor) && tor->is_running() && tr_announcerCanManualAnnounce(tor);
}

// ---

tr_stat tr_torrent::stats() const
{
    static auto constexpr IsStalled = [](tr_torrent const* const tor, std::optional<time_t> idle_secs) {
        return tor->session->queueStalledEnabled() &&
            idle_secs > static_cast<time_t>(tor->session->queueStalledMinutes() * 60U);
    };

    auto const lock = unique_lock();

    auto const now_msec = tr_time_msec();
    auto const now_sec = tr_time();

    auto const swarm_stats = this->swarm != nullptr ? tr_swarmGetStats(this->swarm) : tr_swarm_stats{};
    auto const activity = this->activity();
    auto const idle_seconds = this->idle_seconds(now_sec);

    auto stats = tr_stat{};

    stats.id = this->id();
    stats.activity = activity;
    stats.error = this->error().error_type();
    stats.queue_position = queue_position();
    stats.idle_secs = idle_seconds ? *idle_seconds : time_t{ -1 };
    stats.is_stalled = IsStalled(this, idle_seconds);
    stats.error_string = this->error().errmsg();

    stats.peers_connected = swarm_stats.peer_count;
    stats.peers_sending_to_us = swarm_stats.active_peer_count[static_cast<uint8_t>(tr_direction::Down)];
    stats.peers_getting_from_us = swarm_stats.active_peer_count[static_cast<uint8_t>(tr_direction::Up)];
    stats.webseeds_sending_to_us = swarm_stats.active_webseed_count;

    for (size_t i = 0; i < TR_PEER_FROM_N_TYPES; i++) {
        stats.peers_from[i] = swarm_stats.peer_from_count[i];
        stats.known_peers_from[i] = swarm_stats.known_peer_from_count[i];
    }

    auto const piece_upload_speed = bandwidth().get_piece_speed(now_msec, tr_direction::Up);
    auto const piece_download_speed = bandwidth().get_piece_speed(now_msec, tr_direction::Down);
    stats.piece_upload_speed = piece_upload_speed;
    stats.piece_download_speed = piece_download_speed;

    stats.percent_complete = this->completion_.percent_complete();
    stats.metadata_percent_complete = get_metadata_percent();
    stats.metadata_have = stats.metadata_percent_complete.have();
    stats.metadata_size = stats.metadata_percent_complete.total();

    stats.percent_done = this->completion_.percent_done();
    stats.left_until_done = this->completion_.left_until_done();
    stats.size_when_done = this->completion_.size_when_done();

    stats.recheck_progress = verify_progress().value_or(Percent{});
    stats.checked_bytes = stats.recheck_progress.have();
    stats.activity_date = this->date_active_;
    stats.added_date = this->date_added_;
    stats.done_date = this->date_done_;
    stats.edit_date = this->date_edited_;
    stats.start_date = this->date_started_;
    stats.seconds_seeding = this->seconds_seeding(now_sec);
    stats.seconds_downloading = this->seconds_downloading(now_sec);

    stats.corrupt_ever = this->bytes_corrupt_.ever();
    stats.downloaded_ever = this->bytes_downloaded_.ever();
    stats.uploaded_ever = this->bytes_uploaded_.ever();
    stats.have_valid = this->completion_.has_valid();
    stats.have_unchecked = this->has_total() - stats.have_valid;
    stats.desired_available = tr_peerMgrGetDesiredAvailable(this);

    stats.upload_ratio = Ratio{ stats.uploaded_ever, stats.size_when_done };

    auto seed_ratio_bytes_left = uint64_t{};
    auto seed_ratio_bytes_goal = uint64_t{};
    bool const seed_ratio_applies = tr_torrentGetSeedRatioBytes(this, &seed_ratio_bytes_left, &seed_ratio_bytes_goal);

    // eta, etaIdle
    stats.eta = TR_ETA_NOT_AVAIL;
    stats.eta_idle = TR_ETA_NOT_AVAIL;
    if (activity == TR_STATUS_DOWNLOAD) {
        if (auto const eta_speed_byps = eta_speed_.update(now_msec, piece_download_speed).base_quantity();
            eta_speed_byps == 0U) {
            stats.eta = TR_ETA_UNKNOWN;
        } else if (stats.left_until_done <= stats.desired_available || webseed_count() >= 1U) {
            stats.eta = static_cast<time_t>(stats.left_until_done / eta_speed_byps);
        }
    } else if (activity == TR_STATUS_SEED) {
        auto const eta_speed_byps = eta_speed_.update(now_msec, piece_upload_speed).base_quantity();

        if (seed_ratio_applies) {
            stats.eta = eta_speed_byps == 0U ? TR_ETA_UNKNOWN : static_cast<time_t>(seed_ratio_bytes_left / eta_speed_byps);
        }

        if (eta_speed_byps < 1U) {
            if (auto const secs_left = idle_seconds_left(now_sec); secs_left) {
                stats.eta_idle = *secs_left;
            }
        }
    }

    /* stats.haveValid is here to make sure a torrent isn't marked 'finished'
     * when the user hits "uncheck all" prior to starting the torrent... */
    stats.finished = this->finished_seeding_by_idle_ ||
        (seed_ratio_applies && seed_ratio_bytes_left == 0 && stats.have_valid != 0);

    // the goal counts as reached when the ratio doesn't apply
    if (!seed_ratio_applies || stats.finished) {
        stats.seed_ratio_percent_done = Percent{ seed_ratio_bytes_goal, seed_ratio_bytes_goal };
    } else {
        stats.seed_ratio_percent_done = Percent{ seed_ratio_bytes_goal - seed_ratio_bytes_left, seed_ratio_bytes_goal };
    }

    /* test some of the constraints */
    TR_ASSERT(stats.size_when_done <= this->total_size());
    TR_ASSERT(stats.left_until_done <= stats.size_when_done);
    TR_ASSERT(stats.desired_available <= stats.left_until_done);
    return stats;
}

tr_stat tr_torrentStat(tr_torrent* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->stats();
}

std::vector<tr_stat> tr_torrentStat(std::span<tr_torrent* const> const torrents)
{
    tr_return_val_if_fail(!torrents.empty(), {});
    tr_return_val_if_fail(std::ranges::all_of(torrents, tr_isTorrent), {});

    auto ret = std::vector<tr_stat>{};
    ret.reserve(torrents.size());

    auto const lock = torrents.front()->unique_lock();
    for (auto const tor : torrents) {
        ret.emplace_back(tor->stats());
    }

    return ret;
}

void tr_torrentStatAsync(tr_session* const session, tr_torrent_stats_func callback)
{
    tr_return_if_fail(session != nullptr);
    tr_return_if_fail(callback != nullptr);

    session->queue_session_thread([session, callback = std::move(callback)] {
        auto stats = std::vector<tr_stat>{};
        {
            auto const lock = session->unique_lock();
            if (auto const torrents = session->torrents().get_all(); !std::empty(torrents)) {
                stats = tr_torrentStat(torrents);
            }
        }
        callback(std::move(stats));
    });
}

// ---

tr_file_view tr_torrentFile(tr_torrent const* const tor, tr_file_index_t const file)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const lock = tor->unique_lock();
    auto const& subpath = tor->file_subpath(file);
    auto const priority = tor->file_priority(file);
    auto const wanted = tor->file_is_wanted(file);
    auto const length = tor->file_size(file);
    auto const [begin, end] = tor->piece_span_for_file(file);

    auto const have = tor->is_seed() || length == 0 ? length : tor->count_has_bytes_in_file(file);
    return {
        .name = subpath.c_str(),
        .have = have,
        .length = length,
        .progress = Percent{ have, length },
        .beginPiece = begin,
        .endPiece = end,
        .priority = priority,
        .wanted = wanted,
    };
}

size_t tr_torrentFileCount(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const lock = tor->unique_lock();
    return tor->file_count();
}

tr_webseed_view tr_torrentWebseed(tr_torrent const* tor, size_t nth)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_peerMgrWebseed(tor, nth);
}

size_t tr_torrentWebseedCount(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->webseed_count();
}

tr_tracker_view tr_torrentTracker(tr_torrent const* tor, size_t i)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_announcerTracker(tor, i);
}

size_t tr_torrentTrackerCount(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_announcerTrackerCount(tor);
}

tr_torrent_view tr_torrentView(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const lock = tor->unique_lock();
    return {
        .name = tor->name().c_str(),
        .hash_string = tor->info_hash_string().c_str(),
        .comment = tor->comment().c_str(),
        .creator = tor->creator().c_str(),
        .source = tor->source().c_str(),
        .total_size = tor->total_size(),
        .date_created = tor->date_created(),
        .piece_size = tor->piece_size(),
        .n_pieces = tor->piece_count(),
        .is_private = tor->is_private(),
        .is_folder = tor->is_folder(),
    };
}

std::string tr_torrentFilename(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return std::string{ tor->torrent_file() };
}

// ---

std::vector<tr_peer_stat> tr_torrentPeers(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_peerMgrPeerStats(tor);
}

void tr_torrentPeersAsync(tr_torrent* const tor, tr_torrent_peers_func callback)
{
    tr_return_if_fail(tr_isTorrent(tor));
    tr_return_if_fail(callback != nullptr);

    auto on_gone = [callback] {
        callback({});
    };
    run_in_session_thread_by_id(
        *tor,
        [callback = std::move(callback)](tr_torrent const* const torrent) { callback(tr_torrentPeers(torrent)); },
        std::move(on_gone));
}

std::vector<tr_known_peer_stat> tr_torrentKnownPeers(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tr_peerMgrKnownPeerStats(tor);
}

void tr_torrentAvailability(tr_torrent const* tor, std::span<int8_t> const tab)
{
    tr_return_if_fail(tr_isTorrent(tor));

    if (!tab.empty()) {
        tr_peerMgrTorrentAvailability(tor, tab);
    }
}

void tr_torrentAmountFinished(tr_torrent const* const tor, std::span<float> const tabs)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->amount_done_bins(tabs);
}

// --- Start/Stop Callback

void tr_torrentStart(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    auto const lock = tor->unique_lock();
    tor->start_when_stable_ = true;
    tor->start(false /*bypass_queue*/, {});
}

void tr_torrentStartNow(tr_torrent* tor)
{
    tr_return_if_fail(tr_isTorrent(tor));

    auto const lock = tor->unique_lock();
    tor->start_when_stable_ = true;
    tor->start(true /*bypass_queue*/, {});
}

// ---

// tr_verifier removes it before the torrent is freed.
class tr_torrent::VerifyMediator final : public tr_verifier::Mediator
{
public:
    VerifyMediator(
        tr_torrent* const tor,
        bool const has_local_data,
        std::vector<time_t> mtimes,
        bool const verify_on_completion)
        : tor_{ tor }
        , has_local_data_{ has_local_data }
        , verify_on_completion_{ verify_on_completion }
        , mtimes_{ std::move(mtimes) }
    {
    }

    [[nodiscard]] tr_torrent_id_t id() const override;
    [[nodiscard]] tr_block_info const& block_info() const override;
    [[nodiscard]] tr_byte_span_t file_span(uint64_t byte) const override;

    void prepare(std::function<void(bool)> ready) override;
    void on_verify_started() override;
    void on_piece_hashed(tr_piece_index_t piece, std::optional<tr_sha1_digest_t> const& hash) override;
    void on_verify_done(bool aborted) override;

private:
    tr_torrent* const tor_;
    bool const has_local_data_;
    bool const verify_on_completion_;
    std::vector<time_t> mtimes_;
    std::optional<time_t> time_started_;
};

void tr_torrentVerify(tr_torrent* const torrent_in)
{
    tr_return_if_fail(tr_isTorrent(torrent_in));

    torrent_in->queue_verify(tr_torrent::VerifyReason::Manual);
}

void tr_torrent::queue_verify(VerifyReason const reason, bool const run_added_script)
{
    // A new torrent that looks complete on disk is a seed if its first piece checks out.
    auto const look_for_seed = reason == VerifyReason::NewTorrent && !session->shouldFullyVerifyAddedTorrents();

    // The script is told the torrent's dir, which a lookup queued before
    // this one may still be finding.
    auto const added_script = [run_added_script](tr_torrent* const tor) {
        if (run_added_script) {
            callScriptIfEnabled(tor, TR_SCRIPT_ON_TORRENT_ADDED);
        }
    };

    run_in_session_thread_by_id(*this, [reason, look_for_seed, added_script](tr_torrent* const tor) {
        TR_ASSERT(tor->session->am_in_session_thread());
        auto const lock = tor->unique_lock();

        if (tor->is_deleting_ || tor->session->isClosing()) {
            added_script(tor);
            return;
        }

        tor->cancel_verify();

        if (!tor->has_metainfo()) {
            return;
        }

        auto const was_running = tor->is_running();
        if (was_running) {
            tor->stop_now();
        }
        auto const verify_on_completion = reason == VerifyReason::OnCompletion && was_running;

        tr_logAddTraceTor(tor, "Queued for verification");
        tor->pending_stop_close_ = false;
        tor->set_verify_state(tr_torrent::VerifyState::Queued);
        auto const token = ++tor->verify_token_;
        tor->session->local_data.close_torrent(tor->id());
        tor->session->local_data.find_files(
            tor->id(),
            false,
            [session = tor->session, token, look_for_seed, verify_on_completion, added_script](
                tr_torrent_id_t const id,
                auto const found) {
                auto* const torrent = session->torrents().get(id);
                if (torrent != nullptr) {
                    added_script(torrent);
                }

                if (torrent == nullptr || torrent->is_deleting_ || torrent->verify_token_ != token) {
                    return;
                }

                // every file is there, whole, and unchanged since the torrent was added
                auto looks_complete = look_for_seed && std::size(found) == torrent->file_count();
                for (tr_file_index_t file = 0; looks_complete && file < std::size(found); ++file) {
                    auto const& found_file = found[file];
                    looks_complete = found_file && !found_file->is_partial && found_file->size == torrent->file_size(file) &&
                        found_file->last_modified_at < torrent->date_added_;
                }

                // the files' mtimes from before the check reads them
                auto mtimes = std::vector<time_t>(torrent->file_count());
                for (size_t file = 0, n_files = std::min(std::size(found), std::size(mtimes)); file < n_files; ++file) {
                    mtimes[file] = found[file] ? found[file]->last_modified_at : 0;
                }

                if (looks_complete) {
                    torrent->check_new_seed(token, std::move(mtimes));
                    return;
                }

                auto const has_local_data = std::ranges::any_of(found, [](auto const& file) { return file.has_value(); });
                torrent->start_verifier(has_local_data, std::move(mtimes), verify_on_completion);
            });
    });
}

// Whether `hash` is the hash that `piece` should have.
bool tr_torrent::is_piece_hash(tr_piece_index_t const piece, std::optional<tr_sha1_digest_t> const& hash) const noexcept
{
    auto const& hashes = metainfo_.piece_hashes();
    TR_ASSERT(hashes);
    return hash && hashes && *hash == (*hashes)[piece];
}

// A seed with every piece checked needs no hash until its next verify,
// and a verify needs them all until it ends.
void tr_torrent::maybe_drop_piece_hashes() noexcept
{
    if (has_torrent_file_ && has_all() && checked_pieces_.has_all() && verify_state_ == VerifyState::None) {
        metainfo_.set_piece_hashes({});
    }
}

// Calls `then` once the piece hashes are in memory, or with false if the
// .torrent file that has them can't be read. Maybe before this returns.
void tr_torrent::with_piece_hashes(std::function<void(bool)> then)
{
    if (metainfo_.piece_hashes()) {
        then(true);
        return;
    }

    piece_hashes_waiters_.emplace_back(std::move(then));
    if (std::size(piece_hashes_waiters_) > 1U) {
        return; // already being read
    }

    session->local_data.read_piece_hashes(
        id(),
        torrent_file(),
        info_hash(),
        piece_count(),
        [session = session](tr_torrent_id_t const tor_id, tr_error const& error, auto hashes) {
            auto* const tor = session->torrents().get(tor_id);
            if (tor == nullptr) {
                return;
            }

            auto const ok = hashes != nullptr;
            if (ok) {
                tor->metainfo_.set_piece_hashes(std::move(hashes));
            } else {
                tor->on_piece_hashes_unreadable(error);
            }

            for (auto const& waiter : std::exchange(tor->piece_hashes_waiters_, {})) {
                waiter(ok);
            }
        });
}

// A torrent that can't read its piece hashes can check no piece, so it stops.
void tr_torrent::on_piece_hashes_unreadable(tr_error const& read_error)
{
    error().set_local_error(
        fmt::format(
            fmt::runtime(_("Couldn't read '{path}': {error} ({error_code})")),
            fmt::arg("path", torrent_file()),
            fmt::arg("error", read_error.message()),
            fmt::arg("error_code", read_error.code())));
    start_when_stable_ = false;
    set_dirty();
    set_is_queued(false);
    cancel_piece_checks();

    if (!is_running()) {
        return;
    }

    // On a later turn: a peer reading a piece may be the caller.
    // A verify queued meanwhile, or a stop, changes the token, and whatever
    // comes after it meets the hashes on its own.
    session->queue_session_thread([session = session, tor_id = id(), token = verify_token_] {
        auto const lock = session->unique_lock();
        if (auto* const tor = session->torrents().get(tor_id);
            tor != nullptr && tor->verify_token_ == token && tor->is_running()) {
            tor->stop_now();
        }
    });
}

void tr_torrent::check_new_seed(uint64_t const token, std::vector<time_t> mtimes)
{
    with_piece_hashes([this, token, mtimes = std::move(mtimes)](bool const ok) mutable {
        if (is_deleting_ || verify_token_ != token) {
            return;
        }

        if (!ok) {
            set_verify_state(VerifyState::None);
            return;
        }

        session->local_data.test_piece(
            id(),
            0U,
            [session = session,
             token,
             mtimes = std::move(
                 mtimes)](tr_torrent_id_t const id, tr_piece_index_t const piece, tr_error const&, auto const hash) mutable {
                auto* const tor = session->torrents().get(id);
                if (tor == nullptr || tor->is_deleting_ || tor->verify_token_ != token) {
                    return;
                }

                auto const checked = tor->is_piece_hash(piece, hash);
                tr_logAddTraceTor(tor, fmt::format("tested piece {}, pass=={}", piece, checked));
                tor->mark_changed();
                tor->set_dirty();
                tor->checked_pieces_.set(piece, checked);
                if (!checked) {
                    tor->start_verifier(true, std::move(mtimes));
                    return;
                }

                tor->set_verify_state(VerifyState::None);
                tor->completion_.set_has_all();
                tor->file_mtimes_ = std::move(mtimes);
                tor->recheck_completeness();
                tor->date_done_ = tor->date_added_; // Must be after recheck_completeness()
                session->verify_done_(id);

                if (tor->start_when_stable_) {
                    tor->start(false, true);
                }
            });
    });
}

void tr_torrent::start_verifier(bool const has_local_data, std::vector<time_t> mtimes, bool const verify_on_completion)
{
    if (did_files_disappear(this, has_local_data)) {
        error().set_local_error(
            _("Paused torrent as no data was found! Ensure your drives are connected or use \"Set Location\", "
              "then use \"Verify Local Data\" again. To re-download, start the torrent."));
        start_when_stable_ = false;
    }

    session->verifier().add(
        std::make_unique<VerifyMediator>(this, has_local_data, std::move(mtimes), verify_on_completion),
        get_priority(),
        has_local_data);
}

void tr_torrent::cancel_verify()
{
    ++verify_token_;
    if (verify_state_ == VerifyState::Queued) {
        set_verify_state(VerifyState::None);
        auto pieces = std::vector<tr_piece_index_t>{};
        pieces.reserve(std::size(hash_tokens_));
        for (auto const& [piece, token] : std::exchange(hash_tokens_, {})) {
            TR_ASSERT(is_piece_written(piece));
            pieces.push_back(piece);
        }
        test_pieces(pieces);
    }

    session->verifier().remove(id());
}

void tr_torrent::set_verify_state(VerifyState const state)
{
    TR_ASSERT(state == VerifyState::None || state == VerifyState::Queued || state == VerifyState::Active);

    verify_state_ = state;
    verify_checked_pieces_ = 0;
    mark_changed();
}

tr_torrent_id_t tr_torrent::VerifyMediator::id() const
{
    return tor_->id();
}

tr_block_info const& tr_torrent::VerifyMediator::block_info() const
{
    return tor_->block_info();
}

tr_byte_span_t tr_torrent::VerifyMediator::file_span(uint64_t const byte) const
{
    return tor_->byte_span_for_file(tor_->fpm_->file_offset(byte).index);
}

// A verify compares every piece, so it reads all the hashes first.
void tr_torrent::VerifyMediator::prepare(std::function<void(bool)> ready)
{
    tor_->with_piece_hashes(std::move(ready));
}

void tr_torrent::VerifyMediator::on_verify_started()
{
    tr_logAddDebugTor(tor_, "Verifying torrent");
    time_started_ = tr_time();
    tor_->session->add_verify_job();
    tor_->set_verify_state(VerifyState::Active);

    // the verify decides every piece from what's on disk
    tor_->hash_tokens_.clear();
    tor_->blocks_awaiting_hash_.clear();
    tor_->cancel_piece_checks();
}

void tr_torrent::VerifyMediator::on_piece_hashed(tr_piece_index_t const piece, std::optional<tr_sha1_digest_t> const& hash)
{
    auto const has_piece = tor_->is_piece_hash(piece, hash);
    if (auto const had_piece = tor_->has_piece(piece); !has_piece || !had_piece) {
        tor_->set_has_piece(piece, has_piece);
        tor_->set_dirty();
    }

    tor_->checked_pieces_.set(piece, true);
    tor_->mark_changed();
    tor_->session->set_date_active(tr_time());
    tor_->verify_checked_pieces_ = piece + 1U;
}

void tr_torrent::VerifyMediator::on_verify_done(bool const aborted)
{
    // guarded: aborted jobs may finish without ever having started
    if (time_started_.has_value()) {
        tor_->session->remove_verify_job();

        auto const total_size = tor_->total_size();
        auto const duration_secs = tr_time() - *time_started_;
        tr_logAddDebugTor(
            tor_,
            fmt::format(
                "Verification is done. It took {} seconds to verify {} bytes ({} bytes per second)",
                duration_secs,
                total_size,
                total_size / (1 + duration_secs)));
    }

    tor_->set_verify_state(VerifyState::None);
    tor_->maybe_drop_piece_hashes();

    if (aborted || tor_->is_deleting_) {
        return;
    }

    // every piece is checked against the files as of these mtimes
    tor_->file_mtimes_ = std::move(mtimes_);
    tor_->set_dirty();

    auto finish = [session = tor_->session, verify_on_completion = verify_on_completion_](tr_torrent_id_t const id) {
        auto* const tor = session->torrents().get(id);
        if (tor == nullptr || tor->is_deleting_) {
            return;
        }

        tor->recheck_completeness(verify_on_completion && tor->start_when_stable_);

        session->verify_done_(id);

        if (tor->start_when_stable_) {
            tor->start(false, !tor->checked_pieces_.has_none());
        }
    };

    // With no local data on disk, there are no files to close or rename.
    if (!has_local_data_) {
        tor_->session->local_data.close_torrent(tor_->id(), std::move(finish));
        return;
    }

    auto files_complete = tr_bitfield{ tor_->file_count() };
    for (tr_file_index_t file = 0, n_files = tor_->file_count(); file < n_files; ++file) {
        if (tor_->has_file(file)) {
            files_complete.set(file);
        }
    }

    // Close the files the verify opened and sync their `.part` suffixes off
    // the session thread so a stopped torrent holds no open fds and renames
    // happen after the handles close.
    tor_->session->local_data.close_torrent(tor_->id(), std::move(finish), std::move(files_complete));
}

// ---

void tr_torrent::save_resume_file()
{
    auto lock = unique_lock();

    // Resume files belong to the session that holds the config dir.
    if (!is_dirty() || !session->mayWriteConfigDir()) {
        return;
    }

    set_dirty(false);
    auto helper = ResumeHelper{ *this };
    tr_resume::save(this, helper, std::move(lock));
}

// --- Completeness

namespace
{
namespace completeness_helpers
{
[[nodiscard]] constexpr char const* get_completion_string(int type)
{
    switch (type) {
    case TR_PARTIAL_SEED:
        /* Translators: this is a minor point that's safe to skip over, but FYI:
           "Complete" and "Done" are specific, different terms in Transmission:
           "Complete" means we've downloaded every file in the torrent.
           "Done" means we're done downloading the files we wanted, but NOT all
           that exist */
        return "Done";

    case TR_SEED:
        return "Complete";

    default:
        return "Incomplete";
    }
}
} // namespace completeness_helpers
} // namespace

void tr_torrent::recheck_completeness(bool const verified_on_completion)
{
    using namespace completeness_helpers;

    auto const lock = unique_lock();

    needs_completeness_check_ = false;

    if (auto const new_completeness = completion_.status(); completeness_ != new_completeness) {
        if (new_completeness != TR_LEECH && is_running() && !verified_on_completion &&
            session->shouldFullyVerifyCompleteTorrents()) {
            queue_verify(VerifyReason::OnCompletion);
            return;
        }

        bool const recent_change = bytes_downloaded_.during_this_session() != 0U;
        // Completion verification paused a running torrent before checking completeness.
        bool const was_running = is_running() || verified_on_completion;

        tr_logAddTraceTor(
            this,
            fmt::format(
                "State changed from {} to {}",
                get_completion_string(completeness_),
                get_completion_string(new_completeness)));

        completeness_ = new_completeness;
        ++completeness_token_;

        if (!is_done()) {
            completion_move_pending_ = false;
            session->onTorrentCompletenessChanged(id(), completeness_, was_running);
            set_dirty();
            mark_changed();

            // Clients call this on their own threads too, but
            // peers must be written to from the session thread.
            run_in_session_thread_by_id(*this, [](tr_torrent* const tor) {
                auto const session_lock = tor->unique_lock();
                tor->undone_(tor);
            });
            return;
        }

        maybe_drop_piece_hashes();

        if (recent_change) {
            // https://www.bittorrent.org/beps/bep_0003.html
            // ...and one using completed is sent when the download is complete.
            // No completed is sent if the file was complete when started.
            tr_announcerTorrentCompleted(this);
        }
        date_done_ = tr_time();

        finish_completion(recent_change, was_running);
    }
}

void tr_torrent::finish_completion(bool const recent_change, bool const was_running, bool const after_kill) const
{
    using namespace completeness_helpers;

    // The torrent, or null if a removal is queued or its completeness
    // changed again. A newer completion queues its own done step.
    auto const current = [session = this->session, token = completeness_token_](tr_torrent_id_t const tor_id) -> tr_torrent* {
        auto* const tor = session->torrents().get(tor_id);
        return tor != nullptr && !tor->is_deleting_ && tor->completeness_token_ == token ? tor : nullptr;
    };

    // The rest waits until the files are where they end up.
    // The done script, for one, is told where they are.
    auto finish = [session = this->session, current, recent_change, was_running](tr_torrent_id_t const tor_id) {
        auto const lock = session->unique_lock();
        auto* const tor = current(tor_id);
        if (tor == nullptr) {
            return;
        }

        tor->done_(tor, recent_change);
        session->onTorrentCompletenessChanged(tor_id, tor->completeness_, was_running);
        tor->completion_move_pending_ = false;
        tor->set_dirty();
        tor->mark_changed();
        tor->save_resume_file();
        callScriptIfEnabled(tor, TR_SCRIPT_ON_TORRENT_DONE);
    };

    // Clients call this on their own threads too, but disk ops
    // must be enqueued from the session thread. `finish` runs only
    // once the files reach their final directory (or if no move was
    // needed), so a failed move keeps completion_move_pending_ set
    // and skips the done step.
    session->run_in_session_thread(
        [session = this->session, tor_id = id(), current, after_kill, finish = std::move(finish)] mutable {
            auto const lock = session->unique_lock();
            auto* const tor = current(tor_id);
            if (tor == nullptr) {
                return;
            }

            if (std::empty(tor->incomplete_dir())) {
                session->local_data.close_torrent(tor_id, std::move(finish));
                return;
            }

            tor->completion_move_pending_ = true;
            tor->set_dirty();
            tor->save_resume_file();

            // Decide when the move starts, once the set-locations queued before
            // it have landed. Skip it if one of them took the files elsewhere.
            auto parent = [session, tor_id, current] -> std::string {
                auto const parent_lock = session->unique_lock();
                auto const* const moving = current(tor_id);
                if (moving == nullptr) {
                    return {};
                }

                auto const incomplete = moving->incomplete_dir().sv();
                auto const in_incomplete = moving->current_dir() == incomplete ||
                    (!std::empty(incomplete) && moving->files().has_any_local_data(std::span{ &incomplete, 1U }));
                return in_incomplete ? std::string{ moving->download_dir().sv() } : std::string{};
            };
            tor->set_location_in_session_thread(
                std::move(parent),
                true,
                nullptr,
                after_kill,
                [finish = std::move(finish)](tr_torrent_id_t const id, tr_error const& error) {
                    if (!error) {
                        finish(id);
                    }
                });
            // Analyzer false positive: the std::function moved into the move's barrier still owns the closure.
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
        });
}

// --- File DND

void tr_torrentSetFileDLs(tr_torrent* const tor, std::span<tr_file_index_t const> const files, bool const wanted)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_files_wanted(files, wanted);
}

// ---

void tr_torrent::set_labels(tr_labels_t const& new_labels)
{
    auto const lock = unique_lock();
    labels_.clear();

    for (auto const& label : new_labels) {
        if (std::ranges::find(labels_, label) == std::ranges::end(labels_)) {
            labels_.push_back(label);
        }
    }
    labels_.shrink_to_fit();
    set_dirty();
    mark_edited();
}

// ---

void tr_torrent::set_bandwidth_group(std::string_view group_name)
{
    group_name = tr_strv_strip(group_name);

    auto const lock = this->unique_lock();

    if (std::empty(group_name)) {
        this->bandwidth_group_.clear();
        this->bandwidth().set_parent(&this->session->top_bandwidth_);
    } else {
        this->bandwidth_group_ = group_name;
        this->bandwidth().set_parent(&this->session->getBandwidthGroup(group_name));
    }

    this->set_dirty();
}

// ---

tr_priority_t tr_torrentGetPriority(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->get_priority();
}

void tr_torrentSetPriority(tr_torrent* const tor, tr_priority_t const priority)
{
    tr_return_if_fail(tr_isTorrent(tor));
    tr_return_if_fail(tr_isPriority(priority));

    tor->set_priority(priority);
}

// ---

void tr_torrentSetPeerLimit(tr_torrent* tor, uint16_t max_connected_peers)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_peer_limit(max_connected_peers);
}

uint16_t tr_torrentGetPeerLimit(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->peer_limit();
}

// ---

tr_block_span_t tr_torrent::block_span_for_file(tr_file_index_t const file) const noexcept
{
    auto const [begin_byte, end_byte] = byte_span_for_file(file);

    // N.B. If the last file in the torrent is 0 bytes, and the torrent size is a multiple of block size,
    // then the computed block index will be past-the-end. We handle this with std::min.
    auto const begin_block = std::min(byte_loc(begin_byte).block, block_count() - 1U);

    if (begin_byte >= end_byte) // 0-byte file
    {
        return { .begin = begin_block, .end = begin_block + 1 };
    }

    auto const final_block = byte_loc(end_byte - 1).block;
    auto const end_block = final_block + 1;
    return { .begin = begin_block, .end = end_block };
}

bool tr_torrent::has_file(tr_file_index_t const file) const noexcept
{
    return file_size(file) == 0U || completion_.has_blocks(block_span_for_file(file));
}

// ---

void tr_torrent::set_files_wanted(std::span<tr_file_index_t const> files, bool wanted, bool is_bootstrapping)
{
    auto const lock = unique_lock();

    if (files_wanted_.set(files, wanted)) {
        invalidate_storage_descriptor();
        completion_.invalidate_size_when_done();
        files_wanted_changed_(this, files, wanted);

        if (!is_bootstrapping) {
            if (!wanted) {
                maybe_end_write_hold();
            }
            set_dirty();
            recheck_completeness();
        }
    }
}

// ---

void tr_torrent::set_file_priorities(std::span<tr_file_index_t const> const files, tr_priority_t priority)
{
    auto const lock = unique_lock();

    if (file_priorities_.set(files, priority)) {
        priority_changed_(this, files, priority);
        set_dirty();
        mark_changed();
    }
}

// ---

bool tr_torrent::set_announce_list(std::string_view announce_list_str)
{
    auto ann = tr_announce_list{};
    return ann.parse(announce_list_str) && set_announce_list(std::move(ann));
}

bool tr_torrent::set_announce_list(tr_announce_list announce_list)
{
    auto const lock = unique_lock();

    metainfo_.announce_list() = std::move(announce_list);

    // The stored files belong to the session that holds the config dir,
    // and a torrent without its own .torrent copy must not touch disk.
    if (!session->mayWriteConfigDir() || (has_metainfo() && !has_torrent_file_)) {
        on_announce_list_changed();
        return true;
    }

    // save the changes
    auto save_error = tr_error{};
    auto filename = std::string{};
    auto saved = false;
    if (has_metainfo()) {
        filename = torrent_file();
        saved = metainfo_.save_announce_list(filename, &save_error);
    } else {
        filename = magnet_file();
        saved = tr_file_save(filename, magnet(), &save_error);
    }

    on_announce_list_changed();

    if (!saved) {
        error().set_local_error(
            fmt::format(
                fmt::runtime(_("Couldn't save '{path}': {error} ({error_code})")),
                fmt::arg("path", filename),
                fmt::arg("error", save_error.message()),
                fmt::arg("error_code", save_error.code())));
        return false;
    }

    return true;
}

void tr_torrent::on_announce_list_changed()
{
    // if we had a tracker-related error on this torrent,
    // and that tracker's been removed,
    // then clear the error
    if (auto const& error_url = error_.announce_url(); !std::empty(error_url)) {
        auto const& ann = metainfo().announce_list();
        if (std::ranges::none_of(ann, [error_url](auto const& tracker) { return tracker.announce == error_url; })) {
            error_.clear();
        }
    }

    mark_edited();

    session->announcer_->resetTorrent(this);
}

void tr_torrent::on_tracker_response(tr_tracker_event const* event)
{
    switch (event->type) {
    case tr_tracker_event::Type::Peers:
        tr_logAddTraceTor(this, fmt::format("Got {} peers from tracker", std::size(event->pex)));
        tr_peerMgrAddPex(this, TR_PEER_FROM_TRACKER, event->pex);
        break;

    case tr_tracker_event::Type::Counts:
        if (is_private() && (event->leechers == 0 || event->downloaders == 0)) {
            swarm_is_all_upload_only_(this);
        }

        break;

    case tr_tracker_event::Type::Warning:
        tr_logAddWarnTor(
            this,
            fmt::format(
                "Tracker warning: '{warning}' ({url})",
                fmt::arg("warning", event->text),
                fmt::arg("url", tr_urlTrackerLogName(event->announce_url.sv()))));
        error_.set_tracker_warning(event->announce_url, event->text);
        break;

    case tr_tracker_event::Type::Error:
        error_.set_tracker_error(event->announce_url, event->text);
        break;

    case tr_tracker_event::Type::ErrorClear:
        error_.clear_if_tracker();
        break;
    }
}

bool tr_torrentSetTrackerList(tr_torrent* tor, std::string_view const txt)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->set_announce_list(txt);
}

std::string tr_torrentGetTrackerList(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->announce_list().to_string();
}

// ---

uint64_t tr_torrentGetBytesLeftToAllocate(tr_torrent const* const tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const lock = tor->unique_lock();
    uint64_t bytes_left = 0;

    for (tr_file_index_t i = 0, n = tor->file_count(); i < n; ++i) {
        if (auto const wanted = tor->file_is_wanted(i); !wanted) {
            continue;
        }

        auto const length = tor->file_size(i);
        bytes_left += length;

        auto const found = tor->find_file(i);
        if (found) {
            bytes_left -= found->size;
        }
    }

    return bytes_left;
}

// ---

std::string_view tr_torrent::primary_mime_type() const
{
    return files().primary_mime_type();
}

bool tr_torrent::is_folder() const
{
    auto const n_files = file_count();
    return n_files > 1U || (n_files == 1U && file_subpath(0).contains('/'));
}

// ---

void tr_torrent::on_file_completed(tr_file_index_t const file) const
{
    // Close the file and strip its `.part` suffix off the session thread.
    // The per-file barrier lets IO on the torrent's other files keep flowing,
    // and records the file's mtime only once the handle is closed and renamed.
    session->local_data.close_completed_file(
        id(),
        file,
        [session = this->session, file](tr_torrent_id_t const tor_id, time_t const mtime) {
            auto* const tor = session->torrents().get(tor_id);
            if (tor == nullptr || tor->is_deleting_) {
                return;
            }

            // Now that the file is complete, closed, and renamed, start watching
            // its mtime timestamp for changes to know if we need to reverify pieces.
            tor->file_mtimes_[file] = mtime;
            tor->set_dirty();
        });
}

void tr_torrent::on_piece_completed(tr_piece_index_t const piece)
{
    piece_completed_(this, piece);

    // bookkeeping
    set_needs_completeness_check();

    // Call on_file_completed() for each file this piece completes.
    // This is has_file() without the piece's own blocks, which are all here.
    // The search for a missing block starts just after the piece: when pieces
    // complete in order, the next one is missing, and the search ends there.
    TR_ASSERT(has_piece(piece));
    auto const piece_blocks = block_span_for_piece(piece);
    for (auto [file, file_end] = fpm_->file_span_for_piece(piece); file < file_end; ++file) {
        auto const file_blocks = block_span_for_file(file);
        auto const after = tr_block_span_t{ .begin = std::max(piece_blocks.end, file_blocks.begin), .end = file_blocks.end };
        auto const before = tr_block_span_t{ .begin = file_blocks.begin, .end = std::min(piece_blocks.begin, file_blocks.end) };
        if (file_size(file) == 0U || (completion_.has_blocks(after) && completion_.has_blocks(before))) {
            on_file_completed(file);
        }
    }
}

auto tr_torrent::blocks_awaiting_hash_in(tr_block_span_t const span) const
{
    // Most spans hold none, which the first search shows.
    auto const first = blocks_awaiting_hash_.lower_bound(span.begin);
    auto const last = first == std::end(blocks_awaiting_hash_) || *first >= span.end ?
        first :
        std::lower_bound(first, std::end(blocks_awaiting_hash_), span.end);
    return std::ranges::subrange{ first, last };
}

void tr_torrent::set_has_piece(tr_piece_index_t const piece, bool const has)
{
    completion_.set_has_piece(piece, has);
    if (has || (std::empty(blocks_awaiting_hash_) && std::empty(hash_tokens_) && std::empty(piece_check_waiters_))) {
        return;
    }

    auto const [begin, end] = block_span_for_piece(piece);
    if (begin == end) {
        return;
    }

    auto const held = blocks_awaiting_hash_in({ .begin = begin, .end = end });
    blocks_awaiting_hash_.erase(std::begin(held), std::end(held));

    if (std::empty(hash_tokens_) && std::empty(piece_check_waiters_)) {
        return;
    }

    // Revoking this piece's blocks also invalidates any in-flight hash or lazy
    // check of this piece or a neighbor that shares a straddling boundary block.
    auto const first_piece = block_loc(begin).piece;
    auto const last_piece = block_last_loc(end - 1U).piece;

    auto canceled_waiters = std::vector<OnPieceChecked>{};
    if (!std::empty(piece_check_waiters_)) {
        for (auto affected = first_piece; affected <= last_piece; ++affected) {
            if (auto const it = piece_check_waiters_.find(affected); it != std::end(piece_check_waiters_)) {
                canceled_waiters.insert(
                    std::end(canceled_waiters),
                    std::make_move_iterator(std::begin(it->second.waiters)),
                    std::make_move_iterator(std::end(it->second.waiters)));
                piece_check_waiters_.erase(it);
            }
        }
    }

    auto invalidated = small::vector<tr_piece_index_t, 3U>{};
    if (!std::empty(hash_tokens_)) {
        for (auto affected = first_piece; affected <= last_piece; ++affected) {
            if (hash_tokens_.erase(affected) != 0U) {
                invalidated.push_back(affected);
            }
        }
    }

    for (auto const affected : invalidated) {
        count_written_blocks(block_span_for_piece(affected));
    }
    for (auto const& waiter : canceled_waiters) {
        waiter(tr_error::from_errno(ECANCELED));
    }
    if (!std::empty(invalidated)) {
        maybe_finish_stop_close();
    }
}

void tr_torrent::on_piece_failed(tr_piece_index_t const piece)
{
    tr_logAddDebugTor(this, fmt::format("Piece {}, which was just downloaded, failed its checksum test", piece));

    auto const n = piece_size(piece);
    bytes_corrupt_ += n;
    bytes_downloaded_.reduce(n);

    // Neighbors lose the blocks they share with this piece.
    // Say so first, since set_has_piece() can reject requests for them.
    auto const [begin, end] = block_span_for_piece(piece);
    for (auto i = block_loc(begin).piece, last = block_last_loc(end - 1U).piece; i <= last; ++i) {
        if (has_piece(i)) {
            piece_lost_(this, i);
        }
    }

    // download every block again, held back or not
    set_has_piece(piece, false);
    set_dirty(); // the resume file lists this piece's blocks
    set_needs_completeness_check();
    got_bad_piece_(this, piece);
}

void tr_torrent::test_pieces(std::span<tr_piece_index_t const> const pieces)
{
    // Register every hash before starting any. A hash may finish before
    // its enqueue call returns, and a block the pieces share must still
    // wait for the others.
    auto tokens = small::vector<std::pair<tr_piece_index_t, uint64_t>, 2U>{};
    tokens.reserve(std::size(pieces));
    for (auto const piece : pieces) {
        auto const token = ++next_hash_token_;
        hash_tokens_.insert_or_assign(piece, token);
        tokens.emplace_back(piece, token);
    }

    if (verify_state_ != VerifyState::None) {
        return;
    }

    for (auto const& [piece, token] : tokens) {
        session->local_data.test_piece(
            id(),
            piece,
            [session = this->session,
             token](tr_torrent_id_t const tor_id, tr_piece_index_t const tested, tr_error const&, auto const hash) {
                auto* const tor = session->torrents().get(tor_id);
                if (tor == nullptr || tor->verify_state_ != VerifyState::None) {
                    return;
                }

                // Drop the result unless the piece is still the one we hashed.
                auto const iter = tor->hash_tokens_.find(tested);
                if (iter == std::end(tor->hash_tokens_) || iter->second != token) {
                    return;
                }
                tor->hash_tokens_.erase(iter);

                TR_ASSERT(tor->is_piece_written(tested));
                if (tor->is_piece_hash(tested, hash)) {
                    tor->checked_pieces_.set(tested);
                    tor->count_written_blocks(tor->block_span_for_piece(tested));
                } else {
                    tor->on_piece_failed(tested);
                }

                tor->maybe_finish_stop_close();
            });
    }
}

bool tr_torrent::is_piece_written(tr_piece_index_t const piece) const
{
    // no block is both counted and held
    return completion_.count_missing_blocks_in_piece(piece) == std::size(blocks_awaiting_hash_in(block_span_for_piece(piece)));
}

void tr_torrent::count_written_blocks(tr_block_span_t const span)
{
    if (std::empty(blocks_awaiting_hash_)) {
        return;
    }

    auto const is_hashing = [this](tr_piece_index_t const piece) {
        return hash_tokens_.contains(piece);
    };

    auto ready = small::vector<tr_block_index_t, 4U>{};
    for (auto const block : blocks_awaiting_hash_in(span)) {
        auto const first_piece = block_loc(block).piece;
        auto const last_piece = block_last_loc(block).piece;
        if (!std::ranges::any_of(std::views::iota(first_piece, last_piece + 1U), is_hashing)) {
            ready.push_back(block);
        }
    }

    for (auto const block : ready) {
        if (blocks_awaiting_hash_.erase(block) == 0U) {
            continue;
        }

        completion_.add_block(block);
        set_dirty();

        auto const first_piece = block_loc(block).piece;
        auto const last_piece = block_last_loc(block).piece;
        for (auto piece = first_piece; piece <= last_piece; ++piece) {
            if (has_piece(piece)) {
                on_piece_completed(piece);
            }
        }
    }
}

bool tr_torrent::on_block_received(tr_block_index_t const block)
{
    TR_ASSERT(session->am_in_session_thread());

    if (is_deleting_) {
        return false;
    }

    // Not one of this torrent's blocks, so there is nowhere to store it.
    if (block >= block_count()) {
        return false;
    }

    // A verify scans each piece once, so a block written during one could
    // complete a piece it already scanned, and nothing would hash that piece.
    // Stopping the torrent doesn't stop webseed fetches, so their blocks still land.
    if (verify_state_ != VerifyState::None) {
        bytes_downloaded_.reduce(block_size(block));
        return false;
    }

    // A pending admin op holds back every write enqueued behind it. This
    // block's write would hold write budget that other torrents need for
    // as long as the op takes, so drop the block. No new block is
    // requested meanwhile, but ones requested earlier still arrive.
    if (session->local_data.admin_op_pending(id())) {
        bytes_downloaded_.reduce(block_size(block));
        return false;
    }

    if (has_block_or_pending(block)) {
        tr_logAddDebugTor(this, "we have this block already...");
        bytes_downloaded_.reduce(block_size(block));
        return false;
    }

    return true;
}

void tr_torrent::save_block(tr_block_index_t const block, std::unique_ptr<tr::LocalData::BlockData> data)
{
    TR_ASSERT(session->am_in_session_thread());
    TR_ASSERT(!has_block_or_pending(block));

    blocks_pending_write_.insert(block);

    session->local_data.write(
        id(),
        block_info().byte_span_for_block(block),
        std::move(data),
        [session = this->session, block](tr_torrent_id_t const tor_id, tr_byte_span_t, tr_error const& error) {
            if (auto* const tor = session->torrents().get(tor_id); tor != nullptr) {
                tor->on_block_written(block, error);
            }
        });

    maybe_end_write_hold();
}

void tr_torrent::maybe_end_write_hold()
{
    if (std::empty(blocks_pending_write_) || !session->local_data.has_held_writes()) {
        return;
    }

    if (pending_stop_close_ && !is_running_) {
        session->local_data.end_write_hold();
        return;
    }

    // Check the upper bound before counting bytes in wanted pieces.
    auto const in_flight = uint64_t{ std::size(blocks_pending_write_) + std::size(blocks_awaiting_hash_) } * TrBlockSize;
    auto const left = left_until_done();
    if (left > in_flight) {
        return;
    }

    auto wanted_in_flight = uint64_t{};
    auto const& block_info = this->block_info();
    auto const count_block = [this, &block_info, &wanted_in_flight](tr_block_index_t const block) {
        auto const block_bytes = block_info.byte_span_for_block(block);
        auto const first_piece = block_info.byte_loc(block_bytes.begin).piece;
        auto const last_piece = block_info.byte_loc(block_bytes.end - 1U).piece;
        for (auto piece = first_piece; piece <= last_piece; ++piece) {
            if (piece_is_wanted(piece)) {
                auto const piece_bytes = block_info.byte_span_for_piece(piece);
                auto const begin = std::max(block_bytes.begin, piece_bytes.begin);
                auto const end = std::min(block_bytes.end, piece_bytes.end);
                wanted_in_flight += end - begin;
            }
        }
    };
    for (auto const block : blocks_pending_write_) {
        count_block(block);
        if (wanted_in_flight >= left) {
            session->local_data.end_write_hold();
            return;
        }
    }
    for (auto const block : blocks_awaiting_hash_) {
        count_block(block);
        if (wanted_in_flight >= left) {
            session->local_data.end_write_hold();
            return;
        }
    }
}

void tr_torrent::on_block_written(tr_block_index_t const block, tr_error const& error)
{
    TR_PROFILE_SCOPE("torrent.on_block_written");
    TR_ASSERT(session->am_in_session_thread());

    blocks_pending_write_.erase(block);
    if (std::empty(blocks_pending_write_)) {
        std::unordered_set<tr_block_index_t>{}.swap(blocks_pending_write_); // unlike clear(), frees the buckets
    }

    if (error) {
        // An earlier error, e.g. an unsaved resume file, may have left the torrent running.
        if (!error_.is_local_error() || is_running_) {
            error_.set_local_error(error.message());
            tr_torrentStop(this);
        }
        maybe_finish_stop_close();
        return;
    }

    auto const first_piece = block_loc(block).piece;
    auto const last_piece = block_last_loc(block).piece;

    auto pieces = small::vector<tr_piece_index_t, 2U>{};
    for (auto piece = first_piece; piece <= last_piece; ++piece) {
        auto const missing = completion_.count_missing_blocks_in_piece(piece);
        if (missing > std::size(blocks_awaiting_hash_) + 1U) {
            continue;
        }
        auto const held = missing == 1U ? size_t{} : std::size(blocks_awaiting_hash_in(block_span_for_piece(piece)));
        TR_ASSERT(missing >= held + 1U);
        if (missing == held + 1U) {
            pieces.push_back(piece);
        }
    }

    if (std::empty(pieces)) {
        completion_.add_block(block);
        set_dirty();
    } else {
        // Hold the block back while any piece it completes is hashed.
        blocks_awaiting_hash_.insert(block);
        test_pieces(pieces);
    }
    maybe_finish_stop_close();
}

// ---

std::string tr_torrentFindFile(tr_torrent const* const tor, tr_file_index_t const file_num)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    auto const lock = tor->unique_lock();
    if (auto const found = tor->find_file(file_num); found) {
        return found->filename();
    }

    return {};
}

void tr_torrent::set_download_dir(std::string_view path, bool is_new_torrent)
{
    download_dir_ = path;
    mark_edited();
    set_dirty();
    refresh_current_dir();

    session->add_recent_download_dir(path);

    if (is_new_torrent) {
        queue_verify(VerifyReason::NewTorrent);
    } else if (error_.is_local_error() && !set_local_error_if_files_disappeared(this)) {
        error_.clear();
    }
}

// decide whether we should be looking for files in downloadDir or incompleteDir
void tr_torrent::refresh_current_dir(std::optional<tr::shared_string> const& first_found_dir)
{
    auto dir = tr::shared_string{};
    auto look = false;

    if (std::empty(incomplete_dir())) {
        dir = download_dir();
    } else if (!has_metainfo()) // no files to find
    {
        dir = incomplete_dir();
    } else if (first_found_dir) {
        dir = !first_found_dir->empty() ? *first_found_dir : incomplete_dir();
    } else {
        // where new files go if none is found, until the short lane has looked
        dir = incomplete_dir();
        look = true;
    }

    TR_ASSERT(!std::empty(dir));
    TR_ASSERT(dir == download_dir() || dir == incomplete_dir());

    current_dir_ = std::move(dir);
    invalidate_storage_descriptor();

    auto const token = ++current_dir_token_;
    if (!look) {
        return;
    }

    // The lookup holds back the torrent's other disk ops, so files are created where it says.
    run_in_session_thread_by_id(*this, [token](tr_torrent* const tor) {
        auto const lock = tor->unique_lock();
        if (tor->current_dir_token_ != token) {
            return;
        }

        tor->session->local_data.find_files(
            tor->id(),
            true,
            [session = tor->session, token](tr_torrent_id_t const id, auto const found) {
                auto* const torrent = session->torrents().get(id);
                if (torrent == nullptr || torrent->current_dir_token_ != token || std::empty(found) || !found.back()) {
                    return;
                }

                torrent->refresh_current_dir(tr::shared_string{ found.back()->base });
            });
    });
}

// --- RENAME

namespace
{
namespace rename_helpers
{
[[nodiscard]] bool renameArgsAreValid(tr_torrent const* tor, std::string_view oldpath, std::string_view newname)
{
    if (std::empty(oldpath) || !tr_torrent_files::is_valid_subpath_component(newname)) {
        return false;
    }

    auto const newpath = oldpath.contains('/') ? tr_pathbuf{ tr_sys_path_dirname(oldpath), '/', newname } :
                                                 tr_pathbuf{ newname };

    if (newpath == oldpath) {
        return true;
    }

    auto const newpath_as_dir = tr_pathbuf{ newpath, '/' };
    auto const n_files = tor->file_count();

    for (tr_file_index_t i = 0; i < n_files; ++i) {
        auto const& name = tor->file_subpath(i);
        if (newpath == name || name.starts_with(newpath_as_dir)) {
            return false;
        }
    }

    return true;
}

[[nodiscard]] auto renameFindAffectedFiles(tr_torrent const* tor, std::string_view oldpath)
{
    auto indices = std::vector<tr_file_index_t>{};
    auto const oldpath_as_dir = tr_pathbuf{ oldpath, '/' };
    auto const n_files = tor->file_count();

    for (tr_file_index_t i = 0; i < n_files; ++i) {
        auto const& name = tor->file_subpath(i);
        if (name == oldpath || name.starts_with(oldpath_as_dir)) {
            indices.push_back(i);
        }
    }

    return indices;
}

void renameTorrentFileString(
    tr_torrent_files& files,
    std::string_view oldpath,
    std::string_view newname,
    tr_file_index_t file_index)
{
    auto name = std::string{};
    auto const subpath = std::string_view{ files.path(file_index) };
    auto const oldpath_len = std::size(oldpath);

    if (!oldpath.contains('/')) {
        if (oldpath_len >= std::size(subpath)) {
            name = newname;
        } else {
            name = fmt::format("{:s}/{:s}"sv, newname, subpath.substr(oldpath_len + 1));
        }
    } else {
        auto const tmp = tr_sys_path_dirname(oldpath);

        if (std::empty(tmp)) {
            return;
        }

        if (oldpath_len >= std::size(subpath)) {
            name = fmt::format("{:s}/{:s}"sv, tmp, newname);
        } else {
            name = fmt::format("{:s}/{:s}/{:s}"sv, tmp, newname, subpath.substr(oldpath_len + 1));
        }
    }

    if (subpath != name) {
        files.set_path(file_index, name);
    }
}

} // namespace rename_helpers
} // namespace

tr_error tr_torrent::check_rename(std::string_view const oldpath, std::string_view const newname) const
{
    using namespace rename_helpers;

    if (!renameArgsAreValid(this, oldpath, newname) || std::empty(renameFindAffectedFiles(this, oldpath))) {
        return tr_error::from_errno(EINVAL);
    }

    return {};
}

void tr_torrent::apply_rename(std::string_view const oldpath, std::string_view const newname)
{
    using namespace rename_helpers;

    auto const file_indices = renameFindAffectedFiles(this, oldpath);

    /* update tr_info.files */
    auto renamed = files();
    for (auto const& file_index : file_indices) {
        renameTorrentFileString(renamed, oldpath, newname, file_index);
    }
    set_files(std::move(renamed));

    /* update tr_info.name if user changed the toplevel */
    if (std::size(file_indices) == file_count() && !oldpath.contains('/')) {
        set_name(newname);
    }

    mark_edited();
    set_dirty();

    // A restart must look for the files under their new names.
    save_resume_file();
}

void tr_torrent::rename_path(std::string_view oldpath, std::string_view newname, tr_torrent_rename_done_func&& callback)
{
    auto on_gone = [tor_id = id(), oldpath = std::string(oldpath), newname = std::string(newname), callback] {
        if (callback != nullptr) {
            callback(tor_id, oldpath, newname, tr_error::from_errno(EINVAL));
        }
    };

    run_in_session_thread_by_id(
        *this,
        [oldpath = std::string(oldpath), newname = std::string(newname), cb = std::move(callback)](
            tr_torrent* const tor) mutable {
            auto const lock = tor->unique_lock();
            auto const tor_id = tor->id();

            auto check = [session = tor->session, tor_id, oldpath, newname] {
                auto const* const torrent = session->torrents().get(tor_id);
                return torrent != nullptr ? torrent->check_rename(oldpath, newname) : tr_error::from_errno(EINVAL);
            };

            auto on_rename = [session = tor->session, oldpath, newname, cb = std::move(cb)](
                                 tr_torrent_id_t const id,
                                 tr_error const& error) {
                if (auto* const torrent = session->torrents().get(id); torrent != nullptr) {
                    if (!error) {
                        torrent->apply_rename(oldpath, newname);
                    }
                    torrent->mark_changed();
                }

                if (cb != nullptr) {
                    cb(id, oldpath, newname, error);
                }
            };

            tor->session->local_data.rename(
                tor_id,
                { .oldpath = oldpath, .newname = newname, .check = std::move(check), .on_done = std::move(on_rename) });
        },
        std::move(on_gone));
}

void tr_torrentRenamePath(
    tr_torrent* tor,
    std::string_view const oldpath,
    std::string_view const newname,
    tr_torrent_rename_done_func callback)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->rename_path(oldpath, newname, std::move(callback));
}

// ---

void tr_torrentSetFilePriorities(
    tr_torrent* const tor,
    std::span<tr_file_index_t const> const files,
    tr_priority_t const priority)
{
    tr_return_if_fail(tr_isTorrent(tor));

    tor->set_file_priorities(files, priority);
}

bool tr_torrentHasMetadata(tr_torrent const* tor)
{
    tr_return_val_if_fail(tr_isTorrent(tor), {});

    return tor->has_metainfo();
}

void tr_torrent::mark_edited()
{
    auto const now = tr_time();
    bump_date_edited(now);
    bump_date_changed(now);
}

void tr_torrent::mark_changed()
{
    this->bump_date_changed(tr_time());
}

void tr_torrent::read_piece_data(
    tr_piece_index_t const piece,
    uint32_t const offset,
    uint32_t const length,
    tr::LocalData::OnRead on_read)
{
    TR_ASSERT(piece < this->piece_count());

    auto const span = block_info().byte_span_for_req(piece, offset, length);

    // Most pieces are already checked, and skip building a callback.
    if (is_piece_checked(piece)) {
        session->local_data.read(id(), span, std::move(on_read));
        return;
    }

    check_piece_lazily(
        piece,
        [session = this->session, tor_id = id(), span, on_read = std::move(on_read)](tr_error const& error) mutable {
            if (error) {
                std::move(on_read)(tor_id, span, error, {});
            } else {
                session->local_data.read(tor_id, span, std::move(on_read));
            }
        });
}

void tr_torrent::cancel_piece_checks()
{
    for (auto const& [piece, entry] : std::exchange(piece_check_waiters_, {})) {
        for (auto const& waiter : entry.waiters) {
            waiter(tr_error::from_errno(ECANCELED));
        }
    }
}

void tr_torrent::check_piece_lazily(tr_piece_index_t const piece, OnPieceChecked on_checked)
{
    auto& entry = piece_check_waiters_[piece];
    entry.waiters.emplace_back(std::move(on_checked));
    if (std::size(entry.waiters) > 1U) {
        return; // already being checked
    }

    auto const token = ++next_piece_check_token_;
    entry.token = token;

    with_piece_hashes([this, piece, token](bool const ok) {
        // on_piece_hashes_unreadable() cancels the checks that were waiting
        if (auto const iter = piece_check_waiters_.find(piece);
            !ok || iter == std::end(piece_check_waiters_) || iter->second.token != token) {
            return;
        }

        session->local_data.test_piece(
            id(),
            piece,
            [session = this->session,
             token](tr_torrent_id_t const tor_id, tr_piece_index_t const tested, tr_error const&, auto const hash) {
                if (auto* const tor = session->torrents().get(tor_id); tor != nullptr) {
                    tor->on_piece_checked(tested, token, hash);
                }
            });
    });
}

void tr_torrent::on_piece_checked(
    tr_piece_index_t const piece,
    uint64_t const token,
    std::optional<tr_sha1_digest_t> const& hash)
{
    auto const iter = piece_check_waiters_.find(piece);
    if (iter == std::end(piece_check_waiters_) || iter->second.token != token) {
        return;
    }
    auto const waiters = std::move(iter->second.waiters);
    piece_check_waiters_.erase(iter);

    // a check that wasn't canceled still has the hashes it waited for
    auto const ok = is_piece_hash(piece, hash);
    tr_logAddTraceTor(this, fmt::format("[LAZY] tested piece {}, pass=={}", piece, ok));

    // Record nothing, and send nothing that was asked for, while:
    // - a verify owns checked_pieces_, since the torrent's peers are going
    //   away anyway;
    // - the piece is gone, as when a neighbor's failed hash takes back a
    //   block they share. The hash may have read that block mid-rewrite.
    auto const recorded = verify_state_ == VerifyState::None && has_piece(piece);
    if (recorded) {
        mark_changed();
        set_dirty();
        checked_pieces_.set(piece, ok);
        if (!ok) {
            error().set_local_error(fmt::format("Please Verify Local Data! Piece #{:d} is corrupt.", piece));
        }
        maybe_drop_piece_hashes();
    }

    auto result = tr_error{};
    if (!recorded) {
        result.set_from_errno(ECANCELED);
    } else if (!ok) {
        result.set_from_errno(EIO);
    }
    for (auto const& waiter : waiters) {
        waiter(result);
    }
}

// --- RESUME HELPER

tr_bitfield const& tr_torrent::ResumeHelper::checked_pieces() const noexcept
{
    return tor_.checked_pieces_;
}

// check_files_at_startup() compares these with the files on disk. Until
// then, a save writes back what was loaded.
void tr_torrent::ResumeHelper::load_checked_pieces(tr_bitfield const& checked, time_t const* mtimes /*file_count()*/)
{
    TR_ASSERT(std::size(checked) == tor_.piece_count());
    tor_.checked_pieces_ = checked;
    tor_.file_mtimes_.assign(mtimes, mtimes + tor_.file_count());
}

void tr_torrent::check_files_at_startup(std::function<void(tr_torrent*, bool has_any_local_data)> then)
{
    run_in_session_thread_by_id(*this, [then = std::move(then)](tr_torrent* const tor) {
        auto const lock = tor->unique_lock();
        auto const dir_token = tor->current_dir_token_;
        tor->session->local_data.find_files(
            tor->id(),
            false,
            [session = tor->session, then, dir_token](tr_torrent_id_t const id, auto const found) {
                auto* const torrent = session->torrents().get(id);
                if (torrent == nullptr || torrent->is_deleting_) {
                    return;
                }

                auto first_found_dir = tr::shared_string{};
                auto const n_files = std::min(std::size(found), std::size(torrent->file_mtimes_));
                for (size_t file = 0; file < n_files; ++file) {
                    auto const& found_file = found[file];
                    if (found_file && first_found_dir.empty()) {
                        first_found_dir = found_file->base;
                    }
                    auto const mtime = found_file ? found_file->last_modified_at : 0;

                    // if a file has changed, mark its pieces as unchecked
                    if (mtime == 0 || mtime != torrent->file_mtimes_[file]) {
                        auto const [piece_begin, piece_end] = torrent->piece_span_for_file(file);
                        torrent->checked_pieces_.unset_span(piece_begin, piece_end);
                    }
                    torrent->file_mtimes_[file] = mtime;
                }

                // A change of dirs since the lookup began picks the current dir itself.
                if (torrent->current_dir_token_ == dir_token) {
                    torrent->refresh_current_dir(first_found_dir);
                }

                if (then) {
                    then(torrent, !first_found_dir.empty());
                }
            });
    });
}

// ---

tr_bitfield const& tr_torrent::ResumeHelper::blocks() const noexcept
{
    return tor_.completion_.blocks();
}

void tr_torrent::ResumeHelper::load_blocks(tr_bitfield blocks)
{
    tor_.completion_.set_blocks(std::move(blocks));
}

// ---

time_t tr_torrent::ResumeHelper::date_active() const noexcept
{
    return tor_.date_active_;
}

// ---

time_t tr_torrent::ResumeHelper::date_added() const noexcept
{
    return tor_.date_added_;
}

void tr_torrent::ResumeHelper::load_date_added(time_t when) noexcept
{
    tor_.date_added_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::date_done() const noexcept
{
    return tor_.date_done_;
}

void tr_torrent::ResumeHelper::load_completion_move_pending(bool const val) noexcept
{
    tor_.completion_move_pending_ = val;
}

void tr_torrent::ResumeHelper::load_date_done(time_t when) noexcept
{
    tor_.date_done_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::seconds_downloading(time_t now) const noexcept
{
    return tor_.seconds_downloading(now);
}

void tr_torrent::ResumeHelper::load_seconds_downloading_before_current_start(time_t when) noexcept
{
    tor_.seconds_downloading_before_current_start_ = when;
}

// ---

time_t tr_torrent::ResumeHelper::seconds_seeding(time_t now) const noexcept
{
    return tor_.seconds_seeding(now);
}

void tr_torrent::ResumeHelper::load_seconds_seeding_before_current_start(time_t when) noexcept
{
    tor_.seconds_seeding_before_current_start_ = when;
}

// ---

void tr_torrent::ResumeHelper::load_download_dir(std::string_view const dir) noexcept
{
    bool const is_current_dir = tor_.current_dir_ == tor_.download_dir_;
    tor_.download_dir_ = dir;
    if (is_current_dir) {
        tor_.current_dir_ = tor_.download_dir_;
    }

    tor_.invalidate_storage_descriptor();
}

void tr_torrent::ResumeHelper::load_incomplete_dir(std::string_view const dir) noexcept
{
    bool const is_current_dir = tor_.current_dir_ == tor_.incomplete_dir_;
    tor_.incomplete_dir_ = dir;
    if (is_current_dir) {
        tor_.current_dir_ = tor_.incomplete_dir_;
    }

    tor_.invalidate_storage_descriptor();
}

// ---

void tr_torrent::ResumeHelper::load_start_when_stable(bool const val) noexcept
{
    tor_.start_when_stable_ = val;
}

bool tr_torrent::ResumeHelper::start_when_stable() const noexcept
{
    return tor_.start_when_stable_;
}

// ---

std::vector<time_t> const& tr_torrent::ResumeHelper::file_mtimes() const noexcept
{
    return tor_.file_mtimes_;
}
