// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#import "TorrentAddWindow.h"

@interface AddMagnetWindowController : NSWindowController<TorrentAddWindow>

- (instancetype)initWithTorrent:(Torrent*)torrent destination:(NSString*)path delegate:(id<TorrentAddWindowDelegate>)delegate;

@end
