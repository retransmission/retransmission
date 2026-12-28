// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "PrefsDialog.h"

#include <cassert>
#include <cstdint> // int64_t
#include <optional>

#include <QtCore/QCoreApplication>
#include <QtCore/QLocale>
#include <QtCore/QTime>
#include <QtCore/QUrl>

#include <QtGui/QDesktopServices>

#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QSystemTrayIcon>
#include <QtWidgets/QTimeEdit>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <libtransmission-app/prefs-form.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "ColumnResizer.h"
#include "Formatter.h"
#include "FreeSpaceLabel.h"
#include "SessionErrors.h"
#include "Speed.h"
#include "TrFormat.h"
#include "Utils.h"
#include "VariantHelpers.h"

using namespace tr;

namespace
{

// selects nothing if no item has `val`
template<typename T>
void selectItemData(QComboBox* const combo, T const val)
{
    combo->setCurrentIndex(combo->findData(static_cast<int>(val)));
}

[[nodiscard]] QTime timeFromMinutes(int const minutes)
{
    return QTime{ 0, 0 }.addSecs(minutes * 60);
}

[[nodiscard]] int minutesFromTime(QTime const& time)
{
    return time.msecsSinceStartOfDay() / (1000 * 60);
}

[[nodiscard]] QString listUpdateText(QString const& headline, QString const& detail)
{
    return QStringLiteral("<b>%1</b><p>%2</p>").arg(headline, detail);
}

} // namespace

// Edits the pref for `key` through the form whenever `w` emits `signal`. `w` follows the enable rule for `key`.
template<typename T, typename W, typename Signal>
void PrefsDialog::bindEdits(W* const w, tr_quark const key, Signal const signal)
{
    connect(w, signal, this, [this, key](T const& val) { binder_.edit(key, val); });
    bindFormEnabled({ w }, key);
}

// while the session doesn't offer `key`'s pref, each widget hides or its tooltip says why
void PrefsDialog::bindFormEnabled(QWidgetList const& widgets, tr_quark const key)
{
    for (auto* const w : widgets) {
        binder_.follow_state(key, [w, own_tooltip = w->toolTip()](tr::app::ControlState const& state) {
            w->setEnabled(state.enabled);
            if (state.visible) {
                w->setVisible(*state.visible);
            }
            if (auto const gate = state.unsupported) {
                w->setToolTip(*gate == tr::app::PrefGate::None ? own_tooltip : getUnsupportedText(*gate));
            }
        });
    }
}

// Binds a combo box whose items hold their pref values as item data.
template<typename T>
void PrefsDialog::initFormCombo(QComboBox* const w, tr_quark const key)
{
    binder_.show_value<T>(key, [w](T const value) { selectItemData(w, value); });
    connect(w, qOverload<int>(&QComboBox::activated), this, [this, key, w](int const idx) {
        binder_.edit(key, static_cast<T>(w->itemData(idx).toInt()));
    });
    bindFormEnabled({ w }, key);
}

void PrefsDialog::initFormWidget(QCheckBox* const w, tr_quark const key)
{
    binder_.show_value<bool>(key, [w](bool const checked) { w->setChecked(checked); });
    bindEdits<bool>(w, key, &QCheckBox::toggled);
}

// a number, `T` being `int` for a QSpinBox or `double` for a QDoubleSpinBox
template<typename T, typename Spin>
void PrefsDialog::initFormSpin(Spin* const w, tr_quark const key)
{
    Utils::setRange(w, tr::app::PrefsForm::control(key).number);
    // so a typed number is one edit, made when its editing finishes
    w->setKeyboardTracking(false);

    binder_.show_value<T>(key, [w] { return w->value(); }, [w](T const value) { w->setValue(value); });
    bindEdits<T>(w, key, qOverload<T>(&Spin::valueChanged));
    connect(w, &QAbstractSpinBox::editingFinished, this, [this, key] { form_.finish(key); });
}

void PrefsDialog::initFormWidget(QDoubleSpinBox* const w, tr_quark const key)
{
    initFormSpin<double>(w, key);
}

// multi-line text, which commits when focus leaves it
void PrefsDialog::initFormWidget(QPlainTextEdit* const w, tr_quark const key)
{
    binder_.show_value<QString>(key, [w] { return w->toPlainText(); }, [w](QString const& text) { w->setPlainText(text); });
    connect(w, &QPlainTextEdit::textChanged, this, [this, key, w] { binder_.edit(key, w->toPlainText()); });
    connect(qApp, &QApplication::focusChanged, w, [this, key, w](QWidget* const old, QWidget* /*now*/) {
        if (old == w) {
            form_.finish(key);
        }
    });
    bindFormEnabled({ w }, key);
}

// text, e.g. a typed path, which commits on Enter or when focus leaves it
void PrefsDialog::initFormWidget(QLineEdit* const w, tr_quark const key)
{
    binder_.show_value<QString>(key, [w] { return w->text(); }, [w](QString const& text) { w->setText(text); });
    bindEdits<QString>(w, key, &QLineEdit::textEdited);
    connect(w, &QLineEdit::editingFinished, this, [this, key] { form_.finish(key); });
}

// a browsed path, which each pick commits
void PrefsDialog::initFormWidget(PathButton* const w, tr_quark const key)
{
    if (tr::app::prefs_is_core(key)) {
        w->setSession(session_);
    }

    binder_.show_value<QString>(key, [w](QString const& path) { w->setPath(path); });
    connect(w, &PathButton::pathChanged, this, [this, key](QString const& path) { binder_.choose(key, path); });
    bindFormEnabled({ w }, key);
}

void PrefsDialog::initFormWidget(QSpinBox* const w, tr_quark const key)
{
    initFormSpin<int>(w, key);
}

// a time of day, as minutes since midnight
void PrefsDialog::initFormWidget(QTimeEdit* const w, tr_quark const key)
{
    auto const& number = tr::app::PrefsForm::control(key).number;
    w->setTimeRange(timeFromMinutes(static_cast<int>(number.min)), timeFromMinutes(static_cast<int>(number.max)));
    // so a typed time is one edit, made when its editing finishes
    w->setKeyboardTracking(false);

    binder_.show_value<int>(
        key,
        [w] { return minutesFromTime(w->time()); },
        [w](int const minutes) { w->setTime(timeFromMinutes(minutes)); });
    connect(w, &QTimeEdit::timeChanged, this, [this, key](QTime const& time) { binder_.edit(key, minutesFromTime(time)); });
    connect(w, &QAbstractSpinBox::editingFinished, this, [this, key] { form_.finish(key); });
    bindFormEnabled({ w }, key);
}

void PrefsDialog::initRemoteTab()
{
    initFormWidget(ui_.enableRpcCheck, TR_KEY_rpc_enabled);
    initFormWidget(ui_.rpcPortSpin, TR_KEY_rpc_port);
    initFormWidget(ui_.requireRpcAuthCheck, TR_KEY_rpc_authentication_required);
    initFormWidget(ui_.rpcUsernameEdit, TR_KEY_rpc_username);
    initFormWidget(ui_.rpcPasswordEdit, TR_KEY_rpc_password);
    initFormWidget(ui_.enableRpcWhitelistCheck, TR_KEY_rpc_whitelist_enabled);
    initFormWidget(ui_.rpcWhitelistEdit, TR_KEY_rpc_whitelist);

    bindFormEnabled({ ui_.rpcPortLabel }, TR_KEY_rpc_port);
    bindFormEnabled({ ui_.rpcUsernameLabel }, TR_KEY_rpc_username);
    bindFormEnabled({ ui_.rpcPasswordLabel }, TR_KEY_rpc_password);
    bindFormEnabled({ ui_.rpcWhitelistLabel }, TR_KEY_rpc_whitelist);

    connect(ui_.openWebClientButton, &QAbstractButton::clicked, this, [this] {
        QDesktopServices::openUrl(QUrl{ Utils::qstringFromUtf8(form_.web_client_url()) });
    });
    web_client_connection_ = session_.web_client_changed.connect_scoped(&PrefsDialog::updateWebClientButton, this);
    updateWebClientButton();
}

void PrefsDialog::updateWebClientButton()
{
    ui_.openWebClientButton->setEnabled(session_.can_open_web_client());
}

void PrefsDialog::initSpeedTab()
{
    auto const suffix = QStringLiteral(" %1").arg(Speed::displayName(Speed::Units::KByps));

    ui_.uploadSpeedLimitSpin->setSuffix(suffix);
    ui_.downloadSpeedLimitSpin->setSuffix(suffix);
    ui_.altUploadSpeedLimitSpin->setSuffix(suffix);
    ui_.altDownloadSpeedLimitSpin->setSuffix(suffix);

    auto* const alt_description = ui_.altSpeedLimitsSectionDescriptionLabel;
    alt_description->setText(QStringLiteral("<small>%1</small>").arg(alt_description->text()));

    initFormWidget(ui_.uploadSpeedLimitCheck, TR_KEY_speed_limit_up_enabled);
    initFormWidget(ui_.uploadSpeedLimitSpin, TR_KEY_speed_limit_up);
    initFormWidget(ui_.downloadSpeedLimitCheck, TR_KEY_speed_limit_down_enabled);
    initFormWidget(ui_.downloadSpeedLimitSpin, TR_KEY_speed_limit_down);
    initFormWidget(ui_.altUploadSpeedLimitSpin, TR_KEY_alt_speed_up);
    initFormWidget(ui_.altDownloadSpeedLimitSpin, TR_KEY_alt_speed_down);
    initFormWidget(ui_.altSpeedLimitScheduleCheck, TR_KEY_alt_speed_time_enabled);
    initFormWidget(ui_.altSpeedLimitStartTimeEdit, TR_KEY_alt_speed_time_begin);
    initFormWidget(ui_.altSpeedLimitEndTimeEdit, TR_KEY_alt_speed_time_end);
    bindFormEnabled({ ui_.altSpeedLimitToLabel }, TR_KEY_alt_speed_time_end);

    auto* const days_combo = ui_.altSpeedLimitDaysCombo;
    auto const locale = QLocale{};
    for (auto const day : tr::app::schedule_day_choices(locale.firstDayOfWeek())) {
        days_combo->addItem(getScheduleDayText(day, locale), static_cast<int>(day));
    }
    initFormCombo<int>(days_combo, TR_KEY_alt_speed_time_day);
    bindFormEnabled({ ui_.altSpeedLimitDaysLabel }, TR_KEY_alt_speed_time_day);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.speedLimitsSectionLayout);
    cr->addLayout(ui_.altSpeedLimitsSectionLayout);
    cr->update();
}

void PrefsDialog::initDesktopTab()
{
    ui_.showTrayIconCheck->setText(Utils::withAppName(ui_.showTrayIconCheck->text()));
    initFormWidget(ui_.showTrayIconCheck, TR_KEY_show_notification_area_icon);
    initFormWidget(ui_.startMinimizedCheck, TR_KEY_start_minimized);
    initFormWidget(ui_.notifyOnTorrentAddedCheck, TR_KEY_torrent_added_notification_enabled);
    initFormWidget(ui_.notifyOnTorrentCompletedCheck, TR_KEY_torrent_complete_notification_enabled);
    initFormWidget(ui_.playSoundOnTorrentCompletedCheck, TR_KEY_torrent_complete_sound_enabled);
    initFormWidget(ui_.preventSleepCheck, TR_KEY_inhibit_desktop_hibernation);
}

QString PrefsDialog::getScheduleDayText(tr_sched_day const day, QLocale const& locale)
{
    switch (day) {
    case TR_SCHED_ALL:
        return tr("Every Day");
    case TR_SCHED_WEEKDAY:
        return tr("Weekdays");
    case TR_SCHED_WEEKEND:
        return tr("Weekends");
    default:
        break;
    }

    return locale.dayName(tr::app::iso_weekday(day));
}

// why a session doesn't offer the prefs behind `gate`, for a control that stays to say so
QString PrefsDialog::getUnsupportedText(tr::app::PrefGate const gate)
{
    switch (gate) {
    case tr::app::PrefGate::RpcServer:
        return tr("Not supported by remote sessions");
    case tr::app::PrefGate::None:
    case tr::app::PrefGate::InhibitSleep:
    case tr::app::PrefGate::TrayIcon:
        break;
    }

    return {};
}

QString PrefsDialog::getPortStatusText(tr::app::Session::PortStatus const status)
{
    switch (status) {
    case tr::app::Session::PortStatus::Unknown:
        return tr("unknown");
    case tr::app::Session::PortStatus::Checking:
        return tr("checking…");
    case tr::app::Session::PortStatus::Open:
        return tr("open");
    case tr::app::Session::PortStatus::Closed:
        return tr("closed");
    case tr::app::Session::PortStatus::Error:
        return tr("error");
    }

    return {};
}

void PrefsDialog::updatePortStatusLabel()
{
    auto const status = session_.port_status_summary();
    auto const status_ipv4 = getPortStatusText(status.ipv4);

    ui_.peerPortStatusLabel->setText(
        !status.ipv6 ? TR_FORMAT("Status: <b>{status}</b>", fmt::arg("status", status_ipv4)) :
                       TR_FORMAT(
                           "Status: <b>{status_ipv4}</b> (IPv4), <b>{status_ipv6}</b> (IPv6)",
                           fmt::arg("status_ipv4", status_ipv4),
                           fmt::arg("status_ipv6", getPortStatusText(*status.ipv6))));
}

void PrefsDialog::initNetworkTab()
{
    initFormWidget(ui_.peerPortSpin, TR_KEY_peer_port);
    initFormWidget(ui_.randomPeerPortCheck, TR_KEY_peer_port_random_on_start);
    initFormWidget(ui_.enablePortForwardingCheck, TR_KEY_port_forwarding_enabled);
    initFormWidget(ui_.torrentPeerLimitSpin, TR_KEY_peer_limit_per_torrent);
    initFormWidget(ui_.globalPeerLimitSpin, TR_KEY_peer_limit_global);
    initFormWidget(ui_.enableUtpCheck, TR_KEY_utp_enabled);
    initFormWidget(ui_.enablePexCheck, TR_KEY_pex_enabled);
    initFormWidget(ui_.enableDhtCheck, TR_KEY_dht_enabled);
    initFormWidget(ui_.enableLpdCheck, TR_KEY_lpd_enabled);
    initFormWidget(ui_.defaultTrackersPlainTextEdit, TR_KEY_default_trackers);
    initListSection(tr::app::Session::ListKind::DefaultTrackers);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.incomingPeersSectionLayout);
    cr->addLayout(ui_.peerLimitsSectionLayout);
    cr->addLayout(ui_.defaultTrackersSectionLayout);
    cr->update();

    connect(ui_.testPeerPortButton, &QAbstractButton::clicked, this, [this] { form_.test_port(); });
    bindFormEnabled({ ui_.testPeerPortButton }, TR_KEY_peer_port);
    port_test_connection_ = session_.port_test_changed.connect_scoped(&PrefsDialog::updatePortStatusLabel, this);
    updatePortStatusLabel();
}

void PrefsDialog::initListSection(tr::app::Session::ListKind const kind)
{
    auto const keys = tr::app::Session::list_keys(kind);
    auto const is_blocklist = kind == tr::app::Session::ListKind::Blocklist;
    auto* const url_edit = is_blocklist ? ui_.blocklistEdit : ui_.defaultTrackersUrlEdit;
    auto* const update_button = is_blocklist ? ui_.updateBlocklistButton : ui_.updateDefaultTrackersButton;

    initFormWidget(is_blocklist ? ui_.blocklistCheck : ui_.defaultTrackersUrlCheck, keys.enabled);
    initFormWidget(url_edit, keys.url);
    initFormWidget(is_blocklist ? ui_.autoUpdateBlocklistCheck : ui_.autoUpdateDefaultTrackersCheck, keys.updates_enabled);
    bindFormEnabled(
        { is_blocklist ? ui_.blocklistStatusLabel : ui_.defaultTrackersStatusLabel,
          is_blocklist ? ui_.blocklistDateLabel : ui_.defaultTrackersDateLabel },
        keys.url);

    auto const refresh_button = [this, kind, update_button, url_edit] {
        update_button->setEnabled(form_.can_update_list(kind, url_edit->text().toStdString()));
    };
    connect(url_edit, &QLineEdit::textChanged, this, refresh_button);
    binder_.follow_state(keys.url, [refresh_button](tr::app::ControlState const& /*state*/) { refresh_button(); });
    connect(update_button, &QAbstractButton::clicked, this, [this, kind] { onUpdateListClicked(kind); });

    updateListLabel(kind);
}

void PrefsDialog::onUpdateListClicked(tr::app::Session::ListKind const kind)
{
    auto& box = list_boxes_[static_cast<size_t>(kind)];
    if (box != nullptr) {
        box->close();
    }

    auto const is_blocklist = kind == tr::app::Session::ListKind::Blocklist;
    box = new QMessageBox{ QMessageBox::Information,
                           QString{},
                           listUpdateText(
                               is_blocklist ? tr("Update Blocklist") : tr("Update Tracker List"),
                               is_blocklist ? tr("Getting new blocklist…") : tr("Getting new tracker list…")),
                           QMessageBox::Close,
                           this };
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setTextFormat(Qt::RichText);
    box->show();

    form_.update_list(kind);
}

void PrefsDialog::onListUpdated(tr::app::Session::ListKind const kind, int64_t const count) const
{
    auto const& box = list_boxes_[static_cast<size_t>(kind)];
    if (box == nullptr) {
        return;
    }

    auto const detail = kind == tr::app::Session::ListKind::Blocklist ?
        TR_FORMAT_N("Blocklist now has {count:L} rule(s).", count, fmt::arg("count", count)) :
        TR_FORMAT_N("Tracker list now has {count:L} tracker(s).", count, fmt::arg("count", count));
    box->setText(listUpdateText(tr("Update succeeded!"), detail));
}

void PrefsDialog::onListUpdateFailed(tr::app::Session::ListKind const kind, std::optional<tr::app::RequestError> const& error)
    const
{
    auto const& box = list_boxes_[static_cast<size_t>(kind)];
    if (box == nullptr) {
        return;
    }

    // SECURITY: `error`'s message originates from the session -- a remote daemon can be hostile --
    // and this dialog renders RichText, so toHtmlEscaped() stops markup injection.
    auto const is_blocklist = kind == tr::app::Session::ListKind::Blocklist;
    auto const why = error ? SessionErrors::errorText(*error) : QString{};
    auto const fallback = is_blocklist ? tr("Couldn't update blocklist") : tr("Couldn't update tracker list");
    auto const headline = is_blocklist ? tr("Download of the blocklist failed.") : tr("Download of the tracker list failed.");
    box->setText(listUpdateText(headline, why.isEmpty() ? fallback : why.toHtmlEscaped()));
}

void PrefsDialog::initPrivacyTab()
{
    ui_.encryptionModeCombo->addItem(tr("Allow encryption"), TR_CLEAR_PREFERRED);
    ui_.encryptionModeCombo->addItem(tr("Prefer encryption"), TR_ENCRYPTION_PREFERRED);
    ui_.encryptionModeCombo->addItem(tr("Require encryption"), TR_ENCRYPTION_REQUIRED);
    initFormCombo<tr_encryption_mode>(ui_.encryptionModeCombo, TR_KEY_encryption);

    initListSection(tr::app::Session::ListKind::Blocklist);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.encryptionSectionLayout);
    cr->addLayout(ui_.blocklistSectionLayout);
    cr->update();
}

void PrefsDialog::initSeedingTab()
{
    ui_.doneSeedingScriptButton->setMode(PathButton::FileMode);
    ui_.doneSeedingScriptButton->setTitle(tr("Select \"Torrent Done Seeding\" Script"));

    initFormWidget(ui_.ratioLimitCheck, TR_KEY_seed_ratio_limited);
    initFormWidget(ui_.ratioLimitSpin, TR_KEY_seed_ratio_limit);
    initFormWidget(ui_.idleLimitCheck, TR_KEY_idle_seeding_limit_enabled);
    initFormWidget(ui_.idleLimitSpin, TR_KEY_idle_seeding_limit);
    initFormWidget(ui_.doneSeedingScriptCheck, TR_KEY_script_torrent_done_seeding_enabled);
    initFormWidget(ui_.doneSeedingScriptButton, TR_KEY_script_torrent_done_seeding_filename);
    initFormWidget(ui_.doneSeedingScriptEdit, TR_KEY_script_torrent_done_seeding_filename);

    auto const update_idle_limit_format = [this] {
        //: Spin box format, "Stop seeding if idle for: [ 5 minutes ]"
        auto const* const units_format = QT_TRANSLATE_N_NOOP("PrefsDialog", "{minutes:L} minute(s)");
        Utils::updateSpinBoxFormat(ui_.idleLimitSpin, "PrefsDialog", units_format, "minutes");
    };
    connect(ui_.idleLimitSpin, qOverload<int>(&QSpinBox::valueChanged), this, update_idle_limit_format);
    update_idle_limit_format();
}

void PrefsDialog::initDownloadingTab()
{
    ui_.watchDirButton->setMode(PathButton::DirectoryMode);
    ui_.downloadDirButton->setMode(PathButton::DirectoryMode);
    ui_.incompleteDirButton->setMode(PathButton::DirectoryMode);
    ui_.doneDownloadingScriptButton->setMode(PathButton::FileMode);

    ui_.watchDirButton->setTitle(tr("Select Watch Directory"));
    ui_.downloadDirButton->setTitle(tr("Select Destination Folder"));
    ui_.incompleteDirButton->setTitle(tr("Select Incomplete Directory"));
    ui_.doneDownloadingScriptButton->setTitle(tr("Select \"Torrent Done Downloading\" Script"));

    ui_.watchDirButton->setMinimumWidth(200);

    ui_.downloadDirFreeSpaceLabel->setSession(session_);

    initFormWidget(ui_.watchDirCheck, TR_KEY_watch_dir_enabled);
    initFormWidget(ui_.watchDirButton, TR_KEY_watch_dir);
    initFormWidget(ui_.showTorrentOptionsDialogCheck, TR_KEY_show_options_window);
    initFormWidget(ui_.startAddedTorrentsCheck, TR_KEY_start_added_torrents);
    initFormWidget(ui_.detectTorrentFromClipboard, TR_KEY_read_clipboard);
    initFormWidget(ui_.trashTorrentFileCheck, TR_KEY_trash_original_torrent_files);
    initFormWidget(ui_.downloadDirButton, TR_KEY_download_dir);
    initFormWidget(ui_.downloadDirEdit, TR_KEY_download_dir);
    binder_.show_value<QString>(TR_KEY_download_dir, [label = ui_.downloadDirFreeSpaceLabel](QString const& path) {
        label->setPath(path);
    });
    initFormWidget(ui_.downloadQueueSizeSpin, TR_KEY_download_queue_size);
    initFormWidget(ui_.queueStalledMinutesSpin, TR_KEY_queue_stalled_minutes);
    initFormWidget(ui_.renamePartialFilesCheck, TR_KEY_rename_partial_files);
    initFormWidget(ui_.incompleteDirCheck, TR_KEY_incomplete_dir_enabled);
    initFormWidget(ui_.incompleteDirButton, TR_KEY_incomplete_dir);
    initFormWidget(ui_.incompleteDirEdit, TR_KEY_incomplete_dir);
    initFormWidget(ui_.doneDownloadingScriptCheck, TR_KEY_script_torrent_done_enabled);
    initFormWidget(ui_.doneDownloadingScriptButton, TR_KEY_script_torrent_done_filename);
    initFormWidget(ui_.doneDownloadingScriptEdit, TR_KEY_script_torrent_done_filename);
    initFormWidget(ui_.downloadDoneVerifyCheck, TR_KEY_torrent_complete_verify_enabled);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.addingSectionLayout);
    cr->addLayout(ui_.downloadQueueSectionLayout);
    cr->addLayout(ui_.incompleteSectionLayout);
    cr->update();

    auto const update_queue_stalled_format = [this] {
        //: Spin box format, "Download is inactive if data sharing stopped: [ 5 minutes ago ]"
        auto const* const units_format = QT_TRANSLATE_N_NOOP("PrefsDialog", "{minutes_ago:L} minute(s) ago");
        Utils::updateSpinBoxFormat(ui_.queueStalledMinutesSpin, "PrefsDialog", units_format, "minutes_ago");
    };
    connect(ui_.queueStalledMinutesSpin, qOverload<int>(&QSpinBox::valueChanged), this, update_queue_stalled_format);
    update_queue_stalled_format();
}

void PrefsDialog::updateLocality()
{
    // Path pickers browse this machine, so a remote session's paths get text fields.
    // The watch dir is this client's own, so it keeps its picker.
    auto const show_editor =
        [is_local = session_.is_local_filesystem()](QStackedWidget* const stack, QWidget* const button, QWidget* const edit) {
            stack->setCurrentWidget(is_local ? button : edit);
            stack->setFixedHeight(stack->currentWidget()->sizeHint().height());
        };
    show_editor(ui_.downloadDirStack, ui_.downloadDirButton, ui_.downloadDirEdit);
    show_editor(ui_.incompleteDirStack, ui_.incompleteDirButton, ui_.incompleteDirEdit);
    show_editor(ui_.doneDownloadingScriptStack, ui_.doneDownloadingScriptButton, ui_.doneDownloadingScriptEdit);
    show_editor(ui_.doneSeedingScriptStack, ui_.doneSeedingScriptButton, ui_.doneSeedingScriptEdit);
    ui_.downloadDirLabel->setBuddy(ui_.downloadDirStack->currentWidget());
}

// ---

PrefsDialog::PrefsDialog(tr::app::Session& session, tr::app::Prefs& prefs, QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , prefs_{ prefs }
    , form_{ prefs_, session_, timer_maker_, QSystemTrayIcon::isSystemTrayAvailable() }
{
    ui_.setupUi(this);
    setWindowTitle(Utils::withAppName(windowTitle()));

    initSpeedTab();
    initDownloadingTab();
    initSeedingTab();
    initPrivacyTab();
    initNetworkTab();
    initDesktopTab();
    initRemoteTab();

    updateLocality();

    type_changed_connection_ = session_.type_changed.connect_scoped(&PrefsDialog::updateLocality, this);
    list_info_connection_ = session_.list_info_changed.connect_scoped(&PrefsDialog::updateListLabel, this);
    list_updated_connection_ = session_.list_updated.connect_scoped(&PrefsDialog::onListUpdated, this);
    list_update_failed_connection_ = session_.list_update_failed.connect_scoped(&PrefsDialog::onListUpdateFailed, this);
    // the stop ends an update unreported, and a result shown is the stopped session's
    stopped_connection_ = session_.stopped.connect_scoped([this] {
        for (auto const& box : list_boxes_) {
            if (box != nullptr) {
                box->close();
            }
        }
    });

    adjustSize();
}

PrefsDialog::~PrefsDialog()
{
    // Hide here, not in ~QDialog: hiding takes focus from the dialog,
    // which runs focus-out handlers that save prefs through this class's members.
    hide();
}

void PrefsDialog::updateListLabel(tr::app::Session::ListKind const kind)
{
    // PrefsDialog.ui italicizes both labels, so their msgids carry no markup and other clients can share them
    using Updated = tr::app::Session::ListInfo::Updated;
    auto const& info = session_.list_info(kind);
    auto const is_blocklist = kind == tr::app::Session::ListKind::Blocklist;
    auto* const status_label = is_blocklist ? ui_.blocklistStatusLabel : ui_.defaultTrackersStatusLabel;
    auto* const date_label = is_blocklist ? ui_.blocklistDateLabel : ui_.defaultTrackersDateLabel;

    status_label->setVisible(info.count.has_value());
    if (info.count) {
        status_label->setText(
            is_blocklist ?
                TR_FORMAT_N("Blocklist contains {count:L} rule(s)", *info.count, fmt::arg("count", *info.count)) :
                TR_FORMAT_N("Tracker list contains {count:L} tracker(s)", *info.count, fmt::arg("count", *info.count)));
    }

    auto date_text = QString{};
    if (info.updated == Updated::Never) {
        date_text = is_blocklist ? tr("Blocklist has never been updated") : tr("Tracker list has never been updated");
    } else if (info.updated == Updated::At) {
        if (auto const date = Formatter::dateTimeToString(info.updated_at.time_since_epoch().count())) {
            date_text = is_blocklist ? TR_FORMAT("Blocklist last updated {date}", fmt::arg("date", *date)) :
                                       TR_FORMAT("Tracker list last updated {date}", fmt::arg("date", *date));
        }
    }
    date_label->setVisible(!date_text.isEmpty());
    if (!date_text.isEmpty()) {
        date_label->setText(date_text);
    }
}
