// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "QuickLookController.h"

#import "InspectorViewController.h"
#import "Torrent.h"
#import "TorrentTableView.h"

@interface QuickLookController ()

@property(nonatomic, readonly) TorrentTableView* fTableView;
@property(nonatomic, readonly) InspectorViewController* fInfoController;

@end

@implementation QuickLookController

- (instancetype)initWithTableView:(TorrentTableView*)tableView infoController:(InspectorViewController*)infoController
{
    if ((self = [super init])) {
        _fTableView = tableView;
        _fInfoController = infoController;
    }

    return self;
}

- (NSArray<id<QLPreviewItem>>*)previewItems
{
    if (self.fInfoController.canQuickLook) {
        return self.fInfoController.quickLookURLs;
    }

    NSArray<Torrent*>* selected = self.fTableView.selectedTorrents;
    NSMutableArray<Torrent*>* items = [NSMutableArray arrayWithCapacity:selected.count];
    for (Torrent* torrent in selected) {
        if ((torrent.folder || torrent.complete) && torrent.dataLocation) {
            [items addObject:torrent];
        }
    }

    return items;
}

- (NSInteger)numberOfPreviewItemsInPreviewPanel:(QLPreviewPanel*)panel
{
    return self.previewItems.count;
}

- (id<QLPreviewItem>)previewPanel:(QLPreviewPanel*)panel previewItemAtIndex:(NSInteger)index
{
    return self.previewItems[index];
}

- (BOOL)previewPanel:(QLPreviewPanel*)panel handleEvent:(NSEvent*)event
{
    return NO;
}

- (NSRect)previewPanel:(QLPreviewPanel*)panel sourceFrameOnScreenForPreviewItem:(id<QLPreviewItem>)item
{
    if (self.fInfoController.canQuickLook) {
        return [self.fInfoController quickLookSourceFrameForPreviewItem:item];
    }

    NSWindow* window = self.fTableView.window;
    if (!window.visible) {
        return NSZeroRect;
    }

    NSInteger const row = [self.fTableView rowForItem:item];
    if (row == -1) {
        return NSZeroRect;
    }

    NSRect frame = [self.fTableView iconRectForRow:row];
    if (!NSIntersectsRect(self.fTableView.visibleRect, frame)) {
        return NSZeroRect;
    }

    frame.origin = [self.fTableView convertPoint:frame.origin toView:nil];
    frame = [window convertRectToScreen:frame];
    frame.origin.y -= frame.size.height;
    return frame;
}

@end
