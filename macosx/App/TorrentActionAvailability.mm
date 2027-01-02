// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentActionAvailability.h"
#import "Torrent.h"

BOOL CanPauseTorrents(NSArray<Torrent*>* torrents)
{
    for (Torrent* torrent in torrents) {
        if (torrent.active || torrent.waitingToStart) {
            return YES;
        }
    }
    return NO;
}

BOOL CanResumeAllTorrents(NSArray<Torrent*>* torrents)
{
    for (Torrent* torrent in torrents) {
        if (!torrent.active && !torrent.waitingToStart && !torrent.finishedSeeding) {
            return YES;
        }
    }
    return NO;
}

BOOL CanResumeSelectedTorrents(NSArray<Torrent*>* torrents)
{
    for (Torrent* torrent in torrents) {
        if (!torrent.active && !torrent.waitingToStart) {
            return YES;
        }
    }
    return NO;
}
