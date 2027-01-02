// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

@protocol TorrentDropControllerDelegate<NSObject>
- (void)openDroppedTorrentFiles:(NSArray<NSString*>*)paths;
- (void)createTorrentForDroppedFile:(NSURL*)file;
- (void)openURL:(NSString*)address;
@end

@interface TorrentDropController : NSObject

- (instancetype)initWithWindow:(NSWindow*)window delegate:(id<TorrentDropControllerDelegate>)delegate;
- (NSDragOperation)previewDrop:(NSPasteboard*)pasteboard;
- (void)hidePreview;
- (BOOL)performDrop:(NSPasteboard*)pasteboard;

@end
