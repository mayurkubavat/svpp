#include "svpp/crave/crave_solver.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <crave/ConstrainedRandom.hpp>
#include <crave/RandomSeedManager.hpp>
#include <crave/backend/FactoryMetaSMT.hpp>
#include <crave/backend/Randc.hpp>
#include <crave/backend/SolveOrder.hpp>
#include <crave/backend/VariableDefaultSolver.hpp>
#include <crave/backend/VariableGenerator.hpp>
#include <crave/frontend/AssignResultToRef.hpp>
#include <crave/frontend/Distribution.hpp>
#include <crave/frontend/Variable.hpp>
#include <crave/ir/ConstraintManager.hpp>
#include <crave/ir/ConstraintPartitioner.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/DistReferenceExpr.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <crave/ir/visitor/FixWidthVisitor.hpp>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "crave_internal.hpp"

namespace svpp::crave_adapter {

namespace {

/// Process-wide mutex serializing shared CRAVE solver access across concurrent
/// `SvppCraveSolver` instances (defense-in-depth alongside upstream CRAVE-04 fixes).
std::mutex& CraveGlobalMutex() {
  static std::mutex mu;
  return mu;
}

using detail::ArrayElemKey;
using detail::MakeCraveConstant;
using detail::VarInfo;

/// Decodes CRAVE's MSB-first bitstring (`'0'`, `'1'`, or don't-care `'X'`) into `Logic4`.
Logic4 DecodeCraveBits(const std::string& bits, uint32_t width, bool is_signed, std::mt19937& rng) {
  Logic4 out = Logic4::Zero(width, is_signed);
  if (bits.empty()) {
    return out;
  }
  const size_t n = bits.size();
  const Bit4 sign_fill = (is_signed && bits[0] == '1') ? Bit4::kOne : Bit4::kZero;
  for (uint32_t b = 0; b < width; ++b) {
    if (b < n) {
      const char ch = bits[n - 1u - b];
      if (ch == '1') {
        out.SetBit(b, Bit4::kOne);
      } else if (ch == '0') {
        out.SetBit(b, Bit4::kZero);
      } else {
        // Fill solver don't-care bit deterministically from our per-solver PRNG.
        out.SetBit(b, ((rng() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
      }
    } else {
      out.SetBit(b, sign_fill);
    }
  }
  return out;
}

struct CraveSolverSnapshot final : sim::SolverSnapshotData {
  std::string rng_state;
  std::map<int, std::pair<bool, crave::RandcState>> randc_states;
};

struct ObjectRandcKey {
  uint32_t obj_raw = 0;
  std::string field_name;

  bool operator<(const ObjectRandcKey& o) const {
    if (obj_raw != o.obj_raw) {
      return obj_raw < o.obj_raw;
    }
    return field_name < o.field_name;
  }
};

class SvppCraveSolver final : public sim::ConstraintSolver {
 public:
  explicit SvppCraveSolver(CraveOptions opts)
      : backend_(opts.backend),
        backend_name_(opts.backend == CraveBackend::kCudd ? "crave:CUDD" : "crave:Z3"),
        seed_(opts.seed == 0u ? 1u : opts.seed),
        rng_(seed_) {}

  ~SvppCraveSolver() override {
    try {
      std::scoped_lock lock(CraveGlobalMutex());
      for (const auto& [key, vid] : randc_var_ids_) {
        (void)key;
        crave::set_randc(vid, false);
      }
      randc_var_ids_.clear();
    } catch (...) {
      randc_var_ids_.clear();
    }
  }

  SvppCraveSolver(const SvppCraveSolver&) = delete;
  SvppCraveSolver& operator=(const SvppCraveSolver&) = delete;

  std::string_view BackendName() const noexcept override { return backend_name_; }

  Status RegisterClass(const ir::ConstraintClassIR& cls) noexcept override {
    try {
      classes_[cls.class_id.raw] = cls;
      return OkStatus();
    } catch (const std::exception& e) {
      return MakeSafeError(ErrorCode::kInternal, "crave RegisterClass failed: ", e.what());
    } catch (...) {
      return MakeSafeError(ErrorCode::kInternal, "crave RegisterClass failed", "");
    }
  }

  void SetSeed(uint32_t seed) noexcept override {
    seed_ = (seed == 0u) ? 1u : seed;
    rng_.seed(seed_);
  }

  uint32_t Seed() const noexcept override { return seed_; }

  void ResetObjectState(ObjectId object_id) noexcept override {
    try {
      std::scoped_lock lock(CraveGlobalMutex());
      for (auto it = randc_var_ids_.begin(); it != randc_var_ids_.end();) {
        if (it->first.obj_raw == object_id.raw) {
          crave::set_randc(it->second, false);
          it = randc_var_ids_.erase(it);
        } else {
          ++it;
        }
      }
    } catch (...) {
      (void)object_id;
    }
  }

  std::shared_ptr<const sim::SolverSnapshotData> CaptureSnapshot() const noexcept override {
    try {
      std::scoped_lock lock(CraveGlobalMutex());
      auto snap = std::make_shared<CraveSolverSnapshot>();
      std::ostringstream os;
      os << rng_;
      snap->rng_state = os.str();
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

  void RestoreSnapshot(
      const std::shared_ptr<const sim::SolverSnapshotData>& snap) noexcept override {
    if (!snap) {
      return;
    }
    try {
      const auto* csnap = dynamic_cast<const CraveSolverSnapshot*>(snap.get());
      if (csnap == nullptr) {
        return;
      }
      std::scoped_lock lock(CraveGlobalMutex());
      std::istringstream is(csnap->rng_state);
      is >> rng_;
      for (const auto& [vid, entry] : csnap->randc_states) {
        crave::restore_randc_state(vid, entry.first, entry.second);
      }
    } catch (...) {
      (void)snap;
    }
  }

  const std::vector<sim::SolveOutcome>& RecentUnsatDiagnostics() const noexcept override {
    return unsat_history_;
  }

  Result<sim::SolveOutcome> Solve(const sim::SolveRequest& req) noexcept override {
    try {
      return SolveImpl(req);
    } catch (const std::exception& e) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "CRAVE solver error: ", e.what()));
    } catch (const std::string& s) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "CRAVE solver error: ", s));
    } catch (const char* s) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "CRAVE solver error: ", s != nullptr ? s : ""));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "CRAVE solver threw unknown exception", ""));
    }
  }

 private:
  static Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                std::string_view detail) noexcept {
    try {
      std::string msg;
      msg.reserve(prefix.size() + detail.size());
      msg.append(prefix);
      msg.append(detail);
      return Error::Make(code, std::move(msg));
    } catch (...) {
      return Error{.code = code, .message = {}, .loc = SourceLoc::Unknown(), .suggestions = {}};
    }
  }

  static Status MakeSafeError(ErrorCode code, std::string_view prefix,
                              std::string_view detail) noexcept {
    return std::unexpected(MakeSafeErrorObj(code, prefix, detail));
  }

  Result<sim::SolveOutcome> SolveImpl(const sim::SolveRequest& req) {
    std::scoped_lock lock(CraveGlobalMutex());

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
          if (const auto mit = req.constraint_mode.find(blk.name);
              mit != req.constraint_mode.end()) {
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

    // Two-phase solve when dynamic array `.size()` constraints are present (IEEE 1800 §18.5.8).
    const std::unordered_set<std::string> dyn_arrays =
        detail::CollectSizeConstrainedDynArrays(fields, blocks, req);
    if (dyn_arrays.empty()) {
      return SolveFixedSizes(req, fields, blocks, {}, *active_rng, /*record_unsat=*/true,
                             /*refine_unsat=*/true, /*consume_randc=*/true);
    }

    const uint32_t size_cap = detail::ComputeDynArraySizeCap(blocks);
    auto run_two_phase =
        [&](const std::vector<const ir::ConstraintBlockIR*>& sub_blocks, std::mt19937& probe_rng,
            bool consume_randc,
            sim::SolveOutcome& out_unsat) -> Result<std::optional<sim::SolveOutcome>> {
      const std::unordered_set<std::string> sub_dyn =
          detail::CollectSizeConstrainedDynArrays(fields, sub_blocks, req);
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
      std::vector<std::vector<std::pair<std::string, size_t>>> blocked_tuples;
      constexpr int kMaxSizeRetries = 16;
      for (int attempt = 0; attempt < kMaxSizeRetries; ++attempt) {
        SVPP_ASSIGN_OR_RETURN(auto phase1, SolvePhase1Sizes(req, fields, sub_blocks, sub_dyn,
                                                            size_cap, blocked_tuples, probe_rng));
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
    detail::RefineUnsatOutcome(final_unsat, backend_name_, fields, blocks, req,
                               check_two_phase_sat);
    unsat_history_.push_back(final_unsat);
    return final_unsat;
  }

  Result<std::pair<std::map<std::string, size_t>, sim::SolveOutcome>> SolvePhase1Sizes(
      const sim::SolveRequest& req, const std::vector<ir::RandFieldDecl>& fields,
      const std::vector<const ir::ConstraintBlockIR*>& blocks,
      const std::unordered_set<std::string>& dyn_arrays, uint32_t size_cap,
      const std::vector<std::vector<std::pair<std::string, size_t>>>& blocked_tuples,
      std::mt19937& active_rng) {
    crave::VariableContainer vcon;
    crave::Context ctx(&vcon);
    crave::ConstraintManager cm;
    crave::SolveOrder solve_order;

    std::unordered_map<std::string, VarInfo> vars;
    std::map<std::string, VarInfo> size_vars;
    std::unordered_map<std::string, size_t> fixed_sizes;
    std::unordered_map<std::string, std::vector<std::string>> array_elem_names;
    int next_local_vid = 1'000'000;
    int next_local_cid = 1;

    auto alloc_tmp_var = [&](uint32_t width, bool is_signed, bool is_rand) -> VarInfo {
      const uint32_t w = std::max<uint32_t>(1u, width);
      const int vid = next_local_vid++;
      crave::NodePtr node = ctx.new_var(static_cast<unsigned>(vid), w, is_signed);
      return VarInfo{
          .id = vid,
          .width = w,
          .is_signed = is_signed,
          .is_rand = is_rand,
          .is_randc = false,
          .node = node,
      };
    };

    for (const ir::RandFieldDecl& f : fields) {
      bool effective_rand = (f.qual != ir::RandQualifier::kNone);
      if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
        effective_rand = effective_rand && mit->second;
      }
      if (f.is_array) {
        if (dyn_arrays.contains(f.name)) {
          VarInfo svi = alloc_tmp_var(32u, false, true);
          crave::FixWidthVisitor fwv;
          crave::NodePtr cap_c(new crave::LessEqualOpr(
              svi.node, new crave::Constant(static_cast<uint64_t>(size_cap), 32u, false)));
          const int cid = next_local_cid++;
          cm.makeConstraint(fmt::format("__size_cap_{}", f.name), cid, fwv.fixWidth(*cap_c), &ctx,
                            false, false);
          size_vars.emplace(f.name, std::move(svi));
        } else {
          size_t arr_len = f.fixed_array_size;
          const auto ait = req.array_values.find(f.name);
          if (ait != req.array_values.end() && !ait->second.empty()) {
            arr_len = ait->second.size();
          }
          fixed_sizes[f.name] = arr_len;
          std::vector<std::string> elem_names;
          elem_names.reserve(arr_len);
          for (size_t idx = 0; idx < arr_len; ++idx) {
            const std::string ename = ArrayElemKey(f.name, idx);
            elem_names.push_back(ename);
            VarInfo evi = alloc_tmp_var(f.elem_width, f.elem_signed, effective_rand);
            if (!effective_rand) {
              Logic4 cur = Logic4::Zero(f.elem_width, f.elem_signed);
              if (ait != req.array_values.end() && idx < ait->second.size()) {
                cur = ait->second[idx];
              }
              crave::FixWidthVisitor fwv;
              crave::NodePtr pin(new crave::EqualOpr(evi.node, MakeCraveConstant(cur)));
              const int cid = next_local_cid++;
              cm.makeConstraint(fmt::format("__p1_pin_{}", ename), cid, fwv.fixWidth(*pin), &ctx,
                                false, false);
            } else {
              crave::FixWidthVisitor fwv;
              crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
              const int cid = next_local_cid++;
              cm.makeConstraint(fmt::format("__p1_var_{}", ename), cid, fwv.fixWidth(*taut), &ctx,
                                false, false);
            }
            vars.emplace(ename, evi);
          }
          array_elem_names.emplace(f.name, std::move(elem_names));
        }
      } else if (effective_rand) {
        // Note: treat randc as regular rand in Phase 1 so randc cycle state isn't consumed twice.
        VarInfo vi = alloc_tmp_var(f.width, f.is_signed, true);
        crave::FixWidthVisitor fwv;
        crave::NodePtr taut(new crave::EqualOpr(vi.node, vi.node));
        const int cid = next_local_cid++;
        cm.makeConstraint(fmt::format("__p1_var_{}", f.name), cid, fwv.fixWidth(*taut), &ctx, false,
                          false);
        vars.emplace(f.name, std::move(vi));
      }
    }

    detail::LowerContext lc{
        .req = req,
        .vcon = vcon,
        .ctx = ctx,
        .cm = cm,
        .solve_order = solve_order,
        .vars = vars,
        .array_sizes = fixed_sizes,
        .array_elem_names = array_elem_names,
        .array_size_vars = &size_vars,
        .next_local_vid = next_local_vid,
        .next_local_cid = next_local_cid,
    };

    for (const ir::ConstraintBlockIR* blk : blocks) {
      lc.item_seq = 0;
      for (const ir::ConstraintItem& item : blk->items) {
        SVPP_RETURN_IF_ERROR(detail::EmitPhase1ConstraintItem(lc, blk->name, item, crave::NodePtr(),
                                                              blk->is_soft, dyn_arrays));
      }
    }

    // Add blocking clauses forbidding size tuples that caused Phase 2 UNSAT.
    for (size_t bi = 0; bi < blocked_tuples.size(); ++bi) {
      crave::NodePtr clause;
      for (const auto& [aname, prev_len] : blocked_tuples[bi]) {
        const auto svit = size_vars.find(aname);
        if (svit == size_vars.end()) {
          continue;
        }
        crave::NodePtr neq(new crave::NotEqualOpr(
            svit->second.node, new crave::Constant(static_cast<uint64_t>(prev_len), 32u, false)));
        clause = clause ? crave::NodePtr(new crave::LogicalOrOpr(clause, neq)) : neq;
      }
      if (clause) {
        crave::FixWidthVisitor fwv;
        const int cid = lc.AllocLocalConstraintId();
        cm.makeConstraint(fmt::format("__p1_block_{}", bi), cid, fwv.fixWidth(*clause), &ctx, false,
                          false);
      }
    }

    crave::ConstraintPartitioner partitioner;
    partitioner.mergeConstraints(cm);
    partitioner.partition(&vcon);
    crave::VariableGenerator var_gen(vcon);
    if (!solve_order.empty()) {
      var_gen.setSolveOrder(solve_order);
    }
    var_gen.reset(partitioner.getPartitions());

    sim::SolveOutcome p1_out;
    p1_out.sat = var_gen.solve();
    if (!p1_out.sat) {
      p1_out.unsat_cores = var_gen.analyseContradiction();
      p1_out.diagnostic = fmt::format("UNSAT in dynamic array size phase under {}", backend_name_);
      return std::make_pair(std::map<std::string, size_t>{}, std::move(p1_out));
    }

    std::map<std::string, size_t> solved_sizes;
    for (const auto& [aname, svi] : size_vars) {
      std::string bits;
      if (var_gen.read(svi.id, bits)) {
        const Logic4 lv = DecodeCraveBits(bits, 32u, false, active_rng);
        solved_sizes[aname] = static_cast<size_t>(lv.ToU64().value_or(0u));
      } else {
        solved_sizes[aname] = 0u;
      }
    }
    return std::make_pair(std::move(solved_sizes), std::move(p1_out));
  }

  Result<sim::SolveOutcome> SolveFixedSizes(const sim::SolveRequest& req,
                                            const std::vector<ir::RandFieldDecl>& fields,
                                            const std::vector<const ir::ConstraintBlockIR*>& blocks,
                                            const std::map<std::string, size_t>& size_overrides,
                                            std::mt19937& active_rng, bool record_unsat,
                                            bool refine_unsat, bool consume_randc) {
    // Build an isolated per-solve VariableContainer + Context + ConstraintManager.
    crave::VariableContainer vcon;
    crave::Context ctx(&vcon);
    crave::ConstraintManager cm;
    crave::SolveOrder solve_order;

    std::unordered_map<std::string, VarInfo> vars;
    std::unordered_map<std::string, size_t> array_sizes;
    std::unordered_map<std::string, std::vector<std::string>> array_elem_names;
    std::vector<std::pair<std::string, VarInfo>> active_rand_scalars;
    std::vector<std::pair<std::string, std::vector<VarInfo>>> active_rand_arrays;
    int next_local_vid = 1'000'000;
    int next_local_cid = 1;

    auto allocate_var = [&](const std::string& name, uint32_t width, bool is_signed, bool is_rand,
                            bool is_randc) -> Result<VarInfo> {
      const uint32_t w = std::max<uint32_t>(1u, width);
      int vid = -1;
      if (is_randc) {
        if (w > crave::randc_max_bitsize) {
          return std::unexpected(Error::Make(
              ErrorCode::kRuntime,
              fmt::format("randc variable '{}' width {} exceeds CRAVE/IEEE limit ({} bits)", name,
                          w, crave::randc_max_bitsize)));
        }
        const ObjectRandcKey rkey{.obj_raw = req.object_id.raw, .field_name = name};
        const auto rit = randc_var_ids_.find(rkey);
        if (rit != randc_var_ids_.end()) {
          vid = rit->second;
        } else {
          vid = crave::new_var_id();
          randc_var_ids_.emplace(rkey, vid);
          crave::set_randc(vid, true);
        }
      } else {
        vid = next_local_vid++;
      }
      crave::NodePtr node = ctx.new_var(static_cast<unsigned>(vid), w, is_signed);
      VarInfo vi{
          .id = vid,
          .width = w,
          .is_signed = is_signed,
          .is_rand = is_rand,
          .is_randc = is_randc,
          .node = node,
      };
      vars.emplace(name, vi);
      return vi;
    };

    // Register declared fields (scalars and arrays).
    for (const ir::RandFieldDecl& f : fields) {
      bool effective_rand = (f.qual != ir::RandQualifier::kNone);
      if (const auto mit = req.field_rand_mode.find(f.name); mit != req.field_rand_mode.end()) {
        effective_rand = effective_rand && mit->second;
      }
      const bool is_randc =
          consume_randc && effective_rand && (f.qual == ir::RandQualifier::kRandc);

      if (f.is_array) {
        size_t arr_len = f.fixed_array_size;
        const auto ait = req.array_values.find(f.name);
        if (const auto soit = size_overrides.find(f.name); soit != size_overrides.end()) {
          arr_len = soit->second;
        } else if (ait != req.array_values.end() && !ait->second.empty()) {
          arr_len = ait->second.size();
        }
        array_sizes[f.name] = arr_len;
        std::vector<VarInfo> elem_vars;
        std::vector<std::string> elem_names;
        elem_vars.reserve(arr_len);
        elem_names.reserve(arr_len);
        for (size_t idx = 0; idx < arr_len; ++idx) {
          const std::string ename = ArrayElemKey(f.name, idx);
          elem_names.push_back(ename);
          SVPP_ASSIGN_OR_RETURN(
              VarInfo evi, allocate_var(ename, f.elem_width, f.elem_signed, effective_rand, false));
          if (!effective_rand) {
            Logic4 cur = Logic4::Zero(f.elem_width, f.elem_signed);
            if (ait != req.array_values.end() && idx < ait->second.size()) {
              cur = ait->second[idx];
            }
            crave::FixWidthVisitor fwv;
            crave::NodePtr pin(new crave::EqualOpr(evi.node, MakeCraveConstant(cur)));
            const int cid = next_local_cid++;
            cm.makeConstraint(fmt::format("__pin_{}", ename), cid, fwv.fixWidth(*pin), &ctx, false,
                              false);
          } else {
            // Ensure unconstrained random array elements appear in a partition.
            crave::FixWidthVisitor fwv;
            crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
            const int cid = next_local_cid++;
            cm.makeConstraint(fmt::format("__var_{}", ename), cid, fwv.fixWidth(*taut), &ctx, false,
                              false);
          }
          elem_vars.push_back(std::move(evi));
        }
        array_elem_names.emplace(f.name, std::move(elem_names));
        if (effective_rand) {
          active_rand_arrays.emplace_back(f.name, std::move(elem_vars));
        }
      } else {
        if (effective_rand) {
          SVPP_ASSIGN_OR_RETURN(VarInfo vi,
                                allocate_var(f.name, f.width, f.is_signed, true, is_randc));
          // Always anchor every active rand/randc var with `v == v` so unconstrained
          // variables still get randomized by CRAVE's partitioner!
          crave::FixWidthVisitor fwv;
          crave::NodePtr taut(new crave::EqualOpr(vi.node, vi.node));
          const int cid = next_local_cid++;
          cm.makeConstraint(fmt::format("__var_{}", f.name), cid, fwv.fixWidth(*taut), &ctx, false,
                            false);
          active_rand_scalars.emplace_back(f.name, std::move(vi));
        }
      }
    }

    detail::LowerContext lc{
        .req = req,
        .vcon = vcon,
        .ctx = ctx,
        .cm = cm,
        .solve_order = solve_order,
        .vars = vars,
        .array_sizes = array_sizes,
        .array_elem_names = array_elem_names,
        .next_local_vid = next_local_vid,
        .next_local_cid = next_local_cid,
    };

    for (const ir::ConstraintBlockIR* blk : blocks) {
      lc.item_seq = 0;
      for (const ir::ConstraintItem& item : blk->items) {
        SVPP_RETURN_IF_ERROR(
            detail::EmitConstraintItem(lc, blk->name, item, crave::NodePtr(), blk->is_soft));
      }
    }

    // Partition constraints & invoke CRAVE's VariableGenerator!
    crave::ConstraintPartitioner partitioner;
    partitioner.mergeConstraints(cm);
    partitioner.partition(&vcon);

    crave::VariableGenerator var_gen(vcon);
    if (!solve_order.empty()) {
      var_gen.setSolveOrder(solve_order);
    }
    var_gen.reset(partitioner.getPartitions());

    sim::SolveOutcome outcome;
    const bool ok = var_gen.solve();
    outcome.sat = ok;
    if (!ok) {
      outcome.unsat_cores = var_gen.analyseContradiction();
      if (refine_unsat) {
        auto check_fixed_sat = [&](const std::unordered_set<std::string>& active_names) -> bool {
          std::vector<const ir::ConstraintBlockIR*> sub;
          sub.reserve(blocks.size());
          for (const ir::ConstraintBlockIR* b : blocks) {
            if (b != nullptr && active_names.contains(b->name)) {
              sub.push_back(b);
            }
          }
          std::mt19937 probe_rng(seed_);
          crave::ScopedRngGuard probe_guard(&probe_rng);
          auto r = SolveFixedSizes(req, fields, sub, size_overrides, probe_rng,
                                   /*record_unsat=*/false, /*refine_unsat=*/false,
                                   /*consume_randc=*/false);
          return r.has_value() && r->sat;
        };
        detail::RefineUnsatOutcome(outcome, backend_name_, fields, blocks, req, check_fixed_sat);
      } else {
        detail::RefineUnsatOutcome(outcome, backend_name_, fields, blocks, req, {});
      }
      if (record_unsat) {
        unsat_history_.push_back(outcome);
      }
      return outcome;
    }

    outcome.inactive_softs = var_gen.getInactiveSofts();

    // Canonicalize Z3 partitions deterministically from `active_rng` so both unconstrained
    // single-variable fields and constrained partitions produce uniform seeded draws independent
    // of Z3's fixed minimal model or metaSMT's monotonic symbol counter.
    std::unordered_map<int, Logic4> canonical_overrides;
    if (backend_ == CraveBackend::kZ3) {
      canonical_overrides = detail::CanonicalizeMultiVarZ3Partitions(
          vcon, partitioner.getPartitions(), solve_order, outcome.inactive_softs,
          active_rand_scalars, active_rand_arrays, var_gen, active_rng);
    }

    // Read solved values back from CRAVE via type-erased bitstring read!
    for (const auto& [fname, vi] : active_rand_scalars) {
      if (const auto cit = canonical_overrides.find(vi.id); cit != canonical_overrides.end()) {
        outcome.assignments.emplace(fname, cit->second);
        continue;
      }
      std::string bits;
      if (var_gen.read(vi.id, bits)) {
        outcome.assignments.emplace(fname,
                                    DecodeCraveBits(bits, vi.width, vi.is_signed, active_rng));
      } else {
        // Fallback random draw if variable was completely absent from partitions.
        Logic4 rnd = Logic4::Zero(vi.width, vi.is_signed);
        for (uint32_t b = 0; b < vi.width; ++b) {
          rnd.SetBit(b, ((active_rng() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
        }
        outcome.assignments.emplace(fname, std::move(rnd));
      }
    }
    for (const auto& [aname, elem_vars] : active_rand_arrays) {
      std::vector<Logic4> solved_elems;
      solved_elems.reserve(elem_vars.size());
      for (const VarInfo& evi : elem_vars) {
        if (const auto cit = canonical_overrides.find(evi.id); cit != canonical_overrides.end()) {
          solved_elems.push_back(cit->second);
          continue;
        }
        std::string bits;
        if (var_gen.read(evi.id, bits)) {
          solved_elems.push_back(DecodeCraveBits(bits, evi.width, evi.is_signed, active_rng));
        } else {
          Logic4 rnd = Logic4::Zero(evi.width, evi.is_signed);
          for (uint32_t b = 0; b < evi.width; ++b) {
            rnd.SetBit(b, ((active_rng() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
          }
          solved_elems.push_back(std::move(rnd));
        }
      }
      outcome.array_assignments.emplace(aname, std::move(solved_elems));
    }

    return outcome;
  }

  CraveBackend backend_ = CraveBackend::kZ3;
  std::string backend_name_;
  uint32_t seed_ = 1u;
  std::mt19937 rng_;
  std::unordered_map<uint32_t, ir::ConstraintClassIR> classes_;
  std::map<ObjectRandcKey, int> randc_var_ids_;
  std::vector<sim::SolveOutcome> unsat_history_;
};

}  // namespace

bool IsCraveBackendAvailable(CraveBackend backend) noexcept {
  try {
    std::scoped_lock lock(CraveGlobalMutex());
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
  return std::make_unique<SvppCraveSolver>(options);
}

}  // namespace svpp::crave_adapter
