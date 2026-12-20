// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

struct tr_session;
@class RpcController;
@class Torrent;

@protocol RpcControllerDelegate<NSObject>

- (void)rpcController:(RpcController*)controller didAddTorrent:(Torrent*)torrent;
- (void)rpcController:(RpcController*)controller removeTorrent:(Torrent*)torrent deleteData:(BOOL)deleteData;
- (void)rpcController:(RpcController*)controller didStartOrStopTorrent:(Torrent*)torrent;
- (void)rpcController:(RpcController*)controller didChangeTorrent:(Torrent*)torrent;
- (void)rpcController:(RpcController*)controller didMoveTorrent:(Torrent*)torrent;
- (void)rpcControllerDidUpdateQueue:(RpcController*)controller;
- (void)rpcControllerDidChangeSession:(RpcController*)controller;
- (void)rpcControllerDidRequestSessionClose:(RpcController*)controller;

@end

@interface RpcController : NSObject

- (instancetype)initWithLib:(tr_session*)lib
                   torrents:(NSMutableArray<Torrent*>*)torrents
                   delegate:(id<RpcControllerDelegate>)delegate;
- (void)invalidate;

@end
