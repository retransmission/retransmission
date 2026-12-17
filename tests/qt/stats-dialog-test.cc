// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QDialogButtonBox>
#include <QMessageBox>
#include <QObject>
#include <QPointer>
#include <QPushButton>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "StatsDialog.h"
#include "Toolkit.h"

#include "qt-test-fixtures.h"

namespace
{

class StatsDialogTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    void aStopClosesTheResetPrompt();
};

// Confirmed after a switch, it would reset the next session's statistics, which it never showed.
void StatsDialogTest::aStopClosesTheResetPrompt()
{
    auto const dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto dialog = StatsDialog{ session };
    child<QDialogButtonBox>(dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Reset)->click();
    auto const prompt = QPointer<QMessageBox>{ dialog.findChild<QMessageBox*>() };
    QVERIFY(!prompt.isNull());
    QVERIFY(prompt->isVisible());

    session.stop();
    QVERIFY(prompt.isNull() || !prompt->isVisible());
    QTRY_VERIFY(prompt.isNull());
}

} // namespace

QTEST_MAIN(StatsDialogTest)

#include "stats-dialog-test.moc"
