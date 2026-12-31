// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentCompletionController.h"
#import "Badger.h"
#import "Torrent.h"
#import "TorrentRemovalController.h"
#import "UserNotificationController.h"

@interface TorrentCompletionController ()
@property(nonatomic, weak) NSWindow* fWindow;
@property(nonatomic, readonly) NSUserDefaults* fDefaults;
@property(nonatomic, readonly) UserNotificationController* fNotifications;
@property(nonatomic, readonly) Badger* fBadger;
@property(nonatomic, readonly) TorrentRemovalController* fRemovalController;
@property(nonatomic, weak) id<TorrentCompletionControllerDelegate> delegate;
@end

@implementation TorrentCompletionController

- (instancetype)initWithWindow:(NSWindow*)window
                      defaults:(NSUserDefaults*)defaults
                 notifications:(UserNotificationController*)notifications
                        badger:(Badger*)badger
                       removal:(TorrentRemovalController*)removal
                      delegate:(id<TorrentCompletionControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _fWindow = window;
        _fDefaults = defaults;
        _fNotifications = notifications;
        _fBadger = badger;
        _fRemovalController = removal;
        _delegate = delegate;
        NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
        [nc addObserver:self selector:@selector(torrentFinishedDownloading:) name:@"TorrentFinishedDownloading" object:nil];

        [nc addObserver:self selector:@selector(torrentRestartedDownloading:) name:@"TorrentRestartedDownloading" object:nil];

        [nc addObserver:self selector:@selector(torrentFinishedSeeding:) name:@"TorrentFinishedSeeding" object:nil];
    }
    return self;
}

- (void)invalidate
{
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)torrentFinishedDownloading:(NSNotification*)notification
{
    Torrent* torrent = notification.object;

    if ([notification.userInfo[@"WasRunning"] boolValue]) {
        if ([self.fDefaults boolForKey:@"PlayDownloadSound"]) {
            NSSound* sound = [NSSound soundNamed:[self.fDefaults stringForKey:@"DownloadSound"]];
            if (sound && !sound.isPlaying) {
                [sound play];
            }
        }

        [self.fNotifications notifyDownloadComplete:torrent];

        if (!self.fWindow.mainWindow) {
            [self.fBadger addCompletedTorrent:torrent];
        }

        //bounce download stack
        [NSDistributedNotificationCenter.defaultCenter postNotificationName:@"com.apple.DownloadFileFinished"
                                                                     object:torrent.dataLocation];
    }

    [self.delegate fullUpdateUI];
}

- (void)torrentRestartedDownloading:(NSNotification*)notification
{
    [self.delegate fullUpdateUI];
}

- (void)torrentFinishedSeeding:(NSNotification*)notification
{
    Torrent* torrent = notification.object;

    if ([self.fDefaults boolForKey:@"PlaySeedingSound"]) {
        NSSound* sound = [NSSound soundNamed:[self.fDefaults stringForKey:@"SeedingSound"]];
        if (sound && !sound.isPlaying) {
            [sound play];
        }
    }

    [self.fNotifications notifySeedingComplete:torrent];

    //removing from the list calls fullUpdateUI
    if (torrent.removeWhenFinishSeeding) {
        [self.fRemovalController removeConfirmedTorrents:@[ torrent ] deleteData:NO];
    } else {
        if (!self.fWindow.mainWindow) {
            [self.fBadger addCompletedTorrent:torrent];
        }

        [self.delegate fullUpdateUI];

        [self.delegate torrentCompletionController:self didFinishSeeding:torrent];
    }
}

@end
