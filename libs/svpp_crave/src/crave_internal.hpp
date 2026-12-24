// =============================================================================
// crave_internal.hpp — Internal Shared Types & Helpers for `svpp_crave`
// =============================================================================
//
// Architectural invariants:
//   * Included ONLY by `.cpp` translation units inside `libs/svpp_crave/src/`
//     (compiled with `-fexceptions -frtti`); never exposed to public headers.
//   * All variable IDs (both `randc` and per-solve temporaries) are allocated
//     via `crave::new_var_id()` so local IDs can never collide with persistent
//     `randc` entries in CRAVE's global registry.
//   * All process-global CRAVE mutations (backend selection, SV signedness,
//     `RandcState` registry, and solver mutable state) are serialized under
//     `detail::CraveGlobalMutex()`.
// =============================================================================

/// @file crave_internal.hpp
/// @brief Internal shared structs, solver class declaration, and helper APIs for `svpp_crave`.

#pragma once

#include <crave/backend/Randc.hpp>
#include <crave/backend/SolveOrder.hpp>
#include <crave/backend/VariableGenerator.hpp>
#include <crave/frontend/Distribution.hpp>
#include <crave/frontend/Variable.hpp>
#include <crave/ir/ConstraintManager.hpp>
#include <crave/ir/ConstraintPartition.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/DistReferenceExpr.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/crave/crave_solver.hpp"
#include "svpp/sim/crv_port.hpp"

namespace svpp::crave_adapter::detail {

/// @brief Process-wide mutex serializing shared CRAVE solver state across instances.
std::mutex& CraveGlobalMutex();

/// @brief Metadata for a lowered CRAVE symbolic variable in the active solve container.
struct VarInfo {
  int id = -1;             ///< Globally unique CRAVE variable identifier.
  uint32_t width = 32;     ///< Bit width (clamped to >= 1).
  bool is_signed = false;  ///< True for signed two's-complement interpretation.
  bool is_rand = false;    ///< True when variable is active for randomization.
  bool is_randc = false;   ///< True when variable participates in cyclic `randc` state.
  crave::NodePtr node;     ///< CRAVE IR `VariableExpr` handle.
};

/// @brief Per-solve lowering state passed across expression and constraint-item emitters.
struct LowerContext {
  const sim::SolveRequest& req;                          ///< Immutable solve request inputs.
  crave::VariableContainer& vcon;                        ///< Per-solve CRAVE variable registry.
  crave::Context& ctx;                                   ///< Per-solve CRAVE expression context.
  crave::ConstraintManager& cm;                          ///< Per-solve CRAVE constraint manager.
  crave::SolveOrder& solve_order;                        ///< Collected `solve a before b` edges.
  const std::unordered_map<std::string, VarInfo>& vars;  ///< Active lowered variables by name.
  const std::unordered_map<std::string, size_t>& array_sizes;  ///< Fixed/Phase-2 array lengths.
  const std::unordered_map<std::string, std::vector<std::string>>&
      array_elem_names;  ///< Per-array lowered element variable keys.
  const std::map<std::string, VarInfo>* array_size_vars =
      nullptr;  ///< Phase-1 symbolic `.size()` variables (non-null only in Phase 1).
  std::unordered_map<std::string, int64_t>
      iter_env;  ///< Active `foreach`/reduction index bindings.
  std::unordered_map<std::string, std::vector<std::string>>
      soft_constraints_by_var;  ///< Soft constraint names indexed by referenced variable name.
  size_t item_seq = 0;          ///< Per-block item counter for unique `#N` constraint names.
  int next_local_cid = 1;       ///< Per-solve monotonic constraint ID counter.

  /// @brief Allocates a globally unique variable ID via `crave::new_var_id()`.
  [[nodiscard]] int AllocLocalVarId() { return crave::new_var_id(); }

  /// @brief Allocates a per-solve unique constraint ID.
  [[nodiscard]] int AllocLocalConstraintId() noexcept { return next_local_cid++; }
};

/// @brief Stable map key identifying a per-object `randc` field across `randomize()` calls.
struct ObjectRandcKey {
  uint32_t obj_raw = 0;    ///< Raw heap `ObjectId` value.
  std::string field_name;  ///< Random field name within the object.

  bool operator<(const ObjectRandcKey& o) const {
    if (obj_raw != o.obj_raw) {
      return obj_raw < o.obj_raw;
    }
    return field_name < o.field_name;
  }
};

/// @brief Immutable snapshot payload capturing PRNG, seed, and `randc` state for rollback.
struct CraveSolverSnapshot final : sim::SolverSnapshotData {
  uint32_t seed = 1u;                                              ///< Configured solver seed.
  std::string rng_state;                                           ///< Serialized `std::mt19937`.
  std::map<ObjectRandcKey, int> randc_var_ids;                     ///< Active object->vid map.
  std::map<int, std::pair<bool, crave::RandcState>> randc_states;  ///< Per-vid CRAVE randc state.
};

/// @brief Concrete `sim::ConstraintSolver` adapter backed by Accellera CRAVE (Z3 / CUDD).
class SvppCraveSolver final : public sim::ConstraintSolver {
 public:
  explicit SvppCraveSolver(CraveOptions opts);
  ~SvppCraveSolver() override;

  SvppCraveSolver(const SvppCraveSolver&) = delete;
  SvppCraveSolver& operator=(const SvppCraveSolver&) = delete;

  std::string_view BackendName() const noexcept override;
  Status RegisterClass(const ir::ConstraintClassIR& cls) noexcept override;
  void SetSeed(uint32_t seed) noexcept override;
  uint32_t Seed() const noexcept override;
  void ResetObjectState(ObjectId object_id) noexcept override;
  std::shared_ptr<const sim::SolverSnapshotData> CaptureSnapshot() const noexcept override;
  void RestoreSnapshot(
      const std::shared_ptr<const sim::SolverSnapshotData>& snap) noexcept override;
  const std::vector<sim::SolveOutcome>& RecentUnsatDiagnostics() const noexcept override;
  Result<sim::SolveOutcome> Solve(const sim::SolveRequest& req) noexcept override;

 private:
  static Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                std::string_view detail_msg) noexcept;
  static Status MakeSafeError(ErrorCode code, std::string_view prefix,
                              std::string_view detail_msg) noexcept;

  Result<sim::SolveOutcome> SolveImpl(const sim::SolveRequest& req);

  /// @brief Phase-1 solver determining dynamic array `.size()` assignments before element
  /// allocation.
  Result<std::pair<std::map<std::string, size_t>, sim::SolveOutcome>> SolvePhase1Sizes(
      const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
      const std::vector<const ir::ConstraintBlockIR*>& blocks,
      const std::unordered_set<std::string>& dyn_arrays, uint32_t size_cap,
      const std::vector<std::vector<std::pair<std::string, size_t>>>& blocked_tuples,
      std::mt19937& active_rng);

  /// @brief Single-phase / Phase-2 solver with concrete array lengths and optional UNSAT
  /// refinement.
  Result<sim::SolveOutcome> SolveFixedSizes(const sim::SolveRequest& req,
                                            const std::vector<ir::RandFieldDecl>& fields,
                                            const std::vector<const ir::ConstraintBlockIR*>& blocks,
                                            const std::map<std::string, size_t>& size_overrides,
                                            std::mt19937& active_rng, bool record_unsat,
                                            bool refine_unsat, bool consume_randc);

  CraveBackend backend_ = CraveBackend::kZ3;
  std::string backend_name_;
  uint32_t seed_ = 1u;
  std::mt19937 rng_;
  std::unordered_map<uint32_t, ir::ConstraintClassIR> classes_;
  std::map<ObjectRandcKey, int> randc_var_ids_;
  std::vector<sim::SolveOutcome> unsat_history_;
};

// -----------------------------------------------------------------------------
// Shared bitstring decoding, PRNG, constant & expression lowering (`crave_expr.cpp`)
// -----------------------------------------------------------------------------

/// @brief Draws a deterministic `width`-bit 2-state random `Logic4` from `rng`.
[[nodiscard]] Logic4 DrawRandomLogic4(uint32_t width, bool is_signed, std::mt19937& rng);

/// @brief Decodes MSB-first CRAVE bitstring into `Logic4`, filling don't-care bits from `fallback`.
[[nodiscard]] Logic4 DecodeBitsWithFallback(std::string_view bits, uint32_t width, bool is_signed,
                                            const Logic4& fallback);

/// @brief Decodes MSB-first CRAVE bitstring into `Logic4`, filling don't-care bits from `rng`.
[[nodiscard]] Logic4 DecodeCraveBits(std::string_view bits, uint32_t width, bool is_signed,
                                     std::mt19937& rng);

/// @brief Returns a bitmask with the lowest `w` bits set (clamped at 64 bits).
[[nodiscard]] uint64_t MaskForWidth(uint32_t w) noexcept;

/// @brief Formats the lowered variable key for element `idx` of array `arr_name`.
[[nodiscard]] std::string ArrayElemKey(std::string_view arr_name, size_t idx);

/// @brief Converts an arbitrary-width `Logic4` scalar to a width/signedness-preserving CRAVE node.
[[nodiscard]] crave::NodePtr MakeCraveConstant(const Logic4& v);

/// @brief Constant-folds a `ConstraintExpr` to `int64_t`, returning `std::nullopt` on
/// overflow/div0.
[[nodiscard]] std::optional<int64_t> TryEvalConstI64(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes);

/// @brief Lowers a format-neutral `ir::ConstraintExpr` into a CRAVE IR `NodePtr`.
[[nodiscard]] Result<crave::NodePtr> LowerConstraintExpr(LowerContext& lc,
                                                         const ir::ConstraintExpr& expr);

// -----------------------------------------------------------------------------
// Constraint item lowering (`crave_lower.cpp`)
// -----------------------------------------------------------------------------

/// @brief Lowers a single `ir::ConstraintItem` into CRAVE constraints/distributions/ordering edges.
[[nodiscard]] Status EmitConstraintItem(LowerContext& lc, const std::string& bname,
                                        const ir::ConstraintItem& item, const crave::NodePtr& guard,
                                        bool block_soft);

// -----------------------------------------------------------------------------
// Dynamic array two-phase helpers (`crave_dynarray.cpp`)
// -----------------------------------------------------------------------------

/// @brief Resolved `foreach` iteration range (`start + k * step` for `0 <= k < count`).
struct ForeachIterRange {
  int64_t start = 0;
  int64_t step = 1;
  size_t count = 0;
};

/// @brief Resolves `foreach` bounds from either `"__fixed:<lo>:<size>:<desc>"` or `array_sizes`.
[[nodiscard]] ForeachIterRange ResolveForeachRange(
    std::string_view array_name, const std::unordered_map<std::string, size_t>& array_sizes);

/// @brief Finds all active random dynamic/queue arrays whose `.size()` is referenced in
/// constraints.
[[nodiscard]] std::unordered_set<std::string> CollectSizeConstrainedDynArrays(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, const sim::SolveRequest& req);

/// @brief Computes an upper bound on dynamic array length from constraint constants (capped at
/// 4096).
[[nodiscard]] uint32_t ComputeDynArraySizeCap(
    const std::vector<const ir::ConstraintBlockIR*>& blocks);

/// @brief Emits Phase-1 constraints excluding any item that touches dynamic-array elements.
[[nodiscard]] Status EmitPhase1ConstraintItem(LowerContext& lc, const std::string& bname,
                                              const ir::ConstraintItem& item,
                                              const crave::NodePtr& guard, bool block_soft,
                                              const std::unordered_set<std::string>& dyn_arrays);

// -----------------------------------------------------------------------------
// UNSAT core minimization & diagnostics (`crave_unsat.cpp`)
// -----------------------------------------------------------------------------

/// @brief Callback testing whether a named subset of constraint blocks is satisfiable.
using SatSubsetCheckFn = std::function<bool(const std::unordered_set<std::string>& active_blocks)>;

/// @brief Minimizes UNSAT cores via deletion-based MUS and formats `outcome.diagnostic`.
void RefineUnsatOutcome(sim::SolveOutcome& outcome, std::string_view backend_name,
                        const std::vector<ir::RandFieldDecl>& fields,
                        const std::vector<const ir::ConstraintBlockIR*>& blocks,
                        const sim::SolveRequest& req, const SatSubsetCheckFn& is_subset_sat);

// -----------------------------------------------------------------------------
// Deterministic Z3 partition canonicalization (`crave_canonical.cpp`)
// -----------------------------------------------------------------------------

/// @brief Re-solves Z3 partitions with deterministic bit-splitting so draws depend only on RNG
/// seed.
[[nodiscard]] std::unordered_map<int, Logic4> CanonicalizeMultiVarZ3Partitions(
    const crave::VariableContainer& vcon, const std::vector<crave::ConstraintPartition>& partitions,
    const crave::SolveOrder& solve_order, const std::vector<std::string>& inactive_soft_list,
    const std::vector<std::pair<std::string, VarInfo>>& active_rand_scalars,
    const std::vector<std::pair<std::string, std::vector<VarInfo>>>& active_rand_arrays,
    const crave::VariableGenerator& var_gen, std::mt19937& active_rng);

}  // namespace svpp::crave_adapter::detail
