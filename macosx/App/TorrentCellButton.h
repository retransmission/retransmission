// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class TorrentCell;

typedef NS_ENUM(NSInteger, TorrentCellButtonHoverState) {
    TorrentCellButtonHoverStateOff,
    TorrentCellButtonHoverStateHover,
    TorrentCellButtonHoverStateOn,
};

NS_ASSUME_NONNULL_BEGIN

@interface TorrentCellButton : NSButton

@property(nonatomic, weak, nullable) TorrentCell* torrentCell;
@property(nonatomic, readonly) TorrentCellButtonHoverState hoverState;

- (void)updateAppearance;
- (BOOL)shouldEndHoverOnMouseDown;

@end

NS_ASSUME_NONNULL_END
