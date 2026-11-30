---
date: 2026-11-27
milestone: cpp-c1
tags: [svl, cpp23, svl-lang, lexer, preprocessor, parser, elaborator, ieee-1800-2023]
status: completed
---

# C++23 Migration Milestone C1: Clean-Room IEEE 1800-2023 Frontend (`libs/svl_lang`)

## Context & Goal
Milestone `C1` builds `svl`'s own pure-C++23 (`-std=c++23 -fno-exceptions -fno-rtti`) IEEE 1800-2023 SystemVerilog compiler frontend in `libs/svl_lang` with **zero third-party compiler dependencies** (no `slang`, no Rust FFI).

Delivered modules:
- `source.hpp/.cpp`: `SourceManager` with O(log L) byte-offset → `(file, line, col)` index and `+incdir+` / relative `` `include `` search.
- `token.hpp` + `lexer.hpp/.cpp`: IEEE 1800-2023 §5 lexical scanner (all keywords, 4-state sized/unsized/fill literals, time/real/string literals, escaped IDs, system IDs, directives).
- `preprocessor.hpp/.cpp`: IEEE 1800-2023 §22 preprocessor (`` `include ``, object & function-like `` `define `` with default args / `` `" `` / `` `` `` and macro-expansion `SourceLoc` provenance, `` `ifdef ``/`` `ifndef ``/`` `elsif ``/`` `else ``/`` `endif ``, `` `undef ``, `` `timescale ``).
- `ast.hpp` + `parser.hpp/.cpp`: Value-semantic `std::variant` AST + recursive-descent & Table 11-2 Pratt expression parser supporting modules, interfaces, modports, clocking blocks, packages, classes, functions/tasks, packed structs, enums, unpacked/dynamic/queue/associative arrays, gate primitives & gate arrays, DPI-C, and explicit `ErrorCode::kUnsupportedConstruct` rejection on `rand`/`randc`/`constraint`/`covergroup`.
- `elab.hpp/.cpp`: Compile-time constant evaluator (`Logic4` + `$clog2`/`$bits`), IEEE §7.2.1 MSB-first packed struct layout, `generate if/for` unrolling, parameterized hierarchy elaboration, and `DidYouMean` diagnostics.
- Companion architecture walkthrough: `docs/internals/01-frontend-svl-lang.md`.

## Key Catches
1. **Static analysis catches (`clang-tidy -warnings-as-errors=*`):** Caught a real `bugprone-use-after-move` latent bug on comma-separated parameterized module instantiations (`leaf #(.W(8)) u0(...), u1(...);`) and enforced unsigned arithmetic in constant-expression bitwise/shift ops plus 1-byte `TokenKind : uint8_t`.
2. **Real-world corpus proof:** Parsed all 28 SystemVerilog RTL & testbench files under `tests/fixtures/systemc/` (10 real hardware designs) plus complex multi-module/package/packed-struct/gate-array `eval_harness.py` designs cleanly under ASan/UBSan and TSan.

## Verification
Ran `./scripts/gate.sh` (all 6 stages passed, exit code 0):
- `13/13` GoogleTests passed across `dev`, `asan-ubsan`, `tsan`, and `release` (`0.06s` release).
- Zero `clang-format` diffs, zero `clang-tidy` warnings, strict acyclic `#include` DAG (`svl_base` ← `svl_lang`) verified.

## Next
Proceed to Milestone `C2`: `libs/svl_ir`, `libs/svl_frontend`, `libs/svl_sim` (IEEE 1800-2023 §4.4 event-driven kernel with Taskflow parallel backend, VCD dumper, wire/tri/inout, functions/tasks, packed structs, unpacked arrays + `$readmemh`/`$readmemb`), and `apps/svl` CLI with `eval_harness.py` **16/16** bit-exact oracle verification vs. `insim` and archived Rust `svl`.
