// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-info.h"

#include <algorithm>
#include <cstdint>
#include <ctime> // time_t
#include <iterator> // std::back_inserter(), std::empty(), std::size()
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "libtransmission/string-utils.h" // tr_strv_strip()

#include "libtransmission-app/duration.h"
#include "libtransmission-app/sum.h"
#include "libtransmission-app/torrent-status.h"
#include "libtransmission-app/torrent.h"
#include "libtransmission-app/uniform-value.h"

namespace tr::app
{
namespace
{

using Torrents = std::span<Torrent const* const>;

[[nodiscard]] std::optional<TorrentInfo::RunningTime> running_time(Torrents const torrents, time_t const now) noexcept
{
    using Phrase = TorrentInfo::RunningTime::Phrase;

    // 0 stands for "not running", which all agree on `Phrase::State`.
    // A paused, queued or verifying torrent keeps the start date of its last run.
    auto const started = uniform_value(torrents, [](Torrent const& tor) {
        return tor.is_ready_to_transfer() && tor.start_date() > 0 ? tor.start_date() : time_t{ 0 };
    });
    if (!started) {
        return {};
    }

    if (*started == 0) {
        return TorrentInfo::RunningTime{ .phrase = Phrase::State };
    }

    return TorrentInfo::RunningTime{ .phrase = Phrase::Duration, .seconds = seconds_between(*started, now) };
}

[[nodiscard]] std::optional<TorrentInfo::RemainingTime> remaining_time(Torrents const torrents) noexcept
{
    using Phrase = TorrentInfo::RemainingTime::Phrase;

    // every ETA without a duration, e.g. `TR_ETA_NOT_AVAIL` or `TR_ETA_UNKNOWN`, reads the same
    return uniform_value(torrents, [](Torrent const& tor) {
        return tor.has_eta() ? TorrentInfo::RemainingTime{ .phrase = Phrase::Duration, .seconds = tor.eta() } :
                               TorrentInfo::RemainingTime{ .phrase = Phrase::Unknown };
    });
}

[[nodiscard]] TorrentInfo::LastActivity last_activity(Torrents const torrents, time_t const now) noexcept
{
    using LastActivity = TorrentInfo::LastActivity;
    using Phrase = LastActivity::Phrase;

    auto const latest = std::ranges::max(torrents, {}, &Torrent::activity_date)->activity_date();
    if (latest <= 0) {
        return { .phrase = Phrase::Never };
    }

    if (auto const seconds = seconds_between(latest, now); seconds >= LastActivity::NowSeconds) {
        return { .phrase = Phrase::Ago, .seconds = seconds };
    }

    return { .phrase = Phrase::Now };
}

[[nodiscard]] std::optional<TorrentInfo::Have> have(Torrents const torrents) noexcept
{
    using Have = TorrentInfo::Have;
    using Phrase = Have::Phrase;

    // from the files, since a session's `size_when_done` also counts unwanted data on disk
    auto have_bytes = uint64_t{};
    auto wanted_bytes = uint64_t{};
    for (auto const* const tor : torrents) {
        auto const files = tor->named_files();
        if (std::empty(files)) {
            return {};
        }

        for (auto const& file : files) {
            if (file.wanted) {
                have_bytes += file.have;
                wanted_bytes += file.size;
            }
        }
    }

    // `desired_available` counts whole pieces, which can reach into unwanted files
    auto const peer_bytes = sum(torrents, &Torrent::desired_available).base_quantity();
    auto const available_bytes = std::min(have_bytes + peer_bytes, wanted_bytes);

    auto const unverified = sum(torrents, &Torrent::have_unchecked);
    auto phrase = Phrase::Unverified;
    if (unverified.is_zero()) {
        phrase = have_bytes == wanted_bytes ? Phrase::Done : Phrase::Partial;
    }

    return Have{
        .phrase = phrase,
        .have = TorrentInfo::Storage{ have_bytes, TorrentInfo::Storage::Units::Bytes },
        .unverified = unverified,
        .wanted = TorrentInfo::Storage{ wanted_bytes, TorrentInfo::Storage::Units::Bytes },
        .done = TorrentInfo::Percent{ have_bytes, wanted_bytes },
        .available = TorrentInfo::Percent{ available_bytes, wanted_bytes },
    };
}

[[nodiscard]] std::optional<TorrentInfo::Size> sizes(Torrents const torrents) noexcept
{
    auto const total = sum(torrents, &Torrent::total_size);
    auto const file_count = sum(torrents, [](Torrent const& tor) { return uint64_t{ tor.file_count() }; });
    auto const piece_count = sum(torrents, [](Torrent const& tor) { return uint64_t{ tor.piece_count() }; });
    if (total.is_zero() && file_count == 0U && piece_count == 0U) {
        return {};
    }

    auto const piece_size = uniform_value(torrents, &Torrent::piece_size);
    return TorrentInfo::Size{
        .total = total,
        .file_count = file_count,
        .piece_count = piece_count,
        .piece_size = piece_size && *piece_size > 0U ? piece_size : std::nullopt,
    };
}

[[nodiscard]] TorrentInfo::Origin origin(Torrent const& tor) noexcept
{
    using Phrase = TorrentInfo::Origin::Phrase;

    auto const creator = tr_strv_strip(tor.creator().sv());
    auto const date = std::max(tor.date_created(), time_t{});
    auto const has_creator = !std::empty(creator);
    auto const has_date = date > 0;

    auto phrase = Phrase::Unknown;
    if (has_creator && has_date) {
        phrase = Phrase::CreatedByOn;
    } else if (has_creator) {
        phrase = Phrase::CreatedBy;
    } else if (has_date) {
        phrase = Phrase::CreatedOn;
    }

    return { .phrase = phrase, .creator = creator, .date = date };
}

} // namespace

std::optional<TorrentInfo> torrent_info(Torrents const torrents, time_t const now)
{
    if (std::empty(torrents)) {
        return {};
    }

    // a torrent without metadata has no sizes yet
    auto with_metadata_storage = std::vector<Torrent const*>{};
    auto with_metadata = torrents;
    if (!std::ranges::all_of(torrents, &Torrent::has_metadata)) {
        with_metadata_storage.reserve(std::size(torrents));
        std::ranges::copy_if(torrents, std::back_inserter(with_metadata_storage), &Torrent::has_metadata);
        with_metadata = with_metadata_storage;
    }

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

    // pooled strings compare by pointer, and the views point into the torrents' pool entries
    if (auto const location = uniform_value(torrents, &Torrent::download_dir)) {
        info.location = location->sv();
    }
    info.hash = uniform_value(torrents, &Torrent::hash_string);
    info.is_private = uniform_value(torrents, &Torrent::is_private);
    info.origin = uniform_value(torrents, [](Torrent const& tor) { return origin(tor); });
    info.added = uniform_value(torrents, [](Torrent const& tor) { return std::max(tor.added_date(), time_t{}); });
    if (auto const comment = uniform_value(torrents, &Torrent::comment)) {
        info.comment = comment->sv();
    }

    return info;
}

} // namespace tr::app
