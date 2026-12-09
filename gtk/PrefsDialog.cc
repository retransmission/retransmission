// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "PrefsDialog.h"

#include "FreeSpaceLabel.h"
#include "GtkCompat.h"
#include "PathButton.h"
#include "Prefs.h"
#include "Session.h"
#include "SystemTrayIcon.h"
#include "Timer.h"
#include "Utils.h"

#include <libtransmission-app/app.h>
#include <libtransmission-app/prefs-form.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/rpc-whitelist.h>

#include <libtransmission/transmission.h>
#include <libtransmission/types.h>

#include <gtkmm/adjustment.h>
#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/cellrenderertext.h>
#include <gtkmm/checkbutton.h>
#include <gtkmm/combobox.h>
#include <gtkmm/entry.h>
#include <gtkmm/label.h>
#include <gtkmm/liststore.h>
#include <gtkmm/spinbutton.h>
#include <gtkmm/textview.h>
#include <gtkmm/treemodelcolumn.h>
#include <gtkmm/widget.h>

#include <glibmm/date.h>
#include <glibmm/datetime.h>
#include <glibmm/i18n.h>
#include <glibmm/main.h>
#include <glibmm/ustring.h>

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <array>
#include <chrono>
#include <cstddef> // size_t
#include <cstdint> // int64_t
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace tr::Values;

/**
***
**/

class PrefsDialog::Impl
{
public:
    Impl(
        PrefsDialog& dialog,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs& prefs);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

private:
    void response_cb(int response);

private:
    PrefsDialog& dialog_;
    Glib::RefPtr<Session> const core_;
    GlibTimerMaker timer_maker_;

    // Shared with the pages, which may outlive this: their widgets go with the dialog's.
    std::shared_ptr<tr::app::PrefsForm> const form_;
};

/**
***
**/

void PrefsDialog::Impl::response_cb(int response)
{
    if (response == TR_GTK_RESPONSE_TYPE(HELP)) {
        gtr_open_uri(tr::app::help_url("html/preferences.html"));
    }

    if (response == TR_GTK_RESPONSE_TYPE(CLOSE)) {
        dialog_.close();
    }
}

namespace
{

class PageBase : public Gtk::Box
{
public:
    PageBase(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    PageBase(PageBase&&) = delete;
    PageBase(PageBase const&) = delete;
    PageBase& operator=(PageBase&&) = delete;
    PageBase& operator=(PageBase const&) = delete;
    ~PageBase() override = default;

    // The `bind_*()` controls edit their prefs through the form, which refreshes each one
    // whenever its pref changes, by its own commit or elsewhere. Each follows its enable rule.
    Gtk::CheckButton* bind_check_button(Glib::ustring const& name, tr_quark key);
    PathButton* bind_chooser_button(Glib::ustring const& name, tr_quark key);
    Gtk::Entry* bind_entry(Glib::ustring const& name, tr_quark key);
    Gtk::TextView* bind_text_view(Glib::ustring const& name, tr_quark key);
    Gtk::SpinButton* bind_time_spin(Glib::ustring const& name, tr_quark key);
    Gtk::ComboBox* bind_week_combo(Glib::ustring const& name, tr_quark key);

    // a choice from `items`, each a label and its pref value as an `int`
    template<typename T>
    Gtk::ComboBox* bind_enum_combo(
        Glib::ustring const& name,
        tr_quark const key,
        std::vector<std::pair<Glib::ustring, int>> const& items)
    {
        auto* const combo = get_widget<Gtk::ComboBox>(name);
        gtr_combo_box_set_enum(*combo, items);
        add_refresher(key, [this, combo, key] { gtr_combo_box_set_active_enum(*combo, static_cast<int>(prefs_.get<T>(key))); });
        combo->signal_changed().connect([this, combo, key] {
            if (!refreshing_) {
                form_->edit(key, static_cast<T>(gtr_combo_box_get_active_enum(*combo)));
            }
        });
        follow_enabled(*combo, key);
        return combo;
    }

    // a number, which `parse` reads from the spin's text
    template<typename T>
    Gtk::SpinButton* bind_spin_button(
        Glib::ustring const& name,
        tr_quark const key,
        TrSpinTextParser parse = gtr_spin_parse_number)
    {
        auto const& number = tr::app::PrefsForm::control(key).number;
        auto* const button = get_widget<Gtk::SpinButton>(name);
        button->set_adjustment(Gtk::Adjustment::create(number.min, number.min, number.max, number.step));
        button->set_digits(static_cast<guint>(number.decimals));
        gtr_spin_on_input(*button, std::move(parse));
        add_value_refresher<T>(
            key,
            [button] { return static_cast<T>(button->get_value()); },
            [button](T const value) { button->set_value(static_cast<double>(value)); });
        button->signal_value_changed().connect([this, button, key] {
            if (!refreshing_) {
                form_->edit(key, static_cast<T>(button->get_value()));
            }
        });
        // Leaving the spin finishes its edit, parsing any typed text first: this can run before the spin's own
        // focus-out handler. Enter commits a typed value too, which then settles: GTK 4 doesn't activate a spin
        // for the Enter that commits its text.
        gtr_widget_on_focus_leave(*button, [this, button, key] {
            button->update();
            form_->finish(key);
        });
        follow_enabled(*button, key);
        return button;
    }

    // Makes `widget` follow the enable rule of the control for `key`, e.g. that control's label.
    // While the session doesn't offer that control's pref, `widget` hides or its tooltip says why.
    void follow_enabled(Gtk::Widget& widget, tr_quark key);

    // Runs `enable` now, and whenever the enable rule of the control for `key` may have changed.
    void add_enabler(tr_quark key, std::function<void()> enable);

    // Runs `show` now, and whenever the form refreshes `key`. While it runs,
    // the page's handlers send the form nothing: the change isn't the user's.
    void add_refresher(tr_quark key, std::function<void()> show);

    // Like add_refresher(), for a control that shows the pref as a `T`: passes `show` the pref's value
    // unless `shown()` already equals it, as showing a value anew can move the cursor or drop digits being typed.
    template<typename T, typename Shown, typename Show>
    void add_value_refresher(tr_quark const key, Shown shown, Show show)
    {
        add_refresher(key, [this, key, shown = std::move(shown), show = std::move(show)] {
            // -Wfloat-equal flags `!=` on a `double`
            if (auto const value = prefs_.get<T>(key); std::not_equal_to{}(shown(), value)) {
                show(value);
            }
        });
    }

    [[nodiscard]] tr::app::Prefs const& prefs() const noexcept
    {
        return prefs_;
    }

    [[nodiscard]] tr::app::PrefsForm& form() const noexcept
    {
        return *form_;
    }

    template<typename T>
    T* get_widget(Glib::ustring const& name) const
    {
        return gtr_get_widget<T>(builder_, name);
    }

    template<typename T, typename... ArgTs>
    T* get_widget_derived(Glib::ustring const& name, ArgTs&&... args) const
    {
        return gtr_get_widget_derived<T>(builder_, name, std::forward<ArgTs>(args)...);
    }

    template<typename T, typename... ArgTs>
    static void localize_label(T& widget, ArgTs&&... args)
    {
        widget.set_label(fmt::format(fmt::runtime(widget.get_label().raw()), std::forward<ArgTs>(args)...));
    }

private:
    [[nodiscard]] static auto get_weekday_string(Glib::Date::Weekday weekday);
    [[nodiscard]] static Glib::ustring get_schedule_day_string(tr_sched_day day);
    [[nodiscard]] static Glib::ustring get_unsupported_string(tr::app::PrefGate gate);

private:
    Glib::RefPtr<Gtk::Builder> const builder_;
    Glib::RefPtr<Session> const core_;
    tr::app::Prefs const& prefs_;
    std::shared_ptr<tr::app::PrefsForm> const form_;

    // by the key of the control each one serves
    std::multimap<tr_quark, std::function<void()>> refreshers_;
    std::multimap<tr_quark, std::function<void()>> enablers_;
    bool refreshing_ = false;

    sigslot::scoped_connection form_value_tag_;
    sigslot::scoped_connection form_enabled_tag_;
};

PageBase::PageBase(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : Gtk::Box(cast_item)
    , builder_(builder)
    , core_(core)
    , prefs_(prefs)
    , form_(form)
{
    // hidden, e.g. as the dialog closes or the app quits: the user's pending edits reach the session now
    signal_unmap().connect([this] { form_->commit_all(); });

    auto const run = [](std::multimap<tr_quark, std::function<void()>> const& callbacks, tr_quark const key) {
        for (auto [iter, end] = callbacks.equal_range(key); iter != end; ++iter) {
            iter->second();
        }
    };
    form_value_tag_ = form_->value_changed.connect_scoped([this, run](tr_quark const key) { run(refreshers_, key); });
    form_enabled_tag_ = form_->enabled_changed.connect_scoped([this, run](tr_quark const key) { run(enablers_, key); });
}

void PageBase::add_refresher(tr_quark const key, std::function<void()> show)
{
    auto refresh = [this, show = std::move(show)] {
        auto const was_refreshing = std::exchange(refreshing_, true);
        show();
        refreshing_ = was_refreshing;
    };
    refresh();
    refreshers_.emplace(key, std::move(refresh));
}

void PageBase::follow_enabled(Gtk::Widget& widget, tr_quark const key)
{
    auto const gate = tr::app::PrefsForm::control(key).gate;
    if (gate == tr::app::PrefGate::None) {
        add_enabler(key, [this, &widget, key] { widget.set_sensitive(form_->is_enabled(key)); });
    } else if (tr::app::hides_when_unsupported(gate)) {
        add_enabler(key, [this, &widget, key] {
            widget.set_sensitive(form_->is_enabled(key));
            widget.set_visible(form_->is_supported(key));
        });
    } else {
        add_enabler(key, [this, &widget, key, why_not = get_unsupported_string(gate), own_tooltip = widget.get_tooltip_text()] {
            widget.set_sensitive(form_->is_enabled(key));
            widget.set_tooltip_text(form_->is_supported(key) ? own_tooltip : why_not);
        });
    }
}

// why a session doesn't offer the prefs behind `gate`, for a control that stays to say so
Glib::ustring PageBase::get_unsupported_string(tr::app::PrefGate const gate)
{
    switch (gate) {
    case tr::app::PrefGate::RpcServer:
        return _("Not supported by remote sessions");
    case tr::app::PrefGate::None:
    case tr::app::PrefGate::InhibitSleep:
    case tr::app::PrefGate::TrayIcon:
        break;
    }

    return {};
}

void PageBase::add_enabler(tr_quark const key, std::function<void()> enable)
{
    enable();
    enablers_.emplace(key, std::move(enable));
}

// A path. A session pref's path is the session's, so it is typed while the session's files are elsewhere.
PathButton* PageBase::bind_chooser_button(Glib::ustring const& name, tr_quark const key)
{
    auto* const button = get_widget_derived<PathButton>(name);
    if (tr::app::prefs_is_core(key)) {
        button->set_session(core_);
    }

    add_refresher(key, [this, button, key] { button->set_filename(prefs_.get<std::string>(key)); });
    button->signal_text_edited().connect([this, button, key] {
        if (!refreshing_) {
            form_->edit(key, button->get_filename());
        }
    });
    button->signal_selection_changed().connect([this, button, key] {
        if (!refreshing_) {
            form_->choose(key, button->get_filename());
        }
    });
    follow_enabled(*button, key);
    return button;
}

Gtk::CheckButton* PageBase::bind_check_button(Glib::ustring const& name, tr_quark const key)
{
    auto* const button = get_widget<Gtk::CheckButton>(name);
    add_refresher(key, [this, button, key] { button->set_active(prefs_.get<bool>(key)); });
    button->signal_toggled().connect([this, button, key] {
        if (!refreshing_) {
            form_->edit(key, button->get_active());
        }
    });
    follow_enabled(*button, key);
    return button;
}

// a time of day, as minutes since midnight, shown as hh:mm
Gtk::SpinButton* PageBase::bind_time_spin(Glib::ustring const& name, tr_quark const key)
{
    // before bind_spin_button() shows the pref's value, so even that shows as hh:mm
    auto* const button = get_widget<Gtk::SpinButton>(name);
    button->signal_output().connect(
        [button] {
            button->set_text(tr::app::schedule_time_text(static_cast<int>(button->get_value())));
            return true;
        },
        false);

    return bind_spin_button<int>(name, key, [](Glib::ustring const& text) -> std::optional<double> {
        return tr::app::parse_schedule_time(text.raw());
    });
}

auto PageBase::get_weekday_string(Glib::Date::Weekday weekday)
{
    auto date = Glib::Date{};
    date.set_time_current();
    date.add_days(static_cast<int>(weekday) - static_cast<int>(date.get_weekday()));
    return date.format_string("%A");
}

Glib::ustring PageBase::get_schedule_day_string(tr_sched_day const day)
{
    switch (day) {
    case TR_SCHED_ALL:
        return _("Every Day");
    case TR_SCHED_WEEKDAY:
        return _("Weekdays");
    case TR_SCHED_WEEKEND:
        return _("Weekends");
    default:
        break;
    }

    return get_weekday_string(static_cast<Glib::Date::Weekday>(tr::app::iso_weekday(day)));
}

Gtk::ComboBox* PageBase::bind_week_combo(Glib::ustring const& name, tr_quark const key)
{
    auto items = std::vector<std::pair<Glib::ustring, int>>{};
    // GTK has no API for the locale's first day of the week
    for (auto const day : tr::app::schedule_day_choices(static_cast<int>(Glib::Date::Weekday::MONDAY))) {
        items.emplace_back(get_schedule_day_string(day), static_cast<int>(day));
    }

    return bind_enum_combo<int>(name, key, items);
}

// text, which commits on Enter or when focus leaves it
Gtk::Entry* PageBase::bind_entry(Glib::ustring const& name, tr_quark const key)
{
    auto* const entry = get_widget<Gtk::Entry>(name);
    add_value_refresher<std::string>(
        key,
        [entry] { return entry->get_text().raw(); },
        [entry](std::string const& text) { entry->set_text(text); });
    entry->signal_changed().connect([this, entry, key] {
        if (!refreshing_) {
            form_->edit(key, entry->get_text().raw());
        }
    });
    entry->signal_activate().connect([this, key] { form_->finish(key); });
    gtr_widget_on_focus_leave(*entry, [this, key] { form_->finish(key); });
    follow_enabled(*entry, key);
    return entry;
}

// multi-line text, which commits when focus leaves it
Gtk::TextView* PageBase::bind_text_view(Glib::ustring const& name, tr_quark const key)
{
    auto* const view = get_widget<Gtk::TextView>(name);
    // not a RefPtr: the buffer's own signal would keep the buffer alive
    auto* const buffer = view->get_buffer().get();
    add_value_refresher<std::string>(
        key,
        [buffer] { return buffer->get_text().raw(); },
        [buffer](std::string const& text) { buffer->set_text(text); });
    buffer->signal_changed().connect([this, buffer, key] {
        if (!refreshing_) {
            form_->edit(key, buffer->get_text().raw());
        }
    });
    gtr_widget_on_focus_leave(*view, [this, key] { form_->finish(key); });
    follow_enabled(*view, key);
    return view;
}

/****
*****  Download Tab
****/

class DownloadingPage : public PageBase
{
public:
    DownloadingPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    DownloadingPage(DownloadingPage&&) = delete;
    DownloadingPage(DownloadingPage const&) = delete;
    DownloadingPage& operator=(DownloadingPage&&) = delete;
    DownloadingPage& operator=(DownloadingPage const&) = delete;
    ~DownloadingPage() override = default;
};

DownloadingPage::DownloadingPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
{
    bind_check_button("watch_dir_check", TR_KEY_watch_dir_enabled);
    bind_chooser_button("watch_dir_chooser", TR_KEY_watch_dir);
    bind_check_button("show_options_dialog_check", TR_KEY_show_options_window);
    bind_check_button("start_on_add_check", TR_KEY_start_added_torrents);
    bind_check_button("trash_on_add_check", TR_KEY_trash_original_torrent_files);
    bind_chooser_button("download_dir_chooser", TR_KEY_download_dir);
    bind_spin_button<size_t>("max_active_downloads_spin", TR_KEY_download_queue_size);
    bind_spin_button<size_t>("max_inactive_time_spin", TR_KEY_queue_stalled_minutes);
    bind_check_button("append_suffix_to_incomplete_check", TR_KEY_rename_partial_files);
    bind_check_button("incomplete_dir_check", TR_KEY_incomplete_dir_enabled);
    bind_chooser_button("incomplete_dir_chooser", TR_KEY_incomplete_dir);
    bind_check_button("download_done_script_check", TR_KEY_script_torrent_done_enabled);
    bind_chooser_button("download_done_script_chooser", TR_KEY_script_torrent_done_filename);
    bind_check_button("download_done_verify_check", TR_KEY_torrent_complete_verify_enabled);

    // Prefs, not tr_session: the client's copy of the setting, which exists for every kind of session.
    auto* const freespace_label = get_widget_derived<FreeSpaceLabel>("download_dir_stats_label", core);
    add_refresher(TR_KEY_download_dir, [this, freespace_label] {
        // `this->`, since the constructor's `prefs` parameter hides the accessor
        freespace_label->set_dir(this->prefs().get<std::string>(TR_KEY_download_dir));
    });
}

/****
*****  Torrent Tab
****/

class SeedingPage : public PageBase
{
public:
    SeedingPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    SeedingPage(SeedingPage&&) = delete;
    SeedingPage(SeedingPage const&) = delete;
    SeedingPage& operator=(SeedingPage&&) = delete;
    SeedingPage& operator=(SeedingPage const&) = delete;
    ~SeedingPage() override = default;
};

SeedingPage::SeedingPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
{
    bind_check_button("stop_seeding_ratio_check", TR_KEY_seed_ratio_limited);
    bind_spin_button<double>("stop_seeding_ratio_spin", TR_KEY_seed_ratio_limit);
    bind_check_button("stop_seeding_timeout_check", TR_KEY_idle_seeding_limit_enabled);
    bind_spin_button<uint16_t>("stop_seeding_timeout_spin", TR_KEY_idle_seeding_limit);
    bind_check_button("seeding_done_script_check", TR_KEY_script_torrent_done_seeding_enabled);
    bind_chooser_button("seeding_done_script_chooser", TR_KEY_script_torrent_done_seeding_filename);
}

/****
*****  Desktop Tab
****/

class DesktopPage : public PageBase
{
public:
    DesktopPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    DesktopPage(DesktopPage&&) = delete;
    DesktopPage(DesktopPage const&) = delete;
    DesktopPage& operator=(DesktopPage&&) = delete;
    DesktopPage& operator=(DesktopPage const&) = delete;
    ~DesktopPage() override = default;
};

DesktopPage::DesktopPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
{
    bind_check_button("inhibit_hibernation_check", TR_KEY_inhibit_desktop_hibernation);

    auto* const check = bind_check_button("show_systray_icon_check", TR_KEY_show_notification_area_icon);
    check->set_label(gtr_with_app_name(check->get_label()));
    bind_check_button("start_minimized_check", TR_KEY_start_minimized);

    bind_check_button("notify_on_torrent_add_check", TR_KEY_torrent_added_notification_enabled);
    bind_check_button("notify_on_torrent_finish_check", TR_KEY_torrent_complete_notification_enabled);
    bind_check_button("ding_no_torrent_finish_check", TR_KEY_torrent_complete_sound_enabled);
}

/****
*****  Peer Tab
****/

class PrivacyPage : public PageBase
{
    static auto constexpr BlocklistUpdateResultDisplayTimeoutInSeconds = 3U;

public:
    PrivacyPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    PrivacyPage(PrivacyPage&&) = delete;
    PrivacyPage(PrivacyPage const&) = delete;
    PrivacyPage& operator=(PrivacyPage&&) = delete;
    PrivacyPage& operator=(PrivacyPage const&) = delete;
    ~PrivacyPage() override;

private:
    void onBlocklistInfo();
    void onBlocklistUpdateFailed(std::optional<tr::app::RequestError> const& error);
    void showBlocklistUpdateResult(Glib::ustring const& text);
    void onBlocklistUpdate();
    void refresh_update_button();

private:
    Glib::RefPtr<Session> core_;

    Gtk::Button* updateBlocklistButton_ = nullptr;
    Gtk::Label* label_ = nullptr;
    Gtk::Label* date_label_ = nullptr;
    Gtk::Entry* url_entry_ = nullptr;

    // True while label_ shows a manual update's progress or result instead of the rule count.
    bool showing_update_status_ = false;

    sigslot::scoped_connection blocklist_updated_tag_;
    sigslot::scoped_connection blocklist_update_failed_tag_;
    sigslot::scoped_connection blocklist_info_tag_;
    sigc::connection blocklist_update_result_tag_;
};

// Each label stays hidden until the session reports its value; the size label also shows a manual update's progress.
void PrivacyPage::onBlocklistInfo()
{
    using Updated = tr::app::Session::BlocklistInfo::Updated;
    auto const& info = core_->blocklist_info();

    if (!showing_update_status_) {
        auto const rule_count = info.rule_count;
        label_->set_visible(rule_count.has_value());
        if (rule_count) {
            gtr_label_set_text(
                *label_,
                fmt::format(
                    fmt::runtime(ngettext(
                        "Blocklist has {count:L} entry",
                        "Blocklist has {count:L} entries",
                        static_cast<size_t>(*rule_count))),
                    fmt::arg("count", *rule_count)));
        }
    }

    date_label_->set_visible(info.updated != Updated::Unknown);
    if (info.updated == Updated::Unknown) {
        return;
    }

    gtr_label_set_text(
        *date_label_,
        info.updated == Updated::Never ?
            _("Blocklist has never been updated") :
            fmt::format(
                fmt::runtime(_("Blocklist last updated {date}")),
                fmt::arg("date", Glib::DateTime::create_now_local(info.updated_at.time_since_epoch().count()).format("%c"))));
}

/* prefs dialog is being destroyed, so stop listening to blocklist updates */
PrivacyPage::~PrivacyPage()
{
    blocklist_update_result_tag_.disconnect();
}

void PrivacyPage::onBlocklistUpdateFailed(std::optional<tr::app::RequestError> const& error)
{
    showBlocklistUpdateResult(
        error ?
            fmt::format(fmt::runtime(_("Couldn't update blocklist: {error}")), fmt::arg("error", Session::error_text(*error))) :
            _("Couldn't update blocklist"));
}

// shows `text` for a while, then the blocklist info again
void PrivacyPage::showBlocklistUpdateResult(Glib::ustring const& text)
{
    showing_update_status_ = true;
    label_->set_text(text);

    blocklist_update_result_tag_ = Glib::signal_timeout().connect_seconds(
        [this] {
            showing_update_status_ = false;
            onBlocklistInfo();
            return false;
        },
        BlocklistUpdateResultDisplayTimeoutInSeconds);
}

/* user pushed a button to update the blocklist */
void PrivacyPage::onBlocklistUpdate()
{
    showing_update_status_ = true;
    label_->set_text(_("Getting new blocklist…"));
    label_->set_visible(true);
    blocklist_update_result_tag_.disconnect();

    form().update_blocklist();
}

// follows the URL as typed, before it commits
void PrivacyPage::refresh_update_button()
{
    updateBlocklistButton_->set_sensitive(form().can_update_blocklist(url_entry_->get_text().raw()));
}

PrivacyPage::PrivacyPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
    , core_(core)
    , updateBlocklistButton_(get_widget<Gtk::Button>("update_blocklist_button"))
    , label_(get_widget<Gtk::Label>("blocklist_stats_label"))
    , date_label_(get_widget<Gtk::Label>("blocklist_date_label"))
    , url_entry_(bind_entry("blocklist_url_entry", TR_KEY_blocklist_url))
{
    bind_enum_combo<tr_encryption_mode>(
        "encryption_mode_combo",
        TR_KEY_encryption,
        {
            { _("Allow encryption"), TR_CLEAR_PREFERRED },
            { _("Prefer encryption"), TR_ENCRYPTION_PREFERRED },
            { _("Require encryption"), TR_ENCRYPTION_REQUIRED },
        });

    bind_check_button("blocklist_check", TR_KEY_blocklist_enabled);
    bind_check_button("blocklist_autoupdate_check", TR_KEY_blocklist_updates_enabled);
    follow_enabled(*label_, TR_KEY_blocklist_url);
    follow_enabled(*date_label_, TR_KEY_blocklist_url);

    updateBlocklistButton_->signal_clicked().connect([this] { onBlocklistUpdate(); });
    add_enabler(TR_KEY_blocklist_url, [this] { refresh_update_button(); });
    url_entry_->signal_changed().connect([this] { refresh_update_button(); });

    blocklist_updated_tag_ = core_->blocklist_updated.connect_scoped(
        [this](int64_t const /*rule_count*/) { showBlocklistUpdateResult(_("Blocklist updated!")); });
    blocklist_update_failed_tag_ = core_->blocklist_update_failed.connect_scoped(
        [this](std::optional<tr::app::RequestError> const& error) { onBlocklistUpdateFailed(error); });
    blocklist_info_tag_ = core_->blocklist_info_changed.connect_scoped(&PrivacyPage::onBlocklistInfo, this);
    onBlocklistInfo();
}

/****
*****  Remote Tab
****/

class RemotePage : public PageBase
{
    class WhitelistModelColumns : public Gtk::TreeModelColumnRecord
    {
    public:
        WhitelistModelColumns() noexcept
        {
            add(address);
        }

        Gtk::TreeModelColumn<Glib::ustring> address;
    };

    static WhitelistModelColumns const whitelist_cols;

public:
    RemotePage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    RemotePage(RemotePage&&) = delete;
    RemotePage(RemotePage const&) = delete;
    RemotePage& operator=(RemotePage&&) = delete;
    RemotePage& operator=(RemotePage const&) = delete;
    ~RemotePage() override = default;

private:
    // every row's address, including a new row's empty one
    [[nodiscard]] std::vector<std::string> whitelist_entries() const;
    // the list's addresses, as the pref holds them
    [[nodiscard]] std::string whitelist_text() const;
    void onAddressEdited(Glib::ustring const& path, Glib::ustring const& address);
    void drop_empty_rows();
    void onAddWhitelistClicked();
    void onRemoveWhitelistClicked();
    void refresh_remove_button();
    void refresh_web_client_button();

    void onLaunchClutchCB() const;

    [[nodiscard]] static Glib::RefPtr<Gtk::ListStore> whitelist_tree_model_new(std::string const& whitelist);

private:
    Glib::RefPtr<Session> core_;

    Gtk::TreeView* view_;
    Gtk::Button* open_button_;
    Gtk::Button* remove_button_;

    Glib::RefPtr<Gtk::ListStore> store_ = Gtk::ListStore::create(whitelist_cols);

    sigslot::scoped_connection type_changed_tag_;
    sigslot::scoped_connection source_changed_tag_;
    sigslot::scoped_connection stopped_tag_;
};

RemotePage::WhitelistModelColumns const RemotePage::whitelist_cols;

Glib::RefPtr<Gtk::ListStore> RemotePage::whitelist_tree_model_new(std::string const& whitelist)
{
    auto store = Gtk::ListStore::create(whitelist_cols);

    for (auto const& entry : tr::app::rpc_whitelist_entries(whitelist)) {
        (*store->append())[whitelist_cols.address] = entry;
    }

    return store;
}

std::vector<std::string> RemotePage::whitelist_entries() const
{
    auto entries = std::vector<std::string>{};
    for (auto const& row : store_->children()) {
        entries.emplace_back(row.get_value(whitelist_cols.address));
    }

    return entries;
}

std::string RemotePage::whitelist_text() const
{
    auto entries = whitelist_entries();
    std::erase(entries, std::string{});
    return tr::app::rpc_whitelist_text(entries);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void RemotePage::onAddressEdited(Glib::ustring const& path, Glib::ustring const& address)
{
    auto const iter = store_->get_iter(path);
    if (!iter) {
        return;
    }

    // a refused address leaves an old row as it was, and drops a new one
    auto entries = whitelist_entries();
    auto const index = static_cast<size_t>(Gtk::TreePath{ path }.front());
    if (!tr::app::set_rpc_whitelist_entry(entries, index, address.raw())) {
        drop_empty_rows();
        return;
    }

    (*iter)[whitelist_cols.address] = entries[index];
    form().choose(TR_KEY_rpc_whitelist, whitelist_text());
}

// a new row is empty until the user names its address
void RemotePage::drop_empty_rows()
{
    for (auto iter = store_->children().begin(); iter != store_->children().end();) {
        iter = iter->get_value(whitelist_cols.address).empty() ? store_->erase(iter) : std::next(iter);
    }

    refresh_remove_button();
}

void RemotePage::onAddWhitelistClicked()
{
    auto const iter = store_->append();
    view_->set_cursor(store_->get_path(iter), *view_->get_column(0), true);
}

void RemotePage::onRemoveWhitelistClicked()
{
    auto const sel = view_->get_selection();

    if (auto const iter = sel->get_selected(); iter) {
        store_->erase(iter);
        form().choose(TR_KEY_rpc_whitelist, whitelist_text());
    }
}

// the list's own rule, within the whitelist's: an address is selected, and another would remain
void RemotePage::refresh_remove_button()
{
    auto const have_addr = static_cast<bool>(view_->get_selection()->get_selected());
    auto const n_rules = store_->children().size();
    remove_button_->set_sensitive(form().is_enabled(TR_KEY_rpc_whitelist) && have_addr && n_rules > 1U);
}

void RemotePage::refresh_web_client_button()
{
    open_button_->set_sensitive(core_->can_open_web_client());
}

void RemotePage::onLaunchClutchCB() const
{
    // the url has the port the user chose, which may still be settling
    form().finish(TR_KEY_rpc_port);
    gtr_open_uri(core_->web_client_url());
}

RemotePage::RemotePage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
    , core_(core)
    , view_(get_widget<Gtk::TreeView>("rpc_whitelist_view"))
    , open_button_(get_widget<Gtk::Button>("open_web_client_button"))
    , remove_button_(get_widget<Gtk::Button>("remove_from_rpc_whistlist_button"))
{
    auto* const add_button = get_widget<Gtk::Button>("add_to_rpc_whitelist_button");

    bind_check_button("enable_rpc_check", TR_KEY_rpc_enabled);
    bind_spin_button<uint16_t>("rpc_port_spin", TR_KEY_rpc_port);
    bind_check_button("enable_rpc_auth_check", TR_KEY_rpc_authentication_required);
    bind_entry("rpc_username_entry", TR_KEY_rpc_username);
    bind_entry("rpc_password_entry", TR_KEY_rpc_password);
    bind_check_button("rpc_whitelist_check", TR_KEY_rpc_whitelist_enabled);
    follow_enabled(*get_widget<Gtk::Label>("rpc_port_label"), TR_KEY_rpc_port);
    follow_enabled(*get_widget<Gtk::Label>("rpc_username_label"), TR_KEY_rpc_username);
    follow_enabled(*get_widget<Gtk::Label>("rpc_password_label"), TR_KEY_rpc_password);
    follow_enabled(*get_widget<Gtk::Label>("rpc_whitelist_label"), TR_KEY_rpc_whitelist);
    follow_enabled(*view_, TR_KEY_rpc_whitelist);
    follow_enabled(*add_button, TR_KEY_rpc_whitelist);
    // and then the list's own rule, in refresh_remove_button()
    follow_enabled(*remove_button_, TR_KEY_rpc_whitelist);

    open_button_->signal_clicked().connect([this] { onLaunchClutchCB(); });
    add_refresher(TR_KEY_rpc_enabled, [this] { refresh_web_client_button(); });

    setup_item_view_button_event_handling(*view_, {}, [this](double view_x, double view_y) {
        return on_item_view_button_released(*view_, view_x, view_y);
    });
    view_->get_selection()->signal_changed().connect([this] { refresh_remove_button(); });

    auto* r = Gtk::make_managed<Gtk::CellRendererText>();
    r->signal_edited().connect(sigc::mem_fun(*this, &RemotePage::onAddressEdited));
    r->signal_editing_canceled().connect([this] { drop_empty_rows(); });
    r->property_editable() = true;
    auto* c = Gtk::make_managed<Gtk::TreeViewColumn>("", *r);
    c->add_attribute(r->property_text(), whitelist_cols.address);
    c->set_expand(true);
    view_->append_column(*c);

    view_->set_model(store_);
    add_value_refresher<std::string>(
        TR_KEY_rpc_whitelist,
        [this] { return whitelist_text(); },
        [this](std::string const& whitelist) {
            store_ = whitelist_tree_model_new(whitelist);
            view_->set_model(store_);
            refresh_remove_button();
        });
    add_enabler(TR_KEY_rpc_whitelist, [this] { refresh_remove_button(); });
    remove_button_->signal_clicked().connect([this] { onRemoveWhitelistClicked(); });
    add_button->signal_clicked().connect([this] { onAddWhitelistClicked(); });

    // `can_open_web_client()` also follows the session's type and a remote session's url, which change with these
    type_changed_tag_ = core_->type_changed.connect_scoped(&RemotePage::refresh_web_client_button, this);
    source_changed_tag_ = core_->source_changed.connect_scoped(&RemotePage::refresh_web_client_button, this);
    stopped_tag_ = core_->stopped.connect_scoped(&RemotePage::refresh_web_client_button, this);
}

/****
*****  Bandwidth Tab
****/

class SpeedPage : public PageBase
{
public:
    SpeedPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    SpeedPage(SpeedPage&&) = delete;
    SpeedPage(SpeedPage const&) = delete;
    SpeedPage& operator=(SpeedPage&&) = delete;
    SpeedPage& operator=(SpeedPage const&) = delete;
    ~SpeedPage() override = default;
};

SpeedPage::SpeedPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
{
    auto const speed_units_kbyps_str = Speed::units().display_name(Speed::Units::KByps);

    localize_label(
        *bind_check_button("upload_limit_check", TR_KEY_speed_limit_up_enabled),
        fmt::arg("speed_units", speed_units_kbyps_str));
    bind_spin_button<uint32_t>("upload_limit_spin", TR_KEY_speed_limit_up);

    localize_label(
        *bind_check_button("download_limit_check", TR_KEY_speed_limit_down_enabled),
        fmt::arg("speed_units", speed_units_kbyps_str));
    bind_spin_button<uint32_t>("download_limit_spin", TR_KEY_speed_limit_down);

    localize_label(*get_widget<Gtk::Label>("alt_upload_limit_label"), fmt::arg("speed_units", speed_units_kbyps_str));
    bind_spin_button<uint32_t>("alt_upload_limit_spin", TR_KEY_alt_speed_up);

    localize_label(*get_widget<Gtk::Label>("alt_download_limit_label"), fmt::arg("speed_units", speed_units_kbyps_str));
    bind_spin_button<uint32_t>("alt_download_limit_spin", TR_KEY_alt_speed_down);

    bind_check_button("alt_schedule_time_check", TR_KEY_alt_speed_time_enabled);
    bind_time_spin("alt_speed_start_time_spin", TR_KEY_alt_speed_time_begin);
    follow_enabled(*get_widget<Gtk::Label>("alt_speed_to_label"), TR_KEY_alt_speed_time_end);
    bind_time_spin("alt_speed_end_time_spin", TR_KEY_alt_speed_time_end);
    bind_week_combo("alt_speed_days_combo", TR_KEY_alt_speed_time_day);
    follow_enabled(*get_widget<Gtk::Label>("alt_speed_days_label"), TR_KEY_alt_speed_time_day);
}

/****
*****  Network Tab
****/

class NetworkPage : public PageBase
{
public:
    NetworkPage(
        BaseObjectType* cast_item,
        Glib::RefPtr<Gtk::Builder> const& builder,
        Glib::RefPtr<Session> const& core,
        tr::app::Prefs const& prefs,
        std::shared_ptr<tr::app::PrefsForm> const& form);
    NetworkPage(NetworkPage&&) = delete;
    NetworkPage(NetworkPage const&) = delete;
    NetworkPage& operator=(NetworkPage&&) = delete;
    NetworkPage& operator=(NetworkPage const&) = delete;
    ~NetworkPage() override;

private:
    void portTestSetSensitive();
    void updatePortStatusText();

    [[nodiscard]] static std::string_view getPortStatusText(tr::app::Session::PortStatus status) noexcept;

private:
    Glib::RefPtr<Session> core_;

    Gtk::Label* portLabel_ = nullptr;
    Gtk::Button* portButton_ = nullptr;
    Gtk::SpinButton* portSpin_ = nullptr;

    sigslot::scoped_connection portTag_;
};

NetworkPage::~NetworkPage() = default;

std::string_view NetworkPage::getPortStatusText(tr::app::Session::PortStatus const status) noexcept
{
    switch (status) {
    case tr::app::Session::PortStatus::Unknown:
        return C_("Port test status", "unknown");
    case tr::app::Session::PortStatus::Checking:
        return C_("Port test status", "checking…");
    case tr::app::Session::PortStatus::Open:
        return C_("Port test status", "open");
    case tr::app::Session::PortStatus::Closed:
        return C_("Port test status", "closed");
    case tr::app::Session::PortStatus::Error:
        return C_("Port test status", "error");
    default:
        return {};
    }
}

void NetworkPage::updatePortStatusText()
{
    auto const status = core_->port_status_summary();
    auto const status_ipv4 = getPortStatusText(status.ipv4);

    portLabel_->set_markup(
        !status.ipv6 ? fmt::format(fmt::runtime(_("Status: <b>{status}</b>")), fmt::arg("status", status_ipv4)) :
                       fmt::format(
                           fmt::runtime(_("Status: <b>{status_ipv4}</b> (IPv4), <b>{status_ipv6}</b> (IPv6)")),
                           fmt::arg("status_ipv4", status_ipv4),
                           fmt::arg("status_ipv6", getPortStatusText(*status.ipv6))));
}

void NetworkPage::portTestSetSensitive()
{
    auto const sensitive = !core_->port_test_pending();
    portButton_->set_sensitive(sensitive);
    portSpin_->set_sensitive(sensitive);
}

NetworkPage::NetworkPage(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs const& prefs,
    std::shared_ptr<tr::app::PrefsForm> const& form)
    : PageBase(cast_item, builder, core, prefs, form)
    , core_(core)
    , portLabel_(get_widget<Gtk::Label>("listening_port_status_label"))
    , portButton_(get_widget<Gtk::Button>("test_listening_port_button"))
    , portSpin_(bind_spin_button<uint16_t>("listening_port_spin", TR_KEY_peer_port))
{
    // `this->`, since the constructor's `form` parameter hides the accessor
    portButton_->signal_clicked().connect([this] { this->form().test_port(); });
    portTag_ = core_->port_test_changed.connect_scoped([this] {
        updatePortStatusText();
        portTestSetSensitive();
    });
    updatePortStatusText();
    portTestSetSensitive();

    bind_check_button("pick_random_listening_port_at_start_check", TR_KEY_peer_port_random_on_start);
    bind_check_button("enable_listening_port_forwarding_check", TR_KEY_port_forwarding_enabled);
    bind_spin_button<uint16_t>("max_torrent_peers_spin", TR_KEY_peer_limit_per_torrent);
    bind_spin_button<uint16_t>("max_total_peers_spin", TR_KEY_peer_limit_global);

    bind_check_button("enable_utp_check", TR_KEY_utp_enabled);

    bind_check_button("enable_pex_check", TR_KEY_pex_enabled);
    bind_check_button("enable_dht_check", TR_KEY_dht_enabled);
    bind_check_button("enable_lpd_check", TR_KEY_lpd_enabled);
    bind_text_view("default_trackers_view", TR_KEY_default_trackers);
}

} // namespace

/****
*****
****/

std::unique_ptr<PrefsDialog> PrefsDialog::create(Gtk::Window& parent, Glib::RefPtr<Session> const& core, tr::app::Prefs& prefs)
{
    auto const builder = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("PrefsDialog.ui"));
    return std::unique_ptr<PrefsDialog>(gtr_get_widget_derived<PrefsDialog>(builder, "PrefsDialog", parent, core, prefs));
}

PrefsDialog::PrefsDialog(
    BaseObjectType* cast_item,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Gtk::Window& parent,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : Gtk::Dialog(cast_item)
    , impl_(std::make_unique<Impl>(*this, builder, core, prefs))
{
    set_title(gtr_with_app_name(get_title()));
    set_transient_for(parent);
}

PrefsDialog::~PrefsDialog() = default;

PrefsDialog::Impl::Impl(
    PrefsDialog& dialog,
    Glib::RefPtr<Gtk::Builder> const& builder,
    Glib::RefPtr<Session> const& core,
    tr::app::Prefs& prefs)
    : dialog_(dialog)
    , core_(core)
    , form_(std::make_shared<tr::app::PrefsForm>(prefs, *core, timer_maker_, SystemTrayIcon::is_available()))
{
    gtr_get_widget_derived<SpeedPage>(builder, "speed_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<DownloadingPage>(builder, "downloading_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<SeedingPage>(builder, "seeding_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<PrivacyPage>(builder, "privacy_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<NetworkPage>(builder, "network_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<DesktopPage>(builder, "desktop_page_layout", core_, prefs, form_);
    gtr_get_widget_derived<RemotePage>(builder, "remote_page_layout", core_, prefs, form_);

    dialog_.signal_response().connect(sigc::mem_fun(*this, &Impl::response_cb));
}
