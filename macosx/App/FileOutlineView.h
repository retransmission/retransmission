// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@interface FileOutlineView : NSOutlineView

- (void)revealFile:(id)sender;
- (NSRect)iconRectForRow:(NSInteger)row;

@end
