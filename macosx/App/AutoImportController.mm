// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import UserNotifications;

#include <fcntl.h>
#include <unistd.h>

#include <libtransmission/torrent-metainfo.h>

#import "AutoImportController.h"
#import "NSURLAdditions.h"

static void* const kAutoImportKVOContext = (void*)&kAutoImportKVOContext;

@interface AutoImportController ()

@property(nonatomic, readonly) NSUserDefaults* fDefaults;
@property(nonatomic, weak) id<AutoImportControllerDelegate> delegate;
@property(nonatomic) dispatch_source_t fAutoImportSource;
@property(nonatomic) NSMutableSet<NSString*>* fAutoImportedNames;
@property(nonatomic) NSTimer* fAutoImportTimer;
@property(nonatomic, readonly) NSMutableDictionary<NSString*, NSDate*>* fRetryDates;
@property(nonatomic) BOOL fObservingDefaults;
@property(nonatomic) BOOL fPendingChangeAutoImport;

@end

@implementation AutoImportController

- (instancetype)initWithDefaults:(NSUserDefaults*)defaults delegate:(id<AutoImportControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _fDefaults = defaults;
        _delegate = delegate;
        _fRetryDates = [NSMutableDictionary dictionary];
    }

    return self;
}

- (void)dealloc
{
    if (_fObservingDefaults) {
        for (NSString* key in [self observedDefaultsKeys]) {
            [_fDefaults removeObserver:self forKeyPath:key context:kAutoImportKVOContext];
        }
    }

    [_fAutoImportTimer invalidate];
    if (_fAutoImportSource != nil) {
        dispatch_source_cancel(_fAutoImportSource);
    }
}

- (NSArray<NSString*>*)observedDefaultsKeys
{
    return @[ @"AutoImport", @"AutoImportDirectory" ];
}

- (void)observeValueForKeyPath:(NSString*)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id>*)change
                       context:(void*)context
{
    if (context != kAutoImportKVOContext) {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
        return;
    }

    __weak __auto_type weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        __strong __auto_type strongSelf = weakSelf;
        if (strongSelf == nil || strongSelf.fPendingChangeAutoImport) {
            return;
        }

        strongSelf.fPendingChangeAutoImport = YES;
        dispatch_async(dispatch_get_main_queue(), ^{
            __strong __auto_type innerSelf = weakSelf;
            if (innerSelf == nil) {
                return;
            }
            innerSelf.fPendingChangeAutoImport = NO;
            [innerSelf changeAutoImport];
        });
    });
}

- (void)start
{
    if (!self.fObservingDefaults) {
        for (NSString* key in [self observedDefaultsKeys]) {
            [self.fDefaults addObserver:self forKeyPath:key options:NSKeyValueObservingOptionNew context:kAutoImportKVOContext];
        }
        self.fObservingDefaults = YES;
    }

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(beginCreateFile:) name:@"BeginCreateTorrentFile"
                                             object:nil];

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

- (void)changeAutoImport
{
    if (self.fAutoImportTimer.valid) {
        [self.fAutoImportTimer invalidate];
    }

    self.fAutoImportTimer = nil;
    [self.fRetryDates removeAllObjects];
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
    NSString* path = [self autoImportPath];
    if (path == nil) {
        return;
    }

    NSArray<NSString*>* importedNames;
    if (!(importedNames = [NSFileManager.defaultManager contentsOfDirectoryAtPath:path error:NULL])) {
        return;
    }

    NSSet<NSString*>* previousNames = self.fAutoImportedNames;
    self.fAutoImportedNames = [NSMutableSet setWithArray:importedNames];
    for (NSString* file in self.fRetryDates.allKeys) {
        if (![self.fAutoImportedNames containsObject:file]) {
            [self.fRetryDates removeObjectForKey:file];
        }
    }

    for (NSString* file in importedNames) {
        // Folder activity must not postpone a file's retry or trigger extra parses.
        NSDate* retryDate = self.fRetryDates[file];
        if (retryDate) {
            if (retryDate.timeIntervalSinceNow > 0) {
                continue;
            }
            [self.fRetryDates removeObjectForKey:file];
        } else if ([previousNames containsObject:file]) {
            continue;
        }

        if ([file hasPrefix:@"."]) {
            continue;
        }

        NSString* fullFile = [path stringByAppendingPathComponent:file];

        if (![NSURL fileURLWithPath:fullFile].isTorrentFile) {
            continue;
        }

        NSDictionary<NSFileAttributeKey, id>* fileAttributes = [NSFileManager.defaultManager attributesOfItemAtPath:fullFile
                                                                                                              error:nil];
        auto metainfo = tr_torrent_metainfo{};
        if (fileAttributes.fileSize == 0 || !metainfo.parse_torrent_file(fullFile.UTF8String)) {
            if (!retryDate) {
                self.fRetryDates[file] = [NSDate dateWithTimeIntervalSinceNow:10.0];
            } else if (fileAttributes.fileSize == 0) {
                // Firefox can leave an empty placeholder until the download finishes.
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

    [self.fAutoImportTimer invalidate];
    NSDate* nextRetry = [self.fRetryDates.allValues valueForKeyPath:@"@min.self"];
    if (nextRetry) {
        __weak __auto_type weakSelf = self;
        self.fAutoImportTimer = [NSTimer scheduledTimerWithTimeInterval:nextRetry.timeIntervalSinceNow repeats:NO
                                                                  block:^(NSTimer* _Nonnull) {
                                                                      [weakSelf handleAutoImportDirectoryChange];
                                                                  }];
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
        [self.fRetryDates removeObjectForKey:location.lastPathComponent];
        [self.fAutoImportedNames addObject:location.lastPathComponent];
    }
}

@end
