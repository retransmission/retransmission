// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCellRevealButton.h"
#import "NSImageAdditions.h"

@implementation TorrentCellRevealButton

- (instancetype)initWithFrame:(NSRect)frameRect
{
    if (self = [super initWithFrame:frameRect]) {
        self.image = [NSImage re_symbolNamed:@"magnifyingglass" pointSize:15.0 weight:NSFontWeightRegular];
    }
    return self;
}

@end
