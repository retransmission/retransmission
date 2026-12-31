// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <memory>
#include <utility>
#include <vector>

#include <libtransmission/transmission.h>

#import "TorrentStatsController.h"
#import "TorrentAddCoordinator.h"

@interface TorrentStatsController ()
@property(nonatomic) tr_session* fLib;
@property(nonatomic, readonly) NSArray<Torrent*>* fTorrents;
@property(nonatomic, readonly) TorrentAddCoordinator* fAddCoordinator;
@property(nonatomic, weak) id<TorrentStatsControllerDelegate> delegate;
@property(nonatomic) NSTimer* fTimer;
@property(nonatomic) BOOL fTimerStatsPending;
@end

@implementation TorrentStatsController

- (instancetype)initWithLib:(tr_session*)lib
                   torrents:(NSArray<Torrent*>*)torrents
             addCoordinator:(TorrentAddCoordinator*)addCoordinator
                   delegate:(id<TorrentStatsControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _fLib = lib;
        _fTorrents = torrents;
        _fAddCoordinator = addCoordinator;
        _delegate = delegate;
    }
    return self;
}

- (void)start
{
    if (self.fTimer || !self.fLib) {
        return;
    }
    __weak __auto_type weakSelf = self;
    self.fTimer = [NSTimer scheduledTimerWithTimeInterval:1.0 repeats:YES block:^(NSTimer* _Nonnull) {
        [weakSelf requestTimerStats];
    }];

    [NSRunLoop.currentRunLoop addTimer:self.fTimer forMode:NSModalPanelRunLoopMode];
    [NSRunLoop.currentRunLoop addTimer:self.fTimer forMode:NSEventTrackingRunLoopMode];
}

- (void)invalidate
{
    _fLib = nullptr;
    [self.fTimer invalidate];
    self.fTimer = nil;
}

// Skips ticks while the last tick's stats are pending, so requests can't pile up behind a stalled session thread.
- (void)requestTimerStats
{
    if (self.fTimerStatsPending) {
        return;
    }

    self.fTimerStatsPending = YES;
    [self requestStats:^{
        self.fTimerStatsPending = NO;
    }];
}

// The stats are taken on libtransmission's thread, so the main thread never waits for its lock.
- (void)requestStats:(void (^)(void))completion
{
    if (!self.fLib) {
        return; // tr_sessionClose() may have freed the session
    }

    tr_torrentStatAsync(self.fLib, [controller = self, completion](std::vector<tr_stat> stats) {
        // a block's C++ captures are const, so share the vector to move it out later
        auto const shared_stats = std::make_shared<std::vector<tr_stat>>(std::move(stats));
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!controller.fLib) {
                return; // tr_sessionClose() may have freed the session
            }

            [controller statsArrived:std::move(*shared_stats)];
            if (controller.fLib && completion != nil) {
                completion();
            }
        });
    });
}

- (void)statsArrived:(std::vector<tr_stat>)stats
{
    // an Add window's torrent is in the session before it is in fTorrents
    NSMutableArray<Torrent*>* torrents = [self.fTorrents mutableCopy];
    [torrents addObjectsFromArray:self.fAddCoordinator.pendingTorrents];

    auto const updateTorrentResult = [Torrent updateTorrents:torrents fromStats:std::move(stats)];
    [self.delegate torrentStatsController:self didUpdateTorrents:updateTorrentResult];
    if (!self.fLib) {
        return;
    }

    // Pending additions receive stats but do not contribute to the main window totals.
    TorrentStatsTotals totals;
    for (Torrent* torrent in self.fTorrents) {
        totals.downloadRate += torrent.downloadRate;
        totals.uploadRate += torrent.uploadRate;
        totals.anyCompleted |= torrent.finishedSeeding;
    }
    totals.busy = tr_sessionIsBusy(self.fLib);
    [self.delegate torrentStatsController:self didCollectTotals:totals];
}

@end
