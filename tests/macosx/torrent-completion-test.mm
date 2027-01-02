// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCompletionController.h"

#include <gtest/gtest.h>

@interface CompletionTestTorrent : NSObject
@property(nonatomic) BOOL removeWhenFinishSeeding;
@end
@implementation CompletionTestTorrent
@end

@interface CompletionTestObserver : NSObject<TorrentCompletionControllerDelegate>
@property(nonatomic) NSUInteger refreshes;
@property(nonatomic) Torrent* notified;
@property(nonatomic) Torrent* badged;
@property(nonatomic) Torrent* inspected;
@property(nonatomic) NSArray* removed;
@end

@implementation CompletionTestObserver
- (void)fullUpdateUI
{
    ++self.refreshes;
}

- (void)notifySeedingComplete:(Torrent*)torrent
{
    self.notified = torrent;
}

- (void)addCompletedTorrent:(Torrent*)torrent
{
    self.badged = torrent;
}

- (void)torrentCompletionController:(TorrentCompletionController*)controller didFinishSeeding:(Torrent*)torrent
{
    self.inspected = torrent;
}

- (void)removeConfirmedTorrents:(NSArray*)torrents deleteData:(BOOL)deleteData
{
    EXPECT_FALSE(deleteData);
    self.removed = torrents;
}
@end

namespace
{
class TorrentCompletionTest : public ::testing::Test
{
  protected:
    CompletionTestTorrent* torrent = [CompletionTestTorrent new];
    CompletionTestObserver* observer = [CompletionTestObserver new];
    TorrentCompletionController* controller = [[TorrentCompletionController alloc] initWithWindow:nil defaults:nil
                                                                                    notifications:(id)observer
                                                                                           badger:(id)observer
                                                                                          removal:(id)observer
                                                                                         delegate:observer];

    void post(NSString* name)
    {
        [NSNotificationCenter.defaultCenter postNotificationName:name object:torrent];
    }

    void TearDown() override
    {
        [controller invalidate];
    }
};

TEST_F(TorrentCompletionTest, FinishedSeeding)
{
    post(@"TorrentFinishedSeeding");
    EXPECT_EQ((id)torrent, observer.notified);
    EXPECT_EQ((id)torrent, observer.badged);
    EXPECT_EQ((id)torrent, observer.inspected);
    EXPECT_EQ(1U, observer.refreshes);
    EXPECT_EQ(nil, observer.removed);
}

TEST_F(TorrentCompletionTest, AutomaticRemovalKeepsDataAndOwnsRefresh)
{
    torrent.removeWhenFinishSeeding = YES;
    post(@"TorrentFinishedSeeding");
    EXPECT_EQ((id)torrent, observer.notified);
    EXPECT_TRUE([observer.removed isEqualToArray:@[ torrent ]]);
    EXPECT_EQ(nil, observer.badged);
    EXPECT_EQ(nil, observer.inspected);
    EXPECT_EQ(0U, observer.refreshes);
}

TEST_F(TorrentCompletionTest, InactiveDownloadAndRestart)
{
    post(@"TorrentFinishedDownloading");
    post(@"TorrentRestartedDownloading");
    EXPECT_EQ(2U, observer.refreshes);
    EXPECT_EQ(nil, observer.badged);
    [controller invalidate];
    post(@"TorrentRestartedDownloading");
    EXPECT_EQ(2U, observer.refreshes);
}
} // namespace
