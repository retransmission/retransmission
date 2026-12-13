// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <memory>
#ifdef QT_DBUS_LIB
#include <optional>
#include <set>
#endif
#include <string>
#include <string_view>
#include <utility>

#include <sigslot/signal.hpp>

#include <QtCore/QTranslator>
#include <QtCore/QVariant>

#include <QtGui/QPixmap>

#include <QtWidgets/QApplication>

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/favicon-cache.h>
#include <libtransmission-app/interop.h>
#include <libtransmission-app/notices.h>

#include "DirMonitor.h"
#include "Prefs.h"
#include "Timer.h"

namespace tr::app
{
class SessionPoller;
} // namespace tr::app

namespace tr::interop
{
class StartupCoordinator;
}

class MainWindow;
class Prefs;
class RpcClient;
class Session;
class TorrentModel;

class Application : public QApplication
{
    Q_OBJECT

public:
    Application(
        Prefs& prefs,
        RpcClient& rpc,
        std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator,
        bool minimized,
        QString const& config_dir,
        QStringList const& filenames,
        int& argc,
        char** argv);
    Application(Application&&) = delete;
    Application(Application const&) = delete;
    Application& operator=(Application&&) = delete;
    Application& operator=(Application const&) = delete;
    ~Application() override;

    void raise() const;
    [[nodiscard]] bool addTorrent(tr::app::AddData add) const;

    // True when this launch found the config dir held by another session.
    // We give way rather than write over the files that session owns.
    [[nodiscard]] bool configDirIsContended() const noexcept;

    // Call once the event loop is done. Leaves the screen and saves the prefs right away,
    // then returns when the session has finished closing, which can take many seconds.
    void shutdown();

    [[nodiscard]] tr::app::FaviconCache<QPixmap>& favicon_cache() const noexcept
    {
        return *favicon_cache_;
    }

private slots:
#ifdef QT_DBUS_LIB
    void onNotificationActionInvoked(quint32 notification_id, QString action_key);
    void onNotificationClosed(quint32 notification_id);
#endif

private:
    // Every method here is one call into something Application already does.
    // Decisions belong in tr::interop::StartupCoordinator, not here.
    class LocalInstance final : public tr::interop::ThisProcess
    {
    public:
        LocalInstance(Application& app, std::string config_dir) noexcept
            : ThisProcess{ std::move(config_dir) }
            , app_{ app }
        {
        }

        [[nodiscard]] tr::interop::Reply present_window(std::string_view activation_token) override;
        [[nodiscard]] tr::interop::Reply add_metainfo(std::string_view metainfo) override;

    private:
        Application& app_;
    };

    void beginShutdown();
    void saveGeometry() const;
    void loadTranslations();
    void showNotice(tr::app::Notice const& notice);
#ifdef QT_DBUS_LIB
    // Sends `notice` to the desktop's notification service. Returns false if none took it.
    [[nodiscard]] bool sendDBusNotice(tr::app::Notice const& notice, QString const& title);
#endif

    Prefs& prefs_;

    QtTimerMaker timer_maker_;
    QtDirMonitorMaker dir_monitor_maker_;
    LocalInstance interop_instance_; // before session_, which publishes it
    std::unique_ptr<Session> session_;
    std::unique_ptr<tr::app::FaviconCache<QPixmap>> favicon_cache_; // follows `session_`'s torrents
    std::unique_ptr<tr::app::SessionPoller> poller_;
    std::unique_ptr<TorrentModel> model_;
    std::unique_ptr<MainWindow> window_;
    std::unique_ptr<tr::app::WatchDir> watch_dir_;
    QTranslator qt_translator_;
    QTranslator app_translator_;

#ifdef QT_DBUS_LIB
    // The notifications this client showed with actions. A notification service may
    // send any notification's `ActionInvoked` to every client, so each acts on its own only.
    std::set<quint32> notice_ids_;

    // what the notification service supports; unknown until it answers
    std::optional<tr::app::NoticeService> notice_service_;
#endif

    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection contended_connection_;
    sigslot::scoped_connection close_requested_connection_;
    sigslot::scoped_connection add_prompt_connection_;
    sigslot::scoped_connection add_fetch_connection_;
    sigslot::scoped_connection closing_progress_connection_;
};

#define trApp (dynamic_cast<Application*>(Application::instance()))
