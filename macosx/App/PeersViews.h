// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@interface PeerProgressIndicatorView : NSTableCellView
- (void)updateProgress:(float)progressValue text:(NSString*)progressText isSeed:(BOOL)isSeed showText:(BOOL)showText;
@end

@interface PeerTextView : NSTableCellView
- (instancetype)initWithHorizontalInset:(CGFloat)inset;
- (void)updateText:(NSString*)text;
@end

@interface PeerEncryptionView : NSTableCellView
- (void)updateEncrypted:(BOOL)encrypted;
@end
