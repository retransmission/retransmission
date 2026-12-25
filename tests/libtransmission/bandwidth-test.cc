// This file Copyright © Mnemosaic LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosaic LLC.
// License text can be found in the licenses/ folder.

#include <cstdint>

#include <gtest/gtest.h>

#include <libtransmission/bandwidth.h>
#include <libtransmission/types.h>
#include <libtransmission/values.h>

#include "test-fixtures.h"

using namespace tr::detail;
using namespace tr::Values;

using BandwidthTest = ::tr::test::TransmissionTest;

TEST_F(BandwidthTest, idleNodesStayUnlinkedWhilePreservingParentTraversal)
{
    auto top = tr_bandwidth{ true };
    top.set_limited(tr_direction::Down, true);
    top.set_desired_speed(tr_direction::Down, Speed{ 2000, Speed::Units::Byps });

    auto group = tr_bandwidth{ &top, true };
    auto torrent = tr_bandwidth{ &group };
    auto webseed = tr_bandwidth{ &torrent };

    EXPECT_FALSE(tr_bandwidthIsLinked(group));
    EXPECT_FALSE(tr_bandwidthIsLinked(torrent));
    EXPECT_FALSE(tr_bandwidthIsLinked(webseed));
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(top));

    // Parent limits and consumption accounting still walk up through parent_ while unlinked.
    top.allocate(500);
    EXPECT_EQ(1000U, torrent.clamp(tr_direction::Down, 5000U));
    EXPECT_EQ(1000U, webseed.clamp(tr_direction::Down, 5000U));

    auto const now = uint64_t{ 10000U };
    webseed.notify_bandwidth_consumed(tr_direction::Down, 400U, false, now);
    EXPECT_EQ(600U, top.clamp(tr_direction::Down, 5000U));
    EXPECT_GT(torrent.get_raw_speed(now, tr_direction::Down).base_quantity(), 0U);
    EXPECT_GT(group.get_raw_speed(now, tr_direction::Down).base_quantity(), 0U);
    EXPECT_GT(top.get_raw_speed(now, tr_direction::Down).base_quantity(), 0U);
}

TEST_F(BandwidthTest, linksAndUnlinksSubtreeWithActiveLeaves)
{
    auto top = tr_bandwidth{ true };
    auto group = tr_bandwidth{ &top, true };
    auto torrent = tr_bandwidth{ &group };

    {
        auto leaf1 = tr_bandwidth{ &torrent };
        auto leaf2 = tr_bandwidth{ &torrent };
        EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(top));

        leaf1.set_active(true);
        EXPECT_TRUE(tr_bandwidthIsLinked(leaf1));
        EXPECT_TRUE(tr_bandwidthIsLinked(torrent));
        EXPECT_TRUE(tr_bandwidthIsLinked(group));
        EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(top));
        EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(group));
        EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(torrent));

        leaf2.set_active(true);
        EXPECT_EQ(2U, tr_bandwidthLinkedChildCount(torrent));

        leaf1.set_active(false);
        EXPECT_FALSE(tr_bandwidthIsLinked(leaf1));
        EXPECT_TRUE(tr_bandwidthIsLinked(torrent));
        EXPECT_TRUE(tr_bandwidthIsLinked(group));
        EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(torrent));
    }

    // Destroying the last active leaf unlinks its idle ancestors.
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(torrent));
    EXPECT_FALSE(tr_bandwidthIsLinked(torrent));
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(group));
    EXPECT_FALSE(tr_bandwidthIsLinked(group));
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(top));
}

TEST_F(BandwidthTest, reparentsIdleAndActiveNodesCleanly)
{
    auto top = tr_bandwidth{ true };
    auto group_a = tr_bandwidth{ &top, true };
    auto group_b = tr_bandwidth{ &top, true };
    auto torrent = tr_bandwidth{ &group_a };

    // Idle reparenting keeps both groups unlinked.
    torrent.set_parent(&group_b);
    EXPECT_FALSE(tr_bandwidthIsLinked(torrent));
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(top));

    auto leaf = tr_bandwidth{ &torrent };
    leaf.set_active(true);
    EXPECT_TRUE(tr_bandwidthIsLinked(group_b));
    EXPECT_FALSE(tr_bandwidthIsLinked(group_a));
    EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(top));

    // Moving an active torrent unlinks the vacated group and links the new one.
    torrent.set_parent(&group_a);
    EXPECT_TRUE(tr_bandwidthIsLinked(group_a));
    EXPECT_FALSE(tr_bandwidthIsLinked(group_b));
    EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(top));

    torrent.set_parent(&top);
    EXPECT_FALSE(tr_bandwidthIsLinked(group_a));
    EXPECT_TRUE(tr_bandwidthIsLinked(torrent));
    EXPECT_EQ(1U, tr_bandwidthLinkedChildCount(top));
}

TEST_F(BandwidthTest, rateLimitedNodeInitializesBudgetOnRelinkWithoutDoubleRefill)
{
    auto top = tr_bandwidth{ true };
    auto group = tr_bandwidth{ &top, true };
    group.set_limited(tr_direction::Up, true);
    group.set_desired_speed(tr_direction::Up, Speed{ 4000, Speed::Units::Byps });

    auto torrent = tr_bandwidth{ &group };
    torrent.set_limited(tr_direction::Up, true);
    torrent.set_desired_speed(tr_direction::Up, Speed{ 2000, Speed::Units::Byps });

    // Pulse while torrent and group are unlinked.
    top.allocate(500);
    EXPECT_EQ(0U, tr_bandwidthLinkedChildCount(top));

    // Attaching an active leaf mid-pulse initializes bytes_left_ for both torrent and group.
    auto leaf = tr_bandwidth{ &torrent };
    leaf.set_active(true);
    EXPECT_EQ(1000U, leaf.clamp(tr_direction::Up, 5000U));

    // Consuming budget and churning the leaf within the same pulse does not grant another budget.
    leaf.notify_bandwidth_consumed(tr_direction::Up, 700U, false, 10000U);
    EXPECT_EQ(300U, leaf.clamp(tr_direction::Up, 5000U));

    leaf.set_active(false);
    EXPECT_FALSE(tr_bandwidthIsLinked(torrent));
    EXPECT_FALSE(tr_bandwidthIsLinked(group));

    leaf.set_active(true);
    EXPECT_EQ(300U, leaf.clamp(tr_direction::Up, 5000U));

    // After a new pulse while unlinked, relinking grants a fresh budget.
    leaf.set_active(false);
    top.allocate(500);
    leaf.set_active(true);
    EXPECT_EQ(1000U, leaf.clamp(tr_direction::Up, 5000U));

    // Changing desired speed while unlinked takes effect on next link.
    leaf.set_active(false);
    torrent.set_desired_speed(tr_direction::Up, Speed{ 3000, Speed::Units::Byps });
    leaf.set_active(true);
    EXPECT_EQ(1500U, leaf.clamp(tr_direction::Up, 5000U));
}

TEST_F(BandwidthTest, unlinkedRateLimitedNodeSyncsOnClampAndSubtreeAttach)
{
    auto top = tr_bandwidth{ true };
    top.set_limited(tr_direction::Down, true);
    top.set_desired_speed(tr_direction::Down, Speed{ 4000, Speed::Units::Byps });

    auto torrent = tr_bandwidth{ &top };
    torrent.set_limited(tr_direction::Down, true);
    torrent.set_desired_speed(tr_direction::Down, Speed{ 2000, Speed::Units::Byps });

    top.allocate(500);

    // Changing the root's speed limit does not reset root allocation generation.
    top.set_desired_speed(tr_direction::Down, Speed{ 6000, Speed::Units::Byps });

    // Direct clamp() on an unlinked rate-limited node initializes its current pulse budget.
    EXPECT_EQ(1000U, torrent.clamp(tr_direction::Down, 5000U));
    torrent.notify_bandwidth_consumed(tr_direction::Down, 1000U, false, 10000U);
    EXPECT_EQ(0U, torrent.clamp(tr_direction::Down, 5000U));

    // Changing Up limit while unlinked does not double-refill exhausted Down budget.
    torrent.set_limited(tr_direction::Up, true);
    torrent.set_desired_speed(tr_direction::Up, Speed{ 2000, Speed::Units::Byps });
    EXPECT_EQ(0U, torrent.clamp(tr_direction::Down, 5000U));
    EXPECT_EQ(1000U, torrent.clamp(tr_direction::Up, 5000U));

    // Next pulse refills the unlinked node on demand (e.g. draining webseed curl fetch).
    top.allocate(500);
    EXPECT_EQ(1000U, torrent.clamp(tr_direction::Down, 5000U));

    // Attaching a detached subtree with an active rate-limited leaf syncs the leaf.
    auto detached_group = tr_bandwidth{ true };
    auto leaf = tr_bandwidth{ &detached_group };
    leaf.set_limited(tr_direction::Up, true);
    leaf.set_desired_speed(tr_direction::Up, Speed{ 2000, Speed::Units::Byps });
    leaf.set_active(true);
    detached_group.set_parent(&top);
    EXPECT_EQ(1000U, leaf.clamp(tr_direction::Up, 5000U));

    // Detaching, changing desired speed while detached, and reattaching in the same pulse applies the new limit.
    leaf.set_active(false);
    leaf.set_parent(nullptr);
    leaf.set_desired_speed(tr_direction::Up, Speed{ 3000, Speed::Units::Byps });
    leaf.set_parent(&detached_group);
    leaf.set_active(true);
    EXPECT_EQ(1500U, leaf.clamp(tr_direction::Up, 5000U));
}
