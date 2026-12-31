// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "MenuActions.h"

NS_ASSUME_NONNULL_BEGIN

@interface TorrentContextMenuProvider : NSObject

+ (NSMenu*)makeRowContextMenuWithTarget:(id<MenuActions>)target;
+ (NSMenu*)makeNoRowContextMenuWithTarget:(id<MenuActions>)target;

@end

NS_ASSUME_NONNULL_END
