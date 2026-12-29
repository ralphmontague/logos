# HRPC

HRPC is Logos's bidirectional, Hest RPC and streaming protocol. It is the planned universal transport in [LCM](../lcm/README.md) — host↔guest, intra-die, cross-die, cross-machine — and, in the near term, the connective tissue between Logos and C++ components inside the project.

This document describes what is in place today.

## Status

- **C++ implementation** — present and load-bearing. Lives in [src/hrpc/](../../src/hrpc) and [include/logos/hrpc/](../../include/logos/hrpc). Used for Logos↔C++ component communication and as the reference for the wire format.
- **Logos implementation** — not yet. Planned alongside the broader LCM toolchain.
- **Hardware HRPC** — long-term target, see [LCM](../lcm/README.md). Not in scope for this document.

The C++ side currently runs on Logos's green-fiber reactor (`logos::reactor::TcpSocket`, `Channel`, `Mutex`, `ConditionVariable`). That coupling is going to change — see [Repository Split](#repository-split) below.

## What HRPC Is

HRPC is conceptually similar to gRPC: a typed RPC protocol with unary calls, streaming in either or both directions, and IDL-driven codegen. The differences are deliberate:

- **Writ is the payload format**, not protobuf. Requests, responses, and stream messages are Writ documents — the same in-memory shape used everywhere else in Logos. No serialise/deserialise step at the API boundary; on a shared-memory transport, payloads are zero-copy.
- **No HTTP/2.** Framing is a fixed 16-byte header followed by a Writ blob; one TCP connection multiplexes all calls.
- **Designed for direct hardware implementation.** The wire shape and message-type set are kept small and regular so HRPC can be implemented in HDL without sweating an HTTP/2 stack. Today only the software path is realised.

The wire is Memoria's HRPC **protocol version 2** ([Memoria](https://github.com/victor-smirnov/memoria): `docs/hrpc-transport.md`, and `docs/hrpc-quic.md`, "On TCP since step 1" and "Calls in flight on TCP"). Memoria is the original venue for the protocol and the other implementer. [src/hrpc/exerciser_v2.cpp](../../src/hrpc/exerciser_v2.cpp) checks this side against a raw peer whose frames are built by hand from Memoria's description.

## Wire Format (Summary)

Every message is a `MessageHeader` (16 bytes, little-endian), the optional fields its `bits` name, and a document image.

```
+--------+--------+----------------+-----------------------------+----------------+
| size   | bits   | call_id (u64)  | optional fields, in order:  | document image |
| (u32)  | (u32)  |                | session 32, endpoint 32,    |                |
|        |        |                | shard 8, credit 8           |                |
+--------+--------+----------------+-----------------------------+----------------+
```

`bits`: message type in bits 0-5, a durability bit 6 and an ordering bit 7 (both 0 here), the channel code in bits 8-23, the optional fields present in bits 24-27 (`1` session ID, `2` endpoint ID, `4` shard ID, `8` credit), extra data in bits 28-31 (0 here). `size` counts the whole message. The image is a compactified Writ document read in place (`check_image`, then `WritCtr::from_buffer`), not the tree codec; a message with no document ends at its optional fields.

| Code | Type | Sent by |
|------|------|---------|
| 0 | `SessionStart` | both; `call_id` carries the protocol version, 2 |
| 1 | `SessionClose` | both |
| 2 | `Call` | the call side; carries the endpoint ID field |
| 3 | `Return` | the context (handler) side |
| 4 | `CallChannelMessage` | the call side (the handler's input channels) |
| 5 | `ContextChannelMessage` | the context side (the handler's output channels) |
| 6 | `CallCloseOutput` | the call side: a channel it writes (the handler's input) ends. Memoria's CALL_CLOSE_INPUT_CHANNEL: Memoria names the receiver's channel |
| 7 | `ContextCloseOutput` | the context side: a channel it writes (the handler's output) ends. Memoria's CONTEXT_CLOSE_INPUT_CHANNEL |
| 8 | `CallCloseInput` | the call side: it reads no more of the handler's output channel. Memoria's CALL_CLOSE_OUTPUT_CHANNEL |
| 9 | `ContextCloseInput` | the context side: it reads no more of the handler's input channel. Memoria's CONTEXT_CLOSE_OUTPUT_CHANNEL |
| 10 | `CallChannelCredit` | the call side credits an output channel |
| 11 | `ContextChannelCredit` | the context side credits an input channel |
| 12 | `CancelCall` | the call side |
| 13 | `SessionDrain` | sent only to a peer that announced it (feature bit 1); never sent here |

A type of 14 or more, a credit field on a type other than 10/11 or a credit type without it, or anything but `SessionStart` first, is a parse error: the session ends.

Authoritative sources: [common.hpp](../../include/logos/hrpc/common.hpp), [schema.hpp](../../include/logos/hrpc/schema.hpp).

### Session start

The client sends its `SessionStart` first; the server answers with its own. A version other than 2 is refused: the server still answers with its start (so the peer learns the version), then closes; either side then fails with `unsupported`. The document is a record (tiny map) of `ConnectionMetadata`:

| Key | Field | |
|-----|-------|---|
| 1 | `channel_buffer_size` | this side's receive window per channel, bytes; required; default here 1 MiB (Memoria's: 64 KiB) |
| 2 | `features` | feature bits; 0 here |
| 3 | `max_concurrent_calls` | calls this side runs at once; default 100, 0 or absent = no limit |
| 4 | schemas | Logos: the IDL schema digests (reserved for Logos by Memoria) |
| 5 | refused | Logos: the reason a session was refused (reserved likewise) |

### Flow control

Each channel has a window: the smaller `channel_buffer_size` of the two sides. Bytes are whole framed messages, header included.

- The sender may start a message while what it has sent less what it was credited is below the window; then it waits. A message that starts below the window goes whole, so up to window − 1 + one message may be in flight.
- The receiver credits what its reader has *consumed* (popped), as an absolute total: a 24-byte message (`CallChannelCredit` or `ContextChannelCredit`, optional field `8`, no document), once the unreported consumption reaches half the window.
- A message that starts at or past the window, or a credit that goes back or past the bytes sent, is a parse error.

### Byte streams

A stream of bytes is a channel of `&[u8]` (`In<&[u8]>`, `Out<&[u8]>` in an interface): each message a document whose data is a `u8` typed array (Writ `ARRAY_U8`, 2101). There is no raw mode and no layer above it; the application joins the chunks. The convention: chunk boundaries carry no meaning, a chunk is never empty, the channel's close ends the stream.

Measured (loopback, one reactor, 64 KiB chunks): 1950 MiB/s in a 64 KiB window, 3350 MiB/s in 4 MiB, against 4140 MiB/s of raw TCP. The window, not the document, is what costs: 104 bytes of header and image a message (0.16 % at 64 KiB), and in a profile 78 % of the time is the kernel's copy, 13 % `memmove`. Hence the default window of 1 MiB.

### Calls in flight

A side with `max_concurrent_calls` *N* runs at most *N* handlers at once. When a CALL arrives at the limit, the reader keeps it and stops reading until a handler ends; the peer's calls wait in TCP. A handler's slot frees when it returns and its output channels are closed, before its `Return` goes out. The calling side waits too: `call_async` does not send past the peer's announced limit.

### Errors

An error `Response` is a record: `STATUS_CODE` 1 (error), and `ERROR` 3, a record of `TYPE` 1 (`ErrorType`: Memoria 0, HRPC 1, Boost 2, C++ std 3, C++ system 4, unknown 5), `DESCRIPTION` 2 and, for an HRPC error, `CODE` 3 (`HrpcErrors`: invalid endpoint 0, other 1, refused 2, limit 3, denied 4, changed 5). Invalid endpoint, refused, limit, denied and changed say the call was **not run**, so a caller may try it again; other is any other failure, after the handler ran included. A CALL to an endpoint nobody registered answers HRPC / invalid endpoint. A handler's response that cannot be sent (no document, nested too deep, too large) is answered HRPC / other with a description in its place: the caller never waits for a RETURN that does not come.

### Request metadata

A `Request`'s field 4, `METADATA`, is a record of what the caller tells of itself (`CallerInfo`, Memoria's), every field optional: 1 `action` (a string, the same for all tries of one thing), 2 `timeout_ms` (till the caller gives up), 3 `user` (a string: who it says it is), 4 `digest` (a `u8` array of 32: the SHA-256 of the interface description its command was made by). `CallerInfo::put_into(rq)` writes it, `CallerInfo::of(rq)` reads it; a field of another kind reads as absent. Denied answers a caller that may not make the call; changed, only a caller that sent a digest, when the interface is another one. The endpoint ID field 4 of Memoria's record is left out: a name-derived ID is not a valid Memoria UID256.

### Limits

A message larger than `max_message_bytes` (default 64 MiB, at most 256 MiB) ends the session. A document's values may be nested 4096 deep (`MAX_DOCUMENT_DEPTH`, Memoria's `hrpc-transport.md`): a deeper one does not go (the session packs with `CompactifyOpts::max_depth`, so `call_async` and `push` return `too_deep` to the sender, the session goes on), and a peer's deeper image fails `check_image` with `ImageCheckOpts::max_depth` (parse error). A document may be at most max(2^24, its image's bytes) values as a tree, with no cycle (`MAX_DOCUMENT_VALUES`, agreed with Memoria 2026-12-29): a walk as a tree (stringify, hash, equal) visits a shared object at each reach, so a few KiB with sharing could be 2^40 values. The count is `ImageCheckOpts::max_nodes`, one pass over the image, each object once; a peer's image past it, or with a cycle, is a parse error; the sender counts only a copy that reached an object twice (`CompactifyOpts::reached_twice`: a tree is within it by its size, a value an 8-byte slot) and returns `too_many_values`, the session goes on. Writ's walks go on a stack in the heap below their first levels (ADR 0062 U22), so a peer's depth costs heap within a limit in bytes, not the fiber's stack. Fiber stacks are still 16 MiB, as Memoria's. Session sockets set `TCP_NODELAY`: HRPC writes small messages back to back, and with Nagle's algorithm a CALL waited for the ACK of the one before it, which the peer sent only with a `Return`.

## Endpoint Identification

Endpoints are addressed by 256-bit `EndpointID`s. Two construction paths:

- **Random** — `make_random_endpoint_id()` for ephemeral or generated endpoints.
- **Deterministic from a name** — `endpoint_id_from_name("package.Service/method")` derives the ID via FNV-1a with four independent seeds. Both ends compute the same ID from the same name; this is what `hrpc_gen` emits.

256 bits is large enough to avoid collision pressure under random IDs and large enough to absorb a name-derived hash without coordination.

## Session Model

A `Session` wraps one connection (today: one `TcpSocket`) in full-duplex mode. Either side can issue calls; client/server is purely a handshake role. Session lifecycle:

1. `Session::start()` — exchange `SESSION_START` messages, negotiate parameters.
2. `Session::run()` — driven from a dedicated fiber, processes inbound messages and dispatches them to either pending client-side calls (`pending_calls_`) or active server-side contexts (`contexts_`).
3. `Session::call()` / `call_async()` — issue an RPC. Returns a `Response` (sync) or a `Call` handle (async, with `wait()` / streaming methods).
4. `Session::close()` — sends `SESSION_CLOSE`, marks the session closed.

Call IDs are assigned per-side: client uses even IDs, server uses odd IDs, both increment by 2. Disjoint by construction, no central coordination.

Server-side handlers register with the session's `EndpointRegistry`. A handler is a `std::move_only_function<Response(Context&)>`. The handler can block on the reactor (e.g. `ctx.pop()` to read from an input stream, `ctx.push(...)` to send on an output stream, or even reach into the same session and issue further calls).

Authoritative sources: [session.hpp](../../include/logos/hrpc/session.hpp), [context.hpp](../../include/logos/hrpc/context.hpp), [endpoint.hpp](../../include/logos/hrpc/endpoint.hpp).

## Streaming Model

A call has *N* input channels (client → server) and *M* output channels (server → client), each addressed by a 16-bit `channel_code`. Both `N` and `M` may be zero. This generalises the four gRPC variants (unary, server-stream, client-stream, bidi) to arbitrary in/out fan-out per call.

- Server reads from an input channel via `Context::pop(msg, code)` — fiber-blocking.
- Server writes to an output channel via `Context::push(msg, code)` — sends a `ContextChannelMessage` over the wire immediately.
- Client mirror: `Call::push(msg, code)` writes a `CallChannelMessage`; `Call::pop(msg, code)` reads from a `ContextChannelMessage`-fed channel.
- End-of-stream is signalled by an explicit `*CloseOutput` message; `pop` returns `false` when a sentinel arrives.

Flow control is per channel, by credit: see [Flow control](#flow-control). `pop` credits the bytes it consumes; `push` waits while the window is full.

## IDL and Code Generation

Service interfaces are defined in `.hrpc` files — a small protobuf-like IDL.

```hrpc
package echo;

message PingRequest {
    required string name  = 1;
    optional uint32 count = 2;
}

message PingResponse {
    required string greeting = 1;
    required uint32 counter  = 2;
}

service Echo {
    rpc ping(PingRequest)         returns (PingResponse);          // unary
    rpc upload(stream Chunk)      returns (UploadResult);          // client-stream
    rpc subscribe(PingRequest)    returns (stream ChatMessage);    // server-stream
    rpc chat(stream ChatMessage)  returns (stream ChatMessage);    // bidi
}
```

Supported types: `string`, `bytes`, the integer/float scalars, `bool`, `repeated T`, `map<K,V>`, nested messages, `enum`, `oneof`. The grammar is in [tools/peg_gen/grammars/hrpc.peg](../../tools/peg_gen/grammars/hrpc.peg). Worked example: [tools/hrpc_gen/examples/echo.hrpc](../../tools/hrpc_gen/examples/echo.hrpc).

`hrpc_gen` generates client and server stubs from a `.hrpc` file. The generated code derives endpoint IDs from `"package.Service/method"`, so client and server agree on IDs without out-of-band setup.

## Repository Split

Today HRPC's C++ implementation depends on Logos's green-fiber reactor (`logos::reactor::TcpSocket`, `Channel`, etc.). That coupling is **not** the long-term shape:

- **The reactor is moving out of this repository.** The Logos reactor is a C++ component that does not need to ship in lock-step with the Logos compiler and standard library; it is going to its own repository.
- **The HRPC C++ stack will follow ordinary C++ infrastructure** — OS threads, C++20/26 coroutines, and either Boost.Asio or raw sockets — rather than continuing to ride on the Logos reactor. The Logos compiler is built on threads + coroutines for its own reasons (see memory: `project_compiler_threads_no_fibers`); HRPC-in-C++ will follow the same approach.
- **Logos-side green fibers stay in Logos.** When a Logos implementation of HRPC lands, *that* one will use Logos green fibers, because that is how Logos programs do concurrency.

The wire format does not change across this split. A Logos client can talk to a C++ server (or the other way around) regardless of which side's runtime is fibers or threads.

## Roadmap

- **Logos-side implementation.** Mirror the C++ surface (`Session`, `Context`, `Call`, `EndpointRegistry`) in Logos, on top of Logos green fibers and Hest-native channels. Codegen path through `hrpc_gen` to Logos stubs.
- **Decouple from the Logos reactor.** Port the C++ implementation off `logos::reactor::*` to threads + coroutines (Boost.Asio or sockets); migrate the reactor itself out of this repository.
- **Transports beyond TCP.** Shared-memory rings (intra-host), read-only mmap zones, eventual hardware transports for LCM. The wire format is transport-agnostic; only the byte mover changes.
- **Byte streams.** Channels of raw bytes beside the document channels (a feature bit, a per-message mark), to be designed with Memoria after measuring `ARRAY_U8` documents.
- **Schema evolution.** Versioning rules, additive vs. breaking change semantics, on-the-wire negotiation during `SESSION_START`.
- **Hardware HRPC.** Long-term — IDL → IP generation, see [LCM](../lcm/README.md).
