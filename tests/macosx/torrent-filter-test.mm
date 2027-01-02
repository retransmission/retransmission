// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentFilter.h"

#include <gtest/gtest.h>

@interface FilterTestTorrent : NSObject
@property(nonatomic, getter=isActive) BOOL active;
@property(nonatomic, getter=isCheckingWaiting) BOOL checkingWaiting;
@property(nonatomic, getter=isTransmitting) BOOL transmitting;
@property(nonatomic, getter=isSeeding) BOOL seeding;
@property(nonatomic, getter=isError) BOOL error;
@property(nonatomic) NSInteger groupValue;
@property(nonatomic) NSString* name;
@property(nonatomic) NSArray<NSString*>* allTrackersFlat;
@end

@implementation FilterTestTorrent
@end

TEST(TorrentFilterTest, StatusCountsDescribeTheWholeList)
{
    @autoreleasepool {
        FilterTestTorrent* download = [FilterTestTorrent new];
        download.active = YES;
        download.transmitting = YES;
        download.groupValue = 1;
        download.name = @"Café Linux";
        FilterTestTorrent* seed = [FilterTestTorrent new];
        seed.active = YES;
        seed.seeding = YES;
        FilterTestTorrent* waiting = [FilterTestTorrent new];
        waiting.active = YES;
        waiting.checkingWaiting = YES;
        FilterTestTorrent* error = [FilterTestTorrent new];
        error.error = YES;
        NSArray* rows = @[ download, seed, waiting, error ];

        TorrentFilterResult* result = FilterTorrents(rows, FilterTypeActive, 1, FilterSearchTypeName, @[ @"linux", @"CAFE" ]);
        EXPECT_TRUE(result.filtering);
        EXPECT_TRUE([result.torrents isEqual:@[ download ]]);
        EXPECT_EQ(1U, result.active);
        EXPECT_EQ(1U, result.downloading);
        EXPECT_EQ(1U, result.seeding);
        EXPECT_EQ(1U, result.paused);
        EXPECT_EQ(1U, result.error);

        auto const matches = ^NSArray*(FilterType type) {
            return FilterTorrents(rows, type, kGroupFilterAllTag, FilterSearchTypeName, nil).torrents;
        };
        EXPECT_TRUE([matches(FilterTypeDownload) isEqual:@[ download ]]);
        EXPECT_TRUE([matches(FilterTypeSeed) isEqual:@[ seed ]]);
        EXPECT_TRUE([matches(FilterTypePause) isEqual:@[ waiting ]]);
        EXPECT_TRUE([matches(FilterTypeError) isEqual:@[ error ]]);
        EXPECT_TRUE([matches(FilterTypeActive) isEqual:@[ download ]]);
    }
}

TEST(TorrentFilterTest, EveryTermMustMatchWithinOneTorrent)
{
    @autoreleasepool {
        FilterTestTorrent* first = [FilterTestTorrent new];
        first.allTrackersFlat = @[ @"alpha.org", @"BÉTA.com" ];
        first.name = @"Alpha";
        FilterTestTorrent* second = [FilterTestTorrent new];
        second.allTrackersFlat = @[ @"beta.net" ];
        second.name = @"Beta Alpha";
        second.groupValue = 2;
        NSArray* rows = @[ first, second ];
        NSArray* terms = @[ @"alpha", @"beta" ];
        TorrentFilterResult* trackers = FilterTorrents(rows, FilterTypeNone, kGroupFilterAllTag, FilterSearchTypeTracker, terms);
        EXPECT_TRUE([trackers.torrents isEqual:@[ first ]]);
        EXPECT_TRUE(trackers.filtering);
        TorrentFilterResult* names = FilterTorrents(rows, FilterTypeNone, kGroupFilterAllTag, FilterSearchTypeName, terms);
        EXPECT_TRUE([names.torrents isEqual:@[ second ]]);
        TorrentFilterResult* group = FilterTorrents(rows, FilterTypeNone, 2, FilterSearchTypeName, @[]);
        EXPECT_TRUE(group.filtering);
        EXPECT_TRUE([group.torrents isEqual:@[ second ]]);
        TorrentFilterResult* all = FilterTorrents(rows, FilterTypeNone, kGroupFilterAllTag, FilterSearchTypeName, @[]);
        EXPECT_FALSE(all.filtering);
        EXPECT_TRUE([all.torrents isEqual:rows]);
    }
}
