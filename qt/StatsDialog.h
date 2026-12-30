// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtCore/QPointer>

#include <QtWidgets/QDialog>

#include "ui_StatsDialog.h"

class QMessageBox;

namespace tr::app
{
class Session;
} // namespace tr::app

class StatsDialog : public QDialog
{
    Q_OBJECT

public:
    explicit StatsDialog(tr::app::Session& session, QWidget* parent = nullptr);

private:
    void updateStats();
    void confirmReset();

    tr::app::Session& session_;

    Ui::StatsDialog ui_ = {};

    // the "Reset your statistics?" prompt, while it is open
    QPointer<QMessageBox> reset_prompt_;

    sigslot::scoped_connection stats_connection_;
    sigslot::scoped_connection stopped_connection_;
};
