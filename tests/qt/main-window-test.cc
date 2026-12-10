// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <ctime>
#include <memory>

#include <QAbstractItemView>
#include <QApplication>
#include <QCloseEvent>
#include <QLabel>
#include <QPointer>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QWidget>

#include <libtransmission/quark.h>

#include <libtransmission-app/closing-status.h>
#include <libtransmission-app/torrent-actions.h>
#include <libtransmission-app/torrent-list.h>

#include "DetailsDialog.h"
#include "MainWindow.h"
#include <libtransmission-app/prefs.h>
#include "Toolkit.h"
#include "VariantHelpers.h"
#include <libtransmission-app/session.h>
#include "TorrentModel.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{
// This client shows the window on someone else's behalf. A launch handed here
// asked for a window, and only a visible one answers it.
class MainWindowTest : public QObject
{
    Q_OBJECT

private slots:
    void presentsAWindowHiddenInTheTray();
    void presentsAWindowThatIsAlreadyShowing();
    void opensOnScreenWhenNoTrayShowsTheIcon();
    void closingQuitsWhenNoTrayShowsTheIcon();
    void placesTheActivationTokenWhereTheWaylandBackendLooks();
    void namesTheDaemonItIsConnectedTo();
    void aRemovePromptClosesWhenTheSessionStops();
    void theDetailsDialogClosesWhenTheSessionStops();
    void theTrayIconSaysWhatTheCloseIsWaitingFor();

private:
    // Built per test so neither one inherits the other's window state.
    struct Client {
        explicit Client(QString const& config_dir)
            : prefs{ config_dir.toStdString() }
            , session{ config_dir.toStdString(), prefs, toolkit }
            , model{ session.torrents() }
            , window{ session, prefs, model, /*minimized=*/false }
        {
        }

        tr::app::Prefs prefs;
        QtToolkit toolkit;
        tr::app::Session session;
        TorrentModel model;
        MainWindow window;
    };
};

void MainWindowTest::presentsAWindowHiddenInTheTray()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    // as a tray icon's click leaves it: no window on screen at all
    client->window.hide();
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

// A window hidden behind a tray icon that no tray shows could never come back.
void MainWindowTest::opensOnScreenWhenNoTrayShowsTheIcon()
{
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        QSKIP("this desktop has a tray to show the icon");
    }

    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    prefs.set(TR_KEY_show_notification_area_icon, true);
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };
    auto model = TorrentModel{ session.torrents() };
    auto const window = MainWindow{ session, prefs, model, /*minimized=*/true };

    QVERIFY(window.isVisible());
}

void MainWindowTest::closingQuitsWhenNoTrayShowsTheIcon()
{
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        QSKIP("this desktop has a tray to show the icon");
    }

    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());
    client->prefs.set(TR_KEY_show_notification_area_icon, true);
    QVERIFY(!QApplication::quitOnLastWindowClosed());

    // the event that close() sends, without the hide that follows
    auto event = QCloseEvent{};
    QApplication::sendEvent(&client->window, &event);
    QVERIFY(event.isAccepted());
    QVERIFY(QApplication::quitOnLastWindowClosed());

    QApplication::setQuitOnLastWindowClosed(false);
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

    // No daemon needs to be listening: starting a remote session doesn't wait for a reply.
    client->prefs.set(TR_KEY_remote_session_enabled, true);
    client->prefs.set(TR_KEY_remote_session_host, QStringLiteral("::1"));
    client->prefs.set(TR_KEY_remote_session_port, 9092);
    client->session.start();

    QVERIFY(label->isVisibleTo(&client->window));
    QTRY_VERIFY(client->window.windowTitle().endsWith(QStringLiteral(" - [::1]:9092")));

    // e.g. after the daemon rejected the credentials, while the user picks a session
    client->session.stop();
    QVERIFY(!label->isVisibleTo(&client->window));
    QTRY_VERIFY(!client->window.windowTitle().contains(QStringLiteral("9092")));
}

// e.g. a switch to another session, whose torrent 1 is another torrent
void MainWindowTest::aRemovePromptClosesWhenTheSessionStops()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    client->session.torrents().update(
        make_args(make_list(make_row(1))),
        tr::app::TorrentList::Coverage::Partial,
        std::time(nullptr));

    auto* const view = client->window.findChild<QAbstractItemView*>(QStringLiteral("listView"));
    QVERIFY(view != nullptr);
    if (view == nullptr) {
        return;
    }
    view->selectAll();

    // The prompt waits for an answer in a nested event loop, where this stops the session.
    auto stopped_while_asking = false;
    auto left_open = false;
    QTimer::singleShot(0, &client->window, [&client, &stopped_while_asking, &left_open] {
        stopped_while_asking = QApplication::activeModalWidget() != nullptr;
        client->session.stop();

        // rather than hang the test, close a prompt that outlived the stop
        if (auto* const prompt = QApplication::activeModalWidget(); prompt != nullptr) {
            left_open = true;
            prompt->close();
        }
    });

    client->window.runTorrentAction(tr::app::TorrentAction::Remove);

    QVERIFY(stopped_while_asking);
    QVERIFY(!left_open);
}

// e.g. a switch to another session, whose torrent 1 is another torrent
void MainWindowTest::theDetailsDialogClosesWhenTheSessionStops()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    client->session.torrents().update(
        make_args(make_list(make_row(1))),
        tr::app::TorrentList::Coverage::Partial,
        std::time(nullptr));

    auto* const view = client->window.findChild<QAbstractItemView*>(QStringLiteral("listView"));
    QVERIFY(view != nullptr);
    if (view == nullptr) {
        return;
    }
    view->selectAll();

    client->window.runTorrentAction(tr::app::TorrentAction::Properties);
    auto const dialog = QPointer<DetailsDialog>{ client->window.findChild<DetailsDialog*>() };
    QVERIFY(!dialog.isNull());

    client->session.stop();

    QTRY_VERIFY(dialog.isNull());
}

// While the session closes, every window is hidden, so the tray icon's tip is all the user sees.
void MainWindowTest::theTrayIconSaysWhatTheCloseIsWaitingFor()
{
    using Status = tr::app::ClosingStatus;

    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());

    auto client = std::make_unique<Client>(dir.path());

    client->window.setClosingStatus(
        Status{ .headline = Status::Headline::DeletingFiles,
                .detail = Status::Detail::Removing,
                .torrent_name = "ISOs",
                .done = 12U,
                .total = 30U,
                .waiting_count = 2U });
    QCOMPARE(
        client->window.trayIcon().toolTip(),
        QStringLiteral("Deleting files…\n'ISOs' — 12 of 30 file(s), and 2 more torrent(s) waiting"));

    client->window.setClosingStatus(Status{});
    QCOMPARE(client->window.trayIcon().toolTip(), QStringLiteral("Shutting down…"));
}

} // namespace

QTEST_MAIN(MainWindowTest)

#include "main-window-test.moc"
