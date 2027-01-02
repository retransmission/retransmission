// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "TorrentSharingController.h"
#import "Torrent.h"
#import "TorrentTableView.h"

@interface TorrentSharingController ()<NSSharingServiceDelegate>
@property(nonatomic, weak) NSWindow* window;
@property(nonatomic, weak) TorrentTableView* tableView;
@end

@implementation TorrentSharingController

- (instancetype)initWithWindow:(NSWindow*)window tableView:(TorrentTableView*)tableView
{
    if ((self = [super init])) {
        _window = window;
        _tableView = tableView;
    }
    return self;
}

- (NSArray<NSURL*>*)selectedTorrentFileURLs
{
    NSArray<Torrent*>* torrents = self.tableView.selectedTorrents;
    NSMutableArray<NSURL*>* fileURLs = [NSMutableArray arrayWithCapacity:torrents.count];
    for (Torrent* torrent in torrents) {
        NSString* location = torrent.torrentLocation;
        if (location.length > 0) {
            [fileURLs addObject:[NSURL fileURLWithPath:location]];
        }
    }
    return fileURLs;
}

- (void)performShareMenuAction:(NSMenuItem*)sender
{
    NSSharingService* service = sender.representedObject;
    service.delegate = self;
    [service performWithItems:self.selectedTorrentFileURLs];
}

- (void)updateShareMenu:(NSMenu*)menu
{
    [menu removeAllItems];
    NSArray<NSURL*>* urls = [self selectedTorrentFileURLs];
    if (urls.count == 0) {
        return;
    }

    NSArray<NSSharingService*>* services = [NSSharingService sharingServicesForItems:urls];
    for (NSSharingService* service in services) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:service.title action:@selector(performShareMenuAction:)
                                               keyEquivalent:@""];
        item.image = service.image;
        item.representedObject = service;
        item.target = self;
        [menu addItem:item];
    }
}

#pragma mark - NSSharingServicePickerDelegate

- (id<NSSharingServiceDelegate>)sharingServicePicker:(NSSharingServicePicker*)sharingServicePicker
                           delegateForSharingService:(NSSharingService*)sharingService
{
    return self;
}

- (NSWindow*)sharingService:(NSSharingService*)sharingService
    sourceWindowForShareItems:(NSArray*)items
          sharingContentScope:(NSSharingContentScope*)sharingContentScope
{
    return self.window;
}

#pragma mark - NSSharingServicePickerToolbarItemDelegate

- (NSArray*)itemsForSharingServicePickerToolbarItem:(NSSharingServicePickerToolbarItem*)pickerToolbarItem
{
    return self.selectedTorrentFileURLs;
}

@end
