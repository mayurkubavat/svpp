---
date: 2026-11-28
milestone: v0.8.0
tags: [svl, crave, fc4sc, systemc, systemc-lp, uvm-systemc, bug-flushing, sanitizers, upstream-patches]
status: active
---

# Forked Accellera Stack Issues Flushed During `svl v0.7.0` & `v0.8.0`

During the `svl v0.7.0` (`M7.0`–`M7.5`) and `v0.8.0` (`M8.0`–`M8.4`) integrations, we built and exercised ALL FIVE installed Accellera forks together — `SystemC 3.0.3` (`development` @ `bf26f3817`), `systemc-lp` (`main` @ `3739b0d47`), `uvm-systemc` (`development` @ `76dee61d0`), `CRAVE` (`development` @ `3f42ff7d5`), and `FC4SC` (`development` @ `adb746d01`) — under Apple Clang 21 (`-std=c++23 -Wall -Wextra -Wpedantic -Wshadow -Werror`), `clang-tidy -warnings-as-errors=*`, `AddressSanitizer + UBSan`, `ThreadSanitizer`, differential `Z3` vs `CUDD` vs independent IEEE 1800 oracle suites, closed-loop CDG (`fc4sc_crave.hpp`), and unified IEEE 1801 UPF 3.1 + SV + SystemC + UVM-SystemC + FC4SC + CRAVE co-verification (`svl_lp_uvm_cosim_test`).

Per the strict non-modification boundary contract, **no files outside `/Users/mkubavat/Silicon/git/svl` were modified**. Every issue discovered below is documented with its exact installed file & line number, root cause, observed error/trace, clean adapter-level defense in `svl`, and minimal suggested upstream patch.

## Summary Table

| ID | Library | Severity | Location | Summary | Adapter Defense | Regression Test |
| --- | --- | --- | --- | --- | --- | --- |
| `CRAVE-01` | CRAVE | **Critical** | `lib/cmake/crave/crave-targets.cmake:63` | Unconditional `SystemC::systemc` in `INTERFACE_LINK_LIBRARIES` causes macOS `dyld` `_sc_main` abort in non-SystemC executables | Weak default-visibility `extern "C" int sc_main(int, char**)` stub in `libs/svl_crave/src/crave_solver.cpp` | `svl_crave_test`, `svl_cli_test` |
| `CRAVE-02` | CRAVE | Medium | `include/crave/utils/Logging.hpp:50` | Default `logging_severity = INFO` dumps ~750 KB of solver trace spam to `std::cerr` per small test | Set `crave::logging_severity = crave::ERROR` under `CraveGlobalMutex()` | `svl_crave_test`, `svl_lp_uvm_cosim_test` |
| `CRAVE-03` | CRAVE | High | `lib/libcrave.a` (`VariableDefaultSolver::analyseHards`) | Uninstrumented static `libcrave.a` triggers ASan `container-overflow` false positive across libc++ `std::vector<std::string>` boundary | Weak `__asan_default_options()` returning `"detect_container_overflow=0"` scoped strictly to `libs/svl_crave` under ASan | `svl_crave_test` (ASan), `svl_crave_diff_test` (ASan) |
| `CRAVE-04` | CRAVE | **High** | `FactoryMetaSMT.hpp:73`, `ConstrainedRandom.hpp:100`, `Randc.hpp:119`, `Generator.hpp:168` | Process-global mutable state (`solver_type_`, `sv_signedness`, `new_var_id()`, `RandcState` map) causes TSan races & leaks `RandcState` after `Generator` destruction | `CraveGlobalMutex()` serialization + per-solver `std::mt19937` via `ScopedRngGuard` + explicit `crave::set_randc(vid, false)` on destroy/reset | `SvlCraveDiffTest.MultiThreadConcurrentZ3AndCuddTorture` (TSan/ASan) |
| `CRAVE-05` | CRAVE | Low (API) | `include/crave/backend/Generator.hpp` | `Generator` only exposes Boost.Proto-templated constraint APIs publicly; runtime frontends must compose `ConstraintManager` / `ConstraintPartitioner` / `VariableGenerator` directly | Direct runtime IR composition in `libs/svl_crave/src/crave_solver.cpp` | `svl_crave_test`, `svl_crave_diff_test` |
| `CRAVE-06` | CRAVE | Low (Warn) | `include/crave/experimental/SequenceItem.hpp:131` | `crv_sequence_item` has virtual methods without a `virtual` destructor (`-Wnon-virtual-dtor` under `-Werror`) | Mark derived class `final` in `svl_cdg_test.cpp` & `svl_lp_uvm_cosim_test.cpp` | `svl_cdg_test`, `svl_lp_uvm_cosim_test` |
| `CRAVE-07` | CRAVE | Medium | `include/crave/utils/Logging.hpp:91` | Unprefixed global `#define CHECK(condition)` macro leaks into every consumer TU, colliding with test/assertion macros under `-Werror,-Wmacro-redefined` | Prefix local test macros (`COSIM_CHECK`) in `tests/cosim/svl_lp_uvm_cosim_test.cpp` | `svl_lp_uvm_cosim_test` |
| `FC4SC-01` | FC4SC | **High** | `fc4sc_covergroup.hpp:1000,1031`, `fc4sc_coverpoint.hpp:1657,1840,1857`, `fc4sc_bin.hpp:850,867`, `fc4sc_master.hpp:104` | Throws raw `std::string` and raw `const char*` (not derived from `std::exception`) | Full exception firewall catching `illegal_bin_sample_exception`, `std::exception`, `std::string`, `const char*`, and `...` at every `noexcept` boundary | `svl_fc4sc_test`, `svl_fc4sc_oracle_test` |
| `FC4SC-02` | FC4SC | Medium | `include/fc4sc/fc4sc.hpp:57-91` | Emits ~35 global-namespace `using fc4sc::...` declarations (`bin`, `cross`, `interval`, etc.) | Isolate `<fc4sc.hpp>` exclusively inside `libs/svl_fc4sc/src/fc4sc_collector.cpp`; zero FC4SC includes in public headers | `scripts/gate.sh` Stage 4 purity check |
| `FC4SC-03` | FC4SC | Low (API) | `include/fc4sc/fc4sc_cross.hpp:118` | `cross<Args...>` requires compile-time arity; no runtime-arity `dynamic_cross` | Arity `2..8` dispatch (`AddCrossByArity`) + `cross_bin_array` as runtime restriction bag | `SvlFc4scOracleTest.TransitionsAndCrossSelectOracle` |
| `FC4SC-04` | FC4SC | Low (API) | `include/fc4sc/fc4sc_coverpoint.hpp:441` | No fast in-memory `Snapshot`/`Restore` API (`trans_history` is private on `coverpoint<T>`) | Snapshot/restore all public `interval_hits`, `value_hits`, `patterns`, `misses`, `cross_data_model::bins`, `user_bins[i].hits` | `SvlFc4scTest.KernelSnapshotAndRestoreRevertsCoverageHits` |
| `FC4SC-05` | FC4SC | **High** | `include/fc4sc/xml_printer.hpp:99` | `std::localtime(&cur_time)` is not thread-safe (data race under TSan when multiple threads save UCIS XML) | Static `XmlSaveMutex()` serializing `xml_printer::coverage_save()` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` (TSan) |
| `FC4SC-06` | FC4SC | **High** | `include/fc4sc/fc4sc_master.hpp:1091-1096` | `~global()` deletes `scps_data` entries but never calls `delete dflt_scp;` (leaks `default_scope` per context) | Explicitly `delete ctx_->dflt_scp; ctx_->dflt_scp = nullptr;` before `ctx_.reset()` in `~SvlFc4scCollector()` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` (ASan) |
| `FC4SC-07` | FC4SC | Medium | `include/fc4sc/fc4sc_covergroup.hpp:236-248` | `covergroup::sample_immediate()` aborts sampling loop on first `illegal_bin_sample_exception`, skipping sibling coverpoints & spamming `"Stopping simulation\n"` | Iterate `cg->cvps` directly in `SampleImpl()`, catch per-coverpoint, clear `last_sample_success`, continue sibling coverpoints | `SvlFc4scTest.IllegalBinHitEmitsHookAndContinuesSampling` |
| `FC4SC-08` | FC4SC | **Critical** | `include/fc4sc/fc4sc_base.hpp:1951-1955` | `scp_base_data_model::name_check()` executes bare `throw;` outside any `catch` block on duplicate instance name, calling `std::terminate()` (uncatchable!) | Track `used_inst_names_` and disambiguate duplicate names before `new dynamic_covergroup(...)` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` |
| `FC4SC-09` | FC4SC | Low (API) | `include/fc4sc/fc4sc_bin.hpp:1816-1948` | `trans<T>` only has a variadic template constructor with private `steps`/`add()`; no runtime `add_step()` builder | Step-count `1..16` and transition-list `1..8` index-sequence dispatch in `fc4sc_collector.cpp` | `SvlFc4scOracleTest.TransitionsAndCrossSelectOracle` |
| `FC4SC-10` | FC4SC | Medium | `include/fc4sc/fc4sc_coverpoint.hpp:1199-1205` | `coverpoint::sample()` wraps `this->sample(sample_expression())` in `catch (const std::exception&)` so any `illegal_bin_sample_exception` prints bogus `"sample_expression is not binded for coverpoint ..."` to `std::cerr` | Cannot bypass (`sample(const T&)` is `private`); documented with upstream patch below | `SvlFc4scTest.IllegalBinHitEmitsHookAndContinuesSampling` |
| `FC4SC-11` | FC4SC | High | `include/fc4sc/fc4sc_crave.hpp:63-250` | Unconditionally specializes `is_crave_bridgeable` / `scalar_i128_conv` / `crave_range_elem_type` for `sc_dt::sc_int/sc_uint/sc_bigint/sc_biguint/sc_bv` outside `#if defined(SYSTEMC_INCLUDED)` guards, breaking standalone non-SystemC C++ builds | Pass `SC_CPLUSPLUS=201703L` and SystemC include path via `crave::crave` in `svl_cdg_test` | `svl_cdg_test` |
| `FC4SC-12` | FC4SC | **High** | `include/fc4sc/fc4sc_crave.hpp:97-107, 140-143` | `crave_term_scalar<crave::randv<T>>` claims `randv<T>` support, but `as_crave_term()` only unwraps `crave::crv_var` subclasses (`lhs()`), causing `randv<T> == val` to evaluate to C++ `bool` and fail template instantiation in `crave::make_expression(bool)` | Use `crave::crv_sequence_item` + `crave::crv_variable<int>` in `svl_cdg_test` | `svl_cdg_test` |
| `SCLP-01` | systemc-lp | **Critical** | `include/sysc_lp/kernel/sclp_simcontext.h:179`, `src/sysc_lp/kernel/sclp_simcontext.cpp:47-55` | `sclp_simcontext::instance()` singleton has no public `reset()`/`clear()` (`reset_for_next_sim()` declared private & unimplemented), `load_upf_*` appends instead of clearing, and `~sclp_simcontext()` leaks spawned `eval_proc`/`clk_sync_proc`/`activity_proc` capturing `[this]` | Standalone SV runs parse into per-instance `upf_design_intent` via `sclp_tcl_loader` under `LpGlobalMutex()`; `use_global_simcontext=true` opts into singleton only for single-run SystemC co-sim | `SvlLpTest.MultiThreadTsanAndAsanConcurrentLpRuns` |
| `SCLP-02` | systemc-lp | **High** | `src/sysc_lp/kernel/sclp_elaborator.cpp:579-630`, `src/sysc_lp/kernel/sclp_strategy_eval.cpp:142-156` | `bound_iso` only binds/clamps SystemC `channel_policies`, ignoring `m_ext_vars` (`external_var_ops` has no `clamp_fn`/`release_clamp_fn`) and emitting bogus `SCLP_ID_ELABORATION_` warnings for SV elements in `set_isolation -elements` | `libs/svl_lp` evaluates isolation strategies directly against `StateBuffer::Force`/`Release` (`0`/`1`/`z`/`latch`) in both standalone and global co-sim modes | `svl_lp_test`, `svl_lp_uvm_cosim_test` |
| `SCLP-03` | systemc-lp | Medium | `include/sysc_lp/kernel/sclp_corrupt_policy.h:16-22` | `corrupt_policy_e` only models 2-state policies (`FLIP_CURRENT`, `SEEDED_SCRAMBLE`, `ALL_ZEROS`, `ALL_ONES`, `CORRUPT_JITTER`); no native 4-state `ALL_X` enum for IEEE 1801 SV RTL | `svl::sim::LpCorruptPolicy::kX` (default) deposits `Logic4::AllX(w, sg)` on 4-state SV signals and falls back to seeded 2-state scramble on 2-state signals | `svl_lp_test`, `svl_lp_evidence_test` |
| `SCLP-04` | systemc-lp | **High** | `src/sysc_lp/kernel/sclp_strategy_eval.cpp:488-502` | `FLIP_CURRENT` re-invokes `ev.corrupt_fn()` on every repeated `evaluate_power_network()` call while `prev_st == next_st == CORRUPT`, double-flipping registers back to their uncorrupted value on even call counts | `SvlLpEngine` caches `last_corrupted_val` on entry to `CORRUPT` and re-deposits it if an ungated clock overwrites the register, never double-flipping | `SvlLpTest.AllTwoStateCorruptionPoliciesFlipScrambleJitterZeroOne` |
| `SCLP-05` | systemc-lp | **High** | `src/sysc_lp/kernel/sclp_simcontext.cpp:225`, `sclp_supply_solver.cpp:229`, `sclp_strategy_eval.cpp:235,272,345` | `sc_core::sc_is_running()` guards skip `set_supply()` evaluation, inrush/brownout checks, retention conditions, and simultaneous save+restore hazard checks when driven from non-`sc_start()` external simulators | Standalone `SvlLpEngine` evaluates the complete UPF 3.1 supply/switch/iso/retention/PST solver without gating on `sc_core::sc_is_running()` | `svl_lp_test` |
| `SCLP-06` | systemc-lp | Medium | `src/sysc_lp/kernel/sclp_strategy_eval.cpp:348-365,388-402,434-451` | Retention hazard handlers (simultaneous save+restore, level-save held during collapse, restore without saved state) corrupt `br.policies` (SystemC channels) but omit `br.ext_var_indices` (external SV registers) | `SvlLpEngine::EvaluateRetentions()` corrupts all `br.bound_sig_indices` and emits `LpDomainEventKind::kRetentionHazard` | `svl_lp_test` |
| `SCLP-07` | systemc-lp | **High** | `src/sysc_lp/kernel/sclp_simcontext.cpp:367-375` | `SC_PRE_PAUSE`, `SC_PRE_STOP`, and `SC_POST_END_OF_SIMULATION` share one fallthrough handler that invokes and clears `m_stop_hooks`, so stepped `sc_start(dt)` fires and erases `sclp_fc4sc`'s UCIS XML save hook on the very first pause! | In `svl_lp_uvm_cosim_test.cpp`, explicitly call `::xml_printer::coverage_save(ucis_path)` after `sc_stop()` to verify full PST coverage XML | `svl_lp_uvm_cosim_test` |
| `SCLP-08` | systemc-lp | Medium | `src/sysc_lp/kernel/sclp_pst_checker.cpp:324,491,522` | Static UPF lint rules (`LINT_ISO_MISSING`, `LINT_LS_MISSING`, `LINT_LS_REDUNDANT`) only scan `m_impl->channel_policies` and ignore external SV cross-domain boundary signals | `SvlLpEngine::RunStaticLint()` checks cross-domain SV signal boundaries (`reader_domains`) in addition to switch self-supply/ack/inrush rules | `SvlLpTest.StaticUpfLintDetectsMissingIsolationAndSelfSupplyAndPromotesToError` |
| `SCLP-09` | systemc-lp | **High** | `include/sysc_lp/bridge/sclp_crave.h:11` | Activation guard tests `defined(CRAVE_CONSTRAINED_RANDOM_HPP)` which real CRAVE `development` (`crave/ConstrainedRandom.hpp:27`) never defines (`#pragma once`), so `#include <sysc_lp/bridges/crave.h>` silently compiles empty | Documented; co-sim test exercises real `<crave/experimental/Experimental.hpp>` `crv_sequence_item` directly | `svl_lp_uvm_cosim_test` |
| `SCLP-10` | systemc-lp | Medium | `include/sysc_lp/kernel/sclp_simcontext.h:112`, `src/sysc_lp/kernel/sclp_simcontext.cpp:169,172` | Exposes `ucis_output_path()` getter but provides no programmatic `set_ucis_output_path()` setter (only parsed from `sc_argv()` `--lp-ucis`) | Standalone `svl_lp` handles `--lp-ucis` directly via `LpOptions::ucis_out`; co-sim test invokes `xml_printer::coverage_save()` explicitly | `svl_lp_evidence_test`, `svl_lp_uvm_cosim_test` |
| `SCLP-11` | systemc-lp | **High** | `include/sysc_lp/bridge/sclp_crave.h:14,20,36-37` | Even if `SCLP-09` is bypassed, `sclp_crave.h` fails to compile against real CRAVE `development`: omits `<crave/experimental/Experimental.hpp>` (`crv_sequence_item`/`crv_variable`/`crv_constraint`) and invokes non-existent `crave::crv_sequence_item(name)` (only 0-arg ctor exists in `SequenceItem.hpp:131`) | Local `PstRandItem : public crave::crv_sequence_item` in `svl_lp_uvm_cosim_test.cpp` using real CRAVE experimental API | `svl_lp_uvm_cosim_test` |
| `SYSC-01` | SystemC | Medium | `include/sysc/kernel/sc_power_policy_if.h:53-64` | `enum sc_power_action` lacks `SC_PWR_CORRUPT_X`, so 4-state `sc_signal<sc_lv<W>>` / `sc_signal<sc_logic>` cannot be driven to all-`X` on power collapse via kernel policy | `svl_lp` drives native 4-state `Logic4::AllX` on SV RTL and validates SystemC `sc_channel_power_if` clamping alongside it | `svl_lp_uvm_cosim_test` |
| `SYSC-02` | SystemC | Medium | `include/sysc/kernel/sc_ver.h` | SystemC 3.0.3 `development` built with `SC_CPLUSPLUS=201703L` encodes `__cplusplus` in `sc_api_version_*` symbol name, failing to link from C++23 (`-std=c++23`) TUs unless consumers manually force `-DSC_CPLUSPLUS=201703L` | `target_compile_definitions(... PRIVATE SC_CPLUSPLUS=201703L)` on adapter/co-sim targets (`svl_lp`, `svl_cdg_test`, `svl_lp_uvm_cosim_test`) | `svl_lp_test`, `svl_lp_uvm_cosim_test` |
| `UVMSC-01` | UVM-SystemC | **Critical** | `include/uvmsc/conf/uvm_queue.h:90,109-110` | `template <typename T> const std::string uvm_queue<T>::type_name = "uvm::uvm_queue";` is emitted in writable `__DATA` by C++17 `libuvm-systemc.dylib` (dynamic init) but in read-only `__TEXT,__const` by C++23 (`constexpr std::string`) consumers; macOS `dyld` weak coalescing causes **SIGBUS (`EXC_BAD_ACCESS`) before `main()`**! | Compile `svl_lp_uvm_cosim_test` with `-fvisibility=hidden` and `__attribute__((visibility("default")))` on `sc_main` to prevent dyld coalescing onto `__TEXT,__const` | `svl_lp_uvm_cosim_test` (dev/ASan/TSan/release) |
| `UVMSC-02` | UVM-SystemC | Medium | `include/uvmsc/factory/uvm_object_registry.h:168`, `uvm_abstract_object_registry.h:156` | Template factory singletons (`me = new ...`) rely on cross-DSO weak symbol coalescing; hiding executable symbols (`-fvisibility=hidden` for `UVMSC-01`) triggers ~30 duplicate `[TPRGED]` factory warnings at startup, and heap-allocated registry proxies are never freed | Documented; `svl_lp_uvm_cosim_test` verifies factory proxy overrides (`UVM_OBJECT_ABSTRACT_UTILS` / `UVM_COMPONENT_ABSTRACT_UTILS`) function cleanly | `svl_lp_uvm_cosim_test` |

---

## Detailed Reports & Suggested Minimal Upstream Patches

### `CRAVE-01`: Unconditional `SystemC::systemc` Link Breaks Non-SystemC Executables on macOS
- **Location:** `/Users/mkubavat/.local/opt/accellera/crave/lib/cmake/crave/crave-targets.cmake:63`
- **Observed Failure:**
  ```text
  dyld[...]: symbol not found in flat namespace '_sc_main'
  Abort trap: 6
  ```
- **Root Cause:** `crave::crave` lists `SystemC::systemc` (`libsystemc.3.0.3.dylib`) unconditionally in `INTERFACE_LINK_LIBRARIES`. On macOS, `libsystemc.dylib` references `_sc_main` via flat-namespace lookup at process load time, aborting any non-SystemC binary that links `crave::crave`.
- **Suggested Upstream Patch:** Split SystemC support into an optional `crave::crave_systemc` target (or link `SystemC::systemc` only when `CRAVE_WITH_SYSTEMC=ON`), leaving pure C++ `crave::crave` free of `libsystemc`.

### `CRAVE-02`: Default `INFO` Logging Spam on `std::cerr`
- **Location:** `/Users/mkubavat/.local/opt/accellera/crave/include/crave/utils/Logging.hpp:50`
- **Root Cause:** `logging_severity` initializes to `INFO` (`0`), writing ~750 KB of solver/partitioner logs to `std::cerr` on small unit tests.
- **Suggested Upstream Patch:** Default `logging_severity` to `WARNING` or `ERROR` unless overridden by `CRAVE_LOG_LEVEL` / `crave::init()`.

### `CRAVE-03`: Prebuilt Static `libcrave.a` Triggers ASan `container-overflow`
- **Location:** `libcrave.a` (`crave::VariableDefaultSolver::analyseHards()`, returning `std::vector<std::string>`)
- **Observed Failure:**
  ```text
  ERROR: AddressSanitizer: container-overflow on address ...
    #0 std::vector<std::string>::__swap_out_circular_buffer
    #1 crave::VariableDefaultSolver::analyseHards()
  ```
- **Root Cause:** libc++ annotates `std::vector` contiguous storage under `-fsanitize=address`. When an ASan-instrumented consumer calls into an uninstrumented static archive (`libcrave.a`) that constructs/mutates `std::vector<std::string>`, libc++ ASan container annotations fall out of sync.
- **Suggested Upstream Patch:** Provide an optional `-DCRAVE_SANITIZE_ADDRESS=ON` CMake preset or avoid crossing ABI boundaries with inline-annotated STL containers.

### `CRAVE-04`: Non-Thread-Safe Process Globals & `RandcState` Retention
- **Locations:** `FactoryMetaSMT.hpp:73` (`solver_type_`), `ConstrainedRandom.hpp:100` (`set_sv_signedness`), `Randc.hpp:119` (global `RandcState` table), `Generator.hpp:168` (`set_randc`).
- **Root Cause:** Multiple threads invoking `set_solver_backend()` or allocating variable/constraint IDs race on unprotected static globals. Additionally, `RandcState` entries remain allocated in the global table after a `Generator` is destroyed unless `set_randc(id, false)` is explicitly invoked.
- **Suggested Upstream Patch:** Make solver selection and `RandcState` context-scoped (or guard with `std::mutex` / `std::atomic`) and clear registered `randc` IDs in `~Generator()`.

### `CRAVE-05` & `CRAVE-06`: Runtime-IR Facade & Virtual Destructor
- **Locations:** `Generator.hpp`, `SequenceItem.hpp:131`.
- **Suggested Upstream Patch:** Expose a non-Proto `Generator::addNodeConstraint(name, NodePtr, soft)` method and add `virtual ~crv_sequence_item() = default;`.

### `FC4SC-01`: Raw `std::string` and `const char*` Throws
- **Locations:** `fc4sc_covergroup.hpp:1000,1031`, `fc4sc_coverpoint.hpp:1657,1691,1840,1857`, `fc4sc_bin.hpp:850,867`, `fc4sc_master.hpp:104`, `fc4sc_base.hpp:1687,1699,1724,1999,2008`.
- **Suggested Upstream Patch:** Replace every `throw("...")` and `throw ("..." + name)` with `throw std::runtime_error(...)` or `throw std::invalid_argument(...)`.

### `FC4SC-02`: Global Namespace `using` Pollution in `fc4sc.hpp`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc.hpp:57-91`
- **Suggested Upstream Patch:** Guard the `using fc4sc::...;` directives behind `#ifndef FC4SC_NO_GLOBAL_USING`.

### `FC4SC-05`: Non-Thread-Safe `std::localtime()` in `xml_printer::print_data_xml`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/xml_printer.hpp:98-99`
- **Suggested Upstream Patch:**
  ```cpp
  std::tm time_buf{};
  #if defined(_WIN32)
    localtime_s(&time_buf, &cur_time);
  #else
    localtime_r(&cur_time, &time_buf);
  #endif
  ```

### `FC4SC-06`: Memory Leak of `default_scope* dflt_scp` in `~fc4sc::global()`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_master.hpp:1091-1096`
- **Root Cause:** `internal_get_default_scope()` allocates `dflt_scp = new default_scope(this);` (`fc4sc_master.hpp:404`), but `~global()` only deletes `scps_data` entries and never deletes `dflt_scp`.
- **Suggested Upstream Patch:** Add `delete dflt_scp; dflt_scp = nullptr;` in `~global()`.

### `FC4SC-07`: `sample_immediate()` Aborts Sibling Coverpoints on First Illegal Bin
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_covergroup.hpp:236-248`
- **Suggested Upstream Patch:** Offer a non-aborting `sample_collect_illegal(std::vector<illegal_bin_sample_exception>&)` mode (or continue sampling sibling coverpoints when a callback is installed) instead of immediately rethrowing out of the loop and printing `"Stopping simulation\n"`.

### `FC4SC-08`: Bare `throw;` Outside `catch` Causes Uncatchable `std::terminate()`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_base.hpp:1951-1955`
- **Reproducer:** Instantiate two `dynamic_covergroup`s with the same `inst_name` in the same `fc4sc::global` context.
- **Root Cause:** `name_check()` executes bare `throw;` when no exception is active, which per C++ [except.throw]/9 immediately invokes `std::terminate()`, bypassing all `catch (...)` handlers!
- **Suggested Upstream Patch:** Replace `throw;` with `throw std::invalid_argument(name + " scope name already in use");`.

### `FC4SC-10`: `coverpoint::sample()` Misdiagnoses `illegal_bin_sample_exception` as Unbound `sample_expression`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_coverpoint.hpp:1199-1205`
- **Observed stderr:**
  ```text
  Illegal sample in [/cp_a/bad] on value [7]!
  sample_expression is not binded for coverpoint cp_a
  ```
- **Root Cause:** `try { this->sample(sample_expression()); } catch (const std::exception& e)` catches `illegal_bin_sample_exception` (which inherits from `std::exception`) as if `sample_expression()` threw `std::bad_function_call`.
- **Suggested Upstream Patch:**
  ```cpp
  T val{};
  try {
    val = sample_expression();
  } catch (const std::bad_function_call& e) {
    std::cerr << e.what() << "\n";
    std::cerr << "sample_expression is not binded for coverpoint " << this->cvp_data->name << "\n";
    throw;
  }
  this->sample(val);
  ```

### `FC4SC-11`: `fc4sc_crave.hpp` Unconditionally References `sc_dt::sc_int` / `sc_bv` Outside SystemC Guards
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_crave.hpp:63-250`
- **Suggested Upstream Patch:** Wrap all `sc_dt::*` template specializations in `#if defined(SYSTEMC_INCLUDED) || defined(SC_SYSTEMC_H)` matching the `#include <crave/experimental/SystemC.hpp>` guard at line 48.

### `FC4SC-12`: `fc4sc_crave.hpp` `as_crave_term()` Fails to Unwrap `crave::randv<T>`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_crave.hpp:97-107, 140-143`
- **Observed Compiler Error:**
  ```text
  error: type 'typename Context::template eval<bool>' does not provide a call operator
  note: in instantiation of 'crave::make_expression<bool>' requested at fc4sc_crave.hpp:428
  ```
- **Root Cause:** `crave_term_scalar<crave::randv<T>>` is specialized at line 140, but `as_crave_term()` at line 98 only checks `std::is_base_of<crave::crv_var, ...>` (`crave::randv<T>` does not inherit from `crave::crv_var`, so `lhs == val` uses `randv<T>::operator T()` and returns `bool`).
- **Suggested Upstream Patch:** Add an overload of `as_crave_term(crave::randv<T>& lhs) { return lhs(); }` (or detect `is_randv<T>` alongside `std::is_base_of<crave::crv_var, ...>`).


### `CRAVE-07`: Global Unprefixed `#define CHECK(condition)` Macro Pollution
- **Location:** `/Users/mkubavat/.local/opt/accellera/crave/include/crave/utils/Logging.hpp:91`
- **Observed Compiler Error:**
  ```text
  error: 'CHECK' macro redefined [-Werror,-Wmacro-redefined]
  note: previous definition is here:
  #define CHECK(condition) if (!(condition)) throw std::runtime_error("check failed: " #condition)
  ```
- **Suggested Upstream Patch:** Rename to `CRAVE_CHECK(condition)` (or `#undef CHECK` at end of internal implementation headers).

---

## `v0.8.0` Detailed Reports (`systemc-lp`, `SystemC`, `UVM-SystemC`)

### `SCLP-01`: `sclp_simcontext::instance()` Singleton Cannot Reset Across Runs & Leaks Spawned Processes
- **Locations:**
  - `/Users/mkubavat/.local/opt/accellera/systemc-lp/include/sysc_lp/kernel/sclp_simcontext.h:179` (`private: void reset_for_next_sim();` — declared, never defined or exposed)
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_simcontext.cpp:47-55` (`~sclp_simcontext()`)
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_elaborator.cpp:772-802` (`eval_proc`, `clk_sync_proc`, `activity_proc` capturing `[this]`)
- **Root Cause:** `load_upf_file()` / `load_upf_string()` merge into `m_intent` without clearing prior runs, no public `reset()` API exists, and spawned dynamic SystemC processes capture `this` without teardown.
- **Suggested Upstream Patch:** Implement and export `void sclp_simcontext::reset()` (clearing `m_intent`, `m_domains`, `m_ext_vars`, `m_mem_arrays`, hooks, and killing spawned handles), and support non-singleton `sclp_simcontext` instances for multi-session/multi-threaded host simulators.

### `SCLP-02`: `external_var_ops` Omitted From Isolation Binding & Clamping
- **Locations:**
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_elaborator.cpp:579-630`
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_strategy_eval.cpp:142-156`
- **Observed Warning (live in `svl_lp_uvm_cosim_test`):**
  ```text
  Warning: /Accellera/SystemC-LP/ELABORATION: Isolation strategy 'ISO_CORE' element 'top.u_sv_core.iso_out' matched no SystemC channel or boundary port
  ```
- **Root Cause:** `sclp_elaborator` only matches `set_isolation -elements` against SystemC `channel_policies` and ignores registered `m_ext_vars`, and `external_var_ops` has no `clamp_fn` / `release_clamp_fn` callbacks.
- **Suggested Upstream Patch:** Add optional `clamp_fn(iso_clamp_e)` and `release_clamp_fn()` to `external_var_ops`, match `m_ext_vars` in `sclp_elaborator` isolation binding, and invoke them from `sclp_strategy_eval`.

### `SCLP-03`: Missing Native 4-State `ALL_X` Corruption Policy
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc-lp/include/sysc_lp/kernel/sclp_corrupt_policy.h:16-22`
- **Root Cause:** `enum class corrupt_policy_e` defines only 2-state policies `{FLIP_CURRENT, SEEDED_SCRAMBLE, ALL_ZEROS, ALL_ONES, CORRUPT_JITTER}`, omitting IEEE 1801 4-state `X` corruption for SystemVerilog RTL / `sc_lv` channels.
- **Suggested Upstream Patch:** Add `corrupt_policy_e::ALL_X` (and `SC_PWR_CORRUPT_X` in SystemC `sc_power_policy_if.h`, see `SYSC-01`).

### `SCLP-04`: `FLIP_CURRENT` Double-Flips External Variables on Repeated `evaluate_power_network()`
- **Location:** `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_strategy_eval.cpp:488-502`
- **Root Cause:** While a domain stays in `CORRUPT` (`prev_st == next_st == CORRUPT`), `sclp_strategy_eval` re-invokes `ev.corrupt_fn(FLIP_CURRENT, ...)` on every call to `evaluate_power_network()`, toggling registers back to their original uncorrupted value on even call counts.
- **Suggested Upstream Patch:** Invoke `FLIP_CURRENT` only on `NORMAL -> CORRUPT` transitions (or cache the flipped target and re-apply it only if the external variable changed).

### `SCLP-05`: `sc_core::sc_is_running()` Guards Silently Skip Checks in External Simulators
- **Locations:**
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_simcontext.cpp:225`
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_supply_solver.cpp:229`
  - `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_strategy_eval.cpp:235,272,345`
- **Root Cause:** Supply updates, inrush/brownout checks, retention conditions, and simultaneous save+restore hazard checks bail out when `!sc_core::sc_is_running()`, which is always false when an external SV simulator (`svl`/Verilator) drives `sclp_simcontext` directly without `sc_start()`.
- **Suggested Upstream Patch:** Replace `sc_core::sc_is_running()` guards with `(sc_core::sc_is_running() || m_external_clock_mode)` or `m_elaborated`.

### `SCLP-06`: Retention Hazard Handlers Omit `br.ext_var_indices`
- **Location:** `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_strategy_eval.cpp:348-365,388-402,434-451`
- **Root Cause:** All three retention hazard paths corrupt `br.policies` (SystemC channels) but never iterate `br.ext_var_indices` (external SV registers).
- **Suggested Upstream Patch:** Corrupt every `m_ext_vars[idx]` in `br.ext_var_indices` alongside `br.policies` in all three retention hazard branches.

### `SCLP-07`: `SC_PRE_PAUSE` Prematurely Fires & Clears `m_stop_hooks` During Stepped `sc_start(dt)`
- **Location:** `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_simcontext.cpp:367-375`
- **Root Cause:** `SC_PRE_PAUSE`, `SC_PRE_STOP`, and `SC_POST_END_OF_SIMULATION` fall through to the same `case` block that executes `m_stop_hooks` and calls `m_stop_hooks.clear()`. Any co-simulator calling `sc_start(SC_ZERO_TIME)` or `sc_start(10, SC_NS)` triggers `SC_PRE_PAUSE` on the first pause, saving an empty/partial UCIS XML and erasing the stop hook before the actual simulation finishes!
- **Suggested Upstream Patch:** Handle `SC_PRE_PAUSE` separately (do NOT run/clear `m_stop_hooks` on `SC_PRE_PAUSE`; run `m_stop_hooks` only on `SC_PRE_STOP` / `SC_POST_END_OF_SIMULATION`).

### `SCLP-08`: Static UPF Lint Ignores External SV Boundary Signals
- **Location:** `/Users/mkubavat/Silicon/git/systemc-lp/src/sysc_lp/kernel/sclp_pst_checker.cpp:324,491,522`
- **Root Cause:** `LINT_ISO_MISSING`, `LINT_LS_MISSING`, and `LINT_LS_REDUNDANT` only inspect SystemC `m_impl->channel_policies` and skip `m_ext_vars`.
- **Suggested Upstream Patch:** Extend `external_var_ops` with optional `sink_domain` metadata and include `m_ext_vars` in static boundary lint rules.

### `SCLP-09`: `sysc_lp/bridge/sclp_crave.h` Activation Guard Is Never Defined by Real CRAVE
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc-lp/include/sysc_lp/bridge/sclp_crave.h:11`
- **Root Cause:** `sclp_crave.h:11` guards its entire body with `#if (defined(CRAVE_CONSTRAINED_RANDOM_HPP) || defined(CRAVE2UVM_H))`, but real Accellera CRAVE `development` (`/Users/mkubavat/.local/opt/accellera/crave/include/crave/ConstrainedRandom.hpp:27`) uses `#pragma once` and defines neither macro. Including `<sysc_lp/bridges/crave.h>` silently produces an empty translation unit with no `sc_lp::bridge::sclp_pst_rand_item`!
- **Suggested Upstream Patch:** Define a bridge activation macro inside `sysc_lp/bridges/crave.h` (e.g., `#define SCLP_FORCE_CRAVE_BRIDGE 1`) and check `defined(SCLP_FORCE_CRAVE_BRIDGE)` alongside `CRAVE_CONSTRAINED_RANDOM_HPP` / `CRAVE2UVM_H`.

### `SCLP-10`: `sclp_simcontext` Lacks Programmatic `set_ucis_output_path()`
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc-lp/include/sysc_lp/kernel/sclp_simcontext.h:112`
- **Root Cause:** `m_ucis_out` can only be set via `--lp-ucis` in `sc_argv()` (`sclp_simcontext.cpp:169,172`), preventing embedded C++ test harnesses from setting UCIS output paths programmatically.
- **Suggested Upstream Patch:** Add `void set_ucis_output_path(std::string path) { m_ucis_out = std::move(path); }`.

### `SCLP-11`: `sysc_lp/bridge/sclp_crave.h` Does Not Compile Against Real CRAVE `development`
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc-lp/include/sysc_lp/bridge/sclp_crave.h:14,20,36-37`
- **Observed Compiler Errors (when `CRAVE_CONSTRAINED_RANDOM_HPP` is defined):**
  ```text
  sclp_crave.h:20:35: error: unknown class name 'crv_sequence_item'
  sclp_crave.h:22:12: error: no template named 'crv_variable' in namespace 'crave'
  sclp_crave.h:37:16: error: no matching constructor for initialization of 'crave::crv_sequence_item'
  ```
- **Root Cause:** Two mismatches against real Accellera CRAVE `development`:
  1. `crv_sequence_item`, `crv_variable`, and `crv_constraint` live in `<crave/experimental/Experimental.hpp>`, NOT `<crave/ConstrainedRandom.hpp>`.
  2. `crave::crv_sequence_item` (`crave/experimental/SequenceItem.hpp:131`) only defines a 0-argument constructor `crv_sequence_item()`, NOT `crv_sequence_item(crv_object_name)`.
- **Suggested Upstream Patch:** Include `<crave/experimental/Experimental.hpp>` in `sclp_crave.h` (and `sysc_lp/bridges/crave.h`), and initialize `: crave::crv_sequence_item()` in `sclp_pst_rand_item`'s constructor.

### `SYSC-01`: `sc_power_policy_if.h` Lacks 4-State `SC_PWR_CORRUPT_X` Action
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc/include/sysc/kernel/sc_power_policy_if.h:53-64`
- **Root Cause:** `enum sc_power_action` provides `SC_PWR_CLAMP_Z` and 2-state `SC_PWR_CORRUPT_{FLIP,SCRAMBLE,ZERO,ONE}`, but no `SC_PWR_CORRUPT_X` for 4-state `sc_dt::sc_lv<W>` / `sc_dt::sc_logic` signals.
- **Suggested Upstream Patch:** Add `SC_PWR_CORRUPT_X` to `enum sc_power_action` and drive `sc_dt::Log_X` bits in `sc_power_detail` for `sc_lv_base` / `sc_logic` types (falling back to `SC_PWR_CORRUPT_SCRAMBLE` on 2-state types).

### `SYSC-02`: `SC_CPLUSPLUS` ABI Check Blocks C++23 Consumers Against C++17 `libsystemc`
- **Location:** `/Users/mkubavat/.local/opt/accellera/systemc/include/sysc/kernel/sc_ver.h`
- **Root Cause:** `SystemC 3.0.3` (`development`) encodes `SC_CPLUSPLUS` (which defaults to `__cplusplus`) into the `sc_api_version_*` link symbol. A C++23 (`-std=c++23`) consumer linking a C++17-built `libsystemc.3.0.dylib` gets an unresolved symbol error unless it manually defines `-DSC_CPLUSPLUS=201703L`.
- **Suggested Upstream Patch:** Export `SC_CPLUSPLUS=<built-standard>` in `SystemC::systemc`'s `INTERFACE_COMPILE_DEFINITIONS` in `SystemCLanguageTargets.cmake` (or relax the API-version symbol for binary-compatible C++17/20/23 standards).

### `UVMSC-01`: C++17 `libuvm-systemc` vs C++23 Consumer `constexpr std::string` Causes Pre-`main()` SIGBUS on macOS
- **Location:** `/Users/mkubavat/.local/opt/accellera/uvm-systemc/include/uvmsc/conf/uvm_queue.h:90,109-110`
- **Observed Crash (lldb backtrace before `main()`):**
  ```text
  Process stopped: EXC_BAD_ACCESS (code=2, address=0x10158c31f)
  frame #0: libuvm-systemc.1.0.dylib`__cxx_global_var_init.16 + 36
    -> strb w8, [x1, #0x17]   ; writing "uvm::uvm_queue" into __TEXT,__const!
  ```
- **Root Cause:** `uvm_queue.h:109-110` declares `template <typename T> const std::string uvm_queue<T>::type_name = "uvm::uvm_queue";`. In C++17 (`libuvm-systemc.1.0.dylib`), `std::string` is not `constexpr`, so the symbol is placed in writable `__DATA` (`D`) with a dynamic initializer (`__cxx_global_var_init.16`). In C++23 (`svl_lp_uvm_cosim_test`), `std::string` IS `constexpr`, so Clang places the identical mangled weak symbol in read-only `__TEXT,__const` (`S`). macOS `dyld` coalesces the dylib's weak reference to the executable's read-only `__TEXT,__const` address, and the dylib's dynamic initializer immediately faults with `SIGBUS` (`EXC_BAD_ACCESS`) before `main()` runs!
- **Suggested Upstream Patch:** Replace `static const std::string type_name;` with `static const std::string& type_name() { static const std::string s("uvm::uvm_queue"); return s; }` (or `static constexpr const char* type_name = "uvm::uvm_queue";`).

### `UVMSC-02`: Factory Registry Singletons Rely on Cross-DSO Weak Coalescing & Leak on Exit
- **Locations:**
  - `/Users/mkubavat/.local/opt/accellera/uvm-systemc/include/uvmsc/factory/uvm_object_registry.h:168`
  - `/Users/mkubavat/.local/opt/accellera/uvm-systemc/include/uvmsc/factory/uvm_abstract_object_registry.h:156`
- **Root Cause:** `me = new uvm_abstract_object_registry<T>(...)` / `uvm_object_registry<T>::me` relies on weak template static coalescing between `libuvm-systemc.dylib` and user executables. When `-fvisibility=hidden` is required (to work around `UVMSC-01`), ~30 built-in UVM classes emit `UVM_WARNING [TPRGED] Type name '...' already registered with factory` at startup, and the heap-allocated `me` proxies are never reclaimed.
- **Suggested Upstream Patch:** Annotate `uvm_object_registry` / `uvm_abstract_object_registry` with explicit `UVM_API` default visibility (while fixing `UVMSC-01` so `-fvisibility=hidden` isn't needed) and use function-local `static` storage instead of raw `new`.
