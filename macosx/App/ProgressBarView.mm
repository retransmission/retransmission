// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import QuartzCore;

#include <array>

#import "ProgressBarView.h"
#import "ProgressColors.h"
#import "TorrentTableView.h"
#import "Torrent.h"

static CGFloat const kPiecesTotalPercent = 0.6;
static NSInteger const kMaxPieces = 18 * 18;

@interface ProgressBarView ()

/// Data Model
@property(nonatomic, weak) Torrent* torrent;
@property(nonatomic, weak) TorrentTableView* torrentTableView; // TODO: change to `CGFloat piecesBarPercent` providing protocol.

@property(nonatomic, strong) NSBitmapImageRep* fPiecesBitmap;

@property(nonatomic, readonly) NSUserDefaults* fDefaults;

/// Colors
@property(nonatomic, readonly) NSColor* fBarBorderColor;
@property(nonatomic, readonly) NSColor* fBluePieceColor;
@property(nonatomic, readonly) NSColor* fBarMinimalBorderColor;

/// Layers
/// Ordered by z-index (from back to front).
@property(nonatomic, strong) CALayer* unwantedLayer; // Gray or red (unwanted)
@property(nonatomic, strong) CALayer* unavailableLayer; // Red (Deficit in wanted)
@property(nonatomic, strong) CALayer* wantedLayer; // White (wanted)
@property(nonatomic, strong) CALayer* haveLayer; // The main progress, variaty of colors.
@property(nonatomic, strong) CALayer* ratioLayer; // Seeding ratio (light green).

@property(nonatomic, strong) CALayer* regularBar;
@property(nonatomic, strong) CALayer* piecesBar;

@end

@implementation ProgressBarView

- (instancetype)initWithFrame:(NSRect)frameRect
{
    if ((self = [super initWithFrame:frameRect])) {
        _fDefaults = NSUserDefaults.standardUserDefaults;

        _fPiecesBitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nil pixelsWide:kMaxPieces pixelsHigh:1
                                                              bitsPerSample:8
                                                            samplesPerPixel:4
                                                                   hasAlpha:YES
                                                                   isPlanar:NO
                                                             colorSpaceName:NSCalibratedRGBColorSpace
                                                                bytesPerRow:0
                                                               bitsPerPixel:0];

        _fBluePieceColor = [NSColor colorWithCalibratedRed:0.0 green:0.4 blue:0.8 alpha:1.0];
        _fBarBorderColor = [NSColor colorWithCalibratedWhite:0.0 alpha:0.2];
        _fBarMinimalBorderColor = [NSColor colorWithCalibratedWhite:0.0 alpha:0.015];

        [self setupLayers];
    }
    return self;
}

- (BOOL)wantsUpdateLayer
{
    return YES;
}

- (void)setupLayers
{
    self.wantsLayer = YES;
    self.layer.masksToBounds = YES;
    self.layer.borderWidth = 1.0;

    self.regularBar = [CALayer layer];
    [self.layer addSublayer:self.regularBar];

    self.unwantedLayer = [CALayer layer];
    self.unavailableLayer = [CALayer layer];
    self.wantedLayer = [CALayer layer];
    self.haveLayer = [CALayer layer];
    self.ratioLayer = [CALayer layer];

    [self.regularBar addSublayer:self.unwantedLayer];
    [self.regularBar addSublayer:self.unavailableLayer];
    [self.regularBar addSublayer:self.wantedLayer];
    [self.regularBar addSublayer:self.haveLayer];
    [self.regularBar addSublayer:self.ratioLayer];

    self.piecesBar = [CALayer layer];
    self.piecesBar.contentsGravity = kCAGravityResize;
    self.piecesBar.masksToBounds = YES;
    [self.layer addSublayer:self.piecesBar];
}

#pragma mark - Updates

- (void)updateWithTorrent:(Torrent*)torrent tableView:(TorrentTableView*)tableView
{
    self.torrent = torrent;
    self.torrentTableView = tableView;

    self.needsLayout = YES;
    self.needsDisplay = YES;
}

#pragma mark - System methods
- (void)layout
{
    [super layout];

    if (!self.torrent)
        return;

    __auto_type isSmall = [self.fDefaults boolForKey:@"SmallView"];
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [self updateWithTorrent:self.torrent tableView:self.torrentTableView isSmall:isSmall];
    [CATransaction commit];
}

- (void)updateLayer
{
    [super updateLayer];

    if (!self.torrent)
        return;

    [CATransaction begin];
    [CATransaction setDisableActions:YES];

    __auto_type isSmall = [self.fDefaults boolForKey:@"SmallView"];
    self.layer.borderColor = (isSmall ? self.fBarMinimalBorderColor : self.fBarBorderColor).CGColor;

    [self updateRegularBarColorsForTorrent:self.torrent];

    if (!self.piecesBar.isHidden) {
        [self updatePiecesContentForTorrent:self.torrent];
    }

    [CATransaction commit];
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];

    if (self.torrent) {
        self.torrent.previousFinishedPieces = nil;
    }

    self.needsDisplay = YES;
}

#pragma mark - Our methods
- (void)updateWithTorrent:(Torrent*)torrent tableView:(TorrentTableView*)tableView isSmall:(BOOL)minimal
{
    CGRect bounds = self.bounds;

    // 1. Calculate geometry
    CGFloat piecesBarPercent = tableView.piecesBarPercent;
    CGRect piecesRect = CGRectZero;
    CGRect regularRect = bounds;

    if (piecesBarPercent > 0.0) {
        CGFloat piecesHeight = floor(bounds.size.height * kPiecesTotalPercent * piecesBarPercent);
        regularRect = CGRectMake(0, piecesHeight, bounds.size.width, bounds.size.height - piecesHeight);
        piecesRect = CGRectMake(0, 0, bounds.size.width, piecesHeight);
    }

    // 2. Update Regular Bar
    [self updateRegularBarInRect:regularRect forTorrent:torrent];

    // 3. Update Pieces Bar
    if (!CGRectIsEmpty(piecesRect)) {
        self.piecesBar.hidden = NO;
        self.piecesBar.frame = piecesRect;
        // The magnet fill in updatePiecesContentForTorrent: carries its own SmallView alpha.
        self.piecesBar.opacity = minimal && !torrent.magnet ? 0.25 : 1.0;
    } else {
        self.piecesBar.hidden = YES;
        torrent.previousFinishedPieces = nil;
    }
}

- (void)updateRegularBarInRect:(CGRect)rect forTorrent:(Torrent*)torrent
{
    self.regularBar.frame = rect;
    CGFloat width = rect.size.width;
    CGFloat currentX = 0;

    // Have section; while seeding, split into ratio reached (have layer) and ratio remaining (ratio layer).
    CGFloat haveWidth = round(torrent.progress.to_fraction() * width);
    CGFloat ratioWidth = torrent.seeding ? round(torrent.progressStopRatio.to_fraction() * haveWidth) : haveWidth;
    self.haveLayer.frame = CGRectMake(0, 0, ratioWidth, rect.size.height);
    self.ratioLayer.frame = CGRectMake(ratioWidth, 0, haveWidth - ratioWidth, rect.size.height);
    currentX = haveWidth;

    // Missing/Wanted/Unavailable logic
    if (!torrent.allDownloaded) {
        CGFloat wantedWidthTotal = round(width * torrent.progressLeft);
        CGFloat availableWidth = wantedWidthTotal;
        CGFloat unavailableWidth = 0;

        if (torrent.active && !torrent.checking && torrent.availableDesired.to_fraction() < 1.0 &&
            [self.fDefaults boolForKey:@"DisplayProgressBarAvailable"]) {
            availableWidth = round(wantedWidthTotal * torrent.availableDesired.to_fraction());
            unavailableWidth = wantedWidthTotal - availableWidth;
        }

        self.wantedLayer.frame = CGRectMake(currentX, 0, availableWidth, rect.size.height);
        currentX += availableWidth;

        self.unavailableLayer.frame = CGRectMake(currentX, 0, unavailableWidth, rect.size.height);
        currentX += unavailableWidth;
    } else {
        self.wantedLayer.frame = CGRectZero;
        self.unavailableLayer.frame = CGRectZero;
    }

    // Unwanted section
    CGFloat remainingWidth = width - currentX;
    if (remainingWidth > 0) {
        self.unwantedLayer.frame = CGRectMake(currentX, 0, remainingWidth, rect.size.height);
    } else {
        self.unwantedLayer.frame = CGRectZero;
    }
}

- (NSColor*)haveLayerColorForTorrent:(Torrent*)torrent
{
    // Calculate HaveLayer colors.
    if (torrent.active) {
        if (torrent.checking) {
            return [ProgressColors progressYellowColor];
        } else if (torrent.seeding) {
            return [ProgressColors progressGreenColor];
        } else {
            return [ProgressColors progressBlueColor];
        }
    } else {
        if (torrent.waitingToStart) {
            if (torrent.allDownloaded) {
                return [ProgressColors progressDarkGreenColor];
            } else {
                return [ProgressColors progressDarkBlueColor];
            }
        } else {
            return [ProgressColors progressGrayColor];
        }
    }
}

- (NSColor*)unwantedLayerColorForTorrent:(Torrent*)torrent
{
    if (torrent.magnet) {
        return [ProgressColors progressRedColor];
    } else {
        return [ProgressColors progressLightGrayColor];
    }
}

- (void)updateRegularBarColorsForTorrent:(Torrent*)torrent
{
    // A CGColor is fixed when assigned; setting it here on every update follows appearance changes.
    self.haveLayer.backgroundColor = [self haveLayerColorForTorrent:torrent].CGColor;
    self.ratioLayer.backgroundColor = [ProgressColors progressLightGreenColor].CGColor;
    self.wantedLayer.backgroundColor = [ProgressColors progressWhiteColor].CGColor;
    self.unavailableLayer.backgroundColor = [ProgressColors progressRedColor].CGColor;
    self.unwantedLayer.backgroundColor = [self unwantedLayerColorForTorrent:torrent].CGColor;
}

- (void)updatePiecesContentForTorrent:(Torrent*)torrent
{
    BOOL const darkMode = [[self.effectiveAppearance
        bestMatchFromAppearancesWithNames:@[ NSAppearanceNameAqua, NSAppearanceNameDarkAqua ]] isEqualToString:NSAppearanceNameDarkAqua];
    // Fill a solid color bar for magnet links
    if (torrent.magnet) {
        __auto_type alpha = [self.fDefaults boolForKey:@"SmallView"] ? 0.25 : 1.0;
        self.piecesBar.backgroundColor = darkMode ? NSColor.controlColor.CGColor :
                                                    [NSColor colorWithCalibratedWhite:1.0 alpha:alpha].CGColor;
        self.piecesBar.contents = nil;
        return;
    }

    int const pieceCount = static_cast<int>(MIN(torrent.pieceCount, kMaxPieces));
    if (pieceCount <= 0) {
        torrent.previousFinishedPieces = nil;
        return;
    }

    auto piecesPercent = std::array<float, kMaxPieces>{};
    [torrent getAmountFinished:piecesPercent.data() size:pieceCount];

    NSBitmapImageRep* bitmap = self.fPiecesBitmap;

    NSIndexSet* previousFinishedIndexes = torrent.previousFinishedPieces;
    NSMutableIndexSet* finishedIndexes = [NSMutableIndexSet indexSet];

    NSColor* const pieceBgColor = darkMode ? NSColor.controlColor : NSColor.whiteColor;

    for (int i = 0; i < pieceCount; i++) {
        NSColor* pieceColor;
        if (piecesPercent[i] == 1.0F) {
            if (previousFinishedIndexes && ![previousFinishedIndexes containsIndex:i]) {
                pieceColor = NSColor.orangeColor;
            } else {
                pieceColor = self.fBluePieceColor;
            }
            [finishedIndexes addIndex:i];
        } else {
            pieceColor = [pieceBgColor blendedColorWithFraction:piecesPercent[i] ofColor:self.fBluePieceColor];
        }

        //it's faster to just set color instead of checking previous color
        // faster and non-broken alternative to `[bitmap setColor:pieceColor atX:i y:0]`
        unsigned char* data = bitmap.bitmapData + (i << 2);
        data[0] = pieceColor.redComponent * 255;
        data[1] = pieceColor.greenComponent * 255;
        data[2] = pieceColor.blueComponent * 255;
        data[3] = pieceColor.alphaComponent * 255;
    }

    torrent.previousFinishedPieces = finishedIndexes.count > 0 ? finishedIndexes : nil; //don't bother saving if none are complete

    // The bitmap is kMaxPieces wide; crop it to the pieceCount columns written above.
    CGImageRef const pieces = CGImageCreateWithImageInRect(bitmap.CGImage, CGRectMake(0, 0, pieceCount, 1));
    // Clear the magnet-link fill: unfinished pieces are translucent in Dark Mode and would show it.
    self.piecesBar.backgroundColor = nil;
    self.piecesBar.contents = (__bridge_transfer id)pieces;
}

@end
