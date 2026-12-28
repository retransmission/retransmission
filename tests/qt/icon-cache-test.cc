// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QPixmap>
#include <QString>
#include <QTemporaryDir>
#include <QTest>

#include "IconCache.h"

namespace
{

class IconCacheTest : public QObject
{
    Q_OBJECT

private slots:
    // an icon theme with one icon, for application/pdf
    void initTestCase()
    {
        auto const icons = QDir{ dir_.path() };
        QVERIFY(icons.mkpath(QStringLiteral("test/16x16")));
        auto index = QFile{ icons.filePath(QStringLiteral("test/index.theme")) };
        QVERIFY(index.open(QIODevice::WriteOnly));
        index.write("[Icon Theme]\nName=test\nDirectories=16x16\n[16x16]\nSize=16\nType=Fixed\n");
        index.close();
        auto pixmap = QPixmap{ 16, 16 };
        pixmap.fill(Qt::red);
        QVERIFY(pixmap.save(icons.filePath(QStringLiteral("test/16x16/application-pdf.png"))));

        QIcon::setThemeSearchPaths({ dir_.path() });
        QIcon::setThemeName(QStringLiteral("test"));
    }

    static void aSuffixInAnyCaseGetsItsTypesIcon()
    {
        for (auto const& name : { QStringLiteral("a.pdf"), QStringLiteral("B.PDF") }) {
            auto const color = IconCache::get().guessMimeIcon(name).pixmap(16, 16).toImage().pixelColor(8, 8);
            QCOMPARE(color, QColor{ Qt::red });
        }
    }

private:
    QTemporaryDir dir_;
};

} // namespace

QTEST_MAIN(IconCacheTest)

#include "icon-cache-test.moc"
