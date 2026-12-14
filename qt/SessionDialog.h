// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtGui/QWidgetList>

#include <libtransmission-app/session-source.h>

#include "BaseDialog.h"
#include "ui_SessionDialog.h"

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

class SessionDialog : public BaseDialog
{
    Q_OBJECT

public:
    SessionDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent = nullptr);
    ~SessionDialog() override = default;
    SessionDialog(SessionDialog&&) = delete;
    SessionDialog(SessionDialog const&) = delete;
    SessionDialog& operator=(SessionDialog&&) = delete;
    SessionDialog& operator=(SessionDialog const&) = delete;

public slots:
    // QDialog
    void accept() override;

private slots:
    void resensitize() const;

private:
    [[nodiscard]] tr::app::SessionSource source() const;

    tr::app::Session& session_;

    Ui::SessionDialog ui_ = {};

    QWidgetList remote_widgets_;
    QWidgetList auth_widgets_;
};
