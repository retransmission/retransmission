// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <cstdint>
#include <memory>
#include <utility>

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QElapsedTimer>
#include <QLabel>
#include <QPushButton>
#include <QSignalSpy>
#include <QStackedWidget>
#include <QString>
#include <QTabWidget>
#include <QTest>
#include <QTimeEdit>

#include <libtransmission/transmission.h>
#include <libtransmission/quark.h>

#include "FreeSpaceLabel.h"
#include "PathButton.h"
#include "Prefs.h"
#include "PrefsDialog.h"
#include "Session.h"
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

// QSignalSpy needs tr_quark registered as a metatype to capture the argument of
// Prefs::changed(tr_quark).
Q_DECLARE_METATYPE(tr_quark)

namespace
{
// Point prefs at an in-process session. Such a session reports
// is_local_filesystem(), which is what makes the dialog show the path button.
void setLocalPrefs(Prefs& prefs)
{
    prefs.set(TR_KEY_remote_session_enabled, false);
}

// Point prefs at a remote RPC server on the loopback `port`.
void setRemotePrefs(Prefs& prefs, std::uint16_t const port)
{
    prefs.set(TR_KEY_remote_session_enabled, true);
    prefs.set(TR_KEY_remote_session_host, QStringLiteral("127.0.0.1"));
    prefs.set(TR_KEY_remote_session_port, static_cast<int>(port));
}

// Pump the Qt event loop until `pred` is true or we time out. Returning control
// to the loop lets RpcClient deliver its queued-connection continuations.
template<typename Predicate>
[[nodiscard]] bool waitUntil(Predicate const& pred, int const timeout_ms = 10000)
{
    auto timer = QElapsedTimer{};
    timer.start();
    while (!pred()) {
        if (timer.elapsed() > timeout_ms) {
            return false;
        }
        QTest::qWait(20);
    }
    return true;
}

// Building the dialog sends FreeSpaceLabel's free-space request. Waits until the
// answer replaces the label's "Calculating…" placeholder, so no reply is still
// in flight when the test tears down.
[[nodiscard]] bool drainFreeSpace(PrefsDialog& dialog)
{
    auto* const label = dialog.findChild<FreeSpaceLabel*>();
    if (label == nullptr) {
        return false;
    }

    auto const placeholder = label->text();
    return waitUntil([label, placeholder] { return label->text() != placeholder; });
}

// Waits for the reply to a request sent last, so every reply before it has landed:
// on a server that answers free-space requests without a size, drainFreeSpace() can't tell.
[[nodiscard]] bool drainReplies(Session& session)
{
    auto done = false;
    session.send(TR_KEY_session_stats, {}, [&done](auto const& /*response*/) { done = true; });
    return waitUntil([&done] { return done; });
}

class PrefsDialogTest
    : public QObject
    , SandboxedTest
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    // Toggling the "verify data when download completes" checkbox must flow
    // through PrefsDialog::set() into Prefs, which emits changed(tr_quark). This
    // is the wiring the GUI relies on to persist the preference.
    void toggling_verify_check_emits_prefs_changed()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();
        QVERIFY(session.is_local_filesystem());

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto* const check = dialog.findChild<QCheckBox*>(QStringLiteral("downloadDoneVerifyCheck"));
        QVERIFY(check != nullptr);
        if (check == nullptr) {
            return;
        }

        // Spy after construction: the initial setChecked() runs under a
        // QSignalBlocker, so only a genuine user toggle reaches Prefs.
        auto const spy = QSignalSpy{ &prefs, qOverload<tr_quark>(&Prefs::changed) };

        auto const was_checked = check->isChecked();
        check->click();
        QCOMPARE(check->isChecked(), !was_checked);

        // exactly one changed(key) for the verify-on-completion preference
        auto constexpr Key = TR_KEY_torrent_complete_verify_enabled;
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(0).value<tr_quark>(), Key);
        QCOMPARE(prefs.get<bool>(Key), !was_checked);
    }

    // The "Automatically update weekly" checkbox drives blocklist_updates_enabled, which is
    // now a session-owned pref -- toggling it is how a client asks the session to
    // turn its periodic blocklist auto-update on or off.
    void toggling_auto_update_check_emits_prefs_changed()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();
        QVERIFY(session.is_local_filesystem());

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        // the auto-update checkbox is only enabled while the blocklist is enabled
        auto* const enable_check = dialog.findChild<QCheckBox*>(QStringLiteral("blocklistCheck"));
        QVERIFY(enable_check != nullptr);
        if (enable_check == nullptr) {
            return;
        }
        if (!enable_check->isChecked()) {
            enable_check->click();
        }

        auto* const check = dialog.findChild<QCheckBox*>(QStringLiteral("autoUpdateBlocklistCheck"));
        QVERIFY(check != nullptr);
        if (check == nullptr) {
            return;
        }
        QVERIFY(check->isEnabled());

        // Spy after construction: the initial setChecked() runs under a
        // QSignalBlocker, so only a genuine user toggle reaches Prefs.
        auto const spy = QSignalSpy{ &prefs, qOverload<tr_quark>(&Prefs::changed) };

        auto const was_checked = check->isChecked();
        check->click();
        QCOMPARE(check->isChecked(), !was_checked);

        auto constexpr Key = TR_KEY_blocklist_updates_enabled;
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(0).value<tr_quark>(), Key);
        QCOMPARE(prefs.get<bool>(Key), !was_checked);
    }

    // Each blocklist label stays hidden until the session reports its value.
    // stop() hides them again, because the next session hasn't reported yet.
    void blocklist_labels_show_only_reported_info()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto const* const status_label = dialog.findChild<QLabel*>(QStringLiteral("blocklistStatusLabel"));
        auto const* const date_label = dialog.findChild<QLabel*>(QStringLiteral("blocklistDateLabel"));
        QVERIFY(status_label != nullptr);
        QVERIFY(date_label != nullptr);
        if (status_label == nullptr || date_label == nullptr) {
            return;
        }

        // isHidden(), not isVisible(): the dialog itself is never shown.
        QVERIFY(status_label->isHidden());
        QVERIFY(date_label->isHidden());

        session.refresh_session_info();
        QVERIFY(waitUntil([status_label] { return !status_label->isHidden(); }));
        QVERIFY(!date_label->isHidden());

        session.stop();
        QVERIFY(status_label->isHidden());
        QVERIFY(date_label->isHidden());
    }

    // A port test's result stays with the dialog that ran it, since the port can change state.
    void opening_the_dialog_forgets_the_last_port_test()
    {
        using Status = tr::app::Session::PortStatus;

        auto server = MockRpcServer{};

        auto prefs = Prefs{};
        setRemotePrefs(prefs, server.port());

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        session.test_port();
        QCOMPARE(session.port_status(TR_AF_INET), Status::Checking);

        auto dialog = PrefsDialog{ session, prefs };
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(waitUntil([&session] { return !session.port_test_pending(); }));
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(drainReplies(session));
    }

    // Preferences can stay open while the session switches.
    void the_rpc_server_settings_follow_a_session_switch()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);
        prefs.set(TR_KEY_rpc_enabled, false);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));
        auto const* const enable_check = dialog.findChild<QCheckBox*>(QStringLiteral("enableRpcCheck"));
        auto const* const web_client_button = dialog.findChild<QPushButton*>(QStringLiteral("openWebClientButton"));
        QVERIFY(enable_check != nullptr && web_client_button != nullptr);
        if (enable_check == nullptr || web_client_button == nullptr) {
            return;
        }

        QVERIFY(enable_check->isEnabled());
        QVERIFY(enable_check->toolTip().isEmpty());
        QVERIFY(!web_client_button->isEnabled()); // nothing serves it while the RPC server is off

        auto server = MockRpcServer{};
        setRemotePrefs(prefs, server.port());
        session.restart();
        QVERIFY(!enable_check->isEnabled());
        QVERIFY(!enable_check->toolTip().isEmpty());
        QVERIFY(web_client_button->isEnabled()); // the daemon's own
        QVERIFY(drainReplies(session));

        setLocalPrefs(prefs);
        session.restart();
        QVERIFY(waitUntil([&session] { return session.is_embedded(); }));
        QVERIFY(enable_check->isEnabled());
        QVERIFY(enable_check->toolTip().isEmpty());
        QVERIFY(!web_client_button->isEnabled());
        QVERIFY(drainReplies(session));
    }

    // A remote session's paths are typed, but the watch dir is this machine's, so it keeps its picker.
    void a_remote_sessions_paths_are_typed_but_the_watch_dir_is_browsed()
    {
        auto server = MockRpcServer{};

        auto prefs = Prefs{};
        setRemotePrefs(prefs, server.port());

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();
        QVERIFY(!session.is_local_filesystem());

        auto dialog = PrefsDialog{ session, prefs };
        auto const* const download_dir_stack = dialog.findChild<QStackedWidget*>(QStringLiteral("downloadDirStack"));
        auto const* const watch_dir_button = dialog.findChild<PathButton*>(QStringLiteral("watchDirButton"));
        QVERIFY(download_dir_stack != nullptr);
        QVERIFY(watch_dir_button != nullptr);
        if (download_dir_stack == nullptr || watch_dir_button == nullptr) {
            return;
        }

        QCOMPARE(download_dir_stack->currentWidget()->objectName(), QStringLiteral("downloadDirEdit"));
        QVERIFY(!watch_dir_button->isHidden());

        QVERIFY(drainReplies(session));
    }

    // A widget that a checkbox enables must follow that checkbox's pref, both
    // when the dialog opens and when the user toggles the box.
    void checkbox_dependents_follow_their_pref()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);
        prefs.set(TR_KEY_speed_limit_up_enabled, false);
        prefs.set(TR_KEY_watch_dir_enabled, false);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto constexpr Pairs = std::array{
            std::pair{ "uploadSpeedLimitCheck", "uploadSpeedLimitSpin" },
            std::pair{ "watchDirCheck", "watchDirButton" },
        };
        for (auto const& [check_name, dependent_name] : Pairs) {
            auto* const check = dialog.findChild<QCheckBox*>(QString::fromUtf8(check_name));
            auto* const dependent = dialog.findChild<QWidget*>(QString::fromUtf8(dependent_name));
            QVERIFY(check != nullptr);
            QVERIFY(dependent != nullptr);
            if (check == nullptr || dependent == nullptr) {
                return;
            }

            QVERIFY(!check->isChecked());
            QVERIFY(!dependent->isEnabled());

            check->click();
            QVERIFY(dependent->isEnabled());
        }
    }

    // Deleting the dialog while it has focus, as ~MainWindow does on a Qt5 quit,
    // takes focus from it during teardown. The focus-out handlers that save
    // prefs must run while the dialog's members are still alive.
    void deleting_focused_dialog_is_safe()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);
        setLocalPrefs(prefs);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();
        prefs.set(TR_KEY_alt_speed_time_enabled, true); // after the start, which reads back the session's own value

        auto dialog = std::make_unique<PrefsDialog>(session, prefs);
        QVERIFY(drainFreeSpace(*dialog));
        dialog->show();
        dialog->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(dialog.get()));

        // a time edit saves its pref whenever it loses focus
        auto* const time_edit = dialog->findChild<QTimeEdit*>(QStringLiteral("altSpeedLimitStartTimeEdit"));
        QVERIFY(time_edit != nullptr);
        if (time_edit == nullptr) {
            return;
        }
        auto* const tabs = dialog->findChild<QTabWidget*>(QStringLiteral("tabs"));
        QVERIFY(tabs != nullptr);
        for (int i = 0; tabs != nullptr && i < tabs->count(); ++i) {
            if (tabs->widget(i)->isAncestorOf(time_edit)) {
                tabs->setCurrentIndex(i);
            }
        }
        time_edit->setFocus();
        QTRY_VERIFY(time_edit->hasFocus());

        dialog.reset();
    }
};
} // namespace

int main(int argc, char** argv)
{
    qRegisterMetaType<tr_quark>("tr_quark");
    auto const app = QApplication{ argc, argv };

    auto test = PrefsDialogTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "prefs-dialog-test.moc"
