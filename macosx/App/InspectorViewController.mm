// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "InspectorViewController.h"
#import "InfoViewController.h"
#import "InfoGeneralViewController.h"
#import "InfoActivityViewController.h"
#import "InfoTrackersViewController.h"
#import "InfoPeersViewController.h"
#import "InfoFileViewController.h"
#import "InfoOptionsViewController.h"
#import "NSImageAdditions.h"
#import "NSStringAdditions.h"
#import "Torrent.h"

typedef NSString* TabIdentifier NS_TYPED_EXTENSIBLE_ENUM;

static TabIdentifier const TabIdentifierInfo = @"Info";
static TabIdentifier const TabIdentifierActivity = @"Activity";
static TabIdentifier const TabIdentifierTracker = @"Tracker";
static TabIdentifier const TabIdentifierPeers = @"Peers";
static TabIdentifier const TabIdentifierFiles = @"Files";
static TabIdentifier const TabIdentifierOptions = @"Options";

static NSInteger const kInvalidTag = -99;

typedef NS_ENUM(NSUInteger, TabTag) {
    TabTagGeneral = 0,
    TabTagActivity = 1,
    TabTagTrackers = 2,
    TabTagPeers = 3,
    TabTagFile = 4,
    TabTagOptions = 5
};

@interface InspectorViewController ()

@property(nonatomic, copy) NSArray<Torrent*>* fTorrents;

@property(nonatomic) NSView* fTabContent;

@property(nonatomic) NSViewController<InfoViewController>* fViewController;
@property(nonatomic) NSInteger fCurrentTabTag;
@property(nonatomic) NSSegmentedControl* fTabs;

@property(nonatomic) InfoGeneralViewController* fGeneralViewController;
@property(nonatomic) InfoActivityViewController* fActivityViewController;
@property(nonatomic) InfoTrackersViewController* fTrackersViewController;
@property(nonatomic) InfoPeersViewController* fPeersViewController;
@property(nonatomic) InfoFileViewController* fFileViewController;
@property(nonatomic) InfoOptionsViewController* fOptionsViewController;

@property(nonatomic) NSImageView* fImageView;
@property(nonatomic) NSTextField* fNameField;
@property(nonatomic) NSTextField* fBasicInfoField;
@property(nonatomic) NSTextField* fNoneSelectedField;
@property(nonatomic) NSStackView* fEmptyState;

@end

@implementation InspectorViewController

- (void)loadView
{
    self.view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 350, 480)];
    [self setupUI];
    [self setupConstraints];
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    [self configureInitialState];
}

- (void)setupUI
{
    NSView* contentView = self.view;

    self.fImageView = [[NSImageView alloc] init];
    self.fImageView.translatesAutoresizingMaskIntoConstraints = NO;
    [contentView addSubview:self.fImageView];

    self.fNameField = [NSTextField labelWithString:@""];
    self.fNameField.translatesAutoresizingMaskIntoConstraints = NO;
    self.fNameField.selectable = YES;
    self.fNameField.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [self.fNameField setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow - 1
                                              forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.fNameField.font = [NSFont systemFontOfSize:0 weight:NSFontWeightBold];
    [contentView addSubview:self.fNameField];
    self.fNoneSelectedField = [NSTextField labelWithString:@""];
    self.fNoneSelectedField.translatesAutoresizingMaskIntoConstraints = NO;
    self.fNoneSelectedField.textColor = NSColor.secondaryLabelColor;
    self.fNoneSelectedField.font = [NSFont systemFontOfSize:0 weight:NSFontWeightSemibold];
    NSImageView* symbol = [NSImageView imageViewWithImage:[NSImage re_symbolNamed:@"sidebar.right" pointSize:32
                                                                           weight:NSFontWeightRegular]];
    symbol.contentTintColor = NSColor.tertiaryLabelColor;
    self.fEmptyState = [NSStackView stackViewWithViews:@[ symbol, self.fNoneSelectedField ]];
    self.fEmptyState.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.fEmptyState.translatesAutoresizingMaskIntoConstraints = NO;
    [contentView addSubview:self.fEmptyState];

    self.fBasicInfoField = [NSTextField labelWithString:@""];
    self.fBasicInfoField.translatesAutoresizingMaskIntoConstraints = NO;
    self.fBasicInfoField.selectable = YES;
    self.fBasicInfoField.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.fBasicInfoField setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow - 1
                                                   forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.fBasicInfoField.textColor = NSColor.secondaryLabelColor;
    self.fBasicInfoField.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    [contentView addSubview:self.fBasicInfoField];

    self.fTabs = [[NSSegmentedControl alloc] init];
    self.fTabs.translatesAutoresizingMaskIntoConstraints = NO;
    self.fTabs.segmentStyle = NSSegmentStyleRounded;
    self.fTabs.segmentCount = 6;
    self.fTabs.target = self;
    self.fTabs.action = @selector(setTab:);

    self.fTabs.segmentDistribution = NSSegmentDistributionFill;
    [contentView addSubview:self.fTabs];
}

- (void)setupConstraints
{
    NSView* contentView = self.view;

    [NSLayoutConstraint activateConstraints:@[
        [self.fImageView.leadingAnchor constraintEqualToAnchor:contentView.leadingAnchor constant:10],
        [self.fImageView.topAnchor constraintEqualToAnchor:contentView.topAnchor constant:10],
        [self.fImageView.widthAnchor constraintEqualToConstant:32],
        [self.fImageView.heightAnchor constraintEqualToConstant:32],

        [self.fNameField.leadingAnchor constraintEqualToAnchor:self.fImageView.trailingAnchor constant:8],
        [self.fNameField.topAnchor constraintEqualToAnchor:self.fImageView.topAnchor],
        [contentView.trailingAnchor constraintEqualToAnchor:self.fNameField.trailingAnchor constant:10],

        [self.fBasicInfoField.leadingAnchor constraintEqualToAnchor:self.fNameField.leadingAnchor],
        [self.fBasicInfoField.topAnchor constraintEqualToAnchor:self.fNameField.bottomAnchor],
        [contentView.trailingAnchor constraintEqualToAnchor:self.fBasicInfoField.trailingAnchor constant:10],

        [self.fEmptyState.centerXAnchor constraintEqualToAnchor:contentView.centerXAnchor],
        [self.fEmptyState.centerYAnchor constraintEqualToAnchor:contentView.centerYAnchor],
        [self.fEmptyState.widthAnchor constraintLessThanOrEqualToAnchor:contentView.widthAnchor constant:-20],

        [self.fTabs.leadingAnchor constraintEqualToAnchor:contentView.leadingAnchor constant:10],
        [contentView.trailingAnchor constraintEqualToAnchor:self.fTabs.trailingAnchor constant:10],
        [self.fTabs.topAnchor constraintEqualToAnchor:contentView.topAnchor constant:52],
        [self.fTabs.heightAnchor constraintEqualToConstant:24]
    ]];
}

- (void)configureInitialState
{
    self.fNoneSelectedField.stringValue = NSLocalizedString(@"No Torrents Selected", "Inspector -> selected torrents");

    void (^setImageAndToolTipForSegment)(NSImage*, NSString*, NSInteger) = ^(NSImage* image, NSString* toolTip, NSInteger segment) {
        image.accessibilityDescription = toolTip;
        [self.fTabs setImage:image forSegment:segment];
        [self.fTabs setToolTip:toolTip forSegment:segment];
    };

    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"info.circle" accessibilityDescription:nil],
        NSLocalizedString(@"Information", "Inspector -> tab"),
        TabTagGeneral);
    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"square.grid.3x3.fill.square" accessibilityDescription:nil],
        NSLocalizedString(@"Activity", "Inspector -> tab"),
        TabTagActivity);
    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"antenna.radiowaves.left.and.right" accessibilityDescription:nil],
        NSLocalizedString(@"Trackers", "Inspector -> tab"),
        TabTagTrackers);
    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"person.2" accessibilityDescription:nil],
        NSLocalizedString(@"Peers", "Inspector -> tab"),
        TabTagPeers);
    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"doc.on.doc" accessibilityDescription:nil],
        NSLocalizedString(@"Files", "Inspector -> tab"),
        TabTagFile);
    setImageAndToolTipForSegment(
        [NSImage imageWithSystemSymbolName:@"gearshape" accessibilityDescription:nil],
        NSLocalizedString(@"Options", "Inspector -> tab"),
        TabTagOptions);

    self.fCurrentTabTag = kInvalidTag;
    NSString* identifier = [NSUserDefaults.standardUserDefaults stringForKey:@"InspectorSelected"];
    NSInteger tag;
    if ([identifier isEqualToString:TabIdentifierInfo]) {
        tag = TabTagGeneral;
    } else if ([identifier isEqualToString:TabIdentifierActivity]) {
        tag = TabTagActivity;
    } else if ([identifier isEqualToString:TabIdentifierTracker]) {
        tag = TabTagTrackers;
    } else if ([identifier isEqualToString:TabIdentifierPeers]) {
        tag = TabTagPeers;
    } else if ([identifier isEqualToString:TabIdentifierFiles]) {
        tag = TabTagFile;
    } else if ([identifier isEqualToString:TabIdentifierOptions]) {
        tag = TabTagOptions;
    } else {
        [NSUserDefaults.standardUserDefaults setObject:TabIdentifierInfo forKey:@"InspectorSelected"];
        tag = TabTagGeneral;
    }

    self.fTabs.selectedSegment = tag;
    [self setTab:nil];
    self.fTorrents = self.fTorrents ?: @[];
    [self resetInfo];

    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    [nc addObserver:self selector:@selector(resetInfoForTorrent:) name:@"ResetInspector" object:nil];
    [nc addObserver:self selector:@selector(updateInfoStats) name:@"UpdateStats" object:nil];
    [nc addObserver:self selector:@selector(updateOptions) name:@"UpdateOptions" object:nil];
}

- (void)setInfoForTorrents:(NSArray<Torrent*>*)torrents
{
    if ([self.fTorrents isEqualToArray:torrents]) {
        return;
    }

    self.fTorrents = torrents;

    [self resetInfo];
}

- (void)removeTorrentsFromInfo:(NSArray<Torrent*>*)torrents
{
    if (self.fTorrents.count == 0 || torrents.count == 0) {
        return;
    }

    NSMutableArray<Torrent*>* remaining = [self.fTorrents mutableCopy];
    [remaining removeObjectsInArray:torrents];
    [self setInfoForTorrents:remaining];
}

- (void)setTab:(id)sender
{
    NSInteger const oldTabTag = self.fCurrentTabTag;
    self.fCurrentTabTag = self.fTabs.selectedSegment;
    if (self.fCurrentTabTag == oldTabTag) {
        return;
    }

    if (oldTabTag != kInvalidTag) {
        if ([self.fViewController respondsToSelector:@selector(clearView)]) {
            [self.fViewController clearView];
        }

        [self.fViewController.view removeFromSuperview];
        [self.fTabContent removeFromSuperview];
        [self.fViewController removeFromParentViewController];
    }

    //set new tab item
    TabIdentifier identifier;
    switch (self.fCurrentTabTag) {
    case TabTagGeneral:
        if (!self.fGeneralViewController) {
            self.fGeneralViewController = [[InfoGeneralViewController alloc] init];
            [self.fGeneralViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fGeneralViewController;
        identifier = TabIdentifierInfo;
        break;
    case TabTagActivity:
        if (!self.fActivityViewController) {
            self.fActivityViewController = [[InfoActivityViewController alloc] init];
            [self.fActivityViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fActivityViewController;
        identifier = TabIdentifierActivity;
        break;
    case TabTagTrackers:
        if (!self.fTrackersViewController) {
            self.fTrackersViewController = [[InfoTrackersViewController alloc] init];
            [self.fTrackersViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fTrackersViewController;
        identifier = TabIdentifierTracker;
        break;
    case TabTagPeers:
        if (!self.fPeersViewController) {
            self.fPeersViewController = [[InfoPeersViewController alloc] init];
            [self.fPeersViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fPeersViewController;
        identifier = TabIdentifierPeers;
        break;
    case TabTagFile:
        if (!self.fFileViewController) {
            self.fFileViewController = [[InfoFileViewController alloc] init];
            [self.fFileViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fFileViewController;
        identifier = TabIdentifierFiles;
        break;
    case TabTagOptions:
        if (!self.fOptionsViewController) {
            self.fOptionsViewController = [[InfoOptionsViewController alloc] init];
            [self.fOptionsViewController setInfoForTorrents:self.fTorrents];
        }

        self.fViewController = self.fOptionsViewController;
        identifier = TabIdentifierOptions;
        break;
    default:
        NSAssert1(NO, @"Unknown info tab selected: %ld", self.fCurrentTabTag);
        return;
    }

    [NSUserDefaults.standardUserDefaults setObject:identifier forKey:@"InspectorSelected"];

    [self addChildViewController:self.fViewController];
    NSView* view = self.fViewController.view;
    view.translatesAutoresizingMaskIntoConstraints = NO;
    [self.fViewController updateInfo];

    if (self.fCurrentTabTag == TabTagGeneral || self.fCurrentTabTag == TabTagActivity || self.fCurrentTabTag == TabTagOptions) {
        NSScrollView* scroll = [[NSScrollView alloc] init];
        scroll.translatesAutoresizingMaskIntoConstraints = NO;
        scroll.hasVerticalScroller = YES;
        scroll.autohidesScrollers = YES;
        scroll.drawsBackground = NO;
        // Keep short forms at the top even when the clip view is taller than the form.
        NSView* document = [[NSView alloc] init];
        document.translatesAutoresizingMaskIntoConstraints = NO;
        scroll.documentView = document;
        [document addSubview:view];

        NSClipView* clip = scroll.contentView;
        NSLayoutConstraint* height = [document.heightAnchor constraintEqualToAnchor:clip.heightAnchor];
        height.priority = NSLayoutPriorityDefaultLow;
        [NSLayoutConstraint activateConstraints:@[
            [document.leadingAnchor constraintEqualToAnchor:clip.leadingAnchor],
            [document.topAnchor constraintEqualToAnchor:clip.topAnchor],
            [document.widthAnchor constraintEqualToAnchor:clip.widthAnchor],
            [document.heightAnchor constraintGreaterThanOrEqualToAnchor:clip.heightAnchor],
            height,
            [view.leadingAnchor constraintEqualToAnchor:document.leadingAnchor],
            [view.trailingAnchor constraintEqualToAnchor:document.trailingAnchor],
            [view.topAnchor constraintEqualToAnchor:document.topAnchor],
            [document.heightAnchor constraintGreaterThanOrEqualToAnchor:view.heightAnchor],
        ]];
        self.fTabContent = scroll;
    } else {
        self.fTabContent = view;
    }

    NSView* content = self.fTabContent;
    content.hidden = self.fTorrents.count == 0;
    [self.view addSubview:content];
    [NSLayoutConstraint activateConstraints:@[
        [content.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [content.topAnchor constraintEqualToAnchor:self.fTabs.bottomAnchor constant:6],
        [content.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
    ]];

    if ((self.fCurrentTabTag == TabTagFile || oldTabTag == TabTagFile) &&
        ([QLPreviewPanel sharedPreviewPanelExists] && [QLPreviewPanel sharedPreviewPanel].visible)) {
        [[QLPreviewPanel sharedPreviewPanel] reloadData];
    }
}

- (void)setNextTab
{
    NSInteger tab = self.fTabs.selectedSegment + 1;
    if (tab >= self.fTabs.segmentCount) {
        tab = 0;
    }

    self.fTabs.selectedSegment = tab;
    [self setTab:nil];
}

- (void)setPreviousTab
{
    NSInteger tab = self.fTabs.selectedSegment - 1;
    if (tab < 0) {
        tab = self.fTabs.segmentCount - 1;
    }

    self.fTabs.selectedSegment = tab;
    [self setTab:nil];
}

- (void)swipeWithEvent:(NSEvent*)event
{
    if (event.deltaX < 0.0) {
        [self setNextTab];
    } else if (event.deltaX > 0.0) {
        [self setPreviousTab];
    }
}

- (void)updateInfoStats
{
    [self.fViewController updateInfo];
}

- (void)updateOptions
{
    [self.fOptionsViewController updateOptions];
}

- (NSArray<NSURL*>*)quickLookURLs
{
    return self.fFileViewController.quickLookURLs;
}

- (BOOL)canQuickLook
{
    NSResponder* responder = self.isViewLoaded ? self.view.window.firstResponder : nil;
    if (self.fCurrentTabTag != TabTagFile || ![responder isKindOfClass:NSView.class] ||
        ![(NSView*)responder isDescendantOf:self.fFileViewController.view]) {
        return NO;
    }

    return self.fFileViewController.canQuickLook;
}

- (NSRect)quickLookSourceFrameForPreviewItem:(id<QLPreviewItem>)item
{
    return [self.fFileViewController quickLookSourceFrameForPreviewItem:item];
}

#pragma mark - Private

- (void)resetInfo
{
    NSUInteger const numberSelected = self.fTorrents.count;
    BOOL const empty = numberSelected == 0;
    self.fEmptyState.hidden = !empty;
    self.fImageView.hidden = empty;
    self.fTabContent.hidden = empty;
    self.fTabs.hidden = empty;
    if (numberSelected != 1) {
        if (numberSelected > 0) {
            self.fImageView.image = [NSImage re_symbolNamed:@"doc.on.doc.fill" pointSize:20.0 weight:NSFontWeightBold];

            self.fNameField.stringValue = [NSString
                localizedStringWithFormat:NSLocalizedString(@"%lu Torrents Selected", "Inspector -> selected torrents"), numberSelected];
            self.fNameField.hidden = NO;

            uint64_t size = 0;
            NSUInteger fileCount = 0, magnetCount = 0;
            for (Torrent* torrent in self.fTorrents) {
                size += torrent.size;
                fileCount += torrent.fileCount;
                if (torrent.magnet) {
                    ++magnetCount;
                }
            }

            NSMutableArray* fileStrings = [NSMutableArray arrayWithCapacity:2];
            if (fileCount > 0) {
                NSString* fileString;
                if (fileCount == 1) {
                    fileString = NSLocalizedString(@"1 file", "Inspector -> selected torrents");
                } else {
                    fileString = [NSString
                        localizedStringWithFormat:NSLocalizedString(@"%lu files", "Inspector -> selected torrents"), fileCount];
                }
                [fileStrings addObject:fileString];
            }
            if (magnetCount > 0) {
                NSString* magnetString;
                if (magnetCount == 1) {
                    magnetString = NSLocalizedString(@"1 magnetized torrent", "Inspector -> selected torrents");
                } else {
                    magnetString = [NSString
                        localizedStringWithFormat:NSLocalizedString(@"%lu magnetized torrents", "Inspector -> selected torrents"), magnetCount];
                }
                [fileStrings addObject:magnetString];
            }

            NSString* fileString = [fileStrings componentsJoinedByString:@" + "];

            if (magnetCount < numberSelected) {
                self.fBasicInfoField.stringValue = [NSString
                    stringWithFormat:@"%@, %@",
                                     fileString,
                                     [NSString stringWithFormat:NSLocalizedString(@"%@ total", "Inspector -> selected torrents"),
                                                                [NSString stringForFileSize:size]]];

                NSByteCountFormatter* formatter = [[NSByteCountFormatter alloc] init];
                formatter.allowedUnits = NSByteCountFormatterUseBytes;
                self.fBasicInfoField.toolTip = [formatter stringFromByteCount:size];
            } else {
                self.fBasicInfoField.stringValue = fileString;
                self.fBasicInfoField.toolTip = nil;
            }
            self.fBasicInfoField.hidden = NO;

        } else {
            self.fNameField.hidden = YES;
            self.fBasicInfoField.hidden = YES;
        }

        self.fNameField.toolTip = nil;
    } else {
        Torrent* torrent = self.fTorrents[0];

        self.fImageView.image = torrent.icon;

        NSString* name = torrent.name;
        self.fNameField.stringValue = name;
        self.fNameField.toolTip = name;
        self.fNameField.hidden = NO;

        if (!torrent.magnet) {
            NSString* basicString = [NSString stringForFileSize:torrent.size];
            if (torrent.folder) {
                NSString* fileString;
                NSUInteger const fileCount = torrent.fileCount;
                if (fileCount == 1) {
                    fileString = NSLocalizedString(@"1 file", "Inspector -> selected torrents");
                } else {
                    fileString = [NSString
                        localizedStringWithFormat:NSLocalizedString(@"%lu files", "Inspector -> selected torrents"), fileCount];
                }
                basicString = [NSString stringWithFormat:@"%@, %@", fileString, basicString];
            }
            self.fBasicInfoField.stringValue = basicString;

            NSByteCountFormatter* formatter = [[NSByteCountFormatter alloc] init];
            formatter.allowedUnits = NSByteCountFormatterUseBytes;
            self.fBasicInfoField.toolTip = [formatter stringFromByteCount:torrent.size];
        } else {
            self.fBasicInfoField.stringValue = NSLocalizedString(@"Magnetized torrent", "Inspector -> selected torrents");
            self.fBasicInfoField.toolTip = nil;
        }
        self.fBasicInfoField.hidden = NO;
    }

    [self.fGeneralViewController setInfoForTorrents:self.fTorrents];
    [self.fActivityViewController setInfoForTorrents:self.fTorrents];
    [self.fTrackersViewController setInfoForTorrents:self.fTorrents];
    [self.fPeersViewController setInfoForTorrents:self.fTorrents];
    [self.fFileViewController setInfoForTorrents:self.fTorrents];
    [self.fOptionsViewController setInfoForTorrents:self.fTorrents];

    [self.fViewController updateInfo];
}

- (void)resetInfoForTorrent:(NSNotification*)notification
{
    Torrent* torrent = notification.userInfo[@"Torrent"];
    if (self.fTorrents && (!torrent || [self.fTorrents containsObject:torrent])) {
        [self resetInfo];
    }
}

@end
