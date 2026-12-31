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
#include <span>
#include <string>
#include <string_view>

#include <sigslot/signal.hpp>

#include <QtCore/QTranslator>

#include <QtGui/QPixmap>

#include <QtWidgets/QApplication>

#include <libtransmission-app/favicon-cache.h>
#include <libtransmission-app/notices.h>

#include "Toolkit.h"

namespace tr::interop
{
class StartupCoordinator;
}

namespace tr::app
{
class Prefs;
class Session;
} // namespace tr::app

class MainWindow;
class SessionErrors;
class TorrentModel;

class Application : public QApplication
{
    Q_OBJECT

public:
    // `source_given`: the command line named the session, so a first run needn't ask for one
    Application(
        tr::app::Prefs& prefs,
        std::unique_ptr<tr::interop::StartupCoordinator> startup_coordinator,
        bool minimized,
        bool source_given,
        std::string const& config_dir,
        std::span<std::string const> filenames,
        int& argc,
        char** argv);
    Application(Application&&) = delete;
    Application(Application const&) = delete;
    Application& operator=(Application&&) = delete;
    Application& operator=(Application const&) = delete;
    ~Application() override;

    // true when the last start found the config dir held by another process, so no session runs
    [[nodiscard]] bool configDirIsContended() const noexcept;

    // Call once the event loop is done. Leaves the screen and saves the prefs right away,
    // then returns when the session has finished closing, which can take many seconds.
    void shutdown();

    [[nodiscard]] static tr::app::FaviconCache<QPixmap>* favicons() noexcept
    {
        auto const* const app = qobject_cast<Application const*>(instance());
        return app != nullptr ? app->favicon_cache_.get() : nullptr;
    }

    [[nodiscard]] static QPixmap findFavicon(std::string_view const sitename)
    {
        auto* const cache = favicons();
        return cache != nullptr ? cache->find(sitename) : QPixmap{};
    }

private slots:
#ifdef QT_DBUS_LIB
    void onNotificationActionInvoked(quint32 notification_id, QString action_key);
    void onNotificationClosed(quint32 notification_id);
#endif

private:
    void beginShutdown();
    void loadTranslations();
    void showNotice(tr::app::Notice const& notice);
    void showTrayNotice(tr::app::Notice const& notice, QString const& title);
#ifdef QT_DBUS_LIB
    void askNoticeService(); // fills `notice_service_` once the service answers
    // Sends `notice` to the desktop's notification service, or to the tray icon if the service refuses it.
    // Returns false if there is no session bus.
    [[nodiscard]] bool sendDBusNotice(tr::app::Notice const& notice, QString const& title);
#endif

    tr::app::Prefs& prefs_;

    QtToolkit toolkit_; // before session_, which uses it
    std::unique_ptr<tr::app::Session> session_;
    std::unique_ptr<SessionErrors> session_errors_;
    std::unique_ptr<tr::app::FaviconCache<QPixmap>> favicon_cache_; // follows `session_`'s torrents
    std::unique_ptr<TorrentModel> model_;
    std::unique_ptr<MainWindow> window_;
    QTranslator qt_translator_;
    QTranslator app_translator_;

#ifdef QT_DBUS_LIB
    // The notifications this client showed with actions. A notification service may
    // send any notification's `ActionInvoked` to every client, so each acts on its own only.
    std::set<quint32> notice_ids_;

    // what the notification service supports; unknown until it answers
    std::optional<tr::app::NoticeService> notice_service_;
#endif

    sigslot::scoped_connection source_changed_connection_;
    sigslot::scoped_connection torrents_connection_;
    sigslot::scoped_connection close_requested_connection_;
    sigslot::scoped_connection add_prompt_connection_;
    sigslot::scoped_connection add_fetch_connection_;
    sigslot::scoped_connection closing_progress_connection_;
};
