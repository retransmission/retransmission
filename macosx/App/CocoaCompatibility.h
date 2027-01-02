// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

NS_ASSUME_NONNULL_BEGIN

@protocol TRShareMenuDelegate<NSSharingServicePickerDelegate>
- (void)performShareMenuAction:(NSMenuItem*)sender;
@end

void TRActivateApplication(void);
void TRAddShareItem(NSMenu* menu, NSString* title, id<NSMenuDelegate> delegate);
void TRUpdateShareMenu(NSMenu* menu, NSArray<NSURL*>* urls, id<TRShareMenuDelegate> delegate);

NS_ASSUME_NONNULL_END
