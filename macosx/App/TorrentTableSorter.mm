// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentTableSorter.h"
#import "TorrentGroup.h"
#import "TorrentSortDescriptors.h"
#import "NSMutableArrayAdditions.h"

@interface TorrentTableSorter ()
@property(nonatomic, weak) NSOutlineView* tableView;
@property(nonatomic, readonly) NSUserDefaults* defaults;
@end

@implementation TorrentTableSorter

- (instancetype)initWithTableView:(NSOutlineView*)tableView defaults:(NSUserDefaults*)defaults
{
    if ((self = [super init])) {
        _tableView = tableView;
        _defaults = defaults;
    }
    return self;
}

- (void)sortRows:(NSMutableArray*)rows includeQueueOrder:(BOOL)includeQueueOrder withinUpdates:(BOOL)withinUpdates
{
    SortType const sortType = [self.defaults stringForKey:@"Sort"];
    BOOL const reverse = [self.defaults boolForKey:@"SortReverse"];
    NSArray<NSSortDescriptor*>* descriptors = TorrentSortDescriptors(sortType, reverse, includeQueueOrder);
    if (!descriptors) {
        return;
    }

    BOOL beganTableUpdate = withinUpdates;

    if ([self.defaults boolForKey:@"SortByGroup"]) {
        for (TorrentGroup* group in rows) {
            [self rearrangeTorrentTableArray:group.torrents forParent:group withSortDescriptors:descriptors
                            beganTableUpdate:&beganTableUpdate];
        }
    } else {
        [self rearrangeTorrentTableArray:rows forParent:nil withSortDescriptors:descriptors beganTableUpdate:&beganTableUpdate];
    }

    if (beganTableUpdate && !withinUpdates) {
        [self.tableView endUpdates];
    }
}

- (void)sortGroupsWithinUpdates:(NSMutableArray*)groups
{
    BOOL beganUpdates = YES;
    NSSortDescriptor* order = [NSSortDescriptor sortDescriptorWithKey:@"groupOrderValue" ascending:YES];
    [self rearrangeTorrentTableArray:groups forParent:nil withSortDescriptors:@[ order ] beganTableUpdate:&beganUpdates];
}

- (void)rearrangeTorrentTableArray:(NSMutableArray*)rearrangeArray
                         forParent:(id)parent
               withSortDescriptors:(NSArray*)descriptors
                  beganTableUpdate:(BOOL*)beganTableUpdate
{
    for (NSUInteger currentIndex = 1; currentIndex < rearrangeArray.count; ++currentIndex) {
        // Insert after equal rows so ties retain their display order.
        NSUInteger const insertIndex = [rearrangeArray indexOfObject:rearrangeArray[currentIndex]
                                                       inSortedRange:NSMakeRange(0, currentIndex)
                                                             options:(NSBinarySearchingInsertionIndex | NSBinarySearchingLastEqual)
                                                     usingComparator:^NSComparisonResult(id obj1, id obj2) {
                                                         for (NSSortDescriptor* descriptor in descriptors) {
                                                             NSComparisonResult const result = [descriptor compareObject:obj1
                                                                                                                toObject:obj2];
                                                             if (result != NSOrderedSame) {
                                                                 return result;
                                                             }
                                                         }

                                                         return NSOrderedSame;
                                                     }];

        if (insertIndex != currentIndex) {
            if (!*beganTableUpdate) {
                *beganTableUpdate = YES;
                [self.tableView beginUpdates];
            }

            [rearrangeArray moveObjectAtIndex:currentIndex toIndex:insertIndex];
            [self.tableView moveItemAtIndex:currentIndex inParent:parent toIndex:insertIndex inParent:parent];
        }
    }

    NSAssert2(
        [rearrangeArray isEqualToArray:[rearrangeArray sortedArrayUsingDescriptors:descriptors]],
        @"Torrent rearranging didn't work! %@ %@",
        rearrangeArray,
        [rearrangeArray sortedArrayUsingDescriptors:descriptors]);
}

@end
