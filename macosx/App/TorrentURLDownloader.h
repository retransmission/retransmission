// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@protocol TorrentURLDownloaderDelegate<NSObject>
- (void)openDownloadedTorrentAtPath:(NSString*)path;
- (void)openMagnet:(NSString*)address;
@end

@interface TorrentURLDownloader : NSObject

- (instancetype)initWithDelegate:(id<TorrentURLDownloaderDelegate>)delegate;
- (void)downloadURL:(NSURL*)url;
- (void)stop;

@end
