// =============================================================================
// svpp/sim/crv_port.hpp — Pure Abstract Constraint Solver Port (IEEE 1800 §18)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and MUST remain 100% free
// of third-party solver headers/libraries (`crave`, `z3`, `cudd`, `Boost`,
// `SystemC`).
//
// This header defines the strict hexagonal port (`sim::ConstraintSolver`) that
// `Kernel` calls whenever SystemVerilog executes `obj.randomize() [with { ... }]`
// or `std::randomize(...) [with { ... }]`.
//
// Concrete leaf adapters (such as `libs/svpp_crave`) implement this interface
// with `-fexceptions -frtti`, catch ALL exceptions at the boundary, and return
// `svpp::Result<T>` / `svpp::Status` cleanly.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/crv.hpp"

namespace svpp::sim {

/// Opaque immutable snapshot payload owned by a `ConstraintSolver` implementation
/// (captures PRNG state and all active `randc` cycle permutations for `RunWhatIf`).
struct SolverSnapshotData {
  virtual ~SolverSnapshotData() = default;
};

/// Complete input bundle for one `obj.randomize()` or `std::randomize()` call.
struct SolveRequest {
  /// Class ID for `obj.randomize()`, or `ClassId::Invalid()` for `std::randomize()`.
  ClassId class_id = ClassId::Invalid();
  /// Heap object ID for per-object `randc` cycles (`ObjectId::Invalid()` for `std::randomize()`).
  ObjectId object_id = ObjectId::Invalid();
  /// Ad-hoc variable declarations used when `class_id` is invalid (`std::randomize()`).
  std::vector<ir::RandFieldDecl> adhoc_fields;
  /// Optional inline constraints from `randomize() with { ... }`.
  std::vector<ir::ConstraintBlockIR> inline_constraints;
  /// Current runtime values of state fields, `rand_mode(0)` fields, and captured outer signals.
  std::unordered_map<std::string, Logic4> state_values;
  /// Current values of array fields (`foreach` / `unique` / `.size()`).
  std::unordered_map<std::string, std::vector<Logic4>> array_values;
  /// Per-field `rand_mode(0/1)` overrides (`false` locks a `rand`/`randc` field as state).
  std::unordered_map<std::string, bool> field_rand_mode;
  /// Per-constraint-block `constraint_mode(0/1)` overrides (`false` disables named constraint).
  std::unordered_map<std::string, bool> constraint_mode;
  /// Optional per-call RNG seed (IEEE 1800-2023 §18.14 per-object / per-thread RNG stability).
  /// When set, the solver uses an isolated PRNG seeded with this value rather than shared state.
  std::optional<uint32_t> rng_seed;
};

/// Outcome returned by `ConstraintSolver::Solve()`.
struct SolveOutcome {
  bool sat = false;
  /// Newly randomized scalar field values keyed by field/variable name.
  std::unordered_map<std::string, Logic4> assignments;
  /// Newly randomized array element values keyed by array field name.
  std::unordered_map<std::string, std::vector<Logic4>> array_assignments;
  /// Minimal unsatisfiable constraint subsets when `sat == false`.
  std::vector<std::vector<std::string>> unsat_cores;
  /// Deduplicated `rand`/`randc` variable names participating in `unsat_cores`.
  std::vector<std::string> conflicting_vars;
  /// Soft constraint names relaxed/dropped to achieve SAT.
  std::vector<std::string> inactive_softs;
  /// Human-readable diagnostic summary (for UNSAT / CLI / MCP / Studio).
  std::string diagnostic;
};

/// Pure abstract `noexcept` constraint solver port injected into `sim::Kernel`.
class ConstraintSolver {
 public:
  virtual ~ConstraintSolver() = default;

  /// Returns the active solver backend name (e.g., `"crave:Z3"` or `"crave:CUDD"`).
  [[nodiscard]] virtual std::string_view BackendName() const noexcept = 0;

  /// Registers a class's random fields and named constraints before simulation runs.
  [[nodiscard]] virtual Status RegisterClass(const ir::ConstraintClassIR& cls) noexcept = 0;

  /// Solves one `randomize()` invocation, returning SAT assignments or UNSAT cores.
  [[nodiscard]] virtual Result<SolveOutcome> Solve(const SolveRequest& req) noexcept = 0;

  /// Reseeds the solver's deterministic PRNG stream (`--seed`).
  virtual void SetSeed(uint32_t seed) noexcept = 0;

  /// Returns the solver's configured seed (0 if unspecified).
  [[nodiscard]] virtual uint32_t Seed() const noexcept { return 0u; }

  /// Releases any per-object `randc` cyclic state associated with `object_id`.
  virtual void ResetObjectState(ObjectId object_id) noexcept = 0;

  /// Captures an immutable snapshot of PRNG & `randc` state for `KernelSnapshot` / `RunWhatIf`.
  [[nodiscard]] virtual std::shared_ptr<const SolverSnapshotData> CaptureSnapshot()
      const noexcept = 0;

  /// Restores PRNG & `randc` state from a previously captured snapshot.
  virtual void RestoreSnapshot(const std::shared_ptr<const SolverSnapshotData>& snap) noexcept = 0;

  /// Returns all UNSAT diagnostics recorded during the current simulation run.
  [[nodiscard]] virtual const std::vector<SolveOutcome>& RecentUnsatDiagnostics()
      const noexcept = 0;
};

}  // namespace svpp::sim
