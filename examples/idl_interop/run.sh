#!/usr/bin/env bash
# run.sh [BUILD_DIR] [OUT_DIR] — build the interop server and client (build.sh)
# and run them as Memoria's checks will: one server, five sessions.
#
#   1. two clients at once, each with its own objects (the second's output must
#      be the first's);
#   2. a client that leaves holding a Counter (its session's end releases it);
#   3. a client that leaves in the middle of a call, its handler waiting for the
#      call's input channel;
#   4. a client asking for an interface the server does not have.
#
# The server's lines are sorted: the two sessions at once open and close in
# either order. PORT in the environment picks the port (default: a free one).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
B=$(cd "${1:-$ROOT/build}" && pwd)
OUT=${2:-$B/examples/idl_interop}
"$HERE/build.sh" "$B" "$OUT" > /dev/null

"$OUT/server" --port "${PORT:-0}" --sessions 5 > "$OUT/server.log" 2>&1 &
SRV=$!
trap 'kill $SRV 2>/dev/null || true' EXIT
# Wait until the server listens or dies; no fixed cap (the caller bounds the time).
until grep -q listening "$OUT/server.log" 2>/dev/null || ! kill -0 $SRV 2>/dev/null; do sleep 0.05; done
grep -q listening "$OUT/server.log" || { echo "server did not start:"; cat "$OUT/server.log"; exit 1; }
ADDR=$(sed -n 's/^listening on //p' "$OUT/server.log")

rc1=0; rc2=0
"$OUT/client" "tcp://$ADDR" interop.Probe > "$OUT/client1.log" 2>&1 & C1=$!
"$OUT/client" "$ADDR" interop.Probe --user another > "$OUT/client2.log" 2>&1 & C2=$!
wait $C1 || rc1=$?
wait $C2 || rc2=$?
echo "== two clients at once (exit $rc1, $rc2)"
cat "$OUT/client1.log"
if cmp -s "$OUT/client1.log" "$OUT/client2.log"; then echo "the second client: the same"
else echo "the second client: another output"; diff "$OUT/client1.log" "$OUT/client2.log" || true; fi

rc=0
echo "== a client that leaves holding a counter"
"$OUT/client" "$ADDR" interop.Probe --leave > "$OUT/client3.log" 2>&1 || rc=$?
tail -n 2 "$OUT/client3.log"
echo "exit $rc"

rc=0
echo "== a client that leaves in the middle of a call"
"$OUT/client" "$ADDR" interop.Probe --cut > "$OUT/client4.log" 2>&1 || rc=$?
tail -n 1 "$OUT/client4.log"
echo "exit $rc"

rc=0
echo "== an interface the server does not have"
"$OUT/client" "$ADDR" interop.Nothing 2>&1 || rc=$?
echo "exit $rc"

wait $SRV
trap - EXIT
echo "== the server"
sed -E 's/127\.0\.0\.1:[0-9]+/127.0.0.1:PORT/' "$OUT/server.log" | sort | sed 's/^/    /'
