// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Notify.h"

#include "GtkCompat.h"
#include "Prefs.h"
#include "Session.h"
#include "Utils.h"

#include <libtransmission-app/open-path.h>

#include <libtransmission/macros.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <giomm/asyncresult.h>
#include <giomm/dbusproxy.h>

#include <glibmm/error.h>
#include <glibmm/i18n.h>
#include <glibmm/markup.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <fmt/format.h>

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;

using StringVariantType = Glib::Variant<Glib::ustring>;
using StringListVariantType = Glib::Variant<std::vector<Glib::ustring>>;
using UInt32VariantType = Glib::Variant<guint32>;

namespace
{

auto const NotificationsDbusName = "org.freedesktop.Notifications"sv; // TODO(C++20): Use ""s
auto const NotificationsDbusCoreObject = "/org/freedesktop/Notifications"sv; // TODO(C++20): Use ""s
auto const NotificationsDbusCoreInterface = "org.freedesktop.Notifications"sv; // TODO(C++20): Use ""s

struct TrNotification {
    Glib::RefPtr<Session> core;
    tr_torrent_id_t torrent_id = {};
};

Glib::RefPtr<Gio::DBus::Proxy> proxy;
std::map<guint32, TrNotification> active_notifications;
bool server_supports_actions = false;
bool server_supports_body_markup = false;

void get_capabilities_callback(Glib::RefPtr<Gio::AsyncResult> const& res)
{
    auto result = Glib::VariantContainerBase();

    try {
        result = proxy->call_finish(res);
    } catch (Glib::Error const&) {
        return;
    }

    if (!result || result.get_n_children() != 1 || !result.get_child(0).is_of_type(StringListVariantType::variant_type())) {
        return;
    }

    auto const caps = Glib::VariantBase::cast_dynamic<StringListVariantType>(result.get_child(0)).get();

    for (auto const& cap : caps) {
        if (cap == "actions") {
            server_supports_actions = true;
        } else if (cap == "body-markup") {
            server_supports_body_markup = true;
        }
    }
}

// A server that supports body markup parses the body as markup, so a name with '&' or '<' must be escaped.
[[nodiscard]] Glib::ustring make_body(std::string_view const text)
{
    auto body = Glib::ustring{ std::string{ text } };
    return server_supports_body_markup ? Glib::Markup::escape_text(body) : body;
}

void g_signal_callback(
    Glib::ustring const& /*sender_name*/,
    Glib::ustring const& signal_name,
    Glib::VariantContainerBase params)
{
    g_return_if_fail(params.get_n_children() > 0 && params.get_child(0).is_of_type(UInt32VariantType::variant_type()));

    auto const id = Glib::VariantBase::cast_dynamic<UInt32VariantType>(params.get_child(0)).get();
    auto const n_it = active_notifications.find(id);

    if (n_it == active_notifications.end()) {
        return;
    }

    auto const& n = n_it->second;

    if (signal_name == "NotificationClosed") {
        active_notifications.erase(n_it);
    } else if (
        signal_name == "ActionInvoked" && params.get_n_children() > 1 &&
        params.get_child(1).is_of_type(StringVariantType::variant_type())) {
        auto const* const tor = n.core->torrents().find(n.torrent_id);
        if (tor == nullptr) {
            return;
        }

        auto const action = Glib::VariantBase::cast_dynamic<StringVariantType>(params.get_child(1)).get();

        if (action == "open") {
            if (auto const path = tr::app::open_torrent_path(*n.core, *tor); path) {
                gtr_open_file(*path);
            }
        } else if (action == "start-now") {
            n.core->start_torrents_now({ n.torrent_id });
        }
    }
}

void dbus_proxy_ready_callback(Glib::RefPtr<Gio::AsyncResult> const& res)
{
    try {
        proxy = Gio::DBus::Proxy::create_for_bus_finish(res);
    } catch (Glib::Error const& e) {
        gtr_warning(
            fmt::format(
                "Couldn't create proxy for '{bus}': {error} ({error_code})",
                fmt::arg("bus", NotificationsDbusName),
                fmt::arg("error", TR_GLIB_EXCEPTION_WHAT(e)),
                fmt::arg("error_code", e.code())));
        return;
    }

    proxy->signal_signal().connect(&g_signal_callback);
    proxy->call("GetCapabilities", &get_capabilities_callback);
}

} // namespace

void gtr_notify_init()
{
    Gio::DBus::Proxy::create_for_bus(
        TR_GIO_DBUS_BUS_TYPE(SESSION),
        std::string(NotificationsDbusName),
        std::string(NotificationsDbusCoreObject),
        std::string(NotificationsDbusCoreInterface),
        &dbus_proxy_ready_callback,
        {},
        TR_GIO_DBUS_PROXY_FLAGS(DO_NOT_LOAD_PROPERTIES));
}

namespace
{

void notify_callback(Glib::RefPtr<Gio::AsyncResult> const& res, TrNotification const& n)
{
    auto result = Glib::VariantContainerBase();

    try {
        result = proxy->call_finish(res);
    } catch (Glib::Error const&) {
        return;
    }

    if (!result || result.get_n_children() != 1 || !result.get_child(0).is_of_type(UInt32VariantType::variant_type())) {
        return;
    }

    auto const id = Glib::VariantBase::cast_dynamic<UInt32VariantType>(result.get_child(0)).get();

    active_notifications.try_emplace(id, n);
}

} // namespace

void gtr_notify_torrent_completed(Glib::RefPtr<Session> const& core, tr::app::Prefs const& prefs, tr_torrent_id_t const tor_id)
{
    if (!prefs.get<bool>(TR_KEY_torrent_complete_notification_enabled)) {
        return;
    }

    // no notification service, or not yet; dbus_proxy_ready_callback() reports a failure
    if (proxy == nullptr) {
        return;
    }

    auto const* const tor = core->torrents().find(tor_id);
    if (tor == nullptr) {
        return;
    }

    auto const n = TrNotification{ .core = core, .torrent_id = tor_id };

    std::vector<Glib::ustring> actions;
    if (server_supports_actions && tr::app::can_open_path(*core, *tor)) {
        actions.emplace_back("open");
        actions.emplace_back(tr::app::opens_file(*tor) ? _("Open File") : _("Open Folder"));
    }

    std::map<Glib::ustring, Glib::VariantBase> hints;
    hints.try_emplace("category", StringVariantType::create("transfer.complete"));

    if (prefs.get<bool>(TR_KEY_torrent_complete_sound_enabled)) {
        hints.try_emplace("sound-name", StringVariantType::create("complete-download"));
    } else {
        hints.try_emplace("suppress-sound", Glib::Variant<bool>::create(true));
    }

    proxy->call(
        "Notify",
        [n](auto& res) { notify_callback(res, n); },
        gtr_variant_tuple(
            Glib::ustring(TR_PROJ_APPNAME_TITLECASE), // app_name
            0U, // replaces_id
            Glib::ustring(TR_GTK_ICON_NAME), // app_icon
            Glib::ustring(_("Torrent Complete")), // summary
            make_body(tor->name()), // body
            actions,
            hints,
            -1));
}

void gtr_notify_torrent_added(Glib::RefPtr<Session> const& core, tr::app::Prefs const& prefs, tr_torrent_id_t const tor_id)
{
    // no notification service, or not yet; dbus_proxy_ready_callback() reports a failure
    if (proxy == nullptr) {
        return;
    }

    if (!prefs.get<bool>(TR_KEY_torrent_added_notification_enabled)) {
        return;
    }

    auto const* const tor = core->torrents().find(tor_id);
    if (tor == nullptr) {
        return;
    }

    std::vector<Glib::ustring> actions;
    if (server_supports_actions) {
        actions.emplace_back("start-now");
        actions.emplace_back(_("Start Now"));
    }

    auto const n = TrNotification{ .core = core, .torrent_id = tor_id };

    proxy->call(
        "Notify",
        [n](auto& res) { notify_callback(res, n); },
        gtr_variant_tuple(
            Glib::ustring(TR_PROJ_APPNAME_TITLECASE), // app_name
            0U, // replaces
            Glib::ustring(TR_GTK_ICON_NAME), // icon_name
            Glib::ustring(_("Torrent Added")), //  summary
            make_body(tor->name()), // body
            actions,
            std::map<Glib::ustring, Glib::VariantBase>(),
            -1));
}
