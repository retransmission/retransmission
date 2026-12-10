// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtCore/QString>
#include <QtCore/QTimer>

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/add-prompt.h>
#include <libtransmission-app/file-tree-controller.h>

#include "BaseDialog.h"
#include "ui_OptionsDialog.h"

namespace tr::app
{
class Session;
} // namespace tr::app

class OptionsDialog : public BaseDialog
{
    Q_OBJECT

public:
    // `addme` and `preset`, the choices the dialog starts with, are what `torrent_add_prompt` fired with
    OptionsDialog(
        tr::app::Session& session,
        tr::app::AddData addme,
        tr::app::AddOptions const& preset,
        QWidget* parent = nullptr);

private slots:
    void onAccepted();

    void onDestinationChanged();

private:
    void reload();
    void updateAcceptButton();
    void setDestinationWidget(bool is_local);
    void updateRecentPaths();
    void updateWidgetsLocality();

    // the folder to add to, as the shown widget has it
    [[nodiscard]] QString destination() const;
    void clearSource();

    QTimer edit_timer_;
    tr::app::Session& session_;
    tr::app::AddPrompt prompt_;
    tr::app::FileTreeController files_; // the source's files, with the user's choices
    Ui::OptionsDialog ui_ = {};

    sigslot::scoped_connection type_changed_connection_;
    sigslot::scoped_connection recent_paths_connection_;
    sigslot::scoped_connection prompt_changed_connection_;
    sigslot::scoped_connection prompt_ended_connection_;
};
