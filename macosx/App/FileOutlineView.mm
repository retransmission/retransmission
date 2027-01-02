// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "BaseFileNameCellView.h"
#import "FileListNode.h"
#import "FileOutlineView.h"
#import "Torrent.h"

@interface FileOutlineView ()<NSMenuItemValidation>

@end

@implementation FileOutlineView

- (NSMenu*)menuForEvent:(NSEvent*)event
{
    NSInteger const row = [self rowAtPoint:[self convertPoint:event.locationInWindow fromView:nil]];

    if (row >= 0) {
        if (![self isRowSelected:row]) {
            [self selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:NO];
        }
    } else {
        [self deselectAll:self];
    }

    return self.menu;
}

- (NSString*)fileLocationAtRow:(NSInteger)row
{
    FileListNode* node = [self itemAtRow:row];
    return [node.torrent fileLocation:node];
}

- (BOOL)validateMenuItem:(NSMenuItem*)item
{
    if (item.action != @selector(revealFile:)) {
        return YES;
    }

    NSIndexSet* rows = self.selectedRowIndexes;
    return [rows indexPassingTest:^BOOL(NSUInteger row, BOOL* /*stop*/) {
               return [self fileLocationAtRow:row] != nil;
           }] != NSNotFound;
}

- (void)revealFile:(id)sender
{
    NSMutableArray<NSURL*>* urls = [NSMutableArray array];
    [self.selectedRowIndexes enumerateIndexesUsingBlock:^(NSUInteger row, BOOL* /*stop*/) {
        if (NSString* path = [self fileLocationAtRow:row]) {
            [urls addObject:[NSURL fileURLWithPath:path]];
        }
    }];

    if (urls.count > 0) {
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:urls];
    }
}

- (NSRect)iconRectForRow:(NSInteger)row
{
    NSView* view = [self viewAtColumn:[self columnWithIdentifier:@"Name"] row:row makeIfNecessary:NO];
    if (![view isKindOfClass:[BaseFileNameCellView class]]) {
        return NSZeroRect;
    }

    __auto_type cellView = (BaseFileNameCellView*)view;
    NSImageView* iconView = [cellView valueForKey:@"iconView"];
    if (!iconView) {
        return NSZeroRect;
    }

    NSRect iconRect = [self convertRect:iconView.frame fromView:cellView];
    iconRect.origin.x += self.indentationPerLevel * (CGFloat)([self levelForRow:row] + 1);
    return iconRect;
}

@end
