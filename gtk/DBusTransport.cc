// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "GtkCompat.h"
#include "Utils.h"

#include <libtransmission-app/dbus-peer-record.h>
#include <libtransmission-app/interop-names.h>
#include <libtransmission-app/interop.h>

#include <libtransmission/log.h>

#include <giomm/dbusconnection.h>
#include <giomm/dbuserrorutils.h>

#include <glibmm/error.h>
#include <glibmm/ustring.h>
#include <glibmm/variant.h>

#include <fmt/format.h>

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gio/gio.h>

#include <glib.h> // g_utf8_validate()

namespace
{

class DBusTransport final : public tr::interop::Transport
{
public:
    explicit DBusTransport(std::string config_dir);
    ~DBusTransport() override;

    DBusTransport(DBusTransport&&) = delete;
    DBusTransport(DBusTransport const&) = delete;
    DBusTransport& operator=(DBusTransport&&) = delete;
    DBusTransport& operator=(DBusTransport const&) = delete;

    void publish(tr::interop::Instance& self) override;

    [[nodiscard]] std::unique_ptr<tr::interop::Instance> find_other_instance() override;

private:
    void on_method_call(
        Glib::RefPtr<Gio::DBus::Connection> const& connection,
        Glib::ustring const& sender,
        Glib::ustring const& object_path,
        Glib::ustring const& interface_name,
        Glib::ustring const& method_name,
        Glib::VariantContainerBase const& parameters,
        Glib::RefPtr<Gio::DBus::MethodInvocation> const& invocation);

    std::string const config_dir_;

    tr::interop::Instance* published_ = nullptr;
    Glib::RefPtr<Gio::DBus::Connection> connection_;
    std::unique_ptr<Gio::DBus::InterfaceVTable> vtable_;
    guint registration_id_ = 0U;
    bool owns_service_name_ = false;
};

// NOLINTBEGIN(bugprone-throwing-static-initialization,cert-err58-cpp)
auto const service_name = Glib::ustring{ TR_INTEROP_DBUS_SERVICE_NAME };
auto const object_path = Glib::ustring{ TR_INTEROP_DBUS_OBJECT_PATH };

auto const bus_driver_name = Glib::ustring{ "org.freedesktop.DBus" };
auto const bus_driver_path = Glib::ustring{ "/org/freedesktop/DBus" };
// NOLINTEND(bugprone-throwing-static-initialization,cert-err58-cpp)

[[nodiscard]] Glib::RefPtr<Gio::DBus::Connection> session_bus()
{
    try {
        return Gio::DBus::Connection::get_sync(TR_GIO_DBUS_BUS_TYPE(SESSION));
    } catch (Glib::Error const&) {
        return {};
    }
}

[[nodiscard]] bool is_valid_utf8(std::string_view const sv) noexcept
{
    return g_utf8_validate(std::data(sv), static_cast<gssize>(std::size(sv)), nullptr) != FALSE;
}

[[nodiscard]] Glib::ustring to_ustring(std::string_view const sv)
{
    return { std::string{ sv } };
}

// nothing when the reply is malformed; throws what the call throws
// `timeout_msec` is GDBus's: -1 for its default, which a merely busy client must be given
template<typename T>
[[nodiscard]] std::optional<T> first_value_or_throw(
    Glib::RefPtr<Gio::DBus::Connection> const& connection,
    Glib::ustring const& path,
    Glib::ustring const& interface,
    Glib::ustring const& method,
    Glib::VariantContainerBase const& params,
    Glib::ustring const& service,
    int const timeout_msec = -1)
{
    auto const result = connection->call_sync(path, interface, method, params, service, timeout_msec);

    // The interface and path come from another client's peer record, so nothing constrains them.
    // GDBus refuses a name it considers malformed by returning no reply and setting no error,
    // and an answer of the wrong type means a client that doesn't speak this interface.
    return gtr_variant_child<T>(result, 0U);
}

template<typename T>
[[nodiscard]] std::optional<T> first_value(
    Glib::RefPtr<Gio::DBus::Connection> const& connection,
    Glib::ustring const& path,
    Glib::ustring const& interface,
    Glib::ustring const& method,
    Glib::VariantContainerBase const& params,
    Glib::ustring const& service,
    int const timeout_msec = -1)
{
    try {
        return first_value_or_throw<T>(connection, path, interface, method, params, service, timeout_msec);
    } catch (Glib::Error const&) {
        return std::nullopt;
    }
}

template<typename T, typename... Args>
[[nodiscard]] std::optional<T> bus_driver_call(
    Glib::RefPtr<Gio::DBus::Connection> const& connection,
    Glib::ustring const& method,
    Args const&... args)
{
    return first_value<T>(connection, bus_driver_path, bus_driver_name, method, gtr_variant_tuple(args...), bus_driver_name);
}

// asks the bus: a recorded name that comes back unowned belongs to a client that
// has exited, and is not worth a method call's timeout
[[nodiscard]] Glib::ustring name_owner(Glib::RefPtr<Gio::DBus::Connection> const& connection, Glib::ustring const& name)
{
    return bus_driver_call<Glib::ustring>(connection, "GetNameOwner", name).value_or(Glib::ustring{});
}

[[nodiscard]] std::string bus_id(Glib::RefPtr<Gio::DBus::Connection> const& connection)
{
    return bus_driver_call<Glib::ustring>(connection, "GetId").value_or(Glib::ustring{}).raw();
}

// True when this connection became the name's primary owner.
[[nodiscard]] bool request_name(Glib::RefPtr<Gio::DBus::Connection> const& connection, Glib::ustring const& name)
{
    auto constexpr DoNotQueue = guint32{ 4U }; // DBUS_NAME_FLAG_DO_NOT_QUEUE
    auto constexpr PrimaryOwner = guint32{ 1U }; // DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER

    return bus_driver_call<guint32>(connection, "RequestName", name, DoNotQueue) == PrimaryOwner;
}

class DBusInstance final : public tr::interop::DBusPeer
{
public:
    DBusInstance(Glib::RefPtr<Gio::DBus::Connection> connection, tr::interop::DBusPeerRecord record, int const timeout_msec)
        : DBusPeer{ std::move(record), timeout_msec }
        , connection_{ std::move(connection) }
    {
    }

private:
    // Only a valid reply proves this endpoint implements the method.
    template<typename T>
    [[nodiscard]] std::optional<T> call(std::string_view const method, std::optional<std::string_view> const arg) const
    {
        if (arg && !is_valid_utf8(*arg)) {
            return {};
        }

        auto const params = arg ? gtr_variant_tuple(to_ustring(*arg)) : Glib::VariantContainerBase{};
        return first_value_or_throw<T>(
            connection_,
            to_ustring(record_.path),
            to_ustring(record_.interface),
            to_ustring(method),
            params,
            to_ustring(record_.bus_name),
            timeout_msec_);
    }

    [[nodiscard]] tr::interop::Reply call_bool(std::string_view const method, std::optional<std::string_view> const arg)
        override
    {
        try {
            auto const value = call<bool>(method, arg);
            if (!value) {
                return tr::interop::Reply::Unanswered;
            }

            return *value ? tr::interop::Reply::Yes : tr::interop::Reply::No;
        } catch (Glib::Error const& e) {
            // Empty for an error that did not come over D-Bus, which proves nothing.
            return tr::interop::dbus_error_reply(Gio::DBus::ErrorUtils::get_remote_error(e).raw());
        }
    }

    [[nodiscard]] std::optional<std::string> call_string(std::string_view const method) override
    {
        try {
            auto const value = call<Glib::ustring>(method, std::nullopt);
            return value ? std::optional{ value->raw() } : std::nullopt;
        } catch (Glib::Error const&) {
            return {};
        }
    }

    Glib::RefPtr<Gio::DBus::Connection> const connection_;
};

} // namespace

DBusTransport::DBusTransport(std::string config_dir)
    : config_dir_{ std::move(config_dir) }
{
}

DBusTransport::~DBusTransport()
{
    // Clear this first. A still-registered object would otherwise keep answering calls
    // while we destroy the transport.
    published_ = nullptr;

    // Release the well-known name before unregistering the object so no caller resolves
    // the name to an exported path that is already gone.
    if (connection_ && owns_service_name_) {
        auto* arg = g_variant_new_string(service_name.c_str());
        if (auto* const reply = g_dbus_connection_call_sync(
                connection_->gobj(),
                bus_driver_name.c_str(),
                bus_driver_path.c_str(),
                bus_driver_name.c_str(),
                "ReleaseName",
                g_variant_new_tuple(&arg, 1),
                nullptr,
                G_DBUS_CALL_FLAGS_NONE,
                -1,
                nullptr,
                nullptr);
            reply != nullptr) {
            g_variant_unref(reply);
        }
        owns_service_name_ = false;
    }

    if (connection_ && registration_id_ != 0U) {
        connection_->unregister_object(registration_id_);
        registration_id_ = 0U;
    }
}

void DBusTransport::on_method_call(
    Glib::RefPtr<Gio::DBus::Connection> const& /*connection*/,
    Glib::ustring const& /*sender*/,
    Glib::ustring const& /*object_path*/,
    Glib::ustring const& /*interface_name*/,
    Glib::ustring const& method_name,
    Glib::VariantContainerBase const& parameters,
    Glib::RefPtr<Gio::DBus::MethodInvocation> const& invocation)
{
    // GDBus dispatches on the main context that registered the object, the GTK mainloop,
    // so the Instance may touch widgets safely.
    auto const reply_bool = [&invocation](bool const value) {
        invocation->return_value(gtr_variant_tuple(value));
    };

    auto const& method = method_name.raw();

    if (method == tr::interop::MethodPresentWindow) {
        reply_bool(published_ != nullptr && published_->present_window({}) == tr::interop::Reply::Yes);
    } else if (method == tr::interop::MethodPresentWindowWithToken) {
        auto token = Glib::Variant<Glib::ustring>{};
        parameters.get_child(token, 0U);
        reply_bool(published_ != nullptr && published_->present_window(token.get().raw()) == tr::interop::Reply::Yes);
    } else if (method == tr::interop::MethodAddMetainfo) {
        auto metainfo = Glib::Variant<Glib::ustring>{};
        parameters.get_child(metainfo, 0U);
        reply_bool(published_ != nullptr && published_->add_metainfo(metainfo.get().raw()) == tr::interop::Reply::Yes);
    } else if (method == tr::interop::MethodConfigDir) {
        auto const dir = published_ != nullptr ? published_->config_dir() : std::string{};
        if (!is_valid_utf8(dir)) {
            invocation->return_dbus_error("org.freedesktop.DBus.Error.InvalidArgs", "config directory is not valid UTF-8");
            return;
        }
        invocation->return_value(gtr_variant_tuple(to_ustring(dir)));
    } else {
        invocation->return_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", "no such method");
    }
}

void DBusTransport::publish(tr::interop::Instance& self)
{
    auto const connection = session_bus();
    if (!connection) {
        return;
    }

    published_ = &self;

    tr::interop::publish_dbus_peer(
        config_dir_,
        bus_id(connection),
        connection->get_unique_name().raw(),
        [this, &connection] {
            try {
                // register_object() takes its own reference on the interface info.
                // Only the vtable has to outlive the registration.
                auto const node_info = Gio::DBus::NodeInfo::create_for_xml(to_ustring(tr::interop::DBusIntrospectionXml));
                vtable_ = std::make_unique<Gio::DBus::InterfaceVTable>(sigc::mem_fun(*this, &DBusTransport::on_method_call));
                registration_id_ = connection->register_object(object_path, node_info->lookup_interface(), *vtable_);
            } catch (Glib::Error const& e) {
                tr_logAddWarn(fmt::format("couldn't register {:s}: {:s}", object_path.raw(), std::string{ e.what() }));
                return false;
            }

            connection_ = connection;
            return true;
        },
        [this, &connection] {
            owns_service_name_ = request_name(connection, service_name);
            return owns_service_name_;
        });
}

std::unique_ptr<tr::interop::Instance> DBusTransport::find_other_instance()
{
    auto const connection = session_bus();
    if (!connection) {
        return {};
    }

    return tr::interop::find_dbus_peer(
        config_dir_,
        bus_id(connection),
        connection->get_unique_name().raw(),
        [&connection](std::string_view const name) { return name_owner(connection, to_ustring(name)).raw(); },
        [&connection](tr::interop::DBusPeerRecord record, int const timeout_msec) {
            return std::make_unique<DBusInstance>(connection, std::move(record), timeout_msec);
        });
}

namespace tr::interop
{

std::unique_ptr<Transport> make_transport(std::string_view const config_dir)
{
    return std::make_unique<DBusTransport>(std::string{ config_dir });
}

} // namespace tr::interop
