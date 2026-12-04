// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <sigslot/signal.hpp>

#include <QtCore/QString>
#include <QtCore/QTimer>

#include <libtransmission-app/keyed-rows.h>
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>

#include "BaseDialog.h"
#include "Session.h"
#include "Timer.h"
#include "Typedefs.h"
#include "ui_DetailsDialog.h"

class QResizeEvent;

class Prefs;
class TrackerDelegate;
class TrackerModel;
class TrackerModelFilter;

class DetailsDialog : public BaseDialog
{
    Q_OBJECT

public:
    DetailsDialog(Session& session, Prefs& prefs, QWidget* parent = nullptr);
    DetailsDialog(DetailsDialog&&) = delete;
    DetailsDialog(DetailsDialog const&) = delete;
    DetailsDialog& operator=(DetailsDialog&&) = delete;
    DetailsDialog& operator=(DetailsDialog const&) = delete;
    ~DetailsDialog() override;

    void setIds(tr::app::TorrentList::Ids ids);

    // QWidget
    QSize sizeHint() const override
    {
        return QSize{ 440, 460 };
    }

protected:
    // QWidget
    void resizeEvent(QResizeEvent* event) override;

private:
    class PeerItem;

    void initPeersTab();
    void initTrackerTab();
    void initInfoTab();
    void initFilesTab() const;
    void initOptionsTab();

    // refreshUI() once the debounce interval passes, unless one is already due
    void scheduleRefreshUI();

    // Keeps a checkbox and a boolean pref in sync
    void bindPrefCheckBox(QAbstractButton* check, tr_quark key);

private slots:
    void refreshPref(tr_quark key);
    void refreshUI();

    // Details tab
    void onButtonBoxClicked(QAbstractButton* button);

    // Tracker tab
    void onTrackerSelectionChanged();
    void onAddTrackerClicked();
    void onEditTrackersClicked();
    void onRemoveTrackerClicked();
    void onTrackerListEdited(QString const& tracker_list);

    // Files tab
    void onFilePriorityChanged(file_indices_t const& file_indices, int priority);
    void onFileWantedChanged(file_indices_t const& file_indices, bool wanted);
    void onPathEdited(QString const& old_path, QString const& new_name);
    void onOpenRequested(QString const& path) const;

    // Options tab
    void onIdleLimitChanged();

private:
    Session& session_;
    Prefs& prefs_;

    QtTimerMaker timer_maker_;
    tr::app::TorrentDetails details_{ session_, timer_maker_ };

    Ui::DetailsDialog ui_ = {};

    QTimer ui_debounce_timer_;
    bool labels_need_refresh_ = true;
    QString labels_baseline_;

    TrackerModel* tracker_model_ = {};
    TrackerModelFilter* tracker_filter_ = {};
    TrackerDelegate* tracker_delegate_ = {};

    tr::app::KeyedRows<tr::app::PeerKey, PeerItem*> peers_;

    QIcon const icon_encrypted_ = QIcon{ QStringLiteral(":/icons/encrypted.svg") };

    sigslot::scoped_connection details_changed_connection_;

    static int prev_tab_index;
};
