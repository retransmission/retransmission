// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import <QuartzCore/QuartzCore.h>

#import "CocoaCompatibility.h"

#import "TorrentTableView.h"
#import "Controller.h"
#import "FileListNode.h"
#import "InfoOptionsViewController.h"
#import "NSStringAdditions.h"
#import "Torrent.h"
#import "TorrentCell.h"
#import "SmallTorrentCell.h"
#import "GroupCell.h"
#import "TorrentGroup.h"
#import "GroupsController.h"
#import "NSImageAdditions.h"
#import "TorrentCellActionButton.h"
#import "TorrentCellControlButton.h"
#import "TorrentCellRevealButton.h"
#import "TorrentContextMenuProvider.h"

static CGFloat const kGroupSeparatorHeight = 18.0;

static NSInteger const kMaxGroup = 999999;

static NSTimeInterval const kToggleProgressSeconds = 0.175;

@interface TorrentTableViewHoveringData : NSObject
@property(nonatomic, nullable, weak) Torrent* hoveredTorrent;
@property(nonatomic, nullable, copy) NSString* statusText;
@end
@implementation TorrentTableViewHoveringData
@end

@interface TorrentTableView ()

@property(nonatomic, readonly) NSUserDefaults* fDefaults;

@property(nonatomic, readonly) NSMutableIndexSet* fCollapsedGroups;

@property(nonatomic) NSMenu* fContextRow;
@property(nonatomic) NSMenu* fContextNoRow;

@property(nonatomic) CGFloat piecesBarPercent;

@property(nonatomic) BOOL fActionPopoverShown;
@property(nonatomic) NSView* fPositioningView;

@property(nonatomic) TorrentTableViewHoveringData* hoveringData;

@end

@implementation TorrentTableView

+ (id)defaultAnimationForKey:(NSAnimatablePropertyKey)key
{
    if ([key isEqualToString:@"piecesBarPercent"]) {
        auto animation = [CABasicAnimation animation];
        animation.duration = kToggleProgressSeconds;
        animation.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        return animation;
    }
    return [super defaultAnimationForKey:key];
}

- (instancetype)initWithFrame:(NSRect)frameRect
{
    if ((self = [super initWithFrame:frameRect])) {
        self.hoveringData = [[TorrentTableViewHoveringData alloc] init];
        _fDefaults = NSUserDefaults.standardUserDefaults;

        NSData* groupData;
        if ((groupData = [_fDefaults dataForKey:@"CollapsedGroupIndexes"])) {
            _fCollapsedGroups = [NSKeyedUnarchiver unarchivedObjectOfClass:NSMutableIndexSet.class fromData:groupData error:nil];
        } else if ([_fDefaults objectForKey:@"CollapsedGroups"]) {
            // Dropped unread: it's Transmission 3's NSArchiver data, and NSUnarchiver instantiates any class such data names.
            [_fDefaults removeObjectForKey:@"CollapsedGroups"];
        }
        if (_fCollapsedGroups == nil) {
            _fCollapsedGroups = [[NSMutableIndexSet alloc] init];
        }

        _fActionPopoverShown = NO;

        self.delegate = self;
        self.indentationPerLevel = 0;

        _piecesBarPercent = [_fDefaults boolForKey:@"PiecesBar"] ? 1.0 : 0.0;

        self.style = NSTableViewStyleFullWidth;

        [self setupUI];
    }

    return self;
}

- (void)setFController:(Controller*)fController
{
    _fController = fController;
    if (_fController != nil) {
        self.fContextRow = [TorrentContextMenuProvider makeRowContextMenuWithTarget:_fController];
        self.fContextNoRow = [TorrentContextMenuProvider makeNoRowContextMenuWithTarget:_fController];
    }
}

- (void)setupUI
{
    self.headerView = nil;
    self.target = self;
    self.doubleAction = @selector(handleDoubleClick:);

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(reloadVisibleRows) name:@"RefreshTorrentTable"
                                             object:nil];
}

- (void)setPiecesBarPercent:(CGFloat)piecesBarPercent
{
    _piecesBarPercent = piecesBarPercent;
    [self reloadVisibleRows];
}

// make sure we don't lose selection on manual reloads
- (void)reloadData
{
    // remember the items, not selectedTorrents: a collapsed group's torrents have no rows
    NSMutableArray* selectedItems = [NSMutableArray arrayWithCapacity:self.numberOfSelectedRows];
    [self.selectedRowIndexes enumerateIndexesUsingBlock:^(NSUInteger row, BOOL*) {
        [selectedItems addObject:[self itemAtRow:row]];
    }];

    [super reloadData];

    [self selectItems:selectedItems];
}

- (void)reloadVisibleRows
{
    NSRect visibleRect = self.visibleRect;
    NSRange range = [self rowsInRect:visibleRect];

    // since we use floating group rows, we need some magic to find visible group rows
    if ([self.fDefaults boolForKey:@"SortByGroup"]) {
        NSInteger location = range.location;
        NSInteger length = range.length;
        NSRange fullRange = NSMakeRange(0, length + location);
        NSIndexSet* fullIndexSet = [NSIndexSet indexSetWithIndexesInRange:fullRange];
        NSMutableIndexSet* visibleIndexSet = [[NSMutableIndexSet alloc] init];

        [fullIndexSet enumerateIndexesUsingBlock:^(NSUInteger row, BOOL*) {
            id rowItem = [self itemAtRow:row];
            if ([rowItem isKindOfClass:[TorrentGroup class]]) {
                [visibleIndexSet addIndex:row];
            } else if (NSIntersectsRect(visibleRect, [self rectOfRow:row])) {
                [visibleIndexSet addIndex:row];
            }
        }];

        [self reloadDataForRowIndexes:visibleIndexSet columnIndexes:[NSIndexSet indexSetWithIndex:0]];
    } else {
        [self reloadDataForRowIndexes:[NSIndexSet indexSetWithIndexesInRange:range] columnIndexes:[NSIndexSet indexSetWithIndex:0]];
    }
}

- (void)reloadDataForRowIndexes:(NSIndexSet*)rowIndexes columnIndexes:(NSIndexSet*)columnIndexes
{
    [super reloadDataForRowIndexes:rowIndexes columnIndexes:columnIndexes];

    // redraw fControlButton
    BOOL minimal = [self.fDefaults boolForKey:@"SmallView"];
    [rowIndexes enumerateIndexesUsingBlock:^(NSUInteger row, BOOL*) {
        id rowItem = [self itemAtRow:row];
        if (![rowItem isKindOfClass:[TorrentGroup class]]) {
            if (minimal) {
                SmallTorrentCell* smallCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
                [smallCell.fControlButton resetImage];
            } else {
                TorrentCell* torrentCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
                [torrentCell.fControlButton resetImage];
            }
        }
    }];
}

- (BOOL)usesAlternatingRowBackgroundColors
{
    return ![self.fDefaults boolForKey:@"SmallView"];
}

- (BOOL)isGroupCollapsed:(NSInteger)value
{
    if (value == -1) {
        value = kMaxGroup;
    }

    return [self.fCollapsedGroups containsIndex:value];
}

- (void)removeCollapsedGroup:(NSInteger)value
{
    if (value == -1) {
        value = kMaxGroup;
    }

    [self.fCollapsedGroups removeIndex:value];
}

- (void)removeAllCollapsedGroups
{
    [self.fCollapsedGroups removeAllIndexes];
}

- (void)saveCollapsedGroups
{
    [self.fDefaults setObject:[NSKeyedArchiver archivedDataWithRootObject:self.fCollapsedGroups requiringSecureCoding:YES error:nil]
                       forKey:@"CollapsedGroupIndexes"];
}

- (BOOL)outlineView:(NSOutlineView*)outlineView isGroupItem:(id)item
{
    // We are implementing our own group styling.
    // Apple's default group styling conflicts with this.
    return NO;
}

- (CGFloat)outlineView:(NSOutlineView*)outlineView heightOfRowByItem:(id)item
{
    return [item isKindOfClass:[Torrent class]] ? self.rowHeight : kGroupSeparatorHeight;
}

- (NSView*)outlineView:(NSOutlineView*)outlineView viewForTableColumn:(NSTableColumn*)tableColumn item:(id)item
{
    if ([item isKindOfClass:[Torrent class]]) {
        Torrent* torrent = (Torrent*)item;
        BOOL const minimal = [self.fDefaults boolForKey:@"SmallView"];
        BOOL const error = torrent.anyErrorOrWarning;

        TorrentCell* torrentCell;
        if (minimal) {
            torrentCell = [outlineView makeViewWithIdentifier:@"SmallTorrentCell" owner:self];
            if (!torrentCell) {
                torrentCell = [[SmallTorrentCell alloc] initWithFrame:NSMakeRect(0, 0, NSWidth(outlineView.bounds), self.rowHeight)];
                torrentCell.identifier = @"SmallTorrentCell";
                [torrentCell layoutSubtreeIfNeeded];
            }

            // set torrent icon or error badge
            torrentCell.fIconView.image = error ? [NSImage re_multicolorSymbolNamed:@"exclamationmark.triangle.fill"] : torrent.icon;

            // set torrent status
            torrentCell.fTorrentStatusField.stringValue = [self.fDefaults boolForKey:@"DisplaySmallStatusRegular"] ?
                torrent.shortStatusString :
                torrent.remainingTimeString;
        } else {
            torrentCell = [outlineView makeViewWithIdentifier:@"TorrentCell" owner:self];
            if (!torrentCell) {
                torrentCell = [[TorrentCell alloc] initWithFrame:NSMakeRect(0, 0, NSWidth(outlineView.bounds), self.rowHeight)];
                torrentCell.identifier = @"TorrentCell";
                [torrentCell layoutSubtreeIfNeeded];
            }

            torrentCell.fTorrentProgressField.stringValue = torrent.progressString;

            // set torrent icon and error badge
            [torrentCell setAnyErrorOrWarning:error];
            torrentCell.fIconView.image = torrent.icon;

            // set torrent status
            NSString* status;
            if (item == self.hoveringData.hoveredTorrent) {
                status = self.hoveringData.statusText;
            }
            torrentCell.fTorrentStatusField.stringValue = status ?: torrent.statusString;
        }

        torrentCell.fTorrentTableView = self;

        // setting objectValue updates the cell's progress bar
        torrentCell.objectValue = torrent;

        torrentCell.fTorrentTitleField.stringValue = torrent.name;

        torrentCell.fActionButton.action = @selector(displayTorrentActionPopover:);

        NSInteger const groupValue = torrent.groupValue;
        NSImage* groupImage;
        if (groupValue != -1) {
            if (![self.fDefaults boolForKey:@"SortByGroup"]) {
                NSColor* groupColor = [GroupsController.groups colorForIndex:groupValue];
                groupImage = [NSImage discIconWithColor:groupColor insetFactor:0];
            }
        }

        torrentCell.fGroupIndicatorView.image = groupImage;

        torrentCell.fControlButton.action = @selector(toggleControlForTorrent:);
        torrentCell.fRevealButton.action = @selector(revealTorrentFile:);

        // redraw buttons
        torrentCell.fControlButton.needsDisplay = YES;
        torrentCell.fRevealButton.needsDisplay = YES;

        return torrentCell;
    } else {
        TorrentGroup* group = (TorrentGroup*)item;
        GroupCell* groupCell = [outlineView makeViewWithIdentifier:@"GroupCell" owner:self];
        if (!groupCell) {
            groupCell = [[GroupCell alloc] initWithFrame:NSZeroRect];
            groupCell.identifier = @"GroupCell";
            __weak __auto_type weakSelf = self;
            groupCell.statusItemsClickHandler = ^(GroupCell* cell) {
                [weakSelf groupCellDidClicked:cell];
            };
        }

        NSInteger groupIndex = group.groupIndex;

        NSColor* groupColor = groupIndex != -1 ? [GroupsController.groups colorForIndex:groupIndex] :
                                                 [NSColor colorWithWhite:1.0 alpha:0];
        [groupCell updateImage:[NSImage discIconWithColor:groupColor insetFactor:0]];

        NSString* groupName = groupIndex != -1 ? [GroupsController.groups nameForIndex:groupIndex] :
                                                 NSLocalizedString(@"No Group", "Group table row");
        [groupCell updateTitle:groupName];

        auto aggregatedData = group.aggregatedData;
        BOOL displayGroupRowRatio = [self.fDefaults boolForKey:@"DisplayGroupRowRatio"];
        [groupCell updateDownloadSpeed:aggregatedData.downloadRate uploadSpeed:aggregatedData.uploadRate
                                 ratio:aggregatedData.ratio
                          displayRatio:displayGroupRowRatio];

        [groupCell updateTooltipForTorrentsCount:group.torrents.count];

        return groupCell;
    }
    return nil;
}

- (NSString*)outlineView:(NSOutlineView*)outlineView typeSelectStringForTableColumn:(NSTableColumn*)tableColumn item:(id)item
{
    if ([item isKindOfClass:[Torrent class]]) {
        return ((Torrent*)item).name;
    } else {
        return [self.dataSource outlineView:outlineView objectValueForTableColumn:[self tableColumnWithIdentifier:@"Group"]
                                     byItem:item];
    }
}

- (void)outlineViewItemDidExpand:(NSNotification*)notification
{
    TorrentGroup* group = notification.userInfo[@"NSObject"];
    NSInteger value = group.groupIndex;
    if (value < 0) {
        value = kMaxGroup;
    }

    if ([self.fCollapsedGroups containsIndex:value]) {
        [self.fCollapsedGroups removeIndex:value];
        [NSNotificationCenter.defaultCenter postNotificationName:@"OutlineExpandCollapse" object:self];
    }
}

- (void)outlineViewItemDidCollapse:(NSNotification*)notification
{
    TorrentGroup* group = notification.userInfo[@"NSObject"];
    NSInteger value = group.groupIndex;
    if (value < 0) {
        value = kMaxGroup;
    }

    [self.fCollapsedGroups addIndex:value];
    [NSNotificationCenter.defaultCenter postNotificationName:@"OutlineExpandCollapse" object:self];
}

- (void)handleDoubleClick:(id)sender
{
    NSInteger const row = self.clickedRow;
    id item = (row != -1) ? [self itemAtRow:row] : nil;
    if (!item || [item isKindOfClass:[Torrent class]]) {
        [self.fController showInfo];
    } else if ([self isItemExpanded:item]) {
        [self collapseItem:item];
    } else {
        [self expandItem:item];
    }
}

- (NSArray<Torrent*>*)selectedTorrents
{
    NSIndexSet* selectedIndexes = self.selectedRowIndexes;
    NSMutableArray* torrents = [NSMutableArray arrayWithCapacity:selectedIndexes.count]; // take a shot at guessing capacity
    for (NSUInteger i = selectedIndexes.firstIndex; i != NSNotFound; i = [selectedIndexes indexGreaterThanIndex:i]) {
        id item = [self itemAtRow:i];
        if ([item isKindOfClass:[Torrent class]]) {
            [torrents addObject:item];
        } else {
            NSArray* groupTorrents = ((TorrentGroup*)item).torrents;
            [torrents addObjectsFromArray:groupTorrents];
            if ([self isItemExpanded:item]) {
                i += groupTorrents.count;
            }
        }
    }

    return torrents;
}

- (void)setSelectedTorrents:(NSArray<Torrent*>*)selectedTorrents
{
    [self selectItems:selectedTorrents];
}

- (NSMenu*)menuForEvent:(NSEvent*)event
{
    NSInteger row = [self rowAtPoint:[self convertPoint:event.locationInWindow fromView:nil]];
    if (row >= 0) {
        if (![self isRowSelected:row]) {
            [self selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:NO];
        }
        return self.fContextRow;
    } else {
        [self deselectAll:self];
        return self.fContextNoRow;
    }
}

// make sure that the pause buttons become orange when holding down the option key
- (void)flagsChanged:(NSEvent*)event
{
    [super flagsChanged:event];

    NSRange visibleRows = [self rowsInRect:self.visibleRect];
    for (NSInteger i = visibleRows.location; i < NSMaxRange(visibleRows); i++) {
        TorrentCell* torrentCell = [self viewAtColumn:0 row:i makeIfNecessary:NO];
        if ([torrentCell isKindOfClass:[TorrentCell class]]) {
            [torrentCell.fControlButton updateImage];
        }
    }
}

- (void)cancelOperation:(id)sender
{
    // Esc only: AppKit also sends this for Command-period, the Pause shortcut, when Pause is disabled
    if (NSApp.currentEvent.modifierFlags & NSEventModifierFlagCommand) {
        return;
    }
    [self deselectAll:sender];
}

// option-command-f will focus the filter bar's search field
- (void)keyDown:(NSEvent*)event
{
    unichar const firstChar = event.charactersIgnoringModifiers.length > 0 ? [event.charactersIgnoringModifiers characterAtIndex:0] : 0;
    if (firstChar == 'f' && (event.modifierFlags & NSEventModifierFlagOption) && (event.modifierFlags & NSEventModifierFlagCommand)) {
        [self.fController focusFilterField];
    } else if (firstChar == ' ') {
        if (!event.isARepeat) {
            [self.fController toggleQuickLook];
        }
    } else {
        [super keyDown:event];
    }
}

- (NSRect)iconRectForRow:(NSInteger)row
{
    BOOL minimal = [self.fDefaults boolForKey:@"SmallView"];
    NSRect rect;

    if (minimal) {
        SmallTorrentCell* smallCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
        rect = smallCell.fActionButton.frame;
    } else {
        TorrentCell* torrentCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
        rect = torrentCell.fIconView.frame;
    }

    NSRect rowRect = [self rectOfRow:row];
    rect.origin.y += rowRect.origin.y;
    rect.origin.x += self.intercellSpacing.width;
    return rect;
}

- (BOOL)acceptsFirstResponder
{
    // add support to copy:
    return YES;
}

- (void)copy:(id)sender
{
    NSArray<Torrent*>* selectedTorrents = self.selectedTorrents;
    if (selectedTorrents.count == 0) {
        return;
    }
    NSPasteboard* pasteBoard = NSPasteboard.generalPasteboard;
    NSString* links = [[selectedTorrents valueForKeyPath:@"magnetLink"] componentsJoinedByString:@"\n"];
    [pasteBoard declareTypes:@[ NSPasteboardTypeString ] owner:nil];
    [pasteBoard setString:links forType:NSPasteboardTypeString];
}

- (void)paste:(id)sender
{
    [self.fController openPasteboard];
}

- (BOOL)validateMenuItem:(NSMenuItem*)menuItem
{
    SEL action = menuItem.action;

    if (action == @selector(paste:)) {
        if ([NSPasteboard.generalPasteboard.types containsObject:NSPasteboardTypeURL]) {
            return YES;
        }

        NSArray* items = [NSPasteboard.generalPasteboard readObjectsForClasses:@[ [NSString class] ] options:nil];
        if (items) {
            NSDataDetector* detector = [NSDataDetector dataDetectorWithTypes:NSTextCheckingTypeLink error:nil];
            for (__strong NSString* pbItem in items) {
                pbItem = [pbItem stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if (([pbItem rangeOfString:@"magnet:" options:(NSAnchoredSearch | NSCaseInsensitiveSearch)].location != NSNotFound) ||
                    [detector firstMatchInString:pbItem options:0 range:NSMakeRange(0, pbItem.length)]) {
                    return YES;
                }
            }
        }

        return NO;
    }

    return YES;
}

// A row's status field shows the hover tooltip while that row is hovered and the
// torrent's own status otherwise, matching what outlineView:viewForTableColumn:
// renders when it builds the cell.
- (void)updateStatusTextForTorrent:(nullable Torrent*)torrent
{
    NSInteger const row = [self rowForItem:torrent]; // if torrent is nil, row will be -1.
    if (row < 0) {
        return;
    }

    auto cell = (TorrentCell*)[self viewAtColumn:0 row:row makeIfNecessary:NO];
    NSString* const hoverText = torrent == self.hoveringData.hoveredTorrent ? self.hoveringData.statusText : nil;
    cell.fTorrentStatusField.stringValue = hoverText ?: torrent.statusString;
}

- (void)hoverEventBeganForView:(id)view
{
    BOOL minimal = [self.fDefaults boolForKey:@"SmallView"];
    NSInteger row = [self rowForView:view];

    if (minimal) {
        if (row >= 0 && [view isKindOfClass:[TorrentCellActionButton class]]) {
            SmallTorrentCell* smallCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
            smallCell.fIconView.hidden = YES;
        }
        return;
    }

    Torrent* torrent = [self itemAtRow:row];

    NSString* statusString;
    if ([view isKindOfClass:[TorrentCellRevealButton class]]) {
        statusString = NSLocalizedString(@"Show the data file in Finder", "Torrent cell -> button info");
    } else if ([view isKindOfClass:[TorrentCellControlButton class]]) {
        if (torrent.active)
            statusString = NSLocalizedString(@"Pause torrent", "Torrent Table -> tooltip");
        else {
            if (NSApp.currentEvent.modifierFlags & NSEventModifierFlagOption) {
                statusString = NSLocalizedString(@"Bypass the queue and start now", "Torrent cell -> button info");
            } else if (torrent.waitingToStart) {
                statusString = NSLocalizedString(@"Stop waiting to start", "Torrent cell -> button info");
            } else {
                statusString = NSLocalizedString(@"Start torrent", "Torrent cell -> button info");
            }
        }
    } else if ([view isKindOfClass:[TorrentCellActionButton class]]) {
        statusString = NSLocalizedString(@"Change torrent settings", "Torrent Table -> tooltip");
    }

    auto previousHoveredTorrent = self.hoveringData.hoveredTorrent;

    if (statusString) {
        self.hoveringData.hoveredTorrent = torrent;
        self.hoveringData.statusText = statusString;
    }

    [self updateStatusTextForTorrent:previousHoveredTorrent];
    [self updateStatusTextForTorrent:torrent];
}

- (void)hoverEventEndedForView:(id)view
{
    BOOL minimal = [self.fDefaults boolForKey:@"SmallView"];
    NSInteger row = [self rowForView:view];

    if (minimal) {
        if (row >= 0 && [view isKindOfClass:[TorrentCellActionButton class]]) {
            SmallTorrentCell* smallCell = [self viewAtColumn:0 row:row makeIfNecessary:NO];
            smallCell.fIconView.hidden = NO;
        }
        return;
    }

    auto previousHoveredTorrent = self.hoveringData.hoveredTorrent;

    self.hoveringData.hoveredTorrent = nil;
    self.hoveringData.statusText = nil;

    [self updateStatusTextForTorrent:previousHoveredTorrent];
}

- (void)groupCellDidClicked:(GroupCell*)cell
{
    NSInteger const row = [self rowForView:cell];
    if (NSApp.currentEvent.clickCount != 2) {
        if (row >= 0) {
            [self.window makeFirstResponder:self];
            NSEventModifierFlags const flags = NSApp.currentEvent.modifierFlags;
            if (flags & NSEventModifierFlagCommand) {
                if ([self isRowSelected:row]) {
                    [self deselectRow:row];
                } else {
                    [self selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:YES];
                }
            } else if (flags & NSEventModifierFlagShift) {
                NSInteger const anchor = self.selectedRow;
                NSRange const range = anchor < 0 ? NSMakeRange(row, 1) : NSMakeRange(MIN(anchor, row), labs(anchor - row) + 1);
                [self selectRowIndexes:[NSIndexSet indexSetWithIndexesInRange:range] byExtendingSelection:YES];
            } else {
                [self selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:NO];
            }
        }
        [self toggleGroupRowRatio];
        return;
    }

    if (row < 0) {
        return;
    }
    id item = [self itemAtRow:row];
    if ([self isItemExpanded:item]) {
        [self collapseItem:item];
    } else {
        [self expandItem:item];
    }
}

- (void)toggleGroupRowRatio
{
    BOOL displayGroupRowRatio = [self.fDefaults boolForKey:@"DisplayGroupRowRatio"];
    [self.fDefaults setBool:!displayGroupRowRatio forKey:@"DisplayGroupRowRatio"];
    [self reloadVisibleRows];
}

- (void)toggleControlForTorrent:(id)sender
{
    Torrent* torrent = [self torrentForSender:sender];
    if (!torrent) {
        return;
    }
    if (torrent.active) {
        [self.fController stopTorrents:@[ torrent ]];
    } else {
        if (NSEvent.modifierFlags & NSEventModifierFlagOption) {
            [self.fController resumeTorrentsNoWait:@[ torrent ]];
        } else if (torrent.waitingToStart) {
            [self.fController stopTorrents:@[ torrent ]];
        } else {
            [self.fController resumeTorrents:@[ torrent ]];
        }
    }
}

- (void)revealTorrentFile:(id)sender
{
    Torrent* torrent = [self torrentForSender:sender];
    NSString* location = torrent.dataLocation;
    if (location) {
        NSURL* file = [NSURL fileURLWithPath:location];
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ file ]];
    }
}

- (void)displayTorrentActionPopover:(id)sender
{
    if (self.fActionPopoverShown) {
        return;
    }
    Torrent* torrent = [self torrentForSender:sender];
    if (!torrent) {
        return;
    }
    NSRect rect = [sender bounds];

    NSPopover* popover = [[NSPopover alloc] init];
    popover.behavior = NSPopoverBehaviorTransient;
    InfoOptionsViewController* infoViewController = [[InfoOptionsViewController alloc] init];
    popover.contentViewController = infoViewController;
    popover.delegate = self;

    [popover showRelativeToRect:rect ofView:sender preferredEdge:NSMaxYEdge];
    [infoViewController setInfoForTorrents:@[ torrent ]];
    [infoViewController updateInfo];

    CGFloat width = NSWidth(rect);

    if (NSMinX(self.window.frame) < width || NSMaxX(self.window.screen.visibleFrame) - NSMinX(self.window.frame) < 72) {
        // Ugly hack to hide NSPopover arrow.
        self.fPositioningView = [[NSView alloc] initWithFrame:rect];
        self.fPositioningView.identifier = @"positioningView";
        [self addSubview:self.fPositioningView];
        [popover showRelativeToRect:self.fPositioningView.bounds ofView:self.fPositioningView preferredEdge:NSMaxYEdge];
        self.fPositioningView.bounds = NSOffsetRect(self.fPositioningView.bounds, 0, NSHeight(self.fPositioningView.bounds));
    } else {
        [popover showRelativeToRect:rect ofView:sender preferredEdge:NSMaxYEdge];
    }
}

// don't show multiple popovers when clicking the gear button repeatedly
- (void)popoverWillShow:(NSNotification*)notification
{
    self.fActionPopoverShown = YES;
}

- (void)popoverDidClose:(NSNotification*)notification
{
    [self.fPositioningView removeFromSuperview];
    self.fPositioningView = nil;
    self.fActionPopoverShown = NO;
}

- (void)togglePiecesBar
{
    CGFloat const targetPercent = [self.fDefaults boolForKey:@"PiecesBar"] ? 1.0 : 0.0;
    self.animator.piecesBarPercent = targetPercent;
}

- (void)selectAndScrollToRow:(NSInteger)row
{
    NSParameterAssert(row >= 0);
    NSParameterAssert(row < self.numberOfRows);

    [self selectRowIndexes:[NSIndexSet indexSetWithIndex:row] byExtendingSelection:NO];

    NSRect const rowRect = [self rectOfRow:row];
    NSRect const viewRect = self.superview.frame;

    NSPoint scrollOrigin = rowRect.origin;
    scrollOrigin.y += (rowRect.size.height - viewRect.size.height) / 2;
    if (scrollOrigin.y < 0) {
        scrollOrigin.y = 0;
    }

    [[self.superview animator] setBoundsOrigin:scrollOrigin];
}

#pragma mark - Private
- (nullable Torrent*)torrentForSender:(id)sender
{
    if (![sender isKindOfClass:[NSView class]]) {
        return nil;
    }
    NSInteger const row = [self rowForView:(NSView*)sender];
    if (row < 0) {
        return nil;
    }
    id item = [self itemAtRow:row];
    return [item isKindOfClass:[Torrent class]] ? item : nil;
}

- (void)selectItems:(NSArray*)items
{
    NSMutableIndexSet* selectedIndexes = [NSMutableIndexSet new];
    for (id item in items) {
        // selectRowIndexes: ignores the whole set if it holds -1
        NSInteger const row = [self rowForItem:item];
        if (row != -1) {
            [selectedIndexes addIndex:row];
        }
    }
    [self selectRowIndexes:selectedIndexes byExtendingSelection:NO];
}
@end
