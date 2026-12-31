// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "MainToolbarController.h"
#import "Torrent.h"

typedef NSString* ToolbarItemIdentifier NS_TYPED_EXTENSIBLE_ENUM;

static ToolbarItemIdentifier const ToolbarItemIdentifierCreate = @"Toolbar Create";
static ToolbarItemIdentifier const ToolbarItemIdentifierOpenFile = @"Toolbar Open";
static ToolbarItemIdentifier const ToolbarItemIdentifierOpenWeb = @"Toolbar Open Web";
static ToolbarItemIdentifier const ToolbarItemIdentifierRemove = @"Toolbar Remove";
static ToolbarItemIdentifier const ToolbarItemIdentifierInfo = @"Toolbar Info";
static ToolbarItemIdentifier const ToolbarItemIdentifierPauseResumeAll = @"Toolbar Pause / Resume All";
static ToolbarItemIdentifier const ToolbarItemIdentifierPauseResumeSelected = @"Toolbar Pause / Resume Selected";
static ToolbarItemIdentifier const ToolbarItemIdentifierFilter = @"Toolbar Toggle Filter";
static ToolbarItemIdentifier const ToolbarItemIdentifierQuickLook = @"Toolbar QuickLook";
static ToolbarItemIdentifier const ToolbarItemIdentifierShare = @"Toolbar Share";

typedef NS_ENUM(NSUInteger, ToolbarGroupTag) { //
    ToolbarGroupTagPause = 0,
    ToolbarGroupTagResume = 1
};

@interface MainToolbarController ()<NSToolbarDelegate>

@property(nonatomic, weak) id<MainToolbarControllerDelegate> delegate;

@end

@implementation MainToolbarController

- (instancetype)initWithDelegate:(id<MainToolbarControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _delegate = delegate;
        _toolbar = [[NSToolbar alloc] initWithIdentifier:@"TRMainToolbar"];
        _toolbar.delegate = self;
        _toolbar.allowsUserCustomization = YES;
        _toolbar.autosavesConfiguration = YES;
        _toolbar.displayMode = NSToolbarDisplayModeIconOnly;
    }
    return self;
}

- (void)validate
{
    [self.toolbar validateVisibleItems];
}

- (void)updateInspectorButton
{
    for (NSToolbarItem* item in self.toolbar.visibleItems) {
        if ([item.itemIdentifier isEqualToString:ToolbarItemIdentifierInfo]) {
            [item validate];
            break;
        }
    }
}

#pragma mark - Toolbar

- (NSToolbarItem*)toolbarItemWithIdentifier:(NSString*)identifier
{
    NSToolbarItem* item = [[NSToolbarItem alloc] initWithItemIdentifier:identifier];
    // The target also validates the corresponding overflow menu item.
    item.target = self.delegate;
    return item;
}

- (NSImage*)toolbarSymbol:(NSString*)symbolName active:(BOOL)active
{
    NSImage* img = [NSImage imageWithSystemSymbolName:symbolName accessibilityDescription:nil];
    if (active) {
        NSImageSymbolConfiguration* config = [NSImageSymbolConfiguration configurationWithHierarchicalColor:[NSColor controlAccentColor]];
        return [img imageWithSymbolConfiguration:config];
    }
    return img;
}

- (NSToolbarItem*)toolbar:(NSToolbar*)toolbar itemForItemIdentifier:(NSString*)ident willBeInsertedIntoToolbar:(BOOL)flag
{
    if ([ident isEqualToString:ToolbarItemIdentifierCreate]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Create", "Create toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Create Torrent File", "Create toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Create a new torrent", "Create toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"doc.badge.plus" accessibilityDescription:nil];
        item.action = @selector(createFile:);
        item.autovalidates = NO;

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierOpenFile]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Open", "Open toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Open Torrent Files", "Open toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Open a torrent", "Open toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"folder" accessibilityDescription:nil];
        item.action = @selector(openShowSheet:);
        item.autovalidates = NO;

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierOpenWeb]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Open URL", "Open address toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Open URL", "Open address toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Open torrent from URL", "Open address toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"globe" accessibilityDescription:nil];
        item.action = @selector(openURLShowSheet:);
        item.autovalidates = NO;

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierRemove]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Remove", "Remove toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Remove Selected", "Remove toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Remove torrent", "Remove toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"nosign" accessibilityDescription:nil];
        item.action = @selector(removeNoDelete:);
        item.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierInfo]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Inspector", "Inspector toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Inspector", "Inspector toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Toggle the torrent inspector", "Inspector toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"info.circle" accessibilityDescription:nil];
        item.action = @selector(showInfo:);

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierPauseResumeAll]) {
        NSArray* images = @[
            [NSImage imageWithSystemSymbolName:@"pause.circle.fill" accessibilityDescription:nil],
            [NSImage imageWithSystemSymbolName:@"arrow.clockwise.circle.fill" accessibilityDescription:nil]
        ];

        NSArray* labels = @[
            NSLocalizedString(@"Pause all torrents", "All toolbar item -> segment label"),
            NSLocalizedString(@"Start all torrents", "All toolbar item -> segment label")
        ];

        NSToolbarItemGroup* groupItem = [NSToolbarItemGroup groupWithItemIdentifier:ident images:images
                                                                      selectionMode:NSToolbarItemGroupSelectionModeMomentary
                                                                             labels:labels
                                                                             target:self
                                                                             action:@selector(allToolbarClicked:)];

        groupItem.controlRepresentation = NSToolbarItemGroupControlRepresentationExpanded;

        groupItem.label = NSLocalizedString(@"Apply All", "All toolbar item -> label");
        groupItem.paletteLabel = NSLocalizedString(@"Pause / Resume All", "All toolbar item -> palette label");
        groupItem.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        groupItem.subitems[ToolbarGroupTagPause].autovalidates = NO;
        groupItem.subitems[ToolbarGroupTagResume].autovalidates = NO;
        groupItem.subitems[ToolbarGroupTagPause].toolTip = labels[ToolbarGroupTagPause];
        groupItem.subitems[ToolbarGroupTagResume].toolTip = labels[ToolbarGroupTagResume];

        return groupItem;
    } else if ([ident isEqualToString:ToolbarItemIdentifierPauseResumeSelected]) {
        NSArray* images = @[
            [NSImage imageWithSystemSymbolName:@"pause" accessibilityDescription:nil],
            [NSImage imageWithSystemSymbolName:@"arrow.clockwise" accessibilityDescription:nil]
        ];

        NSArray* labels = @[
            NSLocalizedString(@"Pause torrent", "Selected toolbar item -> segment label"),
            NSLocalizedString(@"Start torrent", "Selected toolbar item -> segment label")
        ];

        NSToolbarItemGroup* groupItem = [NSToolbarItemGroup groupWithItemIdentifier:ident images:images
                                                                      selectionMode:NSToolbarItemGroupSelectionModeMomentary
                                                                             labels:labels
                                                                             target:self
                                                                             action:@selector(selectedToolbarClicked:)];

        groupItem.controlRepresentation = NSToolbarItemGroupControlRepresentationExpanded;

        groupItem.label = NSLocalizedString(@"Apply Selected", "Selected toolbar item -> label");
        groupItem.paletteLabel = NSLocalizedString(@"Pause / Resume Selected", "Selected toolbar item -> palette label");
        groupItem.visibilityPriority = NSToolbarItemVisibilityPriorityHigh;
        groupItem.subitems[ToolbarGroupTagPause].autovalidates = NO;
        groupItem.subitems[ToolbarGroupTagResume].autovalidates = NO;
        groupItem.subitems[ToolbarGroupTagPause].toolTip = labels[ToolbarGroupTagPause];
        groupItem.subitems[ToolbarGroupTagResume].toolTip = labels[ToolbarGroupTagResume];

        return groupItem;
    } else if ([ident isEqualToString:ToolbarItemIdentifierFilter]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Filter", "Filter toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Toggle Filter", "Filter toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Toggle the filter bar", "Filter toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"magnifyingglass" accessibilityDescription:nil];
        item.action = @selector(toggleFilterBar:);

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierQuickLook]) {
        NSToolbarItem* item = [self toolbarItemWithIdentifier:ident];

        item.label = NSLocalizedString(@"Quick Look", "QuickLook toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Quick Look", "QuickLook toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Quick Look", "QuickLook toolbar item -> tooltip");
        item.image = [NSImage imageWithSystemSymbolName:@"eye" accessibilityDescription:nil];
        item.action = @selector(toggleQuickLook:);
        item.visibilityPriority = NSToolbarItemVisibilityPriorityLow;

        return item;
    } else if ([ident isEqualToString:ToolbarItemIdentifierShare]) {
        NSSharingServicePickerToolbarItem* item = [[NSSharingServicePickerToolbarItem alloc] initWithItemIdentifier:ident];

        item.delegate = self.delegate;

        item.label = NSLocalizedString(@"Share", "Share toolbar item -> label");
        item.paletteLabel = NSLocalizedString(@"Share", "Share toolbar item -> palette label");
        item.toolTip = NSLocalizedString(@"Share torrent file", "Share toolbar item -> tooltip");
        item.visibilityPriority = NSToolbarItemVisibilityPriorityLow;

        return item;
    } else {
        return nil;
    }
}

- (void)allToolbarClicked:(NSToolbarItemGroup*)sender
{
    NSInteger segment = sender.selectedIndex;
    switch (segment) {
    case ToolbarGroupTagPause:
        [self.delegate stopAllTorrents:sender];
        break;
    case ToolbarGroupTagResume:
        [self.delegate resumeAllTorrents:sender];
        break;
    }
}

- (void)selectedToolbarClicked:(NSToolbarItemGroup*)sender
{
    NSInteger segment = sender.selectedIndex;
    switch (segment) {
    case ToolbarGroupTagPause:
        [self.delegate stopSelectedTorrents:sender];
        break;
    case ToolbarGroupTagResume:
        [self.delegate resumeSelectedTorrents:sender];
        break;
    }
}

- (NSArray*)toolbarAllowedItemIdentifiers:(NSToolbar*)toolbar
{
    return @[
        ToolbarItemIdentifierCreate,
        ToolbarItemIdentifierOpenFile,
        ToolbarItemIdentifierOpenWeb,
        ToolbarItemIdentifierRemove,
        ToolbarItemIdentifierPauseResumeSelected,
        ToolbarItemIdentifierPauseResumeAll,
        ToolbarItemIdentifierShare,
        ToolbarItemIdentifierQuickLook,
        ToolbarItemIdentifierFilter,
        ToolbarItemIdentifierInfo,
        NSToolbarSpaceItemIdentifier,
        NSToolbarFlexibleSpaceItemIdentifier
    ];
}

- (NSArray*)toolbarDefaultItemIdentifiers:(NSToolbar*)toolbar
{
    return @[
        ToolbarItemIdentifierCreate,
        ToolbarItemIdentifierOpenFile,
        ToolbarItemIdentifierRemove,
        NSToolbarSpaceItemIdentifier,
        ToolbarItemIdentifierPauseResumeAll,
        NSToolbarFlexibleSpaceItemIdentifier,
        ToolbarItemIdentifierShare,
        ToolbarItemIdentifierQuickLook,
        ToolbarItemIdentifierFilter,
        ToolbarItemIdentifierInfo,
    ];
}

- (BOOL)validateToolbarItem:(NSToolbarItem*)toolbarItem
{
    NSString* ident = toolbarItem.itemIdentifier;

    //enable remove item
    if ([ident isEqualToString:ToolbarItemIdentifierRemove]) {
        return self.delegate.mainToolbarHasSelection;
    }

    // enable all torrents pause/resume segment
    if ([ident isEqualToString:ToolbarItemIdentifierPauseResumeAll]) {
        NSToolbarItemGroup* group = (NSToolbarItemGroup*)toolbarItem;

        BOOL canPauseAll = NO;
        for (Torrent* torrent in self.delegate.mainToolbarAllTorrents) {
            if (torrent.active || torrent.waitingToStart) {
                canPauseAll = YES;
                break;
            }
        }

        BOOL canResumeAll = NO;
        for (Torrent* torrent in self.delegate.mainToolbarAllTorrents) {
            if (!torrent.active && !torrent.waitingToStart && !torrent.finishedSeeding) {
                canResumeAll = YES;
                break;
            }
        }

        group.subitems[ToolbarGroupTagPause].enabled = canPauseAll;
        group.subitems[ToolbarGroupTagResume].enabled = canResumeAll;

        return canPauseAll || canResumeAll;
    }

    // enable selected torrents pause/resume segment
    if ([ident isEqualToString:ToolbarItemIdentifierPauseResumeSelected]) {
        NSToolbarItemGroup* group = (NSToolbarItemGroup*)toolbarItem;

        BOOL canPauseSelected = NO;
        for (Torrent* torrent in self.delegate.selectedTorrents) {
            if (torrent.active || torrent.waitingToStart) {
                canPauseSelected = YES;
                break;
            }
        }

        BOOL canResumeSelected = NO;
        for (Torrent* torrent in self.delegate.selectedTorrents) {
            if (!torrent.active && !torrent.waitingToStart) {
                canResumeSelected = YES;
                break;
            }
        }

        group.subitems[ToolbarGroupTagPause].enabled = canPauseSelected;
        group.subitems[ToolbarGroupTagResume].enabled = canResumeSelected;

        return canPauseSelected || canResumeSelected;
    }

    //set info item
    if ([ident isEqualToString:ToolbarItemIdentifierInfo]) {
        toolbarItem.image = [self toolbarSymbol:@"info.circle" active:self.delegate.mainToolbarInfoVisible];
        return YES;
    }

    //set filter item
    if ([ident isEqualToString:ToolbarItemIdentifierFilter]) {
        BOOL shown = self.delegate.mainToolbarFilterBarVisible;
        toolbarItem.image = [self toolbarSymbol:@"magnifyingglass" active:shown];
        return YES;
    }

    //set quick look item
    if ([ident isEqualToString:ToolbarItemIdentifierQuickLook]) {
        toolbarItem.image = [self toolbarSymbol:@"eye" active:self.delegate.mainToolbarQuickLookVisible];
        return self.delegate.mainToolbarHasSelection;
    }

    return YES;
}

@end
