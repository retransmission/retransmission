// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class TorrentTableView;

@interface TorrentMainView : NSView

@property(nonatomic, strong, readonly) NSScrollView* scrollView;
@property(nonatomic, strong, readonly) TorrentTableView* tableView;

@end
