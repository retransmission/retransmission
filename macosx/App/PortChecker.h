// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

struct tr_session;

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSUInteger, PortStatus) { //
    PortStatusChecking,
    PortStatusOpen,
    PortStatusClosed,
    PortStatusError
};

@protocol PortCheckerDelegate;

// Asks the port check site whether the session's peer port is open, over the session's own network binding.
// Use it on the main thread only.
@interface PortChecker : NSObject

@property(nonatomic, readonly) PortStatus status;

- (instancetype)initWithHandle:(struct tr_session*)handle delay:(BOOL)delay withDelegate:(id<PortCheckerDelegate>)delegate;

// A cancelled probe never calls its delegate.
- (void)cancelProbe;

@end

@protocol PortCheckerDelegate

- (void)portCheckerDidFinishProbing:(PortChecker*)portChecker;

@end

NS_ASSUME_NONNULL_END
