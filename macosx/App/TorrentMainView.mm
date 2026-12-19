// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentMainView.h"
#import "TorrentTableView.h"
#import "NSImageAdditions.h"

@implementation TorrentMainView

- (instancetype)initWithFrame:(NSRect)frameRect
{
    self = [super initWithFrame:frameRect];
    if (self) {
        [self setupSubviews];
        [self setupLayout];
    }
    return self;
}

- (void)setupSubviews
{
    _scrollView = [[NSScrollView alloc] init];
    _scrollView.borderType = NSNoBorder;
    _scrollView.autohidesScrollers = YES;
    _scrollView.hasHorizontalScroller = NO;
    _scrollView.hasVerticalScroller = YES;
    _scrollView.translatesAutoresizingMaskIntoConstraints = NO;
    [self addSubview:_scrollView];

    _tableView = [[TorrentTableView alloc] init];
    _tableView.intercellSpacing = NSMakeSize(2, 3);
    _tableView.allowsExpansionToolTips = YES;
    _tableView.allowsMultipleSelection = YES;

    NSTableColumn* torrentColumn = [[NSTableColumn alloc] initWithIdentifier:@"Torrent"];
    torrentColumn.editable = NO;
    torrentColumn.minWidth = 16;
    torrentColumn.maxWidth = 3000;
    torrentColumn.resizingMask = NSTableColumnAutoresizingMask;
    [_tableView addTableColumn:torrentColumn];
    _tableView.outlineTableColumn = torrentColumn;

    _scrollView.documentView = _tableView;
}

- (void)setupLayout
{
    [NSLayoutConstraint activateConstraints:@[
        [_scrollView.topAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.topAnchor],
        [_scrollView.leadingAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.leadingAnchor],
        [_scrollView.trailingAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.trailingAnchor],
        [_scrollView.bottomAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.bottomAnchor],
    ]];
}

@end
