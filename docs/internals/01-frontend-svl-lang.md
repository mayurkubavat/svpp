# 01 — Clean-Room IEEE 1800-2023 Frontend (`libs/svl_lang`)

`libs/svl_lang` is `svl`'s own pure-C++23 (`-fno-exceptions -fno-rtti`) SystemVerilog compiler frontend. It has **zero third-party compiler dependencies** (no `slang`, no Rust FFI) and depends solely on `libs/svl_base`.

## Pipeline Architecture

```
  .sv source files + `-I` / `+incdir+` + `-D` / `+define+`
         │
         ▼
  ┌──────────────────┐   O(log L) byte-offset -> (file, line, col)
  │  SourceManager   │   include/svl/lang/source.hpp
  └────────┬─────────┘
           ▼
  ┌──────────────────┐   IEEE 1800-2023 §22 directives:
  │   Preprocessor   │   `include, `define (object & function-like),
  │                  │   `ifdef/`ifndef/`elsif/`else/`endif, `timescale
  └────────┬─────────┘   Preserves BOTH definition + expansion SourceLoc
           ▼
  ┌──────────────────┐   IEEE 1800-2023 §5 lexical scanner:
  │      Lexer       │   keywords, operators, 4-state sized/unsized literals,
  │                  │   escaped IDs (\foo.bar ), time/real/string literals
  └────────┬─────────┘
           ▼
  ┌──────────────────┐   Recursive-descent + Table 11-2 Pratt parser:
  │      Parser      │   modules, interfaces, modports, clocking, packages,
  │                  │   classes, gates, DPI-C, full stmt/expr grammar.
  └────────┬─────────┘   Explicitly rejects `rand`/`constraint`/`covergroup`
           ▼             with ErrorCode::kUnsupportedConstruct (exit code 4).
  ┌──────────────────┐   Compile-time constant evaluator (`Logic4` + `$clog2`),
  │    Elaborator    │   packed struct LSB bit offsets (IEEE §7.2.1),
  │                  │   `generate if/for` unrolling, hierarchy expansion.
  └────────┬─────────┘
           ▼
    ElaboratedDesign   ──► lowered by `libs/svl_frontend` into `svl_ir::SimDesign`
```

## Key Design Decisions

1. **Macro-Expansion Provenance (`SourceLoc`)**: Every token emitted from a `` `define `` carries both its macro definition `(file, line)` and its call site `(expansion_file, expansion_line)`. Downstream `svl_wavedb` and `SVL.app` use this directly to jump to the true source line.
2. **2-Token Lookahead Statement/Declaration Disambiguation**: Inside `begin..end`, `function`, and `task` bodies, SystemVerilog permits named-type variable declarations (`pkt_t pkt;`) alongside assignments (`pkt = ...;`). `Parser::IsNamedTypeBeforeIdent()` resolves this cleanly with pure token lookahead (`Ident [:: Ident] [#(...)] [. Ident] Ident`), avoiding fragile lexer/parser symbol-table feedback loops.
3. **Simulation-Only Scope Guardrail**: `rand`, `randc`, `constraint`, `covergroup`, `coverpoint`, and `cross` are first-class tokens rejected immediately with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`) and a clear IEEE message, rather than producing confusing syntax errors.
4. **Packed Struct Layout (`IEEE 1800-2023 §7.2.1`)**: Fields are laid out MSB-first (first declared field at the top bits, last declared field at bit `0`), recursively preserving nested `ResolvedStructField` bit offsets so `o2.inner.tag[2:1]` lowers cleanly to a bit-exact slice.
