// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QApplication>
#include <QPointer>
#include <QTemporaryDir>
#include <QTest>

#include <libtransmission-app/torrent-list.h>

#include <libtransmission-app/prefs.h>
#include "RelocateDialog.h"
#include <libtransmission-app/session.h>
#include "Toolkit.h"

#include "qt-test-fixtures.h"

namespace
{

class RelocateDialogTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    void closesWhenItsSessionStops();
    void closesWhenItsSessionRenumbers();
};

// e.g. a switch to another session, whose torrent 1 is another torrent
void RelocateDialogTest::closesWhenItsSessionStops()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto const dialog = QPointer<RelocateDialog>{ new RelocateDialog{ session, tr::app::TorrentList::Ids{ 1 } } };
    dialog->show();

    session.stop();

    QTRY_VERIFY(dialog.isNull());
}

void RelocateDialogTest::closesWhenItsSessionRenumbers()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto const dialog = QPointer<RelocateDialog>{ new RelocateDialog{ session, tr::app::TorrentList::Ids{ 1 } } };
    dialog->show();

    session.renumbered();

    QTRY_VERIFY(dialog.isNull());
}

} // namespace

QTEST_MAIN(RelocateDialogTest)

#include "relocate-dialog-test.moc"
