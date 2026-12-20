// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentSortDescriptors.h"

#include <initializer_list>

#include <gtest/gtest.h>

namespace
{
struct SortKey {
    NSString* key;
    bool ascending = true;
    SEL selector = @selector(compare:);
};

void checkSort(SortType type, std::initializer_list<SortKey> keys)
{
    for (bool const reverse : { false, true }) {
        for (bool const include_queue_order : { false, true }) {
            @autoreleasepool {
                SCOPED_TRACE(testing::Message() << "reverse=" << reverse << ", includeQueueOrder=" << include_queue_order);
                NSArray<NSSortDescriptor*>* descriptors = TorrentSortDescriptors(type, reverse, include_queue_order);
                if ([type isEqualToString:SortTypeOrder] && !include_queue_order) {
                    EXPECT_TRUE(descriptors == nil);
                    continue;
                }

                ASSERT_EQ(keys.size(), descriptors.count);
                NSUInteger index = 0;
                for (auto const& expected : keys) {
                    SCOPED_TRACE(index);
                    NSSortDescriptor* descriptor = descriptors[index++];
                    EXPECT_STREQ(expected.key.UTF8String, descriptor.key.UTF8String);
                    EXPECT_EQ(expected.ascending != reverse, descriptor.ascending);
                    EXPECT_EQ(expected.selector, descriptor.selector);
                }
            }
        }
    }
}

SortKey const Name = { @"name", true, @selector(localizedStandardCompare:) };
} // namespace

TEST(TorrentSortDescriptorsTest, QueueOrder)
{
    checkSort(SortTypeOrder, { { @"queuePosition" } });
}

TEST(TorrentSortDescriptorsTest, Name)
{
    checkSort(SortTypeName, { Name });
}

TEST(TorrentSortDescriptorsTest, Date)
{
    checkSort(SortTypeDate, { { @"dateAdded" }, Name });
}

TEST(TorrentSortDescriptorsTest, Size)
{
    checkSort(SortTypeSize, { { @"totalSizeSelected" }, Name });
}

TEST(TorrentSortDescriptorsTest, Activity)
{
    checkSort(SortTypeActivity, { { @"totalRate" }, { @"dateActivityOrAdd" }, Name });
}

TEST(TorrentSortDescriptorsTest, Tracker)
{
    checkSort(SortTypeTracker, { { @"trackerSortKey", true, @selector(localizedCaseInsensitiveCompare:) }, Name });
}

TEST(TorrentSortDescriptorsTest, State)
{
    checkSort(SortTypeState, { { @"stateSortKey", false }, { @"progressSortKey", false }, { @"ratioSortKey", false }, Name });
}

TEST(TorrentSortDescriptorsTest, Progress)
{
    checkSort(SortTypeProgress, { { @"progressSortKey" }, { @"progressStopRatioSortKey" }, { @"ratioSortKey" }, Name });
}

TEST(TorrentSortDescriptorsTest, ETA)
{
    checkSort(SortTypeETA, { { @"eta" }, { @"progressSortKey" }, { @"progressStopRatioSortKey" }, { @"ratioSortKey" }, Name });
}
