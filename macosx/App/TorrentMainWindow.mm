// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentMainWindow.h"
#import "TorrentMainView.h"

@implementation TorrentMainWindow

- (instancetype)initWithMainView:(TorrentMainView*)mainView inspector:(NSViewController*)inspector
{
    self = [super initWithContentRect:NSMakeRect(71, 712, 480, 269)
                            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                                       NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView)
                              backing:NSBackingStoreBuffered
                                defer:NO];

    if (self) {
        self.title = @"Retransmission";
        self.frameAutosaveName = @"TransmissionWindow";
        self.minSize = NSMakeSize(350, 5);
        self.tabbingMode = NSWindowTabbingModeDisallowed;
        self.releasedWhenClosed = NO;
        self.restorable = NO;

        NSViewController* list = [[NSViewController alloc] init];
        list.view = mainView;
        NSSplitViewItem* listItem = [NSSplitViewItem splitViewItemWithViewController:list];
        listItem.minimumThickness = 350;

        _inspectorItem = [NSSplitViewItem inspectorWithViewController:inspector];
        _inspectorItem.maximumThickness = 600;
        _inspectorItem.minimumThickness = 350;
        _inspectorItem.canCollapse = YES;
        _inspectorItem.allowsFullHeightLayout = NO;
        _inspectorItem.collapseBehavior = NSSplitViewItemCollapseBehaviorPreferResizingSplitViewWithFixedSiblings;
        _inspectorItem.collapsed = ![NSUserDefaults.standardUserDefaults boolForKey:@"InfoVisible"];

        NSSplitViewController* split = [[NSSplitViewController alloc] init];
        split.splitView.vertical = YES;
        split.splitView.dividerStyle = NSSplitViewDividerStyleThin;
        [split addSplitViewItem:listItem];
        [split addSplitViewItem:_inspectorItem];
        self.contentViewController = split;
    }
    return self;
}

@end
