// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import <AppKit/AppKit.h>

@class TorrentTableView;
@class TorrentCellActionButton;
@class TorrentCellControlButton;
@class TorrentCellRevealButton;
@class ProgressBarView;
@interface TorrentCell : NSTableCellView

@property(nonatomic) TorrentCellActionButton* fActionButton;
@property(nonatomic) TorrentCellControlButton* fControlButton;
@property(nonatomic) TorrentCellRevealButton* fRevealButton;

@property(nonatomic) NSImageView* fIconView;
@property(nonatomic) NSImageView* fGroupIndicatorView;

@property(nonatomic) NSStackView* fStackView;
@property(nonatomic) NSTextField* fTorrentTitleField;
@property(nonatomic) NSImageView* fTorrentPriorityView;

@property(nonatomic) NSTextField* fTorrentProgressField;
@property(nonatomic) NSTextField* fTorrentStatusField;

@property(nonatomic) ProgressBarView* fTorrentProgressBarView;

@property(nonatomic, weak) TorrentTableView* fTorrentTableView;

- (void)configureViews;
- (void)configurePriorities;
- (void)setupConstraints;

- (void)setAnyErrorOrWarning:(BOOL)errorOrWarning;

@end
