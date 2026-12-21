// =============================================================================
// svpp/sim/crv_port.hpp — Pure Abstract Constraint Solver Port (IEEE 1800 §18)
// =============================================================================

/// @file crv_port.hpp
/// @brief Pure abstract IEEE 1800 §18 constrained-randomization solver port
///        (`svpp::sim::ConstraintSolver`) and request/outcome data structures.
///
/// `svpp_sim` compiles with `-fno-exceptions -fno-rtti` and remains completely
/// free of third-party constraint solver headers and libraries. This header
/// defines the strict hexagonal port invoked by `Kernel` whenever SystemVerilog
/// executes `obj.randomize() [with { ... }]` or `std::randomize(...) [with { ... }]`.
/// Concrete leaf solver adapters implement this interface, catch all exceptions
/// at the boundary, and return `svpp::Result<T>` / `svpp::Status`.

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

/// @brief Opaque immutable snapshot payload owned by a `ConstraintSolver` implementation.
///
/// Captures solver PRNG state and all active `randc` cycle permutations for
/// speculative `KernelSnapshot` rollback.
struct SolverSnapshotData {
  /// @brief Virtual destructor.
  virtual ~SolverSnapshotData() = default;
};

/// @brief Complete input bundle for one `obj.randomize()` or `std::randomize()` invocation.
struct SolveRequest {
  /// @brief Class ID for `obj.randomize()`, or `ClassId::Invalid()` for `std::randomize()`.
  ClassId class_id = ClassId::Invalid();
  /// @brief Heap object ID for per-object `randc` cycles (`ObjectId::Invalid()` for
  ///        `std::randomize()`).
  ObjectId object_id = ObjectId::Invalid();
  /// @brief Ad-hoc variable declarations used when `class_id` is invalid (`std::randomize()`).
  std::vector<ir::RandFieldDecl> adhoc_fields;
  /// @brief Optional inline constraints from `randomize() with { ... }`.
  std::vector<ir::ConstraintBlockIR> inline_constraints;
  /// @brief Current runtime values of state fields, `rand_mode(0)` fields, and captured outer
  ///        signals.
  std::unordered_map<std::string, Logic4> state_values;
  /// @brief Current values of array fields (`foreach` / `unique` / `.size()`).
  std::unordered_map<std::string, std::vector<Logic4>> array_values;
  /// @brief Per-field `rand_mode(0/1)` overrides (`false` locks a `rand`/`randc` field as state).
  std::unordered_map<std::string, bool> field_rand_mode;
  /// @brief Per-constraint-block `constraint_mode(0/1)` overrides (`false` disables named
  ///        constraint).
  std::unordered_map<std::string, bool> constraint_mode;
  /// @brief Optional per-call RNG seed (IEEE 1800-2023 §18.14 per-object / per-thread RNG
  ///        stability). When set, the solver uses an isolated PRNG seeded with this value rather
  ///        than shared state.
  std::optional<uint32_t> rng_seed;
};

/// @brief Outcome returned by `ConstraintSolver::Solve()`.
struct SolveOutcome {
  bool sat = false;  ///< True if a satisfying assignment was found; false on UNSAT.
  /// @brief Newly randomized scalar field values keyed by field/variable name.
  std::unordered_map<std::string, Logic4> assignments;
  /// @brief Newly randomized array element values keyed by array field name.
  std::unordered_map<std::string, std::vector<Logic4>> array_assignments;
  /// @brief Minimal unsatisfiable constraint subsets when `sat == false`.
  std::vector<std::vector<std::string>> unsat_cores;
  /// @brief Deduplicated `rand`/`randc` variable names participating in `unsat_cores`.
  std::vector<std::string> conflicting_vars;
  /// @brief Soft constraint names relaxed/dropped to achieve SAT.
  std::vector<std::string> inactive_softs;
  /// @brief Human-readable diagnostic summary (for UNSAT / CLI / UI reporting).
  std::string diagnostic;
};

/// @brief Pure abstract `noexcept` constraint solver port injected into `sim::Kernel`.
class ConstraintSolver {
 public:
  /// @brief Virtual destructor.
  virtual ~ConstraintSolver() = default;

  /// @brief Returns the active solver backend identifier (e.g., `"backend:engine"`).
  /// @return Solver backend name string view.
  [[nodiscard]] virtual std::string_view BackendName() const noexcept = 0;

  /// @brief Registers a class's random fields and named constraints before simulation runs.
  /// @param cls Elaborated class constraint IR definition.
  /// @return `OkStatus()` on success, or an error status on invalid constraint IR.
  [[nodiscard]] virtual Status RegisterClass(const ir::ConstraintClassIR& cls) noexcept = 0;

  /// @brief Solves one `randomize()` invocation, returning SAT assignments or UNSAT cores.
  /// @param req Input constraint solve request bundle.
  /// @return `SolveOutcome` containing variable assignments or UNSAT diagnostics, or an error.
  [[nodiscard]] virtual Result<SolveOutcome> Solve(const SolveRequest& req) noexcept = 0;

  /// @brief Reseeds the solver's deterministic PRNG stream (`--seed`).
  /// @param seed 32-bit deterministic seed value.
  virtual void SetSeed(uint32_t seed) noexcept = 0;

  /// @brief Returns the solver's configured seed (`0` if unspecified).
  /// @return Active 32-bit PRNG seed.
  [[nodiscard]] virtual uint32_t Seed() const noexcept { return 0u; }

  /// @brief Releases any per-object `randc` cyclic state associated with @p object_id.
  /// @param object_id Heap object identifier whose cyclic state should be cleared.
  virtual void ResetObjectState(ObjectId object_id) noexcept = 0;

  /// @brief Captures an immutable snapshot of PRNG and `randc` state for `KernelSnapshot` rollback.
  /// @return Immutable shared pointer to backend-specific snapshot data.
  [[nodiscard]] virtual std::shared_ptr<const SolverSnapshotData> CaptureSnapshot()
      const noexcept = 0;

  /// @brief Restores PRNG and `randc` state from a previously captured snapshot.
  /// @param snap Snapshot previously returned by `CaptureSnapshot()`.
  virtual void RestoreSnapshot(const std::shared_ptr<const SolverSnapshotData>& snap) noexcept = 0;

  /// @brief Returns all UNSAT diagnostics recorded during the current simulation run.
  /// @return Const reference to the accumulated list of UNSAT `SolveOutcome` records.
  [[nodiscard]] virtual const std::vector<SolveOutcome>& RecentUnsatDiagnostics()
      const noexcept = 0;
};

}  // namespace svpp::sim
