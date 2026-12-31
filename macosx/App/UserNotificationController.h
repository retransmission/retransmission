// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;
@class UNNotificationResponse;

@protocol UserNotificationControllerDelegate<NSObject>
- (Torrent*)torrentForHash:(NSString*)hash;
- (void)selectTorrentForNotification:(Torrent*)torrent;
@end

@interface UserNotificationController : NSObject

- (instancetype)initWithDelegate:(id<UserNotificationControllerDelegate>)delegate;
- (void)start;
- (void)stop;
- (void)activateResponse:(UNNotificationResponse*)response;
- (void)notifyDownloadComplete:(Torrent*)torrent;
- (void)notifySeedingComplete:(Torrent*)torrent;
- (void)notifySpeedLimitChanged:(BOOL)isLimited;
- (void)notifyAutoImport:(NSString*)file;

@end
