// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentRemovalController.h"

#include <gtest/gtest.h>

@interface RemovalTestTorrent : NSObject
@property(nonatomic) BOOL waitingToStart;
@property(nonatomic, getter=isFinishedSeeding) BOOL finishedSeeding;
@property(nonatomic) BOOL detached;
@property(nonatomic) NSUInteger closes;
@property(nonatomic) BOOL deleteData;
@end

@implementation RemovalTestTorrent
- (void)stopTransfer
{
    self.waitingToStart = NO;
}

- (void)closeRemoveTorrent:(BOOL)deleteData
{
    EXPECT_TRUE(self.detached);
    self.closes += 1;
    self.deleteData = deleteData;
}
@end

@interface RemovalTestTable : NSObject<TorrentRemovalControllerDelegate>
@property(nonatomic, copy) void (^completion)(BOOL);
@property(nonatomic) NSUInteger updates;
@end

@implementation RemovalTestTable
- (void)prepareForTorrentRemoval:(Torrent*)torrent
{
    EXPECT_FALSE([(id)torrent waitingToStart]);
}

- (void)removeRowsForTorrents:(NSArray*)torrents completion:(void (^)(BOOL))completion
{
    self.completion = completion;
}

- (void)removeTorrentsFromInspector:(NSArray*)torrents
{
    for (RemovalTestTorrent* torrent in torrents) {
        torrent.detached = YES;
    }
}

- (void)fullUpdateUI
{
    self.updates += 1;
}

- (TorrentRemovalController*)controllerForTorrents:(NSMutableArray*)torrents
{
    return [[TorrentRemovalController alloc] initWithWindow:(id)self defaults:nil torrents:torrents tableUpdater:(id)self
                                                   delegate:self];
}
@end

TEST(TorrentRemovalTest, CloseOnceAfterAnimation)
{
    @autoreleasepool {
        RemovalTestTorrent* queued = [RemovalTestTorrent new];
        queued.waitingToStart = YES;
        RemovalTestTorrent* removed = [RemovalTestTorrent new];
        NSMutableArray* rows = [@[ queued ] mutableCopy];
        RemovalTestTable* table = [RemovalTestTable new];
        TorrentRemovalController* controller = [table controllerForTorrents:rows];
        NSArray* selection = @[ queued, removed ];
        [controller removeConfirmedTorrents:selection deleteData:YES];
        EXPECT_EQ(0U, rows.count);
        EXPECT_EQ(0U, queued.closes);
        ASSERT_TRUE(table.completion != nil);
        table.completion(YES);
        EXPECT_EQ(1U, table.updates);
        [controller removeConfirmedTorrents:selection deleteData:NO];
        [controller stop];
        EXPECT_EQ(1U, queued.closes);
        EXPECT_TRUE(queued.deleteData);
        EXPECT_EQ(0U, removed.closes);
        table.completion = nil;
    }
}

TEST(TorrentRemovalTest, QuitDuringRemoval)
{
    @autoreleasepool {
        RemovalTestTorrent* torrent = [RemovalTestTorrent new];
        NSMutableArray* rows = [@[ torrent ] mutableCopy];
        RemovalTestTable* table = [RemovalTestTable new];
        TorrentRemovalController* controller = [table controllerForTorrents:rows];
        [controller requestRemoval:rows.copy deleteData:NO];
        [controller stop];
        EXPECT_EQ(1U, torrent.closes);
        ASSERT_TRUE(table.completion != nil);
        table.completion(YES);
        EXPECT_EQ(1U, torrent.closes);
        EXPECT_FALSE(torrent.deleteData);
        EXPECT_EQ(0U, table.updates);
        table.completion = nil;
    }
}

TEST(TorrentRemovalTest, ClearCompletedAndCancelAddKeepData)
{
    @autoreleasepool {
        RemovalTestTorrent* pending = [RemovalTestTorrent new];
        RemovalTestTorrent* finished = [RemovalTestTorrent new];
        finished.finishedSeeding = YES;
        RemovalTestTorrent* active = [RemovalTestTorrent new];
        NSMutableArray* rows = [@[ active, finished ] mutableCopy];
        RemovalTestTable* table = [RemovalTestTable new];
        TorrentRemovalController* controller = [table controllerForTorrents:rows];
        [controller discardPendingTorrent:(id)pending];
        EXPECT_EQ(1U, pending.closes);
        EXPECT_FALSE(pending.deleteData);
        EXPECT_TRUE(table.completion == nil);
        [controller clearCompleted];
        ASSERT_TRUE(table.completion != nil);
        table.completion(NO);
        EXPECT_TRUE([rows isEqual:@[ active ]]);
        EXPECT_EQ(1U, finished.closes);
        EXPECT_FALSE(finished.deleteData);
        EXPECT_EQ(0U, active.closes);
        EXPECT_EQ(0U, table.updates);
        table.completion = nil;
    }
}
