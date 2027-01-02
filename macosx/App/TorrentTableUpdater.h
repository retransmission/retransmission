// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;

@interface TorrentTableUpdater : NSObject

@property(nonatomic, readonly) NSMutableArray* rows;

- (instancetype)initWithTableView:(NSOutlineView*)tableView;
- (void)markTorrentForInsertion:(Torrent*)torrent;
- (BOOL)isNewTorrent:(Torrent*)torrent;
- (void)finishInsertions;

// A YES result leaves an update batch open for the final sort.
- (BOOL)updateFlatRows:(NSArray<Torrent*>*)torrents;

@end
