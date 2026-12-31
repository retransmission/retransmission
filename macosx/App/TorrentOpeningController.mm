// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#include <libtransmission/transmission.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/torrent-metainfo.h>

#import "TorrentOpeningController.h"
#import "TorrentAddCoordinator.h"
#import "Torrent.h"

@interface TorrentOpeningController ()
@property(nonatomic, readonly) NSUserDefaults* defaults;
@property(nonatomic, readonly) TorrentAddCoordinator* coordinator;
@property(nonatomic, weak) id<TorrentOpeningControllerDelegate> delegate;
@end

@implementation TorrentOpeningController

- (instancetype)initWithDefaults:(NSUserDefaults*)defaults
                     coordinator:(TorrentAddCoordinator*)coordinator
                        delegate:(id<TorrentOpeningControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _defaults = defaults;
        _coordinator = coordinator;
        _delegate = delegate;
    }
    return self;
}

- (void)addDirectly:(Torrent*)torrent
{
    if ([self.defaults boolForKey:@"AutoStartDownload"]) {
        [torrent startTransfer];
    }
    [self.delegate registerAddedTorrent:torrent];
}

- (void)openDownloadedTorrentAtPath:(NSString*)path
{
    [self openFiles:@[ path ] addType:AddTypeURL forcePath:nil];
}

- (void)openFiles:(NSArray<NSString*>*)filenames addType:(AddType)type forcePath:(NSString*)path
{
    BOOL deleteTorrentFile, canToggleDelete = NO;
    switch (type) {
    case AddTypeCreated:
        deleteTorrentFile = NO;
        break;
    case AddTypeURL:
        deleteTorrentFile = YES;
        break;
    default:
        deleteTorrentFile = [self.defaults boolForKey:@"DeleteOriginalTorrent"];
        canToggleDelete = YES;
    }

    for (NSString* torrentPath in filenames) {
        auto metainfo = tr_torrent_metainfo{};
        if (!metainfo.parse_torrent_file(torrentPath.UTF8String)) // invalid torrent
        {
            if (type != AddTypeAuto) {
                [self invalidOpenAlert:torrentPath.lastPathComponent];
            }
            continue;
        }

        auto foundTorrent = tr_torrentFindFromMetainfo(self.delegate.sessionHandle, &metainfo);
        if (foundTorrent != nullptr) // dupe torrent
        {
            if (tr_torrentHasMetadata(foundTorrent)) {
                [self duplicateOpenAlert:@(metainfo.name().c_str())];
            }
            // foundTorrent is a magnet, fill it with file's metainfo
            else if (!tr_torrentSetMetainfoFromFile(foundTorrent, &metainfo, torrentPath.UTF8String)) {
                [self duplicateOpenAlert:@(metainfo.name().c_str())];
            }
            continue;
        }

        //determine download location
        NSString* location;
        BOOL lockDestination = NO; //don't override the location with a group location if it has a hardcoded path
        if (path) {
            location = path.stringByExpandingTildeInPath;
            lockDestination = YES;
        } else if ([self.defaults boolForKey:@"DownloadLocationConstant"]) {
            location = [self.defaults stringForKey:@"DownloadFolder"].stringByExpandingTildeInPath;
        } else if (type != AddTypeURL) {
            location = torrentPath.stringByDeletingLastPathComponent;
        } else {
            location = nil;
        }

        //determine to show the options window
        auto const is_multifile = metainfo.file_count() > 1;
        BOOL const showWindow = type == AddTypeShowOptions ||
            ([self.defaults boolForKey:@"DownloadAsk"] && (is_multifile || ![self.defaults boolForKey:@"DownloadAskMulti"]) &&
             (type != AddTypeAuto || ![self.defaults boolForKey:@"DownloadAskManual"]));

        Torrent* torrent;
        if (!(torrent = [[Torrent alloc] initWithPath:torrentPath location:location
                                    deleteTorrentFile:showWindow ? NO : deleteTorrentFile
                                                  lib:self.delegate.sessionHandle])) {
            continue;
        }

        if (!lockDestination) {
            location = [torrent applyGroupDownloadLocation] ?: location;
        }

        //verify the data right away if it was newly created
        if (type == AddTypeCreated) {
            [torrent resetCache];
        }

        //show the add window or add directly
        if (showWindow || !location) {
            [self.coordinator showTorrent:torrent destination:location lockDestination:lockDestination torrentFile:torrentPath
                            deleteTorrent:deleteTorrentFile
                          canToggleDelete:canToggleDelete];
        } else {
            [self addDirectly:torrent];
        }
    }

    [self.delegate didFinishOpeningTorrents];
}

- (void)openMagnet:(NSString*)address
{
    tr_torrent* duplicateTorrent;
    if ((duplicateTorrent = tr_torrentFindFromMagnetLink(self.delegate.sessionHandle, address.UTF8String))) {
        NSString* name = tr_strv_to_utf8_nsstring(tr_torrentName(duplicateTorrent));
        [self duplicateOpenMagnetAlert:address transferName:name];
        return;
    }

    //determine download location
    NSString* location = nil;
    if ([self.defaults boolForKey:@"DownloadLocationConstant"]) {
        location = [self.defaults stringForKey:@"DownloadFolder"].stringByExpandingTildeInPath;
    }

    Torrent* torrent;
    if (!(torrent = [[Torrent alloc] initWithMagnetAddress:address location:location lib:self.delegate.sessionHandle])) {
        [self invalidOpenMagnetAlert:address];
        return;
    }

    location = [torrent applyGroupDownloadLocation] ?: location;

    if ([self.defaults boolForKey:@"MagnetOpenAsk"] || !location) {
        [self.coordinator showMagnet:torrent destination:location];
    } else {
        [self addDirectly:torrent];
    }

    [self.delegate didFinishOpeningTorrents];
}

- (void)invalidOpenAlert:(NSString*)filename
{
    if (![self.defaults boolForKey:@"WarningInvalidOpen"]) {
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = [NSString
        stringWithFormat:NSLocalizedString(@"\"%@\" is not a valid torrent file.", "Open invalid alert -> title"), filename];
    alert.informativeText = NSLocalizedString(@"The torrent file cannot be opened because it contains invalid data.", "Open invalid alert -> message");

    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:NSLocalizedString(@"OK", "Open invalid alert -> button")];

    [alert runModal];
    if (alert.suppressionButton.state == NSControlStateValueOn) {
        [self.defaults setBool:NO forKey:@"WarningInvalidOpen"];
    }
}

- (void)invalidOpenMagnetAlert:(NSString*)address
{
    if (![self.defaults boolForKey:@"WarningInvalidOpen"]) {
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = NSLocalizedString(@"Adding magnetized torrent failed.", "Magnet link failed -> title");
    alert.informativeText = [NSString stringWithFormat:NSLocalizedString(
                                                           @"There was an error when adding the magnet link \"%@\"."
                                                            " The torrent will not be added.",
                                                           "Magnet link failed -> message"),
                                                       address];
    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:NSLocalizedString(@"OK", "Magnet link failed -> button")];

    [alert runModal];
    if (alert.suppressionButton.state == NSControlStateValueOn) {
        [self.defaults setBool:NO forKey:@"WarningInvalidOpen"];
    }
}

- (void)duplicateOpenAlert:(NSString*)name
{
    if (![self.defaults boolForKey:@"WarningDuplicate"]) {
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    alert.messageText = [NSString
        stringWithFormat:NSLocalizedString(@"A torrent for \"%@\" already exists.", "Open duplicate alert -> title"), name];
    alert.informativeText = NSLocalizedString(
        @"The torrent cannot be added because it is a duplicate of an already existing torrent.",
        "Open duplicate alert -> message");

    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:NSLocalizedString(@"OK", "Open duplicate alert -> button")];
    alert.showsSuppressionButton = YES;

    [alert runModal];
    if (alert.suppressionButton.state) {
        [self.defaults setBool:NO forKey:@"WarningDuplicate"];
    }
}

- (void)duplicateOpenMagnetAlert:(NSString*)address transferName:(NSString*)name
{
    if (![self.defaults boolForKey:@"WarningDuplicate"]) {
        return;
    }

    NSAlert* alert = [[NSAlert alloc] init];
    if (name) {
        alert.messageText = [NSString
            stringWithFormat:NSLocalizedString(@"A torrent for \"%@\" already exists.", "Open duplicate magnet alert -> title"), name];
    } else {
        alert.messageText = NSLocalizedString(@"Magnet link is a duplicate of an existing torrent.", "Open duplicate magnet alert -> title");
    }
    alert.informativeText = [NSString
        stringWithFormat:NSLocalizedString(
                             @"The magnet link \"%@\" cannot be added because it is a duplicate of an already existing torrent.",
                             "Open duplicate magnet alert -> message"),
                         address];
    alert.alertStyle = NSAlertStyleWarning;
    [alert addButtonWithTitle:NSLocalizedString(@"OK", "Open duplicate magnet alert -> button")];
    alert.showsSuppressionButton = YES;

    [alert runModal];
    if (alert.suppressionButton.state) {
        [self.defaults setBool:NO forKey:@"WarningDuplicate"];
    }
}

@end
