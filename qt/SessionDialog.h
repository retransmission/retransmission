// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtWidgets/QDialog>

#include <libtransmission-app/session-source.h>

#include "ui_SessionDialog.h"

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

class SessionDialog : public QDialog
{
    Q_OBJECT

public:
    SessionDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent = nullptr);

    // Says that a local session can't start while another program uses its config dir.
    void showConfigDirBusy();

    void accept() override;

private:
    void resensitize() const;
    [[nodiscard]] tr::app::SessionSource source() const;

    tr::app::Session& session_;

    Ui::SessionDialog ui_ = {};
};
