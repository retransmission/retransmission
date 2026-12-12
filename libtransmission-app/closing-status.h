// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#pragma once

#include <cstddef> // size_t
#include <cstdint> // int64_t, uint8_t, uint64_t
#include <string_view>

#include "libtransmission/macros.h" // TR_LIFETIMEBOUND
#include "libtransmission/transmission.h" // tr_disk_activity

namespace tr::app
{

// What a slow close is waiting for: a headline, and a detail line that has a number that moves.
// Each client maps each phrase to its own sentence, filled from the fields that phrase names.
struct ClosingStatus {
    enum class Headline : uint8_t {
        ShuttingDown,
        FinishingDiskWrites, // any disk work that isn't a move or a removal
        MovingFiles,
        DeletingFiles,
        ClosingConnections, // waiting for trackers to answer "stopped"
    };

    enum class Detail : uint8_t {
        None,
        Writing, // `torrent_name`, with `bytes_left` queued to write in all
        WritingWithOthers, // as `Writing`, with `other_writes` more in flight
        Moving, // `torrent_name` to `destination`, `done` of `total` bytes
        MovingFileOfFiles, // as `Moving`, on file `file_number` of `file_count`
        Removing, // `torrent_name`, `done` of `total` files
        TrackersReplied, // `done` of `total` trackers replied, with `seconds_left` until the close stops waiting
    };

    Headline headline = {};
    Detail detail = {};
    // NOLINTBEGIN(readability-redundant-member-init): lets designated initializers omit them
    std::string_view torrent_name = {};
    std::string_view destination = {};
    // NOLINTEND(readability-redundant-member-init)
    uint64_t done = 0U;
    uint64_t total = 0U;
    size_t file_number = 0U; // counting from 1
    size_t file_count = 0U;
    uint64_t bytes_left = 0U;
    size_t other_writes = 0U;
    int64_t seconds_left = 0;

    // moves, removals and renames waiting their turn, which a client
    // appends to the detail, or shows in its place when it is `None`
    size_t waiting_count = 0U;

    [[nodiscard]] constexpr bool operator==(ClosingStatus const&) const noexcept = default;
};

// The status of a close that reports `activity`, leading with the disk op that will take longest.
// The views refer to `activity`.
[[nodiscard]] ClosingStatus closing_status(tr_disk_activity const& activity TR_LIFETIMEBOUND) noexcept;

} // namespace tr::app
