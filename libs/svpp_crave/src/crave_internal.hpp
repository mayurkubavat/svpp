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
#include <crave/ir/ConstraintPartitioner.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/DistReferenceExpr.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/ReferenceExpression.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <crave/ir/visitor/metaSMTNodeVisitor.hpp>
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

#if !defined(__SIZEOF_INT128__) || defined(SVPP_FORCE_BOOST_INT128)
#include <boost/multiprecision/cpp_int.hpp>
#endif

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

/// @brief Mutable CRAVE `ReferenceExpression` binding a non-rand scalar state variable (`<= 64b`).
/// Allows cached lowered constraint templates to rebind fresh state values before each solve
/// without rebuilding CRAVE IR, partitions, or Z3 solver instances.
class StateVarRefExpr final : public crave::ReferenceExpression {
 public:
  StateVarRefExpr(crave::NodePtr var_node, uint32_t width, bool is_signed)
      : var_node_(std::move(var_node)),
        width_(std::max<uint32_t>(1u, width)),
        is_signed_(is_signed),
        val_(Logic4::Zero(width_, is_signed_)) {}

  void SetValue(const Logic4& v) { val_ = v.Resize(width_, is_signed_); }

  crave::ReferenceExpression::result_type expr() const override {
    const uint64_t raw = val_.ToU64().value_or(0u);
    return new crave::EqualOpr(var_node_, new crave::Constant(raw, width_, is_signed_));
  }

  crave::Constant constantValue() const override {
    const uint64_t raw = val_.ToU64().value_or(0u);
    return crave::Constant(raw, width_, is_signed_);
  }

 private:
  crave::NodePtr var_node_;
  uint32_t width_ = 32;
  bool is_signed_ = false;
  Logic4 val_;
};

/// @brief Binding between a SystemVerilog state variable (scalar or array element) and its CRAVE
/// `StateVarRefExpr`.
struct StateVarBinding {
  std::string name;
  std::string array_name;  ///< Non-empty when bound to `req.array_values[array_name][array_elem_idx]`.
  size_t array_elem_idx = 0u;
  uint32_t width = 32;
  bool is_signed = false;
  int vid = -1;
  crave::NodePtr node;
  std::shared_ptr<StateVarRefExpr> ref_expr;
};

/// @brief Collector active during template lowering to capture symbolic state variable references.
struct StateRefRegistry {
  std::unordered_map<std::string, size_t> by_name;
  std::vector<StateVarBinding> bindings;
  bool unsupported = false;  ///< Set true if an item cannot be safely represented in a template.

  crave::NodePtr GetOrCreate(crave::VariableContainer& vcon, crave::Context& ctx,
                             const std::string& name, uint32_t width, bool is_signed) {
    return GetOrCreateInternal(vcon, ctx, name, {}, 0u, width, is_signed);
  }

  crave::NodePtr GetOrCreateArrayElem(crave::VariableContainer& vcon, crave::Context& ctx,
                                      const std::string& key_name, const std::string& array_name,
                                      size_t elem_idx, uint32_t width, bool is_signed) {
    return GetOrCreateInternal(vcon, ctx, key_name, array_name, elem_idx, width, is_signed);
  }

 private:
  crave::NodePtr GetOrCreateInternal(crave::VariableContainer& vcon, crave::Context& ctx,
                                     const std::string& name, const std::string& array_name,
                                     size_t elem_idx, uint32_t width, bool is_signed) {
    const uint32_t w = std::max<uint32_t>(1u, width);
    if (w > 64u) {
      unsupported = true;
      return crave::NodePtr(new crave::Constant(0u, 1u, false));
    }
    if (const auto it = by_name.find(name); it != by_name.end()) {
      const StateVarBinding& existing = bindings[it->second];
      if (existing.width == w && existing.is_signed == is_signed &&
          existing.array_name == array_name && existing.array_elem_idx == elem_idx) {
        return existing.node;
      }
      // Same state variable referenced with conflicting width/signedness/source -> fall back safely.
      unsupported = true;
      return existing.node;
    }
    const int vid = crave::new_var_id();
    crave::NodePtr node = ctx.new_var(static_cast<unsigned>(vid), w, is_signed);
    auto ref = std::make_shared<StateVarRefExpr>(node, w, is_signed);
    vcon.read_references.emplace_back(vid, ref);
    const size_t idx = bindings.size();
    by_name.emplace(name, idx);
    bindings.push_back(StateVarBinding{
        .name = name,
        .array_name = array_name,
        .array_elem_idx = elem_idx,
        .width = w,
        .is_signed = is_signed,
        .vid = vid,
        .node = node,
        .ref_expr = std::move(ref),
    });
    return node;
  }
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
  const std::unordered_map<std::string, uint32_t>* dyn_array_elem_widths =
      nullptr;  ///< Phase-1 element bit widths for dynamic arrays (for `unique` cardinality cap).
  const std::unordered_set<const ir::ConstraintItem*>* absorbed_items =
      nullptr;  ///< Items handled outside CRAVE (e.g. fast large-array `unique` sampler).
  StateRefRegistry* state_refs =
      nullptr;  ///< Non-null while building a reusable `ClassSolveTemplate`.
  std::unordered_map<std::string, int64_t>
      iter_env;  ///< Active `foreach`/reduction/loop index bindings.
  std::unordered_map<std::string, crave::NodePtr>
      expr_env;  ///< Active synthetic accumulator expression bindings (`CLoopFoldExpr`).
  std::unordered_map<std::string, std::vector<std::string>>
      soft_constraints_by_var;  ///< Soft constraint names indexed by referenced variable name.
  std::unordered_set<std::string>
      emitted_constraint_names;  ///< Tracks all constraint names registered in `cm` to prevent
                                 ///< collisions.
  std::unordered_map<int, VarInfo>
      guarded_dist_refs;         ///< Guarded `dist` helper vars pinned during Z3 canonicalization.
  size_t item_seq = 0;           ///< Per-block item counter for unique `#N` constraint names.
  int next_local_cid = 1;        ///< Per-solve monotonic constraint ID counter.

  /// @brief Allocates a globally unique variable ID via `crave::new_var_id()`.
  [[nodiscard]] int AllocLocalVarId() { return crave::new_var_id(); }

  /// @brief Allocates a per-solve unique constraint ID.
  [[nodiscard]] int AllocLocalConstraintId() noexcept { return next_local_cid++; }

  /// @brief Returns `base` if unused in `cm`, otherwise disambiguates with `#N`.
  [[nodiscard]] std::string AllocUniqueConstraintName(std::string base) {
    if (emitted_constraint_names.insert(base).second) {
      return base;
    }
    for (size_t suffix = 1u;; ++suffix) {
      std::string cand = base + "#" + std::to_string(suffix);
      if (emitted_constraint_names.insert(cand).second) {
        return cand;
      }
    }
  }
};

/// @brief Structural schema entry for a flattened nested sub-object field in `req.adhoc_fields`.
struct AdhocFieldKey {
  std::string name;
  uint32_t width = 32;
  bool is_signed = false;
  ir::RandQualifier qual = ir::RandQualifier::kNone;
  bool is_array = false;
  bool is_dynamic_array = false;
  uint32_t fixed_array_size = 0;
  uint32_t elem_width = 32;
  bool elem_signed = false;

  bool operator==(const AdhocFieldKey&) const = default;
};

/// @brief Cache key uniquely identifying a structural CRAVE constraint template.
struct TemplateCacheKey {
  uint32_t class_id_raw = 0;
  uint32_t object_id_raw = 0;               ///< Valid only when `has_randc` is true.
  bool has_randc = false;                   ///< Disambiguates `ObjectId(0)` from no-randc sentinel.
  std::vector<bool> field_rand_mask;        ///< Per-field effective `rand_mode`.
  std::vector<bool> constraint_mode_mask;   ///< Per-block effective `constraint_mode`.
  std::vector<size_t> array_sizes;          ///< Concrete lengths of all array fields.
  std::vector<AdhocFieldKey> adhoc_fields;  ///< Structural schema of flattened sub-object fields.
  std::string inline_constraints_sig;       ///< Exact structural encoding of `req.inline_constraints`.

  bool operator==(const TemplateCacheKey&) const = default;
};

/// @brief Hash functor for `TemplateCacheKey` (implemented in `crave_template_key.cpp`).
struct TemplateCacheKeyHash {
  size_t operator()(const TemplateCacheKey& k) const noexcept;
};

/// @brief Output of `BuildTemplateCacheKey` when a solve request is eligible for template caching.
struct TemplateCacheKeyBuildResult {
  TemplateCacheKey key;
  std::vector<const ir::RandFieldDecl*> dedup_fields;
  std::unordered_set<std::string> referenced_names;
};

/// @brief Builds a structural `TemplateCacheKey` or returns `std::nullopt` if uncacheable.
[[nodiscard]] std::optional<TemplateCacheKeyBuildResult> BuildTemplateCacheKey(
    const sim::SolveRequest& req, const ir::ConstraintClassIR& cls,
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::map<std::string, size_t>& size_overrides);

/// @brief Metadata for an unconstrained non-`randc` `rand` scalar drawn directly from PRNG.
struct UnconstrainedRandScalar {
  std::string name;
  uint32_t width = 32;
  bool is_signed = false;
};

/// @brief Metadata for an unconstrained `rand` array drawn directly from PRNG.
struct UnconstrainedRandArray {
  std::string name;
  size_t length = 0;
  uint32_t elem_width = 32;
  bool elem_signed = false;
};

/// @brief Metadata for a wide `randc` field (`width > crave::randc_max_bitsize`).
struct WideRandcFieldSpec {
  std::string name;
  uint32_t width = 32;
  bool is_signed = false;
  bool is_constrained = false;
};

/// @brief Sorted, disjoint, non-adjacent closed 128-bit interval set for fast distinct sampling.
#if defined(__SIZEOF_INT128__) && !defined(SVPP_FORCE_BOOST_INT128)
__extension__ using WideInt128 = __int128;
__extension__ using WideUint128 = unsigned __int128;
#else
using WideInt128 = boost::multiprecision::int128_t;
using WideUint128 = boost::multiprecision::uint128_t;
#endif
using FastDomainIntervals = std::vector<std::pair<WideInt128, WideInt128>>;

/// @brief Portably extracts the low 64 two's-complement bits of a signed `WideInt128`.
[[nodiscard]] inline uint64_t WideSignedToU64(const WideInt128& v) {
  if (v >= WideInt128{0}) {
    return static_cast<uint64_t>(static_cast<WideUint128>(v) & WideUint128{~uint64_t{0}});
  }
  const WideUint128 mag = static_cast<WideUint128>(-v) & WideUint128{~uint64_t{0}};
  return uint64_t{0} - static_cast<uint64_t>(mag);
}

/// @brief O(1)-memory keyed bijective permutation state for an unconstrained wide `randc` field.
struct WideRandcPermState {
  uint64_t key0 = 0u;
  uint64_t key1 = 0u;
  uint64_t counter = 0u;
  uint32_t width = 0u;
  bool initialized = false;
};

/// @brief Fast $O(N)$ Floyd/Fisher-Yates distinct sampling plan for one large `unique` array.
struct FastUniqueArraySpec {
  std::string name;
  size_t length = 0;
  uint32_t elem_width = 32;
  bool elem_signed = false;
  FastDomainIntervals domain;  ///< Used when `elem_width <= 64`.
  WideUint128 cardinality{0};
};

/// @brief Collection of large `unique` arrays handled via deterministic $O(N)$ sampling.
struct FastUniqueArrayPlan {
  bool unsat = false;
  std::vector<std::vector<std::string>> unsat_cores;
  std::unordered_map<std::string, FastUniqueArraySpec> arrays;
  std::unordered_set<const ir::ConstraintItem*> absorbed_items;
};

/// @brief Opt-in per-partition CRV telemetry entry (`SVPP_CRV_PROFILE`).
struct CrvPartitionTiming {
  std::string label;
  uint64_t total_ns = 0;
  uint64_t calls = 0;
};

/// @brief Aggregated CRV profiling telemetry emitted in `~SvppCraveSolver()` when enabled.
struct CrvProfileStats {
  uint64_t total_solves = 0;
  uint64_t template_hits = 0;
  uint64_t template_misses = 0;
  uint64_t direct_partitions_solved = 0;
  uint64_t z3_partitions_solved = 0;
  uint64_t z3_solvers_built = 0;
  uint64_t build_ns = 0;
  uint64_t direct_solve_ns = 0;
  uint64_t z3_solve_ns = 0;
  uint64_t canonicalize_ns = 0;
  std::unordered_map<std::string, CrvPartitionTiming> partition_timings;
};

inline void RecordCrvPartitionTiming(CrvProfileStats& stats, std::string_view label,
                                     uint64_t elapsed_ns) {
  auto& entry = stats.partition_timings[std::string(label)];
  if (entry.label.empty()) {
    entry.label = std::string(label);
  }
  entry.total_ns += elapsed_ns;
  ++entry.calls;
}

/// @brief Single constraint owned by a direct-sampled single-variable partition.
struct DirectSampleConstraint {
  unsigned id = 0u;
  std::string name;
  crave::NodePtr expr;
};

/// @brief Single-variable partition solved via exact `__int128` interval-set algebra (zero Z3).
struct DirectSamplePartition {
  VarInfo var;
  std::string label;
  std::vector<DirectSampleConstraint> hard_constraints;
  std::vector<DirectSampleConstraint> soft_constraints;
  std::vector<std::pair<int, std::shared_ptr<crave::ReferenceExpression>>> read_refs;
};

/// @brief Result of solving a set of direct-sampled partitions.
struct DirectSampleOutcome {
  bool sat = true;
  std::unordered_map<int, Logic4> assignments;
  std::vector<std::string> inactive_softs;
  std::vector<std::vector<std::string>> unsat_cores;
};

/// @brief Pure-hard small Z3 partition solved & canonicalized via a single warm Z3 solver.
struct SingleSolverZ3Partition {
  crave::ConstraintPartition partition;
  std::string label;
  std::vector<VarInfo> free_vars;
  crave::SolverPtr warm_solver;
};

/// @brief Result of solving pure-hard small Z3 partitions via single-solver canonicalization.
struct SingleSolverZ3Outcome {
  bool sat = true;
  std::unordered_map<int, Logic4> assignments;
  std::vector<std::vector<std::string>> unsat_cores;
};

/// @brief Reusable lowered & partitioned CRAVE constraint template with live state rebinding.
struct ClassSolveTemplate {
  std::unique_ptr<crave::VariableContainer> vcon;
  std::unique_ptr<crave::Context> ctx;
  std::unique_ptr<crave::ConstraintManager> cm;
  crave::SolveOrder solve_order;
  std::unique_ptr<crave::ConstraintPartitioner> partitioner;
  std::vector<DirectSamplePartition> direct_partitions;
  std::vector<SingleSolverZ3Partition> single_z3_partitions;
  std::vector<crave::ConstraintPartition> vargen_partitions;
  std::unique_ptr<crave::VariableGenerator> var_gen;
  std::vector<crave::SolverPtr> canonical_solvers;
  std::vector<std::pair<std::string, VarInfo>> active_rand_scalars;
  std::vector<std::pair<std::string, std::vector<VarInfo>>> active_rand_arrays;
  std::vector<UnconstrainedRandScalar> unconstrained_rand_scalars;
  std::vector<UnconstrainedRandArray> unconstrained_rand_arrays;
  std::vector<StateVarBinding> state_bindings;
  bool trivially_sat = false;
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
  std::map<ObjectRandcKey, std::vector<Logic4>>
      wide_randc_history;  ///< Per-object history for constrained wide (`> 16`-bit) `randc` fields.
  std::map<ObjectRandcKey, WideRandcPermState>
      wide_randc_perm;  ///< Per-object O(1) permutation state for unconstrained wide `randc`.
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
      const std::unordered_set<std::string>& dyn_arrays,
      const std::unordered_map<std::string, uint32_t>& size_caps,
      const std::vector<std::vector<std::pair<std::string, size_t>>>& blocked_tuples,
      std::mt19937& active_rng);

  /// @brief Single-phase / Phase-2 solver with concrete array lengths, wide-`randc` cycle retry,
  /// and optional UNSAT refinement.
  Result<sim::SolveOutcome> SolveFixedSizes(const sim::SolveRequest& req,
                                            const std::vector<ir::RandFieldDecl>& fields,
                                            const std::vector<const ir::ConstraintBlockIR*>& blocks,
                                            const std::map<std::string, size_t>& size_overrides,
                                            std::mt19937& active_rng, bool record_unsat,
                                            bool refine_unsat, bool consume_randc);

  /// @brief Single attempt of fixed-size solving with optional per-field wide-`randc` exclusion
  /// overrides (used by `SolveFixedSizes` in `crave_randc_wide.cpp` for cycle-exhaustion retry).
  Result<sim::SolveOutcome> SolveFixedSizesOnce(
      const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
      const std::vector<const ir::ConstraintBlockIR*>& blocks,
      const std::map<std::string, size_t>& size_overrides, std::mt19937& active_rng,
      bool record_unsat, bool refine_unsat, bool consume_randc,
      const std::unordered_set<std::string>* skip_wide_randc_excl);

  /// @brief Attempts to solve via the per-`class_id` lowered CRAVE template cache.
  /// Returns `std::nullopt` when the request is ineligible and must fall back to uncached solving.
  Result<std::optional<sim::SolveOutcome>> TrySolveWithTemplateCache(
      const sim::SolveRequest& req, const ir::ConstraintClassIR& cls,
      const std::vector<ir::RandFieldDecl>& fields,
      const std::vector<const ir::ConstraintBlockIR*>& blocks,
      const std::map<std::string, size_t>& size_overrides, std::mt19937& active_rng,
      bool record_unsat, bool refine_unsat);

  void InvalidateClassTemplates(uint32_t class_id_raw);
  void InvalidateObjectTemplates(uint32_t object_id_raw);
  void ClearAllTemplates();
  void EmitCrvProfileSummaryIfEnabled() const noexcept;
  void EmitUnsatProfileIfEnabled(const sim::SolveOutcome& out, size_t var_count,
                                 size_t block_count, size_t item_count,
                                 uint64_t elapsed_ns) const noexcept;

  CraveBackend backend_ = CraveBackend::kZ3;
  std::string backend_name_;
  uint32_t seed_ = 1u;
  std::mt19937 rng_;
  std::unordered_map<uint32_t, ir::ConstraintClassIR> classes_;
  std::map<ObjectRandcKey, int> randc_var_ids_;
  std::map<ObjectRandcKey, std::vector<Logic4>> wide_randc_history_;
  std::map<ObjectRandcKey, WideRandcPermState> wide_randc_perm_;
  std::vector<sim::SolveOutcome> unsat_history_;
  std::unordered_map<TemplateCacheKey, std::unique_ptr<ClassSolveTemplate>, TemplateCacheKeyHash>
      template_cache_;
  std::unordered_set<TemplateCacheKey, TemplateCacheKeyHash> uncacheable_keys_;
  bool crv_profile_enabled_ = false;
  double crv_profile_threshold_ms_ = 0.0;
  CrvProfileStats crv_profile_;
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
/// overflow/div0 or when referencing an active `rand` variable in `active_vars`.
[[nodiscard]] std::optional<int64_t> TryEvalConstI64(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars = nullptr);

/// @brief Constant-folds a `ConstraintExpr` to unsigned `uint64_t` without signed `INT64_MAX`
/// overflow (handling 64-bit unsigned bounds `>= 2^63`), returning `std::nullopt` on
/// overflow/div0 or when referencing an active `rand` variable in `active_vars`.
[[nodiscard]] std::optional<uint64_t> TryEvalConstU64(
    const ir::ConstraintExpr& expr, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars = nullptr);

/// @brief Infers IEEE 1800-2023 signedness of a constant-foldable `ConstraintExpr`.
[[nodiscard]] bool InferConstraintExprSigned(
    const ir::ConstraintExpr& expr,
    const std::unordered_map<std::string, Logic4>& state_values) noexcept;

/// @brief Infers bit width (clamped to `[1, 64]`) of a constant-foldable `ConstraintExpr`.
[[nodiscard]] uint32_t InferConstraintExprWidth(
    const ir::ConstraintExpr& expr,
    const std::unordered_map<std::string, Logic4>& state_values) noexcept;

/// @brief Lowers a format-neutral `ir::ConstraintExpr` into a CRAVE IR `NodePtr`.
[[nodiscard]] Result<crave::NodePtr> LowerConstraintExpr(LowerContext& lc,
                                                         const ir::ConstraintExpr& expr);

/// @brief Unrolls a runtime-bounded `ir::CLoopFoldExpr` into a CRAVE IR expression.
[[nodiscard]] Result<crave::NodePtr> LowerLoopFoldExpr(LowerContext& lc,
                                                       const ir::CLoopFoldExpr& node,
                                                       SourceLoc loc);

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

/// @brief Formats an opt-in `[svpp crv unsat]` diagnostic summary line for `SVPP_CRV_PROFILE`.
[[nodiscard]] std::string FormatCrvUnsatProfileLine(const sim::SolveOutcome& out,
                                                    std::string_view backend_name,
                                                    size_t var_count, size_t block_count,
                                                    size_t item_count, uint64_t elapsed_ns);

/// @brief Resolves `foreach` bounds from either `"__fixed:<lo>:<size>:<desc>"` or `array_sizes`.
[[nodiscard]] ForeachIterRange ResolveForeachRange(
    std::string_view array_name, const std::unordered_map<std::string, size_t>& array_sizes);

// -----------------------------------------------------------------------------
// Indexed object-array path helpers (`crave_indexed_path.cpp`)
// -----------------------------------------------------------------------------

/// @brief Returns `true` iff flattened field name `fname` matches `hops` (plus optional
///        `__elem_<idx>.<extra_suffix>` when `extra_suffix` is non-empty).
[[nodiscard]] bool MatchOuterHopsFieldName(std::string_view fname,
                                           const std::vector<ir::CIndexedPathHop>& hops,
                                           std::string_view extra_suffix = {}) noexcept;

/// @brief Returns `true` iff flattened field name `fname` matches `<arr_name>__elem_<digits>.<field_suffix>`.
[[nodiscard]] bool MatchSingleHopFieldName(std::string_view fname, std::string_view arr_name,
                                           std::string_view field_suffix) noexcept;

/// @brief Resolves `hops` to a concrete flattened array key when every hop index constant-folds.
/// Returns `std::nullopt` if any hop index is non-constant, or `""` if any hop index is OOB.
[[nodiscard]] std::optional<std::string> ResolveConcreteIndexedPath(
    const std::vector<ir::CIndexedPathHop>& hops,
    const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars = nullptr,
    const std::unordered_map<std::string, std::vector<Logic4>>* array_values = nullptr);

/// @brief Resolves a `CArrayIndexExpr` carrying a non-empty `field_suffix` (both 1-hop and
///        multi-hop `outer_hops`) to a concrete flattened member/array key when all indices fold.
/// Returns `std::nullopt` if any index is non-constant or `field_suffix` is empty, or `""` on OOB.
[[nodiscard]] std::optional<std::string> ResolveConcreteArrayKeyFromIndexExpr(
    const ir::CArrayIndexExpr& node, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars = nullptr,
    const std::unordered_map<std::string, std::vector<Logic4>>* array_values = nullptr);

/// @brief Constant-evaluates `CArraySizeExpr` (both flat and `outer_hops` paths).
[[nodiscard]] std::optional<size_t> TryEvalArraySizeConst(
    const ir::CArraySizeExpr& node, const std::unordered_map<std::string, Logic4>& state_values,
    const std::unordered_map<std::string, int64_t>& iter_env,
    const std::unordered_map<std::string, size_t>& array_sizes,
    const std::unordered_map<std::string, VarInfo>* active_vars = nullptr);

/// @brief Resolves `ForeachConstraintItem` iteration bounds (both flat and `outer_hops` paths).
[[nodiscard]] ForeachIterRange ResolveForeachItemRange(LowerContext& lc,
                                                       const ir::ForeachConstraintItem& node);

/// @brief Lowers a `CArraySizeExpr` with non-empty `outer_hops` (Phase-1 or Phase-2).
[[nodiscard]] Result<crave::NodePtr> LowerIndexedPathArraySize(LowerContext& lc,
                                                               const ir::CArraySizeExpr& node);

/// @brief Lowers a `CArrayIndexExpr` with non-empty `outer_hops` (constant or dynamic indices).
[[nodiscard]] Result<crave::NodePtr> LowerIndexedPathArrayIndex(LowerContext& lc,
                                                                const ir::CArrayIndexExpr& node);

/// @brief Resolves the active `rand` `VarInfo` targeted by a `dist` constraint (`CVarRefExpr`,
///        `CArraySizeExpr`, or constant-indexed `CArrayIndexExpr`).
[[nodiscard]] const VarInfo* ResolveDistTargetVar(LowerContext& lc,
                                                  const ir::ConstraintExpr& target);

/// @brief Records all flattened `fields` matching `hops` (plus outer array roots) into `out_names`.
void CollectOuterHopsReferencedFields(const std::vector<ir::CIndexedPathHop>& hops,
                                      std::string_view extra_suffix,
                                      const std::vector<ir::RandFieldDecl>& fields,
                                      std::unordered_set<std::string>& out_names);

/// @brief Finds all active random dynamic/queue arrays whose `.size()` is referenced in
/// constraints.
[[nodiscard]] std::unordered_set<std::string> CollectSizeConstrainedDynArrays(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, const sim::SolveRequest& req);

/// @brief Computes per-array upper bounds on dynamic array lengths from constraints referencing
/// each array's `.size()` (or transitively coupled variables), capped at 4096.
[[nodiscard]] std::unordered_map<std::string, uint32_t> ComputeDynArraySizeCaps(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_set<std::string>& dyn_arrays, const sim::SolveRequest& req);

/// @brief Emits Phase-1 constraints excluding any item that touches dynamic-array elements.
[[nodiscard]] Status EmitPhase1ConstraintItem(LowerContext& lc, const std::string& bname,
                                              const ir::ConstraintItem& item,
                                              const crave::NodePtr& guard, bool block_soft,
                                              const std::unordered_set<std::string>& dyn_arrays);

// -----------------------------------------------------------------------------
// UNSAT core minimization & diagnostics (`crave_unsat.cpp`)
// -----------------------------------------------------------------------------

/// @brief Collects all field/array names referenced anywhere in active constraint `blocks`.
[[nodiscard]] std::unordered_set<std::string> CollectReferencedFieldNames(
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::vector<ir::RandFieldDecl>& fields);

/// @brief Callback testing whether a named subset of constraint blocks is satisfiable.
using SatSubsetCheckFn = std::function<bool(const std::unordered_set<std::string>& active_blocks)>;

/// @brief Minimizes UNSAT cores via deletion-based MUS and formats `outcome.diagnostic`.
void RefineUnsatOutcome(sim::SolveOutcome& outcome, std::string_view backend_name,
                        const std::vector<ir::RandFieldDecl>& fields,
                        const std::vector<const ir::ConstraintBlockIR*>& blocks,
                        const sim::SolveRequest& req, const SatSubsetCheckFn& is_subset_sat);

// -----------------------------------------------------------------------------
// Zero-Z3 exact `__int128` direct-sampling partition solver (`crave_direct_sampler.cpp`)
// -----------------------------------------------------------------------------

/// @brief Separates `all_partitions` into zero-Z3 direct-sampled partitions and remaining ones.
void ExtractDirectSamplePartitions(const crave::VariableContainer& vcon,
                                   const std::vector<crave::ConstraintPartition>& all_partitions,
                                   const crave::SolveOrder& solve_order,
                                   const std::unordered_map<int, VarInfo>& active_by_id,
                                   std::vector<DirectSamplePartition>& out_direct,
                                   std::vector<crave::ConstraintPartition>& out_remaining);

/// @brief Solves all direct-sampled partitions uniformly using live `read_refs` & `active_rng`.
[[nodiscard]] DirectSampleOutcome SolveDirectSamplePartitions(
    const std::vector<DirectSamplePartition>& partitions, std::mt19937& active_rng,
    CrvProfileStats* profile = nullptr);

// -----------------------------------------------------------------------------
// Deterministic Z3 partition canonicalization & single-solver fast path (`crave_canonical.cpp`)
// -----------------------------------------------------------------------------

/// @brief Separates pure-hard small Z3 partitions from partitions needing `VariableGenerator`.
void ExtractSingleSolverZ3Partitions(const crave::VariableContainer& vcon,
                                     const std::vector<crave::ConstraintPartition>& in_partitions,
                                     const crave::SolveOrder& solve_order,
                                     const std::unordered_map<int, VarInfo>& active_by_id,
                                     std::vector<SingleSolverZ3Partition>& out_single_z3,
                                     std::vector<crave::ConstraintPartition>& out_vargen);

/// @brief Solves and deterministically canonicalizes pure-hard small Z3 partitions (1 solver each).
[[nodiscard]] SingleSolverZ3Outcome SolveSingleSolverZ3Partitions(
    const crave::VariableContainer& vcon, std::vector<SingleSolverZ3Partition>& partitions,
    std::mt19937& active_rng, CrvProfileStats* profile = nullptr);

/// @brief Re-solves Z3 partitions with deterministic bit-splitting so draws depend only on RNG
/// seed. Optional `warm_solvers` (aligned with `partitions`) reuses warm assumption-based solvers.
[[nodiscard]] std::unordered_map<int, Logic4> CanonicalizeMultiVarZ3Partitions(
    const crave::VariableContainer& vcon, const std::vector<crave::ConstraintPartition>& partitions,
    const crave::SolveOrder& solve_order, const std::vector<std::string>& inactive_soft_list,
    const std::vector<std::pair<std::string, VarInfo>>& active_rand_scalars,
    const std::vector<std::pair<std::string, std::vector<VarInfo>>>& active_rand_arrays,
    const crave::VariableGenerator& var_gen, std::mt19937& active_rng,
    std::vector<crave::SolverPtr>* warm_solvers = nullptr, CrvProfileStats* profile = nullptr,
    const std::unordered_map<int, VarInfo>* guarded_dist_refs = nullptr);

// -----------------------------------------------------------------------------
// Wide `randc` (`> 16` bits) & scalable large-array `unique` (`crave_randc_wide.cpp`)
// -----------------------------------------------------------------------------

/// @brief Minimum array length triggering deterministic $O(N)$ Floyd/Fisher-Yates `unique`
/// sampling when elements have only decoupled per-element bounds.
inline constexpr size_t kFastUniqueArrayThreshold = 32u;

/// @brief Returns `true` if any active `unique` constraint targets an array with length
/// `>= kFastUniqueArrayThreshold` (used to bypass template caching for large `unique` arrays).
[[nodiscard]] bool HasLargeUniqueArrayCandidate(
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_map<std::string, size_t>& rand_array_sizes);

/// @brief Collects non-`.size()` variable/array names referenced by `expr`. When
///        `candidate_names` is non-null, indexed `outer_hops` paths also record matching flattened
///        candidate names (e.g. `items__elem_0.vals`).
void CollectExprNonSizeRefs(const ir::ConstraintExpr& expr, std::unordered_set<std::string>& out,
                            const std::vector<std::string>* candidate_names = nullptr);

/// @brief Collects non-`.size()` variable/array names referenced by `item` (including `outer_hops`
///        paths when `candidate_names` is provided).
void CollectItemNonSizeRefs(const ir::ConstraintItem& item, std::unordered_set<std::string>& out,
                            const std::vector<std::string>* candidate_names = nullptr);

/// @brief Identifies large active `rand` arrays (`>= kFastUniqueArrayThreshold`) eligible for
/// deterministic $O(N)$ distinct sampling without $O(N^2)$ pairwise Z3 clauses.
[[nodiscard]] FastUniqueArrayPlan PlanFastUniqueArrays(
    const sim::SolveRequest& req, const std::vector<const ir::RandFieldDecl*>& dedup_fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::unordered_map<std::string, size_t>& array_sizes);

/// @brief Samples distinct elements for every array in `plan` via Floyd's algorithm + Fisher-Yates
/// shuffle and writes results into `out_arrays`.
void SampleFastUniqueArrays(const FastUniqueArrayPlan& plan, std::mt19937& active_rng,
                            std::unordered_map<std::string, std::vector<Logic4>>& out_arrays);

/// @brief Draws a random `Logic4` for an unconstrained wide `randc` field distinct from `history`.
[[nodiscard]] Logic4 SampleUnconstrainedWideRandc(uint32_t width, bool is_signed,
                                                  const std::vector<Logic4>& history,
                                                  std::mt19937& active_rng);

/// @brief Advances an O(1)-state keyed bijective permutation for an unconstrained wide `randc`
/// field (`width > 16`), resetting and rekeying upon exact cycle exhaustion (IEEE 1800 §18.4.2).
[[nodiscard]] Logic4 NextUnconstrainedWideRandc(WideRandcPermState& state, uint32_t width,
                                                bool is_signed, std::mt19937& active_rng);

/// @brief Emits `$pin_wide_randc_*` hard exclusion constraints (`vi != prev`) for `history`.
void EmitWideRandcExclusions(crave::Context& ctx, crave::ConstraintManager& cm,
                             std::unordered_set<std::string>& emitted_names, int& next_local_cid,
                             const std::string& field_name, const VarInfo& vi,
                             const std::vector<Logic4>& history);

/// @brief Context-width-safe constant folder for `CUnaryExpr` / `CBinaryExpr` / `CTernaryExpr` /
/// `CSliceExpr` / `CCastExpr` (implemented in `crave_const_fold.cpp`).
[[nodiscard]] crave::NodePtr TryFoldUnaryConst(ir::CUnaryOp op, const crave::NodePtr& operand);
[[nodiscard]] crave::NodePtr TryFoldBinaryConst(ir::CBinaryOp op, const crave::NodePtr& lhs,
                                                const crave::NodePtr& rhs);
[[nodiscard]] crave::NodePtr TryFoldTernaryConst(const crave::NodePtr& cond,
                                                 const crave::NodePtr& then_n,
                                                 const crave::NodePtr& else_n);
[[nodiscard]] crave::NodePtr TryFoldSliceConst(const crave::NodePtr& base, uint32_t msb,
                                               uint32_t lsb);
[[nodiscard]] crave::NodePtr TryFoldCastConst(const crave::NodePtr& op, uint32_t target_width,
                                              bool want_signed, bool orig_1bit_signed);

}  // namespace svpp::crave_adapter::detail
