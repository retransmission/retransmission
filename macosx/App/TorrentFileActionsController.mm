// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentFileActionsController.h"
#import "FileRenameSheetController.h"
#import "Torrent.h"
#import "UTTypeAdditions.h"

@interface TorrentFileActionsController ()
@property(nonatomic, weak) NSWindow* window;
@property(nonatomic, weak) id<TorrentFileActionsControllerDelegate> delegate;
@end

@implementation TorrentFileActionsController

- (instancetype)initWithWindow:(NSWindow*)window delegate:(id<TorrentFileActionsControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _window = window;
        _delegate = delegate;
    }
    return self;
}

- (void)stop
{
    self.window = nil;
    self.delegate = nil;
}

- (void)moveDataFiles:(NSArray<Torrent*>*)torrents
{
    NSOpenPanel* panel = [NSOpenPanel openPanel];
    panel.prompt = NSLocalizedString(@"Select", "Move torrent -> prompt");
    panel.allowsMultipleSelection = NO;
    panel.canChooseFiles = NO;
    panel.canChooseDirectories = YES;
    panel.canCreateDirectories = YES;

    NSUInteger count = torrents.count;
    if (count == 1) {
        panel.message = [NSString
            stringWithFormat:NSLocalizedString(@"Select the new folder for \"%@\".", "Move torrent -> select destination folder"),
                             torrents[0].name];
    } else {
        panel.message = [NSString
            localizedStringWithFormat:NSLocalizedString(@"Select the new folder for %lu data files.", "Move torrent -> select destination folder"),
                                      count];
    }

    [panel beginSheetModalForWindow:self.window completionHandler:^(NSInteger result) {
        if (self.window && result == NSModalResponseOK) {
            for (Torrent* torrent in torrents) {
                [torrent moveTorrentDataFileTo:panel.URLs[0].path];
            }
        }
    }];
}

- (void)copyTorrentFiles:(NSArray<Torrent*>*)torrents
{
    [self copyTorrentFileForTorrents:[torrents mutableCopy]];
}

- (void)copyTorrentFileForTorrents:(NSMutableArray<Torrent*>*)torrents
{
    if (!self.window || torrents.count == 0) {
        return;
    }

    Torrent* torrent = torrents[0];

    if (!torrent.magnet && [NSFileManager.defaultManager fileExistsAtPath:torrent.torrentLocation]) {
        NSSavePanel* panel = [NSSavePanel savePanel];
        panel.allowedContentTypes = @[ UTType.torrent ];
        panel.extensionHidden = NO;

        panel.nameFieldStringValue = torrent.name;

        [panel beginSheetModalForWindow:self.window completionHandler:^(NSInteger result) {
            if (!self.window) {
                return;
            }
            if (result == NSModalResponseOK) {
                [torrent copyTorrentFileTo:panel.URL.path];
            }

            [torrents removeObjectAtIndex:0];
            dispatch_async(dispatch_get_main_queue(), ^{
                [self copyTorrentFileForTorrents:torrents];
            });
        }];
    } else {
        if (!torrent.magnet) {
            NSAlert* alert = [[NSAlert alloc] init];
            [alert addButtonWithTitle:NSLocalizedString(@"OK", "Torrent file copy alert -> button")];
            alert.messageText = [NSString
                stringWithFormat:NSLocalizedString(@"Copy of \"%@\" Cannot Be Created", "Torrent file copy alert -> title"),
                                 torrent.name];
            alert.informativeText = [NSString
                stringWithFormat:NSLocalizedString(@"The torrent file (%@) cannot be found.", "Torrent file copy alert -> message"),
                                 torrent.torrentLocation];
            alert.alertStyle = NSAlertStyleWarning;

            [alert runModal];
        }

        [torrents removeObjectAtIndex:0];
        [self copyTorrentFileForTorrents:torrents];
    }
}

- (void)revealDataFiles:(NSArray<Torrent*>*)selected
{
    NSMutableArray* paths = [NSMutableArray arrayWithCapacity:selected.count];
    for (Torrent* torrent in selected) {
        NSString* location = torrent.dataLocation;
        if (location) {
            [paths addObject:[NSURL fileURLWithPath:location]];
        }
    }

    if (paths.count > 0) {
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:paths];
    }
}

- (void)renameTorrent:(Torrent*)torrent
{
    [FileRenameSheetController presentSheetForTorrent:torrent modalForWindow:self.window completionHandler:^(BOOL didRename) {
        if (didRename) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [self.delegate didRenameTorrent:torrent];
            });
        }
    }];
}

@end
