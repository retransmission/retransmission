// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "PrefsDialog.h"

#include <algorithm>
#include <cassert>
#include <cstdint> // int64_t
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QLocale>
#include <QtCore/QSignalBlocker>
#include <QtCore/QTime>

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
#include <QtWidgets/QTimeEdit>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <libtransmission-app/prefs-form.h>

#include "ColumnResizer.h"
#include "FreeSpaceLabel.h"
#include "Prefs.h"
#include "Session.h"
#include "Speed.h"
#include "TrFormat.h"
#include "Utils.h"

using namespace tr;

namespace
{

// Selects the item of a combo box whose item data is `val`, if any.
template<typename T>
void selectItemData(QComboBox* const combo, T const val)
{
    if (auto const idx = combo->findData(static_cast<int>(val)); idx >= 0) {
        combo->setCurrentIndex(idx);
    }
}

[[nodiscard]] QTime timeFromMinutes(int const minutes)
{
    return QTime{ 0, 0 }.addSecs(minutes * 60);
}

[[nodiscard]] int minutesFromTime(QTime const& time)
{
    return time.msecsSinceStartOfDay() / (1000 * 60);
}

// A setter that leaves a widget alone when `Getter` says it already shows `value`:
// showing a value anew moves a field's cursor, clears its undo, and drops digits being typed.
template<auto Getter, auto Setter>
inline constexpr auto ShowIfChanged = [](auto* const w, auto const& value) {
    if (std::not_equal_to{}(std::invoke(Getter, w), value)) { // -Wfloat-equal flags `!=` on a `double`
        std::invoke(Setter, w, value);
    }
};

} // namespace

// ---

// Runs `setter` with the pref's value now and whenever `key` is refreshed.
template<typename T, typename W, typename Setter>
void PrefsDialog::addUpdater(W* const w, tr_quark const key, Setter const setter)
{
    auto updater = [this, w, key, setter] {
        auto const blocker = QSignalBlocker{ w };
        std::invoke(setter, w, prefs_.get<T>(key));
    };
    updater();
    updaters_.emplace(key, std::move(updater));
}

// Like addUpdater(), and also saves the pref whenever `w` emits `signal`.
template<typename T, typename W, typename Setter, typename Signal>
void PrefsDialog::bind(W* const w, tr_quark const key, Setter const setter, Signal const signal)
{
    addUpdater<T>(w, key, setter);
    connect(w, signal, this, [this, key](T const& val) { set(key, val); });
}

// Enables `widgets` iff every pref in `keys` is true.
void PrefsDialog::bindEnabled(QWidgetList const& widgets, std::initializer_list<tr_quark> const keys)
{
    auto updater = [this, widgets, keys = std::vector<tr_quark>{ keys }] {
        auto const enabled = std::ranges::all_of(keys, [this](tr_quark const key) { return prefs_.get<bool>(key); });
        for (auto* const w : widgets) {
            w->setEnabled(enabled);
        }
    };
    updater();
    for (auto const key : keys) {
        updaters_.emplace(key, updater);
    }
}

// Binds a combo box whose items hold their pref values as item data.
template<typename T>
void PrefsDialog::initCombo(QComboBox* const w, tr_quark const key)
{
    addUpdater<T>(w, key, &selectItemData<T>);

    auto on_activated = [this, key, w](int const idx) {
        set(key, static_cast<T>(w->itemData(idx).toInt()));
    };
    connect(w, qOverload<int>(&QComboBox::activated), this, std::move(on_activated));
}

void PrefsDialog::initWidget(QPlainTextEdit* const w, tr_quark const key)
{
    addUpdater<QString>(w, key, &QPlainTextEdit::setPlainText);

    // We don't want to change the preference every time there's a keystroke
    // in a QPlainTextEdit, so instead of connecting to the textChanged signal,
    // only update the pref when the text changed AND focus was lost.
    auto on_focus_changed = [this, key, w](QWidget* old, QWidget* /*cur*/) {
        if (w == old && w->document()->isModified()) {
            set(key, w->toPlainText());
        }
    };
    connect(qApp, &QApplication::focusChanged, w, std::move(on_focus_changed));
}

void PrefsDialog::initWidget(FreeSpaceLabel* const w, tr_quark const key)
{
    addUpdater<QString>(w, key, &FreeSpaceLabel::setPath);
}

void PrefsDialog::initWidget(QCheckBox* const w, tr_quark const key)
{
    bind<bool>(w, key, &QCheckBox::setChecked, &QCheckBox::toggled);
}

void PrefsDialog::initWidget(QLineEdit* const w, tr_quark const key)
{
    addUpdater<QString>(w, key, &QLineEdit::setText);

    auto on_editing_finished = [this, key, w] {
        if (w->isModified()) {
            set(key, w->text());
        }
    };
    connect(w, &QLineEdit::editingFinished, this, std::move(on_editing_finished));
}

void PrefsDialog::initWidget(QSpinBox* const w, tr_quark const key)
{
    bind<int>(w, key, &QSpinBox::setValue, qOverload<int>(&QSpinBox::valueChanged));
}

// ---

// Like bind(), but the control's edits go through `form_`, which also refreshes it whenever the pref
// changes, by its own commit or elsewhere: `setter` leaves alone a value `w` already shows, as
// ShowIfChanged does. The control follows its enable rule.
template<typename T, typename W, typename Setter, typename Signal>
void PrefsDialog::bindForm(W* const w, tr_quark const key, Setter const setter, Signal const signal)
{
    addUpdater<T>(w, key, setter);
    connect(w, signal, this, [this, key](T const& val) { form_.edit(key, val); });
    bindFormEnabled({ w }, key);
}

// Enables `widgets` iff `form_` enables the control for `key`.
void PrefsDialog::bindFormEnabled(QWidgetList const& widgets, tr_quark const key)
{
    auto updater = [this, widgets, key] {
        auto const enabled = form_.is_enabled(key);
        for (auto* const w : widgets) {
            w->setEnabled(enabled);
        }
    };
    updater();
    enablers_.emplace(key, std::move(updater));
}

// Binds a combo box whose items hold their pref values as item data.
template<typename T>
void PrefsDialog::initFormCombo(QComboBox* const w, tr_quark const key)
{
    addUpdater<T>(w, key, &selectItemData<T>);
    connect(w, qOverload<int>(&QComboBox::activated), this, [this, key, w](int const idx) {
        form_.edit(key, static_cast<T>(w->itemData(idx).toInt()));
    });
    bindFormEnabled({ w }, key);
}

void PrefsDialog::initFormWidget(QCheckBox* const w, tr_quark const key)
{
    bindForm<bool>(w, key, &QCheckBox::setChecked, &QCheckBox::toggled);
}

// a number, `T` being `int` for a QSpinBox or `double` for a QDoubleSpinBox
template<typename T, typename Spin>
void PrefsDialog::initFormSpin(Spin* const w, tr_quark const key)
{
    auto const& number = tr::app::PrefsForm::control(key).number;
    if constexpr (std::is_floating_point_v<T>) {
        // first, as it rounds the range
        w->setDecimals(number.decimals);
    }
    w->setRange(static_cast<T>(number.min), static_cast<T>(number.max));
    w->setSingleStep(static_cast<T>(number.step));
    // so a typed number is one edit, made when its editing finishes
    w->setKeyboardTracking(false);

    bindForm<T>(w, key, ShowIfChanged<&Spin::value, &Spin::setValue>, qOverload<T>(&Spin::valueChanged));
    connect(w, &QAbstractSpinBox::editingFinished, this, [this, key] { form_.finish(key); });
}

void PrefsDialog::initFormWidget(QDoubleSpinBox* const w, tr_quark const key)
{
    initFormSpin<double>(w, key);
}

// a typed path
void PrefsDialog::initFormWidget(QLineEdit* const w, tr_quark const key)
{
    bindForm<QString>(w, key, ShowIfChanged<&QLineEdit::text, &QLineEdit::setText>, &QLineEdit::textEdited);
    connect(w, &QLineEdit::editingFinished, this, [this, key] { form_.finish(key); });
}

// a browsed path, which each pick commits
void PrefsDialog::initFormWidget(PathButton* const w, tr_quark const key)
{
    addUpdater<QString>(w, key, &PathButton::setPath);
    connect(w, &PathButton::pathChanged, this, [this, key](QString const& path) { form_.choose(key, path); });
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

    auto const show_minutes = [](QTimeEdit* const edit, int const minutes) {
        ShowIfChanged<&QTimeEdit::time, &QTimeEdit::setTime>(edit, timeFromMinutes(minutes));
    };
    addUpdater<int>(w, key, show_minutes);
    connect(w, &QTimeEdit::timeChanged, this, [this, key](QTime const& time) { form_.edit(key, minutesFromTime(time)); });
    connect(w, &QAbstractSpinBox::editingFinished, this, [this, key] { form_.finish(key); });
    bindFormEnabled({ w }, key);
}

// ---

void PrefsDialog::initRemoteTab()
{
    initWidget(ui_.enableRpcCheck, TR_KEY_rpc_enabled);
    initWidget(ui_.rpcPortSpin, TR_KEY_rpc_port);
    initWidget(ui_.requireRpcAuthCheck, TR_KEY_rpc_authentication_required);
    initWidget(ui_.rpcUsernameEdit, TR_KEY_rpc_username);
    initWidget(ui_.rpcPasswordEdit, TR_KEY_rpc_password);
    initWidget(ui_.enableRpcWhitelistCheck, TR_KEY_rpc_whitelist_enabled);
    initWidget(ui_.rpcWhitelistEdit, TR_KEY_rpc_whitelist);

    connect(ui_.openWebClientButton, &QAbstractButton::clicked, &session_, &Session::launchWebInterface);

    for (auto const key : { TR_KEY_rpc_enabled, TR_KEY_rpc_authentication_required, TR_KEY_rpc_whitelist_enabled }) {
        updaters_.emplace(key, [this] { updateRemoteTab(); });
    }

    updateRemoteTab();
}

void PrefsDialog::updateRemoteTab()
{
    auto const has_settings = session_.has_rpc_server_settings();
    auto const rpc_active = has_settings && prefs_.get<bool>(TR_KEY_rpc_enabled);
    auto const auth_active = rpc_active && prefs_.get<bool>(TR_KEY_rpc_authentication_required);
    auto const whitelist_active = rpc_active && prefs_.get<bool>(TR_KEY_rpc_whitelist_enabled);

    auto const web_widgets = QWidgetList{ ui_.rpcPortLabel,
                                          ui_.rpcPortSpin,
                                          ui_.requireRpcAuthCheck,
                                          ui_.enableRpcWhitelistCheck };
    auto const auth_widgets = QWidgetList{ ui_.rpcUsernameLabel,
                                           ui_.rpcUsernameEdit,
                                           ui_.rpcPasswordLabel,
                                           ui_.rpcPasswordEdit };
    auto const whitelist_widgets = QWidgetList{ ui_.rpcWhitelistLabel, ui_.rpcWhitelistEdit };

    auto const tooltip = has_settings ? QString{} : tr("Not supported by remote sessions");
    auto const set_widget = [&tooltip](QWidget* const w, bool const enabled) {
        w->setEnabled(enabled);
        w->setToolTip(tooltip);
    };

    set_widget(ui_.enableRpcCheck, has_settings);
    ui_.openWebClientButton->setEnabled(session_.can_open_web_client());

    for (auto* const w : web_widgets) {
        set_widget(w, rpc_active);
    }

    for (auto* const w : auth_widgets) {
        set_widget(w, auth_active);
    }

    for (auto* const w : whitelist_widgets) {
        set_widget(w, whitelist_active);
    }
}

// ---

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

// ---

void PrefsDialog::initDesktopTab()
{
    ui_.showTrayIconCheck->setText(Utils::withAppName(ui_.showTrayIconCheck->text()));
    initWidget(ui_.showTrayIconCheck, TR_KEY_show_notification_area_icon);
    initWidget(ui_.startMinimizedCheck, TR_KEY_start_minimized);
    initWidget(ui_.notifyOnTorrentAddedCheck, TR_KEY_torrent_added_notification_enabled);
    initWidget(ui_.notifyOnTorrentCompletedCheck, TR_KEY_torrent_complete_notification_enabled);
    initWidget(ui_.playSoundOnTorrentCompletedCheck, TR_KEY_torrent_complete_sound_enabled);
    initWidget(ui_.preventSleepCheck, TR_KEY_inhibit_desktop_hibernation);
}

// ---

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
    auto const status_ipv4 = getPortStatusText(session_.port_status(TR_AF_INET));
    auto const status_ipv6 = getPortStatusText(session_.port_status(TR_AF_INET6));

    ui_.peerPortStatusLabel->setText(
        session_.port_status(TR_AF_INET) == session_.port_status(TR_AF_INET6) ?
            TR_FORMAT("Status: <b>{status}</b>", fmt::arg("status", status_ipv4)) :
            TR_FORMAT(
                "Status: <b>{status_ipv4}</b> (IPv4), <b>{status_ipv6}</b> (IPv6)",
                fmt::arg("status_ipv4", status_ipv4),
                fmt::arg("status_ipv6", status_ipv6)));
}

void PrefsDialog::portTestSetEnabled()
{
    auto const sensitive = !session_.port_test_pending();
    ui_.testPeerPortButton->setEnabled(sensitive);
    ui_.peerPortSpin->setEnabled(sensitive);
}

void PrefsDialog::initNetworkTab()
{
    Utils::setRange(ui_.torrentPeerLimitSpin, tr::app::PeerLimitRange);
    Utils::setRange(ui_.globalPeerLimitSpin, tr::app::PeerLimitRange);

    initWidget(ui_.peerPortSpin, TR_KEY_peer_port);
    initWidget(ui_.randomPeerPortCheck, TR_KEY_peer_port_random_on_start);
    initWidget(ui_.enablePortForwardingCheck, TR_KEY_port_forwarding_enabled);
    initWidget(ui_.torrentPeerLimitSpin, TR_KEY_peer_limit_per_torrent);
    initWidget(ui_.globalPeerLimitSpin, TR_KEY_peer_limit_global);
    initWidget(ui_.enableUtpCheck, TR_KEY_utp_enabled);
    initWidget(ui_.enablePexCheck, TR_KEY_pex_enabled);
    initWidget(ui_.enableDhtCheck, TR_KEY_dht_enabled);
    initWidget(ui_.enableLpdCheck, TR_KEY_lpd_enabled);
    initWidget(ui_.defaultTrackersPlainTextEdit, TR_KEY_default_trackers);

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.incomingPeersSectionLayout);
    cr->addLayout(ui_.peerLimitsSectionLayout);
    cr->update();

    connect(ui_.testPeerPortButton, &QAbstractButton::clicked, this, [this] { session_.test_port(); });
    port_test_connection_ = session_.port_test_changed.connect_scoped([this] {
        updatePortStatusLabel();
        portTestSetEnabled();
    });
    session_.forget_port_status();
}

// ---

void PrefsDialog::onUpdateBlocklistClicked()
{
    if (blocklist_box_ != nullptr) {
        blocklist_box_->close();
    }

    blocklist_box_ = new QMessageBox{
        QMessageBox::Information,
        QString{},
        QStringLiteral("<b>%1</b><p>%2</p>").arg(tr("Update Blocklist"), tr("Getting new blocklist…")),
        QMessageBox::Close,
        this
    };
    blocklist_box_->setAttribute(Qt::WA_DeleteOnClose);
    blocklist_box_->setTextFormat(Qt::RichText);
    blocklist_box_->show();

    session_.update_blocklist();
}

void PrefsDialog::onBlocklistUpdated(int64_t const rule_count) const
{
    if (blocklist_box_ != nullptr) {
        blocklist_box_->setText(TR_FORMAT_N(
            "<b>Update succeeded!</b><p>Blocklist now has {count:L} rule(s).</p>",
            static_cast<int>(rule_count),
            fmt::arg("count", rule_count)));
    }
}

void PrefsDialog::onBlocklistUpdateFailed(std::optional<tr::app::RequestError> const& error) const
{
    if (blocklist_box_ == nullptr) {
        return;
    }

    // Keep markup out of the translatable strings (assemble it here) and match the
    // macOS client's wording. The detail line says why the request failed, when
    // anything does, or is a generic fallback otherwise.
    //
    // SECURITY: `error`'s message originates from the session -- a remote daemon can be hostile --
    // and this dialog renders RichText, so toHtmlEscaped() is load-bearing: it stops a
    // malicious daemon from injecting markup here. Don't drop it.
    auto const why = error ? Session::errorText(*error) : QString{};
    auto const detail = why.isEmpty() ? tr("Couldn't update blocklist") : why.toHtmlEscaped();
    blocklist_box_->setText(QStringLiteral("<b>%1</b><p>%2</p>").arg(tr("Download of the blocklist failed."), detail));
}

void PrefsDialog::initPrivacyTab()
{
    ui_.encryptionModeCombo->addItem(tr("Allow encryption"), TR_CLEAR_PREFERRED);
    ui_.encryptionModeCombo->addItem(tr("Prefer encryption"), TR_ENCRYPTION_PREFERRED);
    ui_.encryptionModeCombo->addItem(tr("Require encryption"), TR_ENCRYPTION_REQUIRED);
    initCombo<tr_encryption_mode>(ui_.encryptionModeCombo, TR_KEY_encryption);

    initWidget(ui_.blocklistCheck, TR_KEY_blocklist_enabled);
    initWidget(ui_.blocklistEdit, TR_KEY_blocklist_url);
    initWidget(ui_.autoUpdateBlocklistCheck, TR_KEY_blocklist_updates_enabled);

    bindEnabled(
        { ui_.blocklistEdit,
          ui_.blocklistStatusLabel,
          ui_.blocklistDateLabel,
          ui_.updateBlocklistButton,
          ui_.autoUpdateBlocklistCheck },
        { TR_KEY_blocklist_enabled });

    auto* cr = new ColumnResizer{ this };
    cr->addLayout(ui_.encryptionSectionLayout);
    cr->addLayout(ui_.blocklistSectionLayout);
    cr->update();

    connect(ui_.updateBlocklistButton, &QAbstractButton::clicked, this, &PrefsDialog::onUpdateBlocklistClicked);
    blocklist_updated_connection_ = session_.blocklist_updated.connect_scoped(&PrefsDialog::onBlocklistUpdated, this);
    blocklist_update_failed_connection_ = session_.blocklist_update_failed.connect_scoped(
        &PrefsDialog::onBlocklistUpdateFailed,
        this);

    updateBlocklistLabel();
}

// ---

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
    // a refresh sets the value with the spin's signals blocked
    updaters_.emplace(TR_KEY_idle_seeding_limit, update_idle_limit_format);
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
    initWidget(ui_.downloadDirFreeSpaceLabel, TR_KEY_download_dir);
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
    // a refresh sets the value with the spin's signals blocked
    updaters_.emplace(TR_KEY_queue_stalled_minutes, update_queue_stalled_format);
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

    ui_.preventSleepCheck->setVisible(session_.can_inhibit_sleep());
}

// ---

PrefsDialog::PrefsDialog(Session& session, Prefs& prefs, QWidget* const parent)
    : BaseDialog{ parent }
    , session_{ session }
    , prefs_{ prefs }
{
    ui_.setupUi(this);
    setWindowTitle(Utils::withAppName(windowTitle()));

    form_value_connection_ = form_.value_changed.connect_scoped(&PrefsDialog::refreshPref, this);
    form_enabled_connection_ = form_.enabled_changed.connect_scoped(&PrefsDialog::refreshEnabled, this);

    initSpeedTab();
    initDownloadingTab();
    initSeedingTab();
    initPrivacyTab();
    initNetworkTab();
    initDesktopTab();
    initRemoteTab();

    updateLocality();

    type_changed_connection_ = session_.type_changed.connect_scoped([this] {
        updateLocality();
        updateRemoteTab();
    });
    // a remote session's url, which `can_open_web_client()` needs, arrives with its start
    source_changed_connection_ = session_.source_changed.connect_scoped(&PrefsDialog::updateRemoteTab, this);
    session_connection_ = session_.session_updated.connect_scoped(&PrefsDialog::updateBlocklistLabel, this);
    // stop() clears the blocklist info, which the next session reports anew, and the url
    // `can_open_web_client()` needs. A daemon older than 3.00 never names its type, so its
    // stop fires no `type_changed`.
    stopped_connection_ = session_.stopped.connect_scoped([this] {
        updateBlocklistLabel();
        updateRemoteTab();
    });

    adjustSize();
}

PrefsDialog::~PrefsDialog()
{
    // Hide here, not in ~QDialog: hiding takes focus from the dialog,
    // which runs focus-out handlers that save prefs through this class's members.
    hide();
}

// ---

void PrefsDialog::updateBlocklistLabel()
{
    // Each label stays hidden until the session reports its value.
    // PrefsDialog.ui italicizes both labels and sets them to plain text,
    // so their msgids carry no markup and other clients can share them.
    auto const rule_count = session_.blocklist_size();
    ui_.blocklistStatusLabel->setVisible(rule_count.has_value());
    if (rule_count) {
        ui_.blocklistStatusLabel->setText(
            TR_FORMAT_N("Blocklist contains {count:L} rule(s)", static_cast<int>(*rule_count), fmt::arg("count", *rule_count)));
    }

    auto const updated_at = session_.blocklist_date();
    ui_.blocklistDateLabel->setVisible(updated_at.has_value());
    if (updated_at) {
        auto const secs = updated_at->time_since_epoch().count();
        auto const date_text = secs == 0 ? tr("Blocklist has never been updated") :
                                           TR_FORMAT(
                                               "Blocklist last updated {date}",
                                               fmt::arg("date", QDateTime::fromSecsSinceEpoch(secs).toString(Qt::TextDate)));
        ui_.blocklistDateLabel->setText(date_text);
    }
}

void PrefsDialog::refreshPref(tr_quark const key)
{
    for (auto [iter, end] = updaters_.equal_range(key); iter != end; ++iter) {
        iter->second();
    }
}

void PrefsDialog::refreshEnabled(tr_quark const key)
{
    for (auto [iter, end] = enablers_.equal_range(key); iter != end; ++iter) {
        iter->second();
    }
}
