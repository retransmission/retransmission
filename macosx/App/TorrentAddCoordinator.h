// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;

@protocol TorrentAddCoordinatorDelegate<NSObject>
- (void)didConfirmAddingTorrent:(Torrent*)torrent;
- (void)didCancelAddingTorrent:(Torrent*)torrent;
@end

@interface TorrentAddCoordinator : NSObject

@property(nonatomic, readonly) NSArray<Torrent*>* pendingTorrents;

- (instancetype)initWithDelegate:(id<TorrentAddCoordinatorDelegate>)delegate;
- (void)showTorrent:(Torrent*)torrent
        destination:(NSString*)path
    lockDestination:(BOOL)lockDestination
        torrentFile:(NSString*)file
      deleteTorrent:(BOOL)deleteTorrent
    canToggleDelete:(BOOL)canToggleDelete;
- (void)showMagnet:(Torrent*)torrent destination:(NSString*)path;

@end
