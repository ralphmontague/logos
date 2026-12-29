#!/usr/bin/env bash
# build.sh [BUILD_DIR] [OUT_DIR] — build the interop server and client.
#
#   1. logosc --emit-idl: probe.logos -> probe.idl (the description, built into both);
#   2. logos-idl --cxx: probe.logos -> interop.hpp (the client classes);
#   3. logosc: probe.logos -> probe.o (the server's objects);
#   4. c++: server = server.cpp + probe.o + the Logos stdlib + HRPC;
#           client = client.cpp + interop.hpp + HRPC (no Logos code).
#
# BUILD_DIR defaults to the repository's build/; OUT_DIR to BUILD_DIR/examples/idl_interop.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
B=$(cd "${1:-$ROOT/build}" && pwd)
OUT=${2:-$B/examples/idl_interop}
mkdir -p "$OUT"
LOGOSC=$B/bin/logosc
CXX=${CXX:-clang++-22}
LIBS=("$B/src/hrpc/liblogos_hrpc.a" "$B/src/reactor/liblogos_reactor.a" "$B/src/writ/liblogos_writ.a"
      "$B/src/verification/liblogos_verification.a" -luring -ldl -lpthread -lm)
FLAGS=(-std=c++23 -O1 -Wall -Wextra -Wno-c23-extensions -I "$ROOT/include" -I "$OUT" -I "$HERE" --embed-dir="$OUT")
quiet() { grep -v -e 'warning: ' -e 'logosc: wrote' >&2 || true; }

"$LOGOSC" --emit-idl "$HERE/probe.logos" -o "$OUT/probe.idl" 2> >(quiet) > /dev/null
"$LOGOSC" --emit-idl --cxx "$HERE/probe.logos" -o "$OUT/interop.hpp" 2> >(quiet) > /dev/null
"$LOGOSC" "$HERE/probe.logos" -o "$OUT/probe.o" 2> >(quiet) > /dev/null
"$CXX" "${FLAGS[@]}" -c "$HERE/server.cpp" -o "$OUT/server.o"
"$CXX" "${FLAGS[@]}" -c "$HERE/client.cpp" -o "$OUT/client.o"
"$CXX" "$OUT/server.o" "$OUT/probe.o" -Wl,--start-group "$B"/lib/logos/liblstdlib*.a "$B"/lib/logos/liblogos-*.a -Wl,--end-group \
    "${LIBS[@]}" -Wl,--gc-sections -Wl,--allow-multiple-definition -Wl,-z,noexecstack -o "$OUT/server"
"$CXX" "$OUT/client.o" "${LIBS[@]}" -Wl,-z,noexecstack -o "$OUT/client"
echo "$OUT/server"
echo "$OUT/client"
