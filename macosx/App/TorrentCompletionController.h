// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Badger;
@class Torrent;
@class TorrentRemovalController;
@class UserNotificationController;
@protocol TorrentCompletionControllerDelegate;

@interface TorrentCompletionController : NSObject

- (instancetype)initWithWindow:(NSWindow*)window
                      defaults:(NSUserDefaults*)defaults
                 notifications:(UserNotificationController*)notifications
                        badger:(Badger*)badger
                       removal:(TorrentRemovalController*)removal
                      delegate:(id<TorrentCompletionControllerDelegate>)delegate;
- (void)invalidate;

@end

@protocol TorrentCompletionControllerDelegate<NSObject>
- (void)fullUpdateUI;
- (void)torrentCompletionController:(TorrentCompletionController*)controller didFinishSeeding:(Torrent*)torrent;
@end
