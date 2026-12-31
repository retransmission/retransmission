// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "MainWindowLayoutController.h"

static CGFloat const kRowHeightRegular = 62.0;
static CGFloat const kRowHeightSmall = 22.0;

@interface MainWindowLayoutController ()
@property(nonatomic, weak) NSWindow* window;
@property(nonatomic, weak) NSOutlineView* tableView;
@property(nonatomic, readonly) NSUserDefaults* defaults;
@property(nonatomic, readonly) NSLayoutConstraint* minHeightConstraint;
@end

@implementation MainWindowLayoutController

- (instancetype)initWithWindow:(NSWindow*)window tableView:(NSOutlineView*)tableView defaults:(NSUserDefaults*)defaults
{
    if ((self = [super init])) {
        _window = window;
        _tableView = tableView;
        _defaults = defaults;
        tableView.rowHeight = [defaults boolForKey:@"SmallView"] ? kRowHeightSmall : kRowHeightRegular;
        tableView.usesAutomaticRowHeights = NO;
        tableView.floatsGroupRows = YES;
        _minHeightConstraint = [tableView.enclosingScrollView.heightAnchor
            constraintGreaterThanOrEqualToConstant:tableView.rowHeight + tableView.intercellSpacing.height];
        _minHeightConstraint.active = YES;
        window.movableByWindowBackground = YES;
    }
    return self;
}

- (void)installBarsWithSession:(tr_session*)session
{
    _statusBar = [[StatusBarController alloc] initWithLib:session];
    _filterBar = [[FilterBarController alloc] init];
    for (NSTitlebarAccessoryViewController* bar in @[ self.statusBar, self.filterBar ]) {
        bar.layoutAttribute = NSLayoutAttributeBottom;
        bar.automaticallyAdjustsSize = NO;
        [self.window addTitlebarAccessoryViewController:bar];
    }
    [self updateVisibility];
}

- (BOOL)statusBarVisible
{
    return self.statusBar && !self.statusBar.isHidden;
}

- (BOOL)filterBarVisible
{
    return self.filterBar && !self.filterBar.isHidden;
}

- (void)updateVisibility
{
    self.statusBar.hidden = ![self.defaults boolForKey:@"StatusBar"];
    self.filterBar.hidden = ![self.defaults boolForKey:@"FilterBar"];
    if (self.filterBarVisible) {
        [self.filterBar focusSearchField];
    }
}

- (void)toggleStatusBar
{
    [self.defaults setBool:!self.statusBarVisible forKey:@"StatusBar"];
    [self updateVisibility];
}

- (void)toggleFilterBar
{
    BOOL const show = !self.filterBarVisible;
    if (!show) {
        [self.filterBar reset];
    }
    [self.defaults setBool:show forKey:@"FilterBar"];
    [self updateVisibility];
}

- (void)toggleSmallView
{
    BOOL makeSmall = ![self.defaults boolForKey:@"SmallView"];
    [self.defaults setBool:makeSmall forKey:@"SmallView"];

    self.tableView.rowHeight = makeSmall ? kRowHeightSmall : kRowHeightRegular;

    self.minHeightConstraint.constant = self.tableView.rowHeight + self.tableView.intercellSpacing.height;

    [self.tableView beginUpdates];
    [self.tableView noteHeightOfRowsWithIndexesChanged:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, self.tableView.numberOfRows)]];
    [self.tableView endUpdates];

    //reloaddata, otherwise the tableview has a bunch of empty cells
    [self.tableView reloadData];
}

@end
