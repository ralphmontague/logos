# Interop: a Logos interface over HRPC, as Memoria calls one

Two programs for checking Logos against another implementation of the same protocol (Memoria's msqld). They use the binding of Memoria's `docs/reeve-services-design.md` §4 (ADR 0064 row I11):
- an interface's root is the endpoint of its name;
- a `Ref` is an endpoint;
- the command travels in `PARAMETERS` and the reply in `RESULT`;
- `In`/`Out` are the call's channels.

```
examples/idl_interop/build.sh       # builds build/examples/idl_interop/{server,client}
examples/idl_interop/run.sh         # builds, then runs five sessions (expected.txt)
```

## The programs

- `server [--host H] [--port P] [--sessions N] [--quiet]`
  - Listens on H:P (default 127.0.0.1:0, a free port) and prints `listening on H:PORT`.
  - Serves N sessions, or keeps serving when N is 0. Sessions run at once, and each has its own objects.
  - Its endpoints:
    - `interop.Probe`, the root;
    - `logos.idl.Describe`, which describes `interop.Probe` and `interop.Counter`;
    - every `Counter` it has given, by its id.
  - It does not check what a caller says of itself (METADATA).
- `client ADDRESS INTERFACE [--user NAME] [--no-digest] [--leave] [--cut]`
  - ADDRESS is `tcp://H:P` or `H:P`.
  - It asks Describe for the names served, then for INTERFACE's digest and description.
  - When INTERFACE is `interop.Probe` and its description is the client's own, it then calls every method and checks each answer. A wrong answer is marked `FAIL`.
  - Each request carries `user` (default `logos`). After Describe, it also carries the description's digest (left out with `--no-digest`).
  - `--leave` exits while still holding a Counter, so the server's end of the session has to release it.
  - `--cut` starts `total` (`In<i64>`), sends three numbers and exits in the middle of the call.
  - The exit code is 0 when all is as it should be.

## Files

| file | what it is |
|---|---|
| `probe.logos` | The IDL and the server: `#[interface]` traits `Probe` and `Counter`, their implementation, and the C entries the host calls (`interop_open`, `interop_serve`, ...) |
| `server.cpp` | The host: sessions over TCP, Describe through `logos::idl::Descriptions`, and a fallback endpoint that hands commands to the Logos side |
| `client.cpp` | The caller: the generated `interop.hpp` over `logos::hrpc::InterfaceChannel`. It sends and reads the channels by hand |
| `build.sh`, `run.sh`, `expected.txt` | The build; the run that lt `logos_09_idl_interop_demo` pins |

## What `interop.Probe` covers

| method | what |
|---|---|
| `add`, `greet` | plain values, a string back |
| `shape`, `area` | a sum (`schema enum Shape`), both ways |
| `figure`, `measure` | a schema with a sum (`WRef<Shape>`), an array and an option in it, both ways |
| `divide` | a refusal in the reply: `Result`'s `Err` |
| `count`, `total` | `Out<i64>`, `In<i64>` |
| `chunks`, `echo` | `Out<&[u8]>`; `In<&[u8]>` and `Out<&[u8]>` in one call (one chunk is larger than the window) |
| `counter`, `counters` | a `Ref<dyn Counter>`, called, then released |

The doc comments in `probe.logos` say what each answers.
