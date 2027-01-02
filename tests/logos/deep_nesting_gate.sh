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
#      that works, not one that fails every way the gate wants.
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

[ $fail -eq 0 ] && echo "deep_nesting_gate: OK"
exit $fail   # lint:exit-ok — fail is 0 or 1
