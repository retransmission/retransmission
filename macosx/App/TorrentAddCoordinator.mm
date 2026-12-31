// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentAddCoordinator.h"
#import "AddWindowController.h"
#import "AddMagnetWindowController.h"

@interface TorrentAddCoordinator ()<TorrentAddWindowDelegate>
@property(nonatomic, weak) id<TorrentAddCoordinatorDelegate> delegate;
@property(nonatomic, readonly) NSMutableSet<NSWindowController<TorrentAddWindow>*>* windows;
@end

@implementation TorrentAddCoordinator

- (instancetype)initWithDelegate:(id<TorrentAddCoordinatorDelegate>)delegate
{
    if ((self = [super init])) {
        _delegate = delegate;
        _windows = [NSMutableSet set];
    }
    return self;
}

- (NSArray<Torrent*>*)pendingTorrents
{
    NSMutableArray<Torrent*>* torrents = [NSMutableArray arrayWithCapacity:self.windows.count];
    for (NSWindowController<TorrentAddWindow>* window in self.windows) {
        [torrents addObject:window.torrent];
    }
    return torrents;
}

- (void)showTorrent:(Torrent*)torrent
        destination:(NSString*)path
    lockDestination:(BOOL)lockDestination
        torrentFile:(NSString*)file
      deleteTorrent:(BOOL)deleteTorrent
    canToggleDelete:(BOOL)canToggleDelete
{
    AddWindowController* window = [[AddWindowController alloc] initWithTorrent:torrent destination:path
                                                               lockDestination:lockDestination
                                                                      delegate:self
                                                                   torrentFile:file
                                             deleteTorrentCheckEnableInitially:deleteTorrent
                                                               canToggleDelete:canToggleDelete];
    [self.windows addObject:window];
    [window showWindow:self];
}

- (void)showMagnet:(Torrent*)torrent destination:(NSString*)path
{
    AddMagnetWindowController* window = [[AddMagnetWindowController alloc] initWithTorrent:torrent destination:path delegate:self];
    [self.windows addObject:window];
    [window showWindow:self];
}

- (void)addWindow:(NSWindowController<TorrentAddWindow>*)window didConfirm:(BOOL)confirmed
{
    if (![self.windows containsObject:window]) {
        return;
    }
    Torrent* torrent = window.torrent;
    [self.windows removeObject:window];
    if (confirmed) {
        [self.delegate didConfirmAddingTorrent:torrent];
    } else {
        [self.delegate didCancelAddingTorrent:torrent];
    }
}

@end
