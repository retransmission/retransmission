// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@class Torrent;
@class TorrentGroup;
@class TorrentTableUpdater;

@protocol TorrentTableDataSourceDelegate<NSObject>
- (void)moveTorrents:(NSArray<Torrent*>*)torrents toGroup:(TorrentGroup*)group childIndex:(NSInteger)index;
@end

@interface TorrentTableDataSource : NSObject<NSOutlineViewDataSource>

@property(class, nonatomic, readonly) NSPasteboardType pasteboardType;

- (instancetype)initWithTableUpdater:(TorrentTableUpdater*)tableUpdater
                            defaults:(NSUserDefaults*)defaults
                            delegate:(id<TorrentTableDataSourceDelegate>)delegate;

@end
