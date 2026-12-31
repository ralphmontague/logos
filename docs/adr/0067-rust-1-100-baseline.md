# ADR 0067. Rust 1.100.1 is the reference Logos measures against

Status: PROPOSED (User decided to upgrade to 1.100.1, 2026-12-15). Series `rust-1.100`.

## Problem

Every rustc-compared fact in the tree was measured against **rustc 1.98.1 (48a229cea)**: the seven generator
gates' `failures.ledger`, the expected output of fixtures written as Rust twins, the Unicode tables, the rustc
lint table, and ~3,200 comments of the form "rustc 1.98.1 --edition 2024 …". Rust 1.99 and 1.100 changed the
language and the standard library in places Logos copies, so a fact measured on 1.98.1 is no longer what Rust
does.

The gates also took their oracle from a fixed path in one user's home (`/home/logos/.cargo/bin/rustc`) and never
checked which release it was. Run under rustc 1.100.1, `logos_33_opaque_exhaustive_full` went red with 16 CHANGED
rows: the drift was rustc's, reported as Logos's.

## Decision

Rust **1.100.1 (20ddd0171)** is the reference. Its sources are a checkout at tag `1.100.1` (`RUSTC_CHECKOUT`);
the oracle is a rustc of that release (`RUSTC`, default `~/.cargo/bin/rustc`).

A fact moves to 1.100.1 only by re-measurement. A "rustc 1.98.1" claim is re-stamped when it was re-run, not by
search and replace.

## Measured: what moved between 1.98.1 and 1.100.1

Method: every fixture compiled as a Rust twin (`package` / `use` lines dropped, `fn main() -> i32` wrapped) under
both releases side by side (`rustup` toolchain `1.98.1`, `rust-src` for its library).

- `tests/logos/pass`: 6019 fixtures, 2852 compile as Rust under 1.98.1; **5** print differently under 1.100.1, none
  stops compiling.
- `tests/logos/fail` + `tests/imported`: 7805 files; 84 change verdict or codes. 82 are artifacts of the twin (a
  Logos `extern fn f(..., ...)` becomes a C-variadic definition, stabilized in 1.99, so E0658 drops out; rustc
  1.100 stops after a name-resolution error, so E0392 no longer follows E0428). **One** is a language change:
  `never_param_rejected` (`fn sink(x: !)`) compiles under 1.100.1.
- The generator gates under a 1.100.1 oracle: 22 of 23 green; `opaque_exhaustive_full` 16 rows MASKED → REFUSES.

## Rows

| row | what | status |
|---|---|---|
| R0 | One oracle: `RUSTC_PIN = "1.100.1"` in `dyngen.py`; every generator checks the release before its first rustc question and exits 2 on another; default `~/.cargo/bin/rustc` | landed in this series |
| R1 | `opaque_exhaustive` ledger re-measured: `atpit_{copy,debug}_*_{bmeth,thru}_none` MASKED → REFUSES (an ATPIT whose only defining body is `panic!()`, compiled by 1.100.1) | landed in this series |
| R2 | std surface: `escape_debug` escapes a grapheme extender wherever it stands (`EscapeDebugExtArgs` loses `escape_grapheme_extended`, `GRAPHEME_EXTEND` table gone); `str::EscapeDebug` is a `FlatMap`; `StrSearcherImpl::Byte(ByteNeedle)` for a one-byte needle; `TryFromIntError` Display names the kind; Unicode 18.0.0 tables | landed in this series; regression `rust_1_100_std_surface` |
| R3 | rustc lint table from 1.100.1 (`no_mangle_generic_items`, `elided_lifetimes_in_associated_constant`, `dependency_on_unit_never_type_fallback` gone; `aligned_fields_in_packed`, `repeated_reprs`, … new) | landed in this series |
| R4a | `!` as a parameter type (rustc 1.100.1 compiles `fn foo(x: !) -> ! { x }`; 1.98.1 gave E0658). The sema refusal goes; mlir_gen terminates the block after a call to a `-> !` fn or a read of a `!` variable, as after `return`, and lowers an `if` of type `!` (every branch diverges) instead of dropping it. `fail/never_param_rejected` and spec `type_diag_2__never-param-uninhabited` asserted the 1.98 refusal and are removed | landed in this series; regressions `never_param_rust_1_100`, `never_if_value_position` |
| R4b | `Infallible` is `!` (`pub type Infallible = !;`, core/convert/mod.rs:915; Logos had `pub enum Infallible {}`), std's impls move onto `!` (Copy, Clone, PartialEq/Eq/PartialOrd/Ord, Hash, Debug, Display) and gain 1.100's others (Error, Not, AsRef<T>, AsMut<T>). Grammar: `impl Tr for !` and `&!` / `&mut !` were syntax errors. mlir_gen, the zero-size rules `Result<!, E>` instances needed (every `?` residual is one now): a method call on a `&!` receiver (`Result<T, !>`'s derived `eq` / `Debug`, dead `Err` arm) passes the pointer, as `&i32`; a read of a `!` variable ends the block like a `-> !` call; a call (direct, method, closure, fn pointer) whose argument ended the block is not emitted; assigning a `!` stores nothing; a `let` of a struct / array literal in a dead block is not a malfunction. Layout census: the lattice authors `enum Empty {}`, the c-like shape `Infallible` carried. ABI: the `Infallible` type and its symbols out, the same impls on `!` (`$_21`) in | landed in this series; regression `infallible_is_never` |
| R4c | Fallback to `!` on every edition: nothing to do. Logos measures against `--edition 2024`, which already fell back to `!` on 1.98.1 | no row |
| R5 | The rest of 1.99 / 1.100's language changes, each measured as a probe compiled by rustc 1.98.1, rustc 1.100.1 and logosc (probes are the PRs' own UI tests, reduced): see the R5 table | measured |
| R5a | A `#[no_mangle]` / `#[export_name]` fn generic over types or consts: 1.98.1 warns (no_mangle_generic_items), 1.100.1 refuses; Logos ignored the attribute. Refused in `collect_fn`; a lifetime-only generic stays legal | landed in this series; `fail/no_mangle_generic_rejected`, `fail/export_name_generic_rejected`, `pass/no_mangle_lifetime_generic` |
| R5b | `if let PAT = x` in a closure captures only what `PAT` binds (`if let Thing(_a, _) = x` captures `x.0`: closure size 1 `String` on 1.100.1, 2 on 1.98.1). Logos captures the whole place, as 1.98.1 did, and does so for `match` too, where rustc 1.98.1 was already precise (1 `String`); `let Thing(_a, _) = x;` in a closure does not compile in Logos ("undefined 'x'" in mlir_gen). One defect, pattern-precise capture of a destructuring pattern; older than this series except for the `if let` case | open: an issue, with the three probes |
| R6 | The "rustc 1.98.1" comments are not re-stamped: most are dated measurement records ("MEASURED 2026-09-06 vs rustc 1.98.1 …"), true as written, and a new release would make them false. The re-measurement is recorded next to them instead: `scripts/rust_twin_drift.py` builds and runs every pass fixture's Rust twin under both releases, and `docs/rust-twins-1.100.1.tsv` is its output (6024 fixtures, 2853 twins; 2848 same on 1.100.1, 5 differ, the R2 fixtures whose `.expected` follows 1.100.1; of the keyed `.expected`, 2531 state 1.100.1's run and 28 do not, every one a trap or panic fixture: Logos aborts, exit 132 / 134, rustc panics, exit 101, DIVERGENCES A7) | landed in this series |

### R5 table (rustc 1.98.1 / rustc 1.100.1 / logosc)

| change (PR) | probe | 1.98.1 | 1.100.1 | Logos | row |
|---|---|---|---|---|---|
| `if let` closure captures (#154210) | `closures/2229_closure_analysis/run_pass/if-let-capture.rs` | 2 Strings | 1 | 2 | R5b |
| dyn-compatibility in more places (#154992) | `traits/object/dyn-proj-non-dyn-compat.rs` | accepts | E0038 | refuses (not object-safe) | none |
| `let` pattern types typecheck (#157841) | `wf/let-pat-inferred-non-wf.rs` (`let [ref x]; x = "";`) | accepts | E0277 | refuses (a `let` without an initializer binds names and tuples) | none |
| anonymous lifetimes in assoc-const types are `'static` (#156508) | `impl<'a> Foo<'a> { const X: &str = ..; }`, trait form too | E0106, E0195 | exit 3 | exit 3 | none |
| generic `#[no_mangle]` is an error (#154585) | `#[unsafe(no_mangle)] fn g<T>`, `#[unsafe(export_name)]` too | warns | refuses | accepts | R5a |
| method on a diverging inference variable (#156047) | `let x = if c { return 0 } else { panic!() }; x.clone()` | E0282 | accepts (FCW) | accepts | none |
| `box` patterns removed (#156749) | — | — | — | Logos has none | none |

The imported corpus, by the same measure: of the 1029 rustc UI tests imported under `tests/imported` / `tests/logos`,
56 have an origin that changed between the tags; none in meaning (moves out of `issues/`, stderr wording,
`box_patterns` → `deref_patterns`, `#![feature(never_type)]` dropped).

## Observed, not 1.100 drift

- `core_1_1_never_fallback` accepts `let _x = make();` for `fn make<T>() -> T { panic(..) }`; rustc 1.98.1 and
  1.100.1 both refuse it (E0282). A Logos divergence older than this series.
- sema types `c || (return false)` as `!` (it is `bool`). Harmless until R4a's codegen read a `!` type as
  divergence, so R4a trusts `!` only on a call or a variable read.

## Open questions

- OQ1. Answered by measurement: the fallback half of R4 is a no-op for an edition-2024 reference (R4c); R4 is split
  into R4a and R4b.
- OQ2. Answered: no mechanical re-stamp (R6). A comment citing 1.98.1 stays as written; `docs/rust-twins-1.100.1.tsv`
  says which twins were re-run on 1.100.1 with the same result.
