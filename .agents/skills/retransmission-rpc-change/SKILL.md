---
name: retransmission-rpc-change
description: Implement or assess a Retransmission RPC field or method change across the wire contract, core dispatch, legacy compatibility and clients.
---

# Trace an RPC change

Start with the [RPC specification](../../../docs/rpc-spec.md). Identify the
method, direction, type, units, optionality and behavior when the field is
absent. Check which protocol versions the affected branches support.

- Trace request handling in [rpcimpl.cc](../../../libtransmission/rpcimpl.cc).
  For a new predefined key, keep quark.h and quark.cc in matching string
  order. Check existing aliases and legacy conversions before adding one.
- For a torrent_get field, test explicit field selection and both object
  and table results. Preserve column alignment for absent values.
  For a setter, test the observable value on readback and invalid input.
- Check [shared field sets](../../../libtransmission-app/torrent-keys.cc),
  model decoding, utils/remote.cc and web/src/remote.js. Only request
  frequently refreshed fields where needed. Consider a newer client talking
  to an older daemon. The native macOS app also reads the core directly.
- Update the specification and affected examples. Include configuration
  documentation only when persistent settings change.

Exercise [RPC tests](../../../tests/libtransmission/rpc-test.cc) for dispatch,
the server suite for HTTP behavior and the application RPC client suite for
decoding or negotiation. Check a real request and reply shape in the tests.
An in-process call bypasses the HTTP server.
