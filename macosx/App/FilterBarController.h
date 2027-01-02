// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#import "TorrentFilter.h"

@interface FilterBarController : NSTitlebarAccessoryViewController<NSMenuItemValidation, NSSearchFieldDelegate, NSMenuDelegate>

@property(nonatomic, readonly) NSArray<NSString*>* searchStrings;

- (instancetype)init;

- (void)switchFilter:(BOOL)right;
- (void)reset;
- (void)focusSearchField;
- (BOOL)isFocused;

- (void)setCountAll:(NSUInteger)all
             active:(NSUInteger)active
        downloading:(NSUInteger)downloading
            seeding:(NSUInteger)seeding
             paused:(NSUInteger)paused
              error:(NSUInteger)error;

@end
