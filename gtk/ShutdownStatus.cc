// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "ShutdownStatus.h"

#include "Utils.h" // tr_format_time_left(), tr_strlsize()

#include <libtransmission-app/closing-status.h>

#include <libtransmission/transmission.h>
#include <libtransmission/values.h>

#include <glibmm/i18n.h>

#include <fmt/format.h>

#include <string>
#include <utility>

namespace
{
using Detail = tr::app::ClosingStatus::Detail;
using Headline = tr::app::ClosingStatus::Headline;

[[nodiscard]] std::string headline_text(Headline const headline)
{
    switch (headline) {
    case Headline::FinishingDiskWrites:
        return _("Finishing disk writes…");

    case Headline::MovingFiles:
        return _("Moving files…");

    case Headline::DeletingFiles:
        return _("Deleting files…");

    case Headline::ClosingConnections:
        return _("Closing connections…");

    case Headline::ShuttingDown:
        break;
    }

    return _("Shutting down…");
}

[[nodiscard]] std::string format_bytes(uint64_t const bytes)
{
    return tr::Values::Storage{ bytes, tr::Values::Storage::Units::Bytes }.to_string();
}

[[nodiscard]] std::string detail_text(tr::app::ClosingStatus const& status)
{
    switch (status.detail) {
    case Detail::Writing:
        return fmt::format(
            fmt::runtime(_("Writing '{name}' — {size} remaining")),
            fmt::arg("name", status.torrent_name),
            fmt::arg("size", tr_strlsize(status.bytes_left)));

    case Detail::WritingWithOthers:
        return fmt::format(
            fmt::runtime(ngettext(
                "Writing '{name}' and {count:L} more — {size} remaining",
                "Writing '{name}' and {count:L} more — {size} remaining",
                gtr_plural_count(status.other_writes))),
            fmt::arg("name", status.torrent_name),
            fmt::arg("count", status.other_writes),
            fmt::arg("size", tr_strlsize(status.bytes_left)));

    case Detail::Moving:
        return fmt::format(
            fmt::runtime(_("'{name}' to '{path}' — {done} of {total}")),
            fmt::arg("name", status.torrent_name),
            fmt::arg("path", status.destination),
            fmt::arg("done", format_bytes(status.done)),
            fmt::arg("total", tr_strlsize(status.total)));

    case Detail::MovingFileOfFiles:
        return fmt::format(
            fmt::runtime(_("'{name}' to '{path}' — file {file:L} of {files:L}, {done} of {total}")),
            fmt::arg("name", status.torrent_name),
            fmt::arg("path", status.destination),
            fmt::arg("file", status.file_number),
            fmt::arg("files", status.file_count),
            fmt::arg("done", format_bytes(status.done)),
            fmt::arg("total", tr_strlsize(status.total)));

    case Detail::Removing:
        return fmt::format(
            fmt::runtime(ngettext(
                "'{name}' — {done:L} of {total:L} file",
                "'{name}' — {done:L} of {total:L} files",
                gtr_plural_count(status.total))),
            fmt::arg("name", status.torrent_name),
            fmt::arg("done", status.done),
            fmt::arg("total", status.total));

    case Detail::TrackersReplied:
        return fmt::format(
            fmt::runtime(_("Sending upload/download totals to trackers… {replied:L} of {total:L} replied, {time_left}")),
            fmt::arg("replied", status.done),
            fmt::arg("total", status.total),
            fmt::arg("time_left", tr_format_time_left(status.seconds_left)));

    case Detail::None:
        break;
    }

    return {};
}
} // namespace

ShutdownStatus make_shutdown_status(tr_disk_activity const& activity)
{
    auto const status = tr::app::closing_status(activity);
    auto detail = detail_text(status);

    if (status.waiting_count != 0U && std::empty(detail)) {
        detail = fmt::format(
            fmt::runtime(ngettext(
                "{count:L} more torrent waiting",
                "{count:L} more torrents waiting",
                gtr_plural_count(status.waiting_count))),
            fmt::arg("count", status.waiting_count));
    } else if (status.waiting_count != 0U) {
        detail = fmt::format(
            fmt::runtime(ngettext(
                "{status}, and {count:L} more torrent waiting",
                "{status}, and {count:L} more torrents waiting",
                gtr_plural_count(status.waiting_count))),
            fmt::arg("status", detail),
            fmt::arg("count", status.waiting_count));
    }

    return { .headline = headline_text(status.headline), .detail = std::move(detail) };
}
