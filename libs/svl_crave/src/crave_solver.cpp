#include "svl/crave/crave_solver.hpp"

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
#define SVL_CRAVE_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SVL_CRAVE_HAS_ASAN 1
#endif
#endif
#if defined(SVL_CRAVE_HAS_ASAN)
extern "C" __attribute__((weak, visibility("default"))) const char* __asan_default_options() {
  return "detect_container_overflow=0";
}
#endif

namespace svl::crave_adapter {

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

/// Arbitrary-width (1..64 bit) runtime `dist` reference expression for CRAVE.
/// Unlike `crave::DistReferenceExpr<Integer>`, this preserves exact SV bitwidths
/// (e.g., 3-bit, 5-bit, 12-bit) without C++ template dispatch.
class DynamicDistRefExpr final : public crave::ReferenceExpression {
 public:
  DynamicDistRefExpr(crave::distribution<int64_t> signed_dist,
                     crave::distribution<uint64_t> unsigned_dist, unsigned width, bool is_signed,
                     crave::NodePtr var_node)
      : signed_dist_(std::move(signed_dist)),
        unsigned_dist_(std::move(unsigned_dist)),
        width_(width),
        is_signed_(is_signed),
        var_node_(std::move(var_node)) {}

  crave::ReferenceExpression::result_type expr() const override {
    if (is_signed_) {
      if (signed_dist_.isAllZero()) {
        return new crave::Constant(true);
      }
      const int64_t val = signed_dist_.nextValue();
      return new crave::EqualOpr(var_node_,
                                 new crave::Constant(static_cast<uint64_t>(val), width_, true));
    }
    if (unsigned_dist_.isAllZero()) {
      return new crave::Constant(true);
    }
    const uint64_t val = unsigned_dist_.nextValue();
    return new crave::EqualOpr(var_node_, new crave::Constant(val, width_, false));
  }

  std::string distSignature() const override {
    std::ostringstream os;
    os << "dyn:" << width_ << ":" << is_signed_ << ":";
    if (is_signed_) {
      os << crave::dist_signature_impl<int64_t>(signed_dist_);
    } else {
      os << crave::dist_signature_impl<uint64_t>(unsigned_dist_);
    }
    return os.str();
  }

  std::shared_ptr<crave::ReferenceExpression> cloneWithVar(
      crave::ReferenceExpression::result_type const& new_var) const override {
    return std::make_shared<DynamicDistRefExpr>(signed_dist_, unsigned_dist_, width_, is_signed_,
                                                new_var);
  }

 private:
  crave::distribution<int64_t> signed_dist_;
  crave::distribution<uint64_t> unsigned_dist_;
  unsigned width_ = 32;
  bool is_signed_ = false;
  crave::NodePtr var_node_;
};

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

/// Converts a `Logic4` scalar (up to 64 bits; truncating/zero-extending above 64) to
/// `crave::Constant`.
crave::NodePtr MakeCraveConstant(const Logic4& v) {
  const uint32_t w = std::max<uint32_t>(1u, v.Width());
  if (w <= 64u) {
    const uint64_t raw = v.ToU64().value_or(0);
    return {new crave::Constant(raw, w, v.IsSigned())};
  }
  // Wide constant > 64 bits: synthesize via shifts and bitwise OR of 64-bit chunks.
  crave::NodePtr acc;
  for (uint32_t offset = 0; offset < w; offset += 64u) {
    const uint32_t chunk_w = std::min<uint32_t>(64u, w - offset);
    uint64_t chunk_val = 0;
    for (uint32_t b = 0; b < chunk_w; ++b) {
      if (v.Bit(offset + b) == Bit4::kOne) {
        chunk_val |= (uint64_t{1} << b);
      }
    }
    crave::NodePtr chunk(new crave::Constant(chunk_val, chunk_w, false));
    if (chunk_w < w) {
      chunk = crave::NodePtr(new crave::ExtendExpression(chunk, w - chunk_w));
    }
    if (offset > 0u) {
      chunk =
          crave::NodePtr(new crave::ShiftLeftOpr(chunk, new crave::Constant(offset, 32u, false)));
    }
    acc = acc ? crave::NodePtr(new crave::OrOpr(acc, chunk)) : chunk;
  }
  return acc;
}

uint64_t MaskForWidth(uint32_t w) noexcept {
  if (w >= 64u) {
    return ~uint64_t{0};
  }
  return (uint64_t{1} << w) - 1u;
}

std::string ArrayElemKey(std::string_view arr_name, size_t idx) {
  return fmt::format("{}__elem_{}", arr_name, idx);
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

struct VarInfo {
  int id = -1;
  uint32_t width = 32;
  bool is_signed = false;
  bool is_rand = false;
  bool is_randc = false;
  crave::NodePtr node;
};

/// Evaluates a constant-foldable `ConstraintExpr` (e.g., dist bounds/weights or foreach index).
std::optional<int64_t> TryEvalConstI64(const ir::ConstraintExpr& expr,
                                       const std::unordered_map<std::string, Logic4>& state_values,
                                       const std::unordered_map<std::string, int64_t>& iter_env,
                                       const std::unordered_map<std::string, size_t>& array_sizes) {
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr>) {
          return static_cast<int64_t>(
              node.value.Resize(64, node.value.IsSigned()).ToU64().value_or(0));
        } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
          if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
            return iit->second;
          }
          if (const auto sit = state_values.find(node.name); sit != state_values.end()) {
            return static_cast<int64_t>(
                sit->second.Resize(64, sit->second.IsSigned()).ToU64().value_or(0));
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
          if (const auto it = array_sizes.find(node.array_name); it != array_sizes.end()) {
            return static_cast<int64_t>(it->second);
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
          const auto v = TryEvalConstI64(*node.operand, state_values, iter_env, array_sizes);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CUnaryOp::kPlus:
              return v;
            case ir::CUnaryOp::kMinus:
              return -*v;
            case ir::CUnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case ir::CUnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
          const auto lv = TryEvalConstI64(*node.lhs, state_values, iter_env, array_sizes);
          const auto rv = TryEvalConstI64(*node.rhs, state_values, iter_env, array_sizes);
          if (!lv.has_value() || !rv.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case ir::CBinaryOp::kAdd:
              return *lv + *rv;
            case ir::CBinaryOp::kSub:
              return *lv - *rv;
            case ir::CBinaryOp::kMul:
              return *lv * *rv;
            case ir::CBinaryOp::kDiv:
              return (*rv != 0) ? std::optional<int64_t>(*lv / *rv) : std::nullopt;
            case ir::CBinaryOp::kMod:
              return (*rv != 0) ? std::optional<int64_t>(*lv % *rv) : std::nullopt;
            default:
              return std::nullopt;
          }
        } else {
          return std::nullopt;
        }
      },
      expr.node);
}

class SvlCraveSolver final : public sim::ConstraintSolver {
 public:
  explicit SvlCraveSolver(CraveOptions opts)
      : backend_(opts.backend),
        backend_name_(opts.backend == CraveBackend::kCudd ? "crave:CUDD" : "crave:Z3"),
        rng_(opts.seed == 0u ? 1u : opts.seed) {}

  ~SvlCraveSolver() override {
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

  SvlCraveSolver(const SvlCraveSolver&) = delete;
  SvlCraveSolver& operator=(const SvlCraveSolver&) = delete;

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
          SVL_ASSIGN_OR_RETURN(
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
          SVL_ASSIGN_OR_RETURN(VarInfo vi,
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

    // Helper: lower a `ConstraintExpr` to `crave::NodePtr`.
    std::unordered_map<std::string, int64_t> iter_env;
    std::function<Result<crave::NodePtr>(const ir::ConstraintExpr&)> lower_expr;
    lower_expr = [&](const ir::ConstraintExpr& expr) -> Result<crave::NodePtr> {
      return std::visit(
          [&](const auto& node) -> Result<crave::NodePtr> {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ir::CConstExpr>) {
              return MakeCraveConstant(node.value);
            } else if constexpr (std::is_same_v<T, ir::CVarRefExpr>) {
              if (const auto iit = iter_env.find(node.name); iit != iter_env.end()) {
                return crave::NodePtr(
                    new crave::Constant(static_cast<uint64_t>(iit->second), 32u, true));
              }
              if (const auto vit = vars.find(node.name); vit != vars.end()) {
                return vit->second.node;
              }
              if (const auto sit = req.state_values.find(node.name);
                  sit != req.state_values.end()) {
                return MakeCraveConstant(sit->second.Resize(node.width, node.is_signed));
              }
              return crave::NodePtr(
                  new crave::Constant(0u, std::max<uint32_t>(1u, node.width), node.is_signed));
            } else if constexpr (std::is_same_v<T, ir::CArraySizeExpr>) {
              const size_t sz =
                  array_sizes.contains(node.array_name) ? array_sizes[node.array_name] : 0u;
              return crave::NodePtr(new crave::Constant(static_cast<uint64_t>(sz), 32u, true));
            } else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>) {
              const size_t sz =
                  array_sizes.contains(node.array_name) ? array_sizes[node.array_name] : 0u;
              if (sz == 0u) {
                return crave::NodePtr(new crave::Constant(0u, node.elem_width, node.elem_signed));
              }
              if (const auto cidx =
                      TryEvalConstI64(*node.index, req.state_values, iter_env, array_sizes);
                  cidx.has_value()) {
                if (*cidx >= 0 && static_cast<size_t>(*cidx) < sz) {
                  const std::string ename =
                      ArrayElemKey(node.array_name, static_cast<size_t>(*cidx));
                  if (const auto vit = vars.find(ename); vit != vars.end()) {
                    return vit->second.node;
                  }
                }
                return crave::NodePtr(new crave::Constant(0u, node.elem_width, node.elem_signed));
              }
              // Dynamic index into array: build ITE mux over `0..sz-1`.
              SVL_ASSIGN_OR_RETURN(crave::NodePtr idx_node, lower_expr(*node.index));
              crave::NodePtr acc = vars.at(ArrayElemKey(node.array_name, sz - 1u)).node;
              for (size_t k = sz - 1u; k > 0u; --k) {
                const size_t i = k - 1u;
                crave::NodePtr cond(new crave::EqualOpr(
                    idx_node, new crave::Constant(static_cast<uint64_t>(i), 32u, false)));
                acc = crave::NodePtr(new crave::IfThenElse(
                    cond, vars.at(ArrayElemKey(node.array_name, i)).node, acc));
              }
              return acc;
            } else if constexpr (std::is_same_v<T, ir::CUnaryExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr op, lower_expr(*node.operand));
              const unsigned ow = crave::expr_width_ir_node(*op, true);
              switch (node.op) {
                case ir::CUnaryOp::kPlus:
                  return op;
                case ir::CUnaryOp::kMinus:
                  return crave::NodePtr(new crave::NegOpr(op));
                case ir::CUnaryOp::kBitNot:
                  return crave::NodePtr(new crave::ComplementOpr(op));
                case ir::CUnaryOp::kLogNot:
                  return crave::NodePtr(new crave::NotOpr(op));
                case ir::CUnaryOp::kRedOr:
                  return crave::NodePtr(
                      new crave::NotEqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
                case ir::CUnaryOp::kRedNor:
                  return crave::NodePtr(
                      new crave::EqualOpr(op, new crave::Constant(0u, std::max(1u, ow), false)));
                case ir::CUnaryOp::kRedAnd:
                  return crave::NodePtr(
                      new crave::EqualOpr(op, new crave::Constant(MaskForWidth(std::max(1u, ow)),
                                                                  std::max(1u, ow), false)));
                case ir::CUnaryOp::kRedNand:
                  return crave::NodePtr(
                      new crave::NotEqualOpr(op, new crave::Constant(MaskForWidth(std::max(1u, ow)),
                                                                     std::max(1u, ow), false)));
                case ir::CUnaryOp::kRedXor: {
                  crave::NodePtr cnt(new crave::CountOnesExpr(op));
                  crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
                  return crave::NodePtr(
                      new crave::EqualOpr(lsb, new crave::Constant(1u, 32u, false)));
                }
                case ir::CUnaryOp::kRedXnor: {
                  crave::NodePtr cnt(new crave::CountOnesExpr(op));
                  crave::NodePtr lsb(new crave::AndOpr(cnt, new crave::Constant(1u, 32u, false)));
                  return crave::NodePtr(
                      new crave::EqualOpr(lsb, new crave::Constant(0u, 32u, false)));
                }
              }
              return op;
            } else if constexpr (std::is_same_v<T, ir::CBinaryExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr lhs, lower_expr(*node.lhs));
              SVL_ASSIGN_OR_RETURN(crave::NodePtr rhs, lower_expr(*node.rhs));
              switch (node.op) {
                case ir::CBinaryOp::kAdd:
                  return crave::NodePtr(new crave::PlusOpr(lhs, rhs));
                case ir::CBinaryOp::kSub:
                  return crave::NodePtr(new crave::MinusOpr(lhs, rhs));
                case ir::CBinaryOp::kMul:
                  return crave::NodePtr(new crave::MultipliesOpr(lhs, rhs));
                case ir::CBinaryOp::kDiv:
                  return crave::NodePtr(new crave::DevideOpr(lhs, rhs));
                case ir::CBinaryOp::kMod:
                  return crave::NodePtr(new crave::ModuloOpr(lhs, rhs));
                case ir::CBinaryOp::kBitAnd:
                  return crave::NodePtr(new crave::AndOpr(lhs, rhs));
                case ir::CBinaryOp::kBitOr:
                  return crave::NodePtr(new crave::OrOpr(lhs, rhs));
                case ir::CBinaryOp::kBitXor:
                  return crave::NodePtr(new crave::XorOpr(lhs, rhs));
                case ir::CBinaryOp::kBitXnor:
                  return crave::NodePtr(new crave::ComplementOpr(new crave::XorOpr(lhs, rhs)));
                case ir::CBinaryOp::kLogAnd:
                  return crave::NodePtr(new crave::LogicalAndOpr(lhs, rhs));
                case ir::CBinaryOp::kLogOr:
                  return crave::NodePtr(new crave::LogicalOrOpr(lhs, rhs));
                case ir::CBinaryOp::kImplies:
                  return crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(lhs), rhs));
                case ir::CBinaryOp::kIff:
                  return crave::NodePtr(new crave::LogicalIffOpr(lhs, rhs));
                case ir::CBinaryOp::kEq:
                  return crave::NodePtr(new crave::EqualOpr(lhs, rhs));
                case ir::CBinaryOp::kNeq:
                  return crave::NodePtr(new crave::NotEqualOpr(lhs, rhs));
                case ir::CBinaryOp::kLt:
                  return crave::NodePtr(new crave::LessOpr(lhs, rhs));
                case ir::CBinaryOp::kLe:
                  return crave::NodePtr(new crave::LessEqualOpr(lhs, rhs));
                case ir::CBinaryOp::kGt:
                  return crave::NodePtr(new crave::GreaterOpr(lhs, rhs));
                case ir::CBinaryOp::kGe:
                  return crave::NodePtr(new crave::GreaterEqualOpr(lhs, rhs));
                case ir::CBinaryOp::kShl:
                case ir::CBinaryOp::kAShl:
                  return crave::NodePtr(new crave::ShiftLeftOpr(lhs, rhs));
                case ir::CBinaryOp::kShr: {
                  // Logical shift right is always zero-filling (unsigned LHS via Bitslice).
                  const unsigned lw = crave::expr_width_ir_node(*lhs, true);
                  if (crave::expr_signed_ir_node(*lhs, true) && lw > 0u) {
                    lhs = crave::NodePtr(new crave::Bitslice(lhs, static_cast<int>(lw - 1u), 0));
                  }
                  return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
                }
                case ir::CBinaryOp::kAShr:
                  return crave::NodePtr(new crave::ShiftRightOpr(lhs, rhs));
              }
              return lhs;
            } else if constexpr (std::is_same_v<T, ir::CTernaryExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr c, lower_expr(*node.cond));
              SVL_ASSIGN_OR_RETURN(crave::NodePtr t, lower_expr(*node.then_expr));
              SVL_ASSIGN_OR_RETURN(crave::NodePtr e, lower_expr(*node.else_expr));
              return crave::NodePtr(new crave::IfThenElse(c, t, e));
            } else if constexpr (std::is_same_v<T, ir::CSliceExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr base, lower_expr(*node.base));
              return crave::NodePtr(new crave::Bitslice(base, static_cast<int>(node.msb),
                                                        static_cast<int>(node.lsb)));
            } else if constexpr (std::is_same_v<T, ir::CCastExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr op, lower_expr(*node.operand));
              const unsigned ow = crave::expr_width_ir_node(*op, true);
              if (node.target_width > 0u) {
                if (node.target_width < ow) {
                  op = crave::NodePtr(
                      new crave::Bitslice(op, static_cast<int>(node.target_width - 1u), 0));
                } else if (node.target_width > ow) {
                  op = crave::NodePtr(new crave::ExtendExpression(op, node.target_width - ow));
                }
              }
              if (node.target_signed.has_value() && !*node.target_signed) {
                const unsigned cur_w = crave::expr_width_ir_node(*op, true);
                if (cur_w > 0u) {
                  op = crave::NodePtr(new crave::Bitslice(op, static_cast<int>(cur_w - 1u), 0));
                }
              }
              return op;
            } else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr arg, lower_expr(*node.arg));
              switch (node.kind) {
                case ir::CSysFunc::kOneHot:
                  return crave::NodePtr(new crave::OneHotExpr(arg));
                case ir::CSysFunc::kOneHot0:
                  return crave::NodePtr(new crave::OneHot0Expr(arg));
                case ir::CSysFunc::kCountOnes:
                  return crave::NodePtr(new crave::CountOnesExpr(arg));
                case ir::CSysFunc::kClog2:
                  return crave::NodePtr(new crave::Clog2Expr(arg));
                case ir::CSysFunc::kUnsigned: {
                  const unsigned aw = crave::expr_width_ir_node(*arg, true);
                  return aw > 0u ? crave::NodePtr(
                                       new crave::Bitslice(arg, static_cast<int>(aw - 1u), 0))
                                 : arg;
                }
                case ir::CSysFunc::kSigned:
                  return arg;
              }
              return arg;
            } else if constexpr (std::is_same_v<T, ir::CInsideExpr>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr val, lower_expr(*node.value));
              crave::NodePtr acc;
              for (const ir::CInsideRange& r : node.ranges) {
                SVL_ASSIGN_OR_RETURN(crave::NodePtr lo, lower_expr(*r.low));
                crave::NodePtr term;
                if (r.high == nullptr) {
                  term = crave::NodePtr(new crave::EqualOpr(val, lo));
                } else {
                  SVL_ASSIGN_OR_RETURN(crave::NodePtr hi, lower_expr(*r.high));
                  if (r.is_tol_plus_minus) {
                    term = crave::NodePtr(new crave::TolPlusMinusExpr(val, lo, hi));
                  } else if (r.is_tol_plus_pct) {
                    term = crave::NodePtr(new crave::TolPlusPctExpr(val, lo, hi));
                  } else {
                    term = crave::NodePtr(new crave::RangeExpr(val, lo, hi));
                  }
                }
                acc = acc ? crave::NodePtr(new crave::LogicalOrOpr(acc, term)) : term;
              }
              if (!acc) {
                return crave::NodePtr(new crave::Constant(false));
              }
              return crave::NodePtr(new crave::SelfDeterminedExpr(acc));
            }
          },
          expr.node);
    };

    // Helper: add a constraint node (optionally guarded by an enclosing `if`/`->` predicate).
    size_t item_seq = 0;
    auto emit_constraint = [&](const std::string& block_name, const crave::NodePtr& body,
                               const crave::NodePtr& guard, bool is_soft) {
      crave::NodePtr full =
          guard ? crave::NodePtr(new crave::LogicalOrOpr(new crave::NotOpr(guard), body)) : body;
      crave::FixWidthVisitor fwv;
      crave::NodePtr fixed(fwv.fixWidth(*full));
      const int cid = crave::new_constraint_id();
      const std::string cname =
          (item_seq == 0u) ? block_name : fmt::format("{}#{}", block_name, item_seq);
      ++item_seq;
      cm.makeConstraint(cname, cid, fixed, &ctx, is_soft, false);
    };

    // Helper: recursively emit `ConstraintItem`s.
    std::function<Status(const std::string&, const ir::ConstraintItem&, const crave::NodePtr&,
                         bool)>
        emit_item;
    emit_item = [&](const std::string& bname, const ir::ConstraintItem& item,
                    const crave::NodePtr& guard, bool block_soft) -> Status {
      return std::visit(
          [&](const auto& node) -> Status {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ir::ConstraintExprItem>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr e, lower_expr(*node.expr));
              emit_constraint(bname, e, guard, block_soft || node.is_soft);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::DistConstraintItem>) {
              // Lower `x dist { v := w, [lo:hi] :/ w }` using CRAVE's distribution machinery.
              const auto* vref = std::get_if<ir::CVarRefExpr>(&node.target->node);
              const bool is_active_var =
                  vref != nullptr && vars.contains(vref->name) && vars.at(vref->name).is_rand;
              if (!is_active_var || guard) {
                // Fallback when target is a state var or under a conditional guard:
                // enforce membership in the non-zero-weight ranges.
                SVL_ASSIGN_OR_RETURN(crave::NodePtr tgt, lower_expr(*node.target));
                crave::NodePtr any_range;
                for (const ir::DistItemIR& di : node.items) {
                  const int64_t wval =
                      TryEvalConstI64(*di.weight, req.state_values, iter_env, array_sizes)
                          .value_or(1);
                  if (wval <= 0) {
                    continue;
                  }
                  SVL_ASSIGN_OR_RETURN(crave::NodePtr lo, lower_expr(*di.low));
                  crave::NodePtr rnode;
                  if (di.high == nullptr) {
                    rnode = crave::NodePtr(new crave::EqualOpr(tgt, lo));
                  } else {
                    SVL_ASSIGN_OR_RETURN(crave::NodePtr hi, lower_expr(*di.high));
                    rnode = crave::NodePtr(new crave::RangeExpr(tgt, lo, hi));
                  }
                  any_range =
                      any_range ? crave::NodePtr(new crave::LogicalOrOpr(any_range, rnode)) : rnode;
                }
                emit_constraint(bname,
                                any_range ? any_range : crave::NodePtr(new crave::Constant(false)),
                                guard, block_soft || node.is_soft);
                return OkStatus();
              }

              const VarInfo& vi = vars.at(vref->name);
              crave::distribution<int64_t> sdist;
              crave::distribution<uint64_t> udist;
              bool has_nonzero = false;
              crave::NodePtr in_ranges;

              for (const ir::DistItemIR& di : node.items) {
                const auto lo_opt =
                    TryEvalConstI64(*di.low, req.state_values, iter_env, array_sizes);
                const auto hi_opt = di.high != nullptr ? TryEvalConstI64(*di.high, req.state_values,
                                                                         iter_env, array_sizes)
                                                       : lo_opt;
                const auto w_opt =
                    TryEvalConstI64(*di.weight, req.state_values, iter_env, array_sizes);
                if (!lo_opt.has_value() || !hi_opt.has_value() || !w_opt.has_value()) {
                  return std::unexpected(Error::Make(
                      ErrorCode::kRuntime,
                      "dist range bounds and weights must evaluate to compile/state constants",
                      item.loc));
                }
                if (*w_opt < 0) {
                  return std::unexpected(Error::Make(
                      ErrorCode::kRuntime, "negative weight in dist constraint", item.loc));
                }
                const auto w_u64 = static_cast<uint64_t>(*w_opt);
                const crave::dist_weight_kind wk = (di.kind == ir::DistWeightKind::kPerRange)
                                                       ? crave::dist_weight_kind::per_range
                                                       : crave::dist_weight_kind::per_value;
                if (w_u64 > 0u) {
                  has_nonzero = true;
                  if (vi.is_signed) {
                    const int64_t lo = std::min(*lo_opt, *hi_opt);
                    const int64_t hi = std::max(*lo_opt, *hi_opt);
                    sdist(crave::weighted_range<int64_t>(lo, hi, w_u64, wk));
                    crave::NodePtr rn =
                        (lo == hi)
                            ? crave::NodePtr(new crave::EqualOpr(
                                  vi.node,
                                  new crave::Constant(static_cast<uint64_t>(lo), vi.width, true)))
                            : crave::NodePtr(new crave::RangeExpr(
                                  vi.node,
                                  new crave::Constant(static_cast<uint64_t>(lo), vi.width, true),
                                  new crave::Constant(static_cast<uint64_t>(hi), vi.width, true)));
                    in_ranges =
                        in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
                  } else {
                    const uint64_t mask = MaskForWidth(vi.width);
                    const uint64_t lo_u = static_cast<uint64_t>(*lo_opt) & mask;
                    const uint64_t hi_u = static_cast<uint64_t>(*hi_opt) & mask;
                    const uint64_t lo = std::min(lo_u, hi_u);
                    const uint64_t hi = std::max(lo_u, hi_u);
                    udist(crave::weighted_range<uint64_t>(lo, hi, w_u64, wk));
                    crave::NodePtr rn =
                        (lo == hi) ? crave::NodePtr(new crave::EqualOpr(
                                         vi.node, new crave::Constant(lo, vi.width, false)))
                                   : crave::NodePtr(new crave::RangeExpr(
                                         vi.node, new crave::Constant(lo, vi.width, false),
                                         new crave::Constant(hi, vi.width, false)));
                    in_ranges =
                        in_ranges ? crave::NodePtr(new crave::LogicalOrOpr(in_ranges, rn)) : rn;
                  }
                }
              }

              if (!has_nonzero) {
                emit_constraint(bname, crave::NodePtr(new crave::Constant(false)), guard,
                                block_soft || node.is_soft);
                return OkStatus();
              }

              // Register `DynamicDistRefExpr` into `vcon` using CRAVE's exact Context protocol!
              const int tmp_id = crave::new_var_id();
              crave::NodePtr tmp_var =
                  ctx.new_var(static_cast<unsigned>(tmp_id), vi.width, vi.is_signed);
              auto ref_expr = std::make_shared<DynamicDistRefExpr>(
                  std::move(sdist), std::move(udist), vi.width, vi.is_signed, tmp_var);
              vcon.dist_references.emplace_back(tmp_id, std::move(ref_expr));
              vcon.user_dist_references.insert(tmp_id);
              vcon.dist_ref_to_var_map[tmp_id] = vi.id;

              crave::NodePtr bind_eq(new crave::EqualOpr(vi.node, tmp_var));
              crave::NodePtr dist_node =
                  in_ranges ? crave::NodePtr(new crave::LogicalAndOpr(bind_eq, in_ranges))
                            : bind_eq;
              emit_constraint(bname, dist_node, guard, block_soft || node.is_soft);
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::SolveOrderItem>) {
              for (const std::string& bname_var : node.before) {
                const auto bit = vars.find(bname_var);
                if (bit == vars.end() || !bit->second.is_rand) {
                  continue;
                }
                for (const std::string& aname_var : node.after) {
                  const auto ait = vars.find(aname_var);
                  if (ait == vars.end() || !ait->second.is_rand) {
                    continue;
                  }
                  if (bit->second.id != ait->second.id) {
                    solve_order.add(bit->second.id, ait->second.id);
                  }
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::ImplicationConstraintItem>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr cond, lower_expr(*node.cond));
              crave::NodePtr combined =
                  guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
              for (const ir::ConstraintItem& sub : node.body) {
                SVL_RETURN_IF_ERROR(emit_item(bname, sub, combined, block_soft));
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::IfElseConstraintItem>) {
              SVL_ASSIGN_OR_RETURN(crave::NodePtr cond, lower_expr(*node.cond));
              crave::NodePtr then_g =
                  guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, cond)) : cond;
              for (const ir::ConstraintItem& sub : node.then_body) {
                SVL_RETURN_IF_ERROR(emit_item(bname, sub, then_g, block_soft));
              }
              if (!node.else_body.empty()) {
                crave::NodePtr not_c(new crave::NotOpr(cond));
                crave::NodePtr else_g =
                    guard ? crave::NodePtr(new crave::LogicalAndOpr(guard, not_c)) : not_c;
                for (const ir::ConstraintItem& sub : node.else_body) {
                  SVL_RETURN_IF_ERROR(emit_item(bname, sub, else_g, block_soft));
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::UniqueConstraintItem>) {
              std::vector<crave::NodePtr> elems;
              for (const ir::ConstraintExprPtr& t : node.targets) {
                if (const auto* vr = std::get_if<ir::CVarRefExpr>(&t->node);
                    vr != nullptr && array_elem_names.contains(vr->name)) {
                  for (const std::string& en : array_elem_names.at(vr->name)) {
                    elems.push_back(vars.at(en).node);
                  }
                } else {
                  SVL_ASSIGN_OR_RETURN(crave::NodePtr enode, lower_expr(*t));
                  elems.push_back(std::move(enode));
                }
              }
              for (size_t a = 0; a < elems.size(); ++a) {
                for (size_t b = a + 1u; b < elems.size(); ++b) {
                  crave::NodePtr neq(new crave::NotEqualOpr(elems[a], elems[b]));
                  emit_constraint(bname, neq, guard, block_soft);
                }
              }
              return OkStatus();
            } else if constexpr (std::is_same_v<T, ir::ForeachConstraintItem>) {
              const size_t sz =
                  array_sizes.contains(node.array_name) ? array_sizes[node.array_name] : 0u;
              const auto saved = iter_env;
              for (size_t i = 0; i < sz; ++i) {
                iter_env[node.iter_var] = static_cast<int64_t>(i);
                for (const ir::ConstraintItem& sub : node.body) {
                  SVL_RETURN_IF_ERROR(emit_item(bname, sub, guard, block_soft));
                }
              }
              iter_env = saved;
              return OkStatus();
            }
          },
          item.node);
    };

    for (const ir::ConstraintBlockIR* blk : blocks) {
      item_seq = 0;
      for (const ir::ConstraintItem& item : blk->items) {
        SVL_RETURN_IF_ERROR(emit_item(blk->name, item, crave::NodePtr(), blk->is_soft));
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
  return std::make_unique<SvlCraveSolver>(options);
}

}  // namespace svl::crave_adapter
