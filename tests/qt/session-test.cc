// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <algorithm>
#include <string>
#include <string_view>

#include <QApplication>
#include <QDir>
#include <QRegularExpression>
#include <QMessageBox>
#include <QStringList>
#include <QTest>

#include <libtransmission/transmission.h>
#include <libtransmission/api-compat.h>

#include <libtransmission-app/prefs.h>
#include <libtransmission-app/session.h>

#include "SessionErrors.h"
#include "Toolkit.h"
#include "qt-test-fixtures.h"
#include "rpc-test-fixtures.h"

#if QT_VERSION < QT_VERSION_CHECK(6, 3, 0)
#define QCOMPARE_EQ(actual, expected) QCOMPARE(actual, expected)
#define QCOMPARE_NE(actual, expected) QVERIFY((actual) != (expected))
#endif

namespace api_compat = tr::api_compat;
using api_compat::Style;

Q_DECLARE_METATYPE(Style)

namespace
{
[[nodiscard]] QRegularExpression getSessionSetDownloadDirRegEx(Style const style, QString dir)
{
    dir = QRegularExpression::escape(dir);

    switch (style) {
    case Style::Tr4:
        return QRegularExpression{
            QStringLiteral(R"(^\{"arguments":\{"download-dir":"%1"\},"method":"session-set","tag":[0-9]+\}$)").arg(dir)
        };
    case Style::Tr5:
        return QRegularExpression{
            QStringLiteral(R"(^\{"id":[0-9]+,"jsonrpc":"2\.0","method":"session_set","params":\{"download_dir":"%1"\}\}$)")
                .arg(dir)
        };
    }

    abort();
    return {};
}

class SessionTest
    : public QObject
    , SandboxedTest
{
    Q_OBJECT

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    static void download_dir_change_posts_session_set_data()
    {
        QTest::addColumn<Style>("initial_style");
        QTest::newRow("Tr4") << Style::Tr4;
        QTest::newRow("Tr5") << Style::Tr5;
    }
    void download_dir_change_posts_session_set()
    {
        // setup: set api_compat style
        QFETCH(Style const, initial_style);
        api_compat::set_default_style(initial_style);

        // setup: a Session on a loopback RPC server
        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };
        auto const downloads_dir = QDir{ sandboxDir() }.filePath(QStringLiteral("Downloads"));

        // action: changing download-dir posts a "session-set" with the value
        client.prefs.set(TR_KEY_download_dir, downloads_dir);

        // verify that session_set::download_dir was POSTed
        auto const payload_re = getSessionSetDownloadDirRegEx(initial_style, downloads_dir);
        auto const has_session_set = [&server, &payload_re] {
            auto const bodies = server.request_bodies();
            return std::ranges::any_of(bodies, [&payload_re](std::string const& body) {
                return payload_re.match(QString::fromStdString(body)).hasMatch();
            });
        };
        QVERIFY(QTest::qWaitFor(has_session_set, 10000));
    }

    // Toggling blocklist_updates_enabled (now a session-owned pref) must push a
    // session_set carrying it, i.e. the client asks the session to (dis)arm its
    // periodic blocklist auto-update over RPC.
    void auto_update_toggle_posts_session_set()
    {
        api_compat::set_default_style(Style::Tr5);

        auto server = OldDaemon{};
        auto client = TestClient{ sandboxDir(), &server };

        // toggling the pref is a bare session_set (no follow-up session_get to
        // drain), so just assert it reaches the wire
        client.prefs.set(TR_KEY_blocklist_updates_enabled, !client.prefs.get<bool>(TR_KEY_blocklist_updates_enabled));

        auto const has_session_set = [&server] {
            auto const bodies = server.request_bodies();
            return std::ranges::any_of(bodies, [](std::string const& body) {
                auto const q = QString::fromStdString(body);
                return q.contains(QStringLiteral("session_set")) && q.contains(QStringLiteral("blocklist_updates_enabled"));
            });
        };
        QVERIFY(QTest::qWaitFor(has_session_set, 10000));
    }

    void failed_add_shows_a_message_box()
    {
        auto prefs = tr::app::Prefs{};
        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        auto const errors = SessionErrors{ session };

        // the boxes' slot connected first, so it has run by the time this one does
        auto reported = false;
        auto const tag = session.torrent_add_report.connect_scoped(
            [&reported](tr::app::Session::AddReport const& /*report*/) { reported = true; });

        // never started, the session fails each request with no round trip
        session.add_torrent(tr::app::AddData{ "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567" });
        QVERIFY(QTest::qWaitFor([&reported] { return reported; }, 10000));

        auto const boxes = QApplication::topLevelWidgets();
        auto const n_boxes = std::ranges::count_if(boxes, [](QWidget const* const widget) {
            return qobject_cast<QMessageBox const*>(widget) != nullptr;
        });
        QCOMPARE(n_boxes, 1);
        qDeleteAll(boxes);
    }

    void failed_add_after_shut_down_shows_no_message_box()
    {
        class TestSession : public tr::app::Session
        {
        public:
            using tr::app::Session::Session;

        protected:
            void exit_if_shutdown_hangs() noexcept override
            {
            }
        };

        auto prefs = tr::app::Prefs{};
        auto toolkit = QtToolkit{};
        auto session = TestSession{ sandboxDir().toStdString(), prefs, toolkit };
        auto const errors = SessionErrors{ session };
        session.shut_down();

        auto bad_file = tr::app::AddData{};
        bad_file.type = tr::app::AddData::Type::File;
        bad_file.source = "/bad.torrent";
        bad_file.metainfo = "not bencode";
        session.add_torrent(tr::app::AddData{ "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567" });
        QVERIFY(!session.request_add(std::move(bad_file), tr::app::Session::AddPrompt::Always));
        QCoreApplication::processEvents();

        auto const boxes = QApplication::topLevelWidgets();
        auto const n_boxes = std::ranges::count_if(boxes, [](QWidget const* const widget) {
            return qobject_cast<QMessageBox const*>(widget) != nullptr;
        });
        QCOMPARE(n_boxes, 0);
        qDeleteAll(boxes);
    }

    // Like duplicates: one box for the batch, with each entry in its details.
    void several_failed_adds_share_a_message_box()
    {
        auto prefs = tr::app::Prefs{};
        auto toolkit = QtToolkit{};
        auto session = tr::app::Session{ sandboxDir().toStdString(), prefs, toolkit };
        auto const errors = SessionErrors{ session };

        auto reported = false;
        auto const tag = session.torrent_add_report.connect_scoped(
            [&reported](tr::app::Session::AddReport const& /*report*/) { reported = true; });

        // never started, the session fails each request with no round trip
        session.add_torrent(tr::app::AddData{ "magnet:?xt=urn:btih:0123456789abcdef0123456789abcdef01234567&dn=first" });
        session.add_torrent(tr::app::AddData{ "magnet:?xt=urn:btih:89abcdef0123456789abcdef0123456789abcdef&dn=second" });
        QVERIFY(QTest::qWaitFor([&reported] { return reported; }, 10000));

        auto const widgets = QApplication::topLevelWidgets();
        auto details = QStringList{};
        for (auto const* const widget : widgets) {
            if (auto const* const box = qobject_cast<QMessageBox const*>(widget); box != nullptr) {
                details << box->detailedText();
            }
        }
        QCOMPARE(details.size(), 1);
        QVERIFY(details.front().contains(QStringLiteral("first")));
        QVERIFY(details.front().contains(QStringLiteral("second")));
        qDeleteAll(widgets);
    }
};
} // namespace

int main(int argc, char** argv)
{
    auto const app = QApplication{ argc, argv };

    auto test = SessionTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "session-test.moc"
