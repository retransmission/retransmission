// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Formatter.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include <QtCore/QDateTime>
#include <QtCore/QLocale>

#include <libtransmission/values.h>

#include <libtransmission-app/duration.h>

#include "TrFormat.h"
#include "Utils.h"

using namespace tr::Values;

// `t` as a local date and time, or nullopt for 0 or a time that QDateTime cannot hold.
// Qt 5's `fromSecsSinceEpoch()` multiplies by 1000 unchecked, so huge times are rejected first.
std::optional<QString> Formatter::dateTimeToString(int64_t const seconds_since_epoch)
{
    if (seconds_since_epoch > 0 && std::cmp_less_equal(seconds_since_epoch, std::numeric_limits<qint64>::max() / 1000)) {
        if (auto const dt = QDateTime::fromSecsSinceEpoch(seconds_since_epoch); dt.isValid()) {
            return QLocale{}.toString(dt, QLocale::ShortFormat);
        }
    }

    return {};
}

QString Formatter::memoryToString(uint64_t const bytes)
{
    if (bytes == 0) {
        return tr("None");
    }

    return QString::fromStdString(Memory{ bytes, Memory::Units::Bytes }.to_string());
}

QString Formatter::percentToString(Percent const percent)
{
    return TR_FORMAT("{percent}%", fmt::arg("percent", percent.to_whole_string()));
}

QString Formatter::speedSuffix()
{
    return QLatin1Char(' ') + Utils::qstringFromUtf8(Speed::units().display_name(Speed::Units::KByps));
}

QString Formatter::storageToString(Storage const& size)
{
    return size.is_zero() ? tr("None") : QString::fromStdString(size.to_string());
}

QString Formatter::storageToString(uint64_t const bytes)
{
    return storageToString(Storage{ bytes, Storage::Units::Bytes });
}

QString Formatter::timeToString(int64_t const seconds)
{
    using Unit = tr::app::Duration::Unit;

    auto const duration = tr::app::Duration::from_seconds(seconds);

    switch (duration.unit) {
    case Unit::Seconds:
        return TR_FORMAT_N("{seconds:L} second(s)", duration.count, fmt::arg("seconds", duration.count));

    case Unit::Minutes:
        return TR_FORMAT_N("{minutes:L} minute(s)", duration.count, fmt::arg("minutes", duration.count));

    case Unit::Hours:
        return TR_FORMAT_N("{hours:L} hour(s)", duration.count, fmt::arg("hours", duration.count));

    case Unit::Days:
        return TR_FORMAT_N("{days:L} day(s)", duration.count, fmt::arg("days", duration.count));
    }

    return {};
}
