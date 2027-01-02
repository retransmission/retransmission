// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class TorrentTableView;

@interface TorrentSharingController : NSObject<NSSharingServicePickerToolbarItemDelegate>

- (instancetype)initWithWindow:(NSWindow*)window tableView:(TorrentTableView*)tableView;
- (void)updateShareMenu:(NSMenu*)menu;

@end
