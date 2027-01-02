// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#import "FilterBarController.h"
#import "StatusBarController.h"

@interface MainWindowLayoutController : NSObject

@property(nonatomic, readonly) StatusBarController* statusBar;
@property(nonatomic, readonly) FilterBarController* filterBar;
@property(nonatomic, readonly) BOOL statusBarVisible;
@property(nonatomic, readonly) BOOL filterBarVisible;

- (instancetype)initWithWindow:(NSWindow*)window tableView:(NSOutlineView*)tableView defaults:(NSUserDefaults*)defaults;
- (void)installBarsWithSession:(tr_session*)session;
- (void)toggleSmallView;
- (void)toggleStatusBar;
- (void)toggleFilterBar;

@end
