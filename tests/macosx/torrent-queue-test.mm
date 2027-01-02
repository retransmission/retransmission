// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentQueueController.h"
#import "Torrent.h"

#include <gtest/gtest.h>

@interface QueueTestTorrent : NSObject
@property(nonatomic) NSUInteger queuePosition;
@property(nonatomic) NSInteger groupValue;
@end

@implementation QueueTestTorrent
- (void)setGroupValue:(NSInteger)value determinationType:(TorrentDeterminationType)type
{
    EXPECT_EQ(TorrentDeterminationUserSpecified, type);
    self.groupValue = value;
}
@end

@interface QueueTestTable : NSObject
@property(nonatomic) NSArray* rows;
@property(nonatomic) NSArray* moved;
@property(nonatomic) Torrent* preceding;
@end

@implementation QueueTestTable
- (void)moveTorrents:(NSArray*)torrents toGroup:(TorrentGroup*)group afterTorrent:(Torrent*)preceding
{
    self.moved = torrents;
    self.preceding = preceding;
}
@end

@interface QueueTestGroup : NSObject
@property(nonatomic) NSInteger groupIndex;
@property(nonatomic) NSArray* torrents;
@end

@implementation QueueTestGroup
@end

TEST(TorrentQueueTest, FilteredSelectionUsesLastStationaryPredecessor)
{
    @autoreleasepool {
        QueueTestTorrent* a = [QueueTestTorrent new];
        QueueTestTorrent* b = [QueueTestTorrent new];
        QueueTestTorrent* c = [QueueTestTorrent new];
        QueueTestTorrent* hidden = [QueueTestTorrent new];
        NSMutableArray* all = [@[ a, hidden, b, c ] mutableCopy];
        QueueTestTable* table = [QueueTestTable new];
        table.rows = @[ a, b, c ];
        TorrentQueueController* queue = [[TorrentQueueController alloc] initWithTorrents:all tableUpdater:(id)table];
        NSArray* moving = @[ a, c ];
        [queue moveTorrents:moving toGroup:nil childIndex:3];

        NSArray* expected = @[ hidden, b, a, c ];
        EXPECT_TRUE([all isEqual:expected]);
        EXPECT_TRUE([table.moved isEqual:moving]);
        EXPECT_TRUE((id)table.preceding == b);
        for (NSUInteger i = 0; i < all.count; ++i) {
            EXPECT_EQ(i, [all[i] queuePosition]);
        }

        table.rows = @[ b, a, c ];
        [queue moveTorrents:moving toGroup:nil childIndex:0];
        EXPECT_TRUE(table.preceding == nil);
        expected = @[ a, c, hidden, b ];
        EXPECT_TRUE([all isEqual:expected]);
    }
}

TEST(TorrentQueueTest, DropOnGroupPreservesQueueOrder)
{
    @autoreleasepool {
        QueueTestTorrent* a = [QueueTestTorrent new];
        QueueTestTorrent* b = [QueueTestTorrent new];
        a.queuePosition = 1;
        NSMutableArray* all = [@[ a, b ] mutableCopy];
        QueueTestTable* table = [QueueTestTable new];
        QueueTestGroup* group = [QueueTestGroup new];
        group.groupIndex = 5;
        TorrentQueueController* queue = [[TorrentQueueController alloc] initWithTorrents:all tableUpdater:(id)table];
        [queue sortByQueuePosition];
        NSArray* moving = @[ a ];
        [queue moveTorrents:moving toGroup:(id)group childIndex:NSOutlineViewDropOnItemIndex];

        EXPECT_EQ(5, a.groupValue);
        EXPECT_EQ(1U, a.queuePosition);
        EXPECT_TRUE(all.firstObject == b);
        EXPECT_TRUE(table.moved == nil);
    }
}
