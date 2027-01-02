// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;

#import "TorrentURLDownloader.h"

@interface TorrentURLDownloader ()<NSURLSessionDataDelegate, NSURLSessionDownloadDelegate>
@property(nonatomic, weak) id<TorrentURLDownloaderDelegate> delegate;
@property(nonatomic) NSURLSession* session;
@end

@implementation TorrentURLDownloader

- (instancetype)initWithDelegate:(id<TorrentURLDownloaderDelegate>)delegate
{
    if ((self = [super init])) {
        _delegate = delegate;
        NSURLSessionConfiguration* configuration = NSURLSessionConfiguration.defaultSessionConfiguration;
        configuration.requestCachePolicy = NSURLRequestReloadIgnoringLocalAndRemoteCacheData;
        _session = [NSURLSession sessionWithConfiguration:configuration delegate:self delegateQueue:nil];
    }
    return self;
}

- (void)stop
{
    self.delegate = nil;
    @synchronized(self) {
        [self.session invalidateAndCancel];
        self.session = nil;
    }
}

- (void)downloadURL:(NSURL*)url
{
    [self.session getAllTasksWithCompletionHandler:^(NSArray<__kindof NSURLSessionTask*>* _Nonnull tasks) {
        for (NSURLSessionTask* task in tasks) {
            if ([task.originalRequest.URL isEqual:url]) {
                NSLog(@"Already downloading %@", url);
                return;
            }
        }
        @synchronized(self) {
            [[self.session dataTaskWithURL:url] resume];
        }
    }];
}

#pragma mark - NSURLSessionDelegate

- (void)URLSession:(nonnull NSURLSession*)session
              dataTask:(nonnull NSURLSessionDataTask*)dataTask
    didReceiveResponse:(nonnull NSURLResponse*)response
     completionHandler:(nonnull void (^)(NSURLSessionResponseDisposition))completionHandler
{
    NSString* suggestedFilename = response.suggestedFilename;

    if ([suggestedFilename.pathExtension.lowercaseString isEqualToString:@"torrent"]) {
        completionHandler(NSURLSessionResponseBecomeDownload);
        return;
    }

    completionHandler(NSURLSessionResponseCancel);

    NSString* message = [NSString
        stringWithFormat:NSLocalizedString(@"It appears that the file \"%@\" from %@ is not a torrent file.", "Download not a torrent -> message"),
                         suggestedFilename,
                         dataTask.originalRequest.URL.absoluteString.stringByRemovingPercentEncoding];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self.delegate) {
            return;
        }
        NSAlert* alert = [[NSAlert alloc] init];
        [alert addButtonWithTitle:NSLocalizedString(@"OK", "Download not a torrent -> button")];
        alert.messageText = NSLocalizedString(@"Torrent download failed", "Download not a torrent -> title");
        alert.informativeText = message;

        NSWindow* mainWindow = NSApp.mainWindow ?: NSApp.keyWindow;
        if (mainWindow) {
            [alert beginSheetModalForWindow:mainWindow completionHandler:nil];
        } else {
            if (@available(macOS 14.0, *)) {
                [NSApp activate];
            } else {
                [NSApp activateIgnoringOtherApps:YES];
            }
            [alert runModal];
        }
    });
}

- (void)URLSession:(nonnull NSURLSession*)session
                 dataTask:(nonnull NSURLSessionDataTask*)dataTask
    didBecomeDownloadTask:(nonnull NSURLSessionDownloadTask*)downloadTask
{
    // Required delegate method to proceed with  NSURLSessionResponseBecomeDownload.
    // nothing to do
}

- (void)URLSession:(nonnull NSURLSession*)session
                 downloadTask:(nonnull NSURLSessionDownloadTask*)downloadTask
    didFinishDownloadingToURL:(nonnull NSURL*)location
{
    NSString* path = [NSTemporaryDirectory() stringByAppendingPathComponent:downloadTask.response.suggestedFilename.lastPathComponent];
    NSError* error;
    if (![NSFileManager.defaultManager moveItemAtPath:location.path toPath:path error:&error]) {
        [self URLSession:session task:downloadTask didCompleteWithError:error];
        return;
    }

    dispatch_async(dispatch_get_main_queue(), ^{
        [self.delegate openDownloadedTorrentAtPath:path];

        //delete the torrent file after opening
        [NSFileManager.defaultManager removeItemAtPath:path error:NULL];
    });
}

- (void)URLSession:(nonnull NSURLSession*)session
                    task:(nonnull NSURLSessionTask*)task
    didCompleteWithError:(nullable NSError*)error
{
    if (!error || error.code == NSURLErrorCancelled) {
        // no errors or we already displayed an alert
        return;
    }

    NSString* urlString = task.currentRequest.URL.absoluteString;
    if ([urlString rangeOfString:@"magnet:" options:(NSAnchoredSearch | NSCaseInsensitiveSearch)].location != NSNotFound) {
        // originalRequest was a redirect to a magnet
        dispatch_async(dispatch_get_main_queue(), ^{
            [self.delegate openMagnet:urlString];
        });
        return;
    }

    NSString* message = [NSString
        stringWithFormat:NSLocalizedString(@"The torrent could not be downloaded from %@: %@.", "Torrent download failed -> message"),
                         task.originalRequest.URL.absoluteString.stringByRemovingPercentEncoding,
                         error.localizedDescription];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self.delegate) {
            return;
        }
        NSAlert* alert = [[NSAlert alloc] init];
        [alert addButtonWithTitle:NSLocalizedString(@"OK", "Torrent download failed -> button")];
        alert.messageText = NSLocalizedString(@"Torrent download failed", "Torrent download error -> title");
        alert.informativeText = message;
        [alert runModal];
    });
}

@end
