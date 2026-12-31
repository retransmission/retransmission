// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@interface NSMenuItem (NSMenuItemAdditions)
+ (NSMenuItem*)createItemWithTitle:(NSString*)title target:(id)target action:(SEL)action symbolName:(NSString*)symbolName;
+ (NSMenuItem*)createItemWithTitle:(NSString*)title action:(SEL)action identifier:(NSString*)identifier;
@property(nonatomic) NSString* symbolName;
@end

@interface NSMenu (NSMenuAdditions)
- (NSMenuItem*)addItemWithTitle:(NSString*)string target:(id)target action:(SEL)selector symbolName:(NSString*)symbolName;
@end

@interface NSMenu (Submenu)
+ (instancetype)makeGroupsSubmenu;
- (void)addShareItemWithTitle:(NSString*)title delegate:(id<NSMenuDelegate>)delegate;
- (void)updateShareItemWithURLs:(NSArray<NSURL*>*)urls
                       delegate:(id<NSSharingServicePickerDelegate>)delegate API_AVAILABLE(macos(13.0));
@property(nonatomic, readonly) BOOL isGroupsSubmenu;
@property(nonatomic, readonly) BOOL isShareSubmenu;
@end
