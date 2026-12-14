// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Notify.h"

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/notices.h>
#include <libtransmission-app/session.h>

#include <libtransmission/macros.h>

#include <giomm/asyncresult.h>
#include <giomm/dbusproxy.h>

#include <glibmm/error.h>
#include <glibmm/i18n.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <fmt/format.h>

#include <map>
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

Glib::RefPtr<Gio::DBus::Proxy> proxy;
std::map<guint32, tr::app::Session*> active_notifications; // the session each one's action runs on
tr::app::NoticeService service;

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
        service.add_capability(cap.raw());
    }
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

    if (signal_name == "NotificationClosed") {
        active_notifications.erase(n_it);
    } else if (
        signal_name == "ActionInvoked" && params.get_n_children() > 1 &&
        params.get_child(1).is_of_type(StringVariantType::variant_type())) {
        auto const action_key = Glib::VariantBase::cast_dynamic<StringVariantType>(params.get_child(1)).get();
        if (auto const path = tr::app::run_notice_action(*n_it->second, action_key.raw()); path) {
            gtr_open_file(*path);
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

void notify_callback(Glib::RefPtr<Gio::AsyncResult> const& res, tr::app::Session* const core)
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

    active_notifications.try_emplace(id, core);
}

[[nodiscard]] Glib::ustring action_label(tr::app::Notice::Action const action)
{
    using Action = tr::app::Notice::Action;

    switch (action) {
    case Action::StartNow:
        return _("Start Now");
    case Action::Open:
        return _("Open");
    case Action::None:
        break;
    }

    return {};
}

} // namespace

void gtr_notify(tr::app::Session& core, tr::app::Notice const& notice)
{
    using tr::app::Notice;

    // no notification service, or not yet; dbus_proxy_ready_callback() reports a failure
    if (proxy == nullptr) {
        return;
    }

    auto const summary = notice.kind == Notice::Kind::Added ?
        Glib::ustring{ _("Torrent Added") } :
        Glib::ustring{ ngettext("Torrent Complete", "Torrents Complete", gtr_plural_count(std::size(notice.names))) };

    std::vector<Glib::ustring> actions;
    if (service.offers_action(notice)) {
        actions.emplace_back(notice.action_key);
        actions.emplace_back(action_label(notice.action));
    }

    std::map<Glib::ustring, Glib::VariantBase> hints;
    if (notice.kind == Notice::Kind::Completed) {
        hints.try_emplace("category", StringVariantType::create("transfer.complete"));

        if (notice.sound) {
            hints.try_emplace("sound-name", StringVariantType::create("complete-download"));
        } else {
            hints.try_emplace("suppress-sound", Glib::Variant<bool>::create(true));
        }
    }

    proxy->call(
        "Notify",
        [core = &core](auto& res) { notify_callback(res, core); },
        gtr_variant_tuple(
            Glib::ustring(TR_PROJ_APPNAME_TITLECASE), // app_name
            0U, // replaces_id
            Glib::ustring(TR_GTK_ICON_NAME), // app_icon
            summary, // summary
            Glib::ustring{ service.body(notice) }, // body
            actions,
            hints,
            -1));
}
