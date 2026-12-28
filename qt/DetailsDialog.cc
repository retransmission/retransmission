// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "DetailsDialog.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <ctime>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <QtCore/QCoreApplication> // Q_DECLARE_TR_FUNCTIONS
#include <QtCore/QDateTime>
#include <QtCore/QItemSelectionModel>
#include <QtCore/QList>
#include <QtCore/QLocale>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QResizeEvent>

#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTreeWidgetItem>

#include <libtransmission/announce-list.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include <libtransmission-app/option-field.h>
#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>

#include "BaseDialog.h"
#include "ColumnResizer.h"
#include "Formatter.h"
#include "NativeIcon.h"
#include "OptionSpinBox.h"
#include "SessionErrors.h"
#include "Speed.h"
#include "SqueezeLabel.h"
#include "TorrentDelegate.h"
#include "TrackerDelegate.h"
#include "TrackerModel.h"
#include "TrFormat.h"
#include "ui_TrackersDialog.h"
#include "Utils.h"

using tr::app::PeerColumn;
using tr::app::PeerFlag;
using tr::app::PeerListItem;
using tr::app::Torrent;

namespace
{

using tr::app::TrackerTextForm;

// a title's "[*]" marks where a modified window shows '*'; "[*][*]" shows "[*]"
[[nodiscard]] QString escapeTitle(QString title)
{
    return title.replace(QStringLiteral("[*]"), QStringLiteral("[*][*]"));
}

// stays open until the session takes the edit, so a bad line or a refused edit can be fixed
class TrackersDialog : public BaseDialog
{
    // its words are the details dialog's
    Q_DECLARE_TR_FUNCTIONS(DetailsDialog)

public:
    // Add for `torrents`, or Edit for the one in it. Deletes itself when closed.
    TrackersDialog(
        tr::app::Session& session,
        TrackerTextForm::Mode const mode,
        std::span<tr::app::Torrent const* const> const torrents,
        QWidget* const parent)
        : BaseDialog{ parent }
        , form_{ session, mode, torrents }
        , done_connection_{ form_.done().connect_scoped(&TrackersDialog::onDone, this) }
        , stopped_connection_{ session.stopped.connect_scoped([this] { close(); }) }
    {
        ui_.setupUi(this);
        setAttribute(Qt::WA_DeleteOnClose);

        if (mode == TrackerTextForm::Mode::Edit) {
            auto const& torrent = *torrents.front();
            setWindowTitle(escapeTitle(TR_FORMAT("{torrent_name} - Edit Trackers", fmt::arg("torrent_name", torrent.name()))));
            ui_.trackerList->setPlainText(Utils::qstringFromUtf8(torrent.tracker_list().sv()));
        } else {
            setWindowTitle(tr("Add URL(s)"));
            // each added tracker gets a tier of its own, so the tier hints don't apply
            ui_.backupLabel->setText(tr("Add tracker announce URLs, one per line:"));
            ui_.primaryLabel->hide();
        }

        connect(ui_.dialogButtons, &QDialogButtonBox::clicked, this, &TrackersDialog::onButtonBoxClicked);
    }

private:
    void onButtonBoxClicked(QAbstractButton* const button)
    {
        if (ui_.dialogButtons->standardButton(button) != QDialogButtonBox::Ok) {
            close();
            return;
        }

        auto const submitted = form_.submit(ui_.trackerList->toPlainText().toStdString());
        if (auto const* const error = std::get_if<tr_announce_list::ParseError>(&submitted); error != nullptr) {
            Utils::showTrackerTextError(ui_.trackerList, *error);
            return;
        }

        switch (std::get<TrackerTextForm::Submitted>(submitted)) {
        case TrackerTextForm::Submitted::Sent:
            setEnabled(false);
            break;

        case TrackerTextForm::Submitted::NothingNew:
            Utils::showError(this, tr("No new URLs found."));
            break;

        case TrackerTextForm::Submitted::Unchanged:
            close();
            break;

        case TrackerTextForm::Submitted::NotListed:
            Utils::showError(this, tr("Couldn't save the tracker list"));
            break;
        }
    }

    void onDone(std::optional<tr::app::RequestError> const& error)
    {
        setEnabled(true);

        if (error) {
            Utils::showError(this, tr("Couldn't save the tracker list"), SessionErrors::errorText(*error));
        } else {
            close();
        }
    }

    Ui::TrackersDialog ui_{};
    TrackerTextForm form_;
    sigslot::scoped_connection done_connection_;
    sigslot::scoped_connection stopped_connection_; // closes the dialog: an edit is for this session's torrents
};

int constexpr DebounceIntervalMSec = 100;

[[nodiscard]] constexpr int col(PeerColumn const column) noexcept
{
    return static_cast<int>(column);
}

[[nodiscard]] int measureViewItem(QTreeWidget const* view, int column, QString const& text)
{
    auto const item_width = Utils::measureViewItem(view, text);
    auto const header_width = Utils::measureHeaderItem(view->header(), view->headerItem()->text(column));

    return std::max(item_width, header_width);
}

// unless the user is editing it, and without echoing the value back through its signals
void setIfIdle(QComboBox* const box, int const index)
{
    if (!box->hasFocus()) {
        auto const blocker = QSignalBlocker{ box };
        box->setCurrentIndex(index);
    }
}

// A spin box sends only what its `commit()` returns, so it needs no blocker.
template<typename SpinBox>
void setIfIdle(SpinBox* const spin, tr::app::OptionNumber<typename SpinBox::Value> const& number)
{
    if (!spin->hasFocus()) {
        spin->setNumber(number);
    }
}

// a limit check's `spin` is editable only while the check is checked
void setCheck(QCheckBox* const check, std::optional<bool> const value, OptionSpinBox* const spin = nullptr)
{
    auto state = Qt::PartiallyChecked;
    if (value) {
        state = *value ? Qt::Checked : Qt::Unchecked;
    }
    check->setCheckState(state);
    check->setTristate(!value); // so a click never cycles back to partly checked

    if (spin != nullptr) {
        auto const enabled = value.value_or(false);
        if (!enabled && spin->isEnabled()) {
            spin->dropTyping();
        }
        spin->setEnabled(enabled);
    }
}

[[nodiscard]] QString peerFlagDescription(PeerFlag const flag)
{
    switch (flag) {
    case PeerFlag::OptimisticUnchoke:
        return DetailsDialog::tr("Optimistic unchoke");

    case PeerFlag::DownloadingFrom:
        return DetailsDialog::tr("Downloading from this peer");

    case PeerFlag::WouldDownloadFrom:
        return DetailsDialog::tr("We would download from this peer if they would let us");

    case PeerFlag::UploadingTo:
        return DetailsDialog::tr("Uploading to peer");

    case PeerFlag::WouldUploadTo:
        return DetailsDialog::tr("This peer would download from us if we would let them");

    case PeerFlag::UnchokedUsUninterested:
        return DetailsDialog::tr("Peer has unchoked us, but we're not interested");

    case PeerFlag::UnchokedPeerUninterested:
        return DetailsDialog::tr("We unchoked this peer, but they're not interested");

    case PeerFlag::Encrypted:
        return DetailsDialog::tr("Encrypted connection");

    case PeerFlag::FromDht:
        return DetailsDialog::tr("Peer was found through DHT");

    case PeerFlag::FromPex:
        return DetailsDialog::tr("Peer was found through Peer Exchange (PEX)");

    case PeerFlag::Incoming:
        return DetailsDialog::tr("Peer is an incoming connection");

    case PeerFlag::Utp:
        return DetailsDialog::tr("Peer is connected over µTP");

    case PeerFlag::SupportsHolepunch:
        return DetailsDialog::tr("Peer supports holepunch (BEP 55)");
    }

    return {};
}

// One line per known flag, e.g. "D: Downloading from this peer"
[[nodiscard]] QString peerFlagsTooltip(std::string_view const flag_str)
{
    auto const flags = tr::app::peer_flags(flag_str);
    auto lines = QStringList{};

    for (auto const& [flag, letter] : tr::app::PeerFlagLetters) {
        if (flags.contains(flag)) {
            lines << QStringLiteral("%1: %2").arg(QLatin1Char{ letter }).arg(peerFlagDescription(flag));
        }
    }

    return lines.join(QLatin1Char('\n'));
}

// `t` as a local date and time, or nullopt for 0 or a time that QDateTime cannot hold.
// Qt 5's `fromSecsSinceEpoch()` multiplies by 1000 unchecked, so huge times are rejected first.
[[nodiscard]] std::optional<QString> dateTimeString(time_t const t)
{
    if (t > 0 && std::cmp_less_equal(t, std::numeric_limits<qint64>::max() / 1000)) {
        if (auto const dt = QDateTime::fromSecsSinceEpoch(t); dt.isValid()) {
            return QLocale{}.toString(dt, QLocale::ShortFormat);
        }
    }

    return {};
}

} // namespace

class DetailsDialog::PeerItem : public QTreeWidgetItem
{
    PeerListItem item_;

public:
    PeerItem(PeerListItem item, QIcon const& encrypted_icon)
        : item_{ std::move(item) }
    {
        for (
            auto const column : { PeerColumn::UploadSpeed,
                                  PeerColumn::UploadRequests,
                                  PeerColumn::DownloadSpeed,
                                  PeerColumn::DownloadRequests,
                                  PeerColumn::Progress }) {
            setTextAlignment(col(column), Qt::AlignRight | Qt::AlignVCenter);
        }

        auto const& peer = item_.peer();
        setEncrypted(peer.is_encrypted, encrypted_icon);
        setText(col(PeerColumn::Address), Utils::qstringFromUtf8(peer.address));
        setToolTip(col(PeerColumn::Flags), peerFlagsTooltip(peer.flags));
        refreshCells();
    }

    // `item` has this row's key
    void refresh(PeerListItem item, QIcon const& encrypted_icon)
    {
        // replaced first, as changing a cell can re-sort the rows by their items
        auto const old = std::exchange(item_, std::move(item));

        if (auto const is_encrypted = item_.peer().is_encrypted; is_encrypted != old.peer().is_encrypted) {
            setEncrypted(is_encrypted, encrypted_icon);
        }

        if (auto const& flags = item_.peer().flags; flags != old.peer().flags) {
            setToolTip(col(PeerColumn::Flags), peerFlagsTooltip(flags));
        }

        refreshCells();
    }

    bool operator<(QTreeWidgetItem const& other) const override
    {
        auto const* i = dynamic_cast<PeerItem const*>(&other);
        auto const* tw = treeWidget();
        auto const column = static_cast<PeerColumn>(tw != nullptr ? tw->sortColumn() : col(tr::app::DefaultPeerSortColumn));

        assert(i != nullptr);

        return item_.compare(i->item_, column) < 0;
    }

private:
    void setEncrypted(bool const encrypted, QIcon const& icon)
    {
        setIcon(col(PeerColumn::Encrypted), encrypted ? icon : QIcon{});
        setToolTip(col(PeerColumn::Encrypted), encrypted ? DetailsDialog::tr("Encrypted connection") : QString{});
    }

    void refreshCells()
    {
        auto const cells = item_.cells();
        auto const speed_text = [](std::optional<tr::Values::Speed> const& speed) {
            return speed ? Speed{ *speed }.toQstring() : QString{};
        };
        auto const count_text = [](std::optional<size_t> const count) {
            return count ? QString::number(*count) : QString{};
        };

        setText(col(PeerColumn::UploadSpeed), speed_text(cells.upload_speed));
        setText(col(PeerColumn::UploadRequests), count_text(cells.upload_requests));
        setText(col(PeerColumn::DownloadSpeed), speed_text(cells.download_speed));
        setText(col(PeerColumn::DownloadRequests), count_text(cells.download_requests));
        setText(col(PeerColumn::Progress), cells.progress ? Formatter::percentToString(*cells.progress) : QString{});
        setText(col(PeerColumn::Flags), Utils::qstringFromUtf8(item_.peer().flags));
        // a guess from the peer id until the peer's extended handshake names it
        setText(col(PeerColumn::Client), Utils::qstringFromUtf8(item_.peer().client_name.sv()));
    }
};

namespace
{
[[nodiscard]] QString peerColumnTitle(PeerColumn const column)
{
    switch (column) {
    case PeerColumn::Encrypted:
        return {};
    case PeerColumn::UploadSpeed:
        return DetailsDialog::tr("Up");
    case PeerColumn::UploadRequests:
        return DetailsDialog::tr("Up Reqs");
    case PeerColumn::DownloadSpeed:
        return DetailsDialog::tr("Down");
    case PeerColumn::DownloadRequests:
        return DetailsDialog::tr("Dn Reqs");
    case PeerColumn::Progress:
        return DetailsDialog::tr("%");
    case PeerColumn::Flags:
        return DetailsDialog::tr("Flags");
    case PeerColumn::Address:
        return DetailsDialog::tr("Address");
    case PeerColumn::Client:
        return DetailsDialog::tr("Client");
    }

    return {};
}
} // namespace

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
int DetailsDialog::prev_tab_index = 0;

DetailsDialog::DetailsDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent)
    : BaseDialog{ parent }
    , session_{ session }
    , prefs_{ prefs }
{
    ui_.setupUi(this);

    initInfoTab();
    initPeersTab();
    initTrackerTab();
    initFilesTab();
    initOptionsTab();

    ui_.tabs->setCurrentIndex(prev_tab_index);
    showCurrentTab();
    connect(ui_.tabs, &QTabWidget::currentChanged, this, &DetailsDialog::showCurrentTab);

    resize(prefs_.get<int>(TR_KEY_details_window_width), prefs_.get<int>(TR_KEY_details_window_height));

    for (tr_quark const key : { TR_KEY_show_tracker_scrapes, TR_KEY_show_extra_peer_details }) {
        refreshPref(key);
    }

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) { refreshPref(key); });
    details_changed_connection_ = details_.changed.connect_scoped(
        [this](tr::app::DetailsParts const& parts) { scheduleRefreshUI(parts); });
    details_ids_connection_ = details_.ids_changed.connect_scoped(&DetailsDialog::resetUI, this);

    connect(&ui_debounce_timer_, &QTimer::timeout, this, [this] { refreshUI(std::exchange(pending_parts_, {})); });
    ui_debounce_timer_.setSingleShot(true);

    // a typed labels edit saves on Enter, on focus-out, and on close
    connect(ui_.labelsLineEdit, &QLineEdit::editingFinished, this, &DetailsDialog::commitLabels);
    connect(this, &QDialog::finished, this, &DetailsDialog::commitLabels);
}

DetailsDialog::~DetailsDialog()
{
    prev_tab_index = ui_.tabs->currentIndex();

    // Disconnect the children: they outlive the members their handlers use, and ~QDialog's hide()
    // takes focus from a field, which then emits `editingFinished`. Deleting a shown dialog thus drops
    // a typed edit; ~PrefsDialog hides first instead, since its edits must save.
    for (auto* const child : findChildren<QObject*>()) {
        child->disconnect(this);
    }
}

void DetailsDialog::resizeEvent(QResizeEvent* event)
{
    BaseDialog::resizeEvent(event);

    auto const rect = geometry();
    prefs_.set(TR_KEY_details_window_width, rect.width());
    prefs_.set(TR_KEY_details_window_height, rect.height());
}

void DetailsDialog::setIds(tr::app::TorrentList::Ids ids)
{
    details_.set_ids(std::move(ids), labels_field_, ui_.labelsLineEdit->text().toStdString());
}

void DetailsDialog::resetUI()
{
    // everything redraws now, so nothing is left for the debounce
    ui_debounce_timer_.stop();
    pending_parts_ = {};

    comment_text_.reset();

    refreshUI(tr::app::AllDetailsParts, /*reset=*/true);
}

void DetailsDialog::refreshPref(tr_quark const key)
{
    if (key == TR_KEY_show_tracker_scrapes) {
        tracker_delegate_->setShowMore(prefs_.get<bool>(key));

        // `reset()` re-lays out the rows for their new height, and clears the selection
        auto* const selection_model = ui_.trackersView->selectionModel();
        auto const selection = selection_model->selection();
        auto const current = selection_model->currentIndex();
        ui_.trackersView->reset();
        selection_model->select(selection, QItemSelectionModel::Select);
        selection_model->setCurrentIndex(current, QItemSelectionModel::NoUpdate);
    } else if (key == TR_KEY_show_extra_peer_details) {
        bool const show = prefs_.get<bool>(key);
        for (auto const column : tr::app::PeerColumns) {
            if (tr::app::is_extra_peer_column(column)) {
                ui_.peersView->setColumnHidden(col(column), !show);
            }
        }
    }
}

void DetailsDialog::bindPrefCheckBox(QAbstractButton* const check, tr_quark const key)
{
    check->setChecked(prefs_.get<bool>(key));
    connect(check, &QAbstractButton::clicked, this, [this, key](bool const val) { prefs_.set(key, val); });
}

void DetailsDialog::showCurrentTab()
{
    using tr::app::DetailsPart;

    auto const tab_parts = std::array{
        std::pair{ ui_.infoTab, DetailsPart::Info },         std::pair{ ui_.peersTab, DetailsPart::Peers },
        std::pair{ ui_.trackersTab, DetailsPart::Trackers }, std::pair{ ui_.filesTab, DetailsPart::Files },
        std::pair{ ui_.optionsTab, DetailsPart::Options },
    };
    for (auto const& [tab, part] : tab_parts) {
        if (tab == ui_.tabs->currentWidget()) {
            details_.show_part(part);
        }
    }
}

void DetailsDialog::scheduleRefreshUI(tr::app::DetailsParts const& parts)
{
    pending_parts_ |= parts;
    if (!ui_debounce_timer_.isActive()) {
        ui_debounce_timer_.start(DebounceIntervalMSec);
    }
}

void DetailsDialog::commitLabels()
{
    details_.set_labels(labels_field_, ui_.labelsLineEdit->text().toStdString());
    refreshLabels(); // the typed text may have held back a redraw
}

void DetailsDialog::refreshLabels()
{
    if (!details_.show_labels(labels_field_, ui_.labelsLineEdit->text().toStdString())) {
        return;
    }

    auto const mixed = tr("Mixed");
    ui_.labelsLineEdit->setText(Utils::qstringFromUtf8(labels_field_.text()));
    ui_.labelsLineEdit->setPlaceholderText(labels_field_.mixed() ? mixed : tr("None"));
    ui_.labelsLineEdit->setAccessibleDescription(labels_field_.mixed() ? mixed : QString{});
    ui_.labelsLineEdit->setReadOnly(!labels_field_.editable());
    ui_.labelsLineEdit->setEnabled(!labels_field_.mixed());
}

void DetailsDialog::refreshUI(tr::app::DetailsParts const& parts, bool const reset)
{
    using tr::app::DetailsPart;

    auto const torrents = details_.torrents();

    if (parts.contains(DetailsPart::Title)) {
        refreshTitle(torrents);
    }

    if (parts.contains(DetailsPart::Labels)) {
        refreshLabels();
    }

    if (parts.contains(DetailsPart::Info)) {
        refreshInfo(torrents);
    }

    if (parts.contains(DetailsPart::Options)) {
        refreshOptions(torrents, reset);
    }

    if (parts.contains(DetailsPart::Trackers)) {
        trackers_.refresh();
        refreshTrackerButtons();
    }

    if (parts.contains(DetailsPart::Peers)) {
        refreshPeers(torrents);
    }
}

void DetailsDialog::dropSpinTyping()
{
    ui_.singleDownSpin->dropTyping();
    ui_.singleUpSpin->dropTyping();
    ui_.ratioSpin->dropTyping();
    ui_.idleSpin->dropTyping();
    ui_.peerLimitSpin->dropTyping();
}

void DetailsDialog::refreshOptions(std::vector<Torrent const*> const& torrents, bool const reset)
{
    // With no torrent shown, e.g. after the session stops, an edit would go to none. Each spin box first
    // drops text typed for the torrents shown before: disabling the tab takes focus from the spin box,
    // which would then read that text and keep showing it, though no torrent gets it.
    if (std::empty(torrents)) {
        if (ui_.optionsTab->isEnabled()) {
            dropSpinTyping();
            ui_.optionsTab->setEnabled(false);
        }
        return;
    }
    ui_.optionsTab->setEnabled(true);

    if (auto const opts = details_.options()) {
        // Update checks, combos, and spin visibility first: `setCheck()` and `refreshSeedLimitSpins()`
        // drop typed text before disabling or hiding a focused spin, and the now-unfocused spin then
        // takes the refreshed value below.
        setCheck(ui_.sessionLimitCheck, opts->honors_session_limits);
        setCheck(ui_.singleDownCheck, opts->download_limited, ui_.singleDownSpin);
        setCheck(ui_.singleUpCheck, opts->upload_limited, ui_.singleUpSpin);

        auto const& priority = opts->bandwidth_priority;
        setIfIdle(ui_.bandwidthPriorityCombo, priority ? ui_.bandwidthPriorityCombo->findData(*priority) : -1);

        auto const& ratio_mode = opts->seed_ratio_mode;
        setIfIdle(ui_.ratioCombo, ratio_mode ? ui_.ratioCombo->findData(*ratio_mode) : -1);

        auto const& idle_mode = opts->seed_idle_mode;
        setIfIdle(ui_.idleCombo, idle_mode ? ui_.idleCombo->findData(*idle_mode) : -1);

        refreshSeedLimitSpins();

        auto const set_spin = [reset](auto* const spin, auto const& number) {
            if (reset) {
                spin->setNumber(number);
            } else {
                setIfIdle(spin, number);
            }
        };

        set_spin(ui_.singleDownSpin, opts->download_limit);
        set_spin(ui_.singleUpSpin, opts->upload_limit);
        set_spin(ui_.peerLimitSpin, opts->peer_limit);
        set_spin(ui_.ratioSpin, opts->seed_ratio_limit);
        set_spin(ui_.idleSpin, opts->seed_idle_limit);
        onIdleLimitChanged();
    }
}

void DetailsDialog::refreshPeers(std::vector<Torrent const*> const& torrents)
{
    auto new_items = QList<QTreeWidgetItem*>{};

    tr::app::refresh_peer_rows(
        peers_,
        torrents,
        [&](PeerListItem item) {
            auto* const row = new PeerItem{ std::move(item), icon_encrypted_ };
            new_items << row;
            return row;
        },
        [this](PeerItem* const row, PeerListItem item) { row->refresh(std::move(item), icon_encrypted_); },
        [](PeerItem* const row) { delete row; }); // ~QTreeWidgetItem removes it from the view
    ui_.peersView->addTopLevelItems(new_items);
}

void DetailsDialog::refreshTitle(std::vector<Torrent const*> const& torrents)
{
    if (torrents.empty()) {
        setWindowTitle(tr("Torrent Properties"));
    } else if (torrents.size() == 1U) {
        setWindowTitle(escapeTitle(TR_FORMAT("{torrent_name} Properties", fmt::arg("torrent_name", torrents.front()->name()))));
    } else {
        setWindowTitle(TR_FORMAT_N(
            "Properties - {torrent_count:L} Torrent(s)",
            torrents.size(),
            fmt::arg("torrent_count", torrents.size())));
    }
}

void DetailsDialog::refreshInfo(std::vector<Torrent const*> const& torrents)
{
    using tr::app::TorrentInfo;

    auto const info = tr::app::torrent_info(torrents, time(nullptr));
    auto const none = tr("None");
    auto const mixed = tr("Mixed");
    auto const unknown = tr("Unknown");

    if (!info) {
        for (
            auto* const label : { ui_.stateValueLabel,
                                  ui_.haveValueLabel,
                                  ui_.availabilityValueLabel,
                                  ui_.downloadedValueLabel,
                                  ui_.uploadedValueLabel,
                                  ui_.runningTimeValueLabel,
                                  ui_.remainingTimeValueLabel,
                                  ui_.lastActivityValueLabel,
                                  ui_.errorValueLabel,
                                  ui_.sizeValueLabel,
                                  ui_.hashValueLabel,
                                  ui_.privacyValueLabel,
                                  ui_.originValueLabel,
                                  ui_.locationValueLabel,
                                  ui_.addedValueLabel }) {
            label->setText(none);
        }

        setCommentText(none);
        ui_.commentTextEdit->setEnabled(false);
        return;
    }

    auto const state_string = info->state ? TorrentDelegate::statusText(*info->state) : mixed;
    ui_.stateValueLabel->setText(state_string);

    ui_.haveValueLabel->setText(info->have ? haveString(*info->have) : unknown);

    if (!info->have) {
        ui_.availabilityValueLabel->setText(unknown);
    } else if (info->have->wanted.is_zero()) {
        ui_.availabilityValueLabel->setText(none);
    } else {
        ui_.availabilityValueLabel->setText(TR_FORMAT("{percent}%", fmt::arg("percent", info->have->available.to_string())));
    }

    if (auto const downloaded = Formatter::storageToString(info->downloaded); info->discarded.is_zero()) {
        ui_.downloadedValueLabel->setText(downloaded);
    } else {
        ui_.downloadedValueLabel->setText(TR_FORMAT(
            "{downloaded_size} (+{discarded_size} discarded after failed checksum)",
            fmt::arg("downloaded_size", downloaded),
            fmt::arg("discarded_size", Formatter::storageToString(info->discarded))));
    }

    ui_.uploadedValueLabel->setText(TR_FORMAT(
        "{uploaded_size} (Ratio: {ratio})",
        fmt::arg("uploaded_size", Formatter::storageToString(info->uploaded)),
        fmt::arg("ratio", info->ratio.to_string())));

    if (auto const& running = info->running_time; !running) {
        ui_.runningTimeValueLabel->setText(mixed);
    } else if (running->phrase == TorrentInfo::RunningTime::Phrase::State) {
        ui_.runningTimeValueLabel->setText(state_string);
    } else {
        ui_.runningTimeValueLabel->setText(Formatter::timeToString(running->seconds));
    }

    if (auto const& remaining = info->remaining_time; !remaining) {
        ui_.remainingTimeValueLabel->setText(mixed);
    } else if (remaining->phrase == tr::app::RemainingTime::Phrase::Unknown) {
        ui_.remainingTimeValueLabel->setText(unknown);
    } else {
        ui_.remainingTimeValueLabel->setText(Formatter::timeToString(remaining->seconds));
    }

    ui_.lastActivityValueLabel->setText(lastActivityString(info->last_activity));

    if (auto const& error = info->error; !error) {
        ui_.errorValueLabel->setText(mixed);
    } else if (!error->status) {
        ui_.errorValueLabel->setText(none);
    } else {
        ui_.errorValueLabel->setText(TorrentDelegate::statusText(*error->status));
    }

    ui_.sizeValueLabel->setText(info->size ? sizeString(*info->size) : unknown);
    ui_.hashValueLabel->setText(info->hash ? Utils::qstringFromUtf8(info->hash->sv()) : mixed);

    if (!info->is_private) {
        ui_.privacyValueLabel->setText(mixed);
    } else {
        ui_.privacyValueLabel->setText(
            *info->is_private ? tr("Private to this tracker -- DHT and PEX disabled") : tr("Public torrent"));
    }

    setCommentText(info->comment ? Utils::qstringFromUtf8(*info->comment) : mixed);
    ui_.commentTextEdit->setEnabled(info->comment && !info->comment->empty());

    ui_.originValueLabel->setText(info->origin ? originString(*info->origin) : mixed);
    ui_.locationValueLabel->setText(info->location ? Utils::qstringFromUtf8(*info->location) : mixed);

    ui_.addedValueLabel->setText(info->added ? dateTimeString(*info->added).value_or(tr("N/A")) : mixed);
}

// `setPlainText()` resets the scroll position and the selection, and normalizes line
// endings on readback, so compare against the last string passed to it rather than `toPlainText()`
void DetailsDialog::setCommentText(QString const& text)
{
    if (comment_text_ != text) {
        comment_text_ = text;
        ui_.commentTextEdit->setPlainText(text);
    }
}

QString DetailsDialog::haveString(tr::app::TorrentInfo::Have const& have)
{
    using Phrase = tr::app::TorrentInfo::Have::Phrase;

    auto const current_size = Formatter::storageToString(have.have);
    auto const complete_size = Formatter::storageToString(have.wanted);
    auto const percent_done = have.done.to_string();

    switch (have.phrase) {
    case Phrase::Done:
        //: Text following the "Have:" label in torrent properties dialog;
        //: {current_size} is amount of downloaded and verified data of the wanted files
        return TR_FORMAT("{current_size} (100%)", fmt::arg("current_size", current_size));

    case Phrase::Partial:
        //: Text following the "Have:" label in torrent properties dialog;
        //: {current_size} is amount of downloaded and verified data of the wanted files,
        //: {complete_size} is the size of the wanted files,
        //: {percent_done} is percentage ({current_size}/{complete_size}*100)
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_done}%)",
            fmt::arg("current_size", current_size),
            fmt::arg("complete_size", complete_size),
            fmt::arg("percent_done", percent_done));

    case Phrase::Unverified:
        //: Text following the "Have:" label in torrent properties dialog;
        //: {current_size} is amount of downloaded data of the wanted files (both verified and unverified),
        //: {complete_size} is the size of the wanted files,
        //: {percent_done} is percentage ({current_size}/{complete_size}*100),
        //: {unverified_size} is amount of downloaded but not yet verified data
        return TR_FORMAT(
            "{current_size} of {complete_size} ({percent_done}%), {unverified_size} Unverified",
            fmt::arg("current_size", current_size),
            fmt::arg("complete_size", complete_size),
            fmt::arg("percent_done", percent_done),
            fmt::arg("unverified_size", Formatter::storageToString(have.unverified)));
    }

    return {};
}

QString DetailsDialog::sizeString(tr::app::TorrentInfo::Size const& size)
{
    auto total = Formatter::storageToString(size.total);
    if (size.total.is_zero()) {
        return total;
    }

    auto files = size.file_count > 0U ? TR_FORMAT_N(
                                            "{total_size} in {file_count:L} file(s)",
                                            size.file_count,
                                            fmt::arg("total_size", total),
                                            fmt::arg("file_count", size.file_count)) :
                                        std::move(total);
    if (size.piece_count == 0U) {
        return files;
    }

    auto const pieces = size.piece_size ?
        TR_FORMAT_N(
            "({piece_count:L} piece(s) @ {piece_size})",
            size.piece_count,
            fmt::arg("piece_count", size.piece_count),
            fmt::arg("piece_size", Formatter::memoryToString(*size.piece_size))) :
        TR_FORMAT_N("({piece_count:L} piece(s))", size.piece_count, fmt::arg("piece_count", size.piece_count));

    //: {files} is "{total_size} in {file_count} file(s)" and {pieces} is "({piece_count} piece(s) @ {piece_size})"
    return TR_FORMAT("{files} {pieces}", fmt::arg("files", files), fmt::arg("pieces", pieces));
}

QString DetailsDialog::originString(tr::app::TorrentInfo::Origin const& origin)
{
    using Phrase = tr::app::TorrentInfo::Origin::Phrase;

    switch (origin.phrase) {
    case Phrase::CreatedByOn:
        if (auto const date = dateTimeString(origin.date)) {
            return TR_FORMAT("Created by {creator} on {date}", fmt::arg("creator", origin.creator), fmt::arg("date", *date));
        }
        [[fallthrough]];

    case Phrase::CreatedBy:
        return TR_FORMAT("Created by {creator}", fmt::arg("creator", origin.creator));

    case Phrase::CreatedOn:
        if (auto const date = dateTimeString(origin.date)) {
            return TR_FORMAT("Created on {date}", fmt::arg("date", *date));
        }
        break;

    case Phrase::Unknown:
        break;
    }

    return tr("N/A");
}

QString DetailsDialog::lastActivityString(tr::app::TorrentInfo::LastActivity const& last_activity)
{
    using Phrase = tr::app::TorrentInfo::LastActivity::Phrase;

    switch (last_activity.phrase) {
    case Phrase::Never:
        return tr("None");

    case Phrase::Now:
        return tr("Active now");

    case Phrase::Ago:
        return TR_FORMAT("{time_span} ago", fmt::arg("time_span", Formatter::timeToString(last_activity.seconds)));
    }

    return {};
}

void DetailsDialog::initInfoTab()
{
    int const cbh = QFontMetrics{ ui_.commentTextEdit->font() }.lineSpacing() * 4;
    ui_.commentTextEdit->setMinimumHeight(cbh);

    refreshLabels();

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.activitySectionLayout);
    cr->addLayout(ui_.detailsSectionLayout);
    cr->update();
}

// a pick shows or hides the spin at once: the refresh waits for the session to answer the edit
void DetailsDialog::refreshSeedLimitSpins()
{
    auto const set_visible = [](auto* const spin, bool const visible) {
        if (!visible && spin->isVisible()) {
            spin->dropTyping();
        }
        spin->setVisible(visible);
    };

    set_visible(ui_.ratioSpin, ui_.ratioCombo->currentData().toInt() == TR_RATIOLIMIT_SINGLE);
    set_visible(ui_.idleSpin, ui_.idleCombo->currentData().toInt() == TR_IDLELIMIT_SINGLE);
}

void DetailsDialog::onIdleLimitChanged()
{
    //: Spin box format, "Stop seeding if idle for: [ 5 minutes ]"
    auto const* const units_format = QT_TRANSLATE_N_NOOP("DetailsDialog", "{minutes:L} minute(s)");
    Utils::updateSpinBoxFormat(ui_.idleSpin, "DetailsDialog", units_format, "minutes");
}

std::vector<size_t> DetailsDialog::selectedTrackerRows() const
{
    auto rows = std::vector<size_t>{};
    for (auto const& index : ui_.trackersView->selectionModel()->selectedRows()) {
        rows.push_back(static_cast<size_t>(index.row()));
    }
    return rows;
}

void DetailsDialog::refreshTrackerButtons()
{
    auto const actions = trackers_.actions(selectedTrackerRows());
    ui_.addTrackerButton->setEnabled(actions.add);
    ui_.editTrackersButton->setEnabled(actions.edit != nullptr);
    ui_.removeTrackerButton->setEnabled(actions.remove);
}

void DetailsDialog::onAddTrackerClicked()
{
    auto* const dialog = new TrackersDialog{ session_, TrackerTextForm::Mode::Add, details_.torrents(), this };
    dialog->open();
}

void DetailsDialog::onEditTrackersClicked()
{
    if (auto const* const tor = trackers_.actions({}).edit; tor != nullptr) {
        auto* const dialog = new TrackersDialog{ session_, TrackerTextForm::Mode::Edit, std::span{ &tor, 1U }, this };
        dialog->open();
    }
}

void DetailsDialog::onRemoveTrackerClicked()
{
    trackers_.remove(selectedTrackerRows());
    ui_.trackersView->selectionModel()->clearSelection(); // which refreshes the buttons
}

void DetailsDialog::onTrackersRemoved(std::optional<tr::app::RequestError> const& error)
{
    refreshTrackerButtons();

    if (error) {
        Utils::showError(this, tr("Couldn't save the tracker list"), SessionErrors::errorText(*error));
    }
}

void DetailsDialog::initOptionsTab()
{
    auto const speed_unit_suffix = QStringLiteral(" %1").arg(Speed::displayName(Speed::Units::KByps));
    ui_.singleDownSpin->setSuffix(speed_unit_suffix);
    ui_.singleUpSpin->setSuffix(speed_unit_suffix);

    Utils::setRange(ui_.singleDownSpin, tr::app::SpeedLimitRange);
    Utils::setRange(ui_.singleUpSpin, tr::app::SpeedLimitRange);
    Utils::setRange(ui_.ratioSpin, tr::app::SeedRatioLimitRange);
    Utils::setRange(ui_.idleSpin, tr::app::SeedIdleLimitRange);
    Utils::setRange(ui_.peerLimitSpin, tr::app::PeerLimitRange);

    ui_.bandwidthPriorityCombo->addItem(tr("High"), TR_PRI_HIGH);
    ui_.bandwidthPriorityCombo->addItem(tr("Normal"), TR_PRI_NORMAL);
    ui_.bandwidthPriorityCombo->addItem(tr("Low"), TR_PRI_LOW);

    ui_.ratioCombo->addItem(tr("Use Global Settings"), TR_RATIOLIMIT_GLOBAL);
    ui_.ratioCombo->addItem(tr("Seed regardless of ratio"), TR_RATIOLIMIT_UNLIMITED);
    ui_.ratioCombo->addItem(tr("Stop seeding at ratio:"), TR_RATIOLIMIT_SINGLE);

    ui_.idleCombo->addItem(tr("Use Global Settings"), TR_IDLELIMIT_GLOBAL);
    ui_.idleCombo->addItem(tr("Seed regardless of activity"), TR_IDLELIMIT_UNLIMITED);
    ui_.idleCombo->addItem(tr("Stop seeding if idle for:"), TR_IDLELIMIT_SINGLE);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.speedSectionLayout);
    cr->addLayout(ui_.seedingLimitsSectionLayout);
    cr->addLayout(ui_.peerConnectionsSectionLayout);
    cr->update();

    // a click on a partly checked box sets it for every torrent
    auto const bind_check = [this](QCheckBox* const check, tr_quark const key, OptionSpinBox* const spin = nullptr) {
        connect(check, &QCheckBox::clicked, this, [this, check, key, spin](bool const val) {
            setCheck(check, val, spin);
            details_.set_torrents(key, val);
        });
    };
    auto const bind_combo = [this](QComboBox* const combo, tr_quark const key) {
        connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, combo, key](int const index) {
            if (index != -1) {
                details_.set_torrents(key, combo->itemData(index).toInt());
            }
        });
    };
    // while the torrents differ, a spin shows blank, described as mixed
    auto const bind_spin = [this, mixed = tr("Mixed")](auto* const spin, tr_quark const key) {
        spin->setMixedDescription(mixed);
        connect(spin, &QAbstractSpinBox::editingFinished, this, [this, spin, key] {
            if (auto const value = spin->commit()) {
                details_.set_torrents(key, *value);
            }
        });
    };

    bind_check(ui_.sessionLimitCheck, TR_KEY_honors_session_limits);
    bind_check(ui_.singleDownCheck, TR_KEY_download_limited, ui_.singleDownSpin);
    bind_check(ui_.singleUpCheck, TR_KEY_upload_limited, ui_.singleUpSpin);
    bind_combo(ui_.bandwidthPriorityCombo, TR_KEY_bandwidth_priority);
    bind_combo(ui_.ratioCombo, TR_KEY_seed_ratio_mode);
    bind_combo(ui_.idleCombo, TR_KEY_seed_idle_mode);
    for (auto* const combo : { ui_.ratioCombo, ui_.idleCombo }) {
        connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), this, &DetailsDialog::refreshSeedLimitSpins);
    }
    bind_spin(ui_.singleDownSpin, TR_KEY_download_limit);
    bind_spin(ui_.singleUpSpin, TR_KEY_upload_limit);
    bind_spin(ui_.ratioSpin, TR_KEY_seed_ratio_limit);
    bind_spin(ui_.idleSpin, TR_KEY_seed_idle_limit);
    bind_spin(ui_.peerLimitSpin, TR_KEY_peer_limit);

    connect(ui_.idleSpin, qOverload<int>(&QSpinBox::valueChanged), this, &DetailsDialog::onIdleLimitChanged);
}

void DetailsDialog::initTrackerTab()
{
    tracker_delegate_ = new TrackerDelegate{ this };

    ui_.trackersView->setModel(&tracker_model_);
    ui_.trackersView->setItemDelegate(tracker_delegate_);

    ui_.addTrackerButton->setIcon(icons::icon(icons::Type::AddTracker));
    ui_.editTrackersButton->setIcon(icons::icon(icons::Type::EditTrackers));
    ui_.removeTrackerButton->setIcon(icons::icon(icons::Type::RemoveTracker));

    bindPrefCheckBox(ui_.showTrackerScrapesCheck, TR_KEY_show_tracker_scrapes);
    bindPrefCheckBox(ui_.showBackupTrackersCheck, TR_KEY_show_backup_trackers);

    connect(ui_.addTrackerButton, &QAbstractButton::clicked, this, &DetailsDialog::onAddTrackerClicked);
    connect(ui_.editTrackersButton, &QAbstractButton::clicked, this, &DetailsDialog::onEditTrackersClicked);
    connect(ui_.removeTrackerButton, &QAbstractButton::clicked, this, &DetailsDialog::onRemoveTrackerClicked);
    connect(
        ui_.trackersView->selectionModel(),
        &QItemSelectionModel::selectionChanged,
        this,
        &DetailsDialog::refreshTrackerButtons);
    trackers_removed_connection_ = trackers_.removed().connect_scoped(&DetailsDialog::onTrackersRemoved, this);

    refreshTrackerButtons();
}

void DetailsDialog::initPeersTab()
{
    auto const speed_width_str = Speed{ 1024U, Speed::Units::MByps }.toQstring();

    auto titles = QStringList{};
    for (auto const column : tr::app::PeerColumns) {
        titles << peerColumnTitle(column);
    }
    ui_.peersView->setHeaderLabels(titles);
    ui_.peersView->sortByColumn(col(tr::app::DefaultPeerSortColumn), Qt::AscendingOrder);

    auto const set_width = [this](PeerColumn const column, QString const& sample) {
        ui_.peersView->setColumnWidth(col(column), measureViewItem(ui_.peersView, col(column), sample));
    };

    ui_.peersView->setColumnWidth(col(PeerColumn::Encrypted), 20);
    set_width(PeerColumn::UploadSpeed, speed_width_str);
    set_width(PeerColumn::UploadRequests, QStringLiteral("888"));
    set_width(PeerColumn::DownloadSpeed, speed_width_str);
    set_width(PeerColumn::DownloadRequests, QStringLiteral("888"));
    set_width(PeerColumn::Progress, QStringLiteral("100%"));
    set_width(PeerColumn::Flags, QStringLiteral("ODUK?EXI"));
    set_width(PeerColumn::Address, QStringLiteral("888.888.888.888"));

    bindPrefCheckBox(ui_.showExtraPeerDetailsCheck, TR_KEY_show_extra_peer_details);
}

void DetailsDialog::initFilesTab()
{
    ui_.filesView->setFiles(details_.files());
}
