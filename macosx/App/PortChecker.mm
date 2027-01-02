// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <optional>
#include <string_view>
#include <utility>

#include <libtransmission/quark.h>
#include <libtransmission/rpcimpl.h>
#include <libtransmission/string-utils.h>
#include <libtransmission/variant.h>

#import "PortChecker.h"

static NSTimeInterval const kCheckFireInterval = 3.0;

static PortStatus statusFromResponse(tr_variant const& response)
{
    auto const* const map = response.get_if<tr_variant::Map>();
    if (map == nullptr) {
        return PortStatusError;
    }

    if (auto const* const result = map->find_if<tr_variant::Map>(TR_KEY_result)) {
        if (auto const isOpen = result->value_if<bool>(TR_KEY_port_is_open)) {
            return *isOpen ? PortStatusOpen : PortStatusClosed;
        }
    }

    if (auto const* const error = map->find_if<tr_variant::Map>(TR_KEY_error)) {
        auto message = error->value_if<std::string_view>(TR_KEY_message);
        if (auto const* const data = error->find_if<tr_variant::Map>(TR_KEY_data)) {
            if (auto const detail = data->value_if<std::string_view>(TR_KEY_error_string)) {
                message = detail;
            }
        }
        NSLog(@"Unable to get port status: %@", tr_strv_to_utf8_nsstring(message.value_or(std::string_view{})));
    }

    return PortStatusError;
}

@interface PortChecker ()

@property(nonatomic, weak) id<PortCheckerDelegate> fDelegate;
@property(nonatomic) PortStatus fStatus;

@property(nonatomic, readonly) tr_session* fHandle;
@property(nonatomic) BOOL fCancelled;

@property(nonatomic) NSTimer* fTimer;

@end

@implementation PortChecker

- (instancetype)initWithHandle:(tr_session*)handle delay:(BOOL)delay withDelegate:(id<PortCheckerDelegate>)delegate
{
    if ((self = [super init])) {
        _fHandle = handle;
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
    self.fCancelled = YES;

    [self.fTimer invalidate];
    self.fTimer = nil;
}

#pragma mark - Private

- (void)startProbe
{
    self.fTimer = nil;

    auto request = tr_variant::Map{ 3U };
    request.try_emplace(TR_KEY_jsonrpc, JsonRpc::Version);
    request.try_emplace(TR_KEY_method, tr_quark_get_string_view(TR_KEY_port_test));
    request.try_emplace(TR_KEY_id, 1);

    // The answer comes on the session's thread.
    __weak __auto_type weakSelf = self;
    tr_rpc_request_exec(self.fHandle, tr_variant{ std::move(request) }, [weakSelf](tr_variant&& response) {
        auto const status = statusFromResponse(response);
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf finishWithStatus:status];
        });
    });
}

- (void)finishWithStatus:(PortStatus)status
{
    if (self.fCancelled) {
        return;
    }

    self.fStatus = status;
    [self.fDelegate portCheckerDidFinishProbing:self];
}

@end
