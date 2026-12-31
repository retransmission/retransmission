// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "InspectorTableScrollView.h"

@implementation InspectorTableScrollView

- (instancetype)initWithFrame:(NSRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.borderType = NSNoBorder;
        self.wantsLayer = YES;
        self.layer.cornerRadius = 9;
        self.layer.masksToBounds = YES;
        self.layer.borderWidth = 1;
        self.backgroundColor = [NSColor.labelColor colorWithAlphaComponent:0.055];
        [self updateBorderColor];
    }
    return self;
}

- (void)viewDidChangeEffectiveAppearance
{
    [super viewDidChangeEffectiveAppearance];
    [self updateBorderColor];
}

- (void)updateBorderColor
{
    [self.effectiveAppearance performAsCurrentDrawingAppearance:^{
        self.layer.borderColor = NSColor.separatorColor.CGColor;
    }];
}

@end
