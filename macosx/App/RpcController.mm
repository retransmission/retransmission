// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

#include <optional>

#include <libtransmission/transmission.h>
#include <libtransmission/string-utils.h>

#import "RpcController.h"
#import "Torrent.h"

@interface RpcController ()

@property(nonatomic, readonly) tr_session* fLib;
@property(nonatomic, readonly) NSMutableArray<Torrent*>* fTorrents;
@property(nonatomic, weak) id<RpcControllerDelegate> delegate;

@end

@implementation RpcController

- (instancetype)initWithLib:(tr_session*)lib
                   torrents:(NSMutableArray<Torrent*>*)torrents
                   delegate:(id<RpcControllerDelegate>)delegate
{
    if ((self = [super init])) {
        _fLib = lib;
        _fTorrents = torrents;
        _delegate = delegate;

        __weak RpcController* weakSelf = self;
        tr_sessionSetRPCCallback(lib, [weakSelf](tr_rpc_callback_type const type, std::optional<tr_torrent_id_t> const torrentId) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [weakSelf handleEvent:type forTorrentId:torrentId];
            });
            return TR_RPC_NOREMOVE; // The app confirms removal with the user.
        });
    }
    return self;
}

- (void)invalidate
{
    _fLib = nullptr;
}

- (void)handleEvent:(tr_rpc_callback_type)type forTorrentId:(std::optional<tr_torrent_id_t>)torrentId
{
    if (self.fLib == nullptr) {
        return; // A queued event can outlive the session.
    }

    switch (type) {
    case TR_RPC_TORRENT_ADDED:
        if (torrentId) {
            if (auto* const handle = tr_torrentFindFromId(self.fLib, *torrentId); handle != nullptr) {
                [self addTorrentWithStruct:handle];
            }
        }
        return;

    case TR_RPC_SESSION_QUEUE_POSITIONS_CHANGED:
        [self.delegate rpcControllerDidUpdateQueue:self];
        return;

    case TR_RPC_SESSION_CHANGED:
        [self.delegate rpcControllerDidChangeSession:self];
        return;

    case TR_RPC_SESSION_CLOSE:
        [self.delegate rpcControllerDidRequestSessionClose:self];
        return;

    default:
        break;
    }

    Torrent* torrent = torrentId ? [Torrent torrentForId:*torrentId inTorrents:self.fTorrents] : nil;
    if (!torrent) {
        NSLog(@"No torrent found matching the given torrent id from the RPC callback!");
        return;
    }

    switch (type) {
    case TR_RPC_TORRENT_STARTED:
    case TR_RPC_TORRENT_STOPPED:
        [self.delegate rpcController:self didStartOrStopTorrent:torrent];
        break;

    case TR_RPC_TORRENT_REMOVING:
    case TR_RPC_TORRENT_TRASHING:
        [self.delegate rpcController:self removeTorrent:torrent deleteData:type == TR_RPC_TORRENT_TRASHING];
        break;

    case TR_RPC_TORRENT_CHANGED:
        [self.delegate rpcController:self didChangeTorrent:torrent];
        break;

    case TR_RPC_TORRENT_MOVED:
        [self.delegate rpcController:self didMoveTorrent:torrent];
        break;

    default:
        NSAssert1(NO, @"Unknown RPC command received: %d", type);
    }
}

- (void)addTorrentWithStruct:(tr_torrent*)handle
{
    NSString* location = tr_strv_to_utf8_nsstring(tr_torrentGetDownloadDir(handle));
    Torrent* torrent = [[Torrent alloc] initWithTorrentStruct:handle location:location lib:self.fLib];
    [torrent applyGroupDownloadLocation];
    [self.fTorrents addObject:torrent];
    [self.delegate rpcController:self didAddTorrent:torrent];
}

@end
