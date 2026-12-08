// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <optional>

#include <libtransmission/announce-list.h>

#include <libtransmission-app/torrent-creator.h>

#include "BaseDialog.h"
#include "Timer.h"
#include "ui_MakeDialog.h"

class QAbstractButton;
class Prefs;
class Session;

class MakeDialog : public BaseDialog
{
    Q_OBJECT

public:
    MakeDialog(Session& session, Prefs& prefs, QWidget* parent = nullptr);
    ~MakeDialog() override = default;
    MakeDialog(MakeDialog&&) = delete;
    MakeDialog(MakeDialog const&) = delete;
    MakeDialog& operator=(MakeDialog&&) = delete;
    MakeDialog& operator=(MakeDialog const&) = delete;

protected:
    // QWidget
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private slots:
    void onSourceChanged();
    void makeTorrent();
    void onPieceSizeUpdated(int value);

private:
    [[nodiscard]] QString getSource() const;
    void updatePiecesLabel();
    void showTrackersError(tr_announce_list::ParseError const& error);

    Session& session_;
    Prefs& prefs_;

    Ui::MakeDialog ui_ = {};

    QtTimerMaker timer_maker_;
    std::optional<tr::app::TorrentCreator> creator_;
};
