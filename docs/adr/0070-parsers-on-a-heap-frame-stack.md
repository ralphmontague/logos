# ADR 0070. Generated parsers run on a heap frame stack, not on the system stack

Status: PROPOSED (Memoria reported the stack its generated SQL parser spends per level of nesting, 2027-01-01;
User asked that parsing not use the system stack at all but a data structure in the heap). Series `peg-stack`.

## Problem

A parser from `peg_gen_cpp` was recursive C++: a rule was a function, and GCC gave it one frame with room for
every alternative's locals. Memoria's SQL grammar spent about 24 kB of stack per parenthesis (111 kB under ASan);
a fiber of 8 MB ended at some hundreds of levels, a thread of 1 MB at about thirty, and the end was SIGSEGV, so
whoever sent the text could end a server. Memoria pre-counted the nesting against a constant measured by hand.

logosc had the same: 1000 nested parentheses ended in SIGSEGV in `SemaChecker::lower_expr` (about 8 kB a level),
3000 in the generated `rule_primary_expr_impl`.

## Decision

**D1. A rule that can recurse is a coroutine, and its frame lives on a heap stack.** A rule that can reach a
recursive rule (a rule on a cycle of the rule graph, or one that calls such a rule) is a C++20 coroutine,
`logos::peg::Rule<T>` (`include/logos/writ/peg_frames.hpp`). Its locals — captures, saved positions, fold
accumulators — are in its coroutine frame, and every frame comes from the parser's `FrameStack`: a LIFO stack of
64 KiB heap chunks, never moved while a parse runs, with an emptied chunk kept as a spare. A call of such a rule
is `co_await rule_x()`: the caller suspends and hands the callee to the parser's driver loop (`peg::run`), which
resumes one frame at a time; a finished rule hands its caller back the same way. No resume runs inside another,
so the system stack stays one frame deep however deep the text nests, whether or not the compiler turns the
transfer into a tail call. The compiler writes the frame and the resume points; the generated code is the same
as before except for `co_await` and `co_return`, so the trees are the same (`SRC_LINE`, `SRC_SPAN`, the memo
tables and `furthest_text()` included). A rule that reaches no recursive rule (a keyword alias, a token
sequence) stays a plain function. A memoized rule's wrapper answers a cache hit with a ready `Rule` and no frame.
Both modes, AST and value, do it.

**D2. The depth of a parse is a byte budget the caller gives.** `set_frame_limit(bytes)` (0: no limit but
memory), `%meta frame_limit: "64M"` in a grammar for its default, 64 MiB otherwise. Past it no frame is
allocated: the call is a failed match at once, every later call is too, no rule tries another alternative, and
the parse fails with `nested_too_deep()` true and the message "nested too deeply (the parser's frames reached
their limit of N bytes)". `frame_peak()` reports the most the frames held. A sub-parse of an imported grammar
(an embed) spends what is left of the outer budget, and running out there is running out in the outer parse.

**D3. logosc: the parser's budget, a large compiler stack, and sema's own check.** The passes after the parser
walk the tree recursively. logosc runs the compiler on a thread whose stack is reserved at 1 GiB (pages are
committed as touched; `LOGOS_STACK_SIZE_MB` overrides it), `logos.peg` keeps the 64 MiB frame budget (some 8000
levels of nesting), and `SemaChecker::lower_expr` refuses an expression whose tree recurses past a quarter of the
thread's stack, once, with "expression nested too deeply". That covers a tree the parser reads in a loop: a
left-deep `1 + 1 + .. + 1` of 100000 terms. The rest of the stack is for the passes after sema, which run only
on what sema accepted; at sema's limit (about 14000 terms) the program compiles to an object.

## Measured (2027-01-01)

- logos.peg: about 7 kB of heap frames per nested parenthesis; 100000 parentheses parse in 694 MB with no limit,
  and fail as nested too deeply with the default.
- Parse cost over the stdlib (295 files, 39 MB, five passes, clang 22 -O2): 69.3 → 76.1 G instructions (+10%),
  11.9 → 12.9 s (+8%).
- Compiling `logos_parser.cpp` (RelWithDebInfo flags): clang 22 155 → 220 s, 2.3 → 4.0 GB; GCC 16.2 213 → 282 s,
  2.9 → 4.2 GB. GCC's largest resume function has a 28 kB system-stack frame, once, not per level.

## Not yet

- Smaller frames. A coroutine frame holds every local live across a call, all alternatives' included (about
  7 kB a level for logos.peg): a frame per alternative, or captures that are not kept across calls, would cut the
  heap a level costs and raise the depth a budget admits.
- The parse's own cost, independent of this change: the memo tables are filled per rule per source byte (6% of a
  parse), and every token's text is interned as an arena string.
- `peg_gen_logos`, the Logos backend, still generates recursive parsers. Deferred by the user until async
  (ADR 0069) is done: its rules are to become `async fn`s whose recursion is boxed, the Logos counterpart of D1.
  The frame stack for that exists since ADR 0069 R6b: logos.mem.frames's `FrameStack::call` / `run`.

## Follow-up: nesting that costs memory quadratically (series nest-depth)

The gate's probes found nested `if` expressions costing logosc memory and time quadratically (8000 levels:
6.4 GB, 5.6 s; 20000 levels: 38 GB, 156 s), not a stack matter. Two causes, both in sema:

- Each branch join (`JoinBuilder`) snapshotted `cond_move_static_moves` of every scope frame, and the joins of
  the levels above were alive at once: N joins of N frames each. The snapshot is now sparse: sema keeps the
  indexes of the frames whose set is not empty (`static_move_frames_`), and a join saves and restores those.
- `retype_aggregate_lit_to` runs at every coercion site and walked the whole chain of `if`/`match`/block
  wrappers below the expression before a literal arm refused a target that was not a tuple, array or enum. It
  now answers such a target before the walk.

After: 8000 levels 0.6 GB, 1.2 s; 20000 levels 1.1 GB, 3.5 s. The gate compiles 8000 levels under 1.5 GB of
resident memory.

## Tests

`peg_gen_cpp_semantics` (PEGEN-SEM-010..015: 20000 levels parse, under 1 KiB of frames a level; 100000 over a
1 MiB budget fail as nested too deeply within it; a syntax error is not too deep; past the budget no other
alternative is tried; a deep memoized fold), `peg_gen_cpp_value` (the same for value mode),
`logos_00_deep_nesting` (`tests/logos/deep_nesting_gate.sh`: 100000 levels of parentheses, calls, unary minus,
blocks and a left-deep sum each give an error exit and the diagnostic, never a signal; 3000 to 5000 levels of
each compile; `if` nested 8000 deep compiles in under 1.5 GB).
