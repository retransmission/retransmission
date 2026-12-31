// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;
@class TorrentGroup;
@class TorrentTableView;

@interface TorrentTableUpdater : NSObject

@property(nonatomic, readonly) NSMutableArray* rows;

- (instancetype)initWithTableView:(TorrentTableView*)tableView defaults:(NSUserDefaults*)defaults;
- (void)moveTorrents:(NSArray<Torrent*>*)torrents toGroup:(TorrentGroup*)group afterTorrent:(Torrent*)preceding;
- (void)markTorrentForInsertion:(Torrent*)torrent;
- (void)sortIncludingQueueOrder:(BOOL)includeQueueOrder;

// Returns whether the displayed rows are grouped.
- (BOOL)updateWithTorrents:(NSArray<Torrent*>*)torrents;

// Completion runs immediately for hidden torrents and after the animation for visible rows.
- (void)removeRowsForTorrents:(NSArray<Torrent*>*)torrents completion:(void (^)(BOOL animated))completion;

@end
