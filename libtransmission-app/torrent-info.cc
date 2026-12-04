// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-info.h"

#include <algorithm>
#include <cstddef> // size_t
#include <cstdint>
#include <ctime> // time_t
#include <iterator> // std::back_inserter(), std::empty(), std::size()
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtransmission/string-utils.h" // tr_strv_strip()

#include "libtransmission-app/sum.h"
#include "libtransmission-app/torrent-status.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/uniform-value.h"

namespace tr::app
{
namespace
{

using Torrents = std::span<Torrent const* const>;

[[nodiscard]] std::optional<TorrentInfo::RunningTime> running_time(Torrents const torrents, time_t const now)
{
    using Phrase = TorrentInfo::RunningTime::Phrase;

    auto const never_started = [](Torrent const* const tor) {
        return tor->start_date() <= 0;
    };

    if (std::ranges::all_of(torrents, &Torrent::is_paused) || std::ranges::all_of(torrents, never_started)) {
        return TorrentInfo::RunningTime{ .phrase = Phrase::State };
    }

    auto const started = uniform_value(torrents, &Torrent::start_date);
    if (!started || std::ranges::any_of(torrents, &Torrent::is_paused)) {
        return {};
    }

    return TorrentInfo::RunningTime{ .phrase = Phrase::Duration, .seconds = now - *started };
}

[[nodiscard]] std::optional<TorrentInfo::RemainingTime> remaining_time(Torrents const torrents)
{
    using Phrase = TorrentInfo::RemainingTime::Phrase;

    // every ETA without a duration, e.g. `TR_ETA_NOT_AVAIL` or `TR_ETA_UNKNOWN`, reads the same
    auto const eta = uniform_value(torrents, [](Torrent const& tor) { return tor.has_eta() ? tor.eta() : time_t{ -1 }; });
    if (!eta) {
        return {};
    }

    if (*eta < 0) {
        return TorrentInfo::RemainingTime{ .phrase = Phrase::Unknown };
    }

    return TorrentInfo::RemainingTime{ .phrase = Phrase::Duration, .seconds = *eta };
}

[[nodiscard]] TorrentInfo::LastActivity last_activity(Torrents const torrents, time_t const now)
{
    using LastActivity = TorrentInfo::LastActivity;
    using Phrase = LastActivity::Phrase;

    auto const latest = std::ranges::max(torrents, {}, &Torrent::activity_date)->activity_date();
    if (latest <= 0) {
        return { .phrase = Phrase::Never };
    }

    if (auto const seconds = int64_t{ now - latest }; seconds >= LastActivity::NowSeconds) {
        return { .phrase = Phrase::Ago, .seconds = seconds };
    }

    return { .phrase = Phrase::Now };
}

[[nodiscard]] TorrentInfo::Have have(Torrents const torrents)
{
    using Have = TorrentInfo::Have;
    using Phrase = Have::Phrase;

    auto const have_total = sum(torrents, &Torrent::have_total);
    auto const unverified = sum(torrents, &Torrent::have_unchecked);
    auto const wanted = sum(torrents, &Torrent::size_when_done);
    auto const left = sum(torrents, &Torrent::left_until_done);
    auto const available = sum(torrents, &Torrent::available);

    auto phrase = Phrase::Unverified;
    if (unverified.is_zero()) {
        phrase = left.is_zero() ? Phrase::Done : Phrase::Partial;
    }

    // `left` is part of `wanted`
    auto const done_bytes = wanted.base_quantity() - std::min(left.base_quantity(), wanted.base_quantity());

    return Have{
        .phrase = phrase,
        .have = have_total,
        .unverified = unverified,
        .wanted = wanted,
        .done = TorrentInfo::Percent{ done_bytes, wanted.base_quantity() },
        .available = TorrentInfo::Percent{ available.base_quantity(), wanted.base_quantity() },
    };
}

[[nodiscard]] TorrentInfo::Size sizes(Torrents const torrents)
{
    return TorrentInfo::Size{
        .total = sum(torrents, &Torrent::total_size),
        // sessions older than 4.0 send no `file_count`, but the details fetch carries `files`
        .file_count = sum(
            torrents,
            [](Torrent const& tor) { return uint64_t{ std::max<size_t>(tor.file_count(), std::size(tor.files())) }; }),
        .piece_count = sum(torrents, [](Torrent const& tor) { return uint64_t{ tor.piece_count() }; }),
        .piece_size = uniform_value(torrents, &Torrent::piece_size),
    };
}

[[nodiscard]] std::optional<TorrentInfo::Origin> origin(Torrents const torrents)
{
    using Origin = TorrentInfo::Origin;
    using Phrase = Origin::Phrase;

    auto const creator = uniform_value(torrents, [](Torrent const& tor) { return tr_strv_strip(tor.creator().sv()); });
    auto const date = uniform_value(torrents, &Torrent::date_created);
    if (!creator || !date) {
        return {};
    }

    auto const has_creator = !std::empty(*creator);
    auto const has_date = *date > 0;

    auto phrase = Phrase::Unknown;
    if (has_creator && has_date) {
        phrase = Phrase::CreatedByOn;
    } else if (has_creator) {
        phrase = Phrase::CreatedBy;
    } else if (has_date) {
        phrase = Phrase::CreatedOn;
    }

    return Origin{ .phrase = phrase, .creator = *creator, .date = *date };
}

} // namespace

std::optional<TorrentInfo> torrent_info(Torrents const torrents, time_t const now)
{
    if (std::empty(torrents)) {
        return {};
    }

    // a torrent without metadata has no sizes yet
    auto with_metadata = std::vector<Torrent const*>{};
    std::ranges::copy_if(torrents, std::back_inserter(with_metadata), &Torrent::has_metadata);

    auto info = TorrentInfo{};

    info.state = activity_status(torrents);
    info.running_time = running_time(torrents, now);
    info.remaining_time = remaining_time(torrents);
    info.last_activity = last_activity(torrents, now);
    info.error = uniform_value(torrents, [](Torrent const& tor) { return TorrentInfo::Error{ .status = error_status(tor) }; });

    if (!std::empty(with_metadata)) {
        info.have = have(with_metadata);
        info.size = sizes(with_metadata);
    }

    info.downloaded = sum(torrents, &Torrent::downloaded_ever);
    info.discarded = sum(torrents, &Torrent::corrupt_ever);
    info.uploaded = sum(torrents, &Torrent::uploaded_ever);
    info.ratio = TorrentInfo::Ratio{ info.uploaded.base_quantity(), sum(torrents, &Torrent::size_when_done).base_quantity() };

    info.location = uniform_value(torrents, [](Torrent const& tor) { return tor.download_dir().sv(); });
    info.hash = uniform_value(torrents, &Torrent::hash_string);
    info.is_private = uniform_value(torrents, &Torrent::is_private);
    info.origin = origin(torrents);
    info.added = uniform_value(torrents, [](Torrent const& tor) { return std::max(tor.added_date(), time_t{}); });
    info.comment = uniform_value(torrents, [](Torrent const& tor) { return tor.comment().sv(); });

    return info;
}

} // namespace tr::app
