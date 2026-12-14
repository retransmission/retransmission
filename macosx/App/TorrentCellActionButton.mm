// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCellActionButton.h"
#import "NSImageAdditions.h"
#import "TorrentCell.h"
#import "TorrentCellViewModel.h"

@interface TorrentCellActionButton ()
@property(nonatomic) NSImage* fActiveImage;
@property(nonatomic) NSImage* fEmptyImage;
@end

@implementation TorrentCellActionButton

- (instancetype)initWithFrame:(NSRect)frameRect
{
    if (self = [super initWithFrame:frameRect]) {
        _fActiveImage = [NSImage re_symbolNamed:@"chevron.down.circle.fill"
                                         colors:@[ NSColor.whiteColor, NSColor.systemGrayColor ]];
        _fEmptyImage = [[NSImage alloc] init];
        [self.cell setHighlightsBy:NSNoCellMask];
        [self updateAppearance];
    }
    return self;
}

- (BOOL)shouldEndHoverOnMouseDown
{
    return !self.torrentCell.viewModel.isMinimal;
}

- (void)updateAppearance
{
    BOOL const isHovering = (self.hoverState != TorrentCellButtonHoverStateOff);
    self.image = isHovering ? self.fActiveImage : self.fEmptyImage;
}

@end
