// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/types.h>

#import "InfoPeersViewController.h"
#import "NSStringAdditions.h"
#import "InspectorTableScrollView.h"
#import "Torrent.h"
#import "NSImageAdditions.h"
#import "PeersViews.h"

@interface WebSeedTableView : NSTableView
@end

@implementation WebSeedTableView

- (void)layout
{
    [super layout];

    CGFloat const width = NSWidth(self.enclosingScrollView.contentView.bounds);
    if (width > 0 && self.numberOfColumns == 2) {
        NSTableColumn* address = [self tableColumnWithIdentifier:@"Address"];
        // Restored column widths can exceed the viewport even without a horizontal scroller.
        CGFloat const delta = width - NSMaxX([self rectOfColumn:self.numberOfColumns - 1]);
        CGFloat const target = MAX(address.minWidth, address.width + delta);
        if (address.width != target) {
            address.width = target;
        }
    }
}

@end

@interface PeerTablesSplitView : NSSplitView
@property(nonatomic) CGFloat dragOffset;
@end

@implementation PeerTablesSplitView

- (BOOL)mouseDownCanMoveWindow
{
    return NO;
}

- (void)mouseDown:(NSEvent*)event
{
    self.dragOffset = [self convertPoint:event.locationInWindow fromView:nil].y - NSMaxY(self.arrangedSubviews.firstObject.frame);
}

- (void)mouseDragged:(NSEvent*)event
{
    if (self.arrangedSubviews.count == 2) {
        CGFloat const y = [self convertPoint:event.locationInWindow fromView:nil].y;
        [self setPosition:y - self.dragOffset ofDividerAtIndex:0];
    }
}

- (CGFloat)dividerThickness
{
    return 12;
}

- (void)drawDividerInRect:(NSRect)rect
{
    [NSColor.tertiaryLabelColor setFill];
    NSRect const grip = NSMakeRect(NSMidX(rect) - 14, NSMidY(rect) - 1.5, 28, 3);
    [[NSBezierPath bezierPathWithRoundedRect:grip xRadius:1.5 yRadius:1.5] fill];
}

@end

@interface InfoPeersViewController ()<NSSplitViewDelegate, NSTableViewDataSource, NSTableViewDelegate, NSMenuItemValidation>

@property(nonatomic, copy) NSArray<Torrent*>* fTorrents;

@property(nonatomic) BOOL fSet;

@property(nonatomic) NSMutableArray<NSDictionary*>* fPeers;
@property(nonatomic) NSMutableArray<NSDictionary*>* fWebSeeds;

@property(nonatomic) NSTableView* fPeerTable;
@property(nonatomic) NSTableView* fWebSeedTable;

@property(nonatomic) NSTextField* fConnectedPeersField;

@property(nonatomic) NSSplitView* fTables;
@property(nonatomic) NSScrollView* fWebSeedScrollView;
@property(nonatomic) CGFloat fWebSeedFraction;
@property(nonatomic, readonly) NSArray<NSSortDescriptor*>* peerSortDescriptors;

@end

@implementation InfoPeersViewController

- (instancetype)init
{
    if ((self = [super initWithNibName:nil bundle:nil])) {
        self.title = NSLocalizedString(@"Peers", "Inspector view -> title");

        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(reloadPeers) name:@"TorrentPeersChange" object:nil];
    }
    return self;
}

- (void)addColumnToTable:(NSTableView*)table
              identifier:(NSString*)identifier
                   title:(NSString*)title
                   width:(CGFloat)width
                minWidth:(CGFloat)minWidth
                maxWidth:(CGFloat)maxWidth
          sortDescriptor:(NSSortDescriptor*)sortDescriptor
            resizingMask:(NSTableColumnResizingOptions)resizingMask
{
    NSTableColumn* column = [[NSTableColumn alloc] initWithIdentifier:identifier];
    column.editable = NO;
    column.headerCell.title = title;
    column.width = width;
    column.minWidth = minWidth;
    column.maxWidth = maxWidth;
    column.sortDescriptorPrototype = sortDescriptor;
    column.resizingMask = resizingMask;
    [table addTableColumn:column];
}

- (void)loadView
{
    NSView* containerView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 324, 282)];
    containerView.translatesAutoresizingMaskIntoConstraints = NO;
    containerView.clipsToBounds = YES;
    containerView.wantsLayer = YES;
    self.view = containerView;

    self.fWebSeedFraction = 1.0 / 3.0;
    self.fTables = [[PeerTablesSplitView alloc] initWithFrame:containerView.bounds];
    self.fTables.translatesAutoresizingMaskIntoConstraints = NO;
    self.fTables.vertical = NO;
    self.fTables.delegate = self;
    [containerView addSubview:self.fTables];

    NSScrollView* webSeedScrollView = [[InspectorTableScrollView alloc] init];
    self.fWebSeedScrollView = webSeedScrollView;
    webSeedScrollView.autohidesScrollers = YES;
    webSeedScrollView.horizontalScrollElasticity = NSScrollElasticityNone;
    webSeedScrollView.hasVerticalScroller = YES;
    webSeedScrollView.verticalScroller.controlSize = NSControlSizeSmall;

    NSTableView* webSeedTable = [[WebSeedTableView alloc] init];
    webSeedTable.style = NSTableViewStylePlain;
    webSeedTable.intercellSpacing = NSMakeSize(3, 2);
    webSeedTable.allowsExpansionToolTips = YES;
    webSeedTable.backgroundColor = NSColor.clearColor;
    webSeedTable.allowsMultipleSelection = YES;
    webSeedTable.allowsTypeSelect = NO;
    webSeedTable.columnAutoresizingStyle = NSTableViewFirstColumnOnlyAutoresizingStyle;
    webSeedTable.rowHeight = 20;
    webSeedTable.dataSource = self;
    webSeedTable.delegate = self;

    webSeedTable.headerView = [[NSTableHeaderView alloc] initWithFrame:NSMakeRect(0, 0, 0, 23)];

    [self addColumnToTable:webSeedTable identifier:@"Address"
                     title:NSLocalizedString(@"Web Seeds", "inspector -> web seed table -> header")
                     width:215
                  minWidth:10
                  maxWidth:10000
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"Address" ascending:YES
                                                          selector:@selector(localizedCaseInsensitiveCompare:)]
              resizingMask:NSTableColumnAutoresizingMask | NSTableColumnUserResizingMask];

    [self addColumnToTable:webSeedTable identifier:@"DL From"
                     title:NSLocalizedString(@"Down", "inspector -> web seed table -> header")
                     width:43
                  minWidth:18
                  maxWidth:60
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"DL From Rate" ascending:YES selector:@selector(compare:)]
              resizingMask:NSTableColumnUserResizingMask];

    webSeedTable.autosaveTableColumns = YES;
    webSeedTable.autosaveName = @"InspectorSidebarWebSeeds";

    NSTableColumn* downColumn = [webSeedTable tableColumnWithIdentifier:@"DL From"];
    CGFloat const sortIndicatorWidth = 16;
    CGFloat const headerWidth = ceil(downColumn.headerCell.cellSize.width) + sortIndicatorWidth;
    downColumn.maxWidth = MAX(downColumn.maxWidth, headerWidth);
    downColumn.minWidth = headerWidth;

    webSeedScrollView.documentView = webSeedTable;
    _fWebSeedTable = webSeedTable;

    NSScrollView* peerScrollView = [[InspectorTableScrollView alloc] init];
    peerScrollView.autohidesScrollers = YES;
    peerScrollView.hasHorizontalScroller = YES;
    peerScrollView.hasVerticalScroller = YES;
    peerScrollView.horizontalScroller.controlSize = NSControlSizeSmall;
    peerScrollView.verticalScroller.controlSize = NSControlSizeSmall;
    [self.fTables addArrangedSubview:peerScrollView];

    NSTableView* peerTable = [[NSTableView alloc] init];
    peerTable.style = NSTableViewStylePlain;
    peerTable.intercellSpacing = NSMakeSize(3, 2);
    peerTable.allowsExpansionToolTips = YES;
    peerTable.backgroundColor = NSColor.clearColor;
    peerTable.allowsMultipleSelection = NO;
    peerTable.allowsTypeSelect = NO;
    peerTable.columnAutoresizingStyle = NSTableViewUniformColumnAutoresizingStyle;
    peerTable.rowHeight = 20;
    peerTable.dataSource = self;
    peerTable.delegate = self;

    peerTable.headerView = [[NSTableHeaderView alloc] initWithFrame:NSMakeRect(0, 0, 0, 23)];

    [self addColumnToTable:peerTable identifier:@"IP" title:NSLocalizedString(@"Address", "inspector -> peer table -> header")
                     width:98
                  minWidth:10
                  maxWidth:250
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"IP" ascending:YES selector:@selector(compareNumeric:)]
              resizingMask:NSTableColumnUserResizingMask];

    [self addColumnToTable:peerTable identifier:@"Client"
                     title:NSLocalizedString(@"Client", "inspector -> peer table -> header")
                     width:48
                  minWidth:36
                  maxWidth:10000
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"Client" ascending:YES
                                                          selector:@selector(localizedStandardCompare:)]
              resizingMask:NSTableColumnAutoresizingMask | NSTableColumnUserResizingMask];

    [self addColumnToTable:peerTable identifier:@"Encryption" title:@"" width:14 minWidth:14 maxWidth:50
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"Encryption" ascending:NO selector:@selector(compare:)]
              resizingMask:NSTableColumnUserResizingMask];

    [self addColumnToTable:peerTable identifier:@"Progress" title:@"%" width:32 minWidth:10 maxWidth:1000
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"Progress" ascending:YES selector:@selector(compare:)]
              resizingMask:NSTableColumnUserResizingMask];

    [self addColumnToTable:peerTable identifier:@"DL From" title:NSLocalizedString(@"Down", "inspector -> peer table -> header")
                     width:40
                  minWidth:18
                  maxWidth:120
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"DL From Rate" ascending:NO selector:@selector(compare:)]
              resizingMask:NSTableColumnUserResizingMask];

    [self addColumnToTable:peerTable identifier:@"UL To" title:NSLocalizedString(@"Up", "inspector -> peer table -> header")
                     width:40
                  minWidth:18
                  maxWidth:120
            sortDescriptor:[NSSortDescriptor sortDescriptorWithKey:@"UL To Rate" ascending:NO selector:@selector(compare:)]
              resizingMask:NSTableColumnUserResizingMask];

    peerTable.autosaveTableColumns = YES;
    peerTable.autosaveName = @"InspectorSidebarPeers";

    peerScrollView.documentView = peerTable;
    _fPeerTable = peerTable;

    NSTextField* connectedPeersField = [[NSTextField alloc] init];
    connectedPeersField.translatesAutoresizingMaskIntoConstraints = NO;
    connectedPeersField.bezeled = NO;
    connectedPeersField.editable = NO;
    connectedPeersField.selectable = NO;
    connectedPeersField.drawsBackground = NO;
    connectedPeersField.alignment = NSTextAlignmentCenter;
    connectedPeersField.textColor = NSColor.secondaryLabelColor;
    connectedPeersField.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    connectedPeersField.cell.lineBreakMode = NSLineBreakByTruncatingTail;
    connectedPeersField.cell.usesSingleLineMode = NO;
    [containerView addSubview:connectedPeersField];
    _fConnectedPeersField = connectedPeersField;

    CGFloat const lineHeight = connectedPeersField.intrinsicContentSize.height;
    [NSLayoutConstraint activateConstraints:@[
        [connectedPeersField.heightAnchor constraintGreaterThanOrEqualToConstant:2 * lineHeight],
        [self.fTables.topAnchor constraintEqualToAnchor:containerView.topAnchor constant:12],
        [self.fTables.leadingAnchor constraintEqualToAnchor:containerView.leadingAnchor constant:12],
        [self.fTables.trailingAnchor constraintEqualToAnchor:containerView.trailingAnchor constant:-12],
        [connectedPeersField.topAnchor constraintEqualToAnchor:self.fTables.bottomAnchor constant:4],
        [connectedPeersField.leadingAnchor constraintEqualToAnchor:containerView.leadingAnchor constant:12],
        [connectedPeersField.trailingAnchor constraintEqualToAnchor:containerView.trailingAnchor constant:-12],
        [connectedPeersField.bottomAnchor constraintEqualToAnchor:containerView.bottomAnchor constant:-12]
    ]];

    webSeedTable.autoresizingMask = NSViewWidthSizable;
    peerTable.autoresizingMask = NSViewWidthSizable;
    for (NSTableColumn* column in peerTable.tableColumns) {
        column.resizingMask |= NSTableColumnAutoresizingMask;
    }

    [self setupUI];
}

- (void)setupUI
{
    [self.fPeerTable tableColumnWithIdentifier:@"Encryption"].headerToolTip = NSLocalizedString(
        @"Encrypted connection",
        "inspector -> peer table -> header tool tip");
    [self.fPeerTable tableColumnWithIdentifier:@"Progress"].headerToolTip = NSLocalizedString(@"Available", "inspector -> peer table -> header tool tip");
    [self.fPeerTable tableColumnWithIdentifier:@"DL From"].headerToolTip = NSLocalizedString(@"Downloading from peer", "inspector -> peer table -> header tool tip");
    [self.fPeerTable tableColumnWithIdentifier:@"UL To"].headerToolTip = NSLocalizedString(@"Uploading to peer", "inspector -> peer table -> header tool tip");
    [self.fWebSeedTable tableColumnWithIdentifier:@"DL From"].headerToolTip = NSLocalizedString(
        @"Downloading from web seed",
        "inspector -> web seed table -> header tool tip");
    self.fConnectedPeersField.placeholderString = NSLocalizedString(@"no peer info available", "Inspector -> Peers tab -> peers");

    self.fPeerTable.target = self;
    self.fPeerTable.action = @selector(tableViewDidClick:);
}

- (void)tableViewDidClick:(NSTableView*)sender
{
    auto row = sender.clickedRow;
    auto column = sender.clickedColumn;

    if ((row != -1) && (column == [sender columnWithIdentifier:@"Progress"])) {
        [NSUserDefaults.standardUserDefaults setBool:![NSUserDefaults.standardUserDefaults boolForKey:@"DisplayPeerProgressBarNumber"]
                                              forKey:@"DisplayPeerProgressBarNumber"];

        NSRange rows = [sender rowsInRect:sender.visibleRect];
        NSIndexSet* rowIndexes = [NSIndexSet indexSetWithIndexesInRange:rows];
        NSIndexSet* columnIndexes = [NSIndexSet indexSetWithIndex:column];
        [sender reloadDataForRowIndexes:rowIndexes columnIndexes:columnIndexes];
    }
}

- (void)setInfoForTorrents:(NSArray<Torrent*>*)torrents
{
    //don't check if it's the same in case the metadata changed
    self.fTorrents = torrents;

    self.fSet = NO;
}

- (void)updateInfo
{
    [self reloadPeers];

    // arrivals reload the tables through TorrentPeersChange
    for (Torrent* torrent in self.fTorrents) {
        if (torrent.active) {
            [torrent refreshPeers];
        }
    }
}

- (void)reloadPeers
{
    if (!self.fSet) {
        [self setupInfo];
    }

    if (self.fTorrents.count == 0) {
        return;
    }

    if (!self.fPeers) {
        self.fPeers = [[NSMutableArray alloc] init];
    } else {
        [self.fPeers removeAllObjects];
    }

    if (!self.fWebSeeds) {
        self.fWebSeeds = [[NSMutableArray alloc] init];
    } else {
        [self.fWebSeeds removeAllObjects];
    }

    NSUInteger connected = 0;
    NSUInteger tracker = 0;
    NSUInteger incoming = 0;
    NSUInteger cache = 0;
    NSUInteger lpd = 0;
    NSUInteger pex = 0;
    NSUInteger dht = 0;
    NSUInteger ltep = 0;
    NSUInteger toUs = 0;
    NSUInteger fromUs = 0;
    NSUInteger knownTracker = 0;
    NSUInteger knownIncoming = 0;
    NSUInteger knownCache = 0;
    NSUInteger knownLpd = 0;
    NSUInteger knownPex = 0;
    NSUInteger knownDht = 0;
    NSUInteger knownLtep = 0;
    BOOL anyActive = false;
    for (Torrent* torrent in self.fTorrents) {
        if (torrent.webSeedCount > 0) {
            [self.fWebSeeds addObjectsFromArray:torrent.webSeeds];
        }

        if (torrent.active) {
            anyActive = YES;
            [self.fPeers addObjectsFromArray:torrent.peers];

            NSUInteger const connectedThis = torrent.totalPeersConnected;
            if (connectedThis > 0) {
                connected += torrent.totalPeersConnected;
                tracker += torrent.totalPeersTracker;
                incoming += torrent.totalPeersIncoming;
                cache += torrent.totalPeersCache;
                lpd += torrent.totalPeersLocal;
                pex += torrent.totalPeersPex;
                dht += torrent.totalPeersDHT;
                ltep += torrent.totalPeersLTEP;

                toUs += torrent.peersSendingToUs;
                fromUs += torrent.peersGettingFromUs;
            }
        }
        knownTracker += torrent.totalKnownPeersTracker;
        knownIncoming += torrent.totalKnownPeersIncoming;
        knownCache += torrent.totalKnownPeersCache;
        knownLpd += torrent.totalKnownPeersLocal;
        knownPex += torrent.totalKnownPeersPex;
        knownDht += torrent.totalKnownPeersDHT;
        knownLtep += torrent.totalKnownPeersLTEP;
    }

    [self.fPeers sortUsingDescriptors:self.peerSortDescriptors];
    [self.fPeerTable reloadData];

    [self.fWebSeeds sortUsingDescriptors:self.fWebSeedTable.sortDescriptors];
    [self.fWebSeedTable reloadData];

    if (anyActive) {
        NSString* connectedText;
        if (connected == 1) {
            connectedText = NSLocalizedString(@"1 Connected", "Inspector -> Peers tab -> peers");
        } else {
            connectedText = [NSString
                localizedStringWithFormat:NSLocalizedString(@"%lu Connected", "Inspector -> Peers tab -> peers"), connected];
        }

        if (connected > 0) {
            NSMutableArray* upDownComponents = [NSMutableArray arrayWithCapacity:2];
            if (toUs > 0) {
                [upDownComponents
                    addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"DL from %lu", "Inspector -> Peers tab -> peers"), toUs]];
            }
            if (fromUs > 0) {
                [upDownComponents
                    addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"UL to %lu", "Inspector -> Peers tab -> peers"), fromUs]];
            }
            if (upDownComponents.count > 0) {
                connectedText = [connectedText stringByAppendingFormat:@": %@", [upDownComponents componentsJoinedByString:@", "]];
            }

            connectedText = [connectedText
                stringByAppendingFormat:@"\n%@", [self connectedTextFrom:tracker:incoming:cache:lpd:pex:dht:ltep]];
        }

        self.fConnectedPeersField.stringValue = connectedText;
    } else {
        NSString* notActiveString;
        if (self.fTorrents.count == 1) {
            notActiveString = NSLocalizedString(@"Torrent Not Active", "Inspector -> Peers tab -> peers");
        } else {
            notActiveString = NSLocalizedString(@"Torrents Not Active", "Inspector -> Peers tab -> peers");
        }

        self.fConnectedPeersField.stringValue = notActiveString;
    }
    auto totalKnown = knownTracker + knownIncoming + knownCache + knownLpd + knownPex + knownDht + knownLtep;
    NSString* knownText = [self connectedTextFrom:knownTracker:knownIncoming:knownCache:knownLpd:knownPex:knownDht:knownLtep];
    if (totalKnown <= 1) {
        self.fConnectedPeersField.toolTip = [NSLocalizedString(@"Known:", "Inspector -> Peers tab -> peers")
            stringByAppendingFormat:@" %@", totalKnown > 0 ? knownText : @"0"];
    } else {
        self.fConnectedPeersField.toolTip = [[NSString
            localizedStringWithFormat:NSLocalizedString(@"%lu Known:", "Inspector -> Peers tab -> peers"), totalKnown]
            stringByAppendingFormat:@" %@", knownText];
    }
}

- (NSString*)connectedTextFrom:(NSUInteger)
                       tracker:(NSUInteger)incoming
                              :(NSUInteger)cache
                              :(NSUInteger)lpd
                              :(NSUInteger)pex
                              :(NSUInteger)dht
                              :(NSUInteger)ltep
{
    NSMutableArray* fromComponents = [NSMutableArray arrayWithCapacity:7];
    if (tracker > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu tracker", "Inspector -> Peers tab -> peers"), tracker]];
    }
    if (incoming > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu incoming", "Inspector -> Peers tab -> peers"), incoming]];
    }
    if (cache > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu cache", "Inspector -> Peers tab -> peers"), cache]];
    }
    if (lpd > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu local discovery", "Inspector -> Peers tab -> peers"), lpd]];
    }
    if (pex > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu PEX", "Inspector -> Peers tab -> peers"), pex]];
    }
    if (dht > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu DHT", "Inspector -> Peers tab -> peers"), dht]];
    }
    if (ltep > 0) {
        [fromComponents
            addObject:[NSString localizedStringWithFormat:NSLocalizedString(@"%lu LTEP", "Inspector -> Peers tab -> peers"), ltep]];
    }

    return [fromComponents componentsJoinedByString:@", "];
}

- (void)clearView
{
    self.fPeers = nil;
    self.fWebSeeds = nil;
}

- (NSInteger)numberOfRowsInTableView:(NSTableView*)tableView
{
    if (tableView == self.fWebSeedTable) {
        return self.fWebSeeds ? self.fWebSeeds.count : 0;
    } else {
        return self.fPeers ? self.fPeers.count : 0;
    }
}

- (PeerTextView*)textViewForTableView:(NSTableView*)tableView column:(NSTableColumn*)column text:(NSString*)text
{
    PeerTextView* view = [tableView makeViewWithIdentifier:column.identifier owner:self];
    if (view == nil) {
        BOOL const webAddress = tableView == self.fWebSeedTable && [column.identifier isEqualToString:@"Address"];
        view = [[PeerTextView alloc] initWithHorizontalInset:webAddress ? 6 : 0];
        view.identifier = column.identifier;
        if ([column.identifier isEqualToString:@"Client"]) {
            view.textField.textColor = NSColor.secondaryLabelColor;
        } else {
            view.textField.font = [NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightMedium];
        }
    }
    [view updateText:text];
    view.textField.toolTip = text;
    return view;
}

- (NSView*)tableView:(NSTableView*)tableView viewForTableColumn:(NSTableColumn*)tableColumn row:(NSInteger)row
{
    if (tableView == self.fWebSeedTable) {
        NSString* columnIdentifier = tableColumn.identifier;
        NSDictionary* webSeed = self.fWebSeeds[row];

        if ([columnIdentifier isEqualToString:@"DL From"]) {
            NSNumber* rate = webSeed[@"DL From Rate"];
            NSString* text = rate ? [NSString stringForSpeedAbbrev:rate.doubleValue] : @"";
            return [self textViewForTableView:tableView column:tableColumn text:text];
        }

        if ([columnIdentifier isEqualToString:@"Address"]) {
            NSString* text = webSeed[@"Address"];
            return [self textViewForTableView:tableView column:tableColumn text:text];
        }

        return nil;
    } else {
        NSString* columnIdentifier = tableColumn.identifier;
        NSDictionary* peer = self.fPeers[row];

        if ([columnIdentifier isEqualToString:@"Progress"]) {
            __auto_type cell = (PeerProgressIndicatorView*)[tableView makeViewWithIdentifier:@"ProgressCell" owner:self];
            if (cell == nil) {
                cell = [[PeerProgressIndicatorView alloc] init];
                cell.identifier = @"ProgressCell";
            }
            __auto_type progress = [peer[@"Progress"] floatValue];
            __auto_type isSeed = [peer[@"Seed"] boolValue];
            [cell updateProgress:progress text:peer[@"Progress String"] isSeed:isSeed
                        showText:[NSUserDefaults.standardUserDefaults boolForKey:@"DisplayPeerProgressBarNumber"]];
            return cell;
        }

        if ([columnIdentifier isEqualToString:@"Encryption"]) {
            __auto_type cell = (PeerEncryptionView*)[tableView makeViewWithIdentifier:@"EncryptionCell" owner:self];
            if (cell == nil) {
                cell = [[PeerEncryptionView alloc] init];
                cell.identifier = @"EncryptionCell";
            }
            [cell updateEncrypted:[peer[@"Encryption"] boolValue]];
            return cell;
        }

        if ([columnIdentifier isEqualToString:@"Client"]) {
            NSString* text = peer[@"Client"];
            return [self textViewForTableView:tableView column:tableColumn text:text];
        }

        if ([columnIdentifier isEqualToString:@"UL To"]) {
            NSNumber* rate = peer[@"UL To Rate"];
            NSString* text = rate ? [NSString stringForSpeedAbbrev:rate.doubleValue] : @"";
            PeerTextView* cell = [self textViewForTableView:tableView column:tableColumn text:text];
            cell.textField.alignment = NSTextAlignmentRight;
            return cell;
        }

        if ([columnIdentifier isEqualToString:@"DL From"]) {
            NSNumber* rate = peer[@"DL From Rate"];
            NSString* text = rate ? [NSString stringForSpeedAbbrev:rate.doubleValue] : @"";
            PeerTextView* cell = [self textViewForTableView:tableView column:tableColumn text:text];
            cell.textField.alignment = NSTextAlignmentRight;
            return cell;
        }

        if ([columnIdentifier isEqualToString:@"IP"]) {
            NSString* text = peer[@"IP"];
            return [self textViewForTableView:tableView column:tableColumn text:text];
        }

        return nil;
    }
}

- (void)tableView:(NSTableView*)tableView didAddRowView:(NSTableRowView*)rowView forRow:(NSInteger)row
{
    rowView.toolTip = [self tooltipForTableView:tableView row:row];
}

- (void)tableView:(NSTableView*)tableView didClickTableColumn:(NSTableColumn*)tableColumn
{
    if (tableView == self.fWebSeedTable) {
        if (self.fWebSeeds) {
            [self.fWebSeeds sortUsingDescriptors:self.fWebSeedTable.sortDescriptors];
            [tableView reloadData];
        }
    } else {
        if (self.fPeers) {
            [self.fPeers sortUsingDescriptors:self.peerSortDescriptors];
            [tableView reloadData];
        }
    }
}

- (BOOL)tableView:(NSTableView*)tableView shouldSelectRow:(NSInteger)row
{
    return tableView != self.fPeerTable;
}

- (NSString*)tooltipForTableView:(NSTableView*)tableView row:(NSInteger)row
{
    if (tableView == self.fPeerTable) {
        BOOL const multiple = self.fTorrents.count > 1;

        NSDictionary* peer = self.fPeers[row];
        NSMutableArray* components = [NSMutableArray arrayWithCapacity:multiple ? 6 : 5];

        if (multiple) {
            [components addObject:peer[@"Name"]];
        }

        NSString* progressString = [NSString
            stringWithFormat:NSLocalizedString(@"Progress: %@", "Inspector -> Peers tab -> table row tooltip"), peer[@"Progress String"]];
        if (![peer[@"Complete"] boolValue] && [peer[@"Seed"] boolValue]) {
            progressString = [progressString
                stringByAppendingFormat:@" (%@)", NSLocalizedString(@"Partial seed", "Inspector -> Peers tab -> table row tooltip")];
        }
        [components addObject:progressString];

        NSString* protocolString = [peer[@"uTP"] boolValue] ? @"\u00b5TP" : @"TCP";
        if ([peer[@"Encryption"] boolValue]) {
            protocolString = [protocolString
                stringByAppendingFormat:@" (%@)", NSLocalizedString(@"encrypted", "Inspector -> Peers tab -> table row tooltip")];
        }
        [components addObject:[NSString stringWithFormat:NSLocalizedString(@"Protocol: %@", "Inspector -> Peers tab -> table row tooltip"),
                                                         protocolString]];

        NSString* portString;
        NSInteger port;
        if ((port = [peer[@"Port"] intValue]) > 0) {
            portString = [NSString stringWithFormat:@"%ld", port];
        } else {
            portString = NSLocalizedString(@"N/A", "Inspector -> Peers tab -> table row tooltip");
        }
        [components addObject:[NSString stringWithFormat:NSLocalizedString(@"Port: %@", "Inspector -> Peers tab -> table row tooltip"),
                                                         portString]];

        NSInteger const peerFrom = [peer[@"From"] integerValue];
        switch (peerFrom) {
        case TR_PEER_FROM_TRACKER:
            [components addObject:NSLocalizedString(@"Peer was found through a tracker", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_INCOMING:
            [components addObject:NSLocalizedString(@"Peer is an incoming connection", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_RESUME:
            [components addObject:NSLocalizedString(@"Peer was found in the cache", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_LPD:
            [components addObject:NSLocalizedString(@"Peer was found through Local Peer Discovery (LPD)", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_PEX:
            [components addObject:NSLocalizedString(@"Peer was found through Peer Exchange (PEX)", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_DHT:
            [components addObject:NSLocalizedString(@"Peer was found through DHT", "Inspector -> Peers tab -> table row tooltip")];
            break;
        case TR_PEER_FROM_LTEP:
            [components addObject:NSLocalizedString(
                                      @"Peer was found through a libtorrent extension protocol handshake",
                                      "Inspector -> Peers tab -> table row tooltip")];
            break;
        default:
            NSAssert1(NO, @"Peer from unknown source: %ld", peerFrom);
        }

        //determine status strings from flags
        NSMutableArray* statusArray = [NSMutableArray arrayWithCapacity:6];
        NSString* flags = peer[@"Flags"];

        if ([flags rangeOfString:@"D"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"Downloading from this peer", "Inspector -> peer -> status")];
        }
        if ([flags rangeOfString:@"d"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"We would download from this peer if they would let us", "Inspector -> peer -> status")];
        }
        if ([flags rangeOfString:@"U"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"Uploading to peer", "Inspector -> peer -> status")];
        }
        if ([flags rangeOfString:@"u"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"This peer would download from us if we would let them", "Inspector -> peer -> status")];
        }
        if ([flags rangeOfString:@"K"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"Peer has unchoked us, but we're not interested", "Inspector -> peer -> status")];
        }
        if ([flags rangeOfString:@"?"].location != NSNotFound) {
            [statusArray addObject:NSLocalizedString(@"We unchoked this peer, but they're not interested", "Inspector -> peer -> status")];
        }

        if (statusArray.count > 0) {
            NSString* statusStrings = [statusArray componentsJoinedByString:@"\n\n"];
            [components addObject:[@"\n" stringByAppendingString:statusStrings]];
        }

        return [components componentsJoinedByString:@"\n"];
    } else {
        if (self.fTorrents.count > 1) {
            return self.fWebSeeds[row][@"Name"];
        }
    }

    return nil;
}

#pragma mark - NSSplitViewDelegate

- (CGFloat)minimumTableHeight
{
    // Keep a header and one row visible when the window has room.
    CGFloat const available = MAX(0, NSHeight(self.fTables.bounds) - self.fTables.dividerThickness);
    return MIN(46, floor(available / 2));
}

- (CGFloat)splitView:(NSSplitView*)splitView constrainMinCoordinate:(CGFloat)minimum ofSubviewAt:(NSInteger)index
{
    return minimum + self.minimumTableHeight;
}

- (CGFloat)splitView:(NSSplitView*)splitView constrainMaxCoordinate:(CGFloat)maximum ofSubviewAt:(NSInteger)index
{
    return maximum - self.minimumTableHeight;
}

- (CGFloat)splitView:(NSSplitView*)splitView constrainSplitPosition:(CGFloat)position ofSubviewAt:(NSInteger)index
{
    CGFloat const available = NSHeight(splitView.bounds) - splitView.dividerThickness;
    if (available > 0) {
        self.fWebSeedFraction = position / available;
    }
    return position;
}

- (void)splitView:(NSSplitView*)splitView resizeSubviewsWithOldSize:(NSSize)oldSize
{
    NSRect bounds = splitView.bounds;
    if (splitView.arrangedSubviews.count == 2) {
        CGFloat const available = MAX(0, NSHeight(bounds) - splitView.dividerThickness);
        CGFloat const minimum = self.minimumTableHeight;
        CGFloat const height = MAX(minimum, MIN(round(available * self.fWebSeedFraction), available - minimum));
        self.fWebSeedScrollView.frame = NSMakeRect(0, 0, NSWidth(bounds), height);
        bounds.origin.y = height + splitView.dividerThickness;
        bounds.size.height = available - height;
    }
    splitView.arrangedSubviews.lastObject.frame = bounds;
}

#pragma mark - Private

- (void)setupInfo
{
    __block BOOL hasWebSeeds = NO;

    if (self.fTorrents.count == 0) {
        self.fPeers = nil;
        [self.fPeerTable reloadData];

        self.fConnectedPeersField.stringValue = @"";
    } else {
        [self.fTorrents enumerateObjectsWithOptions:NSEnumerationConcurrent
                                         usingBlock:^(Torrent* torrent, NSUInteger /*idx*/, BOOL* stop) {
                                             if (torrent.webSeedCount > 0) {
                                                 hasWebSeeds = YES;
                                                 *stop = YES;
                                             }
                                         }];
    }

    if (!hasWebSeeds) {
        self.fWebSeeds = nil;
        [self.fWebSeedTable reloadData];
    } else {
        [self.fWebSeedTable deselectAll:self];
    }
    if (hasWebSeeds != (self.fWebSeedScrollView.superview != nil)) {
        if (hasWebSeeds) {
            [self.fTables insertArrangedSubview:self.fWebSeedScrollView atIndex:0];
        } else {
            [self.fWebSeedScrollView removeFromSuperview];
        }
        [self.fTables resizeSubviewsWithOldSize:self.fTables.bounds.size];
    }

    self.fSet = YES;
}

- (NSArray<NSSortDescriptor*>*)peerSortDescriptors
{
    NSMutableArray* descriptors = [NSMutableArray arrayWithCapacity:2];

    NSArray* oldDescriptors = self.fPeerTable.sortDescriptors;
    BOOL useSecond = YES, asc = YES;
    if (oldDescriptors.count > 0) {
        NSSortDescriptor* descriptor = oldDescriptors[0];
        [descriptors addObject:descriptor];

        if ((useSecond = ![descriptor.key isEqualToString:@"IP"])) {
            asc = descriptor.ascending;
        }
    }

    //sort by IP after primary sort
    if (useSecond) {
        NSSortDescriptor* secondDescriptor = [NSSortDescriptor sortDescriptorWithKey:@"IP" ascending:asc
                                                                            selector:@selector(compareNumeric:)];
        [descriptors addObject:secondDescriptor];
    }

    return descriptors;
}

- (void)copy:(id)sender
{
    NSIndexSet* indexes = self.fWebSeedTable.selectedRowIndexes;
    NSMutableArray* addresses = [NSMutableArray arrayWithCapacity:indexes.count];
    [self.fWebSeeds enumerateObjectsAtIndexes:indexes options:0
                                   usingBlock:^(NSDictionary* webSeed, NSUInteger /*idx*/, BOOL* /*stop*/) {
                                       [addresses addObject:webSeed[@"Address"]];
                                   }];
    NSString* text = [addresses componentsJoinedByString:@"\n"];
    NSPasteboard* pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb writeObjects:@[ text ]];
}

- (BOOL)validateMenuItem:(NSMenuItem*)menuItem
{
    SEL const action = menuItem.action;
    if (action == @selector(copy:)) {
        auto tableView = self.fWebSeedTable;
        return self.view.window.firstResponder == tableView && tableView.numberOfSelectedRows > 0;
    }

    return YES;
}

@end
