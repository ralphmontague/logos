#!/bin/bash
# Logos project — https://github.com/victor-smirnov/logos
#
# android_cross_gate.sh LOGOSC BUILD TSRC
#
# logosc --target (src/compiler/target.hpp): the programs of android_cross.list are
# compiled for the build's Android target, linked statically with the NDK against
# lib/logos/<triple>/ (the stdlib built for it, LOGOS_TARGETS) and run under
# qemu-aarch64; each must exit and print as its .expected says, as it does on the
# host. Also: the object is the target's machine, and a target that lays scalars out
# unlike the host is refused.
#
# Skipped (77) where the build has no Android target (LOGOS_TARGETS, LOGOS_ANDROID_NDK)
# or qemu-aarch64 is not installed.
set -u
LOGOSC=$1; BUILD=$2; TSRC=$3

cache() { sed -n "s/^$1:[A-Z]*=//p" "$BUILD/CMakeCache.txt" 2>/dev/null; }
NDK=$(cache LOGOS_ANDROID_NDK)
T=$(cache LOGOS_TARGETS | tr ';' '\n' | grep -m1 android || true)
QEMU=$(command -v qemu-aarch64 || command -v qemu-aarch64-static || true)
if [ -z "$NDK" ] || [ -z "$T" ] || [ -z "$QEMU" ]; then
    echo "SKIP: no Android target in this build (LOGOS_TARGETS, LOGOS_ANDROID_NDK) or no qemu-aarch64"
    exit 77
fi
api=$(echo "$T" | grep -o '[0-9]*$'); api=${api:-29}
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android${api}-clang"
LIB="$BUILD/lib/logos/$T"
[ -x "$CC" ] || { echo "FAIL: no NDK clang at $CC"; exit 1; }
[ -f "$LIB/liblogos-std.a" ] && [ -f "$LIB/liblstdlib_rt.a" ] && [ -f "$LIB/liblstdlib_fibers.a" ] || { echo "FAIL: no stdlib for $T in $LIB"; exit 1; }

W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
fails=0

# The object is the target's; a target unlike the host is refused, saying why.
"$LOGOSC" --target="$T" "$TSRC/pass/hello.logos" -o "$W/h.o" > /dev/null 2>&1 \
    && file "$W/h.o" | grep -q "ARM aarch64" || { echo "FAIL: hello.o is not an aarch64 object"; fails=$((fails+1)); }
if "$LOGOSC" --target=i686-linux-gnu "$TSRC/pass/hello.logos" -o "$W/x.o" > "$W/x.log" 2>&1 \
    || ! grep -q "lays scalars out unlike the host" "$W/x.log"; then
    echo "FAIL: --target=i686-linux-gnu is not refused for its layout"; fails=$((fails+1))
fi

# asm! for AArch64 refuses as rustc does (the passing forms: pass/inline_asm_aarch64).
asm_refused() {   # label, asm! arguments, expected message
    printf 'package a;\nfn main() { unsafe { asm!(%s); } }\n' "$2" > "$W/asm_$1.logos"
    if "$LOGOSC" --target="$T" "$W/asm_$1.logos" -o "$W/asm_$1.o" > "$W/asm_$1.log" 2>&1 \
        || ! grep -qF "$3" "$W/asm_$1.log"; then
        echo "FAIL: asm! $1 on $T is not refused with: $3"; fails=$((fails+1))
    fi
}
asm_refused x19  '"nop", in("x19") 1u64'    "x19 is used internally by LLVM"
asm_refused x18  '"nop", in("x18") 1u64'    "x18 is a reserved register on this target"
asm_refused lr   '"nop", in("lr") 1u64'     "the link register cannot be used"
asm_refused att  '"nop", options(att_syntax)' "the \`att_syntax\` option is only supported on x86"
asm_refused byte '"nop {0}", in(reg_byte) 1u8' "invalid register class \`reg_byte\`: unknown register class"
asm_refused vf   '"nop {0}", in(reg) 1.5f64' "type \`f64\` cannot be used with this register class"

run_one() {   # name → "OK name" or "FAIL name: why"
    local n=$1 src="$TSRC/pass/$1.logos" exp="$TSRC/pass/$1.expected" d="$W/$1"
    mkdir -p "$d"
    "$LOGOSC" --target="$T" "$src" -o "$d/t.o" > "$d/c.log" 2>&1 || { echo "FAIL $n: compile"; return; }
    "$CC" -static "$d/t.o" -Wl,--start-group "$LIB"/liblstdlib_rt.a "$LIB"/liblstdlib_fibers.a "$LIB"/liblogos-*.a -Wl,--end-group -lm \
        -Wl,--gc-sections -Wl,--allow-multiple-definition -o "$d/t" > "$d/l.log" 2>&1 \
        || { echo "FAIL $n: link: $(grep -o 'undefined symbol: [^ ]*' "$d/l.log" | sort -u | head -3 | tr '\n' ' ')"; return; }
    local want; want=$(sed -n 's/^exit: *//p' "$exp" | head -1); want=${want:-0}
    timeout 60 "$QEMU" "$d/t" > "$d/out" 2> /dev/null; local rc=$?
    [ "$rc" = "$want" ] || { echo "FAIL $n: exit $rc, expected $want"; return; }
    if grep -q '^stdout:' "$exp"; then
        python3 - "$exp" "$d/out" <<'PY' || { echo "FAIL $n: stdout differs"; return; }
import sys
e = open(sys.argv[1]).read().split('\n'); o = open(sys.argv[2], errors='replace').read()
i = next(k for k, l in enumerate(e) if l.startswith('stdout:'))
first = e[i][len('stdout:'):].strip()
body = '\n'.join(e[i + 1:]) if first == '' else first
norm = lambda s: '\n'.join(l.rstrip() for l in s.strip('\n').split('\n')).strip()
sys.exit(0 if norm(body) == norm(o) else 1)
PY
    fi
    echo "OK $n"
}
export -f run_one
export LOGOSC T CC LIB QEMU TSRC W
grep -v '^#' "$TSRC/android_cross.list" | grep . | xargs -P 4 -I{} bash -c 'run_one {}' > "$W/results"
n=$(grep -c . "$W/results"); ok=$(grep -c '^OK ' "$W/results")
grep -v '^OK ' "$W/results"
fails=$((fails + n - ok))
if [ "$fails" -ne 0 ]; then echo "FAIL android_cross: $fails failure(s); $ok of $n programs alike under qemu"; exit 1; fi
echo "PASS android_cross: $ok programs for $T alike under qemu, the object aarch64, i686 refused, asm! refusals as rustc"
