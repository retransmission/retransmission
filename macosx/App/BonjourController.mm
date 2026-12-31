// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include "libtransmission/macros.h"

#import "BonjourController.h"

@import SystemConfiguration;

#include <arpa/inet.h>
#include <dns_sd.h>

@implementation BonjourController {
    DNSServiceRef _service;
}

static BonjourController* fDefaultController = nil;

+ (BonjourController*)defaultController
{
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        fDefaultController = [[BonjourController alloc] init];
    });

    return fDefaultController;
}

+ (BOOL)defaultControllerExists
{
    return fDefaultController != nil;
}

- (void)startWithPort:(int)port
{
    [self stop];

    if (port <= 0 || port > UINT16_MAX) {
        NSLog(@"Invalid Bonjour web interface port %d", port);
        return;
    }

    NSString* computerName = CFBridgingRelease(SCDynamicStoreCopyComputerName(nullptr, nullptr));
    NSString* serviceName = [NSString
        stringWithFormat:@TR_PROJ_APPNAME_TITLECASE " (%@ - %@)", NSUserName(), computerName ?: NSProcessInfo.processInfo.hostName];

    auto const onRegister =
        [](DNSServiceRef service, DNSServiceFlags, DNSServiceErrorType error, char const*, char const*, char const*, void* context) {
            BonjourController* controller = (__bridge BonjourController*)context;
            if (error != kDNSServiceErr_NoError && service == controller->_service) {
                NSLog(@"Bonjour web interface registration failed with error %d", error);
                [controller stop];
            }
        };

    // DNS-SD handles name collisions and the 63-byte UTF-8 limit.
    DNSServiceRef service = nullptr;
    auto error = DNSServiceRegister(
        &service,
        0,
        kDNSServiceInterfaceIndexAny,
        serviceName.UTF8String,
        "_http._tcp",
        nullptr,
        nullptr,
        htons(static_cast<uint16_t>(port)),
        0,
        nullptr,
        onRegister,
        (__bridge void*)self);
    if (error == kDNSServiceErr_NoError) {
        error = DNSServiceSetDispatchQueue(service, dispatch_get_main_queue());
        if (error == kDNSServiceErr_NoError) {
            _service = service;
            return;
        }
        DNSServiceRefDeallocate(service);
    }
    NSLog(@"Failed to publish the web interface on port %d with DNS-SD error %d", port, error);
}

- (void)stop
{
    if (_service != nullptr) {
        DNSServiceRefDeallocate(_service);
        _service = nullptr;
    }
}

- (void)dealloc
{
    [self stop];
}

@end
