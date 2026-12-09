// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // uint8_t
#include <optional>
#include <span>
#include <string_view>

#include <small/vector.hpp>

#include "libtransmission/macros.h" // TR_LIFETIMEBOUND
#include "libtransmission/quark.h"
#include "libtransmission/values.h"

#include "libtransmission-app/torrent-icon.h"
#include "libtransmission-app/torrent.h"

// The sentences that describe a torrent in a torrent row and in a details dialog, and the row's look.
// Each client maps a phrase to its own sentence, filled from the fields that phrase names,
// and a look to its own colours.

namespace tr::app
{

// What a torrent is doing, or what went wrong.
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

    // the count that picks the phrase's plural form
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

// What a row shows beside a torrent's status.
enum class TransferIndicator : uint8_t {
    None,
    Speeds, // the download and upload speeds
    SpeedUp, // the upload speed alone
    Stalled,
};

// How much of a torrent there is, and how much it has uploaded.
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

// The error, if the torrent has one. `message` refers to `tor`.
[[nodiscard]] std::optional<TorrentStatus> error_status(Torrent const& tor TR_LIFETIMEBOUND) noexcept;

// The status in a full row's status line: the error if there is one, else what the torrent is doing.
// `message` refers to `tor`.
[[nodiscard]] TorrentStatus torrent_status(Torrent const& tor TR_LIFETIMEBOUND) noexcept;

// A compact row's status: the ratio while the torrent transfers, else what it is doing.
[[nodiscard]] TorrentStatus compact_torrent_status(Torrent const& tor) noexcept;

// `None` unless the torrent is downloading or seeding.
[[nodiscard]] TransferIndicator transfer_indicator(Torrent const& tor) noexcept;

// The progress in a full row's progress line.
[[nodiscard]] TorrentProgress torrent_progress(Torrent const& tor);

// Whether a row tells the time left, `Torrent::eta()`: while the torrent downloads,
// or while it seeds toward a ratio goal.
[[nodiscard]] bool shows_time_left(Torrent const& tor);

// A part of a row's line of text. A client turns each part into its text
// and joins a line's parts with its separator.
enum class RowPart : uint8_t {
    Status, // `torrent_status()`
    CompactStatus, // `compact_torrent_status()`
    Progress, // `torrent_progress()`
    Transfer, // `transfer_indicator()`
    TimeLeft, // `Torrent::eta()`
};

using RowParts = small::max_size_vector<RowPart, 3>;

// A full row's progress line: the progress, then the time left if `shows_time_left()`.
[[nodiscard]] RowParts progress_line(Torrent const& tor);

// A full row's status line: the status, then the transfer indicator unless it is `None`.
[[nodiscard]] RowParts status_line(Torrent const& tor);

// A compact row's text: the transfer indicator unless it is `None`, the compact status,
// then the time left if `shows_time_left()`.
[[nodiscard]] RowParts compact_line(Torrent const& tor);

// How a torrent's row looks apart from its text. Each client picks the colours.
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
    bool dimmed = false; // paused
    bool error = false; // the text takes the error colour, except in a selected row

    [[nodiscard]] constexpr bool operator==(RowLook const&) const noexcept = default;
};

[[nodiscard]] RowLook row_look(Torrent const& tor);

// The state that a details dialog shows for `torrents`: one of `Paused`, `SeedingComplete`,
// the queued phrases, `Verifying`, `Downloading` or `Seeding`.
// Stopped torrents are `SeedingComplete` only if every one is finished.
// nullopt if they are doing different things, or if there are none.
[[nodiscard]] std::optional<TorrentStatus> activity_status(std::span<Torrent const* const> torrents) noexcept;

// The fields that each function above reads. A client redraws a row's text when one of them changes.
// Variables, not consteval functions, so each set is computed once: one constant expression
// that calls all of them as functions exceeds the compiler's step limit.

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

// plus `Torrent::eta()`
inline constexpr auto ShowsTimeLeftFields = Torrent::is_seeding_toward_ratio_fields() | Torrent::fields<TR_KEY_eta>();

// plus the fields that each part's text reads
inline constexpr auto ProgressLineFields = TorrentProgressFields | ShowsTimeLeftFields;

inline constexpr auto StatusLineFields = TorrentStatusFields | TransferIndicatorFields;

inline constexpr auto CompactLineFields = TransferIndicatorFields | CompactTorrentStatusFields | ShowsTimeLeftFields;

// the fields that `row_look()` reads for each member
inline constexpr auto RowToneFields = Torrent::fields<TR_KEY_status>();
inline constexpr auto RowBarFields = Torrent::activity_percent_done_fields();
inline constexpr auto RowDimmedFields = Torrent::fields<TR_KEY_status>();
inline constexpr auto RowErrorFields = Torrent::fields<TR_KEY_error>();

// The fields a torrent's row in the main window reads, full or compact: its icon, its name,
// its lines, and its look. A view repaints a row when one of them changes.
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
