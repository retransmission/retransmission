// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentActionsController.h"
#import "Torrent.h"

@implementation TorrentActionsController

+ (void)resumeAll:(NSArray<Torrent*>*)allTorrents
{
    NSMutableArray<Torrent*>* torrents = [NSMutableArray arrayWithCapacity:allTorrents.count];

    for (Torrent* torrent in allTorrents) {
        if (!torrent.finishedSeeding) {
            [torrents addObject:torrent];
        }
    }

    [self resume:torrents];
}

+ (void)resume:(NSArray<Torrent*>*)torrents
{
    for (Torrent* torrent in torrents) {
        [torrent startTransfer];
    }
}

+ (void)resumeWaiting:(NSArray<Torrent*>*)allTorrents
{
    NSMutableArray<Torrent*>* torrents = [NSMutableArray arrayWithCapacity:allTorrents.count];

    for (Torrent* torrent in allTorrents) {
        if (torrent.waitingToStart) {
            [torrents addObject:torrent];
        }
    }

    [self resumeImmediately:torrents];
}

+ (void)resumeImmediately:(NSArray<Torrent*>*)torrents
{
    for (Torrent* torrent in torrents) {
        [torrent startTransferNoQueue];
    }
}

+ (void)stop:(NSArray<Torrent*>*)torrents
{
    // Stop queued transfers before freeing slots that could start them.
    for (Torrent* torrent in torrents) {
        if (torrent.waitingToStart) {
            [torrent stopTransfer];
        }
    }

    for (Torrent* torrent in torrents) {
        [torrent stopTransfer];
    }
}

+ (void)announce:(NSArray<Torrent*>*)torrents
{
    for (Torrent* torrent in torrents) {
        if (torrent.canManualAnnounce) {
            [torrent manualAnnounce];
        }
    }
}

+ (void)verify:(NSArray<Torrent*>*)torrents
{
    for (Torrent* torrent in torrents) {
        [torrent resetCache];
    }
}

@end
