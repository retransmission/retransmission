// This file Copyright © Retransmission authors and contributors.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosyne LLC.
// License text can be found in the licenses/ folder.

#include <cstddef>
#include <cstdint>
#include <ctime>

#include <gtest/gtest.h>

#include "libtransmission/bep55-introducer-store.h"
#include "libtransmission/net.h"
#include "libtransmission/utils.h"

#include "bep55-test-utils.h"

using namespace bep55;

namespace
{
// Pins tr_time() for the test and restores it afterwards.
class Bep55IntroducerStoreClock : public ::testing::Test
{
protected:
    void SetUp() override
    {
        tr_timeUpdate(Start);
    }

    void TearDown() override
    {
        tr_timeUpdate(saved_);
    }

    static auto constexpr Start = time_t{ 1'000'000 };

private:
    time_t const saved_ = tr_time();
};

[[nodiscard]] tr_socket_address makeTarget(size_t const i)
{
    return makeIpv4(192, 168, 1, 0, static_cast<uint16_t>(i));
}
} // namespace

TEST(Bep55IntroducerStore, RecordAndLookup)
{
    HolepunchIntroducerStore store;

    auto const target = makeIpv4(192, 168, 1, 1, 6881);
    auto const introducer = makeIpv4(10, 0, 0, 1, 6882);

    EXPECT_FALSE(store.find_introducer(target));

    store.record(target, introducer);

    auto found = store.find_introducer(target);
    ASSERT_TRUE(found);
    EXPECT_EQ(*found, introducer);
}

TEST(Bep55IntroducerStore, UnknownTargetReturnsNullopt)
{
    HolepunchIntroducerStore const store;

    auto const target = makeIpv4(192, 168, 1, 1, 6881);
    EXPECT_FALSE(store.find_introducer(target));
}

TEST(Bep55IntroducerStore, MultipleTargetsAndIntroducers)
{
    HolepunchIntroducerStore store;

    auto const target1 = makeIpv4(192, 168, 1, 1, 6881);
    auto const target2 = makeIpv4(192, 168, 1, 2, 6882);
    auto const introducer1 = makeIpv4(10, 0, 0, 1, 6881);
    auto const introducer2 = makeIpv4(10, 0, 0, 2, 6882);

    store.record(target1, introducer1);
    store.record(target2, introducer2);

    auto found1 = store.find_introducer(target1);
    auto found2 = store.find_introducer(target2);

    ASSERT_TRUE(found1);
    ASSERT_TRUE(found2);
    EXPECT_EQ(*found1, introducer1);
    EXPECT_EQ(*found2, introducer2);
}

TEST_F(Bep55IntroducerStoreClock, FullStoreEvictsOldestRecorded)
{
    HolepunchIntroducerStore store;
    auto const introducer = makeIpv4(10, 0, 0, 1, 6881);
    auto constexpr Last = HolepunchIntroducerStore::MaxSize - 1U;

    for (size_t i = 0; i <= Last; ++i) {
        tr_timeUpdate(Start + static_cast<time_t>(i));
        store.record(makeTarget(i), introducer);
    }
    for (size_t i = 0; i <= Last; ++i) {
        EXPECT_TRUE(store.find_introducer(makeTarget(i))) << i;
    }

    tr_timeUpdate(Start + static_cast<time_t>(Last + 1U));
    store.record(makeTarget(Last + 1U), introducer);

    EXPECT_FALSE(store.find_introducer(makeTarget(0)));
    for (size_t i = 1; i <= Last + 1U; ++i) {
        EXPECT_TRUE(store.find_introducer(makeTarget(i))) << i;
    }
}

TEST_F(Bep55IntroducerStoreClock, UpdatingFullStoreEvictsNothing)
{
    HolepunchIntroducerStore store;
    auto const introducer = makeIpv4(10, 0, 0, 1, 6881);
    auto const new_introducer = makeIpv4(10, 0, 0, 2, 6882);
    auto constexpr Last = HolepunchIntroducerStore::MaxSize - 1U;

    for (size_t i = 0; i <= Last; ++i) {
        tr_timeUpdate(Start + static_cast<time_t>(i));
        store.record(makeTarget(i), introducer);
    }

    // Update the newest entry; target 0 is the oldest and must survive.
    tr_timeUpdate(Start + static_cast<time_t>(Last + 1U));
    store.record(makeTarget(Last), new_introducer);

    EXPECT_EQ(store.find_introducer(makeTarget(Last)), new_introducer);
    for (size_t i = 0; i < Last; ++i) {
        EXPECT_EQ(store.find_introducer(makeTarget(i)), introducer) << i;
    }
}

TEST_F(Bep55IntroducerStoreClock, RecordingAgainRefreshesAge)
{
    HolepunchIntroducerStore store;
    auto const introducer = makeIpv4(10, 0, 0, 1, 6881);
    auto constexpr Last = HolepunchIntroducerStore::MaxSize - 1U;

    for (size_t i = 0; i <= Last; ++i) {
        tr_timeUpdate(Start + static_cast<time_t>(i));
        store.record(makeTarget(i), introducer);
    }

    // Target 0 was recorded first; recording it again makes target 1 the oldest.
    tr_timeUpdate(Start + static_cast<time_t>(Last + 1U));
    store.record(makeTarget(0), introducer);
    tr_timeUpdate(Start + static_cast<time_t>(Last + 2U));
    store.record(makeTarget(Last + 1U), introducer);

    EXPECT_TRUE(store.find_introducer(makeTarget(0)));
    EXPECT_FALSE(store.find_introducer(makeTarget(1)));
    EXPECT_TRUE(store.find_introducer(makeTarget(Last + 1U)));

    // Its refreshed time also restarts its max age.
    tr_timeUpdate(Start + static_cast<time_t>(Last + 1U) + HolepunchIntroducerStore::MaxAgeSecs);
    EXPECT_TRUE(store.find_introducer(makeTarget(0)));
    EXPECT_FALSE(store.find_introducer(makeTarget(2)));
}

TEST_F(Bep55IntroducerStoreClock, EntriesExpireAfterMaxAge)
{
    HolepunchIntroducerStore store;
    auto const target = makeTarget(0);
    auto const introducer = makeIpv4(10, 0, 0, 1, 6881);

    store.record(target, introducer);

    tr_timeUpdate(Start + HolepunchIntroducerStore::MaxAgeSecs);
    EXPECT_EQ(store.find_introducer(target), introducer);

    tr_timeUpdate(Start + HolepunchIntroducerStore::MaxAgeSecs + 1);
    EXPECT_FALSE(store.find_introducer(target));
}
