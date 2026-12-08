// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QUrl>

#include <QtWidgets/QMessageBox>

#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session.h>

#include "Prefs.h"
#include "RpcClient.h"

class Session
    : public QObject
    , public tr::app::Session
{
    Q_OBJECT

public:
    Session(QString const& config_dir, Prefs& prefs, RpcClient& rpc);
    Session(Session&&) = delete;
    Session(Session const&) = delete;
    Session& operator=(Session&&) = delete;
    Session& operator=(Session const&) = delete;
    ~Session() override;

    [[nodiscard]] QUrl getRemoteUrl() const;

    void copyMagnetLinkToClipboard(int torrent_id);

    // why a request failed, in words
    [[nodiscard]] static QString errorText(tr::app::RequestError const& error);

public slots:
    void launchWebInterface() const;

signals:
    void dataReadProgress();
    void dataSendProgress();
    void networkResponse();
    void httpAuthenticationRequired();

private:
    void onRenameFailed(RenameError const& error) const;
    void onLocationFailed(LocationError const& error) const;
    void onStatsResetFailed(tr::app::RequestError const& error) const;
    void onAddReport(AddReport const& report) const;
    // `text` is rich text, so escape the values in it. With no `detail`, it must open with a tag:
    // macOS's native box, used then, shows untagged text as plain text, entities and all.
    // `detail` is plain text.
    void showMessage(QMessageBox::Icon icon, QString const& title, QString const& text, QString const& detail = {}) const;

    sigslot::scoped_connection rename_failed_connection_;
    sigslot::scoped_connection location_failed_connection_;
    sigslot::scoped_connection stats_reset_failed_connection_;
    sigslot::scoped_connection add_report_connection_;
};
