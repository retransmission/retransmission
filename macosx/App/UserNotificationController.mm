// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import AppKit;
@import UserNotifications;

#import "UserNotificationController.h"
#import "Torrent.h"

@interface UserNotificationController ()<UNUserNotificationCenterDelegate>
@property(nonatomic, weak) id<UserNotificationControllerDelegate> delegate;
@end

@implementation UserNotificationController

- (instancetype)initWithDelegate:(id<UserNotificationControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _delegate = delegate;
    }
    return self;
}

- (void)start
{
    UNUserNotificationCenter.currentNotificationCenter.delegate = self;
    UNNotificationAction* actionShow = [UNNotificationAction actionWithIdentifier:@"actionShow"
                                                                            title:NSLocalizedString(@"Show", "notification button")
                                                                          options:UNNotificationActionOptionForeground];
    UNNotificationCategory* categoryShow = [UNNotificationCategory categoryWithIdentifier:@"categoryShow" actions:@[ actionShow ]
                                                                        intentIdentifiers:@[]
                                                                                  options:UNNotificationCategoryOptionNone];
    [UNUserNotificationCenter.currentNotificationCenter setNotificationCategories:[NSSet setWithObject:categoryShow]];
    [UNUserNotificationCenter.currentNotificationCenter
        requestAuthorizationWithOptions:(UNAuthorizationOptionSound | UNAuthorizationOptionAlert | UNAuthorizationOptionBadge)
                      completionHandler:^(BOOL /*granted*/, NSError* _Nullable error) {
                          if (error.code > 0) {
                              NSLog(@"UserNotifications not configured: %@", error.localizedDescription);
                          }
                      }];
}

- (void)stop
{
    self.delegate = nil;
    UNUserNotificationCenter* center = UNUserNotificationCenter.currentNotificationCenter;
    if (center.delegate == self) {
        center.delegate = nil;
    }
}

- (void)deliver:(UNNotificationContent*)content identifier:(NSString*)identifier
{
    UNNotificationRequest* request = [UNNotificationRequest requestWithIdentifier:identifier content:content trigger:nil];
    [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:request withCompletionHandler:nil];
}

- (void)notifyTorrent:(Torrent*)torrent title:(NSString*)title prefix:(NSString*)prefix
{
    NSString* body = torrent.name;
    NSString* location = torrent.dataLocation;
    NSMutableDictionary* userInfo = [NSMutableDictionary dictionaryWithObject:torrent.hashString forKey:@"Hash"];
    if (location) {
        userInfo[@"Location"] = location;
    }

    NSString* identifier = [prefix stringByAppendingString:torrent.hashString];
    UNMutableNotificationContent* content = [UNMutableNotificationContent new];
    content.title = title;
    content.body = body;
    content.categoryIdentifier = @"categoryShow";
    content.userInfo = userInfo;
    [self deliver:content identifier:identifier];
}

- (void)notifyDownloadComplete:(Torrent*)torrent
{
    [self notifyTorrent:torrent title:NSLocalizedString(@"Download Complete", "notification title") prefix:@"Download Complete "];
}

- (void)notifySeedingComplete:(Torrent*)torrent
{
    [self notifyTorrent:torrent title:NSLocalizedString(@"Seeding Complete", "notification title") prefix:@"Seeding Complete "];
}

- (void)notifyAutoImport:(NSString*)file
{
    NSString* notificationTitle = NSLocalizedString(@"Torrent Added", "notification title");

    NSString* identifier = [@"Torrent File Auto Added " stringByAppendingString:file];
    UNMutableNotificationContent* content = [UNMutableNotificationContent new];
    content.title = notificationTitle;
    content.body = file;
    [self deliver:content identifier:identifier];
}

- (void)notifySpeedLimitChanged:(BOOL)isLimited
{
    NSString* title = isLimited ? NSLocalizedString(@"Alternative Speed Limits Enabled", "notification title") :
                                  NSLocalizedString(@"Alternative Speed Limits Disabled", "notification title");
    NSString* body = NSLocalizedString(@"Changed at a scheduled time", "notification description");

    NSString* identifier = @"Bandwidth settings changed";
    UNMutableNotificationContent* content = [UNMutableNotificationContent new];
    content.title = title;
    content.body = body;
    [self deliver:content identifier:identifier];
}

- (void)activateResponse:(UNNotificationResponse*)response
{
    NSDictionary* info = response.notification.request.content.userInfo;
    id<UserNotificationControllerDelegate> delegate = self.delegate;
    NSString* hash = info[@"Hash"];
    if (!delegate || !hash) {
        return;
    }
    Torrent* torrent = [delegate torrentForHash:hash];
    if ([response.actionIdentifier isEqualToString:UNNotificationDefaultActionIdentifier]) {
        if (torrent) {
            [delegate selectTorrentForNotification:torrent];
        }
    } else if ([response.actionIdentifier isEqualToString:@"actionShow"]) {
        NSString* location = torrent.dataLocation ?: info[@"Location"];
        if (location) {
            [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ [NSURL fileURLWithPath:location] ]];
        }
    }
}

#pragma mark - UNUserNotificationCenterDelegate

- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler
{
    completionHandler(-1);
}

- (void)userNotificationCenter:(UNUserNotificationCenter*)center
    didReceiveNotificationResponse:(UNNotificationResponse*)response
             withCompletionHandler:(void (^)(void))completionHandler
{
    dispatch_async(dispatch_get_main_queue(), ^{
        [self activateResponse:response];
        completionHandler();
    });
}

@end
