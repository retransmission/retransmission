// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentTableUpdater.h"

@interface TorrentTableUpdater ()
@property(nonatomic, weak) NSOutlineView* tableView;
@property(nonatomic, readonly) NSMutableSet<Torrent*>* addingTransfers;
@end

@implementation TorrentTableUpdater

- (instancetype)initWithTableView:(NSOutlineView*)tableView
{
    if ((self = [super init])) {
        _tableView = tableView;
        _rows = [NSMutableArray array];
        _addingTransfers = [NSMutableSet set];
    }
    return self;
}

- (void)markTorrentForInsertion:(Torrent*)torrent
{
    [self.addingTransfers addObject:torrent];
}

- (BOOL)isNewTorrent:(Torrent*)torrent
{
    return [self.addingTransfers containsObject:torrent];
}

- (void)finishInsertions
{
    [self.addingTransfers removeAllObjects];
}

- (void)appendRows:(NSArray<Torrent*>*)torrents animation:(NSTableViewAnimationOptions)animation
{
    if (torrents.count == 0) {
        return;
    }
    NSIndexSet* indexes = [NSIndexSet indexSetWithIndexesInRange:NSMakeRange(self.rows.count, torrents.count)];
    [self.rows addObjectsFromArray:torrents];
    [self.tableView insertItemsAtIndexes:indexes inParent:nil withAnimation:animation];
}

- (BOOL)updateFlatRows:(NSArray<Torrent*>*)torrents
{
    NSMutableIndexSet* additions = [NSMutableIndexSet indexSet];
    NSMutableIndexSet* removals = [NSMutableIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.rows.count)];

    [torrents enumerateObjectsUsingBlock:^(Torrent* torrent, NSUInteger index, BOOL*) {
        NSUInteger const current = [self.rows indexOfObjectAtIndexes:removals options:NSEnumerationConcurrent
                                                         passingTest:^BOOL(id row, NSUInteger, BOOL*) {
                                                             return torrent == row;
                                                         }];
        if (current == NSNotFound) {
            [additions addIndex:index];
        } else {
            [removals removeIndex:current];
        }
    }];

    if (additions.count == 0 && removals.count == 0) {
        return NO;
    }

    [self.tableView beginUpdates];
    if (removals.count > 0) {
        [self.rows removeObjectsAtIndexes:removals];
        [self.tableView removeItemsAtIndexes:removals inParent:nil withAnimation:NSTableViewAnimationSlideDown];
    }

    // Newly added transfers slide in separately from rows revealed by a filter change.
    if (self.addingTransfers.count > 0 && additions.count > 0) {
        NSIndexSet* newRows = [torrents indexesOfObjectsAtIndexes:additions options:NSEnumerationConcurrent
                                                      passingTest:^BOOL(Torrent* torrent, NSUInteger, BOOL*) {
                                                          return [self isNewTorrent:torrent];
                                                      }];
        [additions removeIndexes:newRows];
        [self appendRows:[torrents objectsAtIndexes:newRows] animation:NSTableViewAnimationSlideLeft];
    }
    [self appendRows:[torrents objectsAtIndexes:additions] animation:NSTableViewAnimationSlideDown];
    return YES;
}

@end
