// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSUInteger, PortStatus) { //
    PortStatusChecking,
    PortStatusOpen,
    PortStatusClosed,
    PortStatusError
};

@protocol PortCheckerDelegate;

struct tr_session;

@interface PortChecker : NSObject

@property(nonatomic, readonly) PortStatus status;

- (instancetype)initForSession:(struct tr_session*)session delay:(BOOL)delay withDelegate:(id<PortCheckerDelegate>)delegate;
- (void)cancelProbe;

@end

@protocol PortCheckerDelegate

- (void)portCheckerDidFinishProbing:(PortChecker*)portChecker;

@end

NS_ASSUME_NONNULL_END
