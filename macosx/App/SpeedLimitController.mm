// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <libtransmission/transmission.h>

#import "SpeedLimitController.h"
#import "StatusBarController.h"
#import "UserNotificationController.h"

@interface SpeedLimitController ()
@property(nonatomic) tr_session* fLib;
@property(nonatomic, readonly) NSUserDefaults* fDefaults;
@property(nonatomic, readonly) UserNotificationController* fNotifications;
@end

@implementation SpeedLimitController

- (instancetype)initWithLib:(tr_session*)lib
                   defaults:(NSUserDefaults*)defaults
              notifications:(UserNotificationController*)notifications
{
    if ((self = [super init])) {
        _fLib = lib;
        _fDefaults = defaults;
        _fNotifications = notifications;
        __weak SpeedLimitController* weakSelf = self;
        tr_sessionSetAltSpeedFunc(lib, [weakSelf](bool active, bool by_user) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf speedLimitChanged:active byUser:by_user];
            });
        });
        if ([defaults boolForKey:@"SpeedLimitAuto"]) {
            [defaults setBool:tr_sessionUsesAltSpeed(lib) forKey:@"SpeedLimit"];
        }
    }
    return self;
}

- (void)invalidate
{
    _fLib = nullptr;
}

- (BOOL)enabled
{
    return [self.fDefaults boolForKey:@"SpeedLimit"];
}

- (void)toggle
{
    if (self.fLib) {
        [self.fDefaults setBool:!self.enabled forKey:@"SpeedLimit"];
        [self apply];
    }
}

- (void)apply
{
    if (self.fLib) {
        tr_sessionUseAltSpeed(self.fLib, self.enabled);
        [self.statusBar updateSpeedFieldsToolTips];
    }
}

- (void)speedLimitChanged:(BOOL)active byUser:(BOOL)byUser
{
    if (!self.fLib) {
        return;
    }
    [self.fDefaults setBool:active forKey:@"SpeedLimit"];
    [self.statusBar updateSpeedFieldsToolTips];
    if (!byUser) {
        [self.fNotifications notifySpeedLimitChanged:active];
    }
}

@end
