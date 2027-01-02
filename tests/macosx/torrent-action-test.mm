// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentActionAvailability.h"

#import "TorrentActionsController.h"

#include <gtest/gtest.h>

@interface ActionTestTorrent : NSObject
@property(nonatomic, getter=isActive) BOOL active;
@property(nonatomic) BOOL waitingToStart;
@property(nonatomic, getter=isFinishedSeeding) BOOL finishedSeeding;
@property(nonatomic) BOOL canManualAnnounce;
@property(nonatomic) NSUInteger starts;
@property(nonatomic) NSUInteger forcedStarts;
@property(nonatomic) NSUInteger announces;
@property(nonatomic) NSUInteger verifications;
@property(nonatomic) NSMutableArray* stops;
@end

@implementation ActionTestTorrent
- (void)startTransfer
{
    self.starts += 1;
}
- (void)startTransferNoQueue
{
    self.forcedStarts += 1;
}
- (void)manualAnnounce
{
    self.announces += 1;
}
- (void)resetCache
{
    self.verifications += 1;
}
- (void)stopTransfer
{
    [self.stops addObject:self];
}
@end

TEST(TorrentActionTest, PauseAndResumeAvailability)
{
    @autoreleasepool {
        ActionTestTorrent* running = [ActionTestTorrent new];
        running.active = YES;
        ActionTestTorrent* queued = [ActionTestTorrent new];
        queued.waitingToStart = YES;
        ActionTestTorrent* finished = [ActionTestTorrent new];
        finished.finishedSeeding = YES;
        ActionTestTorrent* paused = [ActionTestTorrent new];

        auto const check = ^(NSArray* rows, BOOL pause, BOOL resumeAll, BOOL resumeSelected) {
            EXPECT_EQ(pause, CanPauseTorrents(rows));
            EXPECT_EQ(resumeAll, CanResumeAllTorrents(rows));
            EXPECT_EQ(resumeSelected, CanResumeSelectedTorrents(rows));
        };
        check(@[], NO, NO, NO);
        check(@[ running ], YES, NO, NO);
        check(@[ queued ], YES, NO, NO);
        check(@[ finished ], NO, NO, YES);
        check(@[ paused ], NO, YES, YES);
        check(@[ queued, finished ], YES, NO, YES);
        check(@[ running, paused ], YES, YES, YES);
    }
}

TEST(TorrentActionTest, BatchCommandsRespectTransferState)
{
    @autoreleasepool {
        ActionTestTorrent* finished = [ActionTestTorrent new];
        finished.finishedSeeding = YES;
        ActionTestTorrent* queued = [ActionTestTorrent new];
        queued.waitingToStart = YES;
        queued.canManualAnnounce = YES;
        NSArray* rows = @[ finished, queued ];
        [TorrentActionsController resumeAll:rows];
        EXPECT_EQ(0U, finished.starts);
        EXPECT_EQ(1U, queued.starts);
        [TorrentActionsController resumeWaiting:rows];
        EXPECT_EQ(0U, finished.forcedStarts);
        EXPECT_EQ(1U, queued.forcedStarts);
        [TorrentActionsController announce:rows];
        EXPECT_EQ(0U, finished.announces);
        EXPECT_EQ(1U, queued.announces);
        [TorrentActionsController verify:rows];
        EXPECT_EQ(1U, finished.verifications);
        EXPECT_EQ(1U, queued.verifications);
    }
}

TEST(TorrentActionTest, StopsQueuedTransfersBeforeRunningOnes)
{
    @autoreleasepool {
        ActionTestTorrent* running = [ActionTestTorrent new];
        running.active = YES;
        ActionTestTorrent* queued = [ActionTestTorrent new];
        queued.waitingToStart = YES;
        NSMutableArray* stops = [NSMutableArray array];
        running.stops = queued.stops = stops;
        NSArray* rows = @[ running, queued ];
        [TorrentActionsController stop:rows];
        EXPECT_TRUE(stops.firstObject == queued);
        EXPECT_TRUE([stops containsObject:running]);
        [stops removeAllObjects];
    }
}
