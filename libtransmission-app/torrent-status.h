// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // int64_t, uint8_t
#include <optional>
#include <span>
#include <string_view>

#include <small/vector.hpp>

#include "libtransmission/macros.h" // TR_LIFETIMEBOUND
#include "libtransmission/quark.h"
#include "libtransmission/values.h"

#include "libtransmission-app/torrent-icon.h"
#include "libtransmission-app/torrent.h"

// Each client maps a phrase to its own sentence, filled from the fields that phrase names,
// and a look to its own colours.

namespace tr::app
{

struct TorrentStatus {
    enum class Phrase : uint8_t {
        // a torrent that isn't transferring
        Paused,
        SeedingComplete, // stopped after reaching its seed ratio or idle limit
        QueuedToVerify,
        QueuedToDownload,
        QueuedToSeed,
        VerifyingProgress, // `percent` of the local data tested

        // a details dialog's state, which shows no counts
        Verifying,
        Downloading,
        Seeding,

        // a transferring torrent's full row
        DownloadingMetadata, // from `active_count` connected peers, `percent` of the metadata done
        DownloadingFromPeers, // from `active_count` of `connected_count` connected peers
        DownloadingFromWebseeds, // from `active_count` webseeds
        DownloadingFromPeersAndWebseeds, // from `active_count` of `connected_count` connected peers and webseeds
        SeedingToPeers, // to `active_count` of `connected_count` connected peers

        // a transferring torrent's compact row
        Ratio, // `ratio`

        // an error, with `message`
        TrackerWarning,
        TrackerError,
        LocalError,
    };

    Phrase phrase = {};
    size_t active_count = 0U;
    size_t connected_count = 0U;
    // NOLINTBEGIN(readability-redundant-member-init): lets designated initializers omit them
    tr::Values::Percent percent = {};
    tr::Values::Ratio ratio = {};
    std::string_view message = {};
    // NOLINTEND(readability-redundant-member-init)

    [[nodiscard]] constexpr size_t plural_count() const noexcept
    {
        switch (phrase) {
        case Phrase::DownloadingFromPeers:
        case Phrase::DownloadingFromPeersAndWebseeds:
        case Phrase::SeedingToPeers:
            return connected_count;

        default:
            return active_count;
        }
    }

    [[nodiscard]] constexpr bool operator==(TorrentStatus const&) const noexcept = default;
};

enum class TransferIndicator : uint8_t {
    None,
    Speeds, // the download and upload speeds
    SpeedUp, // the upload speed alone
    Stalled,
};

struct TorrentProgress {
    enum class Phrase : uint8_t {
        Metadata, // `percent` of a magnet's metadata
        Downloading, // `have` of `size` (`percent`)
        PartialSeed, // `have` of `size` (`percent`), uploaded `uploaded` (`ratio`)
        PartialSeedWithGoal, // as `PartialSeed`, toward `seed_ratio`
        Seed, // `size`, uploaded `uploaded` (`ratio`)
        SeedWithGoal, // as `Seed`, toward `seed_ratio`
    };

    // NOLINTBEGIN(readability-redundant-member-init): lets designated initializers omit them
    Phrase phrase = {};
    tr::Values::Storage have = {};
    tr::Values::Storage size = {};
    tr::Values::Percent percent = {};
    tr::Values::Storage uploaded = {};
    tr::Values::Ratio ratio = {};
    tr::Values::Ratio seed_ratio = {};
    // NOLINTEND(readability-redundant-member-init)

    [[nodiscard]] constexpr bool operator==(TorrentProgress const&) const noexcept = default;
};

struct RemainingTime {
    enum class Phrase : uint8_t {
        Duration, // `seconds`
        Unknown,
    };

    Phrase phrase = Phrase::Unknown;
    int64_t seconds = 0;

    [[nodiscard]] constexpr bool operator==(RemainingTime const&) const noexcept = default;
};

// The error, if the torrent has one. `message` refers to `tor`.
[[nodiscard]] std::optional<TorrentStatus> error_status(Torrent const& tor TR_LIFETIMEBOUND) noexcept;

// the error if there is one, else what the torrent is doing; `message` refers to `tor`
[[nodiscard]] TorrentStatus torrent_status(Torrent const& tor TR_LIFETIMEBOUND) noexcept;

// A compact row's status: the ratio while the torrent transfers, else what it is doing.
[[nodiscard]] TorrentStatus compact_torrent_status(Torrent const& tor) noexcept;

// `None` unless the torrent is downloading or seeding.
[[nodiscard]] TransferIndicator transfer_indicator(Torrent const& tor) noexcept;

[[nodiscard]] TorrentProgress torrent_progress(Torrent const& tor);

// while the torrent downloads, or seeds toward a ratio goal
[[nodiscard]] bool shows_time_left(Torrent const& tor);

// `Torrent::eta()`, or `Unknown` without one
[[nodiscard]] RemainingTime remaining_time(Torrent const& tor) noexcept;

// a client turns each part into text and joins a line's parts with its separator
enum class RowPart : uint8_t {
    Status, // `torrent_status()`
    CompactStatus, // `compact_torrent_status()`
    Progress, // `torrent_progress()`
    Transfer, // `transfer_indicator()`
    TimeLeft, // `remaining_time()`
};

using RowParts = small::max_size_vector<RowPart, 3>;

// A full row's progress line: the progress, then the time left if `shows_time_left()`.
[[nodiscard]] RowParts progress_line(Torrent const& tor);

// A full row's status line: the status, then the transfer indicator unless it is `None`.
[[nodiscard]] RowParts status_line(Torrent const& tor);

// the transfer indicator unless `None`, the compact status, then the time left if shown
[[nodiscard]] RowParts compact_line(Torrent const& tor);

// Goes between a compact line's parts. Spaces, because the full rows' " - " reads there
// as part of the text after it: "- 7 hours left".
inline constexpr auto CompactLineSeparator = std::string_view{ "    " };

struct RowLook {
    // the progress bar's colour
    enum class Tone : uint8_t {
        Idle, // stopped, verifying or queued
        Downloading,
        Seeding,
    };

    Tone tone = {};
    // NOLINTNEXTLINE(readability-redundant-member-init): lets designated initializers omit it
    tr::Values::Percent bar = {}; // the bar's fill, and its label if it has one: `Torrent::activity_percent_done()`
    bool dimmed = false; // paused: the icon, the text and the bar dim
    bool error = false; // the icon carries the error emblem, and the text takes the error colour except in a selected row

    [[nodiscard]] constexpr bool operator==(RowLook const&) const noexcept = default;
};

[[nodiscard]] RowLook row_look(Torrent const& tor);

// One of `Paused`, `SeedingComplete`, the queued phrases, `Verifying`, `Downloading` or `Seeding`;
// nullopt if the torrents are doing different things, or there are none.
// Stopped torrents are `SeedingComplete` only if every one is finished.
[[nodiscard]] std::optional<TorrentStatus> activity_status(std::span<Torrent const* const> torrents) noexcept;

// The fields each function above reads. Variables, not consteval functions: one constant
// expression calling them all as functions exceeds the compiler's step limit.

inline constexpr auto ErrorStatusFields = Torrent::fields<TR_KEY_error, TR_KEY_error_string>();

inline constexpr auto ActivityStatusFields = Torrent::fields<TR_KEY_is_finished, TR_KEY_status>();

inline constexpr auto CompactTorrentStatusFields = ActivityStatusFields |
    Torrent::recheck_progress_fields() |
    Torrent::fields<TR_KEY_upload_ratio>();

inline constexpr auto TorrentStatusFields = ErrorStatusFields |
    ActivityStatusFields |
    Torrent::active_peers_down_fields() |
    Torrent::metadata_percent_complete_fields() |
    Torrent::recheck_progress_fields() |
    Torrent::fields<TR_KEY_peers_connected, TR_KEY_peers_getting_from_us>();

// plus the speeds that the indicator stands for
inline constexpr auto TransferIndicatorFields = Torrent::shows_speed_fields() |
    Torrent::fields<TR_KEY_is_stalled, TR_KEY_rate_download, TR_KEY_rate_upload, TR_KEY_status>();

inline constexpr auto TorrentProgressFields = Torrent::effective_seed_ratio_fields() |
    Torrent::have_total_fields() |
    Torrent::is_seed_fields() |
    Torrent::percent_complete_fields() |
    Torrent::percent_done_fields() |
    Torrent::fields<TR_KEY_upload_ratio, TR_KEY_uploaded_ever>();

inline constexpr auto ShowsTimeLeftFields = Torrent::is_seeding_toward_ratio_fields();

inline constexpr auto RemainingTimeFields = Torrent::fields<TR_KEY_eta>();

// plus the fields that each part's text reads
inline constexpr auto ProgressLineFields = TorrentProgressFields | ShowsTimeLeftFields | RemainingTimeFields;

inline constexpr auto StatusLineFields = TorrentStatusFields | TransferIndicatorFields;

inline constexpr auto CompactLineFields = TransferIndicatorFields |
    CompactTorrentStatusFields |
    ShowsTimeLeftFields |
    RemainingTimeFields;

// the fields that `row_look()` reads for each member
inline constexpr auto RowToneFields = Torrent::fields<TR_KEY_status>();
inline constexpr auto RowBarFields = Torrent::activity_percent_done_fields();
inline constexpr auto RowDimmedFields = Torrent::fields<TR_KEY_status>();
inline constexpr auto RowErrorFields = Torrent::fields<TR_KEY_error>();

// the fields a main-window row reads, full or compact; a view repaints a row when one changes
inline constexpr auto TorrentRowFields = TorrentIconFields |
    CompactLineFields |
    ProgressLineFields |
    StatusLineFields |
    RowToneFields |
    RowBarFields |
    RowDimmedFields |
    RowErrorFields |
    Torrent::fields<TR_KEY_name>();

} // namespace tr::app
