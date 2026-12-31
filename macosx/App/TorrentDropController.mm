// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/torrent-metainfo.h>

#import "TorrentDropController.h"
#import "DragOverlayWindow.h"
#import "NSStringAdditions.h"
#import "NSURLAdditions.h"

@interface TorrentDropController ()
@property(nonatomic, weak) NSWindow* window;
@property(nonatomic, weak) id<TorrentDropControllerDelegate> delegate;
@property(nonatomic) DragOverlayWindow* overlay;
@end

@implementation TorrentDropController

- (instancetype)initWithWindow:(NSWindow*)window delegate:(id<TorrentDropControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _window = window;
        _delegate = delegate;
    }
    return self;
}

- (DragOverlayWindow*)previewWindow
{
    if (!self.overlay) {
        self.overlay = [[DragOverlayWindow alloc] initForWindow:self.window];
    }
    return self.overlay;
}

- (NSDragOperation)previewDrop:(NSPasteboard*)pasteboard
{
    return [self handlePasteboard:pasteboard preview:YES] ? NSDragOperationCopy : NSDragOperationNone;
}

- (void)hidePreview
{
    [self.overlay fadeOut];
}

- (BOOL)performDrop:(NSPasteboard*)pasteboard
{
    [self hidePreview];
    return [self handlePasteboard:pasteboard preview:NO];
}

- (BOOL)handlePasteboard:(NSPasteboard*)pasteboard preview:(BOOL)preview
{
    if ([pasteboard.types containsObject:NSPasteboardTypeFileURL]) {
        NSArray<NSURL*>* files = [pasteboard readObjectsForClasses:@[ NSURL.class ]
                                                           options:@{ NSPasteboardURLReadingFileURLsOnlyKey : @YES }];
        return [self handleFiles:files preview:preview];
    }
    if ([pasteboard.types containsObject:NSPasteboardTypeURL]) {
        NSURL* url = [NSURL URLFromPasteboard:pasteboard];
        if (preview) {
            [self.previewWindow setURL:url.relativeString];
        } else if (url) {
            [self.delegate openURL:url.absoluteString];
        } else {
            return NO;
        }
        return YES;
    }
    return NO;
}

- (BOOL)handleFiles:(NSArray<NSURL*>*)files preview:(BOOL)preview
{
    if (files.count == 1 && !files.firstObject.isTorrentFile) {
        if (preview) {
            [self.previewWindow setFile:files.firstObject.lastPathComponent];
        } else {
            [self.delegate createTorrentForDroppedFile:files.firstObject];
        }
        return YES;
    }

    NSMutableArray<NSString*>* paths = [NSMutableArray arrayWithCapacity:files.count];
    uint64_t size = 0;
    NSUInteger fileCount = 0;
    NSString* name = nil;
    for (NSURL* file in files) {
        auto metainfo = tr_torrent_metainfo{};
        if (!file.isTorrentFile || !metainfo.parse_torrent_file(file.path.UTF8String)) {
            continue;
        }
        [paths addObject:file.path];
        if (preview) {
            size += metainfo.total_size();
            fileCount += metainfo.file_count();
            if (paths.count == 1) {
                name = fileCount == 1 ? [NSString convertedStringFromCString:metainfo.file_subpath(0).c_str()] :
                                        @(metainfo.name().c_str());
            }
        }
    }
    if (paths.count == 0) {
        return NO;
    }
    if (preview) {
        [self.previewWindow setTorrentCount:paths.count name:name fileCount:fileCount size:size];
    } else {
        [self.delegate openDroppedTorrentFiles:paths];
    }
    return YES;
}

@end
