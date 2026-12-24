// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "DetailsDialog.h"

#include <array>
#include <cassert>
#include <ctime>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <QtCore/QCoreApplication> // Q_DECLARE_TR_FUNCTIONS
#include <QtCore/QItemSelectionModel>
#include <QtCore/QList>
#include <QtCore/QSignalBlocker>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QVariant>

#include <QtGui/QFont>
#include <QtGui/QFontMetrics>
#include <QtGui/QResizeEvent>

#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QTreeWidgetItem>

#include <libtransmission/announce-list.h>
#include <libtransmission/quark.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/rpc-client.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/torrent-info.h>
#include <libtransmission-app/torrent.h>
#include <libtransmission-app/tracker-edits.h>

#include "Formatter.h"
#include "NativeIcon.h"
#include "OptionSpinBox.h"
#include "SessionErrors.h"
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
using tr::app::PeerState;
using tr::app::PeerStatusLine;
using tr::app::Torrent;
using tr::Values::Speed;

namespace
{

using tr::app::TrackerTextForm;

// a title's "[*]" marks where a modified window shows '*'; "[*][*]" shows "[*]"
[[nodiscard]] QString escapeTitle(QString title)
{
    return title.replace(QStringLiteral("[*]"), QStringLiteral("[*][*]"));
}

// stays open until the session takes the edit, so a bad line or a refused edit can be fixed
class TrackersDialog : public QDialog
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
        : QDialog{ parent }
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

// selects nothing while the torrents differ, and sends nothing
template<typename T>
void setCombo(QComboBox* const combo, std::optional<T> const& value)
{
    auto const blocker = QSignalBlocker{ combo };
    combo->setCurrentIndex(value ? combo->findData(*value) : -1);
}

// a limit check's `spin` is editable only while the check is checked
void setCheck(QCheckBox* const check, std::optional<bool> const value, OptionSpinBox* const spin = nullptr)
{
    check->setCheckState(Utils::checkState(value));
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
    auto lines = QStringList{};

    for (auto const& [flag, letter] : tr::app::PeerFlagLetters) {
        if (flag_str.contains(letter)) {
            lines << QStringLiteral("%1: %2").arg(QLatin1Char{ letter }).arg(peerFlagDescription(flag));
        }
    }

    return lines.join(QLatin1Char('\n'));
}

[[nodiscard]] QString peerStateName(PeerState const state)
{
    switch (state) {
    case PeerState::Connected:
        return DetailsDialog::tr("Connected");
    case PeerState::Connecting:
        return DetailsDialog::tr("Connecting");
    case PeerState::Waiting:
        return DetailsDialog::tr("Waiting");
    case PeerState::Backoff:
        return DetailsDialog::tr("Backoff");
    case PeerState::Idle:
        return DetailsDialog::tr("Idle");
    case PeerState::Banned:
        return DetailsDialog::tr("Banned");
    case PeerState::Blocked:
        return DetailsDialog::tr("Blocked");
    }

    return {};
}

// who told the session about a peer, or empty if unknown
[[nodiscard]] QString peerSourceName(std::string_view const from)
{
    switch (tr::app::peer_source(from).value_or(TR_PEER_FROM_N_TYPES)) {
    case TR_PEER_FROM_INCOMING:
        return DetailsDialog::tr("Incoming");
    case TR_PEER_FROM_LPD:
        return DetailsDialog::tr("Local network");
    case TR_PEER_FROM_TRACKER:
        return DetailsDialog::tr("Tracker");
    case TR_PEER_FROM_DHT:
        return DetailsDialog::tr("DHT");
    case TR_PEER_FROM_PEX:
        return DetailsDialog::tr("Peer exchange");
    case TR_PEER_FROM_RESUME:
        return DetailsDialog::tr("Earlier session");
    case TR_PEER_FROM_LTEP:
        return DetailsDialog::tr("Peer's own report");
    case TR_PEER_FROM_HOLEPUNCH:
        return DetailsDialog::tr("Holepunch");
    case TR_PEER_FROM_N_TYPES:
        break;
    }

    return {};
}

} // namespace

QString DetailsDialog::peerStatusText(PeerStatusLine const& line)
{
    using Phrase = PeerStatusLine::Phrase;

    switch (line.phrase) {
    case Phrase::Handshaking:
        return tr("Handshake in progress.");
    case Phrase::CorruptData:
        return tr("This peer sent corrupt data.");
    case Phrase::OnBlocklist:
        return tr("This address is on a blocklist.");
    case Phrase::Unreachable:
        return tr("The peer could not be reached.");
    case Phrase::Fruitless:
        return TR_FORMAT_N(
            "{count:L} connection attempt(s) in a row exchanged no data.",
            line.count,
            fmt::arg("count", line.count));
    case Phrase::RecentlyDisconnected:
        return tr("Recently disconnected.");
    case Phrase::NextAttempt:
        //: {time_span} is a duration
        return TR_FORMAT("Next attempt in {time_span}.", fmt::arg("time_span", Formatter::timeToString(line.seconds)));
    case Phrase::Inactive:
        //: {time_span} is a duration
        return TR_FORMAT(
            "No connection activity for {time_span}.",
            fmt::arg("time_span", Formatter::timeToString(line.seconds)));
    case Phrase::DroppedFirst:
        return tr("Dropped first when the list of known peers is trimmed.");
    case Phrase::TorrentPaused:
        return tr("The torrent is not running.");
    case Phrase::NothingToExchange:
        return tr("Neither side needs data, so there is nothing to exchange.");
    case Phrase::NeedsSlot:
        return tr("Can connect as soon as a connection slot is free.");
    }

    return {};
}

// why a not-connected peer is in its state, one sentence to a line
QString DetailsDialog::peerStatusTooltip(PeerListItem const& item)
{
    auto const& peer = item.peer();

    auto lines = QStringList{};
    for (auto const& line : item.status_lines(std::time(nullptr))) {
        lines << peerStatusText(line);
    }
    lines << TR_FORMAT("Listens on port {port}.", fmt::arg("port", peer.port));
    if (auto const source = peerSourceName(peer.from_first.sv()); !source.isEmpty()) {
        lines << TR_FORMAT("First found via: {peer_source}.", fmt::arg("peer_source", source));
    }
    return lines.join(QLatin1Char('\n'));
}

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
        if (item == item_) {
            return;
        }

        auto const old = std::exchange(item_, std::move(item));

        if (auto const is_encrypted = item_.peer().is_encrypted; is_encrypted != old.peer().is_encrypted) {
            setEncrypted(is_encrypted, encrypted_icon);
        }

        if (auto const& flags = item_.peer().flags; flags != old.peer().flags) {
            setToolTip(col(PeerColumn::Flags), peerFlagsTooltip(flags));
        }

        refreshCells();
    }

    [[nodiscard]] QVariant data(int const column, int const role) const override
    {
        // made on demand, since its times go stale while the row stays the same
        if (role == Qt::ToolTipRole && column == col(PeerColumn::State) && !item_.peer().is_connected) {
            return peerStatusTooltip(item_);
        }

        return QTreeWidgetItem::data(column, role);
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
        auto const speed_text = [](std::optional<Speed> const& speed) {
            return speed ? QString::fromStdString(speed->to_string()) : QString{};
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
        setText(col(PeerColumn::State), peerStateName(item_.state()));
        setText(col(PeerColumn::Source), peerSourceName(item_.peer().from_first.sv()));
        setText(col(PeerColumn::Fails), count_text(cells.fails));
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
    case PeerColumn::State:
        return DetailsDialog::tr("State");
    case PeerColumn::Source:
        return DetailsDialog::tr("Source");
    case PeerColumn::Fails:
        //: How many connections to the peer in a row exchanged no data
        return DetailsDialog::tr("Fails");
    }

    return {};
}
} // namespace

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
int DetailsDialog::prev_tab_index = 0;

DetailsDialog::DetailsDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* parent)
    : QDialog{ parent }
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

    for (
        tr_quark const key : { TR_KEY_show_tracker_scrapes, TR_KEY_show_extra_peer_details, TR_KEY_show_not_connected_peers }) {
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
    QDialog::resizeEvent(event);

    auto const rect = geometry();
    prefs_.set(TR_KEY_details_window_width, rect.width());
    prefs_.set(TR_KEY_details_window_height, rect.height());
}

void DetailsDialog::setIds(tr::app::TorrentList::Ids ids)
{
    details_.set_ids(std::move(ids), ui_.labelsLineEdit->text().toStdString());
}

void DetailsDialog::resetUI()
{
    // everything redraws now, so nothing is left for the debounce
    ui_debounce_timer_.stop();
    pending_parts_ = {};

    comment_text_.reset();
    // The typed text was for the torrents shown before. Drop it before the refresh, which disables the Options tab
    // when no torrent is shown: that takes focus from a spin box, which would then read the text and keep it.
    dropSpinTyping();

    refreshUI(tr::app::AllDetailsParts);
}

void DetailsDialog::refreshPref(tr_quark const key)
{
    if (key == TR_KEY_show_tracker_scrapes) {
        tracker_delegate_->setShowMore(prefs_.get<bool>(key));
        ui_.trackersView->doItemsLayout();
    } else if (key == TR_KEY_show_extra_peer_details || key == TR_KEY_show_not_connected_peers) {
        bool const more = prefs_.get<bool>(TR_KEY_show_extra_peer_details);
        bool const not_connected = prefs_.get<bool>(TR_KEY_show_not_connected_peers);
        for (auto const column : tr::app::PeerColumns) {
            ui_.peersView->setColumnHidden(col(column), !tr::app::is_peer_column_shown(column, more, not_connected));
        }
        // a hidden column has no header that shows or changes the sort
        if (ui_.peersView->isColumnHidden(ui_.peersView->sortColumn())) {
            ui_.peersView->sortByColumn(col(tr::app::DefaultPeerSortColumn), Qt::AscendingOrder);
        }
        details_.show_not_connected_peers(not_connected);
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
    details_.set_labels(ui_.labelsLineEdit->text().toStdString());
    refreshLabels(); // the typed text may have held back a redraw
}

void DetailsDialog::refreshLabels()
{
    if (!details_.show_labels(ui_.labelsLineEdit->text().toStdString())) {
        return;
    }

    auto const& field = details_.labels_field();
    auto const mixed = tr("Mixed");
    ui_.labelsLineEdit->setText(Utils::qstringFromUtf8(field.text()));
    ui_.labelsLineEdit->setPlaceholderText(field.mixed() ? mixed : tr("None"));
    ui_.labelsLineEdit->setAccessibleDescription(field.mixed() ? mixed : QString{});
    ui_.labelsLineEdit->setReadOnly(!field.editable());
    ui_.labelsLineEdit->setEnabled(!field.mixed());
}

void DetailsDialog::refreshUI(tr::app::DetailsParts const& parts)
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
        refreshOptions(torrents);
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

void DetailsDialog::refreshOptions(std::vector<Torrent const*> const& torrents)
{
    // with no torrent shown, e.g. after the session stops, an edit would go to none
    ui_.optionsTab->setEnabled(!std::empty(torrents));

    if (auto const opts = details_.options()) {
        setCheck(ui_.sessionLimitCheck, opts->honors_session_limits);
        setCheck(ui_.singleDownCheck, opts->download_limited, ui_.singleDownSpin);
        setCheck(ui_.singleUpCheck, opts->upload_limited, ui_.singleUpSpin);

        setCombo(ui_.bandwidthPriorityCombo, opts->bandwidth_priority);
        setCombo(ui_.ratioCombo, opts->seed_ratio_mode);
        setCombo(ui_.idleCombo, opts->seed_idle_mode);
        refreshSeedLimitSpins();

        ui_.singleDownSpin->setNumber(opts->download_limit);
        ui_.singleUpSpin->setNumber(opts->upload_limit);
        ui_.peerLimitSpin->setNumber(opts->peer_limit);
        ui_.ratioSpin->setNumber(opts->seed_ratio_limit);
        ui_.idleSpin->setNumber(opts->seed_idle_limit);
    }
}

void DetailsDialog::refreshPeers(std::vector<Torrent const*> const& torrents)
{
    auto new_items = QList<QTreeWidgetItem*>{};

    ui_.peersView->setSortingEnabled(false);
    tr::app::refresh_peer_rows(
        peers_,
        torrents,
        prefs_.get<bool>(TR_KEY_show_not_connected_peers),
        std::time(nullptr),
        [&](PeerListItem item) {
            auto* const row = new PeerItem{ std::move(item), icon_encrypted_ };
            new_items << row;
            return row;
        },
        [this](PeerItem* const row, PeerListItem item) { row->refresh(std::move(item), icon_encrypted_); },
        [](PeerItem* const row) { delete row; }); // ~QTreeWidgetItem removes it from the view
    ui_.peersView->addTopLevelItems(new_items);
    ui_.peersView->setSortingEnabled(true);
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

    if (auto const& eta = info->eta; !eta) {
        ui_.remainingTimeValueLabel->setText(mixed);
    } else {
        ui_.remainingTimeValueLabel->setText(*eta ? Formatter::timeToString(**eta) : unknown);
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

    ui_.addedValueLabel->setText(info->added ? Formatter::dateTimeToString(*info->added).value_or(tr("N/A")) : mixed);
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
    auto const has_creator = !std::empty(origin.creator);
    auto const date = Formatter::dateTimeToString(origin.date);

    if (has_creator && date) {
        return TR_FORMAT("Created by {creator} on {date}", fmt::arg("creator", origin.creator), fmt::arg("date", *date));
    }

    if (has_creator) {
        return TR_FORMAT("Created by {creator}", fmt::arg("creator", origin.creator));
    }

    if (date) {
        return TR_FORMAT("Created on {date}", fmt::arg("date", *date));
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

    Utils::alignFirstColumns({ ui_.activitySectionLayout, ui_.detailsSectionLayout });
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
    ui_.singleDownSpin->setSuffix(Formatter::speedSuffix());
    ui_.singleUpSpin->setSuffix(Formatter::speedSuffix());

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

    Utils::alignFirstColumns({ ui_.speedSectionLayout, ui_.seedingLimitsSectionLayout, ui_.peerConnectionsSectionLayout });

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

    //: Spin box format, "Stop seeding if idle for: [ 5 minutes ]"
    Utils::bindSpinBoxFormat(
        ui_.idleSpin,
        "DetailsDialog",
        QT_TRANSLATE_N_NOOP("DetailsDialog", "{minutes:L} minute(s)"),
        "minutes");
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
    auto const speed_width_str = QString::fromStdString(Speed{ 1024U, Speed::Units::MByps }.to_string());

    auto titles = QStringList{};
    for (auto const column : tr::app::PeerColumns) {
        titles << peerColumnTitle(column);
    }
    ui_.peersView->setHeaderLabels(titles);
    ui_.peersView->sortByColumn(col(tr::app::DefaultPeerSortColumn), Qt::AscendingOrder);

    auto const set_width = [this](PeerColumn const column, QString const& sample) {
        Utils::fitColumn(ui_.peersView, col(column), { sample });
    };

    ui_.peersView->setColumnWidth(col(PeerColumn::Encrypted), 20);
    set_width(PeerColumn::UploadSpeed, speed_width_str);
    set_width(PeerColumn::UploadRequests, QStringLiteral("888"));
    set_width(PeerColumn::DownloadSpeed, speed_width_str);
    set_width(PeerColumn::DownloadRequests, QStringLiteral("888"));
    set_width(PeerColumn::Progress, QStringLiteral("100%"));
    set_width(PeerColumn::Flags, QStringLiteral("ODUK?EXI"));
    set_width(PeerColumn::State, peerStateName(PeerState::Connecting));
    set_width(PeerColumn::Address, QStringLiteral("888.888.888.888"));
    set_width(PeerColumn::Source, peerSourceName("ltep"));
    set_width(PeerColumn::Fails, QStringLiteral("888"));

    bindPrefCheckBox(ui_.showExtraPeerDetailsCheck, TR_KEY_show_extra_peer_details);
    bindPrefCheckBox(ui_.showNotConnectedPeersCheck, TR_KEY_show_not_connected_peers);
}

void DetailsDialog::initFilesTab()
{
    ui_.filesView->setFiles(details_.files());
}
