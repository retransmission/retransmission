// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <optional>
#include <string_view>

#include "libtransmission/quark.h"
#include "libtransmission/rpcimpl.h"
#include "libtransmission/variant.h"

#import "PortChecker.h"

static NSTimeInterval const kCheckFireInterval = 3.0;

@interface PortChecker ()

@property(nonatomic, weak) id<PortCheckerDelegate> fDelegate;
@property(nonatomic) PortStatus fStatus;

@property(nonatomic) tr_session* fSession;

@property(nonatomic) NSTimer* fTimer;

@end

@implementation PortChecker

- (instancetype)initForSession:(tr_session*)session delay:(BOOL)delay withDelegate:(id<PortCheckerDelegate>)delegate
{
    if ((self = [super init])) {
        _fSession = session;
        _fDelegate = delegate;

        _fStatus = PortStatusChecking;

        __weak __auto_type weakSelf = self;
        _fTimer = [NSTimer scheduledTimerWithTimeInterval:kCheckFireInterval repeats:NO block:^(NSTimer* _Nonnull) {
            [weakSelf startProbe];
        }];

        if (!delay) {
            [_fTimer fire];
        }
    }

    return self;
}

- (void)dealloc
{
    [self cancelProbe];
}

- (PortStatus)status
{
    return self.fStatus;
}

- (void)cancelProbe
{
    [self.fTimer invalidate];
    self.fTimer = nil;
}

#pragma mark - Private

// The session asks, so that the probe leaves through its interface binding.
- (void)startProbe
{
    self.fTimer = nil;

    __weak __auto_type weakSelf = self;
    auto const request = std::string_view{ R"({"jsonrpc":"2.0","method":"port_test","id":1})" };
    tr_rpc_request_exec(self.fSession, request, [weakSelf](tr_variant&& response) {
        auto is_open = std::optional<bool>{};
        if (auto const* const map = response.get_if<tr_variant::Map>(); map != nullptr) {
            if (auto const* const result = map->find_if<tr_variant::Map>(TR_KEY_result); result != nullptr) {
                is_open = result->value_if<bool>(TR_KEY_port_is_open);
            }
        }

        if (!is_open) {
            NSLog(@"Unable to get port status");
        }
        [weakSelf callBackWithStatus:!is_open ? PortStatusError : *is_open ? PortStatusOpen : PortStatusClosed];
    });
}

- (void)callBackWithStatus:(PortStatus)status
{
    self.fStatus = status;

    __auto_type delegate = self.fDelegate;
    dispatch_async(dispatch_get_main_queue(), ^{
        [delegate portCheckerDidFinishProbing:self];
    });
}

@end
