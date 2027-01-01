// =============================================================================
// crave_solver.cpp — `SvppCraveSolver` Lifecycle, Port & Factory Entry Points
// =============================================================================
//
// Architectural invariants:
//   * Compiles with `-fexceptions -frtti`; EVERY `noexcept` virtual method of
//     `sim::ConstraintSolver` catches `std::exception`, `std::string`,
//     `const char*`, and `...` at the boundary so exceptions never cross into
//     `-fno-exceptions` core libraries.
//   * Process-wide CRAVE state (`FactoryMetaSMT`, `set_sv_signedness`,
//     `RandcState` registry) and mutable solver members (`seed_`, `rng_`,
//     `classes_`, `randc_var_ids_`, `unsat_history_`) are synchronized under
//     `detail::CraveGlobalMutex()`.
//   * `CaptureSnapshot()` / `RestoreSnapshot()` save and restore `seed_`,
//     `rng_` stream state, `randc_var_ids_`, and per-ID CRAVE `RandcState`,
//     deactivating any `randc` IDs allocated after the snapshot to avoid leaks.
//   * Phase-1 dynamic-array size solving and Phase-2/fixed-size solving live in
//     `crave_solve_phases.cpp` to keep each translation unit compact and clear.
// =============================================================================

/// @file crave_solver.cpp
/// @brief `SvppCraveSolver` lifecycle, snapshot/rollback, top-level solve orchestration, and
/// factories.

#include "svpp/crave/crave_solver.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <crave/ConstrainedRandom.hpp>
#include <crave/RandomSeedManager.hpp>
#include <crave/backend/FactoryMetaSMT.hpp>
#include <crave/backend/Randc.hpp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if __has_include(<z3++.h>)
#include <z3++.h>
#define SVPP_CRAVE_HAS_Z3_HEADER 1
#else
#define SVPP_CRAVE_HAS_Z3_HEADER 0
#endif

#if __has_include(<boost/exception/diagnostic_information.hpp>)
#include <boost/exception/diagnostic_information.hpp>
#define SVPP_CRAVE_HAS_BOOST_EXCEPTION_HEADER 1
#else
#define SVPP_CRAVE_HAS_BOOST_EXCEPTION_HEADER 0
#endif

#include "crave_internal.hpp"

namespace svpp::crave_adapter {

namespace detail {

std::mutex& CraveGlobalMutex() {
  static std::mutex mu;
  return mu;
}

SvppCraveSolver::SvppCraveSolver(CraveOptions opts)
    : backend_(opts.backend),
      backend_name_(opts.backend == CraveBackend::kCudd ? "crave:CUDD" : "crave:Z3"),
      seed_(opts.seed == 0u ? 1u : opts.seed),
      rng_(seed_) {
  if (const char* env = std::getenv("SVPP_CRV_PROFILE"); env != nullptr && *env != '\0') {
    const std::string_view sv(env);
    if (sv != "0" && sv != "false" && sv != "FALSE" && sv != "off" && sv != "OFF") {
      crv_profile_enabled_ = true;
      if (sv != "1" && sv != "true" && sv != "TRUE" && sv != "on" && sv != "ON") {
        char* end = nullptr;
        const double ms = std::strtod(env, &end);
        if (end != env && *end == '\0' && ms > 0.0) {
          crv_profile_threshold_ms_ = ms;
        }
      }
    }
  }
}

void SvppCraveSolver::EmitCrvProfileSummaryIfEnabled() const noexcept {
  if (!crv_profile_enabled_ || crv_profile_.total_solves == 0u) {
    return;
  }
  try {
    const double to_ms = 1e-6;
    const double total_ms =
        static_cast<double>(crv_profile_.build_ns + crv_profile_.direct_solve_ns +
                            crv_profile_.z3_solve_ns + crv_profile_.canonicalize_ns) *
        to_ms;
    if (total_ms < crv_profile_threshold_ms_) {
      return;
    }
    std::string summary = fmt::format(
        "[svpp crv] backend={} solves={} (tmpl_hits={}, tmpl_misses={}) direct_parts={} "
        "z3_parts={} z3_solvers_built={} build={:.2f}ms direct={:.2f}ms z3={:.2f}ms "
        "canon={:.2f}ms\n",
        backend_name_, crv_profile_.total_solves, crv_profile_.template_hits,
        crv_profile_.template_misses, crv_profile_.direct_partitions_solved,
        crv_profile_.z3_partitions_solved, crv_profile_.z3_solvers_built,
        static_cast<double>(crv_profile_.build_ns) * to_ms,
        static_cast<double>(crv_profile_.direct_solve_ns) * to_ms,
        static_cast<double>(crv_profile_.z3_solve_ns) * to_ms,
        static_cast<double>(crv_profile_.canonicalize_ns) * to_ms);
    if (!crv_profile_.partition_timings.empty()) {
      std::vector<const CrvPartitionTiming*> top;
      top.reserve(crv_profile_.partition_timings.size());
      for (const auto& [k, v] : crv_profile_.partition_timings) {
        (void)k;
        top.push_back(&v);
      }
      const size_t n_show = std::min<size_t>(top.size(), 5u);
      std::partial_sort(top.begin(), top.begin() + static_cast<ptrdiff_t>(n_show), top.end(),
                        [](const CrvPartitionTiming* a, const CrvPartitionTiming* b) {
                          return a->total_ns > b->total_ns;
                        });
      for (size_t i = 0u; i < n_show; ++i) {
        summary +=
            fmt::format("[svpp crv]   top_part[{}]: {} calls={} total={:.2f}ms\n", i, top[i]->label,
                        top[i]->calls, static_cast<double>(top[i]->total_ns) * to_ms);
      }
    }
    std::fwrite(summary.data(), 1u, summary.size(), stderr);
    std::fflush(stderr);
  } catch (...) {
  }
}

void SvppCraveSolver::EmitUnsatProfileIfEnabled(const sim::SolveOutcome& out, size_t var_count,
                                                size_t block_count, size_t item_count,
                                                uint64_t elapsed_ns) const noexcept {
  if (!crv_profile_enabled_ || out.sat) {
    return;
  }
  try {
    const std::string line = FormatCrvUnsatProfileLine(out, backend_name_, var_count, block_count,
                                                       item_count, elapsed_ns);
    std::fwrite(line.data(), 1u, line.size(), stderr);
    std::fflush(stderr);
  } catch (...) {
  }
}

SvppCraveSolver::~SvppCraveSolver() {
  EmitCrvProfileSummaryIfEnabled();
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    ClearAllTemplates();
    for (const auto& [key, vid] : randc_var_ids_) {
      (void)key;
      crave::set_randc(vid, false);
    }
    randc_var_ids_.clear();
    wide_randc_history_.clear();
    wide_randc_perm_.clear();
  } catch (...) {
    randc_var_ids_.clear();
    wide_randc_history_.clear();
    wide_randc_perm_.clear();
  }
}

std::string_view SvppCraveSolver::BackendName() const noexcept {
  return backend_name_;
}

namespace {

/// @brief Catches `std::exception`, non-`std::exception` `z3::exception` (Z3 4.6.x),
/// `boost::exception`, `std::string`, `const char*`, and unknown exceptions without `-Wexceptions`
/// warnings or ABI mismatches across Z3 versions.
template <typename ReturnT, typename MakeErrFn, typename BodyFn>
ReturnT RunCraveExceptionBoundary(MakeErrFn&& make_err, BodyFn&& body) noexcept {
  auto run_inner = [&]() -> ReturnT {
    try {
      return body();
    } catch (const std::exception& e) {
      return make_err("CRAVE solver error: ", e.what() != nullptr ? e.what() : "");
    } catch (const std::string& s) {
      return make_err("CRAVE solver error: ", s);
    } catch (const char* s) {
      return make_err("CRAVE solver error: ", s != nullptr ? s : "");
    }
  };
  try {
#if SVPP_CRAVE_HAS_Z3_HEADER
    if constexpr (!std::is_base_of_v<std::exception, z3::exception>) {
      try {
        return run_inner();
      } catch (const z3::exception& e) {
        return make_err("CRAVE/Z3 solver error: ", e.msg() != nullptr ? e.msg() : "");
      }
    } else {
      return run_inner();
    }
#else
    return run_inner();
#endif
  }
#if SVPP_CRAVE_HAS_BOOST_EXCEPTION_HEADER
  catch (const boost::exception& e) {
    try {
      return make_err("CRAVE/Boost solver error: ", boost::diagnostic_information(e));
    } catch (...) {
      return make_err("CRAVE/Boost solver error", "");
    }
  }
#endif
  catch (...) {
    return make_err("CRAVE solver threw unknown exception", "");
  }
}

}  // namespace

Status SvppCraveSolver::RegisterClass(const ir::ConstraintClassIR& cls) noexcept {
  return RunCraveExceptionBoundary<Status>(
      [](std::string_view pfx, std::string_view detail) {
        return MakeSafeError(ErrorCode::kInternal, pfx, detail);
      },
      [&]() -> Status {
        std::scoped_lock lock(CraveGlobalMutex());
        InvalidateClassTemplates(cls.class_id.raw);
        classes_[cls.class_id.raw] = cls;
        return OkStatus();
      });
}

void SvppCraveSolver::SetSeed(uint32_t seed) noexcept {
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    seed_ = (seed == 0u) ? 1u : seed;
    rng_.seed(seed_);
  } catch (...) {
    (void)seed;
  }
}

uint32_t SvppCraveSolver::Seed() const noexcept {
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    return seed_;
  } catch (...) {
    return 1u;
  }
}

void SvppCraveSolver::ResetObjectState(ObjectId object_id) noexcept {
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    InvalidateObjectTemplates(object_id.raw);
    for (auto it = randc_var_ids_.begin(); it != randc_var_ids_.end();) {
      if (it->first.obj_raw == object_id.raw) {
        crave::set_randc(it->second, false);
        it = randc_var_ids_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = wide_randc_history_.begin(); it != wide_randc_history_.end();) {
      if (it->first.obj_raw == object_id.raw) {
        it = wide_randc_history_.erase(it);
      } else {
        ++it;
      }
    }
    for (auto it = wide_randc_perm_.begin(); it != wide_randc_perm_.end();) {
      if (it->first.obj_raw == object_id.raw) {
        it = wide_randc_perm_.erase(it);
      } else {
        ++it;
      }
    }
  } catch (...) {
    (void)object_id;
  }
}

std::shared_ptr<const sim::SolverSnapshotData> SvppCraveSolver::CaptureSnapshot() const noexcept {
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    auto snap = std::make_shared<CraveSolverSnapshot>();
    snap->seed = seed_;
    std::ostringstream os;
    os << rng_;
    snap->rng_state = os.str();
    snap->randc_var_ids = randc_var_ids_;
    snap->wide_randc_history = wide_randc_history_;
    snap->wide_randc_perm = wide_randc_perm_;
    for (const auto& [key, vid] : randc_var_ids_) {
      (void)key;
      crave::RandcState st;
      const bool active = crave::snapshot_randc_state(vid, st);
      snap->randc_states.emplace(vid, std::make_pair(active, std::move(st)));
    }
    return snap;
  } catch (...) {
    return nullptr;
  }
}

void SvppCraveSolver::RestoreSnapshot(
    const std::shared_ptr<const sim::SolverSnapshotData>& snap) noexcept {
  if (!snap) {
    return;
  }
  try {
    const auto* csnap = dynamic_cast<const CraveSolverSnapshot*>(snap.get());
    if (csnap == nullptr) {
      return;
    }
    std::scoped_lock lock(CraveGlobalMutex());
    ClearAllTemplates();
    seed_ = (csnap->seed == 0u) ? 1u : csnap->seed;
    if (!csnap->rng_state.empty()) {
      std::istringstream is(csnap->rng_state);
      is >> rng_;
    }
    // Deactivate any `randc` IDs created after the snapshot to avoid leaking global registry state.
    for (const auto& [key, vid] : randc_var_ids_) {
      (void)key;
      if (!csnap->randc_states.contains(vid)) {
        crave::set_randc(vid, false);
      }
    }
    randc_var_ids_ = csnap->randc_var_ids;
    wide_randc_history_ = csnap->wide_randc_history;
    wide_randc_perm_ = csnap->wide_randc_perm;
    for (const auto& [vid, entry] : csnap->randc_states) {
      crave::restore_randc_state(vid, entry.first, entry.second);
    }
  } catch (...) {
    (void)snap;
  }
}

const std::vector<sim::SolveOutcome>& SvppCraveSolver::RecentUnsatDiagnostics() const noexcept {
  // Synchronize visibility of `unsat_history_` written by prior `Solve()` calls.
  // Callers must not invoke `Solve()` concurrently while iterating the returned reference.
  try {
    std::scoped_lock lock(CraveGlobalMutex());
    return unsat_history_;
  } catch (...) {
    return unsat_history_;
  }
}

Result<sim::SolveOutcome> SvppCraveSolver::Solve(const sim::SolveRequest& req) noexcept {
  return RunCraveExceptionBoundary<Result<sim::SolveOutcome>>(
      [](std::string_view pfx, std::string_view detail) -> Result<sim::SolveOutcome> {
        return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, pfx, detail));
      },
      [&]() { return SolveImpl(req); });
}

Error SvppCraveSolver::MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                        std::string_view detail_msg) noexcept {
  try {
    std::string msg;
    msg.reserve(prefix.size() + detail_msg.size());
    msg.append(prefix);
    msg.append(detail_msg);
    return Error::Make(code, std::move(msg));
  } catch (...) {
    return Error{.code = code, .message = {}, .loc = SourceLoc::Unknown(), .suggestions = {}};
  }
}

Status SvppCraveSolver::MakeSafeError(ErrorCode code, std::string_view prefix,
                                      std::string_view detail_msg) noexcept {
  return std::unexpected(MakeSafeErrorObj(code, prefix, detail_msg));
}

Result<sim::SolveOutcome> SvppCraveSolver::SolveImpl(const sim::SolveRequest& req) {
  std::scoped_lock lock(CraveGlobalMutex());
  const auto solve_t0 = crv_profile_enabled_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
  if (crv_profile_enabled_) {
    ++crv_profile_.total_solves;
  }

  // Select per-thread CRAVE backend & IEEE 1800 SV signedness rules.
  const crave::SolverTypes stype = (backend_ == CraveBackend::kCudd) ? crave::CUDD : crave::Z3;
  if (!crave::FactoryMetaSMT::isDefined(stype)) {
    return std::unexpected(Error::Make(
        ErrorCode::kRuntime,
        fmt::format("CRAVE backend '{}' is not available in this build", backend_name_)));
  }
  crave::ScopedSolverBackendGuard backend_guard(stype);
  crave::set_sv_signedness(true);
  std::optional<std::mt19937> per_call_rng;
  std::mt19937* active_rng = &rng_;
  const auto saved_random_bit = crave::random_bit;
  struct RestoreRandomBit {
    std::function<bool()> prev;
    ~RestoreRandomBit() { crave::random_bit = std::move(prev); }
  } rand_bit_guard{saved_random_bit};
  if (req.rng_seed.has_value()) {
    const uint32_t cs = (*req.rng_seed == 0u) ? 1u : *req.rng_seed;
    per_call_rng.emplace(cs);
    active_rng = &*per_call_rng;
    crave::rng.set_global_seed(cs);
    if (std::mt19937* grng = crave::rng.get(); grng != nullptr) {
      grng->seed(cs);
    }
    crave::random_bit = [active_rng]() -> bool { return ((*active_rng)() & 1u) != 0u; };
  }
  crave::ScopedRngGuard rng_guard(active_rng);

  // Assemble field declarations & active constraint blocks.
  std::vector<ir::RandFieldDecl> fields;
  std::vector<const ir::ConstraintBlockIR*> blocks;
  if (req.class_id.IsValid()) {
    const auto cit = classes_.find(req.class_id.raw);
    if (cit == classes_.end() && req.adhoc_fields.empty() && req.inline_constraints.empty()) {
      // Class has no rand fields or constraints -> trivially SAT no-op.
      sim::SolveOutcome out;
      out.sat = true;
      return out;
    }
    if (cit != classes_.end()) {
      fields = cit->second.fields;
      for (const ir::ConstraintBlockIR& blk : cit->second.constraints) {
        bool enabled = blk.enabled_by_default;
        if (const auto mit = req.constraint_mode.find(blk.name); mit != req.constraint_mode.end()) {
          enabled = mit->second;
        }
        if (enabled) {
          blocks.push_back(&blk);
        }
      }
    }
    if (!req.adhoc_fields.empty()) {
      fields.insert(fields.end(), req.adhoc_fields.begin(), req.adhoc_fields.end());
    }
  } else {
    fields = req.adhoc_fields;
  }
  for (const ir::ConstraintBlockIR& ic : req.inline_constraints) {
    blocks.push_back(&ic);
  }

  auto emit_unsat_if_needed = [&](const sim::SolveOutcome& out) {
    if (!crv_profile_enabled_ || out.sat) {
      return;
    }
    size_t item_cnt = 0u;
    for (const ir::ConstraintBlockIR* blk : blocks) {
      if (blk != nullptr) {
        item_cnt += blk->items.size();
      }
    }
    const auto elapsed_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                             solve_t0)
            .count());
    EmitUnsatProfileIfEnabled(out, fields.size(), blocks.size(), item_cnt, elapsed_ns);
  };

  // Two-phase solve when dynamic array `.size()` constraints are present (IEEE 1800 §18.5.8).
  const std::unordered_set<std::string> dyn_arrays =
      CollectSizeConstrainedDynArrays(fields, blocks, req);
  if (dyn_arrays.empty()) {
    SVPP_ASSIGN_OR_RETURN(
        sim::SolveOutcome out,
        SolveFixedSizes(req, fields, blocks, {}, *active_rng, /*record_unsat=*/true,
                        /*refine_unsat=*/true, /*consume_randc=*/true));
    emit_unsat_if_needed(out);
    return out;
  }

  auto run_two_phase =
      [&](const std::vector<const ir::ConstraintBlockIR*>& sub_blocks, std::mt19937& probe_rng,
          bool consume_randc,
          sim::SolveOutcome& out_unsat) -> Result<std::optional<sim::SolveOutcome>> {
    const std::unordered_set<std::string> sub_dyn =
        CollectSizeConstrainedDynArrays(fields, sub_blocks, req);
    if (sub_dyn.empty()) {
      SVPP_ASSIGN_OR_RETURN(
          sim::SolveOutcome single,
          SolveFixedSizes(req, fields, sub_blocks, {}, probe_rng, /*record_unsat=*/false,
                          /*refine_unsat=*/false, consume_randc));
      if (single.sat) {
        return std::optional<sim::SolveOutcome>{std::move(single)};
      }
      out_unsat = std::move(single);
      return std::optional<sim::SolveOutcome>{};
    }
    const std::unordered_map<std::string, uint32_t> sub_caps =
        ComputeDynArraySizeCaps(sub_blocks, sub_dyn, req.state_values);
    std::vector<std::vector<std::pair<std::string, size_t>>> blocked_tuples;
    constexpr int kMaxSizeRetries = 16;
    for (int attempt = 0; attempt < kMaxSizeRetries; ++attempt) {
      SVPP_ASSIGN_OR_RETURN(auto phase1, SolvePhase1Sizes(req, fields, sub_blocks, sub_dyn,
                                                          sub_caps, blocked_tuples, probe_rng));
      if (!phase1.second.sat) {
        if (attempt == 0) {
          out_unsat = std::move(phase1.second);
        }
        return std::optional<sim::SolveOutcome>{};
      }
      SVPP_ASSIGN_OR_RETURN(
          sim::SolveOutcome phase2,
          SolveFixedSizes(req, fields, sub_blocks, phase1.first, probe_rng,
                          /*record_unsat=*/false, /*refine_unsat=*/false, consume_randc));
      if (phase2.sat) {
        return std::optional<sim::SolveOutcome>{std::move(phase2)};
      }
      out_unsat = std::move(phase2);
      std::vector<std::pair<std::string, size_t>> tuple;
      tuple.reserve(phase1.first.size());
      for (const auto& [aname, alen] : phase1.first) {
        tuple.emplace_back(aname, alen);
      }
      blocked_tuples.push_back(std::move(tuple));
    }
    return std::optional<sim::SolveOutcome>{};
  };

  sim::SolveOutcome final_unsat;
  SVPP_ASSIGN_OR_RETURN(auto solved, run_two_phase(blocks, *active_rng, true, final_unsat));
  if (solved.has_value()) {
    return std::move(*solved);
  }

  // Refine minimal unsatisfiable subset across both size and element constraints without
  // mutating live RNG or randc cycle state.
  auto check_two_phase_sat = [&](const std::unordered_set<std::string>& active_names) -> bool {
    std::vector<const ir::ConstraintBlockIR*> sub;
    sub.reserve(blocks.size());
    for (const ir::ConstraintBlockIR* b : blocks) {
      if (b != nullptr && active_names.contains(b->name)) {
        sub.push_back(b);
      }
    }
    std::mt19937 probe_rng(seed_);
    crave::ScopedRngGuard probe_guard(&probe_rng);
    sim::SolveOutcome ignored;
    auto r = run_two_phase(sub, probe_rng, /*consume_randc=*/false, ignored);
    return r.has_value() && r->has_value();
  };
  RefineUnsatOutcome(final_unsat, backend_name_, fields, blocks, req, check_two_phase_sat);
  unsat_history_.push_back(final_unsat);
  emit_unsat_if_needed(final_unsat);
  return final_unsat;
}

Result<sim::SolveOutcome> SvppCraveSolver::SolveFixedSizes(
    const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks,
    const std::map<std::string, size_t>& size_overrides, std::mt19937& active_rng,
    bool record_unsat, bool refine_unsat, bool consume_randc) {
  // Fast path: reuse a cached lowered/partitioned CRAVE template when eligible.
  if (consume_randc && req.class_id.IsValid() && req.adhoc_fields.empty() &&
      req.inline_constraints.empty() && size_overrides.empty()) {
    if (const auto cit = classes_.find(req.class_id.raw); cit != classes_.end()) {
      SVPP_ASSIGN_OR_RETURN(auto cached,
                            TrySolveWithTemplateCache(req, cit->second, fields, blocks, active_rng,
                                                      record_unsat, refine_unsat));
      if (cached.has_value()) {
        return std::move(*cached);
      }
    }
  }

  // Collect active wide `randc` fields (`width > crave::randc_max_bitsize`).
  std::vector<WideRandcFieldSpec> active_wide_randc;
  std::vector<std::string> constrained_with_history;
  if (consume_randc) {
    std::unordered_map<std::string_view, size_t> last_idx;
    last_idx.reserve(fields.size());
    for (size_t i = 0u; i < fields.size(); ++i) {
      last_idx[fields[i].name] = i;
    }
    const std::unordered_set<std::string> referenced_names =
        CollectReferencedFieldNames(blocks, fields);
    for (size_t i = 0u; i < fields.size(); ++i) {
      if (last_idx[fields[i].name] != i) {
        continue;
      }
      const ir::RandFieldDecl& f = fields[i];
      if (f.is_array || f.qual != ir::RandQualifier::kRandc) {
        continue;
      }
      bool effective_rand = true;
      if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
        effective_rand = mit->second;
      }
      const uint32_t eff_w = std::max<uint32_t>(1u, f.width);
      if (!effective_rand || eff_w <= crave::randc_max_bitsize) {
        continue;
      }
      const bool is_constrained = referenced_names.contains(f.name);
      active_wide_randc.push_back(WideRandcFieldSpec{
          .name = f.name,
          .width = eff_w,
          .is_signed = f.is_signed,
          .is_constrained = is_constrained,
      });
      if (is_constrained) {
        const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = f.name};
        if (const auto hit = wide_randc_history_.find(rkey);
            hit != wide_randc_history_.end() && !hit->second.empty()) {
          constrained_with_history.push_back(f.name);
        }
      }
    }
  }

  auto commit_wide_history = [&](sim::SolveOutcome& out,
                                 const std::unordered_set<std::string>* reset_fields) {
    if (reset_fields != nullptr) {
      for (const std::string& fn : *reset_fields) {
        wide_randc_history_.erase(ObjectRandcKey{.obj_raw = req.object_id.raw, .field_name = fn});
      }
    }
    for (const WideRandcFieldSpec& wf : active_wide_randc) {
      const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = wf.name};
      if (!wf.is_constrained) {
        // Unconstrained wide `randc`: O(1)-memory bijective permutation (IEEE 1800-2023 §18.4.2).
        wide_randc_history_.erase(rkey);
        out.assignments[wf.name] =
            NextUnconstrainedWideRandc(wide_randc_perm_[rkey], wf.width, wf.is_signed, active_rng);
        continue;
      }
      wide_randc_perm_.erase(rkey);
      if (const auto ait = out.assignments.find(wf.name); ait != out.assignments.end()) {
        wide_randc_history_[rkey].push_back(ait->second.Resize(wf.width, wf.is_signed));
      }
    }
  };

  if (constrained_with_history.empty()) {
    SVPP_ASSIGN_OR_RETURN(
        sim::SolveOutcome out,
        SolveFixedSizesOnce(req, fields, blocks, size_overrides, active_rng, record_unsat,
                            refine_unsat, consume_randc, /*skip_wide_randc_excl=*/nullptr));
    if (out.sat && !active_wide_randc.empty()) {
      commit_wide_history(out, nullptr);
    }
    return out;
  }

  // Snapshot all `<= 16`-bit CRAVE `randc` IDs and states for this object so failed attempts
  // neither double-consume existing narrow `randc` fields nor leak newly registered IDs.
  struct NarrowRandcSnapshot {
    std::map<ObjectRandcKey, int> ids;
    std::vector<std::tuple<int, bool, crave::RandcState>> states;
  };
  auto capture_narrow_randc = [&]() -> NarrowRandcSnapshot {
    NarrowRandcSnapshot snap;
    snap.ids = randc_var_ids_;
    for (const auto& [rkey, vid] : randc_var_ids_) {
      if (rkey.obj_raw == req.object_id.raw) {
        crave::RandcState st;
        const bool active = crave::snapshot_randc_state(vid, st);
        snap.states.emplace_back(vid, active, std::move(st));
      }
    }
    return snap;
  };
  auto restore_narrow_randc = [&](const NarrowRandcSnapshot& snap) {
    for (const auto& [rkey, vid] : randc_var_ids_) {
      const auto it = snap.ids.find(rkey);
      if (it == snap.ids.end() || it->second != vid) {
        crave::set_randc(vid, false);
      }
    }
    randc_var_ids_ = snap.ids;
    for (const auto& [vid, active, st] : snap.states) {
      crave::restore_randc_state(vid, active, st);
    }
  };
  const NarrowRandcSnapshot baseline_narrow = capture_narrow_randc();

  SVPP_ASSIGN_OR_RETURN(
      sim::SolveOutcome first_out,
      SolveFixedSizesOnce(req, fields, blocks, size_overrides, active_rng, /*record_unsat=*/false,
                          /*refine_unsat=*/false, consume_randc, /*skip_wide_randc_excl=*/nullptr));
  if (first_out.sat) {
    commit_wide_history(first_out, nullptr);
    return first_out;
  }

  // Cycle exhaustion retry (IEEE 1800-2023 §18.4.2): probe `all_skip` first to detect genuine
  // UNSAT in 1 call; if SAT and multiple wide `randc` fields have history, greedily keep each
  // field's exclusions in O(K) solves so non-exhausted fields never reset prematurely.
  restore_narrow_randc(baseline_narrow);
  std::unordered_set<std::string> best_skip(constrained_with_history.begin(),
                                            constrained_with_history.end());
  SVPP_ASSIGN_OR_RETURN(sim::SolveOutcome best_out,
                        SolveFixedSizesOnce(req, fields, blocks, size_overrides, active_rng,
                                            record_unsat, refine_unsat, consume_randc, &best_skip));
  if (!best_out.sat) {
    restore_narrow_randc(baseline_narrow);
    return best_out;
  }

  if (constrained_with_history.size() > 1u) {
    NarrowRandcSnapshot best_narrow = capture_narrow_randc();
    for (const std::string& fn : constrained_with_history) {
      std::unordered_set<std::string> trial_skip = best_skip;
      trial_skip.erase(fn);
      restore_narrow_randc(baseline_narrow);
      SVPP_ASSIGN_OR_RETURN(sim::SolveOutcome trial_out,
                            SolveFixedSizesOnce(req, fields, blocks, size_overrides, active_rng,
                                                /*record_unsat=*/false, /*refine_unsat=*/false,
                                                consume_randc, &trial_skip));
      if (trial_out.sat) {
        best_skip = std::move(trial_skip);
        best_out = std::move(trial_out);
        best_narrow = capture_narrow_randc();
      }
    }
    restore_narrow_randc(best_narrow);
  }
  commit_wide_history(best_out, &best_skip);
  return best_out;
}

}  // namespace detail

bool IsCraveBackendAvailable(CraveBackend backend) noexcept {
  try {
    std::scoped_lock lock(detail::CraveGlobalMutex());
    const crave::SolverTypes st = (backend == CraveBackend::kCudd) ? crave::CUDD : crave::Z3;
    return crave::FactoryMetaSMT::isDefined(st);
  } catch (...) {
    return false;
  }
}

std::optional<CraveBackend> ParseCraveBackend(std::string_view name) noexcept {
  auto eq_icase = [](std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
      return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i]))) {
        return false;
      }
    }
    return true;
  };
  if (eq_icase(name, "z3")) {
    return CraveBackend::kZ3;
  }
  if (eq_icase(name, "cudd")) {
    return CraveBackend::kCudd;
  }
  return std::nullopt;
}

std::unique_ptr<sim::ConstraintSolver> CreateCraveSolver(CraveOptions options) {
  return std::make_unique<detail::SvppCraveSolver>(options);
}

}  // namespace svpp::crave_adapter
