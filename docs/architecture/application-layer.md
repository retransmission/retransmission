# The GTK and Qt application layer

[libtransmission-app](../../libtransmission-app/) holds the session and
torrent models shared by GTK and Qt. Put a rule here when both clients
should apply it to the same data. Keep widget layout, bindings and native
events in the client. A rule that must hold for every RPC caller belongs
in the core.

## Where a request goes

[Session::start](../../libtransmission-app/session.cc) chooses the source
from preferences. Both paths use [RpcClient](../../libtransmission-app/rpc-client.cc).

| Source | Request path | What happens on stop |
| --- | --- | --- |
| Embedded | The client creates a local core session and dispatches RPC calls in process. | The client saves preferences and closes the local session. |
| Remote | The client sends HTTP requests to the configured endpoint. | The client disconnects. The remote session continues running. |

A remote torrent's path belongs to the machine running the session.
A local filesystem check cannot establish whether that file exists there.

## Trace a missing torrent update

1. Check [SessionPoller](../../libtransmission-app/session-poller.h).
   Most ticks request recently active torrents. A periodic full list
   catches missed removals and changes such as tracker errors.
2. Check [the requested fields](../../libtransmission-app/torrent-keys.cc).
   In `Session::fetch_torrents`, the key set chooses the columns of the
   `torrent_get` table. The scope chooses the rows.
3. Check [TorrentList](../../libtransmission-app/torrent-list.cc).
   A missing row in a partial reply does not imply removal. A response
   sent before a list reset can refer to an earlier generation of IDs.
4. If the model is correct, inspect the affected toolkit's view and
   signal connections. Compare the other client with the same session.

## Deliver replies on the UI thread

The client supplies a [Toolkit](../../libtransmission-app/toolkit.h) that
outlives its session. Its `run_on_ui_thread` queues work even when called
from the UI thread. See the [GTK](../../gtk/Toolkit.cc) and
[Qt](../../qt/Toolkit.cc) implementations.

A request can finish after a source switch or after client destruction.
`RpcClient::stop` invalidates outstanding requests. Its UI dispatch gate
also checks the client's lifetime before delivering queued callbacks.

Use the [poller tests](../../tests/libtransmission-app/session-poller-test.cc)
for refresh timing and the [RPC client tests](../../tests/libtransmission-app/rpc-client-test.cc)
for reply handling. The [local testing guide](../development/testing.md)
shows how to run a single suite.
