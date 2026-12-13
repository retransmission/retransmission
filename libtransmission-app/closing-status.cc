// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include "libtransmission-app/closing-status.h"

#include <algorithm> // std::min(), std::ranges::count(), std::ranges::min_element()
#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <iterator> // std::end()
#include <tuple>
#include <vector>

#include "libtransmission/transmission.h" // tr_close_phase, tr_disk_activity

namespace tr::app
{
namespace
{

using Detail = ClosingStatus::Detail;
using Headline = ClosingStatus::Headline;
using Op = tr_disk_activity::Op;
using Kind = Op::Kind;

// moves take longest, so they lead
[[nodiscard]] constexpr int rank(Kind const kind) noexcept
{
    switch (kind) {
    case Kind::Move:
        return 0;
    case Kind::Remove:
        return 1;
    case Kind::Write:
        return 2;
    case Kind::Rename:
        return 3;
    case Kind::Close:
        return 4;
    }
    return 5;
}

[[nodiscard]] constexpr uint64_t remaining(Op const& op) noexcept
{
    return op.total - std::min(op.done, op.total);
}

// the op that will take longest: the slowest kind, then the most left to do
[[nodiscard]] Op const* pick(std::vector<Op> const& ops) noexcept
{
    auto const it = std::ranges::min_element(ops, [](Op const& a, Op const& b) {
        return std::tuple{ rank(a.kind), remaining(b) } < std::tuple{ rank(b.kind), remaining(a) };
    });
    return it != std::end(ops) ? &*it : nullptr;
}

[[nodiscard]] constexpr Headline headline_for(Op const* const op) noexcept
{
    if (op != nullptr && op->kind == Kind::Move) {
        return Headline::MovingFiles;
    }

    if (op != nullptr && op->kind == Kind::Remove) {
        return Headline::DeletingFiles;
    }

    return Headline::FinishingDiskWrites;
}

// `None` unless it has a number that moves
[[nodiscard]] ClosingStatus describe(Op const& op, tr_disk_activity const& activity) noexcept
{
    switch (op.kind) {
    case Kind::Write:
        if (activity.queued_write_bytes == 0U) {
            break;
        }
        // `op` is one of the writes
        if (auto const others = static_cast<size_t>(std::ranges::count(activity.in_flight, Kind::Write, &Op::kind)) - 1U;
            others > 0U) {
            return { .detail = Detail::WritingWithOthers,
                     .torrent_name = op.torrent_name,
                     .bytes_left = activity.queued_write_bytes,
                     .other_writes = others };
        }
        return { .detail = Detail::Writing, .torrent_name = op.torrent_name, .bytes_left = activity.queued_write_bytes };

    case Kind::Move:
        if (op.total == 0U) {
            break;
        }
        return { .detail = op.file_count > 1U ? Detail::MovingFileOfFiles : Detail::Moving,
                 .torrent_name = op.torrent_name,
                 .destination = op.destination,
                 .done = op.done,
                 .total = op.total,
                 .file_number = op.file_index + 1U,
                 .file_count = op.file_count };

    case Kind::Remove:
        if (op.total == 0U) {
            break;
        }
        return { .detail = Detail::Removing, .torrent_name = op.torrent_name, .done = op.done, .total = op.total };

    case Kind::Rename:
    case Kind::Close:
        break;
    }

    return {};
}

} // namespace

ClosingStatus closing_status(tr_disk_activity const& activity) noexcept
{
    auto const* const op = pick(activity.in_flight);

    if (op != nullptr || activity.queued_admin_count != 0U || activity.phase == tr_close_phase::DrainingDisk) {
        auto status = op != nullptr ? describe(*op, activity) : ClosingStatus{};
        status.headline = headline_for(op);
        status.waiting_count = activity.queued_admin_count;
        return status;
    }

    // only while the close waits on them; by teardown it has stopped waiting, replied or not
    if (activity.phase == tr_close_phase::WaitingTrackers && activity.trackers_total != 0U) {
        return { .headline = Headline::ClosingConnections,
                 .detail = Detail::TrackersReplied,
                 .done = activity.trackers_total - std::min(activity.trackers_pending, activity.trackers_total),
                 .total = activity.trackers_total,
                 .seconds_left = activity.trackers_time_left.count() };
    }

    return {};
}

} // namespace tr::app
