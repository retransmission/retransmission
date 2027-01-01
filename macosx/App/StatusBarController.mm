// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/transmission.h>

#import "StatusBarController.h"
#import "NSStringAdditions.h"
#import "NSImageAdditions.h"
#import "Utils.h"

typedef NSString* StatusRatioType NS_TYPED_EXTENSIBLE_ENUM;

static StatusRatioType const StatusRatioTypeTotal = @"RatioTotal";
static StatusRatioType const StatusRatioTypeSession = @"RatioSession";

typedef NSString* StatusTransferType NS_TYPED_EXTENSIBLE_ENUM;

static StatusTransferType const StatusTransferTypeTotal = @"TransferTotal";
static StatusTransferType const StatusTransferTypeSession = @"TransferSession";

typedef NS_ENUM(NSUInteger, StatusTag) {
    StatusTagTotalRatio = 0,
    StatusTagSessionRatio = 1,
    StatusTagTotalTransfer = 2,
    StatusTagSessionTransfer = 3
};

static NSString* StatusLabelForTag(NSInteger tag)
{
    switch (tag) {
    case StatusTagTotalRatio:
        return StatusRatioTypeTotal;
    case StatusTagSessionRatio:
        return StatusRatioTypeSession;
    case StatusTagTotalTransfer:
        return StatusTransferTypeTotal;
    case StatusTagSessionTransfer:
        return StatusTransferTypeSession;
    default:
        return nil;
    }
}

@interface StatusBarController ()

@property(nonatomic) NSPopUpButton* fStatusButton;
@property(nonatomic) NSTextField* fTotalDLField;
@property(nonatomic) NSTextField* fTotalULField;
@property(nonatomic) NSImageView* fTotalDLImageView;
@property(nonatomic) NSImageView* fTotalULImageView;
@property(nonatomic) CGFloat fPreviousDownloadRate;
@property(nonatomic) CGFloat fPreviousUploadRate;

@property(nonatomic, readonly) tr_session* fLib;

@end

@implementation StatusBarController

- (instancetype)initWithLib:(tr_session*)lib
{
    if ((self = [super initWithNibName:nil bundle:nil])) {
        _fLib = lib;

        _fPreviousDownloadRate = -1.0;
        _fPreviousUploadRate = -1.0;
    }

    return self;
}

- (void)loadView
{
    NSView* statusBarView = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 500, 24)];
    statusBarView.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    self.view = statusBarView;

    [self createSubviews];

    [self.fStatusButton setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView* stackView = [[NSStackView alloc] init];
    [stackView addView:self.fStatusButton inGravity:NSStackViewGravityLeading];
    [stackView addView:self.fTotalDLImageView inGravity:NSStackViewGravityTrailing];
    [stackView addView:self.fTotalDLField inGravity:NSStackViewGravityTrailing];
    [stackView addView:self.fTotalULImageView inGravity:NSStackViewGravityTrailing];
    [stackView addView:self.fTotalULField inGravity:NSStackViewGravityTrailing];

    stackView.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    stackView.alignment = NSLayoutAttributeCenterY;
    stackView.spacing = 5.0;
    [stackView setHuggingPriority:NSLayoutPriorityDefaultLow - 1 forOrientation:NSLayoutConstraintOrientationHorizontal];

    [stackView setCustomSpacing:20.0 afterView:self.fTotalDLField];

    stackView.translatesAutoresizingMaskIntoConstraints = NO;
    [statusBarView addSubview:stackView];

    NSBox* separator = [[NSBox alloc] init];
    separator.boxType = NSBoxSeparator;
    separator.translatesAutoresizingMaskIntoConstraints = NO;
    [statusBarView addSubview:separator];

    [NSLayoutConstraint activateConstraints:@[
        [stackView.leadingAnchor constraintEqualToAnchor:statusBarView.leadingAnchor constant:5],
        [stackView.trailingAnchor constraintEqualToAnchor:statusBarView.trailingAnchor constant:-20],
        [stackView.topAnchor constraintEqualToAnchor:statusBarView.topAnchor],
        [stackView.bottomAnchor constraintEqualToAnchor:statusBarView.bottomAnchor],

        [separator.topAnchor constraintEqualToAnchor:statusBarView.topAnchor],
        [separator.leadingAnchor constraintEqualToAnchor:statusBarView.leadingAnchor],
        [separator.trailingAnchor constraintEqualToAnchor:statusBarView.trailingAnchor],
        [separator.heightAnchor constraintEqualToConstant:1.0]
    ]];
}

- (void)createSubviews
{
    NSPopUpButton* button = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:YES];
    button.showsBorderOnlyWhileMouseInside = YES;
    button.controlSize = NSControlSizeSmall;
    button.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
    [button.cell setArrowPosition:NSPopUpNoArrow];
    button.lineBreakMode = NSLineBreakByTruncatingTail;

    NSMenu* menu = [[NSMenu alloc] init];

    NSMenuItem* hiddenItem = [[NSMenuItem alloc] initWithTitle:@"status menu" action:nil keyEquivalent:@""];
    hiddenItem.image = [NSImage ratioIcon];
    hiddenItem.hidden = YES;
    hiddenItem.tag = -1;
    [menu addItem:hiddenItem];

    void (^addStatusItem)(NSString*, StatusTag) = ^void(NSString* const title, StatusTag const tag) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:@selector(setStatusLabel:) keyEquivalent:@""];
        item.target = self;
        item.tag = tag;
        [menu addItem:item];
    };

    addStatusItem(NSLocalizedString(@"Total Ratio", "Status Bar -> status menu"), StatusTagTotalRatio);
    addStatusItem(NSLocalizedString(@"Session Ratio", "Status Bar -> status menu"), StatusTagSessionRatio);
    addStatusItem(NSLocalizedString(@"Total Transfer", "Status Bar -> status menu"), StatusTagTotalTransfer);
    addStatusItem(NSLocalizedString(@"Session Transfer", "Status Bar -> status menu"), StatusTagSessionTransfer);

    button.menu = menu;
    self.fStatusButton = button;

    NSTextField* (^createTextField)(void) = ^NSTextField* {
        auto result = [NSTextField labelWithString:@"999.9 KB/s"];
        result.controlSize = NSControlSizeSmall;
        result.font = [NSFont systemFontOfSize:[NSFont smallSystemFontSize]];
        return result;
    };

    self.fTotalDLImageView = [NSImageView imageViewWithImage:[NSImage downloadArrow]];
    self.fTotalDLField = createTextField();
    self.fTotalULImageView = [NSImageView imageViewWithImage:[NSImage uploadArrow]];
    self.fTotalULField = createTextField();
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    [self setupUIConfiguration];
}

- (void)setupUIConfiguration
{
    self.fStatusButton.cell.backgroundStyle = NSBackgroundStyleRaised;
    self.fTotalDLField.cell.backgroundStyle = NSBackgroundStyleRaised;
    self.fTotalULField.cell.backgroundStyle = NSBackgroundStyleRaised;
    self.fTotalDLImageView.cell.backgroundStyle = NSBackgroundStyleRaised;
    self.fTotalULImageView.cell.backgroundStyle = NSBackgroundStyleRaised;

    [self updateSpeedFieldsToolTips];
    [self updateStatusButton];
}

- (void)updateWithDownload:(CGFloat)dlRate upload:(CGFloat)ulRate
{
    if (!isSpeedEqual(self.fPreviousDownloadRate, dlRate)) {
        self.fTotalDLField.stringValue = [NSString stringForSpeed:dlRate];
        self.fPreviousDownloadRate = dlRate;
    }

    if (!isSpeedEqual(self.fPreviousUploadRate, ulRate)) {
        self.fTotalULField.stringValue = [NSString stringForSpeed:ulRate];
        self.fPreviousUploadRate = ulRate;
    }

    [self updateSpeedFieldsToolTips];
    [self updateStatusButton];
}

- (void)updateStatusButton
{
    NSString* statusLabel = [NSUserDefaults.standardUserDefaults stringForKey:@"StatusLabel"];
    NSString* statusString;

    if ([statusLabel isEqualToString:StatusRatioTypeTotal] || [statusLabel isEqualToString:StatusRatioTypeSession]) {
        BOOL const total = [statusLabel isEqualToString:StatusRatioTypeTotal];
        auto const stats = total ? tr_sessionGetCumulativeStats(self.fLib) : tr_sessionGetStats(self.fLib);
        statusString = [NSLocalizedString(@"Ratio", "status bar -> status label")
            stringByAppendingFormat:@": %@", [NSString stringForRatio:stats.ratio]];
    } else {
        BOOL const total = [statusLabel isEqualToString:StatusTransferTypeTotal];
        auto const stats = total ? tr_sessionGetCumulativeStats(self.fLib) : tr_sessionGetStats(self.fLib);
        statusString = [NSString stringWithFormat:NSLocalizedString(@"Down: %@, Up: %@", "status bar -> status label"),
                                                  [NSString stringForFileSize:stats.downloadedBytes],
                                                  [NSString stringForFileSize:stats.uploadedBytes]];
    }

    if (![self.fStatusButton.title isEqualToString:statusString]) {
        self.fStatusButton.title = statusString;
    }
}

- (void)setStatusLabel:(id)sender
{
    NSString* statusLabel = StatusLabelForTag([sender tag]);
    NSAssert1(statusLabel != nil, @"Unknown status label tag received: %ld", [sender tag]);
    if (statusLabel != nil) {
        [NSUserDefaults.standardUserDefaults setObject:statusLabel forKey:@"StatusLabel"];
        [self updateStatusButton];
    }
}

- (void)updateSpeedFieldsToolTips
{
    NSString *uploadText, *downloadText;
    if (tr_sessionUsesAltSpeed(self.fLib)) {
        NSString* format = [NSString stringWithFormat:@"%@ (%@)",
                                                      NSLocalizedString(@"%ld KB/s", "Status Bar -> speed tooltip"),
                                                      NSLocalizedString(@"Alternative Speed Limits", "Status Bar -> speed tooltip")];
        uploadText = [NSString
            localizedStringWithFormat:format, static_cast<long>(tr_sessionGetAltSpeed_KBps(self.fLib, tr_direction::Up))];
        downloadText = [NSString
            localizedStringWithFormat:format, static_cast<long>(tr_sessionGetAltSpeed_KBps(self.fLib, tr_direction::Down))];
    } else {
        NSString* rateFormat = NSLocalizedString(@"%ld KB/s", "Status Bar -> speed tooltip");
        NSString* unlimited = NSLocalizedString(@"unlimited", "Status Bar -> speed tooltip");
        uploadText = tr_sessionIsSpeedLimited(self.fLib, tr_direction::Up) ?
            [NSString localizedStringWithFormat:rateFormat, static_cast<long>(tr_sessionGetSpeedLimit_KBps(self.fLib, tr_direction::Up))] :
            unlimited;
        downloadText = tr_sessionIsSpeedLimited(self.fLib, tr_direction::Down) ?
            [NSString localizedStringWithFormat:rateFormat, static_cast<long>(tr_sessionGetSpeedLimit_KBps(self.fLib, tr_direction::Down))] :
            unlimited;
    }

    NSString* uploadToolTip = [NSLocalizedString(@"Global upload limit", "Status Bar -> speed tooltip")
        stringByAppendingFormat:@": %@", uploadText];
    if (![self.fTotalULField.toolTip isEqualToString:uploadToolTip]) {
        self.fTotalULField.toolTip = uploadToolTip;
    }

    NSString* downloadToolTip = [NSLocalizedString(@"Global download limit", "Status Bar -> speed tooltip")
        stringByAppendingFormat:@": %@", downloadText];
    if (![self.fTotalDLField.toolTip isEqualToString:downloadToolTip]) {
        self.fTotalDLField.toolTip = downloadToolTip;
    }
}

- (BOOL)validateMenuItem:(NSMenuItem*)menuItem
{
    if (menuItem.action == @selector(setStatusLabel:)) {
        NSString* statusLabel = StatusLabelForTag(menuItem.tag) ?: StatusRatioTypeTotal;
        NSString* current = [NSUserDefaults.standardUserDefaults stringForKey:@"StatusLabel"];
        menuItem.state = [statusLabel isEqualToString:current] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    return YES;
}

@end
