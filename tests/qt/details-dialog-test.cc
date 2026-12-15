// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint> // int64_t
#include <ctime>
#include <memory>

#include <QAbstractItemView>
#include <QComboBox>
#include <QLineEdit>
#include <QObject>
#include <QString>
#include <QTemporaryDir>
#include <QTabWidget>
#include <QTest>
#include <QWidget>

#include <libtransmission/quark.h>
#include <libtransmission/types.h>

#include <libtransmission-app/torrent-list.h>

#include "DetailsDialog.h"
#include "FileTreeModel.h"
#include "FileTreeView.h"
#include <libtransmission-app/prefs.h>
#include "Toolkit.h"
#include <libtransmission-app/session.h>
#include "qt-test-fixtures.h"

#include "../libtransmission-app/torrent-get-helpers.h"

namespace
{
class DetailsDialogTest : public QObject
{
    Q_OBJECT

private slots:
    void theOptionsTabTakesNoEditsWhileItShowsNoTorrent();
    void pickingARatioLimitShowsItsSpinAtOnce();
    void closingWithARenameOpenLeavesTheFileTreeAlone();

private:
    // a session that is never started, whose list holds torrent 1
    struct Client {
        Client()
            : prefs{ dir.path().toStdString() }
            , session{ dir.path().toStdString(), prefs, toolkit }
        {
            session.torrents().update(
                make_args(make_list(make_row(
                    1,
                    kv(TR_KEY_seed_ratio_mode, int64_t{ TR_RATIOLIMIT_GLOBAL }),
                    kv(TR_KEY_files, make_list(make_file_row("alpha/one", 10)))))),
                tr::app::TorrentList::Coverage::Partial,
                std::time(nullptr));
        }

        QTemporaryDir dir;
        tr::app::Prefs prefs;
        QtToolkit toolkit;
        tr::app::Session session;
    };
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

} // namespace

QTEST_MAIN(DetailsDialogTest)

#include "details-dialog-test.moc"
