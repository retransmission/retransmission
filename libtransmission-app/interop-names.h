// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <string_view>

// Names by which clients on one machine find each other: change a value and other builds can't find us.
// The D-Bus service, interface and object path are ours alone; Transmission's clients share the rest.
// Four more live in `libtransmission/macros.h`, and the config dir lock filename in
// `libtransmission/config-dir-lock.cc`, because `transmission-cli` and `transmission-daemon` need them
// and do not link libtransmission-app:
//   TR_PROJ_WEB_SERVER_BASE_PATH          the default RPC and web URL prefix
//   TR_PROJ_SHARED_CONFIG_DIRNAME         the default config dir the clients share
//   TR_PROJ_SHARED_RPC_SESSION_ID_HEADER  the CSRF header a third-party RPC client sends
//   TR_PROJ_SHARED_RPC_VERSION_HEADER     the version header it reads back

// Macros, because Q_CLASSINFO and QStringLiteral need a literal token, not a constexpr value.
// The interface is spelled out, not derived from the service name, so a fork that renames
// the service can decide whether to rename the interface too.
// Ours alone, not Transmission's: two products on one bus name would fight over it, and a
// desktop matches a window to its launcher by the application id built from them.
// A caller reads the running client's names from its `dbus-peer` record, so handoff still crosses
// products; a client that publishes no record is reachable only by one built with these names.
#define TR_INTEROP_DBUS_SERVICE_NAME "org.retransmission.Retransmission"
#define TR_INTEROP_DBUS_INTERFACE_NAME "org.retransmission.Retransmission"
#define TR_INTEROP_DBUS_OBJECT_PATH "/org/retransmission/Retransmission"

// transmission-qt.idl and dist/msi/components/QtClient.wxs spell it out too; keep in sync
#define TR_INTEROP_COM_CLASS_ID "{0e2c952c-0597-491f-ba26-249d7e6fab49}"

#define TR_INTEROP_METHOD_ADD_METAINFO "AddMetainfo"
#define TR_INTEROP_METHOD_PRESENT_WINDOW "PresentWindow"
#define TR_INTEROP_METHOD_PRESENT_WINDOW_WITH_TOKEN "PresentWindowWithToken"
#define TR_INTEROP_METHOD_CONFIG_DIR "ConfigDir"

namespace tr::interop
{

inline constexpr std::string_view DBusIntrospectionXml =
    "<node>"
    "<interface name='" TR_INTEROP_DBUS_INTERFACE_NAME
    "'>"
    "<method name='" TR_INTEROP_METHOD_ADD_METAINFO
    "'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>"
    "<method name='" TR_INTEROP_METHOD_PRESENT_WINDOW
    "'><arg type='b' direction='out'/></method>"
    "<method name='" TR_INTEROP_METHOD_PRESENT_WINDOW_WITH_TOKEN
    "'><arg type='s' direction='in'/><arg type='b' direction='out'/></method>"
    "<method name='" TR_INTEROP_METHOD_CONFIG_DIR
    "'><arg type='s' direction='out'/></method>"
    "</interface>"
    "</node>";

// OLE item moniker, delimiter "!": this prefix plus the canonical config dir, one entry per dir
inline constexpr std::string_view ComConfigMonikerPrefix = "Transmission.ConfigDir:";

// Names and signatures (see DBusIntrospectionXml) are both part of the contract.
// - AddMetainfo: a URL or magnet link as itself, or a torrent file's contents base64'd
// - PresentWindow: third-party scripts call it, so its name can't change
// - PresentWindowWithToken: the caller's activation token; a caller with one tries this first,
//   falling back to PresentWindow only when this goes unanswered
// - ConfigDir: the canonical config dir, defined below
inline constexpr std::string_view MethodAddMetainfo = TR_INTEROP_METHOD_ADD_METAINFO;
inline constexpr std::string_view MethodPresentWindow = TR_INTEROP_METHOD_PRESENT_WINDOW;
inline constexpr std::string_view MethodPresentWindowWithToken = TR_INTEROP_METHOD_PRESENT_WINDOW_WITH_TOKEN;
inline constexpr std::string_view MethodConfigDir = TR_INTEROP_METHOD_CONFIG_DIR;

// The canonical config dir: the path the OS reports for the directory itself.
// Clients that normalize differently disagree about whether they serve the same dir.
//   - POSIX:   realpath(3)
//   - Windows: GetFinalPathNameByHandleW() with FILE_NAME_NORMALIZED | VOLUME_NAME_DOS,
//              minus the `\\?\` prefix, with `\\?\UNC\` rewritten to `\\`; this is the
//              on-disk spelling, so the filesystem decides its case, not the caller
// A dir that doesn't exist yet canonicalizes to itself made absolute, and no further.
// `tr::interop::canonical_config_dir()` implements this rule. Nothing else should.
// D-Bus re-canonicalizes both ends before comparing; COM matches the moniker item exactly.

// in the config dir; see dbus-peer-record.h
inline constexpr std::string_view PeerRecordFilename = "dbus-peer";

// held from giving up on delegating until this launch can be delegated to,
// so two launches racing on one config dir can't both start
inline constexpr std::string_view StartupLockFilename = "lock.startup";

} // namespace tr::interop
