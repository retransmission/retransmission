// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentQueueController.h"
#import "Torrent.h"
#import "TorrentGroup.h"
#import "TorrentTableUpdater.h"

@interface TorrentQueueController ()
@property(nonatomic, readonly) NSMutableArray<Torrent*>* torrents;
@property(nonatomic, readonly) TorrentTableUpdater* tableUpdater;
@end

@implementation TorrentQueueController

- (instancetype)initWithTorrents:(NSMutableArray<Torrent*>*)torrents tableUpdater:(TorrentTableUpdater*)tableUpdater
{
    if ((self = [super init])) {
        _torrents = torrents;
        _tableUpdater = tableUpdater;
    }
    return self;
}

- (void)sortByQueuePosition
{
    NSSortDescriptor* descriptor = [NSSortDescriptor sortDescriptorWithKey:@"queuePosition" ascending:YES];
    [self.torrents sortUsingDescriptors:@[ descriptor ]];
}

- (void)moveTorrents:(NSArray<Torrent*>*)moving toGroup:(TorrentGroup*)group childIndex:(NSInteger)index
{
    if (group) {
        for (Torrent* torrent in moving) {
            [torrent setGroupValue:group.groupIndex determinationType:TorrentDeterminationUserSpecified];
        }
    }
    if (index == NSOutlineViewDropOnItemIndex) {
        return;
    }

    // The visible list may omit filtered torrents. Anchor both moves to the same preceding row.
    NSArray<Torrent*>* rows = group ? group.torrents : self.tableUpdater.rows;
    Torrent* preceding = nil;
    for (NSInteger i = index - 1; i >= 0; --i) {
        if (![moving containsObject:rows[i]]) {
            preceding = rows[i];
            break;
        }
    }

    [self.torrents removeObjectsInArray:moving];
    NSUInteger const position = preceding ? [self.torrents indexOfObject:preceding] + 1 : 0;
    NSIndexSet* indexes = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(position, moving.count)];
    [self.torrents insertObjects:moving atIndexes:indexes];

    NSUInteger queuePosition = 0;
    for (Torrent* torrent in self.torrents) {
        torrent.queuePosition = queuePosition++;
    }

    [self.tableUpdater moveTorrents:moving toGroup:group afterTorrent:preceding];
}

@end
