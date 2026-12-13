// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/torrent-status.h"

#include <algorithm> // std::ranges::all_of()
#include <cstddef> // size_t
#include <optional>
#include <span>

#include "libtransmission/string-utils.h" // tr_strv_strip()
#include "libtransmission/types.h" // tr_stat, tr_torrent_activity
#include "libtransmission/values.h"

#include "libtransmission-app/torrent.h"
#include "libtransmission-app/uniform-value.h"

namespace tr::app
{
namespace
{

using Phrase = TorrentStatus::Phrase;
using ProgressPhrase = TorrentProgress::Phrase;

[[nodiscard]] constexpr Phrase activity_phrase(tr_torrent_activity const activity, bool const finished) noexcept
{
    switch (activity) {
    case TR_STATUS_CHECK_WAIT:
        return Phrase::QueuedToVerify;

    case TR_STATUS_CHECK:
        return Phrase::Verifying;

    case TR_STATUS_DOWNLOAD_WAIT:
        return Phrase::QueuedToDownload;

    case TR_STATUS_DOWNLOAD:
        return Phrase::Downloading;

    case TR_STATUS_SEED_WAIT:
        return Phrase::QueuedToSeed;

    case TR_STATUS_SEED:
        return Phrase::Seeding;

    case TR_STATUS_STOPPED:
        break;
    }

    return finished ? Phrase::SeedingComplete : Phrase::Paused;
}

[[nodiscard]] constexpr RowLook::Tone row_tone(tr_torrent_activity const activity) noexcept
{
    using Tone = RowLook::Tone;

    switch (activity) {
    case TR_STATUS_DOWNLOAD:
        return Tone::Downloading;

    case TR_STATUS_SEED:
        return Tone::Seeding;

    case TR_STATUS_STOPPED:
    case TR_STATUS_CHECK_WAIT:
    case TR_STATUS_CHECK:
    case TR_STATUS_DOWNLOAD_WAIT:
    case TR_STATUS_SEED_WAIT:
        break;
    }

    return Tone::Idle;
}

[[nodiscard]] constexpr std::optional<Phrase> error_phrase(tr_stat::Error const error) noexcept
{
    switch (error) {
    case tr_stat::Error::Ok:
        return {};

    case tr_stat::Error::TrackerWarning:
        return Phrase::TrackerWarning;

    case tr_stat::Error::TrackerError:
        return Phrase::TrackerError;

    case tr_stat::Error::LocalError:
        break;
    }

    // also a kind that this build doesn't name, e.g. from a newer session: its message says what went wrong
    return Phrase::LocalError;
}

// a torrent that is stopped, verifying, or queued
[[nodiscard]] TorrentStatus idle_status(Torrent const& tor) noexcept
{
    if (tor.is_verifying()) {
        return { .phrase = Phrase::VerifyingProgress, .percent = tor.recheck_progress() };
    }

    return { .phrase = activity_phrase(tor.activity(), tor.is_finished()) };
}

[[nodiscard]] TorrentStatus downloading_status(Torrent const& tor) noexcept
{
    auto const connected = size_t{ tor.peers_connected() };
    if (auto const metadata = tor.metadata_percent_complete(); !metadata.is_complete()) {
        return { .phrase = Phrase::DownloadingMetadata, .active_count = connected, .percent = metadata };
    }

    auto const peers = size_t{ tor.peers_sending_to_us() };
    auto const webseeds = size_t{ tor.webseeds_sending_to_us() };

    // `peers_connected` leaves out webseeds
    if (peers != 0U && webseeds != 0U) {
        return { .phrase = Phrase::DownloadingFromPeersAndWebseeds,
                 .active_count = tor.active_peers_down(),
                 .connected_count = connected + webseeds };
    }

    if (webseeds != 0U) {
        return { .phrase = Phrase::DownloadingFromWebseeds, .active_count = webseeds };
    }

    return { .phrase = Phrase::DownloadingFromPeers, .active_count = peers, .connected_count = connected };
}

} // namespace

std::optional<TorrentStatus> error_status(Torrent const& tor) noexcept
{
    if (auto const phrase = error_phrase(tor.error_code())) {
        // a tracker's failure reason can end in a newline, which would make a row two lines tall
        return TorrentStatus{ .phrase = *phrase, .message = tr_strv_strip(tor.error_string().sv()) };
    }

    return {};
}

TorrentStatus torrent_status(Torrent const& tor) noexcept
{
    if (auto const status = error_status(tor)) {
        return *status;
    }

    if (tor.is_downloading()) {
        return downloading_status(tor);
    }

    if (tor.is_seeding()) {
        return { .phrase = Phrase::SeedingToPeers,
                 .active_count = tor.peers_getting_from_us(),
                 .connected_count = tor.peers_connected() };
    }

    return idle_status(tor);
}

TorrentStatus compact_torrent_status(Torrent const& tor) noexcept
{
    if (tor.is_ready_to_transfer()) {
        return { .phrase = Phrase::Ratio, .ratio = tor.upload_ratio() };
    }

    return idle_status(tor);
}

TransferIndicator transfer_indicator(Torrent const& tor) noexcept
{
    if (!tor.is_ready_to_transfer()) {
        return TransferIndicator::None;
    }

    if (tor.shows_speed_down()) {
        return TransferIndicator::Speeds;
    }

    if (tor.shows_speed_up()) {
        return TransferIndicator::SpeedUp;
    }

    return tor.is_stalled() ? TransferIndicator::Stalled : TransferIndicator::None;
}

TorrentProgress torrent_progress(Torrent const& tor)
{
    if (auto const metadata = tor.metadata_percent_complete(); !metadata.is_complete()) {
        return { .phrase = ProgressPhrase::Metadata, .percent = metadata };
    }

    if (!tor.is_done()) {
        return { .phrase = ProgressPhrase::Downloading,
                 .have = tor.have_total(),
                 .size = tor.size_when_done(),
                 .percent = tor.percent_done() };
    }

    auto const seed_ratio = tor.effective_seed_ratio();
    auto progress = TorrentProgress{ .uploaded = tor.uploaded_ever(), .ratio = tor.upload_ratio() };
    if (seed_ratio) {
        progress.seed_ratio = tr::Values::Ratio::from_double(*seed_ratio);
    }

    if (tor.is_seed()) {
        progress.phrase = seed_ratio ? ProgressPhrase::SeedWithGoal : ProgressPhrase::Seed;
        progress.size = tor.have_total();
    } else {
        progress.phrase = seed_ratio ? ProgressPhrase::PartialSeedWithGoal : ProgressPhrase::PartialSeed;
        progress.have = tor.have_total();
        progress.size = tor.total_size();
        progress.percent = tor.percent_complete();
    }

    return progress;
}

bool shows_time_left(Torrent const& tor)
{
    return tor.is_downloading() || tor.is_seeding_toward_ratio();
}

RemainingTime remaining_time(Torrent const& tor) noexcept
{
    if (auto const eta = tor.eta()) {
        return { .phrase = RemainingTime::Phrase::Duration, .seconds = *eta };
    }

    return { .phrase = RemainingTime::Phrase::Unknown };
}

RowParts progress_line(Torrent const& tor)
{
    auto parts = RowParts{ RowPart::Progress };
    if (shows_time_left(tor)) {
        parts.push_back(RowPart::TimeLeft);
    }
    return parts;
}

RowParts status_line(Torrent const& tor)
{
    auto parts = RowParts{ RowPart::Status };
    if (transfer_indicator(tor) != TransferIndicator::None) {
        parts.push_back(RowPart::Transfer);
    }
    return parts;
}

RowParts compact_line(Torrent const& tor)
{
    auto parts = RowParts{};
    if (transfer_indicator(tor) != TransferIndicator::None) {
        parts.push_back(RowPart::Transfer);
    }
    parts.push_back(RowPart::CompactStatus);
    if (shows_time_left(tor)) {
        parts.push_back(RowPart::TimeLeft);
    }
    return parts;
}

RowLook row_look(Torrent const& tor)
{
    return {
        .tone = row_tone(tor.activity()),
        .bar = tor.activity_percent_done(),
        .dimmed = tor.is_paused(),
        .error = tor.has_error(),
    };
}

std::optional<TorrentStatus> activity_status(std::span<Torrent const* const> const torrents) noexcept
{
    auto const activity = uniform_value(torrents, &Torrent::activity);
    if (!activity) {
        return {};
    }

    auto const finished = *activity == TR_STATUS_STOPPED && std::ranges::all_of(torrents, &Torrent::is_finished);
    return TorrentStatus{ .phrase = activity_phrase(*activity, finished) };
}

} // namespace tr::app
