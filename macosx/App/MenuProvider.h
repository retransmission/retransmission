// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

typedef NS_ENUM(NSUInteger, SortOrderTag) { SortOrderTagAscending = 0, SortOrderTagDescending = 1 };

@interface MenuProvider : NSObject
- (instancetype)initWithController:(id)controller;
- (NSMenu*)buildMainMenu:(id)sparkleController;
@end
