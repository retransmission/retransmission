// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <array>

#include <sigslot/signal.hpp>

#include <QtCore/QCoreApplication>
#include <QtCore/QString>

#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session.h>

// Shows the session's failures in message boxes. Its strings are in the "Session" translation context.
class SessionErrors
{
    Q_DECLARE_TR_FUNCTIONS(Session)

public:
    explicit SessionErrors(tr::app::Session& session);

    // why a request failed, in words
    [[nodiscard]] static QString errorText(tr::app::RequestError const& error);

private:
    static void onRenameFailed(tr::app::Session::RenameError const& error);
    static void onLocationFailed(tr::app::Session::LocationError const& error);
    static void onStatsResetFailed(tr::app::RequestError const& error);
    static void onSessionSetFailed(tr::app::RequestError const& error);
    static void onTorrentEditFailed(tr::app::RequestError const& error);
    static void onAddReport(tr::app::Session::AddReport const& report);

    std::array<sigslot::scoped_connection, 6U> connections_;
};
