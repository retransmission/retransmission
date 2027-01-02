// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;

@interface TorrentActionsController : NSObject

+ (void)resumeAll:(NSArray<Torrent*>*)allTorrents;
+ (void)resume:(NSArray<Torrent*>*)torrents;
+ (void)resumeWaiting:(NSArray<Torrent*>*)allTorrents;
+ (void)resumeImmediately:(NSArray<Torrent*>*)torrents;
+ (void)stop:(NSArray<Torrent*>*)torrents;
+ (void)announce:(NSArray<Torrent*>*)torrents;
+ (void)verify:(NSArray<Torrent*>*)torrents;

@end
