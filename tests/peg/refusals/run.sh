#!/usr/bin/env bash
# peg_codegen_refusals — a construct a generator cannot generate is a GENERATOR
# ERROR naming it, never a `// TODO` comment in a parser that compiles and then
# silently misparses (the old %prec stub kept the right operand and dropped the
# left; an unknown regex token got no matcher; a bad `$N` became a comment).
# Both generators are held to it: peg_gen_cpp and the reference peg_gen_logos.
# A %memo name must be a rule of the grammar. Two %fields keys of one slot
# must not meet on one node CODE. A rule name names one rule (two definitions
# of one name hung peg_gen_cpp's FIRST-set fixpoint): each generator runs under
# a timeout, so a hang is a failure, not a stuck test.
# usage: run.sh <peg_gen_cpp> <peg_gen_logos>
set -u
gens=("$1" "$2"); work=$(mktemp -d); trap 'rm -rf "$work"' EXIT; bad=0
mk() {   # $1 = case, $2 = extra %tokens, $3 = %prec / %memo lines, $4 = %rules body
    cat > "$work/$1.peg" <<G
%meta { name: "rf_$1" version: "1" namespace: "rf" output: "rf_$1" }
%export { top }
%fields { CODE = 0  NAME = 1  VALUE = 2  ALIAS = 2 }
%nodes { ITEM = 1  PAIR = 2 }
%tokens { COLON = ":"  IDENT = /[a-zA-Z_][a-zA-Z0-9_]*/  $2  %skip = /[ \\t\\r\\n]+/ }
$3
%rules {
$4
}
G
}
expect() {   # $1 = case, $2 = "ok" or a message fragment the refusal must carry
    for gen in "${gens[@]}"; do
        g=$(basename "$gen")
        timeout 60 "$gen" "$work/$1.peg" --out-dir "$work" > "$work/$1.$g.out" 2>&1; rc=$?
        [ $rc -eq 124 ] && echo "(timed out: the generator hung)" >> "$work/$1.$g.out"
        if [ "$2" = ok ]; then
            [ $rc -eq 0 ] || { echo "FAIL $1 ($g): refused a well-formed grammar"; cat "$work/$1.$g.out"; bad=1; }
        elif [ $rc -eq 0 ] || ! grep -qF -- "$2" "$work/$1.$g.out"; then
            echo "FAIL $1 ($g): expected a generator error containing: $2"; cat "$work/$1.$g.out"; bad=1
        fi
    done
}
mk ok "" "" '    top <- IDENT COLON IDENT => { CODE: PAIR, NAME: $1, VALUE: $3 }'
expect ok ok
mk prec "" "%prec { left: COLON }" '    top <- IDENT => { CODE: ITEM, NAME: $1 }'
expect prec "%prec has no code generator"
mk regex "WORD = /x{2}/" "" '    top <- WORD => { CODE: ITEM, NAME: $1 }'
expect regex "token WORD = /x{2}/: no matcher for this pattern shape"
mk capture_range "" "" '    top <- IDENT COLON IDENT => { CODE: PAIR, NAME: $1, VALUE: $4 }'
expect capture_range 'takes $4'
mk memo_unknown "" "%memo { top nosuch }" '    top <- IDENT => { CODE: ITEM, NAME: $1 }'
expect memo_unknown "%memo names 'nosuch', which is no rule of this grammar"
mk memo_ok "" "%memo { top }" '    top <- IDENT => { CODE: ITEM, NAME: $1 }'
expect memo_ok ok
mk slot_shared_ok "" "" '    top <- IDENT COLON IDENT => { CODE: PAIR, NAME: $1, VALUE: $3 } / IDENT => { CODE: ITEM, ALIAS: $1 }'
expect slot_shared_ok ok
mk slot_shared_meet "" "" '    top <- IDENT COLON IDENT => { CODE: PAIR, NAME: $1, VALUE: $3 } / IDENT => { CODE: PAIR, ALIAS: $1 }'
expect slot_shared_meet "VALUE and ALIAS share slot 2 and meet on PAIR"
mk dup_rule "" "" '    top <- part => { CODE: ITEM, NAME: $1 }
    part <- IDENT => { CODE: ITEM, NAME: $1 }
    part <- COLON IDENT => { CODE: ITEM, NAME: $2 }'
expect dup_rule "rule 'part' is defined twice"
# %schema mode: `$...` into a single-value field is the array for a WAny and
# refused for any other type (it was 0 / null / "" silently); a "tok" field
# takes a token (peg_gen_logos has none); `span` is stamped, an "i64", never
# written by an action (peg_gen_logos has no stamp).
mk_s() {   # $1 = case, $2 = the %schema node lines, $3 = %rules body
    cat > "$work/$1.peg" <<G
%meta { name: "rs_$1" version: "1" namespace: "rs" output: "rs_$1" }
%export { top }
%schema {
$2
}
%tokens { COLON = ":"  IDENT = /[a-zA-Z_][a-zA-Z0-9_]*/  %skip = /[ \\t\\r\\n]+/ }
%rules {
$3
}
G
}
expect2() {   # $1 = case, $2 = peg_gen_cpp's fragment, $3 = peg_gen_logos's ("ok" = accepted)
    local i=0 want
    for gen in "${gens[@]}"; do
        g=$(basename "$gen"); want=$2; [ $i -eq 1 ] && want=$3; i=$((i + 1))
        timeout 60 "$gen" "$work/$1.peg" --out-dir "$work" > "$work/$1.$g.out" 2>&1; rc=$?
        [ $rc -eq 124 ] && echo "(timed out: the generator hung)" >> "$work/$1.$g.out"
        if [ "$want" = ok ]; then
            [ $rc -eq 0 ] || { echo "FAIL $1 ($g): refused a well-formed grammar"; cat "$work/$1.$g.out"; bad=1; }
        elif [ $rc -eq 0 ] || ! grep -qF -- "$want" "$work/$1.$g.out"; then
            echo "FAIL $1 ($g): expected a generator error containing: $want"; cat "$work/$1.$g.out"; bad=1
        fi
    done
}
items='    Item : code(0x0001_0000_0000_0001) cap(1) { name: "str" = 0 }'
mk_s sch_list_wany "    List : code(0x0001_0000_0000_0002) cap(1) { items: \"WAny\" = 0 }
$items" '    top  <- item* COLON => { CODE: "List", items: $... }
    item <- IDENT => { CODE: "Item", name: $1 }'
expect2 sch_list_wany ok ok
grep -qF 'rcap_0.to_anyval()' "$work/rs_sch_list_wany.cpp" \
    || { echo 'FAIL sch_list_wany (peg_gen_cpp): `$...` into a WAny is not the array'; bad=1; }
grep -qF 'WAny::ref_to(rcap as *const WArray<WAny> as *const u8)' "$work/rs_sch_list_wany.logos" \
    || { echo 'FAIL sch_list_wany (peg_gen_logos): `$...` into a WAny is not the array'; bad=1; }
mk_s sch_list_ref "    List : code(0x0001_0000_0000_0002) cap(1) { items: \"ref Item\" = 0 }
$items" '    top  <- item* COLON => { CODE: "List", items: $... }
    item <- IDENT => { CODE: "Item", name: $1 }'
expect2 sch_list_ref '`$...` is the repetition'"'"'s array; a "ref Item" field holds one value' \
                     '`$...` is the repetition'"'"'s array; a "ref Item" field holds one value'
mk_s sch_tok_node "    Pair : code(0x0001_0000_0000_0002) cap(1) { key: \"tok\" = 0 }
$items" '    top  <- item COLON => { CODE: "Pair", key: $1 }
    item <- IDENT => { CODE: "Item", name: $1 }'
expect2 sch_tok_node 'Pair.key: a "tok" field takes a token capture' "peg_gen_logos has no raw-token field"
mk_s sch_span_written "    Pair : code(0x0001_0000_0000_0002) cap(2) { key: \"str\" = 0, span: \"i64\" = 1 }" \
    '    top  <- IDENT COLON => { CODE: "Pair", key: $1, span: 7 }'
expect2 sch_span_written "Pair.span is stamped by the parser" "has no stamp in peg_gen_logos"
mk_s sch_span_i32 "    Pair : code(0x0001_0000_0000_0002) cap(2) { key: \"str\" = 0, span: \"i32\" = 1 }" \
    '    top  <- IDENT COLON => { CODE: "Pair", key: $1 }'
expect2 sch_span_i32 'Pair.span: "i32"; the stamped span is an "i64"' "has no stamp in peg_gen_logos"
if [ $bad -ne 0 ]; then exit 1; fi
echo "peg_codegen_refusals: 14 cases x 2 generators OK"
exit 0
