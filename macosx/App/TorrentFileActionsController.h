// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;

@protocol TorrentFileActionsControllerDelegate<NSObject>
- (void)didRenameTorrent:(Torrent*)torrent;
@end

@interface TorrentFileActionsController : NSObject

- (instancetype)initWithWindow:(NSWindow*)window delegate:(id<TorrentFileActionsControllerDelegate>)delegate;
- (void)moveDataFiles:(NSArray<Torrent*>*)torrents;
- (void)copyTorrentFiles:(NSArray<Torrent*>*)torrents;
- (void)revealDataFiles:(NSArray<Torrent*>*)torrents;
- (void)renameTorrent:(Torrent*)torrent;
- (void)stop;

@end
