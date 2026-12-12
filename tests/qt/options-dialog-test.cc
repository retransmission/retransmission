// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

// Required by libtransmission public headers in this test TU.
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
//#define __TRANSMISSION__ // for libtransmission/net.h (via rpc-test-fixtures.h)

#include <algorithm>
#include <cstdint>
#include <ctime>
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
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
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

#include "FreeSpaceLabel.h"
#include "OptionsDialog.h"
#include "PathButton.h"
#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include "Toolkit.h"
#include "VariantHelpers.h"
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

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

// Point prefs at a remote RPC server on the loopback `port` with `DownloadDir` as its folder.
// The session stays "remote" (no server-provided local session id), so the dialog shows the combo.
void setRemoteDownloadPrefs(tr::app::Prefs& prefs, std::uint16_t const port)
{
    setRemotePrefs(prefs, port);
    prefs.set(TR_KEY_download_dir, DownloadDir);
}

// The dialog as the app opens it for `Magnet`: `request_add()` hands `torrent_add_prompt` the torrent and the choices to start with.
[[nodiscard]] std::unique_ptr<OptionsDialog> promptToAdd(tr::app::Session& session, tr::app::AddOptions options = {})
{
    auto dialog = std::unique_ptr<OptionsDialog>{};
    auto const tag = session.torrent_add_prompt.connect_scoped(
        [&dialog, &session](tr::app::AddData const& add, tr::app::AddOptions const& preset) {
            dialog = std::make_unique<OptionsDialog>(session, add, preset);
        });
    session.request_add(tr::app::AddData{ Magnet.toStdString() }, tr::app::Session::AddPrompt::Always, std::move(options));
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
        return { QStringLiteral("/data/movies"), QStringLiteral("/data/music"), QStringLiteral("/data/books") };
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

        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        setRecentPaths(session, recents);
        QVERIFY(!session.is_local_filesystem());

        auto const dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto* const stack = dialog->findChild<QStackedWidget*>(QStringLiteral("destinationStack"));
        auto* const combo = dialog->findChild<QComboBox*>(QStringLiteral("destinationCombo"));
        QVERIFY(stack != nullptr);
        QVERIFY(combo != nullptr);
        if (combo == nullptr) {
            return;
        }

        // remote sessions show the editable combo, not the path button
        QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(combo));
        QVERIFY(combo->isEditable());

        // the combo is seeded with the recent paths and the current download dir
        QCOMPARE(combo->count(), static_cast<int>(recents.size()));
        for (auto i = 0U; i < recents.size(); ++i) {
            QCOMPARE(combo->itemText(static_cast<int>(i)), recents.at(i));
        }
        QCOMPARE(combo->currentText(), DownloadDir);
    }

    // A server without the recent-paths feature reports an empty list; the combo
    // is then empty but still type-able.
    void remote_session_without_recents_keeps_combo_editable()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        setRecentPaths(session, std::vector<QString>{});
        QVERIFY(!session.is_local_filesystem());

        auto const dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto* const combo = dialog->findChild<QComboBox*>(QStringLiteral("destinationCombo"));
        QVERIFY(combo != nullptr);
        QCOMPARE(combo->count(), 0);
        QVERIFY(combo->isEditable());
        QCOMPARE(combo->currentText(), DownloadDir);
    }

    // e.g. a torrent the user asked to add paused
    void preset_options_set_the_widgets()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());
        prefs.set(TR_KEY_start_added_torrents, true);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto preset = tr::app::AddOptions{};
        preset.download_dir = "/data/preset";
        preset.paused = true;
        preset.bandwidth_priority = TR_PRI_HIGH;
        auto const dialog = promptToAdd(session, preset);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto* const combo = dialog->findChild<QComboBox*>(QStringLiteral("destinationCombo"));
        auto* const start = dialog->findChild<QCheckBox*>(QStringLiteral("startCheck"));
        auto* const priority = dialog->findChild<QComboBox*>(QStringLiteral("priorityCombo"));
        QVERIFY(combo != nullptr && start != nullptr && priority != nullptr);
        if (combo == nullptr || start == nullptr || priority == nullptr) {
            return;
        }

        QCOMPARE(combo->currentText(), QStringLiteral("/data/preset"));
        QVERIFY(!start->isChecked());
        QCOMPARE(priority->currentData().toInt(), static_cast<int>(TR_PRI_HIGH));
    }

    // The dialog can open before the session's type is known. Once the session turns out
    // to be on this machine, the folder button takes over the destination, and the add goes there.
    void a_session_found_local_keeps_the_destination()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = TypedSession{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        QVERIFY(!session.is_local_filesystem());

        auto dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        session.set_session_type(tr::app::Session::Type::Local);

        auto const* const stack = dialog->findChild<QStackedWidget*>(QStringLiteral("destinationStack"));
        auto* const button = dialog->findChild<PathButton*>(QStringLiteral("destinationButton"));
        auto* const buttons = dialog->findChild<QDialogButtonBox*>(QStringLiteral("dialogButtons"));
        QVERIFY(stack != nullptr && button != nullptr && buttons != nullptr);
        if (stack == nullptr || button == nullptr || buttons == nullptr) {
            return;
        }

        auto const expected_dir = QDir::toNativeSeparators(DownloadDir);
        QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(button));
        QCOMPARE(button->path(), expected_dir);

        auto const watched = QPointer<OptionsDialog>{ dialog.get() };
        buttons->button(QDialogButtonBox::Open)->click();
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

        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        setRecentPaths(session, recents);
        QVERIFY(session.is_local_filesystem());

        auto const dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto* const stack = dialog->findChild<QStackedWidget*>(QStringLiteral("destinationStack"));
        auto* const button = dialog->findChild<PathButton*>(QStringLiteral("destinationButton"));
        QVERIFY(stack != nullptr);
        QVERIFY(button != nullptr);

        // local sessions show the path button, not the combo
        QCOMPARE(stack->currentWidget(), static_cast<QWidget*>(button));
        QCOMPARE(button->path(), QDir::toNativeSeparators(dl_dir));

        auto* const menu = button->menu();
        QVERIFY(menu != nullptr);

        // one action per recent path, then a separator, then "Other…"
        auto const actions = menu->actions();
        QCOMPARE(actions.size(), static_cast<int>(recents.size()) + 2);
        // PathButton normalizes paths to native separators, so do the same here.
        for (auto i = 0U; i < recents.size(); ++i) {
            QCOMPARE(actions.at(static_cast<int>(i))->toolTip(), QDir::toNativeSeparators(recents.at(i)));
        }
        QVERIFY(actions.at(static_cast<int>(recents.size()))->isSeparator());
    }

    // With an empty recents list the path button has no menu and behaves like a
    // plain chooser.
    void local_session_without_recents_has_no_menu()
    {
        auto const dl_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("downloads"));
        QVERIFY(QDir{}.mkpath(dl_dir));

        auto prefs = tr::app::Prefs{};
        writeQuietSettings(sandboxDir(), dl_dir);

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();
        setRecentPaths(session, std::vector<QString>{});
        QVERIFY(session.is_local_filesystem());

        auto const dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }

        auto* const button = dialog->findChild<PathButton*>(QStringLiteral("destinationButton"));
        QVERIFY(button != nullptr);
        if (button == nullptr) {
            return;
        }
        QVERIFY(button->menu() == nullptr);
        QCOMPARE(button->path(), QDir::toNativeSeparators(dl_dir));
    }

    // A source the user names in the dialog gets the same duplicate check as the one it opened with.
    void a_listed_source_empties_the_dialog()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto row = tr_variant::Map{ 3U };
        row.try_emplace(TR_KEY_id, 1);
        row.try_emplace(TR_KEY_hash_string, ListedHash.toStdString());
        row.try_emplace(TR_KEY_name, std::string_view{ "listed" });
        auto rows = tr_variant::Vector{};
        rows.emplace_back(std::move(row));
        auto args = tr_variant::Map{ 1U };
        args.try_emplace(TR_KEY_torrents, std::move(rows));
        session.torrents().update(args, tr::app::TorrentList::Coverage::Partial, std::time(nullptr));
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

        auto* const edit = dialog->findChild<QLineEdit*>(QStringLiteral("sourceEdit"));
        QVERIFY(edit != nullptr);
        if (edit == nullptr) {
            return;
        }

        edit->setText(QStringLiteral("magnet:?xt=urn:btih:%1").arg(ListedHash));
        emit edit->editingFinished();

        QVERIFY(edit->text().isEmpty());
        QTRY_COMPARE(duplicates, QStringList{ ListedHash });
    }

    // Open URL's dialog for an empty clipboard: Open waits for a source to be typed,
    // and only a file source can go to the trash.
    void open_waits_for_a_source()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto dialog = std::unique_ptr<OptionsDialog>{};
        auto const tag = session.torrent_add_prompt.connect_scoped(
            [&dialog, &session](tr::app::AddData const& add, tr::app::AddOptions const& preset) {
                dialog = std::make_unique<OptionsDialog>(session, add, preset);
            });
        session.request_add(tr::app::AddData{}, tr::app::Session::AddPrompt::Always);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto* const edit = dialog->findChild<QLineEdit*>(QStringLiteral("sourceEdit"));
        auto const* const buttons = dialog->findChild<QDialogButtonBox*>(QStringLiteral("dialogButtons"));
        auto const* const trash = dialog->findChild<QCheckBox*>(QStringLiteral("trashCheck"));
        QVERIFY(edit != nullptr && buttons != nullptr && trash != nullptr);
        if (edit == nullptr || buttons == nullptr || trash == nullptr) {
            return;
        }

        auto const* const open = buttons->button(QDialogButtonBox::Open);
        QVERIFY(!open->isEnabled());
        QVERIFY(!trash->isEnabled());

        edit->setText(Magnet);
        emit edit->textEdited(Magnet);
        QVERIFY(open->isEnabled());

        edit->clear();
        emit edit->textEdited({});
        QVERIFY(!open->isEnabled());

        edit->setText(Magnet);
        emit edit->editingFinished();
        QVERIFY(open->isEnabled());
        QVERIFY(!trash->isEnabled());
    }

    // The destination is a folder of this session, so a switch to another session closes the dialog.
    void the_dialog_closes_when_its_session_stops()
    {
        auto server = MockRpcServer{};

        auto prefs = tr::app::Prefs{};
        setRemoteDownloadPrefs(prefs, server.port());

        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        session.restart();

        auto dialog = promptToAdd(session);
        QVERIFY(dialog != nullptr);
        if (dialog == nullptr) {
            return;
        }
        QVERIFY(drainFreeSpace(*dialog));

        auto const watched = QPointer<OptionsDialog>{ dialog.release() }; // closing deletes the dialog
        session.stop();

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
