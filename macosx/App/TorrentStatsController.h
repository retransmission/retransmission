// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "Torrent.h"

@class TorrentAddCoordinator;
@protocol TorrentStatsControllerDelegate;

struct TorrentStatsTotals {
    CGFloat downloadRate = 0;
    CGFloat uploadRate = 0;
    BOOL anyCompleted = NO;
    BOOL busy = NO;
};

@interface TorrentStatsController : NSObject

- (instancetype)initWithLib:(tr_session*)lib
                   torrents:(NSArray<Torrent*>*)torrents
             addCoordinator:(TorrentAddCoordinator*)addCoordinator
                   delegate:(id<TorrentStatsControllerDelegate>)delegate;
- (void)start;
- (void)requestStats:(void (^)(void))completion;
- (void)invalidate;

@end

@protocol TorrentStatsControllerDelegate<NSObject>
- (void)torrentStatsController:(TorrentStatsController*)controller didUpdateTorrents:(UpdateTorrentsResult)changes;
- (void)torrentStatsController:(TorrentStatsController*)controller didCollectTotals:(TorrentStatsTotals)totals;
@end
