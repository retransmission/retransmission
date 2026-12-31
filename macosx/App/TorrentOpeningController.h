// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentURLDownloader.h"

@class Torrent;
@class TorrentAddCoordinator;
struct tr_session;

typedef NS_ENUM(NSUInteger, AddType) { AddTypeManual, AddTypeAuto, AddTypeShowOptions, AddTypeURL, AddTypeCreated };

@protocol TorrentOpeningControllerDelegate<NSObject>
@property(nonatomic, readonly) tr_session* sessionHandle;
- (void)registerAddedTorrent:(Torrent*)torrent;
- (void)didFinishOpeningTorrents;
@end

@interface TorrentOpeningController : NSObject<TorrentURLDownloaderDelegate>

- (instancetype)initWithDefaults:(NSUserDefaults*)defaults
                     coordinator:(TorrentAddCoordinator*)coordinator
                        delegate:(id<TorrentOpeningControllerDelegate>)delegate;
- (void)openFiles:(NSArray<NSString*>*)filenames addType:(AddType)type forcePath:(NSString*)path;

@end
