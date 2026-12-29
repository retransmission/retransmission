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
#include <giomm/cancellable.h>
#include <giomm/dbusproxy.h>

#include <glibmm/error.h>
#include <glibmm/i18n.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <sigc++/connection.h>

#include <fmt/format.h>
#include <sigslot/signal.hpp>

#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

using StringVariantType = Glib::Variant<Glib::ustring>;

namespace
{

auto constexpr* NotificationsDbusName = "org.freedesktop.Notifications";
auto constexpr* NotificationsDbusCoreObject = "/org/freedesktop/Notifications";
auto constexpr* NotificationsDbusCoreInterface = "org.freedesktop.Notifications";

Glib::RefPtr<Gio::DBus::Proxy> proxy;
Glib::RefPtr<Gio::Cancellable> cancellable;
sigc::connection signal_conn;
std::map<guint32, tr::app::Session*> active_notifications; // the session each one's action runs on
std::unordered_map<tr::app::Session*, sigslot::scoped_connection> session_stops;
tr::app::NoticeService service;

void forget_session(tr::app::Session* const core)
{
    std::erase_if(active_notifications, [core](auto const& entry) { return entry.second == core; });
    session_stops.erase(core);
}

void get_capabilities_callback(Glib::RefPtr<Gio::AsyncResult> const& res, Glib::RefPtr<Gio::Cancellable> const& op_cancellable)
{
    if (!proxy || op_cancellable->is_cancelled() || op_cancellable != cancellable) {
        return;
    }

    auto result = Glib::VariantContainerBase();

    try {
        result = proxy->call_finish(res);
    } catch (Glib::Error const&) {
        return;
    }

    if (auto const caps = gtr_variant_child<std::vector<Glib::ustring>>(result, 0U)) {
        for (auto const& cap : *caps) {
            service.add_capability(cap.raw());
        }
    }
}

void g_signal_callback(
    Glib::ustring const& /*sender_name*/,
    Glib::ustring const& signal_name,
    Glib::VariantContainerBase const& params)
{
    if (signal_name != "NotificationClosed" && signal_name != "ActionInvoked") {
        return;
    }

    auto const id = gtr_variant_child<guint32>(params, 0U);
    if (!id) {
        return;
    }

    auto const n_it = active_notifications.find(*id);
    if (n_it == active_notifications.end()) {
        return;
    }

    if (signal_name == "NotificationClosed") {
        active_notifications.erase(n_it);
    } else if (auto const action_key = gtr_variant_child<Glib::ustring>(params, 1U)) {
        if (auto const path = tr::app::run_notice_action(*n_it->second, action_key->raw()); path) {
            gtr_open_file(*path);
        }
    }
}

void dbus_proxy_ready_callback(Glib::RefPtr<Gio::AsyncResult> const& res, Glib::RefPtr<Gio::Cancellable> const& op_cancellable)
{
    Glib::RefPtr<Gio::DBus::Proxy> created;
    try {
        created = Gio::DBus::Proxy::create_for_bus_finish(res);
    } catch (Glib::Error const& e) {
        if (!op_cancellable->is_cancelled()) {
            gtr_warning(
                fmt::format(
                    "Couldn't create proxy for '{bus}': {error} ({error_code})",
                    fmt::arg("bus", NotificationsDbusName),
                    fmt::arg("error", TR_GLIB_EXCEPTION_WHAT(e)),
                    fmt::arg("error_code", e.code())));
        }
        return;
    }

    if (op_cancellable->is_cancelled() || op_cancellable != cancellable) {
        return;
    }

    proxy = std::move(created);
    signal_conn = proxy->signal_signal().connect(&g_signal_callback);
    proxy->call("GetCapabilities", [op = cancellable](auto& cap_res) { get_capabilities_callback(cap_res, op); }, cancellable);
}

} // namespace

void gtr_notify_init()
{
    gtr_notify_shutdown();
    cancellable = Gio::Cancellable::create();

    Gio::DBus::Proxy::create_for_bus(
        TR_GIO_DBUS_BUS_TYPE(SESSION),
        NotificationsDbusName,
        NotificationsDbusCoreObject,
        NotificationsDbusCoreInterface,
        [op = cancellable](auto& res) { dbus_proxy_ready_callback(res, op); },
        cancellable,
        {},
        TR_GIO_DBUS_PROXY_FLAGS(DO_NOT_LOAD_PROPERTIES));
}

void gtr_notify_shutdown()
{
    if (cancellable) {
        cancellable->cancel();
        cancellable = {};
    }
    signal_conn.disconnect();
    active_notifications.clear();
    session_stops.clear();
    service = {};
    proxy = {};
}

namespace
{

void notify_callback(
    Glib::RefPtr<Gio::AsyncResult> const& res,
    Glib::RefPtr<Gio::Cancellable> const& op_cancellable,
    tr::app::Session* const core)
{
    if (!proxy || op_cancellable->is_cancelled() || op_cancellable != cancellable) {
        return;
    }

    auto result = Glib::VariantContainerBase();

    try {
        result = proxy->call_finish(res);
    } catch (Glib::Error const&) {
        return;
    }

    if (!session_stops.contains(core)) {
        return;
    }

    if (auto const id = gtr_variant_child<guint32>(result, 0U)) {
        active_notifications.try_emplace(*id, core);
    }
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
    if (proxy == nullptr || !cancellable) {
        return;
    }

    // picked by count, not ngettext(): no number is shown, and some languages' singular form also covers 21, 31, ...
    auto const summary = notice.kind == Notice::Kind::Added ?
        Glib::ustring{ _("Torrent Added") } :
        Glib::ustring{ std::size(notice.names) == 1U ? _("Torrent Complete") : _("Torrents Complete") };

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

    auto const params = gtr_variant_tuple(
        Glib::ustring(TR_PROJ_APPNAME_TITLECASE), // app_name
        0U, // replaces_id
        Glib::ustring(TR_GTK_ICON_NAME), // app_icon
        summary, // summary
        Glib::ustring{ service.body(notice) }, // body
        actions,
        hints,
        -1);

    if (actions.empty()) {
        proxy->call("Notify", cancellable, params);
        return;
    }

    session_stops.try_emplace(&core, core.stopped.connect_scoped([core_ptr = &core] { forget_session(core_ptr); }));
    proxy->call(
        "Notify",
        [op = cancellable, core_ptr = &core](auto& res) { notify_callback(res, op, core_ptr); },
        cancellable,
        params);
}
