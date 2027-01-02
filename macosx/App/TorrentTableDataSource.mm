// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentTableDataSource.h"
#import "Torrent.h"
#import "TorrentGroup.h"
#import "TorrentSortDescriptors.h"
#import "TorrentTableUpdater.h"

static NSPasteboardType const kTorrentTableViewDataType = @"org.retransmission.retransmission.torrent-id";

@interface TorrentTableDataSource ()
@property(nonatomic, readonly) TorrentTableUpdater* tableUpdater;
@property(nonatomic, readonly) NSUserDefaults* defaults;
@property(nonatomic, weak) id<TorrentTableDataSourceDelegate> delegate;
@end

@implementation TorrentTableDataSource

+ (NSPasteboardType)pasteboardType
{
    return kTorrentTableViewDataType;
}

- (instancetype)initWithTableUpdater:(TorrentTableUpdater*)tableUpdater
                            defaults:(NSUserDefaults*)defaults
                            delegate:(id<TorrentTableDataSourceDelegate>)delegate
{
    if ((self = [super init])) {
        _tableUpdater = tableUpdater;
        _defaults = defaults;
        _delegate = delegate;
    }
    return self;
}

- (NSInteger)outlineView:(NSOutlineView*)outlineView numberOfChildrenOfItem:(id)item
{
    if (item) {
        return ((TorrentGroup*)item).torrents.count;
    } else {
        return self.tableUpdater.rows.count;
    }
}

- (id)outlineView:(NSOutlineView*)outlineView child:(NSInteger)index ofItem:(id)item
{
    if (item) {
        return ((TorrentGroup*)item).torrents[index];
    } else {
        return self.tableUpdater.rows[index];
    }
}

- (BOOL)outlineView:(NSOutlineView*)outlineView isItemExpandable:(id)item
{
    return ![item isKindOfClass:[Torrent class]];
}

- (id<NSPasteboardWriting>)outlineView:(NSOutlineView*)outlineView pasteboardWriterForItem:(id)item
{
    if (![item isKindOfClass:Torrent.class]) {
        return nil;
    }
    if (![self.defaults boolForKey:@"SortByGroup"] && ![[self.defaults stringForKey:@"Sort"] isEqualToString:SortTypeOrder]) {
        return nil;
    }

    Torrent* torrent = item;
    NSPasteboardItem* writer = [[NSPasteboardItem alloc] init];
    return [writer setPropertyList:@(torrent.id) forType:kTorrentTableViewDataType] ? writer : nil;
}

- (NSDragOperation)outlineView:(NSOutlineView*)outlineView
                  validateDrop:(id<NSDraggingInfo>)info
                  proposedItem:(id)item
            proposedChildIndex:(NSInteger)index
{
    NSPasteboard* pasteboard = info.draggingPasteboard;
    if (info.draggingSource == outlineView && [pasteboard.types containsObject:kTorrentTableViewDataType]) {
        if ([self.defaults boolForKey:@"SortByGroup"]) {
            if (!item) {
                return NSDragOperationNone;
            }

            if ([[self.defaults stringForKey:@"Sort"] isEqualToString:SortTypeOrder]) {
                if ([item isKindOfClass:[Torrent class]]) {
                    TorrentGroup* group = [outlineView parentForItem:item];
                    index = [group.torrents indexOfObject:item] + 1;
                    item = group;
                }
            } else {
                if ([item isKindOfClass:[Torrent class]]) {
                    item = [outlineView parentForItem:item];
                }
                index = NSOutlineViewDropOnItemIndex;
            }
        } else {
            if (index == NSOutlineViewDropOnItemIndex) {
                return NSDragOperationNone;
            }

            if (item) {
                index = [outlineView rowForItem:item] + 1;
                item = nil;
            }
        }

        [outlineView setDropItem:item dropChildIndex:index];
        return NSDragOperationGeneric;
    }

    return NSDragOperationNone;
}

- (BOOL)outlineView:(NSOutlineView*)outlineView acceptDrop:(id<NSDraggingInfo>)info item:(id)item childIndex:(NSInteger)newRow
{
    NSPasteboard* pasteboard = info.draggingPasteboard;
    if (info.draggingSource == outlineView && [pasteboard.types containsObject:kTorrentTableViewDataType]) {
        NSArray<NSPasteboardItem*>* items = pasteboard.pasteboardItems;
        NSMutableSet<NSNumber*>* identifiers = [NSMutableSet setWithCapacity:items.count];
        for (NSPasteboardItem* writer in items) {
            NSNumber* identifier = [writer propertyListForType:kTorrentTableViewDataType];
            if (![identifier isKindOfClass:NSNumber.class]) {
                return NO;
            }
            [identifiers addObject:identifier];
        }

        // Rows can change while dragging. Resolve the whole selection in display order before moving anything.
        NSMutableArray<Torrent*>* movingTorrents = [NSMutableArray arrayWithCapacity:items.count];
        NSInteger const rowCount = outlineView.numberOfRows;
        for (NSInteger row = 0; row < rowCount && movingTorrents.count < items.count; ++row) {
            Torrent* torrent = [outlineView itemAtRow:row];
            if ([torrent isKindOfClass:Torrent.class] && [identifiers containsObject:@(torrent.id)]) {
                [movingTorrents addObject:torrent];
            }
        }
        if (movingTorrents.count == 0 || movingTorrents.count != items.count) {
            return NO;
        }

        BOOL const grouped = [self.defaults boolForKey:@"SortByGroup"];
        BOOL const byQueue = [[self.defaults stringForKey:@"Sort"] isEqualToString:SortTypeOrder];
        if (grouped != (item != nil) || (!byQueue && newRow != NSOutlineViewDropOnItemIndex)) {
            return NO;
        }
        if (item && (![item isKindOfClass:TorrentGroup.class] || [self.tableUpdater.rows indexOfObjectIdenticalTo:item] == NSNotFound)) {
            return NO;
        }
        TorrentGroup* group = item;
        NSArray* groupTorrents = group ? group.torrents : self.tableUpdater.rows;
        if (newRow == NSOutlineViewDropOnItemIndex) {
            if (!group) {
                return NO;
            }
        } else if (newRow < 0 || static_cast<NSUInteger>(newRow) > groupTorrents.count) {
            return NO;
        }

        [self.delegate moveTorrents:movingTorrents toGroup:group childIndex:newRow];
        return YES;
    }
    return NO;
}

@end
