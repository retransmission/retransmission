// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@interface TorrentTableSorter : NSObject

- (instancetype)initWithTableView:(NSOutlineView*)tableView defaults:(NSUserDefaults*)defaults;
- (void)sortRows:(NSMutableArray*)rows includeQueueOrder:(BOOL)includeQueueOrder withinUpdates:(BOOL)withinUpdates;
- (void)sortGroupsWithinUpdates:(NSMutableArray*)groups;

@end
