// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <chrono>
#include <cstdint>
#include <ostream>
#include <string_view>

#include <gtest/gtest.h>

#include <libtransmission/transmission.h>

#include "libtransmission-app/closing-status.h"

using namespace std::literals;
using tr::app::closing_status;
using tr::app::ClosingStatus;
using Detail = ClosingStatus::Detail;
using Headline = ClosingStatus::Headline;
using Kind = tr_disk_activity::Op::Kind;

namespace tr::app
{
// so failures print the status instead of its bytes
// NOLINTNEXTLINE(misc-use-internal-linkage, readability-identifier-naming): ADL for gtest
void PrintTo(ClosingStatus const& status, std::ostream* os)
{
    *os << "{ headline " << static_cast<int>(status.headline) << ", detail " << static_cast<int>(status.detail) << ", name '"
        << status.torrent_name << "', destination '" << status.destination << "', done " << status.done << ", total "
        << status.total << ", file " << status.file_number << " of " << status.file_count << ", bytes_left "
        << status.bytes_left << ", other_writes " << status.other_writes << ", seconds_left " << status.seconds_left
        << ", waiting " << status.waiting_count << " }";
}
} // namespace tr::app

namespace
{
[[nodiscard]] tr_disk_activity::Op make_op(
    Kind const kind,
    std::string_view const name,
    uint64_t const done,
    uint64_t const total)
{
    auto op = tr_disk_activity::Op{};
    op.kind = kind;
    op.torrent_name = name;
    op.done = done;
    op.total = total;
    return op;
}

[[nodiscard]] tr_disk_activity draining()
{
    auto activity = tr_disk_activity{};
    activity.phase = tr_close_phase::DrainingDisk;
    return activity;
}
} // namespace

TEST(ClosingStatusTest, aMoveLeadsAndShowsItsFiles)
{
    auto activity = draining();
    activity.queued_write_bytes = 1000U;
    activity.in_flight.emplace_back(make_op(Kind::Write, "written", 0U, 1000U));
    auto move = make_op(Kind::Move, "Fedora", 1'200'000'000U, 4'700'000'000U);
    move.destination = "/media";
    move.file_index = 2U;
    move.file_count = 12U;
    activity.in_flight.emplace_back(move);

    auto const expected = ClosingStatus{ .headline = Headline::MovingFiles,
                                         .detail = Detail::MovingFileOfFiles,
                                         .torrent_name = "Fedora",
                                         .destination = "/media",
                                         .done = 1'200'000'000U,
                                         .total = 4'700'000'000U,
                                         .file_number = 3U,
                                         .file_count = 12U };
    EXPECT_EQ(expected, closing_status(activity));
}

TEST(ClosingStatusTest, aOneFileMoveCountsOnlyBytes)
{
    auto activity = draining();
    auto move = make_op(Kind::Move, "Fedora", 100U, 400U);
    move.destination = "/media";
    move.file_count = 1U;
    activity.in_flight.emplace_back(move);

    EXPECT_EQ(Detail::Moving, closing_status(activity).detail);
}

TEST(ClosingStatusTest, aRemovalLeadsWrites)
{
    auto activity = draining();
    activity.queued_write_bytes = 1000U;
    activity.in_flight.emplace_back(make_op(Kind::Write, "written", 0U, 1000U));
    activity.in_flight.emplace_back(make_op(Kind::Remove, "Linux ISOs", 1204U, 3000U));
    activity.queued_admin_count = 2U;

    auto const expected = ClosingStatus{ .headline = Headline::DeletingFiles,
                                         .detail = Detail::Removing,
                                         .torrent_name = "Linux ISOs",
                                         .done = 1204U,
                                         .total = 3000U,
                                         .waiting_count = 2U };
    EXPECT_EQ(expected, closing_status(activity));
}

// The write with the most left leads, while the bytes left count every queued write.
TEST(ClosingStatusTest, writesCountTheOthersAndTheBytesLeft)
{
    auto activity = draining();
    activity.queued_write_bytes = 120'000'000U;
    activity.in_flight.emplace_back(make_op(Kind::Write, "small", 0U, 16'384U));
    activity.in_flight.emplace_back(make_op(Kind::Write, "big", 0U, 1'048'576U));
    activity.in_flight.emplace_back(make_op(Kind::Write, "medium", 0U, 65'536U));

    auto const expected = ClosingStatus{ .headline = Headline::FinishingDiskWrites,
                                         .detail = Detail::WritingWithOthers,
                                         .torrent_name = "big",
                                         .bytes_left = 120'000'000U,
                                         .other_writes = 2U };
    EXPECT_EQ(expected, closing_status(activity));
}

TEST(ClosingStatusTest, aLoneWriteHasNoOthers)
{
    auto activity = draining();
    activity.queued_write_bytes = 4096U;
    activity.in_flight.emplace_back(make_op(Kind::Write, "lone", 0U, 4096U));

    auto const expected = ClosingStatus{ .headline = Headline::FinishingDiskWrites,
                                         .detail = Detail::Writing,
                                         .torrent_name = "lone",
                                         .bytes_left = 4096U };
    EXPECT_EQ(expected, closing_status(activity));
}

// e.g. a rename, or ops whose numbers haven't started
TEST(ClosingStatusTest, anOpWithNoMovingNumberHasNoDetail)
{
    auto activity = draining();
    activity.in_flight.emplace_back(make_op(Kind::Rename, "name", 0U, 0U));
    EXPECT_EQ(ClosingStatus{ .headline = Headline::FinishingDiskWrites }, closing_status(activity));

    activity.in_flight = { make_op(Kind::Move, "name", 0U, 0U) };
    EXPECT_EQ(ClosingStatus{ .headline = Headline::MovingFiles }, closing_status(activity));

    activity.in_flight = { make_op(Kind::Remove, "name", 0U, 0U) };
    EXPECT_EQ(ClosingStatus{ .headline = Headline::DeletingFiles }, closing_status(activity));

    activity.in_flight = { make_op(Kind::Write, "name", 0U, 4096U) };
    EXPECT_EQ(ClosingStatus{ .headline = Headline::FinishingDiskWrites }, closing_status(activity));
}

TEST(ClosingStatusTest, torrentsWaitingTheirTurnAreDiskWork)
{
    auto activity = tr_disk_activity{};
    activity.phase = tr_close_phase::Quiescing;
    activity.queued_admin_count = 3U;

    EXPECT_EQ((ClosingStatus{ .headline = Headline::FinishingDiskWrites, .waiting_count = 3U }), closing_status(activity));
}

TEST(ClosingStatusTest, trackersCountDown)
{
    auto activity = tr_disk_activity{};
    activity.phase = tr_close_phase::WaitingTrackers;
    activity.trackers_total = 12U;
    activity.trackers_pending = 9U;
    activity.trackers_time_left = 6s;

    auto const expected = ClosingStatus{ .headline = Headline::ClosingConnections,
                                         .detail = Detail::TrackersReplied,
                                         .done = 3U,
                                         .total = 12U,
                                         .seconds_left = 6 };
    EXPECT_EQ(expected, closing_status(activity));
}

// The trackers may not all have replied, but the close has stopped waiting for them.
TEST(ClosingStatusTest, teardownDoesntCountDownTheTrackers)
{
    auto activity = tr_disk_activity{};
    activity.phase = tr_close_phase::TearingDown;
    activity.trackers_total = 12U;
    activity.trackers_pending = 9U;

    EXPECT_EQ(ClosingStatus{}, closing_status(activity));
}

TEST(ClosingStatusTest, otherwiseItsJustShuttingDown)
{
    auto activity = tr_disk_activity{};
    activity.phase = tr_close_phase::Finalizing;

    EXPECT_EQ((ClosingStatus{ .headline = Headline::ShuttingDown, .detail = Detail::None }), closing_status(activity));
}
