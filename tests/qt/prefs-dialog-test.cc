// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <cstdint> // int64_t
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QFileDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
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
#include <libtransmission/types.h> // tr_sched_day
#include <libtransmission/variant.h>

#include "PathButton.h"
#include <libtransmission-app/prefs.h>
#include "PrefsDialog.h"
#include <libtransmission-app/session.h>
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

namespace
{
// Clicks `check` and verifies that Prefs reports one change, of `key` to the new state.
// Record after construction: the dialog drops the toggle that showing the pref causes,
// so only a genuine user toggle reaches Prefs.
void verifyClickChangesPref(QCheckBox& check, tr::app::Prefs& prefs, tr_quark const key)
{
    auto keys = std::vector<tr_quark>{};
    auto const tag = prefs.observe_changes([&keys](tr_quark const changed) { keys.push_back(changed); });

    auto const was_checked = check.isChecked();
    check.click();
    QCOMPARE(check.isChecked(), !was_checked);

    QVERIFY(keys == std::vector<tr_quark>{ key });
    QCOMPARE(prefs.get<bool>(key), !was_checked);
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
        auto client = TestClient{ sandboxDir() };
        QVERIFY(client.session.is_local_filesystem());

        auto dialog = PrefsDialog{ client.session, client.prefs };
        verifyClickChangesPref(
            child<QCheckBox>(dialog, QStringLiteral("downloadDoneVerifyCheck")),
            client.prefs,
            TR_KEY_torrent_complete_verify_enabled);
    }

    // The "Automatically update weekly" checkbox drives blocklist_updates_enabled, which is
    // now a session-owned pref -- toggling it is how a client asks the session to
    // turn its periodic blocklist auto-update on or off.
    void toggling_auto_update_check_emits_prefs_changed()
    {
        auto client = TestClient{ sandboxDir() };
        QVERIFY(client.session.is_local_filesystem());

        auto dialog = PrefsDialog{ client.session, client.prefs };

        // the auto-update checkbox is only enabled while the blocklist is enabled
        if (auto& enable_check = child<QCheckBox>(dialog, QStringLiteral("blocklistCheck")); !enable_check.isChecked()) {
            enable_check.click();
        }

        auto& check = child<QCheckBox>(dialog, QStringLiteral("autoUpdateBlocklistCheck"));
        QVERIFY(check.isEnabled());
        verifyClickChangesPref(check, client.prefs, TR_KEY_blocklist_updates_enabled);
    }

    // e.g. set by `retransmission-remote --alt-speed-days 2,4`
    void days_that_the_menu_does_not_list_select_nothing()
    {
        auto client = TestClient{ sandboxDir() };
        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const& combo = child<QComboBox>(dialog, QStringLiteral("altSpeedLimitDaysCombo"));
        QCOMPARE(combo.currentData().toInt(), static_cast<int>(TR_SCHED_ALL));

        auto constexpr Days = TR_SCHED_MON | TR_SCHED_WED;
        client.prefs.set(TR_KEY_alt_speed_time_day, Days);
        QCOMPARE(combo.currentIndex(), -1);
        QCOMPARE(client.prefs.get<int>(TR_KEY_alt_speed_time_day), Days);
    }

    // Each list label stays hidden until the session reports its value.
    // stop() hides them again, because the next session hasn't reported yet.
    void list_labels_show_only_reported_info()
    {
        auto client = TestClient{ sandboxDir() };

        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const labels = std::array{
            &child<QLabel>(dialog, QStringLiteral("blocklistStatusLabel")),
            &child<QLabel>(dialog, QStringLiteral("blocklistDateLabel")),
            &child<QLabel>(dialog, QStringLiteral("defaultTrackersStatusLabel")),
            &child<QLabel>(dialog, QStringLiteral("defaultTrackersDateLabel")),
        };

        // isHidden(), not isVisible(): the dialog itself is never shown.
        auto const all_hidden = [&labels] {
            return std::ranges::all_of(labels, &QWidget::isHidden);
        };
        auto const none_hidden = [&labels] {
            return std::ranges::none_of(labels, &QWidget::isHidden);
        };
        QVERIFY(all_hidden());

        client.session.refresh_session_info();
        QVERIFY(QTest::qWaitFor(none_hidden, 10000));

        client.session.stop();
        QVERIFY(all_hidden());
    }

    // The stop ends the update unreported, so nothing else would end the box's wait.
    void a_stop_closes_the_blocklist_update_box()
    {
        auto server = MockRpcServer{ /*advertise_tr5=*/true };
        server.answer_nothing();
        auto client = TestClient{ sandboxDir(), &server };

        auto dialog = PrefsDialog{ client.session, client.prefs };
        if (auto& enable_check = child<QCheckBox>(dialog, QStringLiteral("blocklistCheck")); !enable_check.isChecked()) {
            enable_check.click();
        }
        child<QLineEdit>(dialog, QStringLiteral("blocklistEdit")).setText(QStringLiteral("https://example.com/blocklist"));
        auto& button = child<QPushButton>(dialog, QStringLiteral("updateBlocklistButton"));
        QVERIFY(button.isEnabled());
        button.click();
        auto const box = QPointer<QMessageBox>{ dialog.findChild<QMessageBox*>() };
        QVERIFY(!box.isNull());
        QVERIFY(box->isVisible());

        client.session.stop();
        QVERIFY(box.isNull() || !box->isVisible());
        QTRY_VERIFY(box.isNull());
    }

    // A port test's result stays with the dialog that ran it, since the port can change state.
    void opening_the_dialog_forgets_the_last_port_test()
    {
        using Status = tr::app::Session::PortStatus;

        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        auto& session = client.session;

        session.test_port();
        QCOMPARE(session.port_status(TR_AF_INET), Status::Checking);

        auto dialog = PrefsDialog{ session, client.prefs };
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(QTest::qWaitFor([&session] { return !session.port_test_pending(); }, 10000));
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(drainReplies(session));
    }

    // The mock daemon, like one older than 3.00, never names its type, so its stop fires no `type_changed`.
    void the_web_client_button_follows_a_stop()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const& web_client_button = child<QPushButton>(dialog, QStringLiteral("openWebClientButton"));

        QVERIFY(drainReplies(client.session));
        QVERIFY(web_client_button.isEnabled()); // the daemon's own

        client.session.stop();
        QVERIFY(!web_client_button.isEnabled());
    }

    // A remote session's paths are typed, but the watch dir is this machine's, so it keeps its picker.
    void a_remote_sessions_paths_are_typed_but_the_watch_dir_is_browsed()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        QVERIFY(!client.session.is_local_filesystem());

        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const& download_dir_stack = child<QStackedWidget>(dialog, QStringLiteral("downloadDirStack"));
        QCOMPARE(download_dir_stack.currentWidget()->objectName(), QStringLiteral("downloadDirEdit"));
        QVERIFY(!child<PathButton>(dialog, QStringLiteral("watchDirButton")).isHidden());

        QVERIFY(drainReplies(client.session));
    }

    // A folder picked for the session's download dir would go to the next session, which may be
    // on another machine, so its picker closes when the session stops. The watch dir is this
    // machine's, so its picker stays.
    void a_session_paths_picker_closes_when_the_session_stops()
    {
        auto client = TestClient{ sandboxDir() };
        QVERIFY(client.session.is_local_filesystem());
        client.prefs.set(TR_KEY_watch_dir_enabled, true); // which enables the watch dir's button

        auto dialog = PrefsDialog{ client.session, client.prefs };
        child<PathButton>(dialog, QStringLiteral("downloadDirButton")).click();
        auto const download_dir_picker = QPointer<QFileDialog>{ dialog.findChild<QFileDialog*>() };
        QVERIFY(!download_dir_picker.isNull());
        child<PathButton>(dialog, QStringLiteral("watchDirButton")).click();
        QCOMPARE(dialog.findChildren<QFileDialog*>().size(), 2);

        client.session.stop();

        QTRY_VERIFY(download_dir_picker.isNull());
        QCOMPARE(dialog.findChildren<QFileDialog*>().size(), 1);
    }

    // A widget that a checkbox enables must follow that checkbox's pref, both
    // when the dialog opens and when the user toggles the box.
    void checkbox_dependents_follow_their_pref()
    {
        auto client = TestClient{ sandboxDir() };
        client.prefs.set(TR_KEY_speed_limit_up_enabled, false);
        client.prefs.set(TR_KEY_watch_dir_enabled, false);
        client.prefs.set(TR_KEY_show_notification_area_icon, false);
        client.prefs.set(TR_KEY_default_trackers_url_enabled, false);

        auto dialog = PrefsDialog{ client.session, client.prefs };

        auto constexpr Pairs = std::array{
            std::pair{ "uploadSpeedLimitCheck", "uploadSpeedLimitSpin" },
            std::pair{ "watchDirCheck", "watchDirButton" },
            std::pair{ "defaultTrackersUrlCheck", "defaultTrackersUrlEdit" },
        };
        for (auto const& [check_name, dependent_name] : Pairs) {
            auto& check = child<QCheckBox>(dialog, QString::fromUtf8(check_name));
            auto const& dependent = child<QWidget>(dialog, QString::fromUtf8(dependent_name));
            QVERIFY(!check.isChecked());
            QVERIFY(!dependent.isEnabled());

            check.click();
            QVERIFY(dependent.isEnabled());
        }

        // starting minimized is starting as a tray icon alone, so both are offered only where a tray exists
        auto& tray_check = child<QCheckBox>(dialog, QStringLiteral("showTrayIconCheck"));
        auto const& minimized_check = child<QWidget>(dialog, QStringLiteral("startMinimizedCheck"));
        if (QSystemTrayIcon::isSystemTrayAvailable()) {
            QVERIFY(!minimized_check.isEnabled());
            tray_check.click();
            QVERIFY(minimized_check.isEnabled());
        } else {
            QVERIFY(!tray_check.isVisibleTo(&dialog));
            QVERIFY(!minimized_check.isVisibleTo(&dialog));
        }
    }

    // An open dialog shows a pref that changes elsewhere, e.g. from the main window's menus.
    void speed_tab_follows_prefs_changed_elsewhere()
    {
        auto client = TestClient{ sandboxDir() };
        // after the start, which reads back the session's own values
        client.prefs.set(TR_KEY_speed_limit_down_enabled, false);
        client.prefs.set(TR_KEY_speed_limit_down, 100);

        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const& check = child<QCheckBox>(dialog, QStringLiteral("downloadSpeedLimitCheck"));
        auto const& spin = child<QSpinBox>(dialog, QStringLiteral("downloadSpeedLimitSpin"));
        QCOMPARE(spin.value(), 100);
        QVERIFY(!spin.isEnabled());

        client.prefs.set(TR_KEY_speed_limit_down, 250);
        client.prefs.set(TR_KEY_speed_limit_down_enabled, true);

        QCOMPARE(spin.value(), 250);
        QVERIFY(check.isChecked());
        QVERIFY(spin.isEnabled());
    }

    // A spin sends its value once the user stops changing it, not at each arrow step.
    void a_speed_limit_spin_commits_once_it_settles()
    {
        auto client = TestClient{ sandboxDir() };
        client.prefs.set(TR_KEY_alt_speed_up, 100); // after the start, which reads back the session's own value

        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto& spin = child<QSpinBox>(dialog, QStringLiteral("altUploadSpeedLimitSpin"));
        spin.stepUp();
        spin.stepUp();
        QCOMPARE(client.prefs.get<int>(TR_KEY_alt_speed_up), 100);

        QTRY_COMPARE(client.prefs.get<int>(TR_KEY_alt_speed_up), 110);
    }

    // A typed path is one edit, made when its editing finishes.
    // Until then, a change made elsewhere leaves the user's text alone.
    void a_typed_path_commits_when_its_editing_finishes()
    {
        auto client = TestClient{ sandboxDir() };
        auto& prefs = client.prefs;
        // after the start, which reads back the session's own values
        prefs.set(TR_KEY_incomplete_dir_enabled, true);
        prefs.set(TR_KEY_incomplete_dir, QStringLiteral("/old"));

        auto dialog = PrefsDialog{ client.session, prefs };
        auto& edit = child<QLineEdit>(dialog, QStringLiteral("incompleteDirEdit"));
        QCOMPARE(edit.text(), QStringLiteral("/old"));

        edit.selectAll();
        QTest::keyClicks(&edit, QStringLiteral("/typed"));
        QCOMPARE(prefs.get<QString>(TR_KEY_incomplete_dir), QStringLiteral("/old"));

        prefs.set(TR_KEY_incomplete_dir, QStringLiteral("/elsewhere"));
        QCOMPARE(edit.text(), QStringLiteral("/typed"));

        QTest::keyClick(&edit, Qt::Key_Return);
        QCOMPARE(prefs.get<QString>(TR_KEY_incomplete_dir), QStringLiteral("/typed"));
    }

    // Deleting the dialog while it has focus, as ~MainWindow does on a Qt5 quit,
    // takes focus from it during teardown. The focus-out handlers that save
    // prefs must run while the dialog's members are still alive.
    void deleting_focused_dialog_is_safe()
    {
        auto client = TestClient{ sandboxDir() };
        client.prefs.set(TR_KEY_alt_speed_time_enabled, true); // after the start, which reads back the session's own value

        auto dialog = std::make_unique<PrefsDialog>(client.session, client.prefs);
        dialog->show();
        dialog->activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(dialog.get()));

        // a time edit saves its pref whenever it loses focus
        auto& time_edit = child<QTimeEdit>(*dialog, QStringLiteral("altSpeedLimitStartTimeEdit"));
        auto& tabs = child<QTabWidget>(*dialog, QStringLiteral("tabs"));
        for (int i = 0; i < tabs.count(); ++i) {
            if (tabs.widget(i)->isAncestorOf(&time_edit)) {
                tabs.setCurrentIndex(i);
            }
        }
        time_edit.setFocus();
        QTRY_VERIFY(time_edit.hasFocus());

        dialog.reset();
    }

    // Out-of-range remote timestamps must hide the date label rather than overflowing or rendering an empty date.
    void out_of_range_list_date_hides_date_label()
    {
        auto client = TestClient{ sandboxDir() };
        auto dialog = PrefsDialog{ client.session, client.prefs };
        auto const& date_label = child<QLabel>(dialog, QStringLiteral("defaultTrackersDateLabel"));

        auto settings = tr_variant::Map{ 1U };
        settings.insert_or_assign(TR_KEY_default_trackers_date, std::numeric_limits<int64_t>::max());
        client.session.import_session_settings(settings);
        QVERIFY(date_label.isHidden());

        settings.insert_or_assign(TR_KEY_default_trackers_date, int64_t{ 1700000000 });
        client.session.import_session_settings(settings);
        QVERIFY(!date_label.isHidden());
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
