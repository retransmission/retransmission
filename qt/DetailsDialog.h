// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <optional>
#include <vector>

#include <sigslot/signal.hpp>

#include <QtCore/QString>
#include <QtCore/QTimer>

#include <libtransmission-app/keyed-rows.h>
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/rpc-client.h> // RequestError
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-details.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>

#include "BaseDialog.h"
#include "Timer.h"
#include "TrackerModel.h"
#include "ui_DetailsDialog.h"

class QResizeEvent;

namespace tr::app
{
class Prefs;
} // namespace tr::app

class TrackerDelegate;

class DetailsDialog : public BaseDialog
{
    Q_OBJECT

public:
    DetailsDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent = nullptr);
    DetailsDialog(DetailsDialog&&) = delete;
    DetailsDialog(DetailsDialog const&) = delete;
    DetailsDialog& operator=(DetailsDialog&&) = delete;
    DetailsDialog& operator=(DetailsDialog const&) = delete;
    ~DetailsDialog() override;

    void setIds(tr::app::TorrentList::Ids ids);

    QSize sizeHint() const override
    {
        return QSize{ 440, 460 };
    }

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    class PeerItem;

    void initPeersTab();
    void initTrackerTab();
    void initInfoTab();
    void initFilesTab();
    void initOptionsTab();

    // redraws `parts`, with any others due, once the debounce interval passes
    void scheduleRefreshUI(tr::app::DetailsParts const& parts);
    void refreshUI(tr::app::DetailsParts const& parts, bool reset = false);
    // redraws everything for torrents other than the ones shown until now
    void resetUI();
    // tells `details_` which part the current tab shows
    void showCurrentTab();

    void bindPrefCheckBox(QAbstractButton* check, tr_quark key);

    [[nodiscard]] std::vector<size_t> selectedTrackerRows() const;
    void refreshTrackerButtons();
    void onTrackersRemoved(std::optional<tr::app::RequestError> const& error);

    void refreshTitle(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshInfo(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshOptions(std::vector<tr::app::Torrent const*> const& torrents, bool reset = false);
    void dropSpinTyping();
    void refreshPeers(std::vector<tr::app::Torrent const*> const& torrents);
    void refreshLabels();
    void setCommentText(QString const& text);

    // The Info tab's words for a field's values. Members, so `TR_FORMAT` finds this class's `tr()`.
    [[nodiscard]] static QString haveString(tr::app::TorrentInfo::Have const& have);
    [[nodiscard]] static QString sizeString(tr::app::TorrentInfo::Size const& size);
    [[nodiscard]] static QString originString(tr::app::TorrentInfo::Origin const& origin);
    [[nodiscard]] static QString lastActivityString(tr::app::TorrentInfo::LastActivity const& last_activity);

private slots:
    void refreshPref(tr_quark key);

    void commitLabels();

    void onAddTrackerClicked();
    void onEditTrackersClicked();
    void onRemoveTrackerClicked();

    void refreshSeedLimitSpins();
    void onIdleLimitChanged();

private:
    tr::app::Session& session_;
    tr::app::Prefs& prefs_;

    QtTimerMaker timer_maker_;
    tr::app::TorrentDetails details_{ session_, timer_maker_ };

    Ui::DetailsDialog ui_ = {};

    QTimer ui_debounce_timer_;
    tr::app::DetailsParts pending_parts_; // to redraw when the debounce timer fires
    tr::app::LabelsField labels_field_;
    std::optional<QString> comment_text_;

    TrackerDelegate* tracker_delegate_ = {};
    tr::app::TrackerRows trackers_{ session_, details_, prefs_ };
    // destroys before `trackers_`, detaching from `ui_.trackersView` before ~QDialog() hides
    TrackerModel tracker_model_{ trackers_ };
    sigslot::scoped_connection trackers_removed_connection_;

    tr::app::KeyedRows<tr::app::PeerKey, PeerItem*> peers_;

    QIcon const icon_encrypted_ = QIcon{ QStringLiteral(":/icons/encrypted.svg") };

    sigslot::scoped_connection details_changed_connection_;
    sigslot::scoped_connection details_ids_connection_;
    sigslot::scoped_connection prefs_connection_;

    static int prev_tab_index;
};
