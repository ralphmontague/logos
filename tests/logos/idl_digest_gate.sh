#!/usr/bin/env bash
# idl_digest_gate.sh LOGOSC TSRC INCLUDE_DIR EXERCISER — ADR 0064 I10.
#
# A peer keeps a server's description with its SHA-256 and, at a new session,
# asks `logos.idl.Describe.digest` whether it is still the one served. That
# needs the same IDL source to give the same image every time:
#   1. for every IDL file of the tests (TSRC/pass/idl_describe_*.logos,
#      TSRC/idl/idl_cxx_*.logos), `logos-idl -o` writes the same bytes run
#      again, with malloc filling memory otherwise (MALLOC_PERTURB_), from a
#      copy under another name in another directory, and as `logosc --emit-idl`;
#   2. the image of logos.idl.Describe itself (pass/idl_describe_logos.logos)
#      has the SHA-256 pinned in TSRC/idl/describe.sha256: a change of the
#      description's encoding or of the interface shows here, and is re-pinned
#      on purpose (peers then fetch the description again, nothing breaks);
#   3. INCLUDE_DIR/logos/idl/describe.hpp is `logos-idl --cxx` of that file;
#   4. INCLUDE_DIR/logos/idl/descriptions.hpp compiles on its own (-Werror);
#   5. EXERCISER (writ_exerciser_idl_describe) serves the store's description
#      and asks it through the generated client; its digest must be sha256sum's.
set -u
LOGOSC=$(realpath "$1"); TSRC=$(realpath "$2"); INC=$(realpath "$3"); EX=$(realpath "$4")
CXX=${CXX:-c++}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0; n=0
shopt -s nullglob
IDL_DRIVER="$(dirname "$LOGOSC")/logos-idl"
[ -x "$IDL_DRIVER" ] || { echo "FAIL: no logos-idl beside $LOGOSC"; exit 1; }
mkdir -p "$T/elsewhere/sub"
for src in "$TSRC"/pass/idl_describe_*.logos "$TSRC"/idl/idl_cxx_*.logos; do
    name=$(basename "$src" .logos); n=$((n + 1))
    if ! "$IDL_DRIVER" "$src" -o "$T/$name.a" > "$T/log" 2>&1; then
        echo "FAIL $name: logos-idl failed:"; grep -v 'warning: ' "$T/log" | head -5; fail=1; continue
    fi
    MALLOC_PERTURB_=165 "$IDL_DRIVER" "$src" -o "$T/$name.b" > /dev/null 2>&1
    cp "$src" "$T/elsewhere/sub/renamed.logos"
    (cd "$T/elsewhere" && "$IDL_DRIVER" sub/renamed.logos -o "$T/$name.c" > "$T/log.c" 2>&1) || { echo "FAIL $name: logos-idl from another directory failed:"; grep -v "warning: " "$T/log.c" | head -3; fail=1; }
    "$LOGOSC" --emit-idl "$src" -o "$T/$name.d" > /dev/null 2>&1
    for k in b c d; do
        if ! cmp -s "$T/$name.a" "$T/$name.$k"; then
            echo "FAIL $name: the image differs ($k: $(case $k in b) echo MALLOC_PERTURB_;; c) echo moved and renamed;; d) echo logosc --emit-idl;; esac))"
            fail=1
        fi
    done
done
[ "$n" -gt 0 ] || { echo "FAIL: no IDL files under $TSRC"; exit 1; }

self="$T/idl_describe_logos.a"
want=$(tr -d ' \n' < "$TSRC/idl/describe.sha256")
got=$(sha256sum "$self" 2>/dev/null | cut -c1-64)
if [ "$got" != "$want" ]; then
    echo "FAIL describe.sha256: logos.idl.Describe's image is $got, pinned $want"; fail=1
fi

if ! "$IDL_DRIVER" --cxx "$TSRC/pass/idl_describe_logos.logos" -o "$T/describe.hpp" > "$T/log" 2>&1; then
    echo "FAIL describe.hpp: logos-idl --cxx failed:"; grep -v 'warning: ' "$T/log" | head -5; fail=1
elif ! diff -q "$T/describe.hpp" "$INC/logos/idl/describe.hpp" > /dev/null; then
    echo "FAIL describe.hpp: include/logos/idl/describe.hpp is not logos-idl --cxx of pass/idl_describe_logos.logos:"
    diff "$T/describe.hpp" "$INC/logos/idl/describe.hpp" | head -10; fail=1
fi

printf '#include <logos/idl/descriptions.hpp>\n' > "$T/alone.cpp"
if ! "$CXX" -std=c++23 -Wall -Wextra -Werror -I "$INC" -fsyntax-only "$T/alone.cpp" > "$T/alone.log" 2>&1; then
    echo "FAIL descriptions.hpp: does not compile on its own:"; head -10 "$T/alone.log"; fail=1
fi

store="$T/idl_describe_store.a"
if ! "$EX" "$store" "$(sha256sum "$store" | cut -c1-64)" "$self" > "$T/ex.log" 2>&1; then
    echo "FAIL exerciser:"; grep -E 'FAIL|usage' "$T/ex.log" | head -10; fail=1
fi

if [ $fail = 0 ]; then echo "idl_digest: $n description(s) the same bytes every way, Describe's pinned, its C++ fresh and served"; exit 0; fi
exit 1
