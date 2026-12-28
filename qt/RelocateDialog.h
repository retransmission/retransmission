// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtWidgets/QDialog>

#include <libtransmission-app/torrent-list.h>

#include "ui_RelocateDialog.h"

namespace tr::app
{
class Session;
} // namespace tr::app

class RelocateDialog : public QDialog
{
    Q_OBJECT

public:
    RelocateDialog(tr::app::Session& session, tr::app::TorrentList::Ids ids, QWidget* parent = nullptr);

private slots:
    void onSetLocation();

private:
    void setLocationWidget(bool is_local);
    void updateLocality();
    [[nodiscard]] QString newLocation() const;

    tr::app::Session& session_;
    tr::app::TorrentList::Ids const ids_;

    Ui::RelocateDialog ui_ = {};
    sigslot::scoped_connection type_changed_connection_;
    sigslot::scoped_connection stopped_connection_;
    sigslot::scoped_connection renumbered_connection_;
};
