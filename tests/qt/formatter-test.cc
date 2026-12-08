// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>

#include <QLocale>
#include <QObject>
#include <QString>
#include <QTest>

#include "Formatter.h"

namespace
{

// No translator is installed, so each duration reads as its source text, e.g. "0 second(s)".
class FormatterTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QLocale::setDefault(QLocale::c());
    }

    void time_to_string_reads_zero_and_negative_as_zero_seconds()
    {
        QCOMPARE(Formatter::timeToString(0), QStringLiteral("0 second(s)"));
        QCOMPARE(Formatter::timeToString(-5), QStringLiteral("0 second(s)"));
    }

    void time_to_string_counts_past_int_max_seconds()
    {
        // e.g. the ETA of 3 GB at 1 B/s
        QCOMPARE(Formatter::timeToString(int64_t{ 3'000'000'000 }), QStringLiteral("34722 day(s)"));
    }
};

} // namespace

QTEST_GUILESS_MAIN(FormatterTest)

#include "formatter-test.moc"
