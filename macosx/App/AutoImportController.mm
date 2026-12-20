// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import UserNotifications;

#include <fcntl.h>
#include <unistd.h>

#include <libtransmission/torrent-metainfo.h>

#import "AutoImportController.h"
#import "NSURLAdditions.h"

@interface AutoImportController ()

@property(nonatomic, readonly) NSUserDefaults* fDefaults;
@property(nonatomic, weak) id<AutoImportControllerDelegate> delegate;
@property(nonatomic) dispatch_source_t fAutoImportSource;
@property(nonatomic) NSMutableArray<NSString*>* fAutoImportedNames;
@property(nonatomic) NSTimer* fAutoImportTimer;

@end

@implementation AutoImportController

- (instancetype)initWithDefaults:(NSUserDefaults*)defaults delegate:(id<AutoImportControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _fDefaults = defaults;
        _delegate = delegate;
    }

    return self;
}

- (void)dealloc
{
    [_fAutoImportTimer invalidate];
    if (_fAutoImportSource != nil) {
        dispatch_source_cancel(_fAutoImportSource);
    }
}

- (void)start
{
    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    [nc addObserver:self selector:@selector(changeAutoImport:) name:@"AutoImportSettingChange" object:nil];
    [nc addObserver:self selector:@selector(beginCreateFile:) name:@"BeginCreateTorrentFile" object:nil];

    [self startAutoImportWatcher];
    [self handleAutoImportDirectoryChange];
}

- (nullable NSString*)autoImportPath
{
    if (![self.fDefaults boolForKey:@"AutoImport"]) {
        return nil;
    }

    NSString* path = [self.fDefaults stringForKey:@"AutoImportDirectory"];
    return path.length > 0 ? path.stringByExpandingTildeInPath : nil;
}

- (void)stopAutoImportWatcher
{
    if (self.fAutoImportSource != nil) {
        dispatch_source_cancel(self.fAutoImportSource);
        self.fAutoImportSource = nil;
    }
}

- (void)changeAutoImport:(NSNotification*)notification
{
    if (self.fAutoImportTimer.valid) {
        [self.fAutoImportTimer invalidate];
    }

    self.fAutoImportTimer = nil;
    self.fAutoImportedNames = nil;

    [self stopAutoImportWatcher];
    [self startAutoImportWatcher];

    [self handleAutoImportDirectoryChange];
}

/// Watches the folder now at the auto-import path.
/// Returns NO, keeping any current watcher, when no folder opens there.
- (BOOL)startAutoImportWatcher
{
    NSString* const autoImportPath = [self autoImportPath];
    if (autoImportPath == nil) {
        return NO;
    }

    int const fd = open(autoImportPath.fileSystemRepresentation, O_EVTONLY);
    if (fd < 0) {
        return NO;
    }

    [self stopAutoImportWatcher];
    dispatch_source_t const source = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_VNODE,
        fd,
        DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME,
        dispatch_get_main_queue());

    __weak __auto_type weakSelf = self;
    dispatch_source_set_event_handler(source, ^{
        __strong __auto_type strongSelf = weakSelf;
        if (strongSelf == nil) {
            return;
        }

        // folder moved or deleted: watch the folder now at the path, if any;
        // otherwise keep this source, so moving the folder back re-arms it
        unsigned long const flags = dispatch_source_get_data(source);
        if ((flags & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME)) != 0 && ![strongSelf startAutoImportWatcher]) {
            return;
        }

        [strongSelf handleAutoImportDirectoryChange];
    });

    dispatch_source_set_cancel_handler(source, ^{
        close(fd);
    });

    self.fAutoImportSource = source;
    dispatch_resume(source);

    return YES;
}

- (void)handleAutoImportDirectoryChange
{
    if ([self autoImportPath] == nil) {
        return;
    }

    if (self.fAutoImportTimer.valid) {
        [self.fAutoImportTimer invalidate];
    }

    // check again in 10 seconds in case torrent file wasn't complete
    __weak __auto_type weakSelf = self;
    self.fAutoImportTimer = [NSTimer scheduledTimerWithTimeInterval:10.0 repeats:NO block:^(NSTimer* _Nonnull) {
        [weakSelf checkAutoImportDirectoryAllowingRetry:NO];
    }];

    [self checkAutoImportDirectoryAllowingRetry:YES];
}

- (void)checkAutoImportDirectoryAllowingRetry:(BOOL)allowRetry
{
    NSString* path = [self autoImportPath];
    if (path == nil) {
        return;
    }

    NSArray<NSString*>* importedNames;
    if (!(importedNames = [NSFileManager.defaultManager contentsOfDirectoryAtPath:path error:NULL])) {
        return;
    }

    //only check files that have not been checked yet
    NSMutableArray* newNames = [importedNames mutableCopy];

    if (self.fAutoImportedNames) {
        [newNames removeObjectsInArray:self.fAutoImportedNames];
    } else {
        self.fAutoImportedNames = [[NSMutableArray alloc] init];
    }
    [self.fAutoImportedNames setArray:importedNames];

    for (NSString* file in newNames) {
        if ([file hasPrefix:@"."]) {
            continue;
        }

        NSString* fullFile = [path stringByAppendingPathComponent:file];

        if (![NSURL fileURLWithPath:fullFile].isTorrentFile) {
            continue;
        }

        NSDictionary<NSFileAttributeKey, id>* fileAttributes = [NSFileManager.defaultManager attributesOfItemAtPath:fullFile
                                                                                                              error:nil];
        if (fileAttributes.fileSize == 0) {
            // Workaround for Firefox downloads happening in two steps: first time being an empty file
            [self.fAutoImportedNames removeObject:file];
            continue;
        }

        auto metainfo = tr_torrent_metainfo{};
        if (!metainfo.parse_torrent_file(fullFile.UTF8String)) {
            // A download can already contain data when the folder watcher fires.
            if (allowRetry) {
                [self.fAutoImportedNames removeObject:file];
            }
            continue;
        }

        [self.delegate autoImportController:self openTorrentFile:fullFile];

        NSString* notificationTitle = NSLocalizedString(@"Torrent Added", "notification title");

        NSString* identifier = [@"Torrent File Auto Added " stringByAppendingString:file];
        UNMutableNotificationContent* content = [UNMutableNotificationContent new];
        content.title = notificationTitle;
        content.body = file;

        UNNotificationRequest* request = [UNNotificationRequest requestWithIdentifier:identifier content:content trigger:nil];
        [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:request withCompletionHandler:nil];
    }
}

- (void)beginCreateFile:(NSNotification*)notification
{
    NSString* path = [self autoImportPath];
    if (path == nil) {
        return;
    }

    NSString* location = ((NSURL*)notification.object).path;

    if (location && [location.stringByDeletingLastPathComponent.stringByExpandingTildeInPath isEqualToString:path]) {
        [self.fAutoImportedNames addObject:location.lastPathComponent];
    }
}

@end
