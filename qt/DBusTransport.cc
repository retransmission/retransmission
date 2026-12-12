// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <QtCore/QString>
#include <QtCore/QtDebug>

#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusConnectionInterface>
#include <QtDBus/QDBusError>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusReply>

#include <libtransmission-app/dbus-peer-record.h>
#include <libtransmission-app/interop-names.h>
#include <libtransmission-app/interop.h>

#include "InteropObject.h"
#include "Utils.h"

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
    std::string const config_dir_;
    std::unique_ptr<InteropObject> object_;
};

// NOLINTBEGIN(cert-err58-cpp)
auto const ServiceName = QStringLiteral(TR_INTEROP_DBUS_SERVICE_NAME);
auto const ObjectPath = QStringLiteral(TR_INTEROP_DBUS_OBJECT_PATH);
// NOLINTEND(cert-err58-cpp)

class DBusInstance final : public tr::interop::DBusPeer
{
public:
    using DBusPeer::DBusPeer;

private:
    [[nodiscard]] QDBusMessage call(std::string_view const method, std::optional<std::string_view> const arg) const
    {
        auto request = QDBusMessage::createMethodCall(
            QString::fromStdString(record_.bus_name),
            QString::fromStdString(record_.path),
            QString::fromStdString(record_.interface),
            Utils::qstringFromUtf8(method));
        if (arg) {
            request.setArguments({ Utils::qstringFromUtf8(*arg) });
        }

        return QDBusConnection::sessionBus().call(request, QDBus::Block, timeout_msec_);
    }

    [[nodiscard]] tr::interop::Reply call_bool(std::string_view const method, std::optional<std::string_view> const arg)
        override
    {
        auto const reply = QDBusReply<bool>{ call(method, arg) };
        if (reply.isValid()) {
            return reply.value() ? tr::interop::Reply::Yes : tr::interop::Reply::No;
        }

        return tr::interop::dbus_error_reply(reply.error().name().toStdString());
    }

    // Only a valid reply proves this endpoint implements the method.
    [[nodiscard]] std::optional<std::string> call_string(std::string_view const method) override
    {
        auto const reply = QDBusReply<QString>{ call(method, std::nullopt) };
        return reply.isValid() ? std::optional{ reply.value().toStdString() } : std::nullopt;
    }
};

// The ID of the bus this connection is on, or empty if the bus driver did not say.
[[nodiscard]] std::string bus_id(QDBusConnection const& bus)
{
    auto* const iface = bus.interface();
    return iface != nullptr ? QDBusReply<QString>{ iface->call(QStringLiteral("GetId")) }.value().toStdString() : std::string{};
}

} // namespace

DBusTransport::DBusTransport(std::string config_dir)
    : config_dir_{ std::move(config_dir) }
{
}

DBusTransport::~DBusTransport() = default;

void DBusTransport::publish(tr::interop::Instance& self)
{
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return;
    }

    tr::interop::publish_dbus_peer(
        config_dir_,
        bus_id(bus),
        bus.baseService().toStdString(),
        [this, &self, &bus] {
            object_ = std::make_unique<InteropObject>(self);
            if (bus.registerObject(ObjectPath, object_.get(), QDBusConnection::ExportAllSlots)) {
                return true;
            }

            qWarning() << "couldn't register" << qPrintable(ObjectPath);
            return false;
        },
        [&bus] { return bus.registerService(ServiceName); });
}

std::unique_ptr<tr::interop::Instance> DBusTransport::find_other_instance()
{
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return {};
    }

    return tr::interop::find_dbus_peer(
        config_dir_,
        bus_id(bus),
        bus.baseService().toStdString(),
        [&bus](std::string_view const name) {
            auto const* const iface = bus.interface();
            return iface != nullptr ?
                QDBusReply<QString>{ iface->serviceOwner(Utils::qstringFromUtf8(name)) }.value().toStdString() :
                std::string{};
        },
        [](tr::interop::DBusPeerRecord record, int const timeout_msec) {
            return std::make_unique<DBusInstance>(std::move(record), timeout_msec);
        });
}

namespace tr::interop
{

std::unique_ptr<Transport> make_transport(std::string_view const config_dir)
{
    return std::make_unique<DBusTransport>(std::string{ config_dir });
}

} // namespace tr::interop
