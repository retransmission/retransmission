// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QApplication>
#include <QCheckBox>
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QTemporaryDir>
#include <QTest>

#include <libtransmission/quark.h>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>
#include "SessionDialog.h"
#include "Toolkit.h"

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
};

template<typename T>
[[nodiscard]] T* child(QWidget const& parent, char const* const name)
{
    return parent.findChild<T*>(QString::fromUtf8(name));
}

void SessionDialogTest::okNeedsAHostForARemoteSession()
{
    auto dir = QTemporaryDir{};
    QVERIFY(dir.isValid());
    auto prefs = tr::app::Prefs{ dir.path().toStdString() };
    auto toolkit = QtToolkit{};
    auto session = tr::app::Session{ dir.path().toStdString(), prefs, toolkit };

    auto dialog = SessionDialog{ session, prefs };
    auto* const remote = child<QRadioButton>(dialog, "remoteSessionRadio");
    auto* const host = child<QLineEdit>(dialog, "hostEdit");
    auto* const buttons = child<QDialogButtonBox>(dialog, "dialogButtons");
    QVERIFY(remote != nullptr && host != nullptr && buttons != nullptr);
    if (remote == nullptr || host == nullptr || buttons == nullptr) {
        return;
    }

    auto const* const ok = buttons->button(QDialogButtonBox::Ok);
    QVERIFY(ok != nullptr);
    if (ok == nullptr) {
        return;
    }

    host->clear();
    QVERIFY(ok->isEnabled()); // a local session uses no host
    QVERIFY(!host->isEnabled());

    remote->click();
    QVERIFY(host->isEnabled());
    QVERIFY(!ok->isEnabled());

    QTest::keyClicks(host, QStringLiteral("example.com"));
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
    auto* const remote = child<QRadioButton>(dialog, "remoteSessionRadio");
    auto* const host = child<QLineEdit>(dialog, "hostEdit");
    auto* const https = child<QCheckBox>(dialog, "httpsCheck");
    QVERIFY(remote != nullptr && host != nullptr && https != nullptr);
    if (remote == nullptr || host == nullptr || https == nullptr) {
        return;
    }

    remote->click();
    host->setText(QStringLiteral("127.0.0.1"));
    https->click();

    // no daemon needs to be listening: starting a remote session doesn't wait for a reply
    dialog.accept();

    QVERIFY(prefs.get<bool>(TR_KEY_remote_session_enabled));
    QVERIFY(prefs.get<bool>(TR_KEY_remote_session_https));
    QCOMPARE(session.remote_url(), std::string{ "https://127.0.0.1:9091/transmission/rpc" });
}

} // namespace

QTEST_MAIN(SessionDialogTest)

#include "session-dialog-test.moc"
