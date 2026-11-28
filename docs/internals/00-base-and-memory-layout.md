# `svl` Internals — Layer 0: `svl_base` & Memory Layout

`libs/svl_base` is the root of `svl`'s acyclic C++23 library DAG. It has **zero dependencies** on any higher simulator layer, compiles cleanly with `-fno-exceptions -fno-rtti`, and establishes every foundational data-layout invariant used by the compiler frontend (`svl_lang`), event scheduler (`svl_sim`), waveform database (`svl_wavedb`), and native SystemC/DPI/VPI bridges.

## Reading Order

1. **[ids.hpp](../../libs/svl_base/include/svl/base/ids.hpp)** — Strong 32-bit dense index wrappers (`SignalId`, `ScopeId`, `ProcessId`, `StmtId`, `ArrayId`, `ClassId`, `ObjectId`) preventing index-mixup bugs at compile time.
2. **[error.hpp](../../libs/svl_base/include/svl/base/error.hpp)** — Google-style zero-exception error handling via C++23 `std::expected<T, svl::Error>`, `SVL_ASSIGN_OR_RETURN`, `SVL_CHECK`, semantic CLI exit codes `0..5`, and Levenshtein `DidYouMean`.
3. **[arena.hpp](../../libs/svl_base/include/svl/base/arena.hpp)** — 4 MiB monotonic bump-pointer `Arena` for O(1) AST/IR allocation and O(1) teardown.
4. **[logic4.hpp](../../libs/svl_base/include/svl/base/logic4.hpp)** — Planar 4-state `Logic4` encoding (`0=(0,0)`, `1=(1,0)`, `X=(0,1)`, `Z=(1,1)`), IEEE 1800-2023 §11 operators, and branchless word-parallel `ResolveTri`.
5. **[state_buffer.hpp](../../libs/svl_base/include/svl/base/state_buffer.hpp)** — Flat SoA `StateBuffer` with orthogonal `force`/`release` planes and `alignas(128) PartitionWriteLog` eliminating P-core false sharing under Taskflow.
6. **[ui.hpp](../../libs/svl_base/include/svl/base/ui.hpp)** — Chrome-DevTools-style `UiState` (`svl.ui_state/1`), `UiCommand`, `UiBridge`, and zero-socket atomic POSIX `FileMailboxUiBridge`.
