// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <array>
#include <memory>
#include <utility>
#include <vector>

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QStackedWidget>
#include <QString>
#include <QTabWidget>
#include <QTest>
#include <QTimeEdit>

#include <libtransmission/transmission.h>
#include <libtransmission/quark.h>

#include "PathButton.h"
#include <libtransmission-app/prefs.h>
#include "PrefsDialog.h"
#include <libtransmission-app/session.h>
#include "Toolkit.h"
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

namespace
{
// Waits for the reply to a request sent last, so every reply before it has landed.
[[nodiscard]] bool drainReplies(tr::app::Session& session)
{
    auto const done = std::make_shared<bool>(false);
    session.send(TR_KEY_session_stats, {}, [done](auto const& /*response*/) { *done = true; });
    return QTest::qWaitFor([done] { return *done; }, 10000);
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
    // through PrefsDialog::set() into Prefs, which reports the change. This
    // is the wiring the GUI relies on to persist the preference.
    void toggling_verify_check_emits_prefs_changed()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        QVERIFY(session.is_local_filesystem());

        auto dialog = PrefsDialog{ session, prefs };

        auto* const check = dialog.findChild<QCheckBox*>(QStringLiteral("downloadDoneVerifyCheck"));
        QVERIFY(check != nullptr);
        if (check == nullptr) {
            return;
        }

        // Record after construction: the dialog drops the toggle that showing
        // the pref causes, so only a genuine user toggle reaches Prefs.
        auto keys = std::vector<tr_quark>{};
        auto const tag = prefs.observe_changes([&keys](tr_quark const key) { keys.push_back(key); });

        auto const was_checked = check->isChecked();
        check->click();
        QCOMPARE(check->isChecked(), !was_checked);

        // exactly one change, of the verify-on-completion preference
        auto constexpr Key = TR_KEY_torrent_complete_verify_enabled;
        QVERIFY(keys == std::vector<tr_quark>{ Key });
        QCOMPARE(prefs.get<bool>(Key), !was_checked);
    }

    // The "Automatically update weekly" checkbox drives blocklist_updates_enabled, which is
    // now a session-owned pref -- toggling it is how a client asks the session to
    // turn its periodic blocklist auto-update on or off.
    void toggling_auto_update_check_emits_prefs_changed()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        QVERIFY(session.is_local_filesystem());

        auto dialog = PrefsDialog{ session, prefs };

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

        // Record after construction: the dialog drops the toggle that showing
        // the pref causes, so only a genuine user toggle reaches Prefs.
        auto keys = std::vector<tr_quark>{};
        auto const tag = prefs.observe_changes([&keys](tr_quark const key) { keys.push_back(key); });

        auto const was_checked = check->isChecked();
        check->click();
        QCOMPARE(check->isChecked(), !was_checked);

        auto constexpr Key = TR_KEY_blocklist_updates_enabled;
        QVERIFY(keys == std::vector<tr_quark>{ Key });
        QCOMPARE(prefs.get<bool>(Key), !was_checked);
    }

    // Each blocklist label stays hidden until the session reports its value.
    // stop() hides them again, because the next session hasn't reported yet.
    void blocklist_labels_show_only_reported_info()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };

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
        QVERIFY(QTest::qWaitFor([status_label] { return !status_label->isHidden(); }, 10000));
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

        auto prefs = tr::app::Prefs{};
        setRemotePrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        session.test_port();
        QCOMPARE(session.port_status(TR_AF_INET), Status::Checking);

        auto dialog = PrefsDialog{ session, prefs };
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(QTest::qWaitFor([&session] { return !session.port_test_pending(); }, 10000));
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(drainReplies(session));
    }

    // The mock daemon, like one older than 3.00, never names its type, so its stop fires no `type_changed`.
    void the_web_client_button_follows_a_stop()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemotePrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        auto const* const web_client_button = dialog.findChild<QPushButton*>(QStringLiteral("openWebClientButton"));
        QVERIFY(web_client_button != nullptr);
        if (web_client_button == nullptr) {
            return;
        }

        QVERIFY(drainReplies(session));
        QVERIFY(web_client_button->isEnabled()); // the daemon's own

        session.stop();
        QVERIFY(!web_client_button->isEnabled());
    }

    // A remote session's paths are typed, but the watch dir is this machine's, so it keeps its picker.
    void a_remote_sessions_paths_are_typed_but_the_watch_dir_is_browsed()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemotePrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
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

    // A folder picked for the session's download dir would go to the next session, which may be
    // on another machine, so its picker closes when the session stops. The watch dir is this
    // machine's, so its picker stays.
    void a_session_paths_picker_closes_when_the_session_stops()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        QVERIFY(session.is_local_filesystem());
        prefs.set(TR_KEY_watch_dir_enabled, true); // which enables the watch dir's button

        auto dialog = PrefsDialog{ session, prefs };
        auto* const download_dir_button = dialog.findChild<PathButton*>(QStringLiteral("downloadDirButton"));
        auto* const watch_dir_button = dialog.findChild<PathButton*>(QStringLiteral("watchDirButton"));
        QVERIFY(download_dir_button != nullptr);
        QVERIFY(watch_dir_button != nullptr);
        if (download_dir_button == nullptr || watch_dir_button == nullptr) {
            return;
        }

        download_dir_button->click();
        auto const download_dir_picker = QPointer<QFileDialog>{ dialog.findChild<QFileDialog*>() };
        QVERIFY(!download_dir_picker.isNull());
        watch_dir_button->click();
        QCOMPARE(dialog.findChildren<QFileDialog*>().size(), 2);

        session.stop();

        QTRY_VERIFY(download_dir_picker.isNull());
        QCOMPARE(dialog.findChildren<QFileDialog*>().size(), 1);
    }

    // A widget that a checkbox enables must follow that checkbox's pref, both
    // when the dialog opens and when the user toggles the box.
    void checkbox_dependents_follow_their_pref()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        prefs.set(TR_KEY_speed_limit_up_enabled, false);
        prefs.set(TR_KEY_watch_dir_enabled, false);
        prefs.set(TR_KEY_show_notification_area_icon, false);

        auto dialog = PrefsDialog{ session, prefs };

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

        // starting minimized is starting as a tray icon alone, so both are offered only where a tray exists
        auto* const tray_check = dialog.findChild<QCheckBox*>(QStringLiteral("showTrayIconCheck"));
        auto* const minimized_check = dialog.findChild<QWidget*>(QStringLiteral("startMinimizedCheck"));
        QVERIFY(tray_check != nullptr);
        QVERIFY(minimized_check != nullptr);
        if (tray_check == nullptr || minimized_check == nullptr) {
            return;
        }

        if (QSystemTrayIcon::isSystemTrayAvailable()) {
            QVERIFY(!minimized_check->isEnabled());
            tray_check->click();
            QVERIFY(minimized_check->isEnabled());
        } else {
            QVERIFY(!tray_check->isVisibleTo(&dialog));
            QVERIFY(!minimized_check->isVisibleTo(&dialog));
        }
    }

    // An open dialog shows a pref that changes elsewhere, e.g. from the main window's menus.
    void speed_tab_follows_prefs_changed_elsewhere()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        // after the start, which reads back the session's own values
        prefs.set(TR_KEY_speed_limit_down_enabled, false);
        prefs.set(TR_KEY_speed_limit_down, 100);

        auto dialog = PrefsDialog{ session, prefs };
        auto const* const check = dialog.findChild<QCheckBox*>(QStringLiteral("downloadSpeedLimitCheck"));
        auto const* const spin = dialog.findChild<QSpinBox*>(QStringLiteral("downloadSpeedLimitSpin"));
        QVERIFY(check != nullptr && spin != nullptr);
        if (check == nullptr || spin == nullptr) {
            return;
        }
        QCOMPARE(spin->value(), 100);
        QVERIFY(!spin->isEnabled());

        prefs.set(TR_KEY_speed_limit_down, 250);
        prefs.set(TR_KEY_speed_limit_down_enabled, true);

        QCOMPARE(spin->value(), 250);
        QVERIFY(check->isChecked());
        QVERIFY(spin->isEnabled());
    }

    // A spin sends its value once the user stops changing it, not at each arrow step.
    void a_speed_limit_spin_commits_once_it_settles()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        prefs.set(TR_KEY_alt_speed_up, 100); // after the start, which reads back the session's own value

        auto dialog = PrefsDialog{ session, prefs };
        auto* const spin = dialog.findChild<QSpinBox*>(QStringLiteral("altUploadSpeedLimitSpin"));
        QVERIFY(spin != nullptr);
        if (spin == nullptr) {
            return;
        }

        spin->stepUp();
        spin->stepUp();
        QCOMPARE(prefs.get<int>(TR_KEY_alt_speed_up), 100);

        QTRY_COMPARE(prefs.get<int>(TR_KEY_alt_speed_up), 110);
    }

    // A typed path is one edit, made when its editing finishes.
    // Until then, a change made elsewhere leaves the user's text alone.
    void a_typed_path_commits_when_its_editing_finishes()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        // after the start, which reads back the session's own values
        prefs.set(TR_KEY_incomplete_dir_enabled, true);
        prefs.set(TR_KEY_incomplete_dir, QStringLiteral("/old"));

        auto dialog = PrefsDialog{ session, prefs };
        auto* const edit = dialog.findChild<QLineEdit*>(QStringLiteral("incompleteDirEdit"));
        QVERIFY(edit != nullptr);
        if (edit == nullptr) {
            return;
        }
        QCOMPARE(edit->text(), QStringLiteral("/old"));

        edit->selectAll();
        QTest::keyClicks(edit, QStringLiteral("/typed"));
        QCOMPARE(prefs.get<QString>(TR_KEY_incomplete_dir), QStringLiteral("/old"));

        prefs.set(TR_KEY_incomplete_dir, QStringLiteral("/elsewhere"));
        QCOMPARE(edit->text(), QStringLiteral("/typed"));

        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(prefs.get<QString>(TR_KEY_incomplete_dir), QStringLiteral("/typed"));
    }

    // Deleting the dialog while it has focus, as ~MainWindow does on a Qt5 quit,
    // takes focus from it during teardown. The focus-out handlers that save
    // prefs must run while the dialog's members are still alive.
    void deleting_focused_dialog_is_safe()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        prefs.set(TR_KEY_alt_speed_time_enabled, true); // after the start, which reads back the session's own value

        auto dialog = std::make_unique<PrefsDialog>(session, prefs);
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
    auto const app = QApplication{ argc, argv };

    auto test = PrefsDialogTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "prefs-dialog-test.moc"
