// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentRemovalController.h"
#import "Torrent.h"
#import "TorrentTableUpdater.h"

@interface TorrentRemovalController ()
@property(nonatomic, weak) NSWindow* window;
@property(nonatomic, readonly) NSUserDefaults* defaults;
@property(nonatomic, readonly) NSMutableArray<Torrent*>* torrents;
@property(nonatomic, readonly) TorrentTableUpdater* tableUpdater;
@property(nonatomic, weak) id<TorrentRemovalControllerDelegate> delegate;
@property(nonatomic, readonly) NSMutableArray<dispatch_block_t>* pendingRemovals;
@end

@implementation TorrentRemovalController

- (instancetype)initWithWindow:(NSWindow*)window
                      defaults:(NSUserDefaults*)defaults
                      torrents:(NSMutableArray<Torrent*>*)torrents
                  tableUpdater:(TorrentTableUpdater*)tableUpdater
                      delegate:(id<TorrentRemovalControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _window = window;
        _defaults = defaults;
        _torrents = torrents;
        _tableUpdater = tableUpdater;
        _delegate = delegate;
        _pendingRemovals = [NSMutableArray array];
    }
    return self;
}

- (void)stop
{
    // Windows have closed. Finish confirmed removals while the session is still valid.
    self.window = nil;
    for (dispatch_block_t remove in self.pendingRemovals.copy) {
        remove();
    }
    [self.pendingRemovals removeAllObjects];
    self.delegate = nil;
}

- (void)requestRemoval:(NSArray<Torrent*>*)torrents deleteData:(BOOL)deleteData
{
    if ([self.defaults boolForKey:@"CheckRemove"]) {
        NSUInteger active = 0, downloading = 0;
        for (Torrent* torrent in torrents) {
            if (torrent.active) {
                ++active;
                if (!torrent.seeding) {
                    ++downloading;
                }
            }
        }

        if ([self.defaults boolForKey:@"CheckRemoveDownloading"] ? downloading > 0 : active > 0) {
            NSString *title, *message;

            NSUInteger const selected = torrents.count;
            if (selected == 1) {
                NSString* torrentName = torrents[0].name;

                if (deleteData) {
                    title = [NSString stringWithFormat:NSLocalizedString(
                                                           @"Are you sure you want to remove \"%@\" from the torrent list"
                                                            " and trash the data file?",
                                                           "Removal confirm panel -> title"),
                                                       torrentName];
                } else {
                    title = [NSString
                        stringWithFormat:NSLocalizedString(@"Are you sure you want to remove \"%@\" from the torrent list?", "Removal confirm panel -> title"),
                                         torrentName];
                }

                message = NSLocalizedString(
                    @"This torrent is active."
                     " Once removed, you'll need the torrent file or magnet link to add it again.",
                    "Removal confirm panel -> message");
            } else {
                if (deleteData) {
                    title = [NSString localizedStringWithFormat:NSLocalizedString(
                                                                    @"Are you sure you want to remove %lu torrents from the torrent list"
                                                                     " and trash the data files?",
                                                                    "Removal confirm panel -> title"),
                                                                selected];
                } else {
                    title = [NSString localizedStringWithFormat:NSLocalizedString(
                                                                    @"Are you sure you want to remove %lu torrents from the torrent list?",
                                                                    "Removal confirm panel -> title"),
                                                                selected];
                }

                if (selected == active) {
                    message = [NSString localizedStringWithFormat:NSLocalizedString(@"There are %lu active torrents.", "Removal confirm panel -> message part 1"),
                                                                  active];
                } else {
                    message = [NSString localizedStringWithFormat:NSLocalizedString(@"There are %1$lu torrents (%2$lu active).", "Removal confirm panel -> message part 1"),
                                                                  selected,
                                                                  active];
                }
                message = [message stringByAppendingFormat:@" %@",
                                                           NSLocalizedString(
                                                               @"Once removed, you'll need the torrent files or magnet links to add them again.",
                                                               "Removal confirm panel -> message part 2")];
            }

            NSAlert* alert = [[NSAlert alloc] init];
            alert.alertStyle = NSAlertStyleInformational;
            alert.messageText = title;
            alert.informativeText = message;
            [alert addButtonWithTitle:NSLocalizedString(@"Remove", "Removal confirm panel -> button")];
            [alert addButtonWithTitle:NSLocalizedString(@"Cancel", "Removal confirm panel -> button")];

            [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse returnCode) {
                if (returnCode == NSAlertFirstButtonReturn) {
                    [self removeConfirmedTorrents:torrents deleteData:deleteData];
                }
            }];
            return;
        }
    }

    [self removeConfirmedTorrents:torrents deleteData:deleteData];
}

- (void)clearCompleted
{
    NSMutableArray<Torrent*>* torrents = [NSMutableArray array];

    for (Torrent* torrent in self.torrents) {
        if (torrent.finishedSeeding) {
            [torrents addObject:torrent];
        }
    }

    if ([self.defaults boolForKey:@"WarningRemoveCompleted"]) {
        NSString *message, *info;
        if (torrents.count == 1) {
            NSString* torrentName = torrents[0].name;
            message = [NSString stringWithFormat:NSLocalizedString(@"Are you sure you want to remove \"%@\" from the torrent list?", "Remove completed confirm panel -> title"),
                                                 torrentName];

            info = NSLocalizedString(@"Once removed, you'll need the torrent file or magnet link to add it again.", "Remove completed confirm panel -> message");
        } else {
            message = [NSString localizedStringWithFormat:NSLocalizedString(
                                                              @"Are you sure you want to remove %lu completed torrents from the torrent list?",
                                                              "Remove completed confirm panel -> title"),
                                                          torrents.count];

            info = NSLocalizedString(@"Once removed, you'll need the torrent files or magnet links to add them again.", "Remove completed confirm panel -> message");
        }

        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = message;
        alert.informativeText = info;
        alert.alertStyle = NSAlertStyleWarning;
        [alert addButtonWithTitle:NSLocalizedString(@"Remove", "Remove completed confirm panel -> button")];
        [alert addButtonWithTitle:NSLocalizedString(@"Cancel", "Remove completed confirm panel -> button")];
        alert.showsSuppressionButton = YES;

        NSInteger const returnCode = [alert runModal];
        if (alert.suppressionButton.state) {
            [self.defaults setBool:NO forKey:@"WarningRemoveCompleted"];
        }

        if (returnCode != NSAlertFirstButtonReturn) {
            return;
        }
    }

    [self removeConfirmedTorrents:torrents deleteData:NO];
}

- (void)discardPendingTorrent:(Torrent*)torrent
{
    // Cancelling the add dialog discards a session torrent that has no table row.
    if (self.window) {
        [self closeTorrents:@[ torrent ] deleteData:NO];
    }
}

- (void)closeTorrents:(NSArray<Torrent*>*)torrents deleteData:(BOOL)deleteData
{
    [self.delegate removeTorrentsFromInspector:torrents];
    for (Torrent* torrent in torrents) {
        [torrent closeRemoveTorrent:deleteData];
    }
}

- (void)removeConfirmedTorrents:(NSArray<Torrent*>*)torrents deleteData:(BOOL)deleteData
{
    if (!self.window) {
        return;
    }

    // RPC may remove a torrent while its confirmation sheet is open.
    NSIndexSet* present = [torrents indexesOfObjectsPassingTest:^BOOL(Torrent* torrent, NSUInteger, BOOL*) {
        return [self.torrents indexOfObjectIdenticalTo:torrent] != NSNotFound;
    }];
    if (present.count == 0) {
        [self.delegate fullUpdateUI];
        return;
    }
    NSArray<Torrent*>* removing = [torrents objectsAtIndexes:present];
    for (Torrent* torrent in removing) {
        if (torrent.waitingToStart) {
            [torrent stopTransfer];
        }
        [self.delegate prepareForTorrentRemoval:torrent];
    }
    [self.torrents removeObjectsInArray:removing];

    __weak TorrentRemovalController* weakSelf = self;
    dispatch_block_t remove = ^{
        [weakSelf closeTorrents:removing deleteData:deleteData];
    };
    [self.pendingRemovals addObject:remove];
    [self.tableUpdater removeRowsForTorrents:removing completion:^(BOOL animated) {
        if (!self.window) {
            return;
        }
        [self.pendingRemovals removeObjectIdenticalTo:remove];
        remove();
        if (animated) {
            [self.delegate fullUpdateUI];
        }
    }];
}

@end
