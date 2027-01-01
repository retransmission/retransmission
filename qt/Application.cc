// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Application.h"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include <QtCore/QByteArray>
#include <QtCore/QEventLoop>
#include <QtCore/QLibraryInfo>
#include <QtCore/QStandardPaths>

#include <QtGui/QIcon>
#include <QtGui/QPixmap>

#include <QtWidgets/QSystemTrayIcon>

#include "SessionErrors.h"

#ifdef Q_OS_UNIX
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdio> // stderr
#include <tuple> // std::ignore

#include <fmt/format.h>

#include <QtCore/QSocketNotifier>

#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <windows.h>

#include <QtCore/QTimer>
#endif

#ifdef QT_DBUS_LIB
#include <QtCore/QUrl>
#include <QtCore/QVariant>

#include <QtGui/QDesktopServices>

#include <QtDBus/QDBusConnection>
#include <QtDBus/QDBusMessage>
#include <QtDBus/QDBusPendingCallWatcher>
#include <QtDBus/QDBusPendingReply>
#endif

#if QT_CONFIG(accessibility)
#include <QtGui/QAccessible>
#endif

#include <libtransmission/macros.h>
#include <libtransmission/quark.h>

#include <libtransmission-app/closing-status.h>
#include <libtransmission-app/notices.h>
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include <libtransmission-app/startup-coordinator.h>
#include <libtransmission-app/torrent-list.h>
#include <libtransmission-app/units.h>

#include "AccessibleSqueezeLabel.h"
#include "Formatter.h"
#include "MainWindow.h"
#include "OptionsDialog.h"
#include "QtCompat.h"
#include "TorrentModel.h"
#include "TrFormat.h"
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
    return std::ranges::any_of(search_directories, [&](QString const& directory) {
        return translator.load(locale, name, QStringLiteral("_"), directory);
    });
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

#ifdef Q_OS_UNIX

// `onTerminationSignal()` writes to the second, and the UI loop reads the first
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
auto termination_pipe = std::array<int, 2U>{ -1, -1 };

void onTerminationSignal(int /*signal_number*/)
{
    auto const saved_errno = errno;
    std::ignore = ::write(termination_pipe[1], "", 1U);
    errno = saved_errno;
}

// Repeating the signal kills the process, in case the shutdown gets stuck.
void quitOnTerminationSignals(QObject* const parent)
{
    if (::pipe(std::data(termination_pipe)) != 0) {
        return;
    }

    for (auto const fd : termination_pipe) {
        ::fcntl(fd, F_SETFD, FD_CLOEXEC); // NOLINT(*-vararg)
    }

    auto* const notifier = new QSocketNotifier{ termination_pipe[0], QSocketNotifier::Read, parent };
    QObject::connect(notifier, &QSocketNotifier::activated, notifier, [] {
        auto ch = char{};
        std::ignore = ::read(termination_pipe[0], &ch, 1U);
        fmt::print(stderr, "Got termination signal, trying to shut down cleanly. Do it again if it gets stuck.\n");
        QCoreApplication::quit();
    });

    struct sigaction action = {};
    action.sa_handler = &onTerminationSignal; // NOLINT(cppcoreguidelines-pro-type-union-access)
    action.sa_flags = static_cast<int>(SA_RESETHAND | SA_RESTART);
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGTERM, &action, nullptr);
}

#endif

} // namespace

Application::Application(
    tr::app::Prefs& prefs,
    std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator,
    bool const minimized,
    bool const source_given,
    std::string const& config_dir,
    std::span<std::string const> const filenames,
    int& argc,
    char** argv)
    : QApplication{ argc, argv }
    , prefs_{ prefs }
{
    setApplicationName(ConfigName);
    setDesktopFileName(QStringLiteral(TR_PROJ_APPNAME "-qt"));
    loadTranslations();
    initUnits();

    setWindowIcon(makeWindowIcon());

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    // the "?" in a dialog's title bar, which Qt 6 shows only when asked to
    setAttribute(Qt::AA_DisableWindowContextHelpButton);
#endif

#if QT_CONFIG(accessibility)
    QAccessible::installFactory(&accessibleFactory);
#endif

#ifdef Q_OS_UNIX
    quitOnTerminationSignals(this);
#endif

    session_ = std::make_unique<tr::app::Session>(config_dir, prefs_, toolkit_);
    session_errors_ = std::make_unique<SessionErrors>(*session_);
    favicon_cache_ = std::make_unique<tr::app::FaviconCache<QPixmap>>(
        *session_,
        QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation).toStdString(),
        &decodeFavicon);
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

    // once there is a session: at first run, the user has yet to choose one
    source_changed_connection_ = session_->source_changed.connect_scoped(
        [this, pending = std::vector(std::begin(filenames), std::end(filenames))] mutable {
            for (auto const& filename : std::exchange(pending, {})) {
                if (session_->request_add_key(filename)) {
                    alert(window_.get());
                }
            }
        });

    if (source_given) {
        session_->start();
    } else if (!session_->launch()) {
        window_->openSession();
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

        askNoticeService();
    }

#endif

    // Another launch on this config dir hands itself to this client, whichever session it shows.
    // Show the window rather than just alert: a launch that shows nothing looks broken.
    session_->publish(
        std::move(startup_coordinator),
        [this](std::string_view const activation_token) { window_->presentWindow(Utils::qstringFromUtf8(activation_token)); },
        {},
        [this] { alert(window_.get()); });
}

Application::~Application() = default;

void Application::beginShutdown()
{
    session_->shut_down([this] {
        auto const message = tr("Shutting down…");
        window_->setShuttingDown(message);
        closing_progress_connection_ = session_->closing_progress.connect_scoped(
            [this](tr_disk_activity const& activity) { window_->setClosingStatus(tr::app::closing_status(activity)); });

        // A dialog commits its pending edits when it hides, so this comes before the save.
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

    // An event loop rather than wait_for_close(), so that the tray icon can show the closing's progress.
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
    auto const app_qm_dirs = QStringList{ QStringLiteral(TRANSLATIONS_DIR),
                                          applicationDirPath() + QStringLiteral("/translations") };
    auto const qt_qm_dirs = QStringList{
        IF_QT6(QLibraryInfo::path(QLibraryInfo::TranslationsPath), QLibraryInfo::location(QLibraryInfo::TranslationsPath))
    } + app_qm_dirs;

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
void Application::askNoticeService()
{
    auto const message = QDBusMessage::createMethodCall(
        FDONotificationsServiceName,
        FDONotificationsPath,
        FDONotificationsInterfaceName,
        QStringLiteral("GetCapabilities"));
    auto* const watcher = new QDBusPendingCallWatcher{ QDBusConnection::sessionBus().asyncCall(message), this };
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher* const call) {
        call->deleteLater();
        if (QDBusPendingReply<QStringList> const caps = *call; caps.isValid()) {
            notice_service_.emplace();
            for (auto const& cap : caps.value()) {
                notice_service_->add_capability(cap.toStdString());
            }
        }
    });
    // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks): `this` owns the watcher
}

bool Application::sendDBusNotice(tr::app::Notice const& notice, QString const& title)
{
    using tr::app::Notice;

    if (auto bus = QDBusConnection::sessionBus(); bus.isConnected()) {
        if (!notice_service_) {
            askNoticeService(); // for the next notice: the service may have started after this client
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

        auto* const watcher = new QDBusPendingCallWatcher{ bus.asyncCall(m), this };
        connect(
            watcher,
            &QDBusPendingCallWatcher::finished,
            this,
            // `notice` alone would stay const, so moving the lambda would copy it
            [this, has_actions = !actions.isEmpty(), notice = notice, title](QDBusPendingCallWatcher* const call) {
                call->deleteLater();
                if (QDBusPendingReply<quint32> const reply = *call; reply.isValid() && reply.value() > 0) {
                    if (has_actions) {
                        notice_ids_.insert(reply.value());
                    }
                    return;
                }

                if (!session_->is_shutting_down()) {
                    showTrayNotice(notice, title);
                }
            });

        // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks): `this` owns the watcher
        return true;
    }

    return false;
}
#endif

void Application::showNotice(tr::app::Notice const& notice)
{
    using tr::app::Notice;

    auto const title = notice.kind == Notice::Kind::Added ?
        tr("Torrent Added") :
        tr("Torrent(s) Completed", nullptr, trqt::pluralCount(std::size(notice.names)));

#ifdef QT_DBUS_LIB
    if (sendDBusNotice(notice, title)) {
        return;
    }
#endif

    showTrayNotice(notice, title);
}

void Application::showTrayNotice(tr::app::Notice const& notice, QString const& title)
{
    window_->trayIcon().showMessage(title, Utils::qstringFromUtf8(tr::app::NoticeService{}.body(notice)));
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
