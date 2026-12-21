# rustc-parity micro-benchmark oracle

Measures logosc runtime-codegen parity vs rustc on small single-kernel
workloads. Each `<name>.logos` has an algorithm-identical `<name>.rs` twin.

## Method
`run.sh` builds, per bench: **lg-rel** (`logosc -O2 -C overflow-checks=off`),
**rustc** (`rustc -O`) — both generic x86-64 / SSE2 baseline — plus **lg-nat**
and **rc-nat** (each `-C target-cpu=native`, AVX-512 on this Zen5 box). It
measures kernel cost with `perf` via the **difference method**
`count(2R) − count(R)`, which cancels each runtime's fixed process-startup. **R
is auto-scaled per binary** so a run is ~`TARGET_CYCLES` (default 300M) — the
difference method is unreliable at small R (subtracting two near-equal large
counts amplifies noise; an early R=4000 run spuriously showed arith 1.6× slow).
Instructions are deterministic (one sample); cycles take the best of `TRIALS`.

Each kernel mutates its data every rep (or varies with the rep index) so the rep
loop is non-hoistable and survives optimization; the accumulator is consumed at
exit to defeat DCE.

Run: `bash run.sh` (env `TRIALS`, `TARGET_CYCLES`, `BUILD`, `RUSTC`). Needs `perf`
(paranoid ≤ 1).

Columns: **i-base** = instruction ratio lg-rel/rustc (codegen density, baseline);
**c-base** = cycle ratio at baseline; **c-nat** = cycle ratio at native; **nat-spd**
= logos native speedup vs its own baseline. Ratio ≈ 1.0 = parity; < 1 = logos
faster/denser.

## Baseline (2026-12-20, Zen5; rustc 1.100.1, series codegen-perf)

`run.sh` had compared logosc at the host CPU with rustc at the baseline since
a73ef2e4a made `-C target-cpu=native` logosc's default: the June i-base/c-base
columns for arith and dot (0.26×, 0.37×) were that, not codegen. lg-rel now passes
`-C target-cpu=generic`.

The nine programs below the line are idiomatic kernels (iterators, closures,
`Option`/`Result`, `dyn`, `Box`, `String`, `HashMap`, `sort`), one shared body
in both languages. The twelve above it are the original `while`-loop kernels.

| bench     | i-base | c-base | c-nat | nat-spd | note |
|-----------|--------|--------|-------|---------|------|
| arith     | 0.99×  | 0.87×  | 0.68× | 3.75×   | |
| btree     | 0.96×  | 0.90×  | 0.91× | 1.00×   | |
| dot       | 1.00×  | 1.03×  | 0.99× | 2.05×   | |
| fannkuch  | 1.22×  | 0.97×  | 1.01× | 0.98×   | the instruction surplus no longer costs cycles |
| fib       | 1.03×  | 0.99×  | 0.99× | 0.99×   | |
| fnv       | 0.99×  | 1.00×  | 0.99× | 1.00×   | |
| knuc      | 0.64×  | 0.52×  | 0.60× | 0.96×   | |
| mandel    | 0.98×  | 0.94×  | 1.00× | 1.00×   | |
| nbody     | 0.99×  | 1.09×  | 1.21× | 1.04×   | rustc's LLVM unrolls and vectorizes the pairs; see below |
| revcomp   | 0.99×  | 1.02×  | 3.74× | 1.06×   | rustc's LLVM vectorizes the swap loop; see below |
| spectral  | 0.98×  | 1.01×  | 1.00× | 1.00×   | was 1.40×: `sdiv` → `lshr` once `n` is folded |
| structsum | 1.06×  | 1.04×  | 0.97× | 1.01×   | |
| boxtree   | 0.98×  | 0.90×  | 0.91× | 1.00×   | |
| closures  | 0.99×  | 0.99×  | 1.00× | 2.18×   | |
| dyntrait  | 1.00×  | 0.98×  | 1.01× | 1.28×   | |
| hashcount | 0.48×  | 0.36×  | 0.40× | 0.93×   | |
| iterchain | 0.99×  | 0.99×  | 0.99× | 0.91×   | |
| optres    | 1.13×  | 1.07×  | 1.04× | 1.06×   | |
| sortvec   | 1.14×  | 1.33×  | 1.39× | 0.96×   | the stdlib's merge sort against Rust's driftsort: a library algorithm |
| strbuild  | 1.30×  | 1.29×  | 1.30× | 0.97×   | `String` keeps a NUL after its bytes: a store and `len + 1` per push |
| vecstruct | 1.04×  | 1.02×  | 0.99× | 1.04×   | was 1.74× before element GEPs were `inbounds` (below) |

**spectral.** A program's own functions are now internal at -O1+, as rustc makes a
binary crate's items (`internalize_program_functions` in compile_pipeline.cpp).
IPSCCP then folds `n = 256` into `a_times_u`, the loop bounds are known, and
`s*(s+1)/2` is proved non-negative: the `sdiv` the June note blamed on missing
value ranges becomes a shift (test `ir/program_fns_internal`).

**revcomp at native is the LLVM version, not logosc's IR.** rustc 1.100.1 is built
on LLVM 23; logosc on LLVM 20. rustc's vectorizer turns the two-pointer swap into a
vector loop; LLVM 20 reports "unsafe dependent memory operations" and unrolls it
instead. clang-20 does the same on the C version of the kernel, and so does
`opt-20 -O2` on logosc's IR with every GEP marked `inbounds`. Closing it takes a
newer LLVM. (logosc now marks every element GEP and pointer `add`/`sub`/`offset`
`inbounds`, as rustc does: test `ir/index_inbounds`.)

**nbody at native is also the LLVM version.** clang-20 on the C version, without
FP contraction (Rust forbids fusing `a*b+c`), runs 838M instructions where logosc
runs 841M; rustc's LLVM 23 unrolls the pair loops fully and computes the square
roots as a vector (`vsqrtpd`), 652M.

**vecstruct.** The stdlib's iterators address elements through raw pointers
(`&self.data[self.idx]`). Until those GEPs were `inbounds`, LLVM could not prove the
address non-null, so `Option<&T>`'s None test stayed in every iteration of
`for p in v.iter()` and the loop was not unrolled: 1.74× rustc's instructions.

Read every c-nat ratio with that in mind: the two compilers' LLVMs differ by three
releases.

## Baseline (2026-06-29, Zen5 12c/24t; logosc with the SLP + math-intrinsic fixes)

| bench     | i-base | c-base | c-nat | nat-spd | note                                  |
|-----------|--------|--------|-------|---------|---------------------------------------|
| arith     | 1.00×  | 0.99×  | ~     | 2.9×    | vectorizable reduce                   |
| dot       | 0.99×  | 1.00×  | ~     | 3.5×    | dot product                           |
| fib       | 1.00×  | 1.03×  | 1.03× | 0.99×   | recursion / calls                     |
| fnv       | 0.99×  | 0.99×  | 1.00× | 1.00×   | byte-loop hash                        |
| structsum | 1.06×  | 1.18×  | 0.99× | 0.93×   | array-of-structs; unroll-factor gap   |
| nbody     | 1.23×  | 1.10×  | 1.11× | 1.00×   | float / struct math (SLP+sqrt-intr)   |
| fannkuch  | 1.20×  | 1.40×  | 1.44× | —       | int / array-permute; **diffuse IPC gap** |
| spectral  | 1.40×  | 1.00×  | 1.01× | ~       | float div-bound; instr gap masked by 1/d latency |
| mandel    | 0.99×  | 0.99×  | 0.99× | ~       | float loop + escape branch — **parity** |
| btree     | 0.94×  | 1.00×  | 0.99× | ~       | Box alloc + recursion + RAII drop — **parity** |
| revcomp   | 1.00×  | 1.00×  | ~     | ~       | byte loop + table lookup — **parity** |
| knuc      | 0.52×  | 0.69×  | ~     | ~       | HashMap k-mer count — **faster than hashbrown** (was 1.38×: bench bug) |

**logosc is at parity with rustc on the vectorizable + scalar micro-benches**
(instruction density 0.99–1.23×; baseline cycles 0.99–1.19× on all but fannkuch).
`-C target-cpu=native` is a large win on vectorizable loops — **~2.9–3.5× over the
SSE2 baseline** for arith/dot — because logosc otherwise never emits AVX.

The larger benches surfaced two codegen fixes (libm-call→intrinsic; SLP
vectorization was never enabled) — see git log.

**Pattern: instruction density degrades on complex code.** Micro-benches are at
instruction parity (≈1.0×), but the larger programs show logosc emitting ~20–40%
MORE instructions than rustc (nbody 1.23×, fannkuch 1.20×, spectral 1.40×). The
CYCLE impact varies by how the bottleneck masks it: spectral is division-latency-
bound → 1.00× cycles despite 1.40× instructions; nbody ~1.1×; fannkuch 1.40×
cycles (the instruction surplus + a worse IPC, 1.11 vs 1.31, both hurt).

The gap is concentrated in **integer-arithmetic / indexing** code, NOT float
compute: mandel (pure float loop + branch) and the math-fixed nbody are at parity,
while spectral's surplus is a single root — logosc compiles `s*(s+1)/2` as a
4-instruction SIGNED `sdiv` where rustc proves the value ≥0 and emits a 1-instruction
`lshr`. logosc's IR carries less value-range info than rustc's MIR-optimized IR, so
LLVM's value-tracking opts (sdiv→lshr, range folding) fire less. structsum's baseline
1.18× is a separate unroll-FACTOR gap (rustc reduces 8-wide vs logosc 4-wide; parity
at native). Future codegen-quality dig: value-range propagation / earlier leaf inlining.

**knuc was a BENCHMARK bug, not a stdlib or codegen gap.** The original 1.38×
"gap" came from the Logos kernel doing `get(&code)` then `insert(code, …)` — TWO
probes and TWO hashes per k-mer — while the Rust twin used `entry().or_insert()`
(ONE of each). Equalizing the probe count (then a new `HashMap::get_or_insert`; the twin's own `m.entry(code).or_insert(0)`, also one probe; the
`entry().or_insert()` analog) collapses it: Logos now emits HALF the instructions
(0.52×) and runs at 0.69× the cycles — **faster than rustc's hashbrown** on this
workload. Logos's simple linear-probe map beats a SwissTable here because the map
is small and probes are short, so hashbrown's per-probe SIMD-group machinery is
pure overhead that the simple map doesn't pay. (Three SwissTable rewrites — SWAR,
h2-tagged, and a real SSE pcmpeqb/pmovmskb group probe — were each measured and
each REGRESSED vs the simple map on this short-probe workload; the SwissTable's
advantage needs long probes / large maps, which knuc has neither.) Lesson: before
attributing a perf gap to the implementation, verify the two sides do equal work.

Caveat: fine native head-to-head cycle ratios (`c-nat` for arith/dot) are noisy
and omitted (`~`) — AVX-512 down-clocks the core, so sub-runs vary run to run;
the robust signals are the deterministic instruction parity, the baseline cycle
parity, and the large native speedup.

`logos-safe` (overflow checks on, not shown) costs ~3× the instructions of
`logos-release` on arithmetic loops (the per-op overflow branch blocks
vectorization) — the measured price of Logos's default safety. `fnv` overflows
by design so its safe build traps (correct); release/rustc both wrap and match.
