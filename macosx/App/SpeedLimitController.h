// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

struct tr_session;
@class StatusBarController;
@class UserNotificationController;

@interface SpeedLimitController : NSObject

@property(nonatomic, weak) StatusBarController* statusBar;
@property(nonatomic, readonly) BOOL enabled;

- (instancetype)initWithLib:(tr_session*)lib
                   defaults:(NSUserDefaults*)defaults
              notifications:(UserNotificationController*)notifications;
- (void)toggle;
- (void)apply;
- (void)invalidate;

@end
