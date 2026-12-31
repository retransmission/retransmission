// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#import "NSMenuAdditions.h"

@implementation NSMenuItem (NSMenuItemAdditions)
+ (NSMenuItem*)createItemWithTitle:(NSString*)title target:(id)target action:(SEL)action symbolName:(NSString*)symbolName
{
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:@""];
    item.target = target;

    [item setSymbolName:symbolName];

    return item;
}

+ (NSMenuItem*)createItemWithTitle:(NSString*)title action:(SEL)action identifier:(NSString*)identifier
{
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:@""];

    item.identifier = identifier;

    return item;
}

- (NSString*)symbolName
{
    return nil;
}

- (void)setSymbolName:(NSString*)symbolName
{
    if (@available(macOS 26.0, *)) {
        if (symbolName.length > 0) {
            self.image = [NSImage imageWithSystemSymbolName:symbolName accessibilityDescription:nil];
        }
    }
}
@end

@implementation NSMenu (NSMenuAdditions)
- (NSMenuItem*)addItemWithTitle:(NSString*)string
                         target:(id)target
                         action:(nullable SEL)selector
                     symbolName:(NSString*)symbolName
{
    NSMenuItem* item = [self addItemWithTitle:string action:selector keyEquivalent:@""];
    item.target = target;
    [item setSymbolName:symbolName];
    return item;
}
@end

static NSUserInterfaceItemIdentifier const TRGroupsSubmenuIdentifier = @"com.retransmission.menu.groups";
static NSUserInterfaceItemIdentifier const TRShareIdentifier = @"com.retransmission.menu.share";

@implementation NSMenu (Submenu)
+ (instancetype)makeGroupsSubmenu
{
    auto result = [[self alloc] initWithTitle:@""];
    result.identifier = TRGroupsSubmenuIdentifier;
    return result;
}

- (void)addShareItemWithTitle:(NSString*)title delegate:(id<NSMenuDelegate>)delegate
{
    NSMenuItem* item = [self addItemWithTitle:title action:nil keyEquivalent:@""];
    item.symbolName = @"square.and.arrow.up";
    if (@available(macOS 13.0, *)) {
        item.identifier = TRShareIdentifier;
        self.delegate = delegate;
    } else {
        NSMenu* submenu = [[NSMenu alloc] initWithTitle:@""];
        submenu.identifier = TRShareIdentifier;
        submenu.delegate = delegate;
        item.submenu = submenu;
    }
}

- (void)updateShareItemWithURLs:(NSArray<NSURL*>*)urls delegate:(id<NSSharingServicePickerDelegate>)delegate
{
    // The picker captures the selection when it is created.
    NSInteger index = [self.itemArray indexOfObjectPassingTest:^BOOL(NSMenuItem* item, NSUInteger, BOOL*) {
        return [item.identifier isEqualToString:TRShareIdentifier];
    }];
    if (index == NSNotFound) {
        return;
    }

    NSString* title = [self itemAtIndex:index].title;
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
    [self removeItemAtIndex:index];
    [self insertItem:item atIndex:index];
}

- (BOOL)isGroupsSubmenu
{
    return [self.identifier isEqualToString:TRGroupsSubmenuIdentifier];
}

- (BOOL)isShareSubmenu
{
    return [self.identifier isEqualToString:TRShareIdentifier];
}
@end
