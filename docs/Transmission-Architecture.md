# Retransmission architecture

A session in [libtransmission](../libtransmission/) owns the torrents
and coordinates peer connections, tracker requests and disk I/O.
To trace an operation, first identify the process running the session.
It determines where downloads live and which process must stay running.

## Who owns the session?

| Client | Where the session runs | How the client controls it |
| --- | --- | --- |
| [Native macOS app](../macosx/README.md) | Inside the app | Direct calls to the core |
| [GTK](../gtk/) and [Qt](../qt/) in embedded mode | Inside the app | In-process RPC through the shared application layer |
| GTK and Qt in remote mode | In the selected server process | RPC over HTTP |
| [Web client](../web/src/remote.js) and [retransmission-remote](../utils/remote.cc) | In the selected server process | RPC over HTTP |

The [daemon](../daemon/daemon.cc) runs a session without a desktop UI.
An app with an embedded session can also serve RPC clients when remote
access is enabled. A browser on the same machine still uses HTTP.
Closing the browser leaves the session running.

## Trace a torrent list request

Consider a GTK window showing torrents from a daemon.

1. The [shared application layer](architecture/application-layer.md)
   selects the fields and torrent IDs for a `torrent_get` request.
2. The daemon's [HTTP server](../libtransmission/rpc-server.cc) receives
   the request and hands it to the [RPC dispatcher](../libtransmission/rpcimpl.cc).
3. The `torrentGet` handler reads the requested data from the daemon's
   session. GTK receives a reply and updates its local model.

In embedded mode, GTK calls the same RPC implementation in process.
If a field is wrong in both modes, check the requested fields and the
handler. If only remote mode fails, also check the endpoint, HTTP
response and server version. The native macOS torrent list has its own
[statistics refresh path](../macosx/README.md#follow-a-ui-update).

## Where to make a change

- **Transfer behavior** — Start in [the session](../libtransmission/session.cc)
  or [torrent implementation](../libtransmission/torrent.cc). A core
  change can affect every client.
- **RPC contract** — Update the [protocol specification](rpc-spec.md)
  and [RPC tests](../tests/libtransmission/rpc-test.cc) alongside the
  implementation. Check callers that select fields explicitly.
- **Presentation** — Keep shared GTK and Qt model behavior in
  [libtransmission-app](../libtransmission-app/). Put toolkit-specific
  interactions in the corresponding client.
- **Web interface** — Edit [web sources](../web/src/) and follow the
  [web build guide](../web/README.md) for the generated bundle.

[Run tests locally](development/testing.md) and
[check which jobs CI selected](maintainers/ci.md) for the affected components.
