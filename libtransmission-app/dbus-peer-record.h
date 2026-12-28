// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <libtransmission/error.h> // tr_error

#include "libtransmission-app/interop.h" // Reply

namespace tr::interop
{

// Gone for ServiceUnknown and NameHasNoOwner, the bus saying nobody owns the name any more, and for
// Disconnected, this process losing the bus. Any other is Unanswered, since a busy client can cause it.
// Matched by name: QDBusError has no type for NameHasNoOwner.
[[nodiscard]] Reply dbus_error_reply(std::string_view error_name) noexcept;

// `${config_dir}/dbus-peer`: how a launch hands a torrent to the client running there.
// Clients must use its bus/iface/path, not hardcoded values, so other products can reach them.
struct DBusPeerRecord {
    std::string bus_name;
    std::string interface;
    std::string path;

    // as org.freedesktop.DBus.GetId reports it; optional, since a record from before this key names no bus.
    // A unique name identifies a connection only together with its bus: the next bus reuses names.
    std::string bus_id;
};

// nullopt if missing, unreadable or ill-formed; for tests, as is write_dbus_peer_record():
// clients call find_dbus_peer() and publish_dbus_peer() instead
[[nodiscard]] std::optional<DBusPeerRecord> read_dbus_peer_record(std::string_view config_dir);

// An empty `bus_id` is left out of the file. On failure, which sets `error`, a later launch
// on this config dir may not find this client. It then starts a second one, or ends on the config
// dir lock if this client runs an embedded session.
bool write_dbus_peer_record(std::string_view config_dir, DBusPeerRecord const& record, tr_error* error = nullptr);

// the connection that owns `name`, or empty; supplied by the transport
using DBusNameOwner = std::function<std::string(std::string_view name)>;

// Whether the client `record` names answers ConfigDir() with a dir within
// DBusPeerProbeTimeout, called on the record's own interface and path.
// select_dbus_peer() asks it only about a record that cannot be placed on a bus,
// since a bus ID settles that without a call.
using DBusPeerProbe = std::function<bool(DBusPeerRecord const& record)>;

// short: a record with no bus may name an unrelated process that never answers.
// A client this slow is treated as one with no record: only its well-known name can still find it.
inline constexpr auto DBusPeerProbeTimeout = std::chrono::seconds{ 3 };

inline constexpr int DBusPeerProbeTimeoutMsec = static_cast<int>(std::chrono::milliseconds{ DBusPeerProbeTimeout }.count());

// A client that may be running in `config_dir`, or nullopt: the caller must check its dir. `self` is this connection's unique name.
// Uses the dbus-peer record if it names a live connection on this bus; a record that can't be
// placed on a bus is used only if `probe` finds a client there. Else the well-known name's owner.
[[nodiscard]] std::optional<DBusPeerRecord> select_dbus_peer(
    std::string_view config_dir,
    std::string_view bus_id,
    std::string_view self,
    DBusNameOwner const& name_owner,
    DBusPeerProbe const& probe);

// A client on D-Bus, called at the names its record gives, which need not be this build's own:
// a client built from other sources names its own interface. The transport supplies how one call travels.
class DBusPeer : public RemoteInstance
{
public:
    // `timeout_msec` goes to every call: -1 for the binding's default, which a merely busy client must be given.
    explicit DBusPeer(DBusPeerRecord record, int timeout_msec = -1) noexcept;

protected:
    DBusPeerRecord const record_;
    int const timeout_msec_;
};

// the transport's `DBusPeer` for a record, with a call timeout
using DBusPeerMaker = std::function<std::unique_ptr<DBusPeer>(DBusPeerRecord record, int timeout_msec)>;

// `select_dbus_peer()`'s client, or null.
// Its probe asks `make`'s peer for ConfigDir(), waiting `DBusPeerProbeTimeoutMsec`.
[[nodiscard]] std::unique_ptr<Instance> find_dbus_peer(
    std::string_view config_dir,
    std::string_view bus_id,
    std::string_view self,
    DBusNameOwner const& name_owner,
    DBusPeerMaker const& make);

// Publishes this client in three steps, in this order:
//  1. the object, so that once either name below resolves, there is something to answer with;
//  2. the well-known name, which is how a caller with no record to read reaches this client;
//  3. the record, which points a later launch on this config dir at this client and no other.
//
// `bus_id` is this bus's ID, or empty when the bus driver did not say. A record
// without it costs every later launch a probe, so transports should supply it.
//
// A false from `register_object` skips steps 2 and 3. A name that resolves to a client with
// no object is worse than no name at all.
// A false from `claim_well_known_name` is not a failure. Another session already owns that
// name and answers there, and callers still reach this client through its record.
void publish_dbus_peer(
    std::string_view config_dir,
    std::string_view bus_id,
    std::string_view unique_name,
    std::function<bool()> const& register_object,
    std::function<bool()> const& claim_well_known_name);

} // namespace tr::interop
