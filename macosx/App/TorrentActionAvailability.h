// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

@class Torrent;

BOOL CanPauseTorrents(NSArray<Torrent*>* torrents);
BOOL CanResumeAllTorrents(NSArray<Torrent*>* torrents);
BOOL CanResumeSelectedTorrents(NSArray<Torrent*>* torrents);
