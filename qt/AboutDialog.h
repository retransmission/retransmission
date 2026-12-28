// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <QtWidgets/QDialog>

#include "ui_AboutDialog.h"

namespace tr::app
{
class Session;
} // namespace tr::app

class AboutDialog : public QDialog
{
    Q_OBJECT

public:
    explicit AboutDialog(tr::app::Session& session, QWidget* parent = nullptr);

private:
    Ui::AboutDialog ui_{};
};
