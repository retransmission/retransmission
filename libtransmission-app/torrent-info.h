// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstdint>
#include <ctime> // time_t
#include <optional>
#include <span>
#include <string_view>

#include "libtransmission/digest.h" // tr_sha1_string
#include "libtransmission/quark.h"

#include "libtransmission-app/torrent-status.h"
#include "libtransmission-app/torrent.h"

namespace tr::app
{

// What a details dialog's Info tab shows for some torrents: each field's values and,
// where a field has several sentences, which one. Each client words them.
// A field is nullopt where the torrents disagree, which the clients show as "Mixed",
// unless its comment says otherwise. The string views refer to the torrents.
struct TorrentInfo {
    using Percent = Torrent::Percent;
    using Ratio = Torrent::Ratio;
    using Storage = Torrent::Storage;

    // the fields these values come from
    static constexpr auto Fields = ActivityStatusFields |
        ErrorStatusFields |
        Torrent::metadata_percent_complete_fields() |
        Torrent::fields<TR_KEY_activity_date,
                        TR_KEY_added_date,
                        TR_KEY_comment,
                        TR_KEY_corrupt_ever,
                        TR_KEY_creator,
                        TR_KEY_date_created,
                        TR_KEY_desired_available,
                        TR_KEY_download_dir,
                        TR_KEY_downloaded_ever,
                        TR_KEY_eta,
                        TR_KEY_file_count,
                        TR_KEY_files,
                        TR_KEY_hash_string,
                        TR_KEY_have_unchecked,
                        TR_KEY_is_private,
                        TR_KEY_piece_count,
                        TR_KEY_piece_size,
                        TR_KEY_size_when_done,
                        TR_KEY_start_date,
                        TR_KEY_total_size,
                        TR_KEY_uploaded_ever>();

    // --- Activity

    struct RunningTime {
        enum class Phrase : uint8_t {
            Duration, // `seconds` since the torrents' shared start; every one is downloading or seeding
            State, // the State field's text: none is downloading or seeding
        };

        Phrase phrase = Phrase::State;
        int64_t seconds = 0;

        [[nodiscard]] constexpr bool operator==(RunningTime const&) const noexcept = default;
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

    // the most recently active torrent's last activity
    struct LastActivity {
        // how recent counts as now
        static constexpr auto NowSeconds = int64_t{ 5 };

        enum class Phrase : uint8_t {
            Never,
            Now,
            Ago, // `seconds` ago
        };

        Phrase phrase = Phrase::Never;
        int64_t seconds = 0;

        [[nodiscard]] constexpr bool operator==(LastActivity const&) const noexcept = default;
    };

    struct Error {
        std::optional<TorrentStatus> status; // `error_status()`, nullopt for no error

        [[nodiscard]] constexpr bool operator==(Error const&) const noexcept = default;
    };

    // The torrents' wanted files, counting only torrents with metadata.
    // Every client puts `available` in this field or its own.
    struct Have {
        enum class Phrase : uint8_t {
            Done, // every wanted byte, verified
            Partial, // nothing unverified
            Unverified, // some data is `unverified`
        };

        Phrase phrase = Phrase::Done;
        Storage have; // the wanted files' bytes on disk, verified or not
        Storage unverified; // wanted or not: sessions report no wanted-only count
        Storage wanted; // the wanted files' size
        Percent done; // of `wanted`
        Percent available; // of `wanted`, from this client and its peers

        [[nodiscard]] constexpr bool operator==(Have const&) const noexcept = default;
    };

    // the torrents with metadata, summed
    struct Size {
        Storage total;
        uint64_t file_count = 0U;
        uint64_t piece_count = 0U;
        // nullopt where the torrents' piece sizes differ or are not yet known
        std::optional<uint32_t>
            piece_size = {}; // NOLINT(readability-redundant-member-init): lets designated initializers omit it

        [[nodiscard]] constexpr bool operator==(Size const&) const noexcept = default;
    };

    struct Origin {
        enum class Phrase : uint8_t {
            CreatedByOn, // `creator`, `date`
            CreatedBy, // `creator`
            CreatedOn, // `date`
            Unknown,
        };

        Phrase phrase = Phrase::Unknown;
        // without surrounding whitespace
        std::string_view creator = {}; // NOLINT(readability-redundant-member-init): lets designated initializers omit it
        time_t date = 0;

        [[nodiscard]] constexpr bool operator==(Origin const&) const noexcept = default;
    };

    std::optional<TorrentStatus> state; // `activity_status()`
    std::optional<RunningTime> running_time;
    std::optional<RemainingTime> remaining_time;
    LastActivity last_activity;
    std::optional<Error> error;

    // nullopt, for "Unknown", while no torrent has metadata,
    // or until the details fetch brings every one's file list
    std::optional<Have> have;
    Storage downloaded;
    Storage discarded; // after failing a checksum
    Storage uploaded;
    Ratio ratio; // `uploaded` to the torrents' `Torrent::size_when_done()`

    // --- Details

    std::optional<Size> size; // nullopt, for "Unknown", while no torrent has metadata
    std::optional<std::string_view> location;
    std::optional<tr_sha1_string> hash;
    std::optional<bool> is_private;
    std::optional<Origin> origin;
    std::optional<time_t> added; // 0 if unknown
    std::optional<std::string_view> comment;
};

// What an Info tab shows for `torrents` at `now`, or nullopt if there are none.
[[nodiscard]] std::optional<TorrentInfo> torrent_info(std::span<Torrent const* const> torrents, time_t now);

} // namespace tr::app
