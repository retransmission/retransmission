// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

struct tr_session;
@class Torrent;

@interface TorrentEventController : NSObject

- (instancetype)initWithLib:(tr_session*)lib torrents:(NSArray<Torrent*>*)torrents;
- (void)invalidate;

@end
