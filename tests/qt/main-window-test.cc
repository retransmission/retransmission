// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <memory>

#include <QApplication>
#include <QLabel>
#include <QTemporaryDir>
#include <QTest>

#include "MainWindow.h"
#include "Prefs.h"
#include "RpcClient.h"
#include "Session.h"
#include "TorrentModel.h"

namespace
{
// This client shows the window on someone else's behalf. A launch handed here
// asked for a window, and only a visible one answers it.
class MainWindowTest : public QObject
{
    Q_OBJECT

private slots:
    void presentsAWindowThatStartedInTheTray();
    void presentsAWindowThatIsAlreadyShowing();
    void placesTheActivationTokenWhereTheWaylandBackendLooks();
    void namesTheDaemonItIsConnectedTo();

private:
    // Built per test so neither one inherits the other's window state.
    struct Client {
        explicit Client(QString const& config_dir)
            : prefs{ config_dir }
            , session{ config_dir, prefs, rpc }
            , model{ session.torrents() }
            , window{ session, prefs, model, /*minimized=*/true }
        {
        }

        Prefs prefs;
        RpcClient rpc;
        Session session;
        TorrentModel model;
        MainWindow window;
    };
};

void MainWindowTest::presentsAWindowThatStartedInTheTray()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    // `minimized` starts the client with no window on screen at all.
    QVERIFY(!client->window.isVisible());

    client->window.presentWindow();

    // Alerting the taskbar entry of a window nobody can see is not presenting it.
    QVERIFY(client->window.isVisible());
    QVERIFY(!client->window.isMinimized());
}

void MainWindowTest::presentsAWindowThatIsAlreadyShowing()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());
    client->window.presentWindow();
    QVERIFY(client->window.isVisible());

    // A second launch arriving at a client already on screen leaves it on screen.
    client->window.presentWindow();
    QVERIFY(client->window.isVisible());
    QVERIFY(!client->window.isMinimized());
}

// The Wayland backend takes the token from this environment variable during
// activateWindow() and clears it. The offscreen platform consumes nothing, which is
// what lets this test observe the value in place.
void MainWindowTest::placesTheActivationTokenWhereTheWaylandBackendLooks()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    qunsetenv("XDG_ACTIVATION_TOKEN");
    client->window.presentWindow(QStringLiteral("launch-token"));
    QCOMPARE(qgetenv("XDG_ACTIVATION_TOKEN"), QByteArray{ "launch-token" });

    // A token is single-use. presentWindow() must not plant one it was not given,
    // where the next activation would spend it a second time.
    qunsetenv("XDG_ACTIVATION_TOKEN");
    client->window.presentWindow();
    QCOMPARE(qgetenv("XDG_ACTIVATION_TOKEN"), QByteArray{});
}

// The title names the daemon, and the status bar shows how it responds.
void MainWindowTest::namesTheDaemonItIsConnectedTo()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());
    auto const* const label = client->window.findChild<QLabel*>(QStringLiteral("networkLabel"));
    QVERIFY(label != nullptr);
    if (label == nullptr) {
        return;
    }

    // Starting a remote session sends nothing, so no daemon needs to be listening.
    client->prefs.set(TR_KEY_remote_session_enabled, true);
    client->prefs.set(TR_KEY_remote_session_host, QStringLiteral("::1"));
    client->prefs.set(TR_KEY_remote_session_port, 9092);
    client->session.start();

    // The window starts in the tray, so ask whether the label would show with it.
    QVERIFY(label->isVisibleTo(&client->window));
    QTRY_VERIFY(client->window.windowTitle().endsWith(QStringLiteral(" - [::1]:9092")));

    // e.g. after the daemon rejected the credentials, while the user picks a session
    client->session.stop();
    QVERIFY(!label->isVisibleTo(&client->window));
    QTRY_VERIFY(!client->window.windowTitle().contains(QStringLiteral("9092")));
}

} // namespace

QTEST_MAIN(MainWindowTest)

#include "main-window-test.moc"
