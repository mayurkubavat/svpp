# 01 — Frontend (`svlang/c++`) & Lowering (`libs/svpp_frontend`)

> **Source files:**
> - [`libs/svpp_frontend/include/svpp/frontend/lower.hpp`](../../libs/svpp_frontend/include/svpp/frontend/lower.hpp)
> - [`libs/svpp_frontend/include/svpp/frontend/gls_sdf.hpp`](../../libs/svpp_frontend/include/svpp/frontend/gls_sdf.hpp) & [`gls_sdf_timing.cpp`](../../libs/svpp_frontend/src/gls_sdf_timing.cpp)
> - [`libs/svpp_frontend/include/svpp/frontend/ip_protect.hpp`](../../libs/svpp_frontend/include/svpp/frontend/ip_protect.hpp) & [`ip_protect_1735.cpp`](../../libs/svpp_frontend/src/ip_protect_1735.cpp)
> - [`libs/svpp_frontend/include/svpp/frontend/separate_compile.hpp`](../../libs/svpp_frontend/include/svpp/frontend/separate_compile.hpp) & [`separate_compile.cpp`](../../libs/svpp_frontend/src/separate_compile.cpp) & [`incremental_elab.cpp`](../../libs/svpp_frontend/src/incremental_elab.cpp)

---

## 1. Pipeline Architecture

`sv++` compiles SystemVerilog through the shared C++23 `svlang/c++` frontend (`sv::base`, `sv::syntax`, `sv::sema`), consumed exclusively by `libs/svpp_frontend`. No other library under `libs/` may include `sv/syntax/*` or `sv/sema/*` headers (enforced by `scripts/gate.sh` Stage 4).

```text
  .sv / .svh / .v sources + `-I` / `+incdir+` + `-D` / `+define+` + `-F` / `-f`
         │
         ▼
  ┌─────────────────────┐   IEEE 1735 envelope detection & AES/RSA decryption
  │   ip_protect_1735   │   libs/svpp_frontend/src/ip_protect_1735.cpp
  └──────────┬──────────┘
             ▼
  ┌─────────────────────┐   O(log L) byte-offset -> (file, line, col)
  │      sv::base       │   SourceManager, diagnostics, 4-state integer utilities
  └──────────┬──────────┘
             ▼
  ┌─────────────────────┐   IEEE 1800-2023 §22 preprocessor (`include, `define,
  │     sv::syntax      │   `ifdef/`elsif/`else, `timescale) + full §5–§35
  └──────────┬──────────┘   recursive-descent / Pratt parser
             ▼
  ┌─────────────────────┐   Type checking, constant evaluation, parameter
  │      sv::sema       │   specialization, generate unrolling, package/class
  └──────────┬──────────┘   resolution, interface/modport/bind checking
             ▼
  ┌─────────────────────┐   AST/sema lowering into dense-indexed `svpp::ir::SimDesign`:
  │    svpp_frontend    │   - scopes, signals, nets, inout slice aliasing, arrays
  │  (lower_*.cpp)      │   - expressions, statements, classes, SVA, CRV, coverage
  │                     │   - GLS/UDP/SDF timing & specify-block annotation
  └──────────┬──────────┘
             ▼
       svpp::ir::SimDesign  ──► executed by `libs/svpp_sim` (zero AST dependency)
```

---

## 2. Key Lowering Responsibilities

1. **Strict Compiler / Runtime Decoupling:** `svpp_frontend` is the single bridge translating `sv::sema` elaborated trees into immutable `svpp::ir::SimDesign` tables. Once lowering completes, all frontend AST and symbol arenas are released before simulation begins.
2. **Macro-Expansion & Source Provenance (`SourceLoc`):** Lowered scopes, signals, statements, and branch conditions carry exact `(file_id, line, col)` coordinates so `svpp_wavedb`, `svpp_mcp`, and `svSource`/`svCone` trace directly to the original RTL line.
3. **Packed Struct & Union Layout (`IEEE 1800-2023 §7.2`):** Fields are laid out MSB-first with exact nested bit offsets so chained selects (e.g., `pkt.hdr.tag[2:1]`) lower to bit-exact slices.
4. **Separate Compilation & Incremental Elaboration (`separate_compile.hpp`):** Supports the 3-step `sv++ analyze` / `sv++ elaborate` / `sv++ simulate` flow, `-work`/`-L` logical libraries (`config_libmap.cpp`), and cached elaboration snapshots (`incremental_elab.cpp`).
5. **IEEE 1735 IP Protection (`ip_protect.hpp`):** Decrypts protected RTL envelopes in memory via `IpKeyStore` without leaking plaintext into diagnostics, waveforms, or logs.
6. **GLS & SDF Annotation (`gls_sdf.hpp`):** Lowers gate/switch primitives, UDPs (`gls_udp_lower.cpp`), `specify` path delays, and IEEE 1497 SDF timing annotations onto `SimDesign`.
7. **Build-Profile Construct Guardrails:** Under `--sim-only` (or when `SVPP_ENABLE_CRAVE=OFF`, `SVPP_ENABLE_FC4SC=OFF`, or `SVPP_ENABLE_LP=OFF`), restricted constructs (`rand`, `randc`, `constraint`, `covergroup`, `coverpoint`, `cross`) fail deterministically with `ErrorCode::kUnsupportedConstruct` (CLI exit code `4`).

## Next Layer

Continue to [02 — Simulation IR (`svpp_ir`) & Event Kernel (`svpp_sim`)](02-ir-and-event-kernel.md).
