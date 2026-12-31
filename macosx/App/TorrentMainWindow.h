// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class TorrentMainView;

@interface TorrentMainWindow : NSWindow

@property(nonatomic, strong, readonly) NSSplitViewItem* inspectorItem;

- (instancetype)initWithMainView:(TorrentMainView*)mainView inspector:(NSViewController*)inspector;

@end
