// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "SystemTrayIcon.h"

#include "Actions.h"
#include "Utils.h"

#include <libtransmission-app/session.h>
#include <libtransmission-app/transfer-stats.h>

#include <libtransmission/macros.h>

#include <glibmm/i18n.h>
#include <glibmm/ustring.h>

#if !GTKMM_CHECK_VERSION(4, 0, 0)
#include <gtkmm/icontheme.h>
#include <gtkmm/menu.h>

#include <giomm/menu.h>

#include <glibmm/miscutils.h>
#if !defined(HAVE_APPINDICATOR)
#include <gtkmm/statusicon.h>
#endif
#endif

#include <string>

#ifdef HAVE_APPINDICATOR
#ifdef APPINDICATOR_IS_AYATANA
#include <libayatana-appindicator/app-indicator.h>
#else
#include <libappindicator/app-indicator.h>
#endif
#endif

#if defined(HAVE_APPINDICATOR) && defined(GDK_WINDOWING_X11)
// last, so that Xlib's macros, such as `None`, can't clash with names in the other headers
#include <gdk/gdkx.h>
#endif

#ifdef HAVE_APPINDICATOR
#define TR_SYS_TRAY_IMPL_APPINDICATOR
#elif !GTKMM_CHECK_VERSION(4, 0, 0)
#define TR_SYS_TRAY_IMPL_STATUS_ICON
#else
#define TR_SYS_TRAY_IMPL_NONE
#endif

namespace
{

#if !defined(TR_SYS_TRAY_IMPL_NONE)
auto constexpr TrayIconName = TR_PROJ_APPNAME "-tray-icon";
#endif

#if defined(TR_SYS_TRAY_IMPL_APPINDICATOR)
auto constexpr AppName = TR_GTK_EXECUTABLE_NAME;
#endif

} // namespace

class SystemTrayIcon::Impl
{
public:
    Impl(Gtk::Window& main_window, tr::app::Session& core);
    Impl(Impl&&) = delete;
    Impl(Impl const&) = delete;
    Impl& operator=(Impl&&) = delete;
    Impl& operator=(Impl const&) = delete;
#if defined(TR_SYS_TRAY_IMPL_NONE)
    ~Impl() = default;
#else
    ~Impl();
#endif

    void refresh(tr::app::TransferStats const& stats);
    void set_shutting_down(std::string const& message);
    [[nodiscard]] bool is_shown() const;

private:
#if defined(TR_SYS_TRAY_IMPL_STATUS_ICON)
    static void activated();
    void popup(guint button, guint when);

    [[nodiscard]] std::string make_tooltip_text(tr::app::TransferStats const& stats) const;

    tr::app::Session& core_;
#endif

#if !defined(TR_SYS_TRAY_IMPL_NONE)
    Gtk::Menu* menu_ = nullptr;
#endif

#if defined(TR_SYS_TRAY_IMPL_APPINDICATOR)
    AppIndicator* indicator_ = nullptr;
#elif defined(TR_SYS_TRAY_IMPL_STATUS_ICON)
    Glib::RefPtr<Gtk::StatusIcon> icon_;
#endif
};

#if !defined(TR_SYS_TRAY_IMPL_NONE)

SystemTrayIcon::Impl::~Impl()
{
#if defined(TR_SYS_TRAY_IMPL_APPINDICATOR)
    g_object_unref(indicator_);
#endif

    if (menu_ != nullptr && menu_->get_attach_widget() != nullptr) {
        menu_->detach();
    }
}

#endif

#if defined(TR_SYS_TRAY_IMPL_APPINDICATOR)

void SystemTrayIcon::Impl::refresh(tr::app::TransferStats const& /*stats*/)
{
}

void SystemTrayIcon::Impl::set_shutting_down(std::string const& message)
{
    app_indicator_set_title(indicator_, message.c_str());
    menu_->set_sensitive(false);
}

bool SystemTrayIcon::Impl::is_shown() const
{
    auto connected = gboolean{ FALSE };
    g_object_get(indicator_, "connected", &connected, nullptr);
    if (connected != FALSE) {
        return true;
    }

    // Without a StatusNotifier host, AppIndicator falls back to an XEmbed icon, which only X11 has.
    // Nothing says whether a tray took that icon, so on X11 it counts as shown.
#if defined(GDK_WINDOWING_X11)
    return GDK_IS_X11_DISPLAY(gdk_display_get_default()) != FALSE;
#else
    return false;
#endif
}

#elif defined(TR_SYS_TRAY_IMPL_STATUS_ICON)

void SystemTrayIcon::Impl::activated()
{
    gtr_action_activate("toggle-main-window");
}

void SystemTrayIcon::Impl::popup(guint /*button*/, guint /*when*/)
{
    menu_->popup_at_pointer(nullptr);
}

void SystemTrayIcon::Impl::refresh(tr::app::TransferStats const& stats)
{
    icon_->set_tooltip_text(make_tooltip_text(stats));
}

void SystemTrayIcon::Impl::set_shutting_down(std::string const& message)
{
    icon_->set_tooltip_text(message);
    menu_->set_sensitive(false);
}

bool SystemTrayIcon::Impl::is_shown() const
{
    return icon_->is_embedded();
}

std::string SystemTrayIcon::Impl::make_tooltip_text(tr::app::TransferStats const& stats) const
{
    using tr::app::TrayTip;

    switch (tr::app::tray_tip(stats, core_.has_network_error())) {
    case TrayTip::NetworkError:
        return _("Network error");
    case TrayTip::Speeds:
        return tr::app::speeds_text(stats.speed_down, stats.speed_up);
    case TrayTip::SpeedUp:
        return tr::app::speed_up_text(stats.speed_up);
    case TrayTip::Idle:
        return _("Idle");
    }

    return {};
}

#endif

namespace
{

#if !defined(TR_SYS_TRAY_IMPL_NONE)

[[nodiscard]] Glib::ustring getIconName()
{
    auto const icon = Gtk::IconTheme::get_default()->lookup_icon(TrayIconName, 48, Gtk::ICON_LOOKUP_USE_BUILTIN);
    return icon && !icon.get_filename().empty() ? TrayIconName : TR_GTK_ICON_NAME;
}

#endif

} // namespace

SystemTrayIcon::SystemTrayIcon(Gtk::Window& main_window, tr::app::Session& core)
    : impl_(std::make_unique<Impl>(main_window, core))
{
}

SystemTrayIcon::~SystemTrayIcon() = default;

void SystemTrayIcon::refresh([[maybe_unused]] tr::app::TransferStats const& stats)
{
#if !defined(TR_SYS_TRAY_IMPL_NONE)
    impl_->refresh(stats);
#endif
}

void SystemTrayIcon::set_shutting_down([[maybe_unused]] std::string const& message)
{
#if !defined(TR_SYS_TRAY_IMPL_NONE)
    impl_->set_shutting_down(message);
#endif
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static): it reads `impl_` where a tray can exist
bool SystemTrayIcon::is_shown() const
{
#if !defined(TR_SYS_TRAY_IMPL_NONE)
    return impl_->is_shown();
#else
    return false;
#endif
}

bool SystemTrayIcon::is_available()
{
#if !defined(TR_SYS_TRAY_IMPL_NONE)
    return true;
#else
    return false;
#endif
}

std::unique_ptr<SystemTrayIcon> SystemTrayIcon::create(Gtk::Window& main_window, tr::app::Session& core)
{
    return is_available() ? std::make_unique<SystemTrayIcon>(main_window, core) : nullptr;
}

SystemTrayIcon::Impl::Impl([[maybe_unused]] Gtk::Window& main_window, [[maybe_unused]] tr::app::Session& core)
#if defined(TR_SYS_TRAY_IMPL_STATUS_ICON)
    : core_(core)
#endif
{
#if !defined(TR_SYS_TRAY_IMPL_NONE)
    auto const icon_name = getIconName();

    // This item names the app, so it gets its label here, where the name can be filled in.
    auto const show_section = gtr_action_get_object<Gio::Menu>("icon-popup-show-section");
    show_section->remove_all();
    show_section->append(gtr_with_app_name(_("_Show {appname}")), "win.toggle-main-window");

    menu_ = Gtk::make_managed<Gtk::Menu>(gtr_action_get_object<Gio::Menu>("icon-popup"));
    menu_->attach_to_widget(main_window);
#endif

#if defined(TR_SYS_TRAY_IMPL_APPINDICATOR)
    indicator_ = app_indicator_new(AppName, icon_name.c_str(), APP_INDICATOR_CATEGORY_SYSTEM_SERVICES);
    app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_ACTIVE);
    app_indicator_set_menu(indicator_, Glib::unwrap(menu_));
    app_indicator_set_title(indicator_, Glib::get_application_name().c_str());
#elif defined(TR_SYS_TRAY_IMPL_STATUS_ICON)
    icon_ = Gtk::StatusIcon::create(icon_name);
    icon_->signal_activate().connect(&Impl::activated);
    icon_->signal_popup_menu().connect(sigc::mem_fun(*this, &Impl::popup));
#endif
}
