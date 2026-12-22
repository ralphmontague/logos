#!/usr/bin/env bash
# peg_nodes_schema_check — `--check-schema` on a %nodes/%fields grammar. A reader
# views the image such a grammar builds through `pub schema` items: the node an
# action `CODE: X` builds is the item at code(schema::ast(X's %nodes code)), and
# every field the action writes must be a field of that item at its %fields key.
# A token captured into a field that holds no string, or a node into one that
# holds no node, is refused too. Each refusal names the grammar, rule, node and
# field. Item codes may be constant expressions over the sources' `const` items.
# And a %schema grammar's "tok" field mirrors an item's `&str` or `Option<&str>`.
# usage: run.sh <peg_gen_cpp>
set -u
gen="$1"; work=$(mktemp -d); trap 'rm -rf "$work"' EXIT; bad=0
cat > "$work/g.peg" <<'G'
%meta { name: "sn" version: "1" namespace: "sn" output: "sn_parser" }
%export { top }
%fields { CODE = 0  NAME = 1  VALUE = 2  SRC_LINE = 3 }
%nodes { PAIR = 1  ITEM = 2 }
%tokens { COLON = ":"  IDENT = /[a-zA-Z_][a-zA-Z0-9_]*/  %skip = /[ \t\r\n]+/ }
%rules {
    top  <- IDENT COLON item => { CODE: PAIR, NAME: $1, VALUE: $3 }
    item <- IDENT => { CODE: ITEM, NAME: $1 }
}
G
mk() {   # $1 = case, $2 = the Pair item, $3 = the Item item
    cat > "$work/$1.logos" <<L
package sn;
const CAT_AST: u64 = 0x0001_0000_0000_0000;
pub schema enum Node { P(Pair), I(Item) }
$2
$3
L
}
expect() {   # $1 = case, $2 = "ok" or a message fragment the refusal must carry
    timeout 60 "$gen" "$work/g.peg" --check-schema "$work/$1.logos" > "$work/$1.out" 2>&1; rc=$?
    if [ "$2" = ok ]; then
        [ $rc -eq 0 ] || { echo "FAIL $1: refused items that describe the grammar"; cat "$work/$1.out"; bad=1; }
    elif [ $rc -eq 0 ] || ! grep -qF -- "$2" "$work/$1.out"; then
        echo "FAIL $1: expected a refusal containing: $2"; cat "$work/$1.out"; bad=1
    fi
}
pair_ok='pub schema Pair : code(CAT_AST | 1) { name: &str = 1, value: WRef<Item> = 2 }'
# Item's fields take positional keys: kind 0, name 1.
item_ok='pub schema Item : code(0x0001_0000_0000_0002) { kind: u8, name: Option<&str> }'

mk ok "$pair_ok" "$item_ok"
expect ok ok
mk sum_field 'pub schema Pair : code((CAT_AST) + 1) { name: &str = 1, value: Option<Node> = 2, line: i64 = 3 }' "$item_ok"
expect sum_field ok
mk no_item "$pair_ok" ''
expect no_item "rule 'item': node ITEM (code 2) has no \`pub schema\` item at code(0x1000000000002)"
mk wrong_key 'pub schema Pair : code(CAT_AST | 1) { name: &str = 1, value: WRef<Item> = 5 }' "$item_ok"
expect wrong_key "rule 'top', node PAIR: field VALUE (key 2) is no field of \`pub schema Pair\`"
mk token_into_ref 'pub schema Pair : code(CAT_AST | 1) { name: WRef<Item> = 1, value: WRef<Item> = 2 }' "$item_ok"
expect token_into_ref "field NAME (key 1) takes a token (\$1), but \`Pair.name\` is \`WRef<Item>\`"
mk node_into_str 'pub schema Pair : code(CAT_AST | 1) { name: &str = 1, value: &str = 2 }' "$item_ok"
expect node_into_str "field VALUE (key 2) takes a node (\$3), but \`Pair.value\` is \`&str\`"
mk code_unread 'pub schema Pair : code(cat_of(1)) { name: &str = 1, value: WRef<Item> = 2 }' "$item_ok"
expect code_unread "\`pub schema Pair\`: code(cat_of(1)) is no constant this check reads"
# A %schema grammar's "tok" field mirrors an item's `&str` or `Option<&str>`.
cat > "$work/s.peg" <<'G'
%meta { name: "ss" version: "1" namespace: "ss" output: "ss_parser" }
%export { top }
%schema {
    Pair : code(0x0001_0000_0000_0001) cap(2) { key: "tok" = 0, val: "tok" = 1 }
}
%tokens { COLON = ":"  IDENT = /[a-zA-Z_][a-zA-Z0-9_]*/  %skip = /[ \t\r\n]+/ }
%rules {
    top <- IDENT COLON IDENT? => { CODE: "Pair", key: $1, val: $3 }
}
G
sx() {   # $1 = case, $2 = the Pair item, $3 = "ok" or a fragment
    printf 'package ss;\n%s\n' "$2" > "$work/$1.logos"
    timeout 60 "$gen" "$work/s.peg" --check-schema "$work/$1.logos" > "$work/$1.out" 2>&1; rc=$?
    if [ "$3" = ok ]; then
        [ $rc -eq 0 ] || { echo "FAIL $1: refused a \"tok\" mirror"; cat "$work/$1.out"; bad=1; }
    elif [ $rc -eq 0 ] || ! grep -qF -- "$3" "$work/$1.out"; then
        echo "FAIL $1: expected a refusal containing: $3"; cat "$work/$1.out"; bad=1
    fi
}
sx tok_ok 'pub schema Pair : code(0x0001_0000_0000_0001) { key: &str = 0, val: Option<&str> = 1 }' ok
sx tok_i64 'pub schema Pair : code(0x0001_0000_0000_0001) { key: &str = 0, val: i64 = 1 }' \
    'Pair.val: type "Option<&str>" in the grammar, `i64` in the schema item'
if [ $bad -ne 0 ]; then exit 1; fi
echo "peg_nodes_schema_check: 9 cases OK"
exit 0
