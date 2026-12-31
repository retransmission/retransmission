// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtCore/QObject>
#include <QtCore/QString>

#include "libtransmission/macros.h"

#include <libtransmission-app/interop-names.h>
#include <libtransmission-app/interop.h>

// Forwards QtDBus and ActiveQt calls to this process's Instance; policy belongs to tr::interop.
// Calls arrive on the GUI thread, so the Instance may touch widgets:
// QtDBus uses the registering thread, and apartment-threaded COM marshals to the main thread.
class InteropObject : public QObject
{
    Q_OBJECT

#ifdef ENABLE_DBUS_INTEROP
    // the interface this build exports; a peer record may point callers at another client's
    Q_CLASSINFO("D-Bus Interface", TR_INTEROP_DBUS_INTERFACE_NAME)
#endif

#ifdef ENABLE_COM_INTEROP
    Q_CLASSINFO("ClassID", TR_INTEROP_COM_CLASS_ID)
    // The interface id is ActiveQt registration internals, not wire contract.
    Q_CLASSINFO("InterfaceID", "{9402f54f-4906-4f20-ad73-afcfeb5b228d}")
    Q_CLASSINFO("RegisterObject", "yes")
    Q_CLASSINFO("CoClassAlias", "QtClient")
    Q_CLASSINFO("Description", TR_PROJ_APPNAME_TITLECASE)
#endif

public:
    // QAxFactory passes only a parent when it constructs COM objects,
    // so those objects answer for whatever publish_instance() named.
    explicit InteropObject(QObject* parent = nullptr);
    explicit InteropObject(tr::interop::Instance& instance, QObject* parent = nullptr);

    // the Instance that factory-built InteropObjects answer for; clear it before the Instance dies
    // NOLINTNEXTLINE(readability-identifier-naming): spelled like the tr::interop API it serves
    static void publish_instance(tr::interop::Instance* instance) noexcept;

public slots:
    // NOLINTBEGIN(readability-identifier-naming)
    [[nodiscard]] bool PresentWindow() const;

    // PresentWindow plus the caller's activation token, so focus can follow the caller's launch;
    // interop-names.h says when a caller uses which
    [[nodiscard]] bool PresentWindowWithToken(QString const& activation_token) const;

    [[nodiscard]] bool AddMetainfo(QString const& metainfo) const;

    // canonical absolute path; callers use it to avoid handing a launch to a client serving another session
    // interop-names.h has the normalization contract
    [[nodiscard]] QString ConfigDir() const;
    // NOLINTEND(readability-identifier-naming)

private:
    [[nodiscard]] tr::interop::Instance* currentInstance() const noexcept;

    tr::interop::Instance* const instance_;
};
