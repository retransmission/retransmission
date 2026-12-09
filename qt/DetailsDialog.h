// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sigslot/signal.hpp>

#include <QtCore/QString>
#include <QtCore/QTimer>

#include <libtransmission-app/keyed-rows.h>
#include <libtransmission-app/open-path.h> // PathKind
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/rpc-client.h> // RequestError
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>

#include "BaseDialog.h"
#include "Session.h"
#include "Timer.h"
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

    [[nodiscard]] std::vector<tr::app::TrackerRef> selectedTrackers() const;
    void refreshTrackerButtons();
    void onTrackersRemoved(std::optional<tr::app::RequestError> const& error);

    void refreshTitle(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshInfo(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshLabels();
    void setCommentText(QString const& text);

    // The Info tab's words for a field's values. Members, so `TR_FORMAT` finds this class's `tr()`.
    [[nodiscard]] static QString haveString(tr::app::TorrentInfo::Have const& have);
    [[nodiscard]] static QString sizeString(tr::app::TorrentInfo::Size const& size);
    [[nodiscard]] static QString originString(tr::app::TorrentInfo::Origin const& origin);
    [[nodiscard]] static QString lastActivityString(tr::app::TorrentInfo::LastActivity const& last_activity);

private slots:
    void refreshPref(tr_quark key);
    void refreshUI();

    // Details tab
    void commitLabels();

    // Tracker tab
    void onAddTrackerClicked();
    void onEditTrackersClicked();
    void onRemoveTrackerClicked();

    // Files tab
    void onFilePriorityChanged(std::vector<tr_file_index_t> const& files, tr_priority_t priority);
    void onFileWantedChanged(std::vector<tr_file_index_t> const& files, bool wanted);
    void onPathEdited(QString const& old_path, QString const& new_name);
    void onOpenRequested(std::string const& subpath, tr::app::PathKind kind) const;

    // Options tab
    void onIdleLimitChanged();

private:
    Session& session_;
    Prefs& prefs_;

    QtTimerMaker timer_maker_;
    tr::app::TorrentDetails details_{ session_, timer_maker_ };

    Ui::DetailsDialog ui_ = {};

    QTimer ui_debounce_timer_;
    tr::app::LabelsField labels_field_;
    std::optional<QString> comment_text_;

    TrackerModel* tracker_model_ = {};
    TrackerModelFilter* tracker_filter_ = {};
    TrackerDelegate* tracker_delegate_ = {};
    tr::app::TrackerEditor remove_trackers_{ session_ };
    sigslot::scoped_connection trackers_removed_connection_;

    tr::app::KeyedRows<tr::app::PeerKey, PeerItem*> peers_;

    QIcon const icon_encrypted_ = QIcon{ QStringLiteral(":/icons/encrypted.svg") };

    sigslot::scoped_connection details_changed_connection_;
    sigslot::scoped_connection stopped_connection_;

    static int prev_tab_index;
};
