// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstddef> // size_t
#include <cstdint> // uint64_t
#include <initializer_list>

#include <gtest/gtest.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include "test-fixtures.h"

using namespace tr::Values;

using BandwidthTest = ::tr::test::TransmissionTest;

TEST_F(BandwidthTest, allocateSkipsInactiveNodes)
{
    static auto constexpr Dir = tr_direction::Down;

    auto top = tr_bandwidth{ true };
    auto group = tr_bandwidth{ &top, true };
    auto torrent = tr_bandwidth{ &top };
    torrent.set_limited(Dir, true);
    torrent.set_desired_speed(Dir, Speed{ 2000, Speed::Units::Byps });
    auto peer = tr_bandwidth{ &torrent };

    top.allocate(500);
    EXPECT_EQ(1000U, peer.clamp(Dir, 5000U));
    peer.notify_bandwidth_consumed(Dir, 1000U, false, 10000U);
    EXPECT_EQ(0U, peer.clamp(Dir, 5000U));

    // an inactive node enforces no limit, and a pulse gives it no budget
    torrent.set_active(false);
    EXPECT_EQ(5000U, peer.clamp(Dir, 5000U));
    top.allocate(500);
    torrent.set_active(true);
    EXPECT_EQ(0U, peer.clamp(Dir, 5000U));
    top.allocate(500);
    EXPECT_EQ(1000U, peer.clamp(Dir, 5000U));

    // it stays inactive under a new parent
    peer.notify_bandwidth_consumed(Dir, 1000U, false, 10000U);
    torrent.set_active(false);
    torrent.set_parent(&group);
    top.allocate(500);
    torrent.set_active(true);
    EXPECT_EQ(0U, peer.clamp(Dir, 5000U));
    top.allocate(500);
    EXPECT_EQ(1000U, peer.clamp(Dir, 5000U));
}

TEST_F(BandwidthTest, hugeLimitAllocatesAHugeBudget)
{
    static auto constexpr Dir = tr_direction::Down;
    static auto constexpr Want = size_t{ 1'000'000U };

    // If the budgets for 500 ms wrap, they're 204 bytes in 32 bits and 448 bytes in 64 bits.
    for (auto const kbyps : { uint64_t{ 8'589'935U }, uint64_t{ 36'893'488'147'420U } }) {
        auto bandwidth = tr_bandwidth{};
        bandwidth.set_limited(Dir, true);
        bandwidth.set_desired_speed(Dir, Speed{ kbyps, Speed::Units::KByps });
        bandwidth.allocate(500);
        EXPECT_EQ(Want, bandwidth.clamp(Dir, Want)) << kbyps;
    }
}
