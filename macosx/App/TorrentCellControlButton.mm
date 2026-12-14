// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCellControlButton.h"
#import "NSImageAdditions.h"

@implementation TorrentCellControlButton

- (void)setActionType:(TorrentControlActionType)actionType
{
    if (_actionType == actionType && self.image != nil) {
        return;
    }
    _actionType = actionType;
    [self updateAppearance];
}

- (BOOL)shouldEndHoverOnMouseDown
{
    return YES;
}

- (void)updateAppearance
{
    [super updateAppearance];

    NSString* symbolName;
    switch (self.actionType) {
    case TorrentControlActionTypePause:
        symbolName = @"pause.fill";
        break;
    case TorrentControlActionTypeStartNow:
        symbolName = @"forward.fill";
        self.contentTintColor = [NSColor systemOrangeColor];
        break;
    case TorrentControlActionTypeStart:
        symbolName = @"play.fill";
        break;
    }

    self.image = [NSImage re_symbolNamed:symbolName pointSize:15.0 weight:NSFontWeightRegular];
}

@end
