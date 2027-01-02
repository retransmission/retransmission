// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentActionAvailability.h"

#include <gtest/gtest.h>

@interface ActionTestTorrent : NSObject
@property(nonatomic, getter=isActive) BOOL active;
@property(nonatomic) BOOL waitingToStart;
@property(nonatomic, getter=isFinishedSeeding) BOOL finishedSeeding;
@end

@implementation ActionTestTorrent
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
