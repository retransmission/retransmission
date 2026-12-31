// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@interface DragOverlayWindow : NSWindow

- (instancetype)initForWindow:(NSWindow*)window;

- (void)setTorrentCount:(NSUInteger)count name:(NSString*)name fileCount:(NSUInteger)fileCount size:(uint64_t)size;
- (void)setFile:(NSString*)file;
- (void)setURL:(NSString*)url;

- (void)fadeIn;
- (void)fadeOut;

@end
