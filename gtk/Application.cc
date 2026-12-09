// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "Application.h"

#include "AboutDialog.h"
#include "Actions.h"
#include "DetailsDialog.h"
#include "Dialogs.h"
#include "DirMonitor.h"
#include "FilterBar.h"
#include "GtkCompat.h"
#include "MainWindow.h"
#include "MakeDialog.h"
#include "MessageLogWindow.h"
#include "OptionsDialog.h"
#include "PathButton.h"
#include "Prefs.h"
#include "PrefsDialog.h"
#include "RelocateDialog.h"
#include "Session.h"
#include "SessionDialog.h"
#include "ShutdownStatus.h"
#include "StatsDialog.h"
#include "SystemTrayIcon.h"
#include "Timer.h"
#include "Torrent.h"
#include "Utils.h"

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/app.h>
#include <libtransmission-app/interop.h>
#include <libtransmission-app/open-path.h>
#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session-poller.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/startup-coordinator.h>
#include <libtransmission-app/torrent-actions.h>
#include <libtransmission-app/watch-dir.h>
#include <libtransmission-app/window-presence.h>

#include <libtransmission/api-compat.h>
#include <libtransmission/converters.h>
#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/transmission.h>
#include <libtransmission/version.h>

#include <gdkmm/display.h>
#include <gtkmm/builder.h>
#include <gtkmm/cssprovider.h>
#include <gtkmm/icontheme.h>
#include <gtkmm/stylecontext.h>
#include <gtkmm/window.h>

#include <giomm/appinfo.h>
#include <giomm/error.h>
#include <giomm/menu.h>

#include <glibmm/i18n.h>
#include <glibmm/main.h>
#include <glibmm/miscutils.h>
#include <glibmm/value.h>
#include <glibmm/vectorutils.h>

#if GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/droptarget.h>
#include <gtkmm/eventcontrollerfocus.h>
#include <gtkmm/shortcutcontroller.h>
#else
#include <gdkmm/dragcontext.h>
#include <gtkmm/selectiondata.h>
#endif

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <algorithm>
#include <csignal>
#include <functional> // std::invoke
#include <iterator> // std::back_inserter
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef G_OS_UNIX
#include <glib-unix.h>
#endif

using namespace std::literals;

#if GTKMM_CHECK_VERSION(4, 0, 0)
using FileListValue = Glib::Value<GSList*>;
using FileListHandler = Glib::SListHandler<Glib::RefPtr<Gio::File>>;

using StringValue = Glib::Value<Glib::ustring>;
#endif

namespace
{
// how often the statusbar, actions and tray tooltip are refreshed
auto constexpr RefreshIntervalSeconds = 2;
} // namespace

// a `tr::app::Session` verb, which re-fetches its torrents so the list shows the result at once
using TorrentVerb = void (tr::app::Session::*)(tr::app::Session::Ids);

class Application::Impl
{
public:
    Impl(
        Application& app,
        std::string config_dir,
        tr::app::Prefs& prefs,
        bool const start_paused,
        bool const start_iconified,
        std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator)
        : app_{ app }
        , config_dir_{ std::move(config_dir) }
        , prefs_{ prefs }
        , start_paused_{ start_paused }
        , start_iconified_{ start_iconified }
        , startup_coordinator_{ std::move(startup_coordinator) }
    {
    }

    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
    ~Impl() = default;

    // files this instance was handed, e.g. on its command line, added with the launch's flags
    void open_handed_files(std::vector<Glib::RefPtr<Gio::File>> const& files);
    [[nodiscard]] bool add_wire_metainfo(std::string_view metainfo);

    void on_startup();
    void on_activate();

    [[nodiscard]] bool configDirIsContended() const noexcept
    {
        return core_ != nullptr && core_->is_config_dir_contended();
    }

    void actions_handler(Glib::ustring const& action_name);

private:
    // Every method here is one call into something Impl already does.
    // Decisions belong in tr::interop::StartupCoordinator, not here.
    class LocalInstance final : public tr::interop::ThisProcess
    {
    public:
        explicit LocalInstance(Impl& impl)
            : ThisProcess{ impl.config_dir_ }
            , impl_{ impl }
        {
        }

        [[nodiscard]] tr::interop::Reply present_window(std::string_view activation_token) override;
        [[nodiscard]] tr::interop::Reply add_metainfo(std::string_view metainfo) override;

    private:
        Impl& impl_;
    };

private:
    void show_details_dialog_for_selected_torrents();
    void show_about_dialog();

    bool refresh_actions();
    void refresh_actions_soon();

    void on_main_window_size_allocated();
    void on_main_window_focus_in();

#if GTKMM_CHECK_VERSION(4, 0, 0)
    bool on_drag_data_received(Glib::ValueBase const& value, double x, double y);
#else
    void on_drag_data_received(
        Glib::RefPtr<Gdk::DragContext> const& drag_context,
        gint x,
        gint y,
        Gtk::SelectionData const& selection_data,
        guint info,
        guint time_);
#endif

    void placeWindowFromPrefs();
    void presentMainWindow(Glib::ustring const& activation_token = {});
    void hideMainWindow();
    void toggleMainWindow();
    [[nodiscard]] tr::app::WindowState main_window_state() const;
    [[nodiscard]] bool tray_shown() const;

    bool winclose();

    void app_setup();
    void main_window_setup();

    // true from the start of the exit on, and whenever there is no Session to read:
    // before startup, and after the exit has torn it down
    [[nodiscard]] bool is_shutting_down() const noexcept
    {
        return core_ == nullptr || core_->is_shutting_down();
    }

    bool on_shut_down_finished();
    void on_app_exit();
    void on_closing_progress(tr_disk_activity const& activity);
    void inhibit_logout(std::string const& reason);

    bool update_model_once();
    void update_model_soon();
    bool update_model_loop();

    // what this launch's flags choose for the adds this instance is handed
    [[nodiscard]] tr::app::AddOptions handed_add_options() const;
    void open_files(std::vector<Glib::RefPtr<Gio::File>> const& files, tr::app::AddOptions const& options = {});

    // adds each link or path in dropped text; false if it held none
    bool add_text(std::string_view text);

    void on_add_prompt(tr::app::AddData const& add, tr::app::AddOptions const& options);
    void on_add_report(tr::app::Session::AddReport const& report);
    void on_location_failed(tr::app::Session::LocationError const& error) const;
    void on_rename_failed(tr::app::Session::RenameError const& error) const;
    void on_stats_reset_failed(tr::app::RequestError const& error) const;
    void show_error(Glib::ustring const& primary, Glib::ustring const& secondary, Gtk::Window* parent = nullptr) const;
    void on_prefs_changed(tr_quark key);

    [[nodiscard]] std::vector<tr_torrent_id_t> get_selected_torrent_ids() const;

    void start_all_torrents();
    void pause_all_torrents();
    void copy_magnet_link_to_clipboard(Glib::RefPtr<Torrent> const& torrent) const;
    [[nodiscard]] bool run_verb_for_selected_torrents(TorrentVerb verb);
    void remove_selected(bool delete_files);

private:
    Application& app_;

    std::string const config_dir_;
    tr::app::Prefs& prefs_;
    bool const start_paused_;
    bool const start_iconified_;
    bool is_hidden_ = false; // hidden to the tray

    Glib::RefPtr<Gtk::Builder> ui_builder_;

    unsigned int activation_count_ = 0;
    sigc::connection timer_;
    sigc::connection update_model_soon_tag_;
    sigc::connection refresh_actions_tag_;

    // Declared before core_, which holds a reference to each.
    tr::app::RpcClient rpc_{ &gtr_run_on_ui_thread };
    LocalInstance interop_instance_{ *this };
    Glib::RefPtr<Session> core_;

    // Declared after core_, which they observe or hold references to.
    GlibTimerMaker timer_maker_;
    GioDirMonitorMaker dir_monitor_maker_;
    std::unique_ptr<tr::app::SessionPoller> poller_;
    std::unique_ptr<tr::app::WatchDir> watch_dir_;
    sigslot::scoped_connection closing_progress_tag_;
    sigslot::scoped_connection shut_down_finished_tag_;
    sigslot::scoped_connection close_requested_tag_;
    sigslot::scoped_connection credentials_rejected_tag_;
    sigslot::scoped_connection contended_tag_;
    sigslot::scoped_connection stopped_tag_;
    sigslot::scoped_connection add_prompt_tag_;
    sigslot::scoped_connection add_report_tag_;
    sigslot::scoped_connection location_failed_tag_;
    sigslot::scoped_connection rename_failed_tag_;
    sigslot::scoped_connection stats_reset_failed_tag_;
    sigslot::scoped_connection add_fetch_tag_;
    sigslot::scoped_connection type_changed_tag_;

    // why a logout should wait, while the session closes
    guint logout_inhibit_cookie_ = 0U;
    std::string logout_inhibit_reason_;

    std::unique_ptr<MainWindow> wind_;
    std::unique_ptr<SystemTrayIcon> icon_; // after wind_, whose widget its menu attaches to
    std::unique_ptr<MessageLogWindow> msgwin_;
    std::unique_ptr<PrefsDialog> prefs_dialog_;
    std::unique_ptr<SessionDialog> session_dialog_;
    std::map<std::string, std::unique_ptr<DetailsDialog>> details_;

    // until `core_` takes it
    std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator_;
};

namespace
{

template<typename T>
void gtr_window_present(T const& window)
{
    window->present(GDK_CURRENT_TIME);
}

/***
****
****  DETAILS DIALOGS MANAGEMENT
****
***/

[[nodiscard]] std::string get_details_dialog_key(std::vector<tr_torrent_id_t> const& id_list)
{
    auto tmp = id_list;
    std::ranges::sort(tmp);

    std::ostringstream gstr;

    for (auto const id : tmp) {
        gstr << id << ' ';
    }

    return gstr.str();
}

} // namespace

std::vector<tr_torrent_id_t> Application::Impl::get_selected_torrent_ids() const
{
    std::vector<tr_torrent_id_t> ids;
    wind_->for_each_selected_torrent([&ids](auto const& torrent) { ids.push_back(torrent->get_id()); });
    return ids;
}

void Application::Impl::show_details_dialog_for_selected_torrents()
{
    auto const ids = get_selected_torrent_ids();
    auto const key = get_details_dialog_key(ids);

    auto dialog_it = details_.find(key);

    if (dialog_it == details_.end()) {
        auto dialog = DetailsDialog::create(*wind_, core_, prefs_);
        dialog->set_torrents(ids);
        gtr_window_on_close(*dialog, [this, key] { details_.erase(key); });
        dialog_it = details_.try_emplace(key, std::move(dialog)).first;
        dialog_it->second->show();
    }

    gtr_window_present(dialog_it->second);
}

/****
*****
*****  ON SELECTION CHANGED
*****
****/

bool Application::Impl::refresh_actions()
{
    if (!is_shutting_down()) {
        auto const actions = tr::app::torrent_actions(*core_, get_selected_torrent_ids(), time(nullptr));

        gtr_action_set_sensitive("select-all", actions.select_all);
        gtr_action_set_sensitive("deselect-all", actions.any_selected);
        gtr_action_set_sensitive("pause-all-torrents", actions.pause_all);
        gtr_action_set_sensitive("start-all-torrents", actions.start_all);

        gtr_action_set_sensitive("torrent-stop", actions.pause);
        gtr_action_set_sensitive("torrent-start", actions.start);
        gtr_action_set_sensitive("torrent-start-now", actions.start_now);
        gtr_action_set_sensitive("torrent-verify", actions.verify);
        gtr_action_set_sensitive("torrent-reannounce", actions.reannounce);
        gtr_action_set_sensitive("remove-torrent", actions.any_selected);
        gtr_action_set_sensitive("delete-torrent", actions.any_selected);
        gtr_action_set_sensitive("relocate-torrent", actions.any_selected);
        gtr_action_set_sensitive("queue-move-top", actions.any_selected);
        gtr_action_set_sensitive("queue-move-up", actions.any_selected);
        gtr_action_set_sensitive("queue-move-down", actions.any_selected);
        gtr_action_set_sensitive("queue-move-bottom", actions.any_selected);
        gtr_action_set_sensitive("show-torrent-properties", actions.any_selected);
        gtr_action_set_sensitive("open-torrent-folder", actions.open_folder);
        gtr_action_set_sensitive("copy-magnet-link-to-clipboard", actions.copy_magnet_link);
        gtr_action_set_sensitive("toggle-message-log", core_->has_message_log());
    }

    refresh_actions_tag_.disconnect();
    return false;
}

void Application::Impl::refresh_actions_soon()
{
    if (!is_shutting_down() && !refresh_actions_tag_.connected()) {
        refresh_actions_tag_ = Glib::signal_idle().connect(sigc::mem_fun(*this, &Impl::refresh_actions));
    }
}

/***
****
***/

namespace
{

[[nodiscard]] bool has_magnet_link_handler()
{
    return bool{ Gio::AppInfo::get_default_for_uri_scheme("magnet") };
}

void register_magnet_link_handler()
{
    // GIO ignores a handler whose command is not on the PATH.
    // Registering one anyway would add another dead handler on every launch.
    if (Glib::find_program_in_path(TR_GTK_EXECUTABLE_NAME).empty()) {
        return;
    }

    std::string const content_type = "x-scheme-handler/magnet";

    try {
        auto const app = Gio::AppInfo::create_from_commandline(
            TR_GTK_EXECUTABLE_NAME,
            TR_PROJ_APPNAME_TITLECASE,
            TR_GIO_APP_INFO_CREATE_FLAGS(SUPPORTS_URIS));
        app->set_as_default_for_type(content_type);
    } catch (Gio::Error const& e) {
        gtr_warning(
            fmt::format(
                "Couldn't register {appname} as a {content_type} handler: {error} ({error_code})",
                fmt::arg("appname", TR_PROJ_APPNAME_TITLECASE),
                fmt::arg("content_type", content_type),
                fmt::arg("error", e.what()),
                fmt::arg("error_code", static_cast<int>(e.code()))));
    }
}

void ensure_magnet_handler_exists()
{
    if (!has_magnet_link_handler()) {
        register_magnet_link_handler();
    }
}

} // namespace

void Application::Impl::on_main_window_size_allocated()
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    bool const is_maximized = wind_->is_maximized();
#else
    auto const gdk_window = wind_->get_window();
    bool const is_maximized = gdk_window != nullptr && (gdk_window->get_state() & Gdk::WINDOW_STATE_MAXIMIZED) != 0;
#endif

    prefs_.set(TR_KEY_main_window_is_maximized, is_maximized);

    if (!is_maximized) {
#if !GTKMM_CHECK_VERSION(4, 0, 0)
        int x = 0;
        int y = 0;
        wind_->get_position(x, y);
        prefs_.set(TR_KEY_main_window_x, x);
        prefs_.set(TR_KEY_main_window_y, y);
#endif

        int w = 0;
        int h = 0;
#if GTKMM_CHECK_VERSION(4, 0, 0)
        wind_->get_default_size(w, h);
#else
        wind_->get_size(w, h);
#endif
        prefs_.set(TR_KEY_main_window_width, w);
        prefs_.set(TR_KEY_main_window_height, h);
    }
}

/***
****  signal handling
***/

namespace
{

#ifdef G_OS_UNIX

gboolean signal_handler(gpointer user_data)
{
    gtr_message("Got termination signal, trying to shut down cleanly. Do it again if it gets stuck.");
    gtr_actions_handler("quit", user_data);
    return G_SOURCE_REMOVE;
}

#endif

} // namespace

/****
*****
*****
****/

void Application::on_startup()
{
    Gtk::Application::on_startup();

    impl_->on_startup();
}

void Application::Impl::on_startup()
{
    IF_GTKMM4(Gtk::IconTheme::get_for_display(Gdk::Display::get_default()), Gtk::IconTheme::get_default())
        ->add_resource_path(gtr_get_full_resource_path("icons"s));
    Gtk::Window::set_default_icon_name(std::string{ TR_GTK_ICON_NAME });

    /* Add style provider to the window. */
    auto css_provider = Gtk::CssProvider::create();
    css_provider->load_from_resource(gtr_get_full_resource_path("transmission-ui.css"));
    Gtk::StyleContext::IF_GTKMM4(add_provider_for_display, add_provider_for_screen)(
        IF_GTKMM4(Gdk::Display::get_default(), Gdk::Screen::get_default()),
        css_provider,
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    std::ignore = FilterBar();
    std::ignore = PathButton();

#ifdef G_OS_UNIX
    g_unix_signal_add(SIGINT, &signal_handler, this);
    g_unix_signal_add(SIGTERM, &signal_handler, this);
#endif

    core_ = Session::create(config_dir_, prefs_, rpc_);
    poller_ = std::make_unique<tr::app::SessionPoller>(*core_, timer_maker_);
    watch_dir_ = std::make_unique<tr::app::WatchDir>(*core_, prefs_, timer_maker_, dir_monitor_maker_);
    shut_down_finished_tag_ = core_->shut_down_finished.connect_scoped([this] {
        // `core_` is mid-emit, so tear it down from a later turn of the loop
        Glib::signal_idle().connect(sigc::mem_fun(*this, &Impl::on_shut_down_finished));
    });

    core_->start(start_paused_);
    if (core_->is_config_dir_contended()) {
        app_.quit();
        return;
    }

    /* init the ui manager */
    ui_builder_ = Gtk::Builder::create_from_resource(gtr_get_full_resource_path("transmission-menus.ui"));
    auto const actions = gtr_actions_init(ui_builder_, prefs_, this);

    auto const main_menu = gtr_action_get_object<Gio::Menu>("main-window-menu");
    app_.set_menubar(main_menu);

    /* create main window now to be a parent to any error dialogs */
    wind_ = MainWindow::create(app_, actions, core_, prefs_);
    wind_->set_show_menubar(true);
#if GTKMM_CHECK_VERSION(4, 0, 0)
    wind_->property_maximized().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_main_window_size_allocated));
    wind_->property_default_width().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_main_window_size_allocated));
    wind_->property_default_height().signal_changed().connect(sigc::mem_fun(*this, &Impl::on_main_window_size_allocated));
#else
    wind_->signal_size_allocate().connect(sigc::hide<0>(sigc::mem_fun(*this, &Impl::on_main_window_size_allocated)));
#endif

#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto const shortcut_controller = Gtk::ShortcutController::create(gtr_shortcuts_get_from_menu(main_menu));
    shortcut_controller->set_scope(Gtk::ShortcutScope::GLOBAL);
    wind_->add_controller(shortcut_controller);
#endif

    app_.hold();
    app_setup();

    close_requested_tag_ = core_->close_requested.connect_scoped([] { gtr_action_activate("quit"); });
    credentials_rejected_tag_ = core_->credentials_rejected.connect_scoped([] { gtr_action_activate("change-session"); });
    // As at startup: `main()` reports the busy config dir once the app has quit.
    contended_tag_ = core_->config_dir_contended.connect_scoped([this] { app_.quit(); });
    // A details window's torrent ids name torrents in the stopped session only.
    stopped_tag_ = core_->stopped.connect_scoped([this] { details_.clear(); });

    /* if there's no magnet link handler registered, register us */
    ensure_magnet_handler_exists();

    // After the window exists, so present_window() has something to present.
    core_->publish(std::move(startup_coordinator_), interop_instance_);
}

void Application::on_activate()
{
    Gtk::Application::on_activate();

    impl_->on_activate();
}

void Application::Impl::on_activate()
{
    if (configDirIsContended()) {
        return;
    }

    activation_count_++;

    /* GApplication emits an 'activate' signal when bootstrapping the primary.
     * Ordinarily we handle that by presenting the main window, but if app_setup()
     * hid the window in the notification area, ignore that initial signal... */
    if (is_hidden_ && activation_count_ == 1) {
        return;
    }

    gtr_action_activate("present-main-window");
}

tr::app::AddOptions Application::Impl::handed_add_options() const
{
    auto options = tr::app::AddOptions{};
    if (start_paused_) {
        options.paused = true;
    }

    return options;
}

void Application::Impl::open_handed_files(std::vector<Glib::RefPtr<Gio::File>> const& files)
{
    open_files(files, handed_add_options());
}

void Application::Impl::open_files(std::vector<Glib::RefPtr<Gio::File>> const& files, tr::app::AddOptions const& options)
{
    if (is_shutting_down()) {
        return;
    }

    for (auto const& file : files) {
        if (!core_->request_add(tr::app::AddData{ gtr_add_key(file) }, tr::app::Session::AddPrompt::FromPrefs, options)) {
            gtr_warning(fmt::format("Couldn't add torrent file '{path}'", fmt::arg("path", file->get_parse_name())));
        }
    }
}

bool Application::Impl::add_text(std::string_view const text)
{
    auto const adds = tr::app::AddData::from_text(text);
    for (auto const& add : adds) {
        core_->request_add(add);
    }

    return !std::empty(adds);
}

void Application::on_open(std::vector<Glib::RefPtr<Gio::File>> const& files, Glib::ustring const& hint)
{
    Gtk::Application::on_open(files, hint);

    if (!impl_->configDirIsContended()) {
        impl_->open_handed_files(files);
    }
}

Application::Application(
    std::string const& config_dir,
    tr::app::Prefs& prefs,
    bool const start_paused,
    bool const start_iconified,
    std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator)
    : Gtk::Application{ TR_GTK_APP_ID, TR_GIO_APPLICATION_FLAGS(HANDLES_OPEN) | TR_GIO_APPLICATION_FLAGS(NON_UNIQUE) }
    , impl_{ std::make_unique<Impl>(*this, config_dir, prefs, start_paused, start_iconified, std::move(startup_coordinator)) }
{
}

Application::~Application() = default;

bool Application::configDirIsContended() const noexcept
{
    return impl_->configDirIsContended();
}

void Application::Impl::app_setup()
{
    gtr_actions_set_core(core_);

    /* set up core handlers */
    add_prompt_tag_ = core_->torrent_add_prompt.connect_scoped(&Impl::on_add_prompt, this);
    add_report_tag_ = core_->torrent_add_report.connect_scoped(&Impl::on_add_report, this);
    location_failed_tag_ = core_->torrent_location_failed.connect_scoped(&Impl::on_location_failed, this);
    rename_failed_tag_ = core_->torrent_rename_failed.connect_scoped(&Impl::on_rename_failed, this);
    stats_reset_failed_tag_ = core_->session_stats_reset_failed.connect_scoped(&Impl::on_stats_reset_failed, this);
    add_fetch_tag_ = core_->add_fetch_changed.connect_scoped([this] {
        if (wind_ != nullptr) {
            wind_->set_busy(core_->add_fetch_pending());
        }
    });
    core_->signal_prefs_changed().connect(sigc::mem_fun(*this, &Impl::on_prefs_changed));
    type_changed_tag_ = core_->type_changed.connect_scoped([this] {
        if (msgwin_ != nullptr && !core_->has_message_log()) {
            gtr_window_close_now(*msgwin_); // e.g. while the connection dialog holds a modal grab
        }

        refresh_actions_soon();
    });

    poller_->start();

    /* set up main window */
    main_window_setup();

    /* set up the icon */
    on_prefs_changed(TR_KEY_show_notification_area_icon);

    /* start model update timer */
    timer_ = Glib::signal_timeout().connect_seconds(sigc::mem_fun(*this, &Impl::update_model_loop), RefreshIntervalSeconds);
    update_model_once();

    // A GTK 3 tray takes the icon only after launch, so here the icon's existence stands in for its being shown.
    auto const asked = start_iconified_ ? tr::app::WindowState::Hidden : tr::app::WindowState::Shown;
    if (tr::app::next_presence(asked, tr::app::WindowEvent::Launch, icon_ != nullptr) == tr::app::WindowPresence::HideToTray) {
        hideMainWindow();
    } else {
        wind_->show();
        gtr_action_set_toggled("toggle-main-window", true);
    }
}

void Application::Impl::placeWindowFromPrefs()
{
#if GTKMM_CHECK_VERSION(4, 0, 0)
    wind_->set_default_size(prefs_.get<int>(TR_KEY_main_window_width), prefs_.get<int>(TR_KEY_main_window_height));
#else
    wind_->resize(prefs_.get<int>(TR_KEY_main_window_width), prefs_.get<int>(TR_KEY_main_window_height));
    wind_->move(prefs_.get<int>(TR_KEY_main_window_x), prefs_.get<int>(TR_KEY_main_window_y));
#endif
}

void Application::Impl::presentMainWindow(Glib::ustring const& activation_token)
{
    if (!activation_token.empty()) {
        // GTK spends the token when it presents: startup-notification id on X11,
        // xdg-activation token on Wayland. Without one the compositor may leave the
        // window unfocused.
        wind_->set_startup_id(activation_token);
    }

    gtr_action_set_toggled("toggle-main-window", true);

    if (is_hidden_) {
        is_hidden_ = false;

        gtr_window_set_skip_taskbar_hint(*wind_, false);
    }

    if (!wind_->get_visible()) {
        placeWindowFromPrefs();
        gtr_widget_set_visible(*wind_, true);
    }

    gtr_window_present(wind_);
    gtr_window_raise(*wind_);
}

void Application::Impl::hideMainWindow()
{
    gtr_action_set_toggled("toggle-main-window", false);

    gtr_window_set_skip_taskbar_hint(*wind_, true);
    gtr_widget_set_visible(*wind_, false);
    is_hidden_ = true;
}

void Application::Impl::toggleMainWindow()
{
    if (is_shutting_down()) {
        return;
    }

    auto const presence = tr::app::next_presence(main_window_state(), tr::app::WindowEvent::TrayActivated, tray_shown());
    if (presence == tr::app::WindowPresence::HideToTray) {
        hideMainWindow();
    } else {
        presentMainWindow();
    }
}

tr::app::WindowState Application::Impl::main_window_state() const
{
    if (is_hidden_) {
        return tr::app::WindowState::Hidden;
    }

#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto* const surface = Glib::unwrap(wind_->get_surface());
    auto const is_minimized = GDK_IS_TOPLEVEL(surface) != FALSE &&
        (gdk_toplevel_get_state(GDK_TOPLEVEL(surface)) & GDK_TOPLEVEL_STATE_MINIMIZED) != 0;
#else
    auto const gdk_window = wind_->get_window();
    auto const is_minimized = gdk_window != nullptr && (gdk_window->get_state() & Gdk::WINDOW_STATE_ICONIFIED) != 0;
#endif

    return is_minimized ? tr::app::WindowState::Minimized : tr::app::WindowState::Shown;
}

bool Application::Impl::tray_shown() const
{
    return icon_ != nullptr && icon_->is_shown();
}

bool Application::Impl::winclose()
{
    auto const presence = tr::app::next_presence(main_window_state(), tr::app::WindowEvent::CloseRequested, tray_shown());
    if (presence == tr::app::WindowPresence::Quit) {
        on_app_exit();
    } else {
        hideMainWindow();
    }

    return true; /* don't propagate event further */
}

#if GTKMM_CHECK_VERSION(4, 0, 0)

bool Application::Impl::on_drag_data_received(Glib::ValueBase const& value, double /*x*/, double /*y*/)
{
    if (G_VALUE_HOLDS(value.gobj(), GDK_TYPE_FILE_LIST)) {
        FileListValue files_value;
        files_value.init(value.gobj());
        open_files(FileListHandler::slist_to_vector(files_value.get(), Glib::OwnershipType::OWNERSHIP_NONE));
        return true;
    }

    if (G_VALUE_HOLDS(value.gobj(), StringValue::value_type())) {
        StringValue string_value;
        string_value.init(value.gobj());
        return add_text(string_value.get().raw());
    }

    return false;
}

#else

void Application::Impl::on_drag_data_received(
    Glib::RefPtr<Gdk::DragContext> const& drag_context,
    gint /*x*/,
    gint /*y*/,
    Gtk::SelectionData const& selection_data,
    guint /*info*/,
    guint time_)
{
    if (auto const uris = selection_data.get_uris(); !uris.empty()) {
        auto files = std::vector<Glib::RefPtr<Gio::File>>();
        files.reserve(uris.size());
        std::ranges::transform(uris, std::back_inserter(files), &Gio::File::create_for_uri);

        open_files(files);
    } else {
        add_text(selection_data.get_text().raw());
    }

    drag_context->drag_finish(true, false, time_);
}

#endif

void Application::Impl::main_window_setup()
{
    wind_->signal_selection_changed().connect(sigc::mem_fun(*this, &Impl::refresh_actions_soon));
    refresh_actions_soon();
    // Start All and Pause All read every torrent, not only the selected ones
    core_->signal_torrents_changed().connect(sigc::hide(sigc::hide(sigc::mem_fun(*this, &Impl::refresh_actions_soon))));
    gtr_window_on_close(*wind_, sigc::mem_fun(*this, &Impl::winclose));
    refresh_actions();

    /* register to handle URIs that get dragged onto our main window */
#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto drop_controller = Gtk::DropTarget::create(G_TYPE_INVALID, Gdk::DragAction::COPY);
    drop_controller->set_gtypes({ StringValue::value_type(), GDK_TYPE_FILE_LIST });
    drop_controller->signal_drop().connect(sigc::mem_fun(*this, &Impl::on_drag_data_received), false);
    wind_->add_controller(drop_controller);
#else
    wind_->drag_dest_set(Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
    wind_->drag_dest_add_uri_targets();
    wind_->drag_dest_add_text_targets(); /* links dragged from browsers are text */
    wind_->signal_drag_data_received().connect(sigc::mem_fun(*this, &Impl::on_drag_data_received));
#endif
}

bool Application::Impl::on_shut_down_finished()
{
    closing_progress_tag_.disconnect();
    details_.clear();

    prefs_dialog_.reset();
    session_dialog_.reset();
    msgwin_.reset();
    icon_.reset();
    wind_.reset();

    watch_dir_.reset();
    poller_.reset();
    core_.reset();

    app_.release();
    return false;
}

void Application::Impl::on_app_exit()
{
    // a contended launch is already quitting, and has no window to leave
    if (is_shutting_down() || configDirIsContended()) {
        return;
    }

    refresh_actions_tag_.disconnect();
    update_model_soon_tag_.disconnect();
    timer_.disconnect();

    // The exit ends in `shut_down_finished`, which tears down the rest.
    closing_progress_tag_ = core_->closing_progress.connect_scoped(
        [this](tr_disk_activity const& activity) { on_closing_progress(activity); });
    core_->shut_down([this] {
        auto const message = std::string{ _("Shutting down…") };

        // Tell the desktop why a logout should wait, while the window still exists to name.
        inhibit_logout(message);

        // A widget commits its typed text when it loses focus, so the save that follows gets that text.
        for (auto* const window : Gtk::Window::list_toplevels()) {
            window->unset_focus();
        }

        // The user has quit, so no window stays up while the session closes, dialogs included.
        hideMainWindow();
        for (auto* const window : Gtk::Window::list_toplevels()) {
#if !GTKMM_CHECK_VERSION(4, 0, 0)
            if (window->get_window_type() != Gtk::WINDOW_TOPLEVEL) {
                continue;
            }
#endif
            gtr_widget_set_visible(*window, false);
        }

        wind_->get_display()->flush(); // the save and stop that follow clear a long list, which takes time

        if (icon_ != nullptr) {
            icon_->set_shutting_down(message);
        }
    });
}

void Application::Impl::on_closing_progress(tr_disk_activity const& activity)
{
    auto const status = make_shutdown_status(activity);

    if (wind_ != nullptr) {
        inhibit_logout(status.headline);
    }

    if (icon_ != nullptr) {
        icon_->set_shutting_down(std::empty(status.detail) ? status.headline : status.headline + '\n' + status.detail);
    }
}

// The desktop shows the reason when the user logs out.
// The detail changes too often to show there.
void Application::Impl::inhibit_logout(std::string const& reason)
{
    if (reason == logout_inhibit_reason_) {
        return;
    }

    // Inhibit again before uninhibiting, so that a logout can't slip in between.
    // If that fails, the reason already shown keeps the logout waiting.
    auto const cookie = app_.inhibit(
        *wind_,
        IF_GTKMM4(Gtk::Application::InhibitFlags::LOGOUT, Gtk::APPLICATION_INHIBIT_LOGOUT),
        reason);
    if (cookie == 0U) {
        return;
    }

    logout_inhibit_reason_ = reason;
    if (auto const old_cookie = std::exchange(logout_inhibit_cookie_, cookie); old_cookie != 0U) {
        app_.uninhibit(old_cookie);
    }
}

void Application::Impl::on_add_report(tr::app::Session::AddReport const& report)
{
    // one dialog per list, with a bullet per entry once there are several
    auto const list = [](auto const& entries, auto const& entry_text) {
        auto const leader = std::size(entries) > 1U ? std::string{ "∙ " } : std::string{};

        auto text = std::string{};
        for (auto const& entry : entries) {
            if (!std::empty(text)) {
                text += '\n';
            }

            text += leader;
            text += std::invoke(entry_text, entry);
        }

        return text;
    };

    if (auto const& failed = report.failed; !std::empty(failed)) {
        // picked by count, not ngettext(): no number is shown, and some languages' singular form also covers 21, 31, ...
        show_error(
            std::size(failed) == 1U ? _("Couldn't add torrent") : _("Couldn't add torrents"),
            list(failed, [](auto const& failure) {
                return fmt::format("{:s}\n    {:s}", failure.name, Session::error_text(failure.error));
            }));
    }

    if (auto const& duplicates = report.duplicates; !std::empty(duplicates)) {
        show_error(
            ngettext("Couldn't add duplicate torrent", "Couldn't add duplicate torrents", std::size(duplicates)),
            list(duplicates, &tr::app::Session::AddReport::Duplicate::name));
    }
}

void Application::Impl::on_location_failed(tr::app::Session::LocationError const& error) const
{
    show_error(_("Couldn't move torrent"), fmt::format("{:s}\n    {:s}", error.location, Session::error_text(error.error)));
}

void Application::Impl::on_rename_failed(tr::app::Session::RenameError const& error) const
{
    auto const iter = details_.find(get_details_dialog_key(error.ids));
    Gtk::Window* const parent = iter != std::end(details_) ? iter->second.get() : nullptr;
    show_error(
        fmt::format(
            fmt::runtime(_("Couldn't rename '{old_path}' as '{path}': {error}")),
            fmt::arg("old_path", error.old_path),
            fmt::arg("path", error.new_name),
            fmt::arg("error", Session::error_text(error.error))),
        error.may_fix_by_editing() ? _("Please correct the errors and try again.") : Glib::ustring{},
        parent);
}

void Application::Impl::on_stats_reset_failed(tr::app::RequestError const& error) const
{
    show_error(_("Couldn't reset statistics"), Session::error_text(error));
}

// a modal error box on `parent` (or the main window); `secondary` may be empty
void Application::Impl::show_error(Glib::ustring const& primary, Glib::ustring const& secondary, Gtk::Window* const parent)
    const
{
    if (auto* const target = parent != nullptr ? parent : wind_.get(); target != nullptr) {
        gtr_show_error(*target, primary, secondary);
    }
}

void Application::Impl::on_main_window_focus_in()
{
    if (wind_ != nullptr) {
        gtr_window_set_urgency_hint(*wind_, false);
    }
}

void Application::Impl::on_add_prompt(tr::app::AddData const& add, tr::app::AddOptions const& options)
{
    if (wind_ == nullptr) {
        return;
    }

    auto w = std::shared_ptr<OptionsDialog>(OptionsDialog::create(*wind_, core_, add, options));

    gtr_window_on_close(*w, [w] mutable { w.reset(); });

#if GTKMM_CHECK_VERSION(4, 0, 0)
    auto focus_controller = Gtk::EventControllerFocus::create();
    focus_controller->signal_enter().connect(sigc::mem_fun(*this, &Impl::on_main_window_focus_in));
    w->add_controller(focus_controller);
#else
    w->signal_focus_in_event().connect_notify(sigc::hide<0>(sigc::mem_fun(*this, &Impl::on_main_window_focus_in)));
#endif

    gtr_window_set_urgency_hint(*wind_, true);

    w->show();
}

void Application::Impl::on_prefs_changed(tr_quark const key)
{
    switch (key) {
    case TR_KEY_show_notification_area_icon:
        if (bool const show = prefs_.get<bool>(key); show && icon_ == nullptr) {
            icon_ = SystemTrayIcon::create(*wind_, core_);
        } else if (!show && icon_ != nullptr) {
            icon_.reset();
        }
        break;

    case TR_KEY_alt_speed_enabled:
        gtr_action_set_toggled("alt-speed-enabled", prefs_.get<bool>(key));
        break;

    default:
        break;
    }
}

bool Application::Impl::update_model_once()
{
    /* refresh the main window's statusbar and toolbar buttons */
    if (wind_ != nullptr) {
        wind_->refresh();
    }

    /* update the actions */
    refresh_actions();

    /* update the status tray icon */
    if (icon_ != nullptr) {
        icon_->refresh();
    }

    update_model_soon_tag_.disconnect();
    return false;
}

void Application::Impl::update_model_soon()
{
    if (!update_model_soon_tag_.connected()) {
        update_model_soon_tag_ = Glib::signal_idle().connect(sigc::mem_fun(*this, &Impl::update_model_once));
    }
}

bool Application::Impl::update_model_loop()
{
    if (!is_shutting_down()) {
        update_model_once();
    }

    return !is_shutting_down();
}

void Application::Impl::show_about_dialog()
{
    auto d = std::shared_ptr<AboutDialog>{ AboutDialog::create(*wind_) };
    gtr_window_on_close(*d, [d] mutable { d.reset(); });
    d->show();
}

bool Application::Impl::run_verb_for_selected_torrents(TorrentVerb const verb)
{
    auto ids = get_selected_torrent_ids();
    if (std::empty(ids)) {
        return false;
    }

    (core_.get()->*verb)(std::move(ids));
    return true;
}

void Application::Impl::remove_selected(bool delete_files)
{
    if (auto const l = get_selected_torrent_ids(); !l.empty()) {
        gtr_confirm_remove(*wind_, core_, l, delete_files);
    }
}

void Application::Impl::start_all_torrents()
{
    core_->start_all_torrents();
}

void Application::Impl::pause_all_torrents()
{
    core_->stop_all_torrents();
}

void Application::Impl::copy_magnet_link_to_clipboard(Glib::RefPtr<Torrent> const& torrent) const
{
    core_->fetch_magnet_link(torrent->get_id(), [display = wind_->get_display()](std::string_view const link) {
        auto const magnet = Glib::ustring{ std::string{ link } };

        /* this is The Right Thing for copy/paste... */
        IF_GTKMM4(display->get_clipboard(), Gtk::Clipboard::get_for_display(display, GDK_SELECTION_CLIPBOARD))
            ->set_text(magnet);

        /* ...but people using plain ol' X need this instead */
        IF_GTKMM4(display->get_primary_clipboard(), Gtk::Clipboard::get_for_display(display, GDK_SELECTION_PRIMARY))
            ->set_text(magnet);
    });
}

void gtr_actions_handler(Glib::ustring const& action_name, gpointer user_data)
{
    static_cast<Application::Impl*>(user_data)->actions_handler(action_name);
}

namespace
{

[[nodiscard]] TorrentVerb action_name_to_torrent_verb(std::string_view const action_name)
{
    // action-name -> rpc_method
    auto action_to_rpc = [](std::string_view const in) {
        auto out = std::string{ in };
        std::ranges::transform(out, std::ranges::begin(out), [](auto const ch) { return ch == '-' ? '_' : ch; });
        return out;
    };

    if (auto quark = tr_quark_lookup(action_to_rpc(action_name))) {
        switch (*quark) {
        case TR_KEY_queue_move_bottom:
            return &tr::app::Session::queue_move_bottom;
        case TR_KEY_queue_move_down:
            return &tr::app::Session::queue_move_down;
        case TR_KEY_queue_move_top:
            return &tr::app::Session::queue_move_top;
        case TR_KEY_queue_move_up:
            return &tr::app::Session::queue_move_up;
        case TR_KEY_torrent_reannounce:
            return &tr::app::Session::reannounce_torrents;
        case TR_KEY_torrent_start:
            return &tr::app::Session::start_torrents;
        case TR_KEY_torrent_start_now:
            return &tr::app::Session::start_torrents_now;
        case TR_KEY_torrent_stop:
            return &tr::app::Session::stop_torrents;
        case TR_KEY_torrent_verify:
            return &tr::app::Session::verify_torrents;
        default:
            break;
        }
    }

    return nullptr;
}

} // namespace

void Application::Impl::actions_handler(Glib::ustring const& action_name)
{
    bool changed = false;

    if (action_name == "open-torrent-from-url") {
        gtr_read_clipboard_text([core = core_](Glib::ustring const& selection, Glib::ustring const& clipboard) {
            core->request_add(
                tr::app::AddData::from_clipboard(selection.raw(), clipboard.raw()),
                tr::app::Session::AddPrompt::Always);
        });
    } else if (action_name == "open-torrent") {
        auto w = std::shared_ptr<TorrentFileChooserDialog>(TorrentFileChooserDialog::create(*wind_, core_, prefs_));
        w->signal_response().connect([w](int /*response*/) mutable { w.reset(); });
        w->show();
    } else if (action_name == "show-stats") {
        auto dialog = std::shared_ptr<StatsDialog>(StatsDialog::create(*wind_, core_));
        gtr_window_on_close(*dialog, [dialog] mutable { dialog.reset(); });
        dialog->show();
    } else if (action_name == "donate") {
        gtr_open_uri(TR_PROJ_URL_DONATE);
    } else if (action_name == "pause-all-torrents") {
        pause_all_torrents();
    } else if (action_name == "start-all-torrents") {
        start_all_torrents();
    } else if (action_name == "copy-magnet-link-to-clipboard") {
        wind_->for_each_selected_torrent_until(
            sigc::bind_return(sigc::mem_fun(*this, &Impl::copy_magnet_link_to_clipboard), true));
    } else if (action_name == "relocate-torrent") {
        auto const ids = get_selected_torrent_ids();

        if (!ids.empty()) {
            auto w = std::shared_ptr<RelocateDialog>(RelocateDialog::create(*wind_, core_, ids));
            gtr_window_on_close(*w, [w] mutable { w.reset(); });
            w->show();
        }
    } else if (auto const verb = action_name_to_torrent_verb(action_name.raw())) {
        changed = run_verb_for_selected_torrents(verb);
    } else if (action_name == "open-torrent-folder") {
        wind_->for_each_selected_torrent([this](auto const& torrent) {
            if (auto const path = tr::app::open_folder_path(*core_, torrent->get_shared()); path) {
                gtr_open_file(*path);
            }
        });
    } else if (action_name == "show-torrent-properties") {
        show_details_dialog_for_selected_torrents();
    } else if (action_name == "new-torrent") {
        auto w = std::shared_ptr<MakeDialog>(MakeDialog::create(*wind_, core_, prefs_));
        gtr_window_on_close(*w, [w] mutable { w.reset(); });
        w->show();
    } else if (action_name == "remove-torrent") {
        remove_selected(false);
    } else if (action_name == "delete-torrent") {
        remove_selected(true);
    } else if (action_name == "quit") {
        on_app_exit();
    } else if (action_name == "select-all") {
        wind_->select_all();
    } else if (action_name == "deselect-all") {
        wind_->unselect_all();
    } else if (action_name == "change-session") {
        if (session_dialog_ == nullptr) {
            session_dialog_ = SessionDialog::create(*wind_, core_, prefs_);
            gtr_window_on_close(*session_dialog_, [this] { session_dialog_.reset(); });
        }

        gtr_window_present(session_dialog_);
    } else if (action_name == "edit-preferences") {
        if (prefs_dialog_ == nullptr) {
            prefs_dialog_ = PrefsDialog::create(*wind_, core_, prefs_);
            gtr_window_on_close(*prefs_dialog_, [this] { prefs_dialog_.reset(); });
        }

        gtr_window_present(prefs_dialog_);
    } else if (action_name == "toggle-message-log") {
        if (msgwin_ == nullptr) {
            msgwin_ = MessageLogWindow::create(*wind_, core_, prefs_);
            gtr_window_on_close(*msgwin_, [this] {
                gtr_action_set_toggled("toggle-message-log", false);
                msgwin_.reset();
            });

            gtr_action_set_toggled("toggle-message-log", true);
            msgwin_->show();
        } else {
            msgwin_->close();
        }
    } else if (action_name == "show-about-dialog") {
        show_about_dialog();
    } else if (action_name == "help") {
        gtr_open_uri(tr::app::help_url());
    } else if (action_name == "toggle-main-window") {
        toggleMainWindow();
    } else if (action_name == "present-main-window") {
        presentMainWindow();
    } else {
        gtr_warning(fmt::format("Unhandled action: {}", action_name));
    }

    if (changed) {
        update_model_soon();
    }
}

tr::interop::Reply Application::Impl::LocalInstance::present_window(std::string_view const activation_token)
{
    impl_.presentMainWindow(Glib::ustring{ std::string{ activation_token } });
    return tr::interop::Reply::Yes;
}

bool Application::Impl::add_wire_metainfo(std::string_view const metainfo)
{
    return core_->request_add(
        tr::app::AddData::from_wire_metainfo(metainfo),
        tr::app::Session::AddPrompt::FromPrefs,
        handed_add_options());
}

tr::interop::Reply Application::Impl::LocalInstance::add_metainfo(std::string_view const metainfo)
{
    return impl_.add_wire_metainfo(metainfo) ? tr::interop::Reply::Yes : tr::interop::Reply::No;
}
