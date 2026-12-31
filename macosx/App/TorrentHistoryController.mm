// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentHistoryController.h"
#import "Torrent.h"

@interface TorrentHistoryController ()
@property(nonatomic, readonly) NSString* path;
@end

@implementation TorrentHistoryController

- (instancetype)initWithConfigDirectory:(NSString*)directory
{
    if ((self = [super init])) {
        _path = [directory stringByAppendingPathComponent:@"Transfers.plist"];
    }
    return self;
}

- (void)restoreTorrents:(NSArray<Torrent*>*)torrents forcePause:(BOOL)pause
{
    NSArray<NSDictionary*>* history = [NSArray arrayWithContentsOfFile:self.path];
    if (history.count == 0) {
        return;
    }

    NSMutableDictionary<NSString*, Torrent*>* torrentsByHash = [NSMutableDictionary dictionaryWithCapacity:torrents.count];
    for (Torrent* torrent in torrents) {
        torrentsByHash[torrent.hashString] = torrent;
    }

    NSMutableArray<Torrent*>* waiting = [NSMutableArray array];
    Torrent* restorer = [Torrent new];
    for (NSDictionary* entry in history) {
        NSString* hash = entry[@"TorrentHash"];
        Torrent* torrent = hash ? torrentsByHash[hash] : nil;
        if (torrent) {
            [restorer setResumeStatusForTorrent:torrent withHistory:entry forcePause:pause];
            if (!pause && [entry[@"WaitToStart"] boolValue]) {
                [waiting addObject:torrent];
            }
        }
    }

    // Restore active transfers before queued ones can claim a free slot.
    for (Torrent* torrent in waiting) {
        [torrent startTransfer];
    }
}

- (void)saveTorrents:(NSArray<Torrent*>*)torrents
{
    NSMutableArray* history = [NSMutableArray arrayWithCapacity:torrents.count];
    for (Torrent* torrent in torrents) {
        [history addObject:torrent.history];
    }
    [history writeToFile:self.path atomically:YES];
}

@end
