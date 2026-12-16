// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class TorrentTableView;
@class TorrentCellActionButton;
@class TorrentCellControlButton;
@class TorrentCellRevealButton;
@class ProgressBarView;
@class TorrentCellViewModel;

@interface TorrentCell : NSTableCellView

@property(nonatomic, readonly) TorrentCellViewModel* viewModel;
- (void)configureWithViewModel:(TorrentCellViewModel*)viewModel;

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
