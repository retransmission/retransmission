// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCellButton.h"
#import "TorrentCell.h"
#import "TorrentTableView.h"

@interface TorrentCellButton ()
@property(nonatomic) NSTrackingArea* fTrackingArea;
@property(nonatomic, readwrite) TorrentCellButtonHoverState hoverState;
@end

@implementation TorrentCellButton

- (instancetype)initWithFrame:(NSRect)frameRect
{
    if (self = [super initWithFrame:frameRect]) {
        _hoverState = TorrentCellButtonHoverStateOff;
        [self updateAppearance];
    }
    return self;
}

- (void)updateAppearance
{
    switch (self.hoverState) {
    case TorrentCellButtonHoverStateOff:
        self.contentTintColor = [NSColor secondaryLabelColor];
        break;
    case TorrentCellButtonHoverStateHover:
        self.contentTintColor = [NSColor labelColor];
        break;
    case TorrentCellButtonHoverStateOn:
        self.contentTintColor = [NSColor controlAccentColor];
        break;
    }
}

- (BOOL)shouldEndHoverOnMouseDown
{
    return NO;
}

- (void)mouseEntered:(NSEvent*)event
{
    [super mouseEntered:event];
    self.hoverState = TorrentCellButtonHoverStateHover;
    [self updateAppearance];
    [self.torrentCell.fTorrentTableView hoverEventBeganForView:self];
}

- (void)mouseExited:(NSEvent*)event
{
    [super mouseExited:event];
    self.hoverState = TorrentCellButtonHoverStateOff;
    [self updateAppearance];
    [self.torrentCell.fTorrentTableView hoverEventEndedForView:self];
}

- (void)mouseDown:(NSEvent*)event
{
    // When filterbar is shown, we need to remove focus otherwise action fails
    [self.window makeFirstResponder:self.torrentCell.fTorrentTableView];

    [super mouseDown:event];
    self.hoverState = TorrentCellButtonHoverStateOn;
    [self updateAppearance];

    if ([self shouldEndHoverOnMouseDown]) {
        [self.torrentCell.fTorrentTableView hoverEventEndedForView:self];
    }
}

- (void)updateTrackingAreas
{
    [super updateTrackingAreas];

    if (self.fTrackingArea != nil) {
        [self removeTrackingArea:self.fTrackingArea];
    }

    NSTrackingAreaOptions options = (NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways);

    NSPoint mouseLocation = [self.window mouseLocationOutsideOfEventStream];
    NSPoint localPoint = [self convertPoint:mouseLocation fromView:nil];
    if (NSPointInRect(localPoint, self.bounds)) {
        options |= NSTrackingAssumeInside;
        self.hoverState = TorrentCellButtonHoverStateHover;
    } else {
        self.hoverState = TorrentCellButtonHoverStateOff;
    }
    [self updateAppearance];

    self.fTrackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds options:options owner:self userInfo:nil];
    [self addTrackingArea:self.fTrackingArea];
}

@end
