// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "CocoaCompatibility.h"
#import "NSMenuAdditions.h"

static NSUserInterfaceItemIdentifier const TRShareIdentifier = @"com.retransmission.menu.share";

void TRActivateApplication(void)
{
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
    }
#if __MAC_OS_X_VERSION_MIN_REQUIRED < __MAC_14_0
    else {
        [NSRunningApplication.currentApplication activateWithOptions:NSApplicationActivateIgnoringOtherApps];
    }
#endif
}

void TRAddShareItem(NSMenu* menu, NSString* title, id<NSMenuDelegate> delegate)
{
    NSMenuItem* item = [menu addItemWithTitle:title action:nil keyEquivalent:@""];
    item.symbolName = @"square.and.arrow.up";
    if (@available(macOS 13.0, *)) {
        item.identifier = TRShareIdentifier;
        menu.delegate = delegate;
    } else {
        NSMenu* submenu = [[NSMenu alloc] initWithTitle:@""];
        submenu.identifier = TRShareIdentifier;
        submenu.delegate = delegate;
        item.submenu = submenu;
    }
}

void TRUpdateShareMenu(NSMenu* menu, NSArray<NSURL*>* urls, id<TRShareMenuDelegate> delegate)
{
    if (@available(macOS 13.0, *)) {
        // The picker captures the selection when it is created.
        NSInteger index = [menu.itemArray indexOfObjectPassingTest:^BOOL(NSMenuItem* item, NSUInteger, BOOL*) {
            return [item.identifier isEqualToString:TRShareIdentifier];
        }];
        if (index == NSNotFound) {
            return;
        }

        NSString* title = [menu itemAtIndex:index].title;
        NSMenuItem* item;
        if (urls.count > 0) {
            NSSharingServicePicker* picker = [[NSSharingServicePicker alloc] initWithItems:urls];
            picker.delegate = delegate;
            item = picker.standardShareMenuItem;
            item.title = title;
        } else {
            item = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
            item.symbolName = @"square.and.arrow.up";
            item.enabled = NO;
        }
        item.identifier = TRShareIdentifier;
        [menu removeItemAtIndex:index];
        [menu insertItem:item atIndex:index];
    }
#if __MAC_OS_X_VERSION_MIN_REQUIRED < __MAC_13_0
    else if ([menu.identifier isEqualToString:TRShareIdentifier]) {
        [menu removeAllItems];
        if (urls.count == 0) {
            return;
        }

        NSArray<NSSharingService*>* services = [NSSharingService sharingServicesForItems:urls];
        for (NSSharingService* service in services) {
            NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:service.title action:@selector(performShareMenuAction:)
                                                   keyEquivalent:@""];
            item.image = service.image;
            item.representedObject = service;
            item.target = delegate;
            [menu addItem:item];
        }
    }
#endif
}
