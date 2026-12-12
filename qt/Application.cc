// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Application.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <string_view>
#include <tuple>
#include <utility>

#include <QtCore/QByteArray>
#include <QtCore/QEventLoop>
#include <QtCore/QLibraryInfo>
#include <QtCore/QStandardPaths>

#include <QtGui/QIcon>
#include <QtGui/QPixmap>

#include <QtWidgets/QMessageBox>
#include <QtWidgets/QSystemTrayIcon>

#ifdef Q_OS_WIN
#include <windows.h>

#include <QtCore/QTimer>
#endif

#ifdef QT_DBUS_LIB
#include <QtCore/QUrl>

#include <QtGui/QDesktopServices>

#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusReply>
#endif

#if QT_CONFIG(accessibility)
#include <QtGui/QAccessible>
#endif

#include <libtransmission/macros.h>
#include <libtransmission/quark.h>

#include <libtransmission-app/closing-status.h>
#include <libtransmission-app/interop.h>
#include <libtransmission-app/notices.h>
#include <libtransmission-app/session-poller.h>
#include <libtransmission-app/startup-coordinator.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/units.h>
#include <libtransmission-app/watch-dir.h>

#include "AccessibleSqueezeLabel.h"
#include "Formatter.h"
#include "MainWindow.h"
#include "OptionsDialog.h"
#include "Prefs.h"
#include "QtCompat.h"
#include "Session.h"
#include "TorrentModel.h"
#include "Utils.h"

namespace
{

// NOLINTBEGIN(cert-err58-cpp)
auto const ConfigName = QStringLiteral(TR_PROJ_APPNAME);
#ifdef QT_DBUS_LIB
auto const FDONotificationsServiceName = QStringLiteral("org.freedesktop.Notifications");
auto const FDONotificationsPath = QStringLiteral("/org/freedesktop/Notifications");
auto const FDONotificationsInterfaceName = QStringLiteral("org.freedesktop.Notifications");
#endif
// NOLINTEND(cert-err58-cpp)

#ifdef QT_DBUS_LIB
[[nodiscard]] QString noticeActionLabel(tr::app::Notice::Action const action)
{
    using Action = tr::app::Notice::Action;

    switch (action) {
    case Action::StartNow:
        return QObject::tr("Start Now");
    case Action::Open:
        return Application::tr("Open");
    case Action::None:
        break;
    }

    return {};
}
#endif

[[nodiscard]] bool loadTranslation(
    QTranslator& translator,
    QString const& name,
    QLocale const& locale,
    QStringList const& search_directories)
{
    for (QString const& directory : search_directories) {
        if (translator.load(locale, name, QStringLiteral("_"), directory)) {
            return true;
        }
    }

    return false;
}

void initUnits()
{
    tr::app::set_units(
        {
            .speed = { QObject::tr("B/s").toStdString(),
                       QObject::tr("kB/s").toStdString(),
                       QObject::tr("MB/s").toStdString(),
                       QObject::tr("GB/s").toStdString(),
                       QObject::tr("TB/s").toStdString() },
            .memory = { QObject::tr("B").toStdString(),
                        QObject::tr("KiB").toStdString(),
                        QObject::tr("MiB").toStdString(),
                        QObject::tr("GiB").toStdString(),
                        QObject::tr("TiB").toStdString() },
            .storage = { QObject::tr("B").toStdString(),
                         QObject::tr("kB").toStdString(),
                         QObject::tr("MB").toStdString(),
                         QObject::tr("GB").toStdString(),
                         QObject::tr("TB").toStdString() },
            .ratio_none = Formatter::tr("None").toStdString(),
        });
}

[[nodiscard]] auto makeWindowIcon()
{
    return QIcon::fromTheme(QStringLiteral(TR_QT_ICON_NAME), QIcon{ QStringLiteral(":/icons/app-icon.svg") });
}

#if QT_CONFIG(accessibility)

QAccessibleInterface* accessibleFactory(QString const& className, QObject* object)
{
    auto* widget = qobject_cast<QWidget*>(object);

    if (widget != nullptr) {
        if (className == QStringLiteral("SqueezeLabel")) {
            return new AccessibleSqueezeLabel(widget);
        }
    }

    return nullptr;
}

#endif // QT_CONFIG(accessibility)

// scaled to the cache's size, keeping its aspect ratio
[[nodiscard]] QPixmap decodeFavicon(std::string_view const bytes)
{
    using Cache = tr::app::FaviconCache<QPixmap>;

    auto icon = QPixmap{};
    if (!icon.loadFromData(QByteArray::fromRawData(std::data(bytes), static_cast<int>(std::size(bytes))))) {
        return {};
    }

    return icon.scaled({ Cache::Width, Cache::Height }, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

} // namespace

Application::Application(
    Prefs& prefs,
    RpcClient& rpc,
    std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator,
    bool minimized,
    QString const& config_dir,
    QStringList const& filenames,
    int& argc,
    char** argv)
    : QApplication{ argc, argv }
    , prefs_{ prefs }
    , interop_instance_{ *this, config_dir.toStdString() }
{
    setApplicationName(ConfigName);
    loadTranslations();
    initUnits();

    setWindowIcon(makeWindowIcon());

#ifdef __APPLE__
    setAttribute(Qt::AA_DontShowIconsInMenus);
#endif

#if QT_CONFIG(accessibility)
    QAccessible::installFactory(&accessibleFactory);
#endif

    session_ = std::make_unique<Session>(config_dir, prefs_, rpc);
    favicon_cache_ = std::make_unique<tr::app::FaviconCache<QPixmap>>(
        session_->torrents(),
        QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation).toStdString(),
        [](std::function<void()> func) {
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks): Qt deletes the slot object after the call
            QMetaObject::invokeMethod(qApp, std::move(func), Qt::QueuedConnection);
        },
        &decodeFavicon);
    poller_ = std::make_unique<tr::app::SessionPoller>(*session_, timer_maker_);
    watch_dir_ = std::make_unique<tr::app::WatchDir>(*session_, prefs_, timer_maker_, dir_monitor_maker_);
    model_ = std::make_unique<TorrentModel>(session_->torrents());
    window_ = std::make_unique<MainWindow>(*session_, prefs_, *model_, minimized);

#ifdef Q_OS_WIN
    // Windows ends the process soon after this signal's slots return, so the close has to finish here.
    connect(
        this,
        &QGuiApplication::commitDataRequest,
        this,
        [this] {
            beginShutdown();
            session_->wait_for_close();
            QTimer::singleShot(0, this, [] { quit(); });
        },
        Qt::DirectConnection);
#endif

    // A session started from the connection dialog finds the dir held after exec() is under way,
    // where returning from the constructor no longer ends the launch.
    contended_connection_ = session_->config_dir_contended.connect_scoped([] { quit(); });
    close_requested_connection_ = session_->close_requested.connect_scoped([] { quit(); });
    add_prompt_connection_ = session_->torrent_add_prompt.connect_scoped(
        [this](tr::app::AddData const& add, tr::app::AddOptions const& options) {
            auto* const dialog = new OptionsDialog{ *session_, add, options, window_.get() };
            dialog->show();
            QApplication::alert(dialog);
        });
    add_fetch_connection_ = session_->add_fetch_changed.connect_scoped([this] {
        if (session_->add_fetch_pending()) {
            QApplication::setOverrideCursor(Qt::BusyCursor);
        } else {
            QApplication::restoreOverrideCursor();
        }
    });
    torrents_connection_ = session_->torrents().changed.connect_scoped([this](tr::app::TorrentList::Changes const& changes) {
#if defined(Q_OS_WIN) || defined(Q_OS_MAC)
        if (!std::empty(changes.completed) && prefs_.get<bool>(TR_KEY_torrent_complete_sound_enabled)) {
            beep();
        }
#endif

        for (auto const& notice : tr::app::notices(*session_, prefs_, changes)) {
            showNotice(notice);
        }
    });

    poller_->start();
    if (!session_->launch()) {
        window_->openSession();
    }

    if (configDirIsContended()) {
        return;
    }

    // torrent files passed in on the command line
    for (QString const& filename : filenames) {
        std::ignore = addTorrent(tr::app::AddData{ filename.toStdString() });
    }

#ifdef QT_DBUS_LIB
    if (auto bus = QDBusConnection::sessionBus(); bus.isConnected()) {
        bus.connect(
            FDONotificationsServiceName,
            FDONotificationsPath,
            FDONotificationsInterfaceName,
            QStringLiteral("ActionInvoked"),
            this,
            SLOT(onNotificationActionInvoked(quint32, QString)));
        bus.connect(
            FDONotificationsServiceName,
            FDONotificationsPath,
            FDONotificationsInterfaceName,
            QStringLiteral("NotificationClosed"),
            this,
            SLOT(onNotificationClosed(quint32)));
    }

#endif

    // Publish whichever session this client shows. A launch handed here lands in that
    // session, a remote one included; the click reaches the window the user has open
    // on this config dir rather than starting a second client beside it.
    session_->publish(std::move(startup_coordinator), interop_instance_);
}

Application::~Application() = default;

void Application::beginShutdown()
{
    session_->shut_down([this] {
        saveGeometry();

        watch_dir_.reset();

        auto const message = tr("Shutting down…");
        window_->setShuttingDown(message);
        closing_progress_connection_ = session_->closing_progress.connect_scoped(
            [this](tr_disk_activity const& activity) { window_->setClosingStatus(tr::app::closing_status(activity)); });

        // A dialog commits its pending edits when it hides, so this comes before the save.
        // The save still misses a session key's edit that the session hasn't applied yet.
        setQuitOnLastWindowClosed(false);
        for (auto* const widget : topLevelWidgets()) {
            widget->hide();
        }

#ifdef Q_OS_WIN
        // Windows ignores the reason unless it has a window, and hide() can change the window's id.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,performance-no-int-to-ptr): a WId is an HWND
        ::ShutdownBlockReasonCreate(reinterpret_cast<HWND>(window_->effectiveWinId()), message.toStdWString().c_str());
#endif
    });
}

void Application::shutdown()
{
    beginShutdown();

    // An event loop rather than wait_for_close(), so that the tray icon stays responsive.
    if (!session_->has_shut_down()) {
        auto loop = QEventLoop{};
        auto const finished_connection = session_->shut_down_finished.connect_scoped([&loop] { loop.quit(); });
        loop.exec();
    }
}

bool Application::configDirIsContended() const noexcept
{
    return session_->is_config_dir_contended();
}

void Application::loadTranslations()
{
    auto const qt_qm_dirs = QStringList{} << //
        IF_QT6(QLibraryInfo::path(QLibraryInfo::TranslationsPath), QLibraryInfo::location(QLibraryInfo::TranslationsPath)) <<
#ifdef TRANSLATIONS_DIR
        QStringLiteral(TRANSLATIONS_DIR) <<
#endif
        (applicationDirPath() + QStringLiteral("/translations"));

    QStringList const app_qm_dirs = QStringList{} <<
#ifdef TRANSLATIONS_DIR
        QStringLiteral(TRANSLATIONS_DIR) <<
#endif
        (applicationDirPath() + QStringLiteral("/translations"));

    auto const qt_file_name = QStringLiteral("qtbase");
    auto const app_file_name = QStringLiteral(TRANSLATIONS_NAME);

    QLocale const locale;
    QLocale const english_locale(QLocale::English, QLocale::UnitedStates);

    if (loadTranslation(qt_translator_, qt_file_name, locale, qt_qm_dirs) ||
        loadTranslation(qt_translator_, qt_file_name, english_locale, qt_qm_dirs)) {
        installTranslator(&qt_translator_);
    }

    if (loadTranslation(app_translator_, app_file_name, locale, app_qm_dirs) ||
        loadTranslation(app_translator_, app_file_name, english_locale, app_qm_dirs)) {
        installTranslator(&app_translator_);
    }
}

#ifdef QT_DBUS_LIB
bool Application::sendDBusNotice(tr::app::Notice const& notice, QString const& title)
{
    using tr::app::Notice;

    if (auto bus = QDBusConnection::sessionBus(); bus.isConnected()) {
        if (!notice_service_) {
            auto const caps_msg = QDBusMessage::createMethodCall(
                FDONotificationsServiceName,
                FDONotificationsPath,
                FDONotificationsInterfaceName,
                QStringLiteral("GetCapabilities"));
            if (QDBusReply<QStringList> const caps = bus.call(caps_msg); caps.isValid()) {
                notice_service_.emplace();
                for (auto const& cap : caps.value()) {
                    notice_service_->add_capability(cap.toStdString());
                }
            }
        }

        // a service that hasn't answered yet gets the plainest notice
        auto const service = notice_service_.value_or(tr::app::NoticeService{});

        auto actions = QStringList{};
        if (service.offers_action(notice)) {
            actions << Utils::qstringFromUtf8(notice.action_key) << noticeActionLabel(notice.action);
        }

        auto hints = QVariantMap{};
        if (notice.kind == Notice::Kind::Completed) {
            hints.insert(QStringLiteral("category"), QStringLiteral("transfer.complete"));
            if (notice.sound) {
                hints.insert(QStringLiteral("sound-name"), QStringLiteral("complete-download"));
            } else {
                hints.insert(QStringLiteral("suppress-sound"), true);
            }
        }

        QDBusMessage m = QDBusMessage::createMethodCall(
            FDONotificationsServiceName,
            FDONotificationsPath,
            FDONotificationsInterfaceName,
            QStringLiteral("Notify"));
        QVariantList args;
        args.append(QStringLiteral(TR_PROJ_APPNAME_TITLECASE)); // app_name
        args.append(0U); // replaces_id
        args.append(QStringLiteral(TR_QT_ICON_NAME)); // icon
        args.append(title); // summary
        args.append(Utils::qstringFromUtf8(service.body(notice))); // body
        args.append(actions);
        args.append(hints);
        args.append(static_cast<int32_t>(-1)); // use the default timeout period
        m.setArguments(args);
        QDBusReply<quint32> const reply_msg = bus.call(m);

        if (reply_msg.isValid() && reply_msg.value() > 0) {
            if (!actions.isEmpty()) {
                notice_ids_.insert(reply_msg.value());
            }

            return true;
        }
    }

    return false;
}
#endif

void Application::showNotice(tr::app::Notice const& notice)
{
    using tr::app::Notice;

    auto const title = notice.kind == Notice::Kind::Added ?
        tr("Torrent Added") :
        tr("Torrent(s) Completed", nullptr, static_cast<int>(std::size(notice.names)));

#ifdef QT_DBUS_LIB
    if (sendDBusNotice(notice, title)) {
        return;
    }
#endif

    window_->trayIcon().showMessage(title, Utils::qstringFromUtf8(tr::app::NoticeService{}.body(notice)));
}

// ---

void Application::saveGeometry() const
{
    if (window_ != nullptr) {
        bool const is_maximized = window_->isMaximized();
        prefs_.set(TR_KEY_main_window_is_maximized, is_maximized);

        // When maximized, keep the previously-saved "normal" geometry so the
        // window can be restored to it after un-maximizing.
        if (!is_maximized) {
            auto const geometry = window_->geometry();
            prefs_.set(TR_KEY_main_window_height, std::max(100, geometry.height()));
            prefs_.set(TR_KEY_main_window_width, std::max(100, geometry.width()));
            prefs_.set(TR_KEY_main_window_x, geometry.x());
            prefs_.set(TR_KEY_main_window_y, geometry.y());
        }
    }
}

// ---

/***
****
***/

bool Application::addTorrent(tr::app::AddData add) const
{
    if (!session_->request_add(std::move(add))) {
        return false;
    }

    raise();
    return true;
}

// ---

void Application::raise() const
{
    alert(window_.get());
}

#ifdef QT_DBUS_LIB
// NOLINTNEXTLINE(performance-unnecessary-value-param)
void Application::onNotificationActionInvoked(quint32 const notification_id, QString action_key)
{
    if (!notice_ids_.contains(notification_id)) {
        return;
    }

    if (auto const path = tr::app::run_notice_action(*session_, action_key.toStdString()); path) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(Utils::qstringFromUtf8(*path)));
    }
}

void Application::onNotificationClosed(quint32 const notification_id)
{
    notice_ids_.erase(notification_id);
}
#endif

tr::interop::Reply Application::LocalInstance::present_window(std::string_view const activation_token)
{
    // COM can still call in through an object it handed out before `withdraw()`.
    if (app_.session_->is_shutting_down()) {
        return tr::interop::Reply::No;
    }

    // Show and unminimize the window rather than just alert the user.
    // We took over another launch, and a launch that produces no window did nothing.
    app_.window_->presentWindow(Utils::qstringFromUtf8(activation_token));
    return tr::interop::Reply::Yes;
}

tr::interop::Reply Application::LocalInstance::add_metainfo(std::string_view const metainfo)
{
    return app_.addTorrent(tr::app::AddData::from_wire_metainfo(metainfo)) ? tr::interop::Reply::Yes : tr::interop::Reply::No;
}
