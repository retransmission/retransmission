// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QApplication>
#include <QString>
#include <QTest>

#include <libtransmission/macros.h>
#include <libtransmission/quark.h>

#include <libtransmission-app/app.h>

#include <libtransmission-app/prefs.h>
#include "qt-test-fixtures.h"

namespace
{
class PrefsTest : public QObject
{
    Q_OBJECT

    template<typename T>
    void verify_get_set_by_property(tr::app::Prefs& prefs, tr_quark const key, T const& val1, T const& val2)
    {
        TRCOMPARE_NE(val1, val2);

        prefs.set(key, val1);
        TRCOMPARE_EQ(prefs.get<T>(key), val1);
        TRCOMPARE_NE(prefs.get<T>(key), val2);

        prefs.set(key, val2);
        TRCOMPARE_NE(prefs.get<T>(key), val1);
        TRCOMPARE_EQ(prefs.get<T>(key), val2);
    }

private slots:
    static void initTestCase()
    {
        TR_QT_SKIP_UNLESS_SIGNALS_WORK();
    }

    // QString round-trips exercise the Qt-only Converter in VariantHelpers.
    void handles_qstring()
    {
        auto constexpr Key = TR_KEY_download_dir;
        auto const val_a = QStringLiteral("/tmp/" TR_PROJ_APPNAME "-test-download-dir");
        auto const val_b = QStringLiteral("/tmp/" TR_PROJ_APPNAME "-test-download-dir-b");

        auto prefs = tr::app::Prefs{};
        verify_get_set_by_property(prefs, Key, val_a, val_b);
    }
};
} // namespace

int main(int argc, char** argv)
{
    tr::app::init();
    auto const app = QApplication{ argc, argv };
    auto test = PrefsTest{};
    return QTest::qExec(&test, argc, argv);
}

#include "prefs-test.moc"
