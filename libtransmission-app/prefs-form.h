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
#include <span>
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

enum class PrefCommit : uint8_t {
    Now, // each change is a choice: a check, a combo
    Settled, // a number: once edits rest for `PrefsForm::SettleTime`, or when its editing finishes
    Finished, // text or a path: when its editing finishes, i.e. a pick, Enter, or focus leaving it
};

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

struct PrefControl {
    tr_quark key = TR_KEY_NONE;
    PrefCommit commit = PrefCommit::Now;
    PrefNumber number = {}; // for a number control
    std::array<tr_quark, 2> enabled_by = {}; // enabled iff each of these prefs is true; unused entries are TR_KEY_NONE
    PrefGate gate = PrefGate::None; // and this gate is open
};

// minutes since midnight, for the alt-speed schedule's start and end
inline constexpr auto ScheduleTimeNumber = PrefNumber{ .min = 0.0, .max = (24.0 * 60.0) - 1.0, .step = 15.0 };

// a schedule time, in minutes since midnight, as 24-hour "hh:mm"
[[nodiscard]] std::string schedule_time_text(int minutes);

// the minutes since midnight that 24-hour "h:mm" or "hh:mm" names, if it names a time of day
[[nodiscard]] std::optional<int> parse_schedule_time(std::string_view text);

namespace detail
{
// Every control that a `PrefsForm` binds, by tab. For tests: a client asks `PrefsForm::control()`.
[[nodiscard]] std::span<PrefControl const> pref_controls() noexcept;
} // namespace detail

// Whether the app starts as a tray icon alone: when `asked`, e.g. on its command line, or by the
// `start_minimized` pref, and only while that pref's control is enabled, i.e. the tray icon is on.
// `hides_at_launch()` still opens the window if no tray shows the icon.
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

// every day, weekdays, weekends, then each day from `first_iso_weekday`, or else Monday
[[nodiscard]] constexpr std::array<tr_sched_day, 10> schedule_day_choices(int const first_iso_weekday) noexcept
{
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

// A preferences dialog's edits, between its controls and `Prefs`:
// - each edit commits as its `PrefControl::commit` says, and all commit when the session begins to stop
// - `value_changed` fires for a changed pref, except while a control holds an uncommitted edit for it:
//   that edit, once committed, wins
class PrefsForm
{
public:
    static constexpr auto SettleTime = std::chrono::milliseconds{ 500 };

    // `prefs` and `session` must outlive this object; `timer_maker` is used only here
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

    // `is_supported()` and every `enabled_by` pref; also off for the peer port during a port test
    [[nodiscard]] bool is_enabled(tr_quark key) const;

    // the blocklist URL's control is enabled, `typed_url` is a URL, and no update is pending;
    // `enabled_changed` fires for `TR_KEY_blocklist_url` whenever this may change other than by `typed_url`
    [[nodiscard]] bool can_update_blocklist(std::string_view typed_url) const;

    // Updates the blocklist from the URL the user typed, which commits first: the session uses its own.
    void update_blocklist();

    // Tests the peer port that the user chose, which commits first: the session tests its own.
    void test_port();

    // `Session::web_client_url()` with the RPC port that the user chose, which commits first.
    [[nodiscard]] std::string web_client_url();

    // a change back to the pref's value leaves nothing to commit
    template<typename T>
    void edit(tr_quark const key, T const& value)
    {
        if (std::equal_to{}(prefs_.get<T>(key), value)) { // -Wfloat-equal flags `==` on a `double`
            pending_.erase(key);
            return;
        }

        stage(key, [&prefs = prefs_, key, value] { prefs.set(key, value); });
    }

    template<typename T>
    void choose(tr_quark const key, T const& value)
    {
        edit(key, value);
        finish(key);
    }

    // The control for `key` took Enter or lost focus: commits its pending edit, if any.
    void finish(tr_quark key);

    void commit_all();

    // controls already showing the value should leave it: showing it anew could move the cursor or drop typed digits
    sigslot::signal<tr_quark> value_changed;

    // the control for this key should take `is_enabled(key)`, and `is_supported(key)` if it shows that
    sigslot::signal<tr_quark> enabled_changed;

private:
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
    sigslot::scoped_connection port_test_connection_;
    sigslot::scoped_connection type_changed_connection_;
};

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

// drops the edits that widgets report while it shows them a pref: that change isn't the user's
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

    template<typename T>
    void edit(tr_quark const key, T const& value)
    {
        if (!refreshing_) {
            form_.edit(key, value);
        }
    }

    template<typename T>
    void choose(tr_quark const key, T const& value)
    {
        if (!refreshing_) {
            form_.choose(key, value);
        }
    }

    // Runs `show` now, and whenever the form refreshes `key`, e.g. to redraw a widget that follows the pref.
    void on_value(tr_quark key, std::function<void()> show);

    template<typename T, typename Show>
    void show_value(tr_quark const key, Show show)
    {
        on_value(key, [&prefs = form_.prefs(), key, show = std::move(show)] { show(prefs.get<T>(key)); });
    }

    // only while `shown()` differs from the pref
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
