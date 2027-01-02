#!/usr/bin/env bash
# deep_nesting_gate.sh LOGOSC
#
# A TEXT NESTED TOO DEEPLY IS AN ERROR, NEVER A SIGNAL.
#
# The parser runs its rules on a heap frame stack (logos/writ/peg_frames.hpp), bounded
# by logos.peg's %meta frame_limit; sema refuses an expression tree that recurses past a
# quarter of the compiler's stack (logosc runs on a large thread, main.cpp). Measured
# before both: 1000 nested parentheses ended in SIGSEGV in SemaChecker::lower_expr, 3000
# in the generated parser's rule_primary_expr_impl.
#
# Asserted, for each shape of nesting the text decides:
#   1. 100000 levels: a nonzero exit below 128 (no signal) and the "nested too deeply"
#      diagnostic, from the parser (parentheses, calls, unary minus, blocks) or from
#      sema (a left-deep `1 + 1 + .. + 1`, which the parser reads in a loop);
#   2. a depth the old compiler could not reach compiles: the instrument is a compiler
#      that works, not one that fails every way the gate wants;
#   3. nesting costs memory linearly: `if` nested 8000 deep compiles in under 1.5 GB of
#      resident memory (measured 0.6 GB; before series nest-depth 6.4 GB, because each
#      level's branch join copied the move state of every frame below it, and 20000
#      levels took 38 GB).
set -u
LOGOSC=$1
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fail=0

prog() {   # kind n -> a program
    python3 - "$1" "$2" <<'PY'
import sys
k, n = sys.argv[1], int(sys.argv[2])
body = {
    'paren':  lambda: '(' * n + '0' + ')' * n,
    'call':   lambda: 'id(' * n + '0' + ')' * n,
    'unary':  lambda: '- ' * n + '1',
    'block':  lambda: '{ ' * n + '0' + ' }' * n,
    'lchain': lambda: ' + '.join(['1'] * n),
    'ifs':    lambda: 'if true { ' * n + '0' + ' } else { 1 }' * n,
}[k]()
print('package deep;\nfn id(x: i32) -> i32 { x }\nfn main() -> i32 { return ' + body + '; }')
PY
}

for kind in paren call unary block lchain; do
    prog $kind 100000 > "$T/$kind.logos"
    "$LOGOSC" "$T/$kind.logos" -o "$T/$kind.o" > "$T/$kind.err" 2>&1
    rc=$?
    if [ $rc -eq 0 ] || [ $rc -ge 128 ]; then
        echo "FAIL: $kind x100000: exit $rc (want an error exit, not success or a signal)"
        head -c 400 "$T/$kind.err"; fail=1
    elif ! grep -q "nested too deeply" "$T/$kind.err"; then
        echo "FAIL: $kind x100000: exit $rc without the 'nested too deeply' diagnostic"
        head -c 400 "$T/$kind.err"; fail=1
    fi
done

for spec in "paren 3000" "call 3000" "unary 3000" "block 3000" "lchain 5000"; do
    set -- $spec
    prog $1 $2 > "$T/ok_$1.logos"
    if ! "$LOGOSC" "$T/ok_$1.logos" -o "$T/ok_$1.o" > "$T/ok_$1.err" 2>&1; then
        echo "FAIL: $1 x$2 does not compile (exit $?)"
        head -c 400 "$T/ok_$1.err"; fail=1
    fi
done

prog ifs 8000 > "$T/ifs.logos"
rss=$(python3 - "$LOGOSC" "$T/ifs.logos" "$T/ifs.o" "$T/ifs.err" <<'PY'
import resource, subprocess, sys
with open(sys.argv[4], 'w') as err:
    rc = subprocess.call([sys.argv[1], sys.argv[2], '-o', sys.argv[3]], stdout=err, stderr=err)
print(rc, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss // 1024)
PY
)
set -- $rss
if [ "$1" != 0 ]; then
    echo "FAIL: ifs x8000 does not compile (exit $1)"; head -c 400 "$T/ifs.err"; fail=1
elif [ "$2" -gt 1536 ]; then
    echo "FAIL: ifs x8000 took $2 MB resident (want under 1536: nesting must cost memory linearly)"; fail=1
fi

[ $fail -eq 0 ] && echo "deep_nesting_gate: OK"
exit $fail   # lint:exit-ok — fail is 0 or 1
