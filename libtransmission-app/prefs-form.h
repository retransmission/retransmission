// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <sigslot/signal.hpp>

#include "libtransmission/quark.h"
#include "libtransmission/timer.h"
#include "libtransmission/types.h" // tr_sched_day

#include "libtransmission-app/option-ranges.h"
#include "libtransmission-app/prefs.h"

namespace tr::app
{

class Session;

// When an edit in a preferences control reaches `Prefs`, and so the session.
enum class PrefCommit : uint8_t {
    Now, // each change is a choice: a check, a combo
    Settled, // a number: once edits rest for `PrefsForm::SettleTime`, or when its editing finishes
    Finished, // text or a path: when its editing finishes, i.e. a pick, Enter, or focus leaving it
};

// A number control's values, inclusive, its arrows' step, and its decimals.
struct PrefNumber {
    double min = 0.0;
    double max = 0.0;
    double step = 1.0;
    int decimals = 0;

    template<typename T>
    [[nodiscard]] static constexpr PrefNumber from(
        OptionRange<T> const& range,
        double const arrow_step,
        int const n_decimals = 0) noexcept
    {
        return {
            .min = static_cast<double>(range.min),
            .max = static_cast<double>(range.max),
            .step = arrow_step,
            .decimals = n_decimals,
        };
    }
};

// What the session, or the client, must offer for a control's pref to be edited there.
enum class PrefGate : uint8_t {
    None,
    RpcServer, // `Session::has_rpc_server_settings()`
    InhibitSleep, // `Session::can_inhibit_sleep()`
    TrayIcon, // the client can show a tray icon
};

// What a control shows while its gate is closed: it hides, or else it stays, disabled, and says why.
[[nodiscard]] constexpr bool hides_when_unsupported(PrefGate const gate) noexcept
{
    return gate == PrefGate::InhibitSleep || gate == PrefGate::TrayIcon;
}

// A preferences dialog's control for one pref: what it offers, when it is enabled, and when its edits commit.
struct PrefControl {
    tr_quark key = TR_KEY_NONE;
    PrefCommit commit = PrefCommit::Now;
    PrefNumber number = {}; // for a number control
    std::array<tr_quark, 2> enabled_by = {}; // enabled iff each of these prefs is true; unused entries are TR_KEY_NONE
    PrefGate gate = PrefGate::None; // and this gate is open
};

// a TCP or UDP port to listen on
inline constexpr auto PortNumber = PrefNumber::from(PortRange, 1.0);

// minutes since midnight, for the alt-speed schedule's start and end
inline constexpr auto ScheduleTimeNumber = PrefNumber{ .min = 0.0, .max = (24.0 * 60.0) - 1.0, .step = 15.0 };

// a schedule time, in minutes since midnight, as 24-hour "hh:mm"
[[nodiscard]] std::string schedule_time_text(int minutes);

// the minutes since midnight that 24-hour "h:mm" or "hh:mm" names, if it names a time of day
[[nodiscard]] std::optional<int> parse_schedule_time(std::string_view text);

// Every control that a `PrefsForm` binds, by tab.
inline constexpr auto PrefControls = std::array{
    // Speed
    PrefControl{ .key = TR_KEY_speed_limit_up_enabled },
    PrefControl{
        .key = TR_KEY_speed_limit_up,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SpeedLimitRange, 5.0),
        .enabled_by = { TR_KEY_speed_limit_up_enabled },
    },
    PrefControl{ .key = TR_KEY_speed_limit_down_enabled },
    PrefControl{
        .key = TR_KEY_speed_limit_down,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SpeedLimitRange, 5.0),
        .enabled_by = { TR_KEY_speed_limit_down_enabled },
    },
    PrefControl{ .key = TR_KEY_alt_speed_up, .commit = PrefCommit::Settled, .number = PrefNumber::from(SpeedLimitRange, 5.0) },
    PrefControl{ .key = TR_KEY_alt_speed_down,
                 .commit = PrefCommit::Settled,
                 .number = PrefNumber::from(SpeedLimitRange, 5.0) },
    PrefControl{ .key = TR_KEY_alt_speed_time_enabled },
    PrefControl{
        .key = TR_KEY_alt_speed_time_begin,
        .commit = PrefCommit::Settled,
        .number = ScheduleTimeNumber,
        .enabled_by = { TR_KEY_alt_speed_time_enabled },
    },
    PrefControl{
        .key = TR_KEY_alt_speed_time_end,
        .commit = PrefCommit::Settled,
        .number = ScheduleTimeNumber,
        .enabled_by = { TR_KEY_alt_speed_time_enabled },
    },
    PrefControl{ .key = TR_KEY_alt_speed_time_day, .enabled_by = { TR_KEY_alt_speed_time_enabled } },

    // Downloading
    PrefControl{ .key = TR_KEY_watch_dir_enabled },
    PrefControl{ .key = TR_KEY_watch_dir, .commit = PrefCommit::Finished, .enabled_by = { TR_KEY_watch_dir_enabled } },
    PrefControl{ .key = TR_KEY_show_options_window },
    PrefControl{ .key = TR_KEY_start_added_torrents },
    PrefControl{ .key = TR_KEY_read_clipboard },
    PrefControl{ .key = TR_KEY_trash_original_torrent_files },
    PrefControl{ .key = TR_KEY_download_dir, .commit = PrefCommit::Finished },
    PrefControl{
        .key = TR_KEY_download_queue_size,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(DownloadQueueSizeRange, 1.0),
    },
    PrefControl{
        .key = TR_KEY_queue_stalled_minutes,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(QueueStalledMinutesRange, 5.0),
    },
    PrefControl{ .key = TR_KEY_rename_partial_files },
    PrefControl{ .key = TR_KEY_incomplete_dir_enabled },
    PrefControl{
        .key = TR_KEY_incomplete_dir,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_incomplete_dir_enabled },
    },
    PrefControl{ .key = TR_KEY_script_torrent_done_enabled },
    PrefControl{
        .key = TR_KEY_script_torrent_done_filename,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_script_torrent_done_enabled },
    },
    PrefControl{ .key = TR_KEY_torrent_complete_verify_enabled },

    // Seeding
    PrefControl{ .key = TR_KEY_seed_ratio_limited },
    PrefControl{
        .key = TR_KEY_seed_ratio_limit,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SeedRatioLimitRange, SeedRatioLimitStep, 2),
        .enabled_by = { TR_KEY_seed_ratio_limited },
    },
    PrefControl{ .key = TR_KEY_idle_seeding_limit_enabled },
    PrefControl{
        .key = TR_KEY_idle_seeding_limit,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(SeedIdleLimitRange, 5.0),
        .enabled_by = { TR_KEY_idle_seeding_limit_enabled },
    },
    PrefControl{ .key = TR_KEY_script_torrent_done_seeding_enabled },
    PrefControl{
        .key = TR_KEY_script_torrent_done_seeding_filename,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_script_torrent_done_seeding_enabled },
    },

    // Privacy
    PrefControl{ .key = TR_KEY_encryption },
    PrefControl{ .key = TR_KEY_blocklist_enabled },
    PrefControl{ .key = TR_KEY_blocklist_url, .commit = PrefCommit::Finished, .enabled_by = { TR_KEY_blocklist_enabled } },
    PrefControl{ .key = TR_KEY_blocklist_updates_enabled, .enabled_by = { TR_KEY_blocklist_enabled } },

    // Network
    PrefControl{ .key = TR_KEY_peer_port, .commit = PrefCommit::Settled, .number = PortNumber },
    PrefControl{ .key = TR_KEY_peer_port_random_on_start },
    PrefControl{ .key = TR_KEY_port_forwarding_enabled },
    PrefControl{
        .key = TR_KEY_peer_limit_per_torrent,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(PeerLimitRange, 5.0),
    },
    PrefControl{
        .key = TR_KEY_peer_limit_global,
        .commit = PrefCommit::Settled,
        .number = PrefNumber::from(PeerLimitRange, 5.0),
    },
    PrefControl{ .key = TR_KEY_utp_enabled },
    PrefControl{ .key = TR_KEY_pex_enabled },
    PrefControl{ .key = TR_KEY_dht_enabled },
    PrefControl{ .key = TR_KEY_lpd_enabled },
    PrefControl{ .key = TR_KEY_default_trackers, .commit = PrefCommit::Finished },

    // Desktop
    PrefControl{ .key = TR_KEY_inhibit_desktop_hibernation, .gate = PrefGate::InhibitSleep },
    // starting minimized means starting as a tray icon alone
    PrefControl{ .key = TR_KEY_show_notification_area_icon, .gate = PrefGate::TrayIcon },
    // starting minimized is starting as a tray icon alone
    PrefControl{ .key = TR_KEY_start_minimized,
                 .enabled_by = { TR_KEY_show_notification_area_icon },
                 .gate = PrefGate::TrayIcon },
    PrefControl{ .key = TR_KEY_torrent_added_notification_enabled },
    PrefControl{ .key = TR_KEY_torrent_complete_notification_enabled },
    PrefControl{ .key = TR_KEY_torrent_complete_sound_enabled },

    // Remote
    PrefControl{ .key = TR_KEY_rpc_enabled, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_port,
        .commit = PrefCommit::Settled,
        .number = PortNumber,
        .enabled_by = { TR_KEY_rpc_enabled },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{ .key = TR_KEY_rpc_authentication_required, .enabled_by = { TR_KEY_rpc_enabled }, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_username,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_authentication_required },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{
        .key = TR_KEY_rpc_password,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_authentication_required },
        .gate = PrefGate::RpcServer,
    },
    PrefControl{ .key = TR_KEY_rpc_whitelist_enabled, .enabled_by = { TR_KEY_rpc_enabled }, .gate = PrefGate::RpcServer },
    PrefControl{
        .key = TR_KEY_rpc_whitelist,
        .commit = PrefCommit::Finished,
        .enabled_by = { TR_KEY_rpc_enabled, TR_KEY_rpc_whitelist_enabled },
        .gate = PrefGate::RpcServer,
    },
};

// Whether the app starts as a tray icon alone: when `asked`, e.g. on its command line, or by the
// `start_minimized` pref, and only while that pref's control is enabled, i.e. the tray icon is on.
// `next_presence()` still opens the window if no tray shows the icon.
[[nodiscard]] bool starts_minimized(Prefs const& prefs, bool asked);

// The days of the week in ISO 8601 order, so a day's index is its ISO weekday less one.
// Glib::Date::Weekday and Qt::DayOfWeek both count Monday = 1 to Sunday = 7.
inline constexpr auto ScheduleWeekDays = std::array{
    TR_SCHED_MON, TR_SCHED_TUES, TR_SCHED_WED, TR_SCHED_THURS, TR_SCHED_FRI, TR_SCHED_SAT, TR_SCHED_SUN,
};

// `day`'s ISO 8601 weekday, Monday = 1 to Sunday = 7, or 0 for a group of days such as `TR_SCHED_WEEKEND`
[[nodiscard]] constexpr int iso_weekday(tr_sched_day const day) noexcept
{
    auto const iter = std::ranges::find(ScheduleWeekDays, day);
    return iter != std::end(ScheduleWeekDays) ? static_cast<int>(std::distance(std::begin(ScheduleWeekDays), iter)) + 1 : 0;
}

// The alt-speed schedule's day choices in a combo's order: every day, weekdays, weekends,
// then each day of the week from the locale's first day of the week: `first_iso_weekday`, or else Monday.
[[nodiscard]] constexpr std::array<tr_sched_day, 10> schedule_day_choices(int const first_iso_weekday) noexcept
{
    // every element names a day; the loop below puts the seven weekdays in the locale's order
    auto choices = std::array<tr_sched_day, 10>{
        TR_SCHED_ALL, TR_SCHED_WEEKDAY, TR_SCHED_WEEKEND, TR_SCHED_MON, TR_SCHED_TUES,
        TR_SCHED_WED, TR_SCHED_THURS,   TR_SCHED_FRI,     TR_SCHED_SAT, TR_SCHED_SUN,
    };

    auto const is_weekday = 1 <= first_iso_weekday && std::cmp_less_equal(first_iso_weekday, std::size(ScheduleWeekDays));
    auto const first = is_weekday ? static_cast<size_t>(first_iso_weekday - 1) : size_t{ 0U };
    for (size_t i = 0U; i < std::size(ScheduleWeekDays); ++i) {
        choices[3U + i] = ScheduleWeekDays[(first + i) % std::size(ScheduleWeekDays)];
    }

    return choices;
}

// A preferences dialog's edits, between its controls and `Prefs`.
// - A control reports every change with `edit()`, a pick with `choose()`, and Enter or focus
//   leaving it with `finish()`. Each edit commits as its `PrefControl::commit` says.
// - Every pending edit commits when the session begins to stop, and when the form is destroyed.
// - A pref that changes, by a commit or elsewhere, fires `value_changed`, so its controls and any
//   display of it follow. While a control holds an uncommitted edit for the pref, nothing fires:
//   that edit, once committed, wins.
class PrefsForm
{
public:
    // how long `Settled` edits must rest before they commit
    static constexpr auto SettleTime = std::chrono::milliseconds{ 500 };

    // `prefs` and `session` must outlive this object. `timer_maker` makes its timer here.
    // `has_tray_icon`: whether this client can show a tray icon, which the `TrayIcon` gate asks.
    PrefsForm(Prefs& prefs, Session& session, tr::TimerMaker& timer_maker, bool has_tray_icon = true);
    // commits every pending edit, firing no signals
    ~PrefsForm();
    PrefsForm(PrefsForm&&) = delete;
    PrefsForm(PrefsForm const&) = delete;
    PrefsForm& operator=(PrefsForm&&) = delete;
    PrefsForm& operator=(PrefsForm const&) = delete;

    // the control for `key`; warns and asserts if `PrefControls` has none
    [[nodiscard]] static PrefControl const& control(tr_quark key);

    [[nodiscard]] constexpr Prefs const& prefs() const noexcept
    {
        return prefs_;
    }

    // whether the control for `key` can edit its pref here: its `gate` is open
    [[nodiscard]] bool is_supported(tr_quark key) const;

    // whether the control for `key` is enabled: `is_supported()`, and each of its `enabled_by` prefs is true
    [[nodiscard]] bool is_enabled(tr_quark key) const;

    // Whether to offer updating the blocklist now: the blocklist URL's control is enabled,
    // `typed_url`, the URL as the user has typed it so far, is a URL, and no update is pending.
    // Whenever this may change other than by the typed URL, `enabled_changed` fires for `TR_KEY_blocklist_url`.
    [[nodiscard]] bool can_update_blocklist(std::string_view typed_url) const;

    // Updates the blocklist from the URL the user typed, which commits first: the session uses its own.
    void update_blocklist();

    // Tests the peer port that the user chose, which commits first: the session tests its own.
    void test_port();

    // The user changed the control for `key` to `value`.
    // A change back to the pref's value leaves nothing to commit.
    template<typename T>
    void edit(tr_quark const key, T const& value)
    {
        if (std::equal_to{}(prefs_.get<T>(key), value)) { // -Wfloat-equal flags `==` on a `double`
            pending_.erase(key);
            return;
        }

        stage(key, [&prefs = prefs_, key, value] { prefs.set(key, value); });
    }

    // The user picked `value` for the control for `key`, e.g. from a chooser: it commits at once.
    template<typename T>
    void choose(tr_quark const key, T const& value)
    {
        edit(key, value);
        finish(key);
    }

    // The control for `key` took Enter or lost focus: commits its pending edit, if any.
    void finish(tr_quark key);

    void commit_all();

    // The controls for this key should show its pref's value. One that already shows it
    // should stay as it is: showing it anew could move the cursor, or drop digits being typed.
    sigslot::signal<tr_quark> value_changed;

    // the control for this key should take `is_enabled(key)`, and `is_supported(key)` if it shows that
    sigslot::signal<tr_quark> enabled_changed;

private:
    // holds `commit_edit` as the pending edit for `key`, then commits it as the control says
    void stage(tr_quark key, std::function<void()> commit_edit);
    void commit(tr_quark key);
    void on_pref_changed(tr_quark key);

    Prefs& prefs_;
    Session& session_;
    std::unique_ptr<tr::Timer> const settle_timer_;
    bool const has_tray_icon_;

    // each control's uncommitted edit, as the `Prefs::set()` that commits it
    std::map<tr_quark, std::function<void()>> pending_;

    sigslot::scoped_connection prefs_connection_;
    sigslot::scoped_connection stopping_connection_;
    sigslot::scoped_connection blocklist_update_connection_;
    sigslot::scoped_connection type_changed_connection_;
};

// How a widget follows the enable rule of the control for a key, and that control's gate.
struct ControlState {
    bool enabled = false; // `PrefsForm::is_enabled()`

    // NOLINTBEGIN(readability-redundant-member-init): lets designated initializers omit them

    // for a control whose gate hides it while closed: whether to show it; nullopt leaves it as it is
    std::optional<bool> visible = {};

    // for a control that stays and says why while its gate is closed: that gate,
    // or `PrefGate::None` while it is open, when the widget shows its own tooltip; nullopt for the rest
    std::optional<PrefGate> unsupported = {};

    // NOLINTEND(readability-redundant-member-init)

    [[nodiscard]] bool operator==(ControlState const&) const = default;
};

// Binds a preferences dialog's widgets to a `PrefsForm`. The toolkit gives each widget's get and set; this
// - shows each pref in its widgets now, and whenever the form refreshes it;
// - drops the edits that widgets report while it shows a pref, since that change isn't the user's;
// - tells each widget, now and whenever it may change, how its control's enable rule and gate look.
class PrefsFormBinder
{
public:
    // `form` must outlive this object
    explicit PrefsFormBinder(PrefsForm& form);
    PrefsFormBinder(PrefsFormBinder&&) = delete;
    PrefsFormBinder(PrefsFormBinder const&) = delete;
    PrefsFormBinder& operator=(PrefsFormBinder&&) = delete;
    PrefsFormBinder& operator=(PrefsFormBinder const&) = delete;
    ~PrefsFormBinder() = default;

    // `PrefsForm::edit()`, unless a widget is being shown its pref
    template<typename T>
    void edit(tr_quark const key, T const& value)
    {
        if (!refreshing_) {
            form_.edit(key, value);
        }
    }

    // `PrefsForm::choose()`, unless a widget is being shown its pref
    template<typename T>
    void choose(tr_quark const key, T const& value)
    {
        if (!refreshing_) {
            form_.choose(key, value);
        }
    }

    // Runs `show` now, and whenever the form refreshes `key`, e.g. to redraw a widget that follows the pref.
    void on_value(tr_quark key, std::function<void()> show);

    // Passes `show` the pref for `key`, a `T`, now and whenever the form refreshes it.
    template<typename T, typename Show>
    void show_value(tr_quark const key, Show show)
    {
        on_value(key, [&prefs = form_.prefs(), key, show = std::move(show)] { show(prefs.get<T>(key)); });
    }

    // As above, but only while `shown()`, what the widget shows, differs from the pref:
    // showing a value anew can move a field's cursor, or drop digits being typed.
    template<typename T, typename Shown, typename Show>
    void show_value(tr_quark const key, Shown shown, Show show)
    {
        on_value(key, [&prefs = form_.prefs(), key, shown = std::move(shown), show = std::move(show)] {
            // -Wfloat-equal flags `!=` on a `double`
            if (auto const value = prefs.get<T>(key); std::not_equal_to{}(shown(), value)) {
                show(value);
            }
        });
    }

    // the state of the control for `key`
    [[nodiscard]] ControlState state(tr_quark key) const;

    // Passes `follow` the state of the control for `key` now, and whenever it may change.
    void follow_state(tr_quark key, std::function<void(ControlState const&)> follow);

private:
    void refresh(tr_quark key);

    PrefsForm& form_;

    // by the key of the control each one serves
    std::multimap<tr_quark, std::function<void()>> refreshers_;
    std::multimap<tr_quark, std::function<void()>> followers_;
    bool refreshing_ = false;

    sigslot::scoped_connection value_connection_;
    sigslot::scoped_connection enabled_connection_;
};

} // namespace tr::app
