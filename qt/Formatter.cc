// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "Formatter.h"

#include <libtransmission/values.h>

#include <libtransmission-app/duration.h>

#include "TrFormat.h"

using namespace tr::Values;

QString Formatter::memoryToString(int64_t const bytes)
{
    if (bytes < 0) {
        return tr("Unknown");
    }

    if (bytes == 0) {
        return tr("None");
    }

    return QString::fromStdString(Memory{ bytes, Memory::Units::Bytes }.to_string());
}

QString Formatter::percentToString(Percent const percent)
{
    return TR_FORMAT("{percent}%", fmt::arg("percent", percent.to_whole_string()));
}

QString Formatter::storageToString(uint64_t const bytes)
{
    if (bytes == 0) {
        return tr("None");
    }

    return QString::fromStdString(Storage{ bytes, Storage::Units::Bytes }.to_string());
}

QString Formatter::storageToString(int64_t const bytes)
{
    if (bytes < 0) {
        return tr("Unknown");
    }

    return storageToString(static_cast<uint64_t>(bytes));
}

QString Formatter::timeToString(int const seconds)
{
    using Unit = tr::app::Duration::Unit;

    auto const duration = tr::app::Duration::from_seconds(seconds);
    auto const count = static_cast<int>(duration.count); // no larger than `seconds`

    switch (duration.unit) {
    case Unit::Seconds:
        return TR_FORMAT_N("{seconds:L} second(s)", count, fmt::arg("seconds", count));

    case Unit::Minutes:
        return TR_FORMAT_N("{minutes:L} minute(s)", count, fmt::arg("minutes", count));

    case Unit::Hours:
        return TR_FORMAT_N("{hours:L} hour(s)", count, fmt::arg("hours", count));

    case Unit::Days:
        return TR_FORMAT_N("{days:L} day(s)", count, fmt::arg("days", count));
    }

    return {};
}
