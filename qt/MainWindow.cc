// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "MainWindow.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <ctime>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <QtCore/QMimeData>
#include <QtCore/QProcess> // openSelect() on Windows and macOS

#include <QActionGroup> // unqualified: QtWidgets on Qt5, QtGui on Qt6
#include <QtGui/QClipboard>
#include <QtGui/QCloseEvent>
#include <QtGui/QDesktopServices>
#include <QtGui/QIcon>
#include <QtGui/QPainter>

#include <QtWidgets/QCheckBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QProxyStyle>

#include "libtransmission/macros.h"
#include "libtransmission/magnet-metainfo.h"

#include "libtransmission-app/app.h"
#include "libtransmission-app/closing-status.h"
#include "libtransmission-app/limit-menu.h"
#include "libtransmission-app/open-path.h"
#include "libtransmission-app/remove-prompt.h"
#include "libtransmission-app/torrent-actions.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/window-presence.h"
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "AboutDialog.h"
#include "Application.h"
#include "DetailsDialog.h"
#include "FilterBar.h"
#include "Formatter.h"
#include "MakeDialog.h"
#include "NativeIcon.h"
#include "PrefsDialog.h"
#include "RelocateDialog.h"
#include "SessionDialog.h"
#include "SessionErrors.h"
#include "Speed.h"
#include "StatsDialog.h"
#include "TorrentDelegate.h"
#include "TorrentDelegateMin.h"
#include "TorrentFilter.h"
#include "TorrentModel.h"
#include "TrFormat.h"
#include "UserMetaType.h"
#include "Utils.h"

namespace
{

char const* const StatsModeKey = "stats-mode";
char const* const SortModeKey = "sort-mode";

[[nodiscard]] tr::app::WindowState window_state_of(QWidget const& window)
{
    if (!window.isVisible()) {
        return tr::app::WindowState::Hidden;
    }

    return window.isMinimized() ? tr::app::WindowState::Minimized : tr::app::WindowState::Shown;
}

// whether the desktop shows `icon`, so that clicking it can bring back a hidden window
[[nodiscard]] bool is_shown(QSystemTrayIcon const& icon)
{
    return icon.isVisible() && QSystemTrayIcon::isSystemTrayAvailable();
}

// each action that runs a TorrentAction, which also decides when it's enabled
[[nodiscard]] auto torrentActionTable(Ui_MainWindow const& ui)
{
    using tr::app::TorrentAction;

    auto const table = std::to_array<std::pair<QAction*, TorrentAction>>({
        { ui.action_Start, TorrentAction::Start },
        { ui.action_StartNow, TorrentAction::StartNow },
        { ui.action_Pause, TorrentAction::Pause },
        { ui.action_Verify, TorrentAction::Verify },
        { ui.action_Announce, TorrentAction::Reannounce },
        { ui.action_QueueMoveTop, TorrentAction::QueueMoveTop },
        { ui.action_QueueMoveUp, TorrentAction::QueueMoveUp },
        { ui.action_QueueMoveDown, TorrentAction::QueueMoveDown },
        { ui.action_QueueMoveBottom, TorrentAction::QueueMoveBottom },
        { ui.action_StartAll, TorrentAction::StartAll },
        { ui.action_PauseAll, TorrentAction::PauseAll },
        { ui.action_Remove, TorrentAction::Remove },
        { ui.action_Delete, TorrentAction::Delete },
        { ui.action_SetLocation, TorrentAction::SetLocation },
        { ui.action_Properties, TorrentAction::Properties },
        { ui.action_DeselectAll, TorrentAction::DeselectAll },
        { ui.action_OpenFolder, TorrentAction::OpenFolder },
        { ui.action_CopyMagnetToClipboard, TorrentAction::CopyMagnetLink },
        { ui.action_SelectAll, TorrentAction::SelectAll },
    });
    static_assert(std::tuple_size_v<decltype(table)> == tr::app::TorrentActionCount);
    return table;
}

} // namespace

/**
 * This is a proxy-style for that forces it to be always disabled.
 * We use this to make our torrent list view behave consistently on
 * both GTK and Qt implementations.
 */
class ListViewProxyStyle : public QProxyStyle
{
public:
    int styleHint(
        StyleHint hint,
        QStyleOption const* option = nullptr,
        QWidget const* widget = nullptr,
        QStyleHintReturn* return_data = nullptr) const override
    {
        if (hint == QStyle::SH_ItemView_ActivateItemOnSingleClick) {
            return 0;
        }

        return QProxyStyle::styleHint(hint, option, widget, return_data);
    }
};

MainWindow::MainWindow(tr::app::Session& session, tr::app::Prefs& prefs, TorrentModel& model, bool minimized)
    : session_{ session }
    , prefs_{ prefs }
    , model_{ model }
    , lvp_style_{ std::make_shared<ListViewProxyStyle>() }
    , filter_model_{ prefs }
    , torrent_delegate_{ new TorrentDelegate{ this } }
    , torrent_delegate_min_{ new TorrentDelegateMin{ this } }
    , network_timer_{ this }
    , refresh_timer_{ this }
{
    setAcceptDrops(true);

    // Let the icons-in-menus logic be done by icons::shouldBeShownInMenu()
    qApp->setAttribute(Qt::ApplicationAttribute::AA_DontShowIconsInMenus, false);

    ui_.setupUi(this);
    refreshTitle();

    ui_.listView->setStyle(lvp_style_.get());
    ui_.listView->setAttribute(Qt::WA_MacShowFocusRect, false);

    // ui signals
    // each view toggle and the pref it sets
    for (
        auto const& [action, key] : std::to_array<std::pair<QAction*, tr_quark>>({
            { ui_.action_Toolbar, TR_KEY_show_toolbar },
            { ui_.action_Filterbar, TR_KEY_show_filterbar },
            { ui_.action_Statusbar, TR_KEY_show_statusbar },
            { ui_.action_CompactView, TR_KEY_compact_view },
            { ui_.action_ReverseSortOrder, TR_KEY_sort_reversed },
        })) {
        connect(action, &QAction::toggled, this, [this, key](bool const checked) { prefs_.set(key, checked); });
    }
    for (auto const& [qaction, action] : torrentActionTable(ui_)) {
        connect(qaction, &QAction::triggered, this, [this, action] { runTorrentAction(action); });
    }
    connect(ui_.action_OpenFile, &QAction::triggered, this, &MainWindow::openTorrent);
    connect(ui_.action_AddURL, &QAction::triggered, this, &MainWindow::openURL);
    connect(ui_.action_New, &QAction::triggered, this, &MainWindow::newTorrent);
    connect(ui_.action_Preferences, &QAction::triggered, this, &MainWindow::openPreferences);
    connect(ui_.action_Statistics, &QAction::triggered, this, &MainWindow::openStats);
    connect(ui_.action_Donate, &QAction::triggered, this, &MainWindow::openDonate);
    connect(ui_.action_About, &QAction::triggered, this, &MainWindow::openAbout);
    connect(ui_.action_Contents, &QAction::triggered, this, &MainWindow::openHelp);
    connect(ui_.action_SessionDialog, &QAction::triggered, this, &MainWindow::openSession);
    // not through the action, which may still be disabled from before the row was selected
    connect(ui_.listView, &QAbstractItemView::activated, this, [this] {
        runTorrentAction(tr::app::TorrentAction::Properties);
    });
    connect(ui_.action_Quit, &QAction::triggered, qApp, &QCoreApplication::quit);

    auto refresh_action_sensitivity_soon = [this] {
        refreshSoon(RefreshActionSensitivity);
    };
    connect(&filter_model_, &TorrentFilter::rowsInserted, this, refresh_action_sensitivity_soon);
    connect(&filter_model_, &TorrentFilter::rowsRemoved, this, refresh_action_sensitivity_soon);
    connect(&model_, &TorrentModel::torrentsChanged, this, refresh_action_sensitivity_soon);

    // torrent view
    filter_model_.setSourceModel(&model_);
    auto refresh_soon_adapter = [this] {
        refreshSoon(~RefreshIcon);
    };
    connect(&model_, &TorrentModel::modelReset, this, refresh_soon_adapter);
    connect(&model_, &TorrentModel::rowsRemoved, this, refresh_soon_adapter);
    connect(&model_, &TorrentModel::rowsInserted, this, refresh_soon_adapter);
    connect(&model_, &TorrentModel::torrentsChanged, this, refresh_soon_adapter);

    ui_.listView->setModel(&filter_model_);
    connect(ui_.listView->selectionModel(), &QItemSelectionModel::selectionChanged, refresh_action_sensitivity_soon);

    auto const sort_modes = std::to_array<std::pair<QAction*, SortMode>>({
        { ui_.action_SortByActivity, SortMode::SortByActivity },
        { ui_.action_SortByAge, SortMode::SortByAge },
        { ui_.action_SortByETA, SortMode::SortByEta },
        { ui_.action_SortByName, SortMode::SortByName },
        { ui_.action_SortByProgress, SortMode::SortByProgress },
        { ui_.action_SortByQueue, SortMode::SortByQueue },
        { ui_.action_SortByRatio, SortMode::SortByRatio },
        { ui_.action_SortBySize, SortMode::SortBySize },
        { ui_.action_SortByState, SortMode::SortByState },
    });

    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    auto* action_group = new QActionGroup{ this };

    for (auto const& [action, mode] : sort_modes) {
        action->setProperty(SortModeKey, QVariant::fromValue(mode));
        action_group->addAction(action);
    }

    connect(action_group, &QActionGroup::triggered, this, &MainWindow::onSortModeChanged);

    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    alt_speed_action_ = new QAction{ tr("Alternative Speed &Limits"), this };
    alt_speed_action_->setIcon(ui_.altSpeedButton->icon());
    alt_speed_action_->setCheckable(true);
    connect(alt_speed_action_, &QAction::triggered, this, &MainWindow::toggleSpeedMode);

    auto* menu = new QMenu{ this };
    menu->addAction(ui_.action_OpenFile);
    menu->addAction(ui_.action_AddURL);
    menu->addSeparator();
    menu->addAction(ui_.action_ShowMainWindow);
    menu->addAction(ui_.action_About);
    menu->addSeparator();
    menu->addAction(ui_.action_StartAll);
    menu->addAction(ui_.action_PauseAll);
    menu->addAction(alt_speed_action_);
    menu->addSeparator();
    menu->addAction(ui_.action_Quit);
    tray_icon_.setContextMenu(menu);
    tray_icon_.setIcon(QIcon::fromTheme(QStringLiteral(TR_PROJ_APPNAME "-tray-icon"), QApplication::windowIcon()));

    prefs_connection_ = prefs_.observe_changes([this](tr_quark const key) { refreshPref(key); });
    connect(ui_.action_ShowMainWindow, &QAction::triggered, this, &MainWindow::toggleWindow);
    connect(&tray_icon_, &QSystemTrayIcon::activated, this, &MainWindow::trayActivated);
    // closeEvent() decides whether closing the window quits
    QApplication::setQuitOnLastWindowClosed(false);

    initStatusBar();
    auto* filter_bar = new FilterBar{ prefs_, session_.torrents() };
    ui_.verticalLayout->insertWidget(0, filter_bar);
    filter_bar_ = filter_bar;

    auto refresh_header_soon = [this] {
        refreshSoon(RefreshTorrentViewHeader);
    };
    connect(&model_, &TorrentModel::rowsInserted, this, refresh_header_soon);
    connect(&model_, &TorrentModel::rowsRemoved, this, refresh_header_soon);
    connect(&filter_model_, &TorrentFilter::rowsInserted, this, refresh_header_soon);
    connect(&filter_model_, &TorrentFilter::rowsRemoved, this, refresh_header_soon);
    // TorrentFilter refilters with invalidate(), which reports a layout change rather than inserted or removed rows.
    connect(&filter_model_, &TorrentFilter::layoutChanged, this, refresh_header_soon);
    connect(&filter_model_, &TorrentFilter::modelReset, this, refresh_header_soon);
    connect(ui_.listView, &TorrentView::headerDoubleClicked, filter_bar, &FilterBar::clear);

    static auto constexpr InitKeys = std::to_array<tr_quark>({
        TR_KEY_alt_speed_enabled, //
        TR_KEY_compact_view, //
        TR_KEY_main_window_is_maximized, //
        TR_KEY_main_window_x, //
        TR_KEY_read_clipboard, //
        TR_KEY_show_filterbar, //
        TR_KEY_show_notification_area_icon, //
        TR_KEY_show_statusbar, //
        TR_KEY_show_toolbar, //
        TR_KEY_sort_mode, //
        TR_KEY_sort_reversed, //
        TR_KEY_statusbar_stats, //
    });
    for (auto const key : InitKeys) {
        refreshPref(key);
    }

    // after TR_KEY_show_notification_area_icon has shown the tray icon or not
    auto const asked = minimized ? tr::app::WindowState::Hidden : tr::app::WindowState::Shown;
    if (tr::app::next_presence(asked, tr::app::WindowEvent::Launch, is_shown(tray_icon_)) == tr::app::WindowPresence::Present) {
        presentWindow();
    }

    auto refresh_status_soon = [this] {
        refreshSoon(RefreshStatusBar);
    };
    source_changed_connection_ = session_.source_changed.connect_scoped(&MainWindow::onSessionSourceChanged, this);
    stopped_connection_ = session_.stopped.connect_scoped([this] {
        refreshDaemonIndicators();
        refreshSoon(RefreshTrayIcon);
    });
    stats_connection_ = session_.stats_updated.connect_scoped(refresh_status_soon);
    // whether a torrent's folder can be opened depends on the session's type
    type_changed_connection_ = session_.type_changed.connect_scoped([this] { refreshSoon(RefreshActionSensitivity); });
    credentials_rejected_connection_ = session_.credentials_rejected.connect_scoped(&MainWindow::openSession, this);
    network_response_connection_ = session_.network_response().connect_scoped(&MainWindow::onNetworkResponse, this);

    connect(&network_timer_, &QTimer::timeout, this, &MainWindow::updateNetworkLabel);
    connect(&refresh_timer_, &QTimer::timeout, this, &MainWindow::onRefreshTimer);

    refreshSoon(~0);
}

void MainWindow::onSessionSourceChanged()
{
    refreshDaemonIndicators();
}

// The title and the network label name the daemon, while there is one.
void MainWindow::refreshDaemonIndicators()
{
    refreshSoon(RefreshTitle);

    if (session_.daemon_endpoint()) {
        updateNetworkLabel();
        ui_.networkLabel->show();
        network_timer_.start(1000);
    } else {
        ui_.networkLabel->hide();
        network_timer_.stop();
    }
}

/****
*****
****/

void MainWindow::initStatusBar()
{
    ui_.optionsButton->setMenu(createOptionsMenu());

    auto const metrics = ui_.downloadSpeedLabel->fontMetrics();
    auto minimum_speed_width = 0;
    for (auto const& sample : tr::app::speed_label_width_samples()) {
        minimum_speed_width = std::max(minimum_speed_width, metrics.size(0, QString::fromStdString(sample)).width());
    }
    ui_.downloadSpeedLabel->setMinimumWidth(minimum_speed_width);
    ui_.uploadSpeedLabel->setMinimumWidth(minimum_speed_width);

    ui_.statsModeButton->setMenu(createStatsModeMenu());

    connect(ui_.altSpeedButton, &QAbstractButton::clicked, this, &MainWindow::toggleSpeedMode);
}

QMenu* MainWindow::createOptionsMenu()
{
    auto* const menu = new QMenu{ this };

    // Fills a limit's submenu. When it opens, it checks its off or on item,
    // and `word_on_text` words the on item's text from the limit's text.
    auto const init_limit_sub_menu =
        [this](QMenu* const sub_menu, QString const& off_text, tr::app::LimitMenu const limit_menu, auto const word_on_text) {
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
            auto* const action_group = new QActionGroup{ this };
            auto* const off_action = sub_menu->addAction(off_text);
            auto* const on_action = sub_menu->addAction(QString{});
            for (auto* const action : std::array{ off_action, on_action }) {
                action->setCheckable(true);
                action_group->addAction(action);
            }
            connect(action_group, &QActionGroup::triggered, this, [this, limit_menu, on_action](QAction const* const action) {
                limit_menu.set_limited(prefs_, action == on_action);
            });

            sub_menu->addSeparator();

            for (size_t index = 0; auto const& text : limit_menu.stock_texts()) {
                auto* const action = sub_menu->addAction(QString::fromStdString(text));
                connect(action, &QAction::triggered, this, [this, limit_menu, stock_index = index++] {
                    limit_menu.choose_stock(prefs_, stock_index);
                });
            }

            connect(sub_menu, &QMenu::aboutToShow, this, [this, limit_menu, word_on_text, off_action, on_action] {
                on_action->setText(word_on_text(limit_menu.limit_text(prefs_)));
                (limit_menu.is_limited(prefs_) ? on_action : off_action)->setChecked(true);
            });
        };

    auto const limited_at = [](std::string const& speed) {
        return TR_FORMAT("Limited at {speed}", fmt::arg("speed", speed));
    };
    init_limit_sub_menu(
        menu->addMenu(tr("Limit Download Speed")),
        tr("Unlimited"),
        tr::app::DownloadSpeedLimitMenu,
        limited_at);
    init_limit_sub_menu(menu->addMenu(tr("Limit Upload Speed")), tr("Unlimited"), tr::app::UploadSpeedLimitMenu, limited_at);

    menu->addSeparator();

    init_limit_sub_menu(
        menu->addMenu(tr("Stop Seeding at Ratio")),
        tr("Seed Forever"),
        tr::app::SeedRatioLimitMenu,
        [](std::string const& ratio) { return TR_FORMAT("Stop at Ratio ({ratio})", fmt::arg("ratio", ratio)); });

    return menu;
}

QMenu* MainWindow::createStatsModeMenu()
{
    auto const stats_modes = std::array<std::pair<QAction*, StatsMode>, StatsModeCount>{ {
        { ui_.action_TotalRatio, StatsMode::TotalRatio },
        { ui_.action_TotalTransfer, StatsMode::TotalTransfer },
        { ui_.action_SessionRatio, StatsMode::SessionRatio },
        { ui_.action_SessionTransfer, StatsMode::SessionTransfer },
    } };

    auto* action_group = new QActionGroup{ this };
    auto* menu = new QMenu{ this };

    for (auto const& [action, mode] : stats_modes) {
        action->setProperty(StatsModeKey, QVariant::fromValue(mode));
        action_group->addAction(action);
        menu->addAction(action);
    }

    connect(action_group, &QActionGroup::triggered, this, &MainWindow::onStatsModeChanged);

    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
    return menu;
}

/****
*****
****/

void MainWindow::onSortModeChanged(QAction const* action)
{
    prefs_.set(TR_KEY_sort_mode, action->property(SortModeKey).value<SortMode>());
}

/****
*****
****/

void MainWindow::showEvent(QShowEvent* event)
{
    Q_UNUSED(event)

    ui_.action_ShowMainWindow->setChecked(true);
}

/****
*****
****/

void MainWindow::hideEvent(QHideEvent* event)
{
    Q_UNUSED(event)

    if (!isVisible()) {
        ui_.action_ShowMainWindow->setChecked(false);
    }
}

/****
*****
****/

void MainWindow::openSession()
{
    Utils::openDialog(session_dialog_, session_, prefs_, this);
}

void MainWindow::openPreferences()
{
    Utils::openDialog(prefs_dialog_, session_, prefs_, this);
}

namespace
{
#if defined(Q_OS_WIN)
void openSelect(QString const& path)
{
    auto const explorer = QStringLiteral("explorer");
    QString param;

    if (!QFileInfo{ path }.isDir()) {
        param = QStringLiteral("/select,");
    }

    param += QDir::toNativeSeparators(path);
    QProcess::startDetached(explorer, QStringList{ param });
}
#elif defined(Q_OS_MAC)
void openSelect(QString const& path)
{
    QStringList script_args;
    script_args << QStringLiteral("-e") << QStringLiteral("tell application \"Finder\" to reveal POSIX file \"%1\"").arg(path);
    QProcess::execute(QStringLiteral("/usr/bin/osascript"), script_args);

    script_args.clear();
    script_args << QStringLiteral("-e") << QStringLiteral("tell application \"Finder\" to activate");
    QProcess::execute(QStringLiteral("/usr/bin/osascript"), script_args);
}
#else
void openSelect(QString const& path)
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}
#endif
} // namespace

void MainWindow::openStats()
{
    Utils::openDialog(stats_dialog_, session_, this);
}

void MainWindow::openDonate() const
{
    QDesktopServices::openUrl(QUrl{ QStringLiteral(TR_PROJ_URL_DONATE) });
}

void MainWindow::openAbout()
{
    Utils::openDialog(about_dialog_, session_, this);
}

void MainWindow::openHelp() const
{
    QDesktopServices::openUrl(QUrl{ QString::fromStdString(tr::app::help_url()) });
}

/****
*****
****/

void MainWindow::setShuttingDown(QString const& message)
{
    disconnect(&refresh_timer_, &QTimer::timeout, this, &MainWindow::onRefreshTimer);
    refresh_timer_.stop();
    ui_.menubar->setEnabled(false);

    for (auto* const action : findChildren<QAction*>()) {
        action->setEnabled(false);
    }

    tray_icon_.setToolTip(message);
    tray_icon_.contextMenu()->setEnabled(false);
    disconnect(&tray_icon_, &QSystemTrayIcon::activated, this, &MainWindow::trayActivated);
}

void MainWindow::setClosingStatus(tr::app::ClosingStatus const& status)
{
    using Detail = tr::app::ClosingStatus::Detail;
    using Headline = tr::app::ClosingStatus::Headline;

    auto text = tr("Shutting down…");
    switch (status.headline) {
    case Headline::FinishingDiskWrites:
        text = tr("Finishing disk writes…");
        break;

    case Headline::MovingFiles:
        text = tr("Moving files…");
        break;

    case Headline::DeletingFiles:
        text = tr("Deleting files…");
        break;

    case Headline::ClosingConnections:
        text = tr("Closing connections…");
        break;

    case Headline::ShuttingDown:
        break;
    }

    auto detail = QString{};
    switch (status.detail) {
    case Detail::Writing:
        detail = TR_FORMAT(
            "Writing '{name}' — {size} remaining",
            fmt::arg("name", status.torrent_name),
            fmt::arg("size", Formatter::storageToString(status.bytes_left)));
        break;

    case Detail::WritingWithOthers:
        detail = TR_FORMAT_N(
            "Writing '{name}' and {count:L} more — {size} remaining",
            status.other_writes,
            fmt::arg("name", status.torrent_name),
            fmt::arg("count", status.other_writes),
            fmt::arg("size", Formatter::storageToString(status.bytes_left)));
        break;

    case Detail::Moving:
        detail = TR_FORMAT(
            "'{name}' to '{path}' — {done} of {total}",
            fmt::arg("name", status.torrent_name),
            fmt::arg("path", status.destination),
            fmt::arg("done", Formatter::storageToString(status.done)),
            fmt::arg("total", Formatter::storageToString(status.total)));
        break;

    case Detail::MovingFileOfFiles:
        detail = TR_FORMAT(
            "'{name}' to '{path}' — file {file:L} of {files:L}, {done} of {total}",
            fmt::arg("name", status.torrent_name),
            fmt::arg("path", status.destination),
            fmt::arg("file", status.file_number),
            fmt::arg("files", status.file_count),
            fmt::arg("done", Formatter::storageToString(status.done)),
            fmt::arg("total", Formatter::storageToString(status.total)));
        break;

    case Detail::Removing:
        detail = TR_FORMAT_N(
            "'{name}' — {done:L} of {total:L} file(s)",
            status.total,
            fmt::arg("name", status.torrent_name),
            fmt::arg("done", status.done),
            fmt::arg("total", status.total));
        break;

    case Detail::TrackersReplied:
        detail = TR_FORMAT(
            "Sending upload/download totals to trackers… {replied:L} of {total:L} replied, {time_span} left",
            fmt::arg("replied", status.done),
            fmt::arg("total", status.total),
            fmt::arg("time_span", Formatter::timeToString(status.seconds_left)));
        break;

    case Detail::None:
        break;
    }

    auto const n_waiting = status.waiting_count;
    if (n_waiting != 0U && detail.isEmpty()) {
        detail = TR_FORMAT_N("{count:L} more torrent(s) waiting", n_waiting, fmt::arg("count", n_waiting));
    } else if (n_waiting != 0U) {
        detail = TR_FORMAT_N(
            "{status}, and {count:L} more torrent(s) waiting",
            n_waiting,
            fmt::arg("status", detail),
            fmt::arg("count", n_waiting));
    }

    if (!detail.isEmpty()) {
        text += QLatin1Char('\n');
        text += detail;
    }

    tray_icon_.setToolTip(text);
}

void MainWindow::refreshSoon(int fields)
{
    refresh_fields_ |= fields;

    if (!refresh_timer_.isActive()) {
        refresh_timer_.setSingleShot(true);
        refresh_timer_.start(200);
    }
}

void MainWindow::onRefreshTimer()
{
    int fields = 0;
    std::swap(fields, refresh_fields_);

    if (fields & RefreshTitle) {
        refreshTitle();
    }

    if (fields & RefreshIcon) {
        refreshIcons();
    }

    if (fields & (RefreshTrayIcon | RefreshStatusBar)) {
        auto const stats = tr::app::transfer_stats(model_.list());

        if (fields & RefreshTrayIcon) {
            refreshTrayIcon(stats);
        }

        if (fields & RefreshStatusBar) {
            refreshStatusBar(stats);
        }
    }

    if (fields & RefreshTorrentViewHeader) {
        refreshTorrentViewHeader();
    }

    if (fields & RefreshActionSensitivity) {
        refreshActionSensitivity();
    }
}

void MainWindow::refreshTitle()
{
    QString title(QStringLiteral(TR_PROJ_APPNAME_TITLECASE));

    if (auto const endpoint = session_.daemon_endpoint()) {
        //: Second (optional) part of main window title "Appname - host:port" (added when connected to remote session)
        //: notice that leading space (before the dash) is included here
        title += TR_FORMAT(" - {host}:{port}", fmt::arg("host", endpoint->host), fmt::arg("port", endpoint->port));
    }

    setWindowTitle(title);
}

void MainWindow::refreshTrayIcon(tr::app::TransferStats const& stats)
{
    using tr::app::TrayTip;

    auto tip = QString{};

    switch (tr::app::tray_tip(stats, session_.has_network_error())) {
    case TrayTip::NetworkError:
        tip = tr("Network Error");
        break;
    case TrayTip::Speeds:
        tip = QString::fromStdString(tr::app::speeds_text(stats.speed_down, stats.speed_up));
        break;
    case TrayTip::SpeedUp:
        tip = QString::fromStdString(tr::app::speed_up_text(stats.speed_up));
        break;
    case TrayTip::Idle:
        tip = tr("Idle");
        break;
    }

    tray_icon_.setToolTip(tip);
}

void MainWindow::refreshStatusBar(tr::app::TransferStats const& stats)
{
    ui_.uploadSpeedLabel->setText(QString::fromStdString(tr::app::speed_up_text(stats.speed_up)));
    ui_.uploadSpeedLabel->setVisible(stats.shows_speed_up);
    ui_.downloadSpeedLabel->setText(QString::fromStdString(tr::app::speed_down_text(stats.speed_down)));
    ui_.downloadSpeedLabel->setVisible(stats.shows_speed_down);

    auto const st = tr::app::statusbar_stats(
        prefs_.get<StatsMode>(TR_KEY_statusbar_stats),
        session_.stats(),
        session_.cumulative_stats());
    switch (st.phrase) {
    case tr::app::StatusbarStats::Phrase::Ratio:
        ui_.statsLabel->setText(TR_FORMAT("Ratio: {ratio}", fmt::arg("ratio", st.ratio.to_string())));
        break;

    case tr::app::StatusbarStats::Phrase::Transfer:
        ui_.statsLabel->setText(TR_FORMAT(
            "Down: {downloaded_size}, Up: {uploaded_size}",
            fmt::arg("downloaded_size", Formatter::storageToString(st.downloaded.base_quantity())),
            fmt::arg("uploaded_size", Formatter::storageToString(st.uploaded.base_quantity()))));
        break;
    }
}

void MainWindow::refreshTorrentViewHeader()
{
    int const total_count = model_.rowCount();
    int const visible_count = filter_model_.rowCount();

    if (visible_count == total_count) {
        ui_.listView->setHeaderText(QString{});
    } else {
        ui_.listView->setHeaderText(TR_FORMAT_N(
            "Showing {visible_count:L} of {count:L} torrent(s)",
            total_count,
            fmt::arg("visible_count", visible_count),
            fmt::arg("count", total_count)));
    }
}

void MainWindow::refreshActionSensitivity()
{
    auto ids = getSelectedTorrents();
    auto const actions = tr::app::torrent_actions(session_, ids, time(nullptr));
    for (auto const& [qaction, action] : torrentActionTable(ui_)) {
        qaction->setEnabled(actions.contains(action));
    }

    if (!details_dialog_.isNull()) {
        details_dialog_->setIds(std::move(ids));
    }
}

void MainWindow::refreshIcons()
{
    auto set_icon = [](QAction* const action, icons::Type const type) {
        action->setIcon(icons::icon(type));
        action->setIconVisibleInMenu(icons::shouldBeShownInMenu(type));
    };
    set_icon(ui_.action_About, icons::Type::About);
    set_icon(ui_.action_AddURL, icons::Type::AddTorrentFromURL);
    set_icon(ui_.action_Contents, icons::Type::Help);
    set_icon(ui_.action_CopyMagnetToClipboard, icons::Type::CopyMagnetLinkToClipboard);
    set_icon(ui_.action_Delete, icons::Type::RemoveTorrentAndDeleteData);
    set_icon(ui_.action_DeselectAll, icons::Type::DeselectAll);
    set_icon(ui_.action_Donate, icons::Type::Donate);
    set_icon(ui_.action_New, icons::Type::CreateNewTorrent);
    set_icon(ui_.action_OpenFile, icons::Type::AddTorrentFromFile);
    set_icon(ui_.action_OpenFolder, icons::Type::OpenTorrentLocalFolder);
    set_icon(ui_.action_Pause, icons::Type::PauseTorrent);
    set_icon(ui_.action_Preferences, icons::Type::Settings);
    set_icon(ui_.action_Properties, icons::Type::OpenTorrentDetails);
    set_icon(ui_.action_QueueMoveBottom, icons::Type::QueueMoveBottom);
    set_icon(ui_.action_QueueMoveDown, icons::Type::QueueMoveDown);
    set_icon(ui_.action_QueueMoveTop, icons::Type::QueueMoveTop);
    set_icon(ui_.action_QueueMoveUp, icons::Type::QueueMoveUp);
    set_icon(ui_.action_Quit, icons::Type::QuitApp);
    set_icon(ui_.action_Remove, icons::Type::RemoveTorrent);
    set_icon(ui_.action_SelectAll, icons::Type::SelectAll);
    set_icon(ui_.action_SetLocation, icons::Type::SetTorrentLocation);
    set_icon(ui_.action_Start, icons::Type::StartTorrent);
    set_icon(ui_.action_StartNow, icons::Type::StartTorrentNow);
    set_icon(ui_.action_Statistics, icons::Type::Statistics);
    set_icon(ui_.action_Verify, icons::Type::VerifyTorrent);

    // network icons

    auto network_pixmap = [](icons::Type type) {
        auto constexpr Size = QSize{ 16, 16 };
        return icons::icon(type).pixmap(Size);
    };
    pixmap_network_idle_ = network_pixmap(icons::Type::NetworkIdle);
    pixmap_network_receive_ = network_pixmap(icons::Type::NetworkReceive);
    pixmap_network_transmit_ = network_pixmap(icons::Type::NetworkTransmit);
    pixmap_network_transmit_receive_ = network_pixmap(icons::Type::NetworkTransmitReceive);
    pixmap_network_error_ = network_pixmap(icons::Type::NetworkError);
}

/**
***
**/

tr::app::TorrentList::Ids MainWindow::getSelectedTorrents() const
{
    auto ids = tr::app::TorrentList::Ids{};

    for (QModelIndex const& index : ui_.listView->selectionModel()->selectedRows()) {
        auto const* const tor = index.data(TorrentModel::TorrentRole).value<tr::app::Torrent const*>();

        if (tor != nullptr) {
            ids.push_back(tor->id());
        }
    }

    std::ranges::sort(ids);
    return ids;
}

void MainWindow::runTorrentAction(tr::app::TorrentAction const action)
{
    using tr::app::TorrentAction;

    auto const run_in_client = [this, action](tr::app::TorrentList::Ids ids) {
        switch (action) {
        case TorrentAction::Remove:
        case TorrentAction::Delete:
            removeTorrents(std::move(ids), action == TorrentAction::Delete);
            break;

        case TorrentAction::SetLocation:
            (new RelocateDialog{ session_, std::move(ids), this })->show();
            break;

        case TorrentAction::Properties:
            Utils::openDialog(details_dialog_, session_, prefs_, this);
            details_dialog_->setIds(std::move(ids));
            break;

        case TorrentAction::DeselectAll:
            ui_.listView->clearSelection();
            break;

        case TorrentAction::OpenFolder:
            if (auto const* const tor = session_.torrents().find(ids.front()); tor != nullptr) {
                if (auto const path = tr::app::open_folder_path(session_, *tor); path) {
                    openSelect(Utils::qstringFromUtf8(*path));
                }
            }
            break;

        case TorrentAction::CopyMagnetLink:
            session_.fetch_magnet_link(ids.front(), [](std::string_view const link) {
                QApplication::clipboard()->setText(Utils::qstringFromUtf8(link));
            });
            break;

        case TorrentAction::SelectAll:
            ui_.listView->selectAll();
            break;

        default: // a session verb, which tr::app runs
            break;
        }
    };

    tr::app::run_torrent_action(session_, action, getSelectedTorrents(), time(nullptr), run_in_client);
}

/**
***
**/

void MainWindow::onStatsModeChanged(QAction const* action)
{
    prefs_.set(TR_KEY_statusbar_stats, action->property(StatsModeKey).value<StatsMode>());
}

/**
***
**/

void MainWindow::toggleSpeedMode()
{
    auto const key = TR_KEY_alt_speed_enabled;
    auto const checked = !prefs_.get<bool>(key);
    prefs_.set(key, checked);
    alt_speed_action_->setChecked(checked);
}

/**
***
**/

void MainWindow::presentWindow(QString const& activation_token)
{
    if (!activation_token.isEmpty()) {
        // Where the Wayland backend looks for the token when activateWindow() runs.
        // It consumes and clears the variable. Other platforms leave it, and a token
        // is single-use, so nothing later can spend it twice.
        qputenv("XDG_ACTIVATION_TOKEN", activation_token.toUtf8());
    }

    if (!isVisible()) {
        show();
    }

    if (isMinimized()) {
        showNormal();
    }

    raise();
#if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
    this->activateWindow();
#else
    QApplication::setActiveWindow(this);
#endif
}

void MainWindow::toggleWindow()
{
    auto const presence = tr::app::next_presence(
        window_state_of(*this),
        tr::app::WindowEvent::TrayActivated,
        is_shown(tray_icon_));
    if (presence == tr::app::WindowPresence::HideToTray) {
        hide();
    } else {
        presentWindow();
    }

    // A click on the tray menu's item flips its check, whatever the window did.
    ui_.action_ShowMainWindow->setChecked(isVisible());
}

void MainWindow::trayActivated(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) {
        toggleWindow();
    }
}

void MainWindow::refreshPref(tr_quark const key)
{
    auto b = bool{};
    auto str = QString{};

    switch (key) {
    case TR_KEY_statusbar_stats:
        {
            auto const needle = QVariant::fromValue(prefs_.get<StatsMode>(key));

            for (auto* action : ui_.action_TotalRatio->actionGroup()->actions()) {
                action->setChecked(needle == action->property(StatsModeKey));
            }

            refreshSoon(RefreshStatusBar);
        }
        break;

    case TR_KEY_sort_reversed:
        ui_.action_ReverseSortOrder->setChecked(prefs_.get<bool>(key));
        break;

    case TR_KEY_sort_mode:
        {
            auto const sort_mode = prefs_.get<SortMode>(key);
            for (auto* action : ui_.action_SortByActivity->actionGroup()->actions()) {
                action->setChecked(sort_mode == action->property(SortModeKey).value<SortMode>());
            }
        }

        break;

    case TR_KEY_show_filterbar:
        b = prefs_.get<bool>(key);
        filter_bar_->setVisible(b);
        ui_.action_Filterbar->setChecked(b);
        break;

    case TR_KEY_show_statusbar:
        b = prefs_.get<bool>(key);
        ui_.statusBar->setVisible(b);
        ui_.action_Statusbar->setChecked(b);
        break;

    case TR_KEY_show_toolbar:
        b = prefs_.get<bool>(key);
        ui_.toolBar->setVisible(b);
        ui_.action_Toolbar->setChecked(b);
        break;

    case TR_KEY_show_notification_area_icon:
        b = prefs_.get<bool>(key);
        tray_icon_.setVisible(b);
        refreshSoon(RefreshTrayIcon);
        break;

    case TR_KEY_compact_view:
        b = prefs_.get<bool>(key);
        ui_.action_CompactView->setChecked(b);
        ui_.listView->setItemDelegate(b ? torrent_delegate_min_ : torrent_delegate_);
        break;

    case TR_KEY_main_window_x:
    case TR_KEY_main_window_y:
    case TR_KEY_main_window_width:
    case TR_KEY_main_window_height:
        setGeometry(
            prefs_.get<int>(TR_KEY_main_window_x),
            prefs_.get<int>(TR_KEY_main_window_y),
            prefs_.get<int>(TR_KEY_main_window_width),
            prefs_.get<int>(TR_KEY_main_window_height));
        break;

    case TR_KEY_main_window_is_maximized:
        if (prefs_.get<bool>(key)) {
            // Set the state rather than calling showMaximized() so a window
            // that is hidden (e.g. started minimized to tray) stays hidden
            // until it is explicitly shown.
            setWindowState(windowState() | Qt::WindowMaximized);
        }
        break;

    case TR_KEY_alt_speed_enabled:
    case TR_KEY_alt_speed_up:
    case TR_KEY_alt_speed_down:
        {
            b = prefs_.get<bool>(TR_KEY_alt_speed_enabled);
            alt_speed_action_->setChecked(b);
            ui_.altSpeedButton->setChecked(b);
            auto const down = prefs_.get<Speed>(TR_KEY_alt_speed_down).toQstring();
            auto const up = prefs_.get<Speed>(TR_KEY_alt_speed_up).toQstring();
            ui_.altSpeedButton->setToolTip(
                b ? TR_FORMAT(
                        "Click to disable Alternative Speed Limits\n ({download_speed} down, {upload_speed} up)",
                        fmt::arg("download_speed", down),
                        fmt::arg("upload_speed", up)) :
                    TR_FORMAT(
                        "Click to enable Alternative Speed Limits\n ({download_speed} down, {upload_speed} up)",
                        fmt::arg("download_speed", down),
                        fmt::arg("upload_speed", up)));
            break;
        }

    case TR_KEY_read_clipboard:
        auto_add_clipboard_links_ = prefs_.get<bool>(TR_KEY_read_clipboard);
        break;

    default:
        break;
    }
}

/***
****
***/

void MainWindow::newTorrent()
{
    auto* dialog = new MakeDialog{ session_, prefs_, this };
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
}

void MainWindow::openTorrent()
{
    auto* const d = new QFileDialog{ this,
                                     tr("Open a Torrent"),
                                     QString::fromStdString(tr::app::open_dialog_dir(prefs_)),
                                     tr("Torrent Files (*.torrent);;All Files (*.*)") };
    d->setFileMode(QFileDialog::ExistingFiles);
    d->setAttribute(Qt::WA_DeleteOnClose);

    if (auto* const l = qobject_cast<QGridLayout*>(d->layout()); l != nullptr) {
        auto* b = new QCheckBox{ tr("Show options dialog") };
        b->setChecked(prefs_.get<bool>(TR_KEY_show_options_window));
        b->setObjectName(show_options_checkbox_name_);
        l->addWidget(b, l->rowCount(), 0, 1, -1, Qt::AlignLeft);
    }

    connect(d, &QFileDialog::filesSelected, this, &MainWindow::addTorrents);

    d->open();
}

void MainWindow::openURL()
{
    auto const* const clipboard = QApplication::clipboard();
    session_.request_add(
        tr::app::AddData::from_clipboard(
            clipboard->text(QClipboard::Selection).toStdString(),
            clipboard->text(QClipboard::Clipboard).toStdString()),
        tr::app::Session::AddPrompt::Always);
}

void MainWindow::addTorrentFromClipboard()
{
    if (auto const text = QGuiApplication::clipboard()->text().trimmed();
        text.endsWith(QStringLiteral(".torrent"), Qt::CaseInsensitive) ||
        tr_magnet_metainfo{}.parseMagnet(text.toStdString())) {
        for (auto& add : tr::app::AddData::from_text(text.toStdString())) {
            if (auto const key = QString::fromStdString(add.source); !clipboard_processed_keys_.contains(key)) {
                clipboard_processed_keys_.append(key);
                trApp->addTorrent(std::move(add));
            }
        }
    }
}

void MainWindow::addTorrents(QStringList const& filenames)
{
    bool show_options = prefs_.get<bool>(TR_KEY_show_options_window);

    if (auto const* const file_dialog = qobject_cast<QFileDialog const*>(sender()); file_dialog != nullptr) {
        if (auto const* const b = file_dialog->findChild<QCheckBox const*>(show_options_checkbox_name_); b != nullptr) {
            show_options = b->isChecked();
        }

        if (!filenames.isEmpty()) {
            tr::app::remember_open_dialog_dir(prefs_, filenames.front().toStdString());
        }
    }

    auto const prompt = show_options ? tr::app::Session::AddPrompt::Always : tr::app::Session::AddPrompt::Never;
    for (QString const& filename : filenames) {
        session_.request_add(tr::app::AddData{ filename.toStdString() }, prompt);
    }

    if (!show_options && !filenames.isEmpty()) {
        QApplication::alert(this);
    }
}

void MainWindow::removeTorrents(tr::app::TorrentList::Ids ids, bool const delete_files)
{
    using Note = tr::app::RemovePrompt::Note;
    using Question = tr::app::RemovePrompt::Question;

    auto const prompt = tr::app::remove_prompt(model_.list(), ids, delete_files);
    if (!prompt) {
        return;
    }

    auto const question_text = [count = static_cast<int>(prompt->count)](Question const question) -> QString {
        switch (question) {
        case Question::RemoveOne:
            return tr("Remove torrent?");
        case Question::RemoveMany:
            return TR_FORMAT_N("Remove {count:L} torrent(s)?", count, fmt::arg("count", count));
        case Question::DeleteOne:
            return tr("Delete this torrent's downloaded files?");
        case Question::DeleteMany:
            return TR_FORMAT_N("Delete these {count:L} torrent(s)' downloaded files?", count, fmt::arg("count", count));
        }

        return {};
    };

    auto const note_text = [](Note const note) -> QString {
        switch (note) {
        case Note::AddAgainOne:
            return tr("Once removed, you'll need the torrent file or magnet link to add it again.");
        case Note::AddAgainMany:
            return tr("Once removed, you'll need the torrent files or magnet links to add them again.");
        case Note::IncompleteThis:
            return tr("This torrent has not finished downloading.");
        case Note::IncompleteThese:
            return tr("These torrents have not finished downloading.");
        case Note::IncompleteOneOfThese:
            return tr("One of these torrents has not finished downloading.");
        case Note::IncompleteSomeOfThese:
            return tr("Some of these torrents have not finished downloading.");
        case Note::ConnectedThis:
            return tr("This torrent is connected to peers.");
        case Note::ConnectedThese:
            return tr("These torrents are connected to peers.");
        case Note::ConnectedOneOfThese:
            return tr("One of these torrents is connected to peers.");
        case Note::ConnectedSomeOfThese:
            return tr("Some of these torrents are connected to peers.");
        }

        return {};
    };

    auto secondary_text = QString{};
    for (auto const note : prompt->notes) {
        if (!secondary_text.isEmpty()) {
            secondary_text += QLatin1Char('\n');
        }

        secondary_text += note_text(note);
    }

    QMessageBox msg_box(this);
    msg_box.setWindowTitle(QStringLiteral(" "));
    msg_box.setText(QStringLiteral("<big><b>%1</b></big>").arg(question_text(prompt->question).toHtmlEscaped()));
    msg_box.setInformativeText(secondary_text);
    msg_box.setStandardButtons(QMessageBox::Ok | QMessageBox::Cancel);
    msg_box.setDefaultButton(QMessageBox::Cancel);
    msg_box.setIcon(QMessageBox::Question);
    // hack needed to keep the dialog from being too narrow
    auto* layout = qobject_cast<QGridLayout*>(msg_box.layout());

    if (layout == nullptr) {
        layout = new QGridLayout{};
        msg_box.setLayout(layout);
    }

    auto* spacer = new QSpacerItem{ 450, 0, QSizePolicy::Minimum, QSizePolicy::Expanding };
    layout->addItem(spacer, layout->rowCount(), 0, 1, layout->columnCount());

    // the ids name torrents in this session only
    auto const stopped_connection = session_.stopped.connect_scoped([&msg_box] { msg_box.reject(); });
    if (msg_box.exec() == QMessageBox::Ok) {
        ui_.listView->selectionModel()->clear();
        session_.remove_torrents(std::move(ids), delete_files);
    }
}

/***
****
***/

void MainWindow::updateNetworkLabel()
{
    using Status = tr::app::Session::ConnectionStatus;
    auto const status = session_.connection_status();

    auto const pixmap = [this, &status] {
        switch (status.activity) {
        case Status::Activity::Error:
            return pixmap_network_error_;
        case Status::Activity::SendingAndReceiving:
            return pixmap_network_transmit_receive_;
        case Status::Activity::Sending:
            return pixmap_network_transmit_;
        case Status::Activity::Receiving:
            return pixmap_network_receive_;
        case Status::Activity::Idle:
            break;
        }
        return pixmap_network_idle_;
    }();

    auto const endpoint = session_.daemon_endpoint();
    auto const host = endpoint ? Utils::qstringFromUtf8(endpoint->host) : QString{};
    auto const tip = [&status, &host, this] -> QString {
        switch (status.health) {
        case Status::Health::Error:
            if (auto const& error = session_.network_error()) {
                return SessionErrors::errorText(*error);
            }
            return {};
        case Status::Health::NoReplyYet:
            return TR_FORMAT("{host} has not responded yet", fmt::arg("host", host));
        case Status::Health::Responding:
            return TR_FORMAT("{host} is responding", fmt::arg("host", host));
        case Status::Health::LastResponded:
            return TR_FORMAT(
                "{host} last responded {time_span} ago",
                fmt::arg("host", host),
                fmt::arg("time_span", Formatter::timeToString(status.since_last_reply.count())));
        case Status::Health::NotResponding:
            break;
        }
        return TR_FORMAT("{host} is not responding", fmt::arg("host", host));
    }();

    ui_.networkLabel->setPixmap(pixmap);
    ui_.networkLabel->setToolTip(tip);
}

void MainWindow::onNetworkResponse()
{
    refreshSoon(RefreshTrayIcon);
    updateNetworkLabel();
}

/***
****
***/

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    QMimeData const* mime = event->mimeData();

    if (mime->hasFormat(QStringLiteral("application/x-bittorrent")) || mime->hasUrls() ||
        mime->text().trimmed().endsWith(QStringLiteral(".torrent"), Qt::CaseInsensitive) ||
        tr_magnet_metainfo{}.parseMagnet(mime->text().toStdString())) {
        event->acceptProposedAction();
    }
}

void MainWindow::dropEvent(QDropEvent* event)
{
    auto adds = std::vector<tr::app::AddData>{};

    if (auto const* const mime = event->mimeData(); mime->hasText()) {
        adds = tr::app::AddData::from_text(mime->text().toStdString());
    } else if (mime->hasUrls()) {
        for (QUrl const& url : mime->urls()) {
            adds.emplace_back(url.toLocalFile().toStdString());
        }
    }

    for (auto& add : adds) {
        trApp->addTorrent(std::move(add));
    }
}

bool MainWindow::event(QEvent* e)
{
    switch (e->type()) {
    case QEvent::WindowActivate:
    case QEvent::Clipboard:
        if (auto_add_clipboard_links_) {
            addTorrentFromClipboard();
        }
        break;

    case QEvent::PaletteChange:
        [[fallthrough]];

    case QEvent::ApplicationPaletteChange:
        refreshSoon(RefreshIcon);
        break;

    default:
        break;
    }

    return QMainWindow::event(e);
}

/***
****
***/

void MainWindow::closeEvent(QCloseEvent* const event)
{
    // Qt hides the window, and quits if told to once no other top-level window is left.
    auto const presence = tr::app::next_presence(
        window_state_of(*this),
        tr::app::WindowEvent::CloseRequested,
        is_shown(tray_icon_));
    QApplication::setQuitOnLastWindowClosed(presence == tr::app::WindowPresence::Quit);
    QMainWindow::closeEvent(event);
}

void MainWindow::contextMenuEvent(QContextMenuEvent* event)
{
    ui_.menuTorrent->popup(event->globalPos());
}
