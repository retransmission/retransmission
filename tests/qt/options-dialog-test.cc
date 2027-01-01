// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSize>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QTest>

#include <libtransmission/transmission.h>
#include <libtransmission/api-compat.h>
#include <libtransmission/quark.h>
#include <libtransmission/serializer.h>
#include <libtransmission/variant.h>

#include <libtransmission-app/add-data.h>
#include <libtransmission-app/torrent-list.h>

#include "FileTreeView.h"
#include "FreeSpaceLabel.h"
#include "OptionsDialog.h"
#include "PathButton.h"
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include "VariantHelpers.h"
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{
auto const Magnet = QStringLiteral("magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567");
auto const ListedHash = QStringLiteral("89abcdef0123456789abcdef0123456789abcdef");
auto const DownloadDir = QStringLiteral("/data/downloads");

// a tr::app::Session whose type the test sets, as a live session learns it from the server
class TypedSession : public tr::app::Session
{
public:
    using tr::app::Session::Session;
    using tr::app::Session::set_session_type;
};

// The dialog as the app opens it for `add`: `request_add()` hands `torrent_add_prompt` the torrent and the choices to start with.
[[nodiscard]] std::unique_ptr<OptionsDialog> promptToAdd(
    tr::app::Session& session,
    tr::app::AddOptions options = {},
    tr::app::AddData add = tr::app::AddData{ Magnet.toStdString() })
{
    auto dialog = std::unique_ptr<OptionsDialog>{};
    auto const tag = session.torrent_add_prompt.connect_scoped(
        [&dialog, &session](tr::app::AddData const& add, tr::app::AddOptions const& preset) {
            dialog = std::make_unique<OptionsDialog>(session, add, preset);
        });
    session.request_add(std::move(add), tr::app::Session::AddPrompt::Always, std::move(options));
    return dialog;
}

// The session's recent download folders, as its `session_get` reply reports them.
void setRecentPaths(tr::app::Session& session, std::vector<QString> const& paths)
{
    auto settings = tr_variant::Map{ 1U };
    settings.try_emplace(TR_KEY_recent_download_paths, tr::serializer::to_variant(paths));
    session.import_session_settings(settings);
}

// Building the dialog sends FreeSpaceLabel's free-space request. Waits until the
// answer replaces the label's "Calculating…" placeholder, so no reply is still
// in flight when the test tears down.
[[nodiscard]] bool drainFreeSpace(OptionsDialog const& dialog)
{
    auto const* const label = dialog.findChild<FreeSpaceLabel*>();
    if (label == nullptr) {
        return false;
    }

    auto const placeholder = label->text();
    return QTest::qWaitFor([label, placeholder] { return label->text() != placeholder; }, 10000);
}

class OptionsDialogTest
    : public QObject
    , SandboxedTest
{
    Q_OBJECT

    [[nodiscard]] static std::vector<QString> sampleRecents()
    {
        return { QStringLiteral("/data/movies"), QStringLiteral("/data/R&B"), QStringLiteral("/data/books") };
    }

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    // A remote session can't browse the server's filesystem, so the dialog
    // offers an editable combo box seeded with the server's recent paths.
    void remote_session_uses_editable_combo()
    {
        auto const recents = sampleRecents();

        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        client.prefs.set(TR_KEY_download_dir, DownloadDir);
        setRecentPaths(client.session, recents);
        QVERIFY(!client.session.is_local_filesystem());

        auto const dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        // remote sessions show the editable combo, not the path button
        auto& combo = child<QComboBox>(*dialog, QStringLiteral("destinationCombo"));
        QVERIFY(child<QStackedWidget>(*dialog, QStringLiteral("destinationStack")).currentWidget() == &combo);
        QVERIFY(combo.isEditable());

        // the combo is seeded with the recent paths and the current download dir
        QCOMPARE(combo.count(), static_cast<int>(recents.size()));
        for (auto i = 0U; i < recents.size(); ++i) {
            QCOMPARE(combo.itemText(static_cast<int>(i)), recents.at(i));
        }
        QCOMPARE(combo.currentText(), DownloadDir);

        // a typed folder stays as typed, even if it differs from a recent one only by case
        auto const typed = recents.front().toUpper();
        combo.setEditText(typed);
        QTest::keyClick(combo.lineEdit(), Qt::Key_Return);
        QCOMPARE(combo.currentText(), typed);
    }

    // A server without the recent-paths feature reports an empty list; the combo
    // is then empty but still type-able.
    void remote_session_without_recents_keeps_combo_editable()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        client.prefs.set(TR_KEY_download_dir, DownloadDir);
        setRecentPaths(client.session, std::vector<QString>{});
        QVERIFY(!client.session.is_local_filesystem());

        auto const dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto const& combo = child<QComboBox>(*dialog, QStringLiteral("destinationCombo"));
        QCOMPARE(combo.count(), 0);
        QVERIFY(combo.isEditable());
        QCOMPARE(combo.currentText(), DownloadDir);
    }

    // e.g. a torrent the user asked to add paused
    void preset_options_set_the_widgets()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        client.prefs.set(TR_KEY_start_added_torrents, true);

        auto preset = tr::app::AddOptions{};
        preset.download_dir = "/data/preset";
        preset.paused = true;
        preset.bandwidth_priority = TR_PRI_HIGH;
        auto const dialog = promptToAdd(client.session, preset);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        QCOMPARE(child<QComboBox>(*dialog, QStringLiteral("destinationCombo")).currentText(), QStringLiteral("/data/preset"));
        QVERIFY(!child<QCheckBox>(*dialog, QStringLiteral("startCheck")).isChecked());
        QCOMPARE(
            child<QComboBox>(*dialog, QStringLiteral("priorityCombo")).currentData().toInt(),
            static_cast<int>(TR_PRI_HIGH));
    }

    // The dialog can open before the session's type is known. Once the session turns out
    // to be on this machine, the folder button takes over the destination, and the add goes there.
    void a_session_found_local_keeps_the_destination()
    {
        auto server = OldDaemon{};
        auto client = TestClient<TypedSession>{ sandboxDir(), &server };
        client.prefs.set(TR_KEY_download_dir, DownloadDir);
        QVERIFY(!client.session.is_local_filesystem());

        auto dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        client.session.set_session_type(tr::app::Session::Type::Local);

        auto const expected_dir = QDir::toNativeSeparators(DownloadDir);
        auto const& button = child<PathButton>(*dialog, QStringLiteral("destinationButton"));
        QVERIFY(child<QStackedWidget>(*dialog, QStringLiteral("destinationStack")).currentWidget() == &button);
        QCOMPARE(button.path(), expected_dir);

        auto const watched = QPointer<OptionsDialog>{ dialog.get() };
        child<QDialogButtonBox>(*dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Open)->click();
        std::ignore = dialog.release(); // accepting deletes the dialog

        auto const added_to_the_destination = [&server, expected = expected_dir.toStdString()] {
            return std::ranges::any_of(server.request_bodies(), [&expected](std::string const& body) {
                auto var = tr_variant_serde::json().parse(body);
                if (!var) {
                    return false;
                }

                tr::api_compat::convert_incoming_data(*var);
                auto const* const map = var->get_if<tr_variant::Map>();
                if (map == nullptr ||
                    map->value_if<std::string_view>(TR_KEY_method) != tr_quark_get_string_view(TR_KEY_torrent_add)) {
                    return false;
                }

                auto const* const params = map->find_if<tr_variant::Map>(TR_KEY_params);
                return params != nullptr && params->value_if<std::string_view>(TR_KEY_download_dir) == expected;
            });
        };
        QVERIFY(QTest::qWaitFor(added_to_the_destination, 10000));
        QVERIFY(QTest::qWaitFor([&watched] { return watched.isNull(); }, 10000));
    }

    // A local session can browse the filesystem, so it shows the path button,
    // and the recent paths become a drop-down menu on that button.
    void local_session_uses_path_button_with_recents_menu()
    {
        auto const recents = sampleRecents();

        auto client = TestClient{ sandboxDir() };
        setRecentPaths(client.session, recents);
        QVERIFY(client.session.is_local_filesystem());

        auto const dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        // local sessions show the path button, not the combo
        auto const& button = child<PathButton>(*dialog, QStringLiteral("destinationButton"));
        QVERIFY(child<QStackedWidget>(*dialog, QStringLiteral("destinationStack")).currentWidget() == &button);
        QCOMPARE(button.path(), QDir::toNativeSeparators(client.download_dir));
        QCOMPARE(button.accessibleName(), QStringLiteral("downloads"));

        auto* const menu = button.menu();
        QVERIFY(menu != nullptr);

        // one action per recent path, then a separator, then "Other…"
        auto const actions = menu->actions();
        QCOMPARE(actions.size(), static_cast<int>(recents.size()) + 2);
        // PathButton normalizes paths to native separators, so do the same here.
        for (auto i = 0U; i < recents.size(); ++i) {
            QCOMPARE(actions.at(static_cast<int>(i))->toolTip(), QDir::toNativeSeparators(recents.at(i)));
        }
        QCOMPARE(actions.at(1)->text(), QDir::toNativeSeparators(QStringLiteral("/data/R&&B"))); // "&&" shows as "&"
        QVERIFY(actions.at(static_cast<int>(recents.size()))->isSeparator());
    }

    // With an empty recents list the path button has no menu and behaves like a
    // plain chooser.
    void local_session_without_recents_has_no_menu()
    {
        auto client = TestClient{ sandboxDir() };
        setRecentPaths(client.session, std::vector<QString>{});
        QVERIFY(client.session.is_local_filesystem());

        auto const dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto const& button = child<PathButton>(*dialog, QStringLiteral("destinationButton"));
        QVERIFY(button.menu() == nullptr);
        QCOMPARE(button.path(), QDir::toNativeSeparators(client.download_dir));
    }

    // A source the user names in the dialog gets the same duplicate check as the one it opened with.
    void a_listed_source_empties_the_dialog()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        auto& session = client.session;

        auto row = make_row(1, kv(TR_KEY_hash_string, ListedHash.toStdString()), kv(TR_KEY_name, std::string_view{ "listed" }));
        session.torrents().update(make_args(make_list(std::move(row))), tr::app::TorrentList::Coverage::Partial);
        QCOMPARE(session.torrents().size(), size_t{ 1U });

        auto duplicates = QStringList{};
        auto const tag = session.torrent_add_report.connect_scoped([&duplicates](tr::app::Session::AddReport const& report) {
            for (auto const& duplicate : report.duplicates) {
                duplicates << QString::fromStdString(duplicate.hash_string);
            }
        });

        auto const dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto& edit = child<QLineEdit>(*dialog, QStringLiteral("sourceEdit"));
        edit.clear();
        QTest::keyClicks(&edit, QStringLiteral("magnet:?xt=urn:btih:%1").arg(ListedHash));
        child<QDialogButtonBox>(*dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Open)->click();

        QVERIFY(edit.text().isEmpty());
        QTRY_COMPARE(duplicates, QStringList{ ListedHash });
    }

    // e.g. the user leaves the field to copy the rest of a link, or to click Cancel
    void leaving_the_field_keeps_half_a_link()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        auto reports = 0;
        auto const tag = client.session.torrent_add_report.connect_scoped(
            [&reports](tr::app::Session::AddReport const& /*report*/) { ++reports; });

        auto const dialog = promptToAdd(client.session, {}, tr::app::AddData{});
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto const text = QStringLiteral("magnet:?xt=urn:btih:0123");
        auto& edit = child<QLineEdit>(*dialog, QStringLiteral("sourceEdit"));
        QTest::keyClicks(&edit, text);
        emit edit.editingFinished();

        QVERIFY(drainReplies(client.session));
        QCOMPARE(edit.text(), text);
        QCOMPARE(reports, 0);
    }

    // Open URL's dialog for an empty clipboard: Open waits for a source to be typed,
    // and only a file source can go to the trash.
    void open_waits_for_a_source()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        auto const dialog = promptToAdd(client.session, {}, tr::app::AddData{});
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto& edit = child<QLineEdit>(*dialog, QStringLiteral("sourceEdit"));
        auto const& trash = child<QCheckBox>(*dialog, QStringLiteral("trashCheck"));
        auto const* const open = child<QDialogButtonBox>(*dialog, QStringLiteral("dialogButtons"))
                                     .button(QDialogButtonBox::Open);
        QVERIFY(!open->isEnabled());
        QVERIFY(!trash.isEnabled());

        edit.setText(Magnet);
        emit edit.textEdited(Magnet);
        QVERIFY(open->isEnabled());

        edit.clear();
        emit edit.textEdited({});
        QVERIFY(!open->isEnabled());

        edit.setText(Magnet);
        emit edit.editingFinished();
        QVERIFY(open->isEnabled());
        QVERIFY(!trash.isEnabled());
    }

    // the file list appears once a source is named
    void the_dialog_can_grow_once_it_lists_files()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        auto const path = QDir{ sandboxDir() }.filePath(QStringLiteral("one-byte.torrent"));
        auto file = QFile{ path };
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("d4:infod6:lengthi1e4:name3:foo12:piece lengthi16384e6:pieces20:01234567890123456789ee");
        file.close();

        auto const dialog = promptToAdd(client.session, {}, tr::app::AddData{});
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));
        dialog->show();
        QTRY_VERIFY(dialog->maximumHeight() < QWIDGETSIZE_MAX);

        auto& edit = child<QLineEdit>(*dialog, QStringLiteral("sourceEdit"));
        edit.setText(path);
        edit.clearFocus();
        emit edit.editingFinished();

        QTRY_VERIFY(child<FileTreeView>(*dialog, QStringLiteral("filesView")).isVisible());
        QCOMPARE(dialog->maximumSize(), QSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX));

        // Return on a blanked source drops its files
        dialog->activateWindow();
        edit.setFocus();
        QTRY_VERIFY(edit.hasFocus());
        edit.selectAll();
        QTest::keyClick(&edit, Qt::Key_Delete);
        QTest::keyClick(&edit, Qt::Key_Return);
        QTRY_VERIFY(!child<FileTreeView>(*dialog, QStringLiteral("filesView")).isVisible());
    }

    void cancelling_forgets_the_typed_source_data()
    {
        QTest::addColumn<bool>("with_mouse");
        QTest::newRow("Escape") << false;
        QTest::newRow("a click on Cancel") << true;
    }

    void cancelling_forgets_the_typed_source()
    {
        QFETCH(bool const, with_mouse);

        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        auto report_count = 0;
        auto const tag = client.session.torrent_add_report.connect_scoped([&report_count](auto const&) { ++report_count; });

        auto dialog = promptToAdd(client.session, {}, tr::app::AddData{});
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto& edit = child<QLineEdit>(*dialog, QStringLiteral("sourceEdit"));
        auto* const cancel = child<QDialogButtonBox>(*dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Cancel);
        auto const watched = QPointer<OptionsDialog>{ dialog.release() }; // closing deletes the dialog
        watched->show();
        watched->activateWindow();
        edit.setFocus();
        QTRY_VERIFY(edit.hasFocus());
        QTest::keyClicks(&edit, QStringLiteral("not a torrent"));

        if (with_mouse) {
            QTest::mouseClick(cancel, Qt::LeftButton);
        } else {
            QTest::keyClick(&edit, Qt::Key_Escape);
        }

        QTRY_VERIFY(watched.isNull());
        QTest::qWait(1); // a report waits for the UI loop's next turn
        QCOMPARE(report_count, 0);
    }

    // The destination is a folder of this session, so a switch to another session closes the dialog.
    void the_dialog_closes_when_its_session_stops()
    {
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        auto dialog = promptToAdd(client.session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto const watched = QPointer<OptionsDialog>{ dialog.release() }; // closing deletes the dialog
        client.session.stop();

        QVERIFY(QTest::qWaitFor([&watched] { return watched.isNull(); }, 10000));
    }
};
} // namespace

int main(int argc, char** argv)
{
    auto const app = QApplication{ argc, argv };

    auto test = OptionsDialogTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "options-dialog-test.moc"
