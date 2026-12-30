// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstddef> // size_t
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QApplication>
#include <QCloseEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QLabel>
#include <QMessageBox>
#include <QMimeData>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUrl>
#include <QWidget>

#include <libtransmission/quark.h>
#include <libtransmission/serializer.h>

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
#include "qt-test-fixtures.h"

#include "../libtransmission-app/mock-rpc-server.h"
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
    void presentingAMinimizedWindowKeepsItMaximized();
    void opensOnScreenWhenNoTrayShowsTheIcon();
    void opensOnAScreenThatIsThere();
    void closingQuitsWhenNoTrayShowsTheIcon();
    void placesTheActivationTokenWhereTheWaylandBackendLooks();
    void namesTheDaemonItIsConnectedTo();
    void aRemovePromptClosesWhenTheSessionStops();
    void aRemoveGoesToTheTorrentsThePromptAskedAbout();
    void theDetailsDialogEmptiesWhenTheSessionStops();
    void theTrayIconSaysWhatTheCloseIsWaitingFor();
    void aDroppedFileThatIsGoneIsReported();
    void aDraggedTextIsCopiedRatherThanMoved();

private:
    // Built per test so neither one inherits the other's window state.
    struct Client {
        Client()
            : prefs{ dir.path().toStdString() }
            , session{ dir.path().toStdString(), prefs, toolkit }
            , model{ session.torrents() }
            , window{ session, prefs, model, /*minimized=*/false }
        {
        }

        QTemporaryDir dir;
        tr::app::Prefs prefs;
        QtToolkit toolkit;
        tr::app::Session session;
        TorrentModel model;
        MainWindow window;
    };
};

void MainWindowTest::presentsAWindowHiddenInTheTray()
{
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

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
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->window.presentWindow();
    QVERIFY(client->window.isVisible());

    // A second launch arriving at a client already on screen leaves it on screen.
    client->window.presentWindow();
    QVERIFY(client->window.isVisible());
    QVERIFY(!client->window.isMinimized());
}

void MainWindowTest::presentingAMinimizedWindowKeepsItMaximized()
{
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->window.setWindowState(Qt::WindowMaximized | Qt::WindowMinimized);

    client->window.presentWindow();
    QVERIFY(!client->window.isMinimized());
    QVERIFY(client->window.isMaximized());
}

// e.g. after the monitor that it was on is unplugged
void MainWindowTest::opensOnAScreenThatIsThere()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    prefs.set(TR_KEY_main_window_x, 100000);
    prefs.set(TR_KEY_main_window_width, 500);
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };
    auto model = TorrentModel{ session.torrents() };

    auto const window = MainWindow{ session, prefs, model, /*minimized=*/false };
    QVERIFY(QGuiApplication::screenAt(window.geometry().center()) != nullptr);
    QCOMPARE(window.width(), 500);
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

    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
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
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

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
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto const& label = child<QLabel>(client->window, QStringLiteral("networkLabel"));

    // No daemon needs to be listening: starting a remote session doesn't wait for a reply.
    client->prefs.set(TR_KEY_remote_session_enabled, true);
    client->prefs.set(TR_KEY_remote_session_host, QStringLiteral("::1"));
    client->prefs.set(TR_KEY_remote_session_port, 9092);
    client->session.start();

    QTRY_VERIFY(label.isVisibleTo(&client->window));
    QTRY_VERIFY(client->window.windowTitle().endsWith(QStringLiteral(" - [::1]:9092")));

    // e.g. after the daemon rejected the credentials, while the user picks a session
    client->session.stop();
    QTRY_VERIFY(!label.isVisibleTo(&client->window));
    QTRY_VERIFY(!client->window.windowTitle().contains(QStringLiteral("9092")));
}

// e.g. a switch to another session, whose torrent 1 is another torrent
void MainWindowTest::aRemovePromptClosesWhenTheSessionStops()
{
    using namespace std::literals;

    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

    client->session.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_hash_string, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv)))),
        tr::app::TorrentList::Coverage::Partial,
        std::time(nullptr));

    child<QAbstractItemView>(client->window, QStringLiteral("listView")).selectAll();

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

// e.g. a daemon that restarts while the prompt waits, and gives the torrent's id to another
void MainWindowTest::aRemoveGoesToTheTorrentsThePromptAskedAbout()
{
    using namespace std::literals;
    static auto constexpr AlphaHash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv;
    static auto constexpr BravoHash = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"sv;

    auto const server = MockRpcServer{ /*advertise_tr5=*/true };
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->prefs.set(TR_KEY_remote_session_enabled, true);
    client->prefs.set(TR_KEY_remote_session_host, QStringLiteral("127.0.0.1"));
    client->prefs.set(TR_KEY_remote_session_port, static_cast<int>(server.port()));
    client->session.start();
    // wait for the CSRF handshake and Tr5 style upgrade so `torrent_remove` goes out once in Tr5 style
    QTRY_COMPARE(client->session.connection_status().health, tr::app::Session::ConnectionStatus::Health::Responding);

    client->session.torrents().update(
        make_args(make_list(make_row(1, kv(TR_KEY_hash_string, AlphaHash)))),
        tr::app::TorrentList::Coverage::Complete,
        std::time(nullptr));
    child<QAbstractItemView>(client->window, QStringLiteral("listView")).selectAll();

    // The prompt waits for an answer in a nested event loop, where the list is renumbered.
    auto answered = false;
    QTimer::singleShot(0, &client->window, [&client, &answered] {
        auto* const prompt = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (prompt == nullptr) {
            return;
        }

        client->session.torrents().clear();
        client->session.torrents().update(
            make_args(
                make_list(make_row(1, kv(TR_KEY_hash_string, BravoHash)), make_row(2, kv(TR_KEY_hash_string, AlphaHash)))),
            tr::app::TorrentList::Coverage::Complete,
            std::time(nullptr));
        prompt->button(QMessageBox::Ok)->click();
        answered = true;
    });

    client->window.runTorrentAction(tr::app::TorrentAction::Delete);
    QVERIFY(answered);

    // each `torrent_remove`'s ids
    auto const removes = [&server] {
        auto ids = std::vector<std::vector<std::string>>{};
        for (auto const& body : server.request_bodies()) {
            if (auto const request = parse_request(body); request.method == "torrent_remove"sv) {
                ids.push_back(
                    tr::serializer::to_value<std::vector<std::string>>(request.params, TR_KEY_ids)
                        .value_or(std::vector<std::string>{}));
            }
        }
        return ids;
    };
    QTRY_VERIFY(!std::empty(removes()));
    QCOMPARE(removes(), std::vector<std::vector<std::string>>{ { std::string{ AlphaHash } } });
}

// e.g. a switch to another session, whose torrent 1 is another torrent
void MainWindowTest::theDetailsDialogEmptiesWhenTheSessionStops()
{
    using namespace std::literals;

    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto const show_torrent_1 = [&client](std::string_view const name) {
        client->session.torrents().update(
            make_args(make_list(make_row(1, kv(TR_KEY_name, name)))),
            tr::app::TorrentList::Coverage::Partial,
            std::time(nullptr));
    };

    show_torrent_1("alpha"sv);
    auto& view = child<QAbstractItemView>(client->window, QStringLiteral("listView"));
    view.selectAll();

    client->window.runTorrentAction(tr::app::TorrentAction::Properties);
    auto const dialog = QPointer<DetailsDialog>{ client->window.findChild<DetailsDialog*>() };
    QVERIFY(!dialog.isNull());
    QCOMPARE(dialog->windowTitle(), QStringLiteral("alpha Properties"));

    client->session.stop();
    QCOMPARE(dialog->windowTitle(), QStringLiteral("Torrent Properties"));

    // the next session's torrent 1 fills it once selected
    show_torrent_1("bravo"sv);
    view.selectAll();
    QTRY_COMPARE(dialog->windowTitle(), QStringLiteral("bravo Properties"));
    QVERIFY(!dialog.isNull());
}

// While the session closes, every window is hidden, so the tray icon's tip is all the user sees.
void MainWindowTest::theTrayIconSaysWhatTheCloseIsWaitingFor()
{
    using Status = tr::app::ClosingStatus;

    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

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

void MainWindowTest::aDroppedFileThatIsGoneIsReported()
{
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

    auto failed = std::vector<std::string>{};
    auto const tag = client->session.torrent_add_report.connect_scoped([&failed](tr::app::Session::AddReport const& report) {
        for (auto const& failure : report.failed) {
            failed.push_back(failure.name);
        }
    });

    auto const path = client->dir.filePath(QStringLiteral("gone.torrent"));
    auto mime = QMimeData{};
    mime.setUrls({ QUrl::fromLocalFile(path) });
    auto enter = QDragEnterEvent{ QPoint{}, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier };
    QApplication::sendEvent(&client->window, &enter);
    QVERIFY(enter.isAccepted());
    auto drop = QDropEvent{ QPointF{}, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier };
    QApplication::sendEvent(&client->window, &drop);

    QTRY_COMPARE(std::size(failed), size_t{ 1U });
    QCOMPARE(QString::fromStdString(failed.front()), path);
}

void MainWindowTest::aDraggedTextIsCopiedRatherThanMoved()
{
    auto client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());

    auto mime = QMimeData{};
    mime.setText(QStringLiteral("https://example.com/download?id=1"));
    // Shift proposes a move, as a text editor does without it
    auto event = QDragEnterEvent{ QPoint{ 1, 1 }, Qt::CopyAction | Qt::MoveAction, &mime, Qt::LeftButton, Qt::ShiftModifier };
    QCOMPARE(event.proposedAction(), Qt::MoveAction);

    QApplication::sendEvent(&client->window, &event);
    QVERIFY(event.isAccepted());
    QCOMPARE(event.dropAction(), Qt::CopyAction);
}

} // namespace

QTEST_MAIN(MainWindowTest)

#include "main-window-test.moc"
