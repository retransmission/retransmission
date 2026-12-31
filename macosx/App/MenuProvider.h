// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "MenuActions.h"

@class SPUStandardUpdaterController;

@interface MenuProvider : NSObject
- (instancetype)initWithController:(id<MenuActions>)controller;
- (NSMenu*)buildMainMenu:(SPUStandardUpdaterController*)sparkleController;
@end
