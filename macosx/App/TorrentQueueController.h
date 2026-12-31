// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;
@class TorrentGroup;
@class TorrentTableUpdater;

@interface TorrentQueueController : NSObject

- (instancetype)initWithTorrents:(NSMutableArray<Torrent*>*)torrents tableUpdater:(TorrentTableUpdater*)tableUpdater;
- (void)sortByQueuePosition;
- (void)moveTorrents:(NSArray<Torrent*>*)torrents toGroup:(TorrentGroup*)group childIndex:(NSInteger)index;

@end
