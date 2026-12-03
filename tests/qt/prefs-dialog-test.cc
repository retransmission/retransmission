// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QString>
#include <QTabWidget>
#include <QTest>
#include <QTimeEdit>

#include <libtransmission/transmission.h>
#include <libtransmission/quark.h>
#include <libtransmission/variant.h>

#include "FreeSpaceLabel.h"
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
void setLocalPrefs(Prefs& prefs, QString const& dl_dir)
{
    prefs.set(TR_KEY_remote_session_enabled, false);
    prefs.set(TR_KEY_download_dir, dl_dir);
}

// Keep an in-process session off the network so the test stays fast and
// deterministic (mirrors the libtransmission session fixture defaults).
void writeQuietSettings(QString const& config_dir)
{
    auto settings = tr::Settings{};
    settings.insert_or_assign(TR_KEY_dht_enabled, false);
    settings.insert_or_assign(TR_KEY_lpd_enabled, false);
    settings.insert_or_assign(TR_KEY_pex_enabled, false);
    settings.insert_or_assign(TR_KEY_port_forwarding_enabled, false);
    settings.insert_or_assign(TR_KEY_utp_enabled, false);

    tr::settings::save(tr_sessionGetSettingsFilename(config_dir.toStdString()), settings);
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

// Building the dialog kicks off FreeSpaceLabel's async free-space request, which
// runs on a tr::app::RpcQueue. That queue keeps a reference to itself until it
// finishes, so it must run to completion before teardown or the never-finished
// queue leaks under LSan. A successful reply replaces the label's "Calculating…"
// placeholder, proving the queue reached its final step and released itself.
[[nodiscard]] bool drainFreeSpace(PrefsDialog& dialog)
{
    auto* const label = dialog.findChild<FreeSpaceLabel*>();
    if (label == nullptr) {
        return false;
    }

    auto const placeholder = label->text();
    return waitUntil([label, placeholder] { return label->text() != placeholder; });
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
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);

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
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);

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

    // Each list label stays hidden until the session reports its value.
    // stop() hides them again, because the next session hasn't reported yet.
    void list_labels_show_only_reported_info()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto const labels = std::array{
            dialog.findChild<QLabel*>(QStringLiteral("blocklistStatusLabel")),
            dialog.findChild<QLabel*>(QStringLiteral("blocklistDateLabel")),
            dialog.findChild<QLabel*>(QStringLiteral("defaultTrackersStatusLabel")),
            dialog.findChild<QLabel*>(QStringLiteral("defaultTrackersDateLabel")),
        };
        auto const is_missing = [](QLabel const* const label) {
            return label == nullptr;
        };
        QVERIFY(std::ranges::none_of(labels, is_missing));
        if (std::ranges::any_of(labels, is_missing)) {
            return;
        }

        // isHidden(), not isVisible(): the dialog itself is never shown.
        auto const all_hidden = [&labels] {
            return std::ranges::all_of(labels, &QWidget::isHidden);
        };
        auto const none_hidden = [&labels] {
            return std::ranges::none_of(labels, &QWidget::isHidden);
        };
        QVERIFY(all_hidden());

        session.refresh_session_info();
        QVERIFY(waitUntil(none_hidden));

        session.stop();
        QVERIFY(all_hidden());
    }

    // The tracker list's controls need a URL to download the list from.
    void default_trackers_controls_follow_the_url()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto* const url_edit = dialog.findChild<QLineEdit*>(QStringLiteral("defaultTrackersUrlEdit"));
        auto const* const update_button = dialog.findChild<QPushButton*>(QStringLiteral("updateDefaultTrackersButton"));
        auto const* const auto_update_check = dialog.findChild<QCheckBox*>(QStringLiteral("autoUpdateDefaultTrackersCheck"));
        QVERIFY(url_edit != nullptr);
        QVERIFY(update_button != nullptr);
        QVERIFY(auto_update_check != nullptr);
        if (url_edit == nullptr || update_button == nullptr || auto_update_check == nullptr) {
            return;
        }

        QVERIFY(url_edit->text().isEmpty());
        QVERIFY(!update_button->isEnabled());
        QVERIFY(!auto_update_check->isEnabled());

        auto const url = QStringLiteral("https://example.com/trackers.txt");
        QTest::keyClicks(url_edit, url);
        QTest::keyClick(url_edit, Qt::Key_Return);

        QCOMPARE(prefs.get<QString>(TR_KEY_default_trackers_url), url);
        QVERIFY(update_button->isEnabled());
        QVERIFY(auto_update_check->isEnabled());
    }

    // A port test's result stays with the dialog that ran it, since the port can change state.
    void opening_the_dialog_forgets_the_last_port_test()
    {
        using Status = tr::app::Session::PortStatus;

        auto server = MockRpcServer{};

        auto prefs = Prefs{};
        prefs.set(TR_KEY_remote_session_enabled, true);
        prefs.set(TR_KEY_remote_session_host, QStringLiteral("127.0.0.1"));
        prefs.set(TR_KEY_remote_session_port, static_cast<int>(server.port()));

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        session.test_port();
        QCOMPARE(session.port_status(TR_AF_INET), Status::Checking);

        auto dialog = PrefsDialog{ session, prefs };
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        QVERIFY(waitUntil([&session] { return !session.port_test_pending(); }));
        QCOMPARE(session.port_status(TR_AF_INET), Status::Unknown);

        // Sent last, so its reply lands last: the free-space request, which
        // this server answers without a size, has finished too. See drainFreeSpace().
        auto done = false;
        session.send(TR_KEY_session_stats, {}, [&done](auto const& /*response*/) { done = true; });
        QVERIFY(waitUntil([&done] { return done; }));
    }

    // A widget that a checkbox enables must follow that checkbox's pref, both
    // when the dialog opens and when the user toggles the box.
    void checkbox_dependents_follow_their_pref()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = Prefs{};
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);
        prefs.set(TR_KEY_speed_limit_up_enabled, false);
        prefs.set(TR_KEY_watch_dir_enabled, false);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

        auto dialog = PrefsDialog{ session, prefs };
        QVERIFY(drainFreeSpace(dialog));

        auto constexpr Pairs = std::array{
            std::pair{ "uploadSpeedLimitCheck", "uploadSpeedLimitSpin" },
            std::pair{ "watchDirCheck", "watchDirStack" },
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
        writeQuietSettings(sandboxDir());
        setLocalPrefs(prefs, dl_dir);
        prefs.set(TR_KEY_alt_speed_time_enabled, true);

        auto rpc = RpcClient{};
        auto session = Session{ sandboxDir(), prefs, rpc };
        session.restart();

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
