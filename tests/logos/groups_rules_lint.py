#!/usr/bin/env python3
"""groups_rules_lint.py — tests/groups.rules keeps a task's L1 narrow.

WHY. L1 is every group any L0 test belongs to. One broad group puts most of
the suite into every L1, and nothing fails: L1 just costs nearly as much as a
whole-suite run. On 2026-12-23 an L1 was 11 400 of 14 757 tests. Three rules
caused that:
  * `diagnostics label:suite_diagnostics` grouped every refusal (3 856 tests).
    Any task that touched one refusal pulled all of them.
  * `borrow_checker` (4 226 tests) was one group, so touching one corner pulled
    all four.
  * The `writ` substring rule matched `write`, `written` and `writing`. About
    200 tests that write a place, many of them borrow-checker tests, joined the
    Writ group and dragged both groups above into every Writ task.

WHAT IT CHECKS, over lt's own discovery and lt's own rule parser:
  1. No group holds more than MAX_SHARE of the suite.
  2. No group is defined by a `suite_*` label: a suite label covers a whole suite.
  3. Pinned members and non-members. Each one is a test that one of the rules
     above once put in the wrong place.

Usage: groups_rules_lint.py <repo root> <build dir>
"""
import importlib.machinery
import json
import os
import re
import sys

MAX_SHARE = 0.20

# (group, test, should it be a member?, why)
PINS = [
    ("writ", "logos_02_semantic_core_pass_array_write", False, "`write` is not Writ"),
    ("writ", "logos_02_semantic_core_pass_bc_d1r2_place_write_field_admits", False, "`write` is not Writ"),
    ("writ", "logos_06_diagnostics_fail_block_local_field_read_written_name_fail", False, "`written` is not Writ"),
    ("writ", "logos_02_semantic_core_pass_writ_wbs_write_too_deep_refused", True, "a `writ_` fixture is Writ"),
    ("bc_regions", "logos_02_semantic_core_pass_bc_argresvassign_shadow_admit", False,
     "a corner keyword must START a token: `sig` inside `assign` is no signature"),
    ("bc_loans", "logos_02_semantic_core_pass_bc_argresvassign_shadow_admit", True, "a fixture with no corner keyword is a loan test"),
    ("bc_regions", "logos_06_diagnostics_fail_bc_objlt_body_static_param_fail", True, "`objlt` is a region test"),
    ("diagnostics", "logos_06_diagnostics_fail_bc_derefwrite_shared_borrow_fail", False,
     "a refusal belongs to the group of what it refuses"),
    ("diagnostics", "logos_09_diag_json_format", True, "the diagnostics format is the diagnostics machinery"),
]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    root, build = sys.argv[1], sys.argv[2]
    sys.path.insert(0, os.path.join(root, "scripts"))
    import lt_discover
    lt = importlib.machinery.SourceFileLoader("lt_cli", os.path.join(root, "scripts", "lt")).load_module()

    tests = [t for t in lt_discover.discover(root, build) if "tier_explicit" not in t.get("labels", [])]
    rules = lt.load_rules()
    groups = {}
    for t in tests:
        name, src, labs = t["name"], t.get("source", ""), set(t.get("labels", []))
        for grp, kind, pat in rules:
            if kind == "scope":
                continue
            hit = (kind == "exact" and name == pat) or (kind == "label" and pat in labs) or \
                  (kind == "re" and (pat.search(name) or pat.search(src)))
            if hit:
                groups.setdefault(grp, set()).add(name)

    bad = []
    total = len(tests)
    if total < 5000:
        bad.append(f"discovery found only {total} tests; refusing to judge the groups")
    for grp, kind, pat in rules:
        if kind == "label" and re.match(r"suite_", pat):
            bad.append(f"group `{grp}` is `label:{pat}`: a suite label covers a whole suite")
    for g, mem in sorted(groups.items()):
        if len(mem) > MAX_SHARE * total:
            bad.append(f"group `{g}` holds {len(mem)} of {total} tests (> {MAX_SHARE:.0%}); "
                       f"split it, or every task touching it runs most of the suite in L1")
    names = {t["name"] for t in tests}
    for g, test, member, why in PINS:
        if test not in names:
            bad.append(f"pinned test {test} is no longer discovered; re-pin the case ({why})")
        elif (test in groups.get(g, set())) != member:
            bad.append(f"{test} {'should be' if member else 'must not be'} in `{g}`: {why}")

    for b in bad:
        print("groups_rules_lint: " + b)
    if bad:
        return 1
    biggest = max(groups.items(), key=lambda kv: len(kv[1]))
    print(f"groups_rules_lint: OK — {len(groups)} groups, largest `{biggest[0]}` "
          f"{len(biggest[1])}/{total}, {len(PINS)} pins")
    return 0


if __name__ == "__main__":
    sys.exit(main())
