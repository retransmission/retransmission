// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;
@class TorrentTableUpdater;

@protocol TorrentRemovalControllerDelegate<NSObject>
- (void)prepareForTorrentRemoval:(Torrent*)torrent;
- (void)removeTorrentsFromInspector:(NSArray<Torrent*>*)torrents;
- (void)fullUpdateUI;
@end

@interface TorrentRemovalController : NSObject

- (instancetype)initWithWindow:(NSWindow*)window
                      defaults:(NSUserDefaults*)defaults
                      torrents:(NSMutableArray<Torrent*>*)torrents
                  tableUpdater:(TorrentTableUpdater*)tableUpdater
                      delegate:(id<TorrentRemovalControllerDelegate>)delegate;
- (void)requestRemoval:(NSArray<Torrent*>*)torrents deleteData:(BOOL)deleteData;
- (void)removeConfirmedTorrents:(NSArray<Torrent*>*)torrents deleteData:(BOOL)deleteData;
- (void)discardPendingTorrent:(Torrent*)torrent;
- (void)clearCompleted;
- (void)stop;

@end
