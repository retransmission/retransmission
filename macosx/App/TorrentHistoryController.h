// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;

@interface TorrentHistoryController : NSObject

- (instancetype)initWithConfigDirectory:(NSString*)directory;
- (void)restoreTorrents:(NSArray<Torrent*>*)torrents forcePause:(BOOL)pause;
- (void)saveTorrents:(NSArray<Torrent*>*)torrents;

@end
