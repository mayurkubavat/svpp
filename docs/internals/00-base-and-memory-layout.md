# `sv++` Internals — Layer 0: `svpp_base` & Memory Layout

`libs/svpp_base` is the root of `sv++`'s acyclic C++23 library DAG. It has **zero dependencies** on any higher simulator layer, compiles cleanly with `-fno-exceptions -fno-rtti`, and establishes the foundational data-layout invariants used by the `svlang/c++` lowering bridge (`svpp_frontend`), event scheduler (`svpp_sim`), waveform database (`svpp_wavedb`), and native SystemC/DPI/VPI bridges.

## Reading Order

1. **[ids.hpp](../../libs/svpp_base/include/svpp/base/ids.hpp)** — Strong 32-bit dense index wrappers (`SignalId`, `ScopeId`, `ProcessId`, `StmtId`, `ArrayId`, `ClassId`, `ObjectId`) preventing index-mixup bugs at compile time.
2. **[error.hpp](../../libs/svpp_base/include/svpp/base/error.hpp)** — Zero-exception error handling via C++23 `std::expected<T, svpp::Error>`, `SVPP_ASSIGN_OR_RETURN`, `SVPP_RETURN_IF_ERROR`, semantic CLI exit codes `0..5`, and Levenshtein `DidYouMean`.
3. **[diagnostic.hpp](../../libs/svpp_base/include/svpp/base/diagnostic.hpp)** & **[text_util.hpp](../../libs/svpp_base/include/svpp/base/text_util.hpp)** — Multi-diagnostic bag (`svpp.diagnostics/1`) with source locations, error codes, severity levels, and string/glob utilities.
4. **[arena.hpp](../../libs/svpp_base/include/svpp/base/arena.hpp)** — 4 MiB monotonic bump-pointer `Arena` for O(1) IR allocation and O(1) teardown.
5. **[logic4.hpp](../../libs/svpp_base/include/svpp/base/logic4.hpp)** — Planar 4-state `Logic4` encoding (`0=(0,0)`, `1=(1,0)`, `X=(0,1)`, `Z=(1,1)`), IEEE 1800-2023 §11 operators, and branchless word-parallel `ResolveTri`.
6. **[state_buffer.hpp](../../libs/svpp_base/include/svpp/base/state_buffer.hpp)** & **[state_buffer.cpp](../../libs/svpp_base/src/state_buffer.cpp)** — Flat SoA `StateBuffer` with orthogonal `force`/`release` planes and `alignas(128) PartitionWriteLog` eliminating P-core false sharing under Taskflow.
7. **[ui.hpp](../../libs/svpp_base/include/svpp/base/ui.hpp)** & **[ui.cpp](../../libs/svpp_base/src/ui.cpp)** — Semantic `UiState` (`svpp.ui_state/1`), `UiCommand`, `UiBridge`, and zero-socket atomic POSIX `FileMailboxUiBridge`.

## Next Layer

Continue to [01 — Frontend (`svlang/c++`) & Lowering (`svpp_frontend`)](01-frontend-svlang-bridge.md).
