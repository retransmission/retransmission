// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentTableUpdater.h"
#import "NSMutableArrayAdditions.h"
#import "TorrentTableSorter.h"
#import "TorrentTableView.h"
#import "Torrent.h"
#import "TorrentGroup.h"
#import "GroupsController.h"

@interface TorrentTableUpdater ()
@property(nonatomic, weak) TorrentTableView* tableView;
@property(nonatomic, readonly) NSUserDefaults* defaults;
@property(nonatomic, readonly) TorrentTableSorter* sorter;
@property(nonatomic, readonly) NSMutableSet<Torrent*>* addingTransfers;
@end

@implementation TorrentTableUpdater

- (instancetype)initWithTableView:(TorrentTableView*)tableView defaults:(NSUserDefaults*)defaults
{
    if ((self = [super init])) {
        _tableView = tableView;
        _defaults = defaults;
        _sorter = [[TorrentTableSorter alloc] initWithTableView:tableView defaults:defaults];
        _rows = [NSMutableArray array];
        _addingTransfers = [NSMutableSet set];
    }
    return self;
}

- (void)moveTorrents:(NSArray<Torrent*>*)movingTorrents toGroup:(TorrentGroup*)group afterTorrent:(Torrent*)preceding
{
    // Animate the dragged rows so the surrounding rows stay in place.
    NSMutableArray* destination = group ? group.torrents : self.rows;
    [self.tableView beginUpdates];

    NSUInteger insertDisplayIndex = preceding ? [destination indexOfObject:preceding] + 1 : 0;

    for (Torrent* torrent in movingTorrents) {
        TorrentGroup* oldParent = group ? [self.tableView parentForItem:torrent] : nil;
        NSMutableArray* oldTorrents = oldParent ? oldParent.torrents : self.rows;
        NSUInteger const oldIndex = [oldTorrents indexOfObject:torrent];

        if (group == oldParent) {
            if (oldIndex < insertDisplayIndex) {
                --insertDisplayIndex;
            }
            [oldTorrents moveObjectAtIndex:oldIndex toIndex:insertDisplayIndex];
        } else {
            NSAssert(group && oldParent, @"Expected to be dragging between group rows");

            [destination insertObject:torrent atIndex:insertDisplayIndex];
            [oldTorrents removeObjectAtIndex:oldIndex];
        }

        [self.tableView moveItemAtIndex:oldIndex inParent:oldParent toIndex:insertDisplayIndex inParent:group];

        ++insertDisplayIndex;
    }

    [self.tableView endUpdates];
}

- (void)markTorrentForInsertion:(Torrent*)torrent
{
    [self.addingTransfers addObject:torrent];
}

- (BOOL)isNewTorrent:(Torrent*)torrent
{
    return [self.addingTransfers containsObject:torrent];
}

- (void)removeRowsForTorrents:(NSArray<Torrent*>*)torrents completion:(void (^)(BOOL animated))completion
{
    __block BOOL beganUpdates = NO;
    auto const removeRows = ^(NSMutableArray<Torrent*>* rows, TorrentGroup* parent) {
        NSIndexSet* indexes = [rows indexesOfObjectsWithOptions:NSEnumerationConcurrent
                                                    passingTest:^BOOL(Torrent* torrent, NSUInteger, BOOL*) {
                                                        return [torrents containsObject:torrent];
                                                    }];
        if (indexes.count == 0) {
            return;
        }

        if (!beganUpdates) {
            // AppKit still needs the torrents while their rows animate out.
            [NSAnimationContext beginGrouping];
            NSAnimationContext.currentContext.completionHandler = ^{
                completion(YES);
            };
            [self.tableView beginUpdates];
            beganUpdates = YES;
        }

        [self.tableView removeItemsAtIndexes:indexes inParent:parent withAnimation:NSTableViewAnimationSlideLeft];
        [rows removeObjectsAtIndexes:indexes];
    };

    if ([self.rows.firstObject isKindOfClass:TorrentGroup.class]) {
        for (TorrentGroup* group in self.rows) {
            removeRows(group.torrents, group);
        }
    } else {
        removeRows(self.rows, nil);
    }

    if (beganUpdates) {
        [self.tableView endUpdates];
        [NSAnimationContext endGrouping];
    } else {
        completion(NO);
    }
}

- (void)sortIncludingQueueOrder:(BOOL)includeQueueOrder
{
    [self.sorter sortRows:self.rows includeQueueOrder:includeQueueOrder withinUpdates:NO];
}

- (BOOL)updateWithTorrents:(NSArray<Torrent*>*)allTorrents
{
    // An empty list takes the grouping of the other list to avoid rebuilding the table.
    BOOL const hasGroups = [self.rows.firstObject isKindOfClass:TorrentGroup.class];
    BOOL const groupRows = allTorrents.count > 0 ? [self.defaults boolForKey:@"SortByGroup"] : hasGroups;
    BOOL const wasGroupRows = self.rows.count > 0 ? hasGroups : groupRows;
    [self clearHiddenPieceHistory:allTorrents grouped:wasGroupRows];

    // Suppress animation on the first update at launch.
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        NSAnimationContext.currentContext.duration = 0;
    });
    [NSAnimationContext beginGrouping];

    BOOL beganUpdates = YES;
    if (groupRows != wasGroupRows) {
        [self rebuildRows:allTorrents grouped:groupRows];
    } else if (groupRows) {
        [self.tableView beginUpdates];
        [self updateGroups:allTorrents];
    } else {
        beganUpdates = [self updateFlatRows:allTorrents];
    }

    [self.sorter sortRows:self.rows includeQueueOrder:YES withinUpdates:beganUpdates];
    if (beganUpdates) {
        [self.tableView endUpdates];
    }
    [NSAnimationContext endGrouping];

    // AppKit can leave empty cells after animated moves.
    [self.tableView reloadData];
    [self.addingTransfers removeAllObjects];
    return groupRows;
}

- (void)clearHiddenPieceHistory:(NSArray<Torrent*>*)allTorrents grouped:(BOOL)wasGroupRows
{
    if (self.rows.count > 0) {
        void (^removePreviousFinishedPieces)(id, NSUInteger, BOOL*) = ^(Torrent* torrent, NSUInteger /*idx*/, BOOL* /*stop*/) {
            if (![allTorrents containsObject:torrent]) {
                torrent.previousFinishedPieces = nil;
            }
        };

        if (wasGroupRows) {
            [self.rows enumerateObjectsWithOptions:NSEnumerationConcurrent usingBlock:^(id obj, NSUInteger /*idx*/, BOOL* /*stop*/) {
                [((TorrentGroup*)obj).torrents enumerateObjectsWithOptions:NSEnumerationConcurrent
                                                                usingBlock:removePreviousFinishedPieces];
            }];
        } else {
            [self.rows enumerateObjectsWithOptions:NSEnumerationConcurrent usingBlock:removePreviousFinishedPieces];
        }
    }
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

- (TorrentGroup*)groupForValue:(NSInteger)value groups:(NSMutableDictionary<NSNumber*, TorrentGroup*>*)groups
{
    TorrentGroup* group = groups[@(value)];
    if (!group) {
        group = [[TorrentGroup alloc] initWithGroup:value];
        groups[@(value)] = group;
        [self.rows addObject:group];
        [self.tableView insertItemsAtIndexes:[NSIndexSet indexSetWithIndex:self.rows.count - 1] inParent:nil
                               withAnimation:NSTableViewAnimationEffectFade];
        if ([self.tableView isGroupCollapsed:value]) {
            [self.tableView collapseItem:group];
        } else {
            [self.tableView expandItem:group];
        }
    }
    return group;
}

- (void)updateGroups:(NSArray<Torrent*>*)allTorrents
{
    NSMutableIndexSet* unusedAllTorrentsIndexes = [NSMutableIndexSet indexSetWithIndexesInRange:NSMakeRange(0, allTorrents.count)];

    NSMutableDictionary<NSNumber*, TorrentGroup*>* groupsByIndex = [NSMutableDictionary dictionaryWithCapacity:self.rows.count];
    for (TorrentGroup* group in self.rows) {
        groupsByIndex[@(group.groupIndex)] = group;
    }

    NSUInteger const originalGroupCount = self.rows.count;
    for (NSUInteger index = 0; index < originalGroupCount; ++index) {
        TorrentGroup* group = self.rows[index];

        NSMutableIndexSet* removeIndexes = [NSMutableIndexSet indexSet];

        for (NSUInteger indexInGroup = 0; indexInGroup < group.torrents.count; ++indexInGroup) {
            Torrent* torrent = group.torrents[indexInGroup];
            NSUInteger const allIndex = [allTorrents indexOfObjectAtIndexes:unusedAllTorrentsIndexes options:NSEnumerationConcurrent
                                                                passingTest:^BOOL(Torrent* obj, NSUInteger /*idx*/, BOOL* /*stop*/) {
                                                                    return obj == torrent;
                                                                }];
            if (allIndex == NSNotFound) {
                [removeIndexes addIndex:indexInGroup];
            } else {
                BOOL markTorrentAsUsed = YES;

                NSInteger const groupValue = torrent.groupValue;
                if (groupValue != group.groupIndex) {
                    TorrentGroup* newGroup = [self groupForValue:groupValue groups:groupsByIndex];
                    // A destination later in the original list will visit this torrent again.
                    NSRange const remaining = NSMakeRange(index + 1, originalGroupCount - index - 1);
                    markTorrentAsUsed = [self.rows indexOfObject:newGroup inRange:remaining] == NSNotFound;

                    [group.torrents removeObjectAtIndex:indexInGroup];
                    [newGroup.torrents addObject:torrent];

                    [self.tableView moveItemAtIndex:indexInGroup inParent:group toIndex:newGroup.torrents.count - 1
                                           inParent:newGroup];

                    --indexInGroup;
                }

                if (markTorrentAsUsed) {
                    [unusedAllTorrentsIndexes removeIndex:allIndex];
                }
            }
        }

        if (removeIndexes.count > 0) {
            [group.torrents removeObjectsAtIndexes:removeIndexes];
            [self.tableView removeItemsAtIndexes:removeIndexes inParent:group withAnimation:NSTableViewAnimationEffectFade];
        }
    }

    //add remaining new torrents
    for (Torrent* torrent in [allTorrents objectsAtIndexes:unusedAllTorrentsIndexes]) {
        TorrentGroup* group = [self groupForValue:torrent.groupValue groups:groupsByIndex];
        [group.torrents addObject:torrent];

        BOOL const newTorrent = [self isNewTorrent:torrent];
        [self.tableView insertItemsAtIndexes:[NSIndexSet indexSetWithIndex:group.torrents.count - 1] inParent:group
                               withAnimation:newTorrent ? NSTableViewAnimationSlideLeft : NSTableViewAnimationSlideDown];
    }

    //remove empty groups
    NSIndexSet* removeGroupIndexes = [self.rows
        indexesOfObjectsAtIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, originalGroupCount)]
                          options:NSEnumerationConcurrent passingTest:^BOOL(id obj, NSUInteger /*idx*/, BOOL* /*stop*/) {
                              return ((TorrentGroup*)obj).torrents.count == 0;
                          }];

    if (removeGroupIndexes.count > 0) {
        [self.rows removeObjectsAtIndexes:removeGroupIndexes];
        [self.tableView removeItemsAtIndexes:removeGroupIndexes inParent:nil withAnimation:NSTableViewAnimationEffectFade];
    }

    [self.sorter sortGroupsWithinUpdates:self.rows];
}

- (void)rebuildRows:(NSArray<Torrent*>*)allTorrents grouped:(BOOL)groupRows
{
    [self.tableView removeAllCollapsedGroups];

    NSArray<Torrent*>* selectedTorrents = self.tableView.selectedTorrents;

    [self.tableView beginUpdates];

    [self.tableView removeItemsAtIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.rows.count)] inParent:nil
                           withAnimation:NSTableViewAnimationSlideDown];

    if (groupRows) {
        NSMutableDictionary* groupsByIndex = [NSMutableDictionary dictionaryWithCapacity:GroupsController.groups.numberOfGroups];
        for (Torrent* torrent in allTorrents) {
            NSInteger const groupValue = torrent.groupValue;
            TorrentGroup* group = groupsByIndex[@(groupValue)];
            if (!group) {
                group = [[TorrentGroup alloc] initWithGroup:groupValue];
                groupsByIndex[@(groupValue)] = group;
            }

            [group.torrents addObject:torrent];
        }

        [self.rows setArray:groupsByIndex.allValues];

        NSSortDescriptor* groupDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"groupOrderValue" ascending:YES];
        [self.rows sortUsingDescriptors:@[ groupDescriptor ]];
    } else {
        [self.rows setArray:allTorrents];
    }

    [self.tableView insertItemsAtIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.rows.count)] inParent:nil
                           withAnimation:NSTableViewAnimationEffectFade];

    if (groupRows) {
        for (TorrentGroup* group in self.rows) {
            [self.tableView expandItem:group];
        }
    }

    self.tableView.selectedTorrents = selectedTorrents;
}

@end
