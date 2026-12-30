// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRadioButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument> // Qt::mightBeRichText()
#include <QTextDocumentFragment>
#include <QWidget>

#include <libtransmission/quark.h>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include "SessionDialog.h"
#include "Toolkit.h"
#include "Utils.h"

#include "qt-test-fixtures.h"

namespace
{

class SessionDialogTest : public QObject
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    void okNeedsAHostForARemoteSession();
    void acceptingSwitchesToTheSourceItShows();
    void anErrorBoxShowsMarkupAsText();
};

void SessionDialogTest::okNeedsAHostForARemoteSession()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto dialog = SessionDialog{ session, prefs };
    auto& host = child<QLineEdit>(dialog, QStringLiteral("hostEdit"));
    auto const* const ok = child<QDialogButtonBox>(dialog, QStringLiteral("dialogButtons")).button(QDialogButtonBox::Ok);
    QVERIFY(ok != nullptr);
    if (ok == nullptr) {
        return;
    }

    host.clear();
    QVERIFY(ok->isEnabled()); // a local session uses no host
    QVERIFY(!host.isEnabled());

    child<QRadioButton>(dialog, QStringLiteral("remoteSessionRadio")).click();
    QVERIFY(host.isEnabled());
    QVERIFY(!ok->isEnabled());

    QTest::keyClicks(&host, QStringLiteral("example.com"));
    QVERIFY(ok->isEnabled());
}

void SessionDialogTest::acceptingSwitchesToTheSourceItShows()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto dialog = SessionDialog{ session, prefs };
    child<QRadioButton>(dialog, QStringLiteral("remoteSessionRadio")).click();
    child<QLineEdit>(dialog, QStringLiteral("hostEdit")).setText(QStringLiteral("127.0.0.1"));
    child<QCheckBox>(dialog, QStringLiteral("httpsCheck")).click();

    // no daemon needs to be listening: starting a remote session doesn't wait for a reply
    dialog.accept();

    QVERIFY(prefs.get<bool>(TR_KEY_remote_session_enabled));
    QVERIFY(prefs.get<bool>(TR_KEY_remote_session_https));
    QCOMPARE(session.remote_url(), std::string{ "https://127.0.0.1:9091/transmission/rpc" });
}

void SessionDialogTest::anErrorBoxShowsMarkupAsText()
{
    auto parent = QWidget{};
    auto const message = QStringLiteral("no <a href=\"https://example.com\">such</a> thing & more");
    Utils::showError(&parent, message, message);

    auto const& box = child<QMessageBox>(parent);
    for (auto const* const name : { "qt_msgbox_label", "qt_msgbox_informativelabel" }) {
        auto const& label = child<QLabel>(box, QString::fromLatin1(name));
        auto const is_rich = label.textFormat() == Qt::RichText ||
            (label.textFormat() == Qt::AutoText && Qt::mightBeRichText(label.text()));
        QCOMPARE(is_rich ? QTextDocumentFragment::fromHtml(label.text()).toPlainText() : label.text(), message);
    }
}

} // namespace

QTEST_MAIN(SessionDialogTest)

#include "session-dialog-test.moc"
