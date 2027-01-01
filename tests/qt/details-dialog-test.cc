// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <cstdint> // int64_t
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QAbstractItemModel>
#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QAccessible>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QItemSelectionModel>
#include <QLineEdit>
#include <QMessageBox>
#include <QObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QTemporaryDir>
#include <QTabWidget>
#include <QTest>
#include <QTreeWidget>
#include <QWidget>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <libtransmission-app/peer-list.h>
#include <libtransmission-app/torrent-list.h>

#include "DetailsDialog.h"
#include "FileTreeModel.h"
#include "FileTreeView.h"
#include <libtransmission-app/prefs.h>
#include "Toolkit.h"
#include <libtransmission-app/session.h>
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{
class DetailsDialogTest
    : public QObject
    , BasicTest
{
    Q_OBJECT

private slots:
    void theOptionsTabTakesNoEditsWhileItShowsNoTorrent();
    void pickingARatioLimitShowsItsSpinAtOnce();
    void closingWithARenameOpenLeavesTheFileTreeAlone();
    void aTrackerDialogKeepsItsTextWhileItsTorrentIsNotListed();
    void deletingTheDialogWhileASpinHasFocusReachesNoHandler();
    void deletingTheDialogDetachesTrackerModelBeforeHiding();
    void aStopReportsNoTrackerRemovalItCutShort();
    void aStopDropsTheTextTypedIntoASpin();
    void switchingTorrentsDropsTheTextTypedIntoASpin_data();
    void switchingTorrentsDropsTheTextTypedIntoASpin();
    void switchingTorrentsRedrawsAComboThatHasFocus();
    void anotherClientsEditReachesAWidgetThatHasFocus();
    void aRefreshLeavesTypedTextAlone();
    void aRefusedEditRevertsTheControlThatMadeIt();
    void passingThroughARoundedSpinSendsNothing();
    void abandoningIntermediateInputInAMixedSpinSendsNothing();
    void aStepOrAnAccessibleValueInAMixedSpinIsSent();
    void aStopDropsTheTextTypedIntoTheLabelsField();
    void aPeersClientAndEncryptionFollowTheSession();

private:
    // a session that is never started, whose list holds torrent 1
    struct Client {
        Client()
            : prefs{ dir.path().toStdString() }
            , session{ dir.path().toStdString(), prefs, toolkit }
        {
            using namespace std::literals;
            session.torrents().update(
                make_args(make_list(make_row(
                    1,
                    kv(TR_KEY_name, "alpha"sv),
                    kv(TR_KEY_hash_string, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"sv),
                    kv(TR_KEY_seed_ratio_mode, int64_t{ TR_RATIOLIMIT_GLOBAL }),
                    kv(TR_KEY_tracker_list, ""sv),
                    kv(TR_KEY_files, make_list(make_file_row("alpha/one", 10)))))),
                tr::app::TorrentList::Coverage::Partial);
        }

        QTemporaryDir dir;
        tr::app::Prefs prefs;
        QtToolkit toolkit;
        tr::app::Session session;

        // merges into torrent `id`'s row
        template<typename... KeyValues>
        void update(tr_torrent_id_t const id, KeyValues&&... key_values)
        {
            session.torrents().update(
                make_args(make_list(make_row(id, std::forward<KeyValues>(key_values)...))),
                tr::app::TorrentList::Coverage::Partial);
        }
    };

    static void showOptionsTab(DetailsDialog& dialog)
    {
        child<QTabWidget>(dialog, QStringLiteral("tabs"))
            .setCurrentWidget(&child<QWidget>(dialog, QStringLiteral("optionsTab")));
        dialog.show();
        dialog.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&dialog));
    }
};

// e.g. once the main window's selection is empty
void DetailsDialogTest::theOptionsTabTakesNoEditsWhileItShowsNoTorrent()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    auto const& tab = child<QWidget>(dialog, QStringLiteral("optionsTab"));

    dialog.setIds({ 1 });
    QVERIFY(tab.isEnabled());

    dialog.setIds({});
    QVERIFY(!tab.isEnabled());
}

// before the session answers the edit, which refreshes the tab
void DetailsDialogTest::pickingARatioLimitShowsItsSpinAtOnce()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    auto& combo = child<QComboBox>(dialog, QStringLiteral("ratioCombo"));
    auto const& spin = child<QWidget>(dialog, QStringLiteral("ratioSpin"));

    dialog.setIds({ 1 });
    QVERIFY(spin.isHidden());

    combo.setCurrentIndex(combo.findData(TR_RATIOLIMIT_SINGLE));
    QVERIFY(!spin.isHidden());

    combo.setCurrentIndex(combo.findData(TR_RATIOLIMIT_UNLIMITED));
    QVERIFY(spin.isHidden());
}

// e.g. once the peer's extended handshake names its client
void DetailsDialogTest::aPeersClientAndEncryptionFollowTheSession()
{
    using namespace std::literals;

    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto const update_peer = [&client](std::string_view const client_name, bool const is_encrypted) {
        auto peer = tr_variant::Map{ 4U };
        peer.try_emplace(TR_KEY_address, "10.0.0.1"sv);
        peer.try_emplace(TR_KEY_port, int64_t{ 51413 });
        peer.try_emplace(TR_KEY_client_name, client_name);
        peer.try_emplace(TR_KEY_is_encrypted, is_encrypted);
        client->session.torrents().update(
            make_args(make_list(make_row(1, kv(TR_KEY_peers, make_list(std::move(peer)))))),
            tr::app::TorrentList::Coverage::Partial);
    };

    update_peer("guess"sv, false);
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });

    auto const& view = child<QTreeWidget>(dialog, QStringLiteral("peersView"));
    auto constexpr ClientColumn = static_cast<int>(tr::app::PeerColumn::Client);
    auto constexpr EncryptedColumn = static_cast<int>(tr::app::PeerColumn::Encrypted);
    QCOMPARE(view.topLevelItemCount(), 1);
    auto const* const row = view.topLevelItem(0);
    QCOMPARE(row->text(ClientColumn), QStringLiteral("guess"));
    // the icon is null without the Qt SVG plugin, so check the tooltip
    QVERIFY(row->toolTip(EncryptedColumn).isEmpty());

    update_peer("Example 1.2"sv, true);
    QTRY_COMPARE(row->text(ClientColumn), QStringLiteral("Example 1.2"));
    QVERIFY(!row->toolTip(EncryptedColumn).isEmpty());
}

// The dialog's widgets go after its TorrentDetails, so the file tree must not use the
// Files tab's controller then, e.g. to commit a rename that closing interrupts.
void DetailsDialogTest::closingWithARenameOpenLeavesTheFileTreeAlone()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = std::make_unique<DetailsDialog>(client->session, client->prefs);
    dialog->setIds({ 1 });
    child<QTabWidget>(*dialog, QStringLiteral("tabs")).setCurrentWidget(&child<QWidget>(*dialog, QStringLiteral("filesTab")));
    dialog->show();
    QVERIFY(QTest::qWaitForWindowExposed(dialog.get()));

    auto& view = child<FileTreeView>(*dialog, QStringLiteral("filesView"));
    auto const alpha = view.model()->index(0, FileTreeModel::COL_NAME);
    QVERIFY(alpha.isValid());
    view.setCurrentIndex(alpha);
    static_cast<QAbstractItemView&>(view).edit(alpha);
    QVERIFY(view.findChild<QLineEdit*>() != nullptr);

    // closes the editor and the dialog with it, while shown
    dialog.reset();
}

// e.g. while the list is fetched anew after the daemon renumbered its torrents
void DetailsDialogTest::aTrackerDialogKeepsItsTextWhileItsTorrentIsNotListed()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });

    auto& add_button = child<QAbstractButton>(dialog, QStringLiteral("addTrackerButton"));
    QTRY_VERIFY(add_button.isEnabled());
    add_button.click();
    auto const trackers_dialog = QPointer<QDialog>{ dialog.findChild<QDialog*>(QStringLiteral("TrackersDialog")) };
    QVERIFY(!trackers_dialog.isNull());
    QVERIFY(trackers_dialog->isVisible());

    auto const typed = QStringLiteral("https://tracker.example/announce");
    auto& text = child<QPlainTextEdit>(*trackers_dialog, QStringLiteral("trackerList"));
    text.setPlainText(typed);

    client->session.torrents().update(
        make_args({}, std::vector<tr_torrent_id_t>{ 1 }),
        tr::app::TorrentList::Coverage::Partial);
    child<QDialogButtonBox>(*trackers_dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Ok)->click();

    QVERIFY(!trackers_dialog.isNull());
    QVERIFY(trackers_dialog->isVisible());
    QCOMPARE(text.toPlainText(), typed);
}

// e.g. by deleting its parent while it is shown. Hiding the dialog, after its members are gone,
// takes focus from the spin, which emits `editingFinished`.
void DetailsDialogTest::deletingTheDialogWhileASpinHasFocusReachesNoHandler()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = std::make_unique<DetailsDialog>(client->session, client->prefs);
    dialog->setIds({ 1 });
    child<QTabWidget>(*dialog, QStringLiteral("tabs")).setCurrentWidget(&child<QWidget>(*dialog, QStringLiteral("optionsTab")));
    dialog->show();
    dialog->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(dialog.get()));

    auto& spin = child<QAbstractSpinBox>(*dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    QVERIFY(spin.hasFocus());
    QTest::keyClicks(&spin, QStringLiteral("7"));

    // stands in for the dialog's own handlers, which read its members
    auto reached = false;
    QObject::connect(&spin, &QAbstractSpinBox::editingFinished, dialog.get(), [&reached] { reached = true; });
    auto emitted = false;
    QObject::connect(&spin, &QAbstractSpinBox::editingFinished, &spin, [&emitted] { emitted = true; });

    dialog.reset();
    QVERIFY(emitted);
    QVERIFY(!reached);
}

// ~QDialog hides the dialog after its members are gone; the tracker view must not keep
// a model backed by the destroyed TrackerRows while hiding.
void DetailsDialogTest::deletingTheDialogDetachesTrackerModelBeforeHiding()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = std::make_unique<DetailsDialog>(client->session, client->prefs);
    dialog->setIds({ 1 });
    dialog->show();

    auto const& view = child<QAbstractItemView>(*dialog, QStringLiteral("trackersView"));
    auto const model = QPointer<QAbstractItemModel>{ view.model() };
    QVERIFY(model != nullptr);

    struct HideWatch : QObject {
        QAbstractItemView const& view;
        QPointer<QAbstractItemModel> const model;
        bool saw_hide = false;
        bool detached_at_hide = false;

        HideWatch(QAbstractItemView const& v, QPointer<QAbstractItemModel> const& m)
            : view{ v }
            , model{ m }
        {
        }

        bool eventFilter(QObject* const watched, QEvent* const event) override
        {
            if (event->type() == QEvent::Hide) {
                saw_hide = true;
                detached_at_hide = view.model() == nullptr && model.isNull();
            }
            return QObject::eventFilter(watched, event);
        }
    };

    auto watch = HideWatch{ view, model };
    dialog->installEventFilter(&watch);

    dialog.reset();
    QVERIFY(watch.saw_hide);
    QVERIFY(watch.detached_at_hide);
}

// The removal was for the stopped session's torrents.
void DetailsDialogTest::aStopReportsNoTrackerRemovalItCutShort()
{
    auto const dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto server = MockRpcServer{ /*advertise_tr5=*/true };
    auto client = TestClient{ dir.path(), &server };
    auto& session = client.session;

    // past the CSRF handshake, so the removal reaches the server, which then answers nothing
    QVERIFY(drainReplies(session));
    server.answer_nothing();
    auto constexpr Announce = std::string_view{ "https://tracker.example/announce" };
    session.torrents().update(
        make_args(make_list(make_row(
            1,
            kv(TR_KEY_tracker_list, Announce),
            kv(TR_KEY_tracker_stats, make_list(make_tracker(Announce))),
            kv(TR_KEY_trackers, make_list(make_tracker(Announce)))))),
        tr::app::TorrentList::Coverage::Partial);

    auto dialog = DetailsDialog{ session, client.prefs };
    dialog.setIds({ 1 });
    auto const& view = child<QAbstractItemView>(dialog, QStringLiteral("trackersView"));
    view.selectionModel()->select(view.model()->index(0, 0), QItemSelectionModel::ClearAndSelect);
    auto& remove_button = child<QAbstractButton>(dialog, QStringLiteral("removeTrackerButton"));
    QVERIFY(remove_button.isEnabled());
    remove_button.click();
    QTRY_VERIFY(std::ranges::any_of(server.request_bodies(), [](std::string const& body) {
        return parse_request(body).method == std::string_view{ "torrent_set" };
    }));

    auto sets = 0;
    auto const tag = session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    session.stop();
    QVERIFY(drainReplies(session));
    QCOMPARE(sets, 0);
    QCOMPARE(dialog.findChild<QMessageBox*>(), nullptr);
}

// The tab shows no torrent then. Disabling it takes focus from the spin, which would read the text.
void DetailsDialogTest::aStopDropsTheTextTypedIntoASpin()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    child<QTabWidget>(dialog, QStringLiteral("tabs")).setCurrentWidget(&child<QWidget>(dialog, QStringLiteral("optionsTab")));
    dialog.show();
    dialog.activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(&dialog));

    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    auto const shown = spin.text();
    spin.setFocus();
    QVERIFY(spin.hasFocus());
    spin.selectAll();
    QTest::keyClicks(&spin, QStringLiteral("77"));
    QVERIFY(spin.text() != shown);

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    client->session.stop();
    QVERIFY(!spin.hasFocus());
    QCOMPARE(spin.text(), shown);

    QTest::qWait(10); // a set's answer would land on a later turn
    QCOMPARE(sets, 0);
}

void DetailsDialogTest::switchingTorrentsDropsTheTextTypedIntoASpin_data()
{
    QTest::addColumn<int>("old_limit");
    QTest::newRow("another limit") << 50;
    QTest::newRow("the same limit") << 42;
}

// Text typed for one torrent is dropped when the dialog switches to another, never committed to it.
void DetailsDialogTest::switchingTorrentsDropsTheTextTypedIntoASpin()
{
    QFETCH(int const, old_limit);

    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(1, kv(TR_KEY_peer_limit, int64_t{ old_limit }));
    client->update(2, kv(TR_KEY_peer_limit, int64_t{ 42 }));

    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    showOptionsTab(dialog);

    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    QVERIFY(spin.hasFocus());
    spin.selectAll();
    QTest::keyClicks(&spin, QStringLiteral("77"));

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    dialog.setIds({ 2 });
    QCOMPARE(spin.text(), QStringLiteral("42"));

    dialog.close();
    QTest::qWait(10); // a set's answer would land on a later turn
    QCOMPARE(sets, 0);
}

// e.g. when one of several shown torrents leaves the list
void DetailsDialogTest::switchingTorrentsRedrawsAComboThatHasFocus()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(1, kv(TR_KEY_bandwidth_priority, int64_t{ TR_PRI_HIGH }));
    client->update(2, kv(TR_KEY_bandwidth_priority, int64_t{ TR_PRI_LOW }));

    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1, 2 });
    showOptionsTab(dialog);
    auto& combo = child<QComboBox>(dialog, QStringLiteral("bandwidthPriorityCombo"));
    QCOMPARE(combo.currentIndex(), -1);
    combo.setFocus();
    QVERIFY(combo.hasFocus());

    dialog.setIds({ 1 });
    QCOMPARE(combo.currentData().toInt(), TR_PRI_HIGH);
}

void DetailsDialogTest::anotherClientsEditReachesAWidgetThatHasFocus()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    showOptionsTab(dialog);

    auto& combo = child<QComboBox>(dialog, QStringLiteral("bandwidthPriorityCombo"));
    combo.setFocus();
    client->update(1, kv(TR_KEY_bandwidth_priority, int64_t{ TR_PRI_HIGH }));
    QTRY_COMPARE(combo.currentData().toInt(), TR_PRI_HIGH);

    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    client->update(1, kv(TR_KEY_peer_limit, int64_t{ 60 }));
    QTRY_COMPARE(spin.text(), QStringLiteral("60"));
}

// e.g. after another client's edit of some other option
void DetailsDialogTest::aRefreshLeavesTypedTextAlone()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    showOptionsTab(dialog);

    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    spin.selectAll();
    QTest::keyClicks(&spin, QStringLiteral("12"));

    auto const& combo = child<QComboBox>(dialog, QStringLiteral("bandwidthPriorityCombo"));
    client->update(1, kv(TR_KEY_bandwidth_priority, int64_t{ TR_PRI_HIGH }));
    QTRY_COMPARE(combo.currentData().toInt(), TR_PRI_HIGH);
    QCOMPARE(spin.text(), QStringLiteral("12"));
}

// This session is never started, so it refuses every edit.
void DetailsDialogTest::aRefusedEditRevertsTheControlThatMadeIt()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(1, kv(TR_KEY_peer_limit, int64_t{ 42 }), kv(TR_KEY_bandwidth_priority, int64_t{ TR_PRI_NORMAL }));
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    showOptionsTab(dialog);

    auto& combo = child<QComboBox>(dialog, QStringLiteral("bandwidthPriorityCombo"));
    combo.setFocus();
    combo.setCurrentIndex(combo.findData(TR_PRI_HIGH));
    QTRY_COMPARE(combo.currentData().toInt(), static_cast<int>(TR_PRI_NORMAL));
    QVERIFY(combo.hasFocus());

    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    spin.selectAll();
    QTest::keyClicks(&spin, QStringLiteral("77"));
    QTest::keyClick(&spin, Qt::Key_Return);
    QTRY_COMPARE(spin.text(), QStringLiteral("42"));
    QVERIFY(spin.hasFocus());
}

void DetailsDialogTest::passingThroughARoundedSpinSendsNothing()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(1, kv(TR_KEY_seed_ratio_limit, 1.23456), kv(TR_KEY_seed_ratio_mode, int64_t{ TR_RATIOLIMIT_SINGLE }));
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    showOptionsTab(dialog);

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("ratioSpin"));
    spin.setFocus();
    QVERIFY(spin.hasFocus());
    spin.clearFocus();

    QTest::qWait(10); // a set's answer would land on a later turn
    QCOMPARE(sets, 0);
}

void DetailsDialogTest::abandoningIntermediateInputInAMixedSpinSendsNothing()
{
    using namespace std::literals;

    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(
        1,
        kv(TR_KEY_download_limit, int64_t{ 50 }),
        kv(TR_KEY_download_limited, true),
        kv(TR_KEY_peer_limit, int64_t{ 50 }));
    client->update(
        2,
        kv(TR_KEY_name, "bravo"sv),
        kv(TR_KEY_download_limit, int64_t{ 100 }),
        kv(TR_KEY_download_limited, true),
        kv(TR_KEY_peer_limit, int64_t{ 100 }));
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1, 2 });
    showOptionsTab(dialog);

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    QCOMPARE(spin.text(), QString{});
    spin.setFocus();
    QVERIFY(spin.hasFocus());
    QTest::keyClicks(&spin, QStringLiteral("0")); // below PeerLimitRange.min (1)
    QTest::keyClick(&spin, Qt::Key_Up); // drops the "0", with no step
    spin.clearFocus();
    QCOMPARE(spin.text(), QString{});

    // Return puts back the last number that Qt accepted
    spin.setFocus();
    QTest::keyClicks(&spin, QStringLiteral("10"));
    QTest::keyClick(&spin, Qt::Key_Home);
    QTest::keyClick(&spin, Qt::Key_Delete);
    QTest::keyClick(&spin, Qt::Key_Return);
    QCOMPARE(spin.text(), QString{});

    // an emptied spin box that still shows its units
    auto& limit = child<QAbstractSpinBox>(dialog, QStringLiteral("singleDownSpin"));
    limit.setFocus();
    QVERIFY(limit.hasFocus());
    QTest::keyClicks(&limit, QStringLiteral("5"));
    QTest::keyClick(&limit, Qt::Key_Backspace);
    QTest::keyClick(&limit, Qt::Key_Return);

    QTest::qWait(10);
    QCOMPARE(sets, 0);
}

// Neither types any text.
void DetailsDialogTest::aStepOrAnAccessibleValueInAMixedSpinIsSent()
{
    using namespace std::literals;

    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    client->update(1, kv(TR_KEY_peer_limit, int64_t{ 50 }));
    client->update(2, kv(TR_KEY_name, "bravo"sv), kv(TR_KEY_peer_limit, int64_t{ 100 }));
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1, 2 });
    showOptionsTab(dialog);

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    auto& spin = child<QAbstractSpinBox>(dialog, QStringLiteral("peerLimitSpin"));
    spin.setFocus();
    QTest::keyClick(&spin, Qt::Key_Up);
    spin.clearFocus();
    QTRY_COMPARE(sets, 1);

    auto* const accessible = QAccessible::queryAccessibleInterface(&spin);
    QVERIFY(accessible != nullptr && accessible->valueInterface() != nullptr);
    spin.setFocus();
    accessible->valueInterface()->setCurrentValue(75);
    spin.clearFocus();
    QTRY_COMPARE(sets, 2);
}

// Typed for the stopped session's torrents, the text neither stays in the field nor is sent as the dialog closes.
void DetailsDialogTest::aStopDropsTheTextTypedIntoTheLabelsField()
{
    auto const client = std::make_unique<Client>();
    QVERIFY(client->dir.isValid());
    auto dialog = DetailsDialog{ client->session, client->prefs };
    dialog.setIds({ 1 });
    child<QTabWidget>(dialog, QStringLiteral("tabs")).setCurrentWidget(&child<QWidget>(dialog, QStringLiteral("infoTab")));
    dialog.show();
    dialog.activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(&dialog));

    auto& field = child<QLineEdit>(dialog, QStringLiteral("labelsLineEdit"));
    field.setFocus();
    QVERIFY(field.hasFocus());
    QTest::keyClicks(&field, QStringLiteral("linux"));

    auto sets = 0;
    auto const tag = client->session.torrent_set_done.connect_scoped(
        [&sets](tr::app::Session::Tag /*tag*/, tr::app::Session::SetResult const& /*result*/) { ++sets; });
    client->session.stop();
    QCOMPARE(field.text(), QString{});

    dialog.close();
    QTest::qWait(10); // a set's answer would land on a later turn
    QCOMPARE(sets, 0);
}

} // namespace

QTEST_MAIN(DetailsDialogTest)

#include "details-dialog-test.moc"
