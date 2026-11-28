#include "svpp/crave/crave_solver.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <crave/ConstrainedRandom.hpp>
#include <crave/RandomSeedManager.hpp>
#include <crave/backend/FactoryMetaSMT.hpp>
#include <crave/backend/Randc.hpp>
#include <crave/backend/SolveOrder.hpp>
#include <crave/backend/VariableGenerator.hpp>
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

// Workaround for Fork Issue CRAVE-01 (`research/fork-issues-flushed.md`):
// `crave-targets.cmake` unconditionally lists `SystemC::systemc` (`libsystemc.dylib`)
// in `INTERFACE_LINK_LIBRARIES`. On macOS, `libsystemc.dylib` references `_sc_main`
// in the flat namespace, causing `dyld` to abort non-SystemC hosts at startup.
// Providing a weak default-visibility `sc_main` satisfies `dyld` while still
// allowing any real SystemC binary to override `sc_main`.
extern "C" __attribute__((weak, visibility("default"))) int sc_main(int /*argc*/, char** /*argv*/) {
  return 0;
}

// Workaround for Fork Issue CRAVE-03 (`research/fork-issues-flushed.md`):
// Prebuilt `libcrave.a` is compiled without `-fsanitize=address`, while ASan builds
// instrument libc++ `std::vector` annotations in `svl` TUs. Passing `std::vector`
// across `VariableDefaultSolver::analyseHards()` triggers false-positive libc++
// container-overflow reports unless `detect_container_overflow=0` is set for
// binaries linking prebuilt `libcrave.a`.
#if defined(__SANITIZE_ADDRESS__)
#define SVPP_CRAVE_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SVPP_CRAVE_HAS_ASAN 1
#endif
#endif
#if defined(SVPP_CRAVE_HAS_ASAN)
extern "C" __attribute__((weak, visibility("default"))) const char* __asan_default_options() {
  return "detect_container_overflow=0";
}
#endif

namespace svpp::crave_adapter {

namespace {

/// Process-wide mutex guarding CRAVE's non-thread-safe process globals:
///   - `crave::FactoryMetaSMT::solver_type_` (see `research/fork-issues-flushed.md` CRAVE-01)
///   - `crave::set_sv_signedness()`
///   - `crave::new_var_id()` / `crave::new_constraint_id()`
///   - global `RandcState` map (`crave::set_randc`, `snapshot_randc_state`, `restore_randc_state`)
///   - CUDD global manager state in metaSMT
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
        rng_(opts.seed == 0u ? 1u : opts.seed) {}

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

  void SetSeed(uint32_t seed) noexcept override { rng_.seed(seed == 0u ? 1u : seed); }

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

    // Silence CRAVE's default INFO logging spam to stderr (Fork Issue CRAVE-02).
    crave::logging_severity = crave::ERROR;

    // Configure CRAVE solver backend & IEEE 1800 SV signedness rules under global lock.
    const crave::SolverTypes stype = (backend_ == CraveBackend::kCudd) ? crave::CUDD : crave::Z3;
    if (!crave::FactoryMetaSMT::isDefined(stype)) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime,
          fmt::format("CRAVE backend '{}' is not available in this build", backend_name_)));
    }
    crave::FactoryMetaSMT::setSolverType(backend_ == CraveBackend::kCudd ? "CUDD" : "Z3");
    crave::set_sv_signedness(true);
    crave::ScopedRngGuard rng_guard(&rng_);

    // Assemble field declarations & active constraint blocks.
    std::vector<ir::RandFieldDecl> fields;
    std::vector<const ir::ConstraintBlockIR*> blocks;
    if (req.class_id.IsValid()) {
      const auto cit = classes_.find(req.class_id.raw);
      if (cit == classes_.end()) {
        // Class has no rand fields or constraints -> trivially SAT no-op.
        sim::SolveOutcome out;
        out.sat = true;
        return out;
      }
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
    } else {
      fields = req.adhoc_fields;
    }
    for (const ir::ConstraintBlockIR& ic : req.inline_constraints) {
      blocks.push_back(&ic);
    }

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
        vid = crave::new_var_id();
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
      const bool is_randc = effective_rand && (f.qual == ir::RandQualifier::kRandc);

      if (f.is_array) {
        size_t arr_len = f.fixed_array_size;
        const auto ait = req.array_values.find(f.name);
        if (ait != req.array_values.end() && !ait->second.empty()) {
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
            const int cid = crave::new_constraint_id();
            cm.makeConstraint(fmt::format("__pin_{}", ename), cid, fwv.fixWidth(*pin), &ctx, false,
                              false);
          } else {
            // Ensure unconstrained random array elements appear in a partition.
            crave::FixWidthVisitor fwv;
            crave::NodePtr taut(new crave::EqualOpr(evi.node, evi.node));
            const int cid = crave::new_constraint_id();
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
          const int cid = crave::new_constraint_id();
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
      std::ostringstream diag;
      diag << "UNSAT under " << backend_name_;
      if (!outcome.unsat_cores.empty()) {
        diag << " — conflicting constraint set(s): ";
        for (size_t ci = 0; ci < outcome.unsat_cores.size(); ++ci) {
          if (ci > 0u) {
            diag << "; ";
          }
          diag << "{";
          for (size_t cj = 0; cj < outcome.unsat_cores[ci].size(); ++cj) {
            if (cj > 0u) {
              diag << ", ";
            }
            diag << outcome.unsat_cores[ci][cj];
          }
          diag << "}";
        }
      }
      outcome.diagnostic = diag.str();
      unsat_history_.push_back(outcome);
      return outcome;
    }

    outcome.inactive_softs = var_gen.getInactiveSofts();

    // Read solved values back from CRAVE via type-erased bitstring read!
    for (const auto& [fname, vi] : active_rand_scalars) {
      std::string bits;
      if (var_gen.read(vi.id, bits)) {
        outcome.assignments.emplace(fname, DecodeCraveBits(bits, vi.width, vi.is_signed, rng_));
      } else {
        // Fallback random draw if variable was completely absent from partitions.
        Logic4 rnd = Logic4::Zero(vi.width, vi.is_signed);
        for (uint32_t b = 0; b < vi.width; ++b) {
          rnd.SetBit(b, ((rng_() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
        }
        outcome.assignments.emplace(fname, std::move(rnd));
      }
    }
    for (const auto& [aname, elem_vars] : active_rand_arrays) {
      std::vector<Logic4> solved_elems;
      solved_elems.reserve(elem_vars.size());
      for (const VarInfo& evi : elem_vars) {
        std::string bits;
        if (var_gen.read(evi.id, bits)) {
          solved_elems.push_back(DecodeCraveBits(bits, evi.width, evi.is_signed, rng_));
        } else {
          Logic4 rnd = Logic4::Zero(evi.width, evi.is_signed);
          for (uint32_t b = 0; b < evi.width; ++b) {
            rnd.SetBit(b, ((rng_() & 1u) != 0u) ? Bit4::kOne : Bit4::kZero);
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
