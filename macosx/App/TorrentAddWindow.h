// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;

@protocol TorrentAddWindow<NSObject>
@property(nonatomic, readonly) Torrent* torrent;
@end

@protocol TorrentAddWindowDelegate<NSObject>
- (void)addWindow:(NSWindowController<TorrentAddWindow>*)window didConfirm:(BOOL)confirmed;
@end
