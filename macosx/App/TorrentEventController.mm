// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/transmission.h>

#import "TorrentEventController.h"
#import "Torrent.h"

@interface TorrentEventController ()
@property(nonatomic) NSArray<Torrent*>* fTorrents;
@end

@implementation TorrentEventController

- (instancetype)initWithLib:(tr_session*)lib torrents:(NSArray<Torrent*>*)torrents
{
    if ((self = [super init])) {
        _fTorrents = torrents;
        __weak TorrentEventController* weakSelf = self;
        tr_sessionSetIdleLimitHitCallback(lib, [weakSelf](tr_torrent_id_t const tor_id) {
            dispatch_async(dispatch_get_main_queue(), ^{
                auto* const torrent = [Torrent torrentForId:tor_id inTorrents:weakSelf.fTorrents];
                [torrent idleLimitHit];
            });
        });
        tr_sessionSetQueueStartCallback(lib, [weakSelf](tr_torrent_id_t const /*tor_id*/) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!weakSelf.fTorrents) {
                    return;
                }
                // Coalesce bursts of queue starts into a single UI refresh.
                [NSNotificationQueue.defaultQueue enqueueNotification:[NSNotification notificationWithName:@"UpdateTorrentsState"
                                                                                                    object:nil]
                                                         postingStyle:NSPostASAP
                                                         coalesceMask:NSNotificationCoalescingOnName
                                                             forModes:nil];
            });
        });
        tr_sessionSetRatioLimitHitCallback(lib, [weakSelf](tr_torrent_id_t const tor_id) {
            dispatch_async(dispatch_get_main_queue(), ^{
                auto* const torrent = [Torrent torrentForId:tor_id inTorrents:weakSelf.fTorrents];
                [torrent ratioLimitHit];
            });
        });
        tr_sessionSetMetadataCallback(lib, [weakSelf](tr_torrent_id_t const tor_id) {
            dispatch_async(dispatch_get_main_queue(), ^{
                auto* const torrent = [Torrent torrentForId:tor_id inTorrents:weakSelf.fTorrents];
                [torrent metadataRetrieved];
            });
        });
        tr_sessionSetCompletenessCallback(lib, [weakSelf](tr_torrent_id_t const tor_id, tr_completeness const status, bool const was_running) {
            dispatch_async(dispatch_get_main_queue(), ^{
                auto* const torrent = [Torrent torrentForId:tor_id inTorrents:weakSelf.fTorrents];
                [torrent completenessChange:status wasRunning:was_running];
            });
        });
    }
    return self;
}

- (void)invalidate
{
    // Main-queue callbacks can outlive the session.
    self.fTorrents = nil;
}

@end
