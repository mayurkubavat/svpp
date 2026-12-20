// =============================================================================
// svpp_fc4sc/src/fc4sc_collector.cpp — Accellera FC4SC Adapter Implementation
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Translates format-neutral `svpp::ir::CovergroupIR` into runtime FC4SC objects
// (`fc4sc::dynamic_covergroup_factory`, `fc4sc::dynamic_covergroup`,
// `fc4sc::coverpoint<int64_t>`, `fc4sc::cross<int64_t, ...>`) owned inside an
// isolated per-collector `fc4sc::global` context.
//
// Adapter design notes:
//   - `<fc4sc.hpp>` is isolated inside `libs/svpp_fc4sc/src/` with
//     `FC4SC_NO_GLOBAL_USING` (FC4SC-02).
//   - Every `noexcept` boundary catches `std::exception` and `...` (FC4SC-01).
//   - Compile-time variadic `cross<int64_t, ...>` dispatched for arities 2..8
//     using `cross_bin_array` as a runtime restriction bag (FC4SC-03).
//   - In-memory `Snapshot`/`Restore` captures and restores hit counts and
//     coverpoint transition history (`snapshot_trans_state`, FC4SC-04).
//   - UCIS XML export (`xml_printer`) is thread-safe via `localtime_r` (FC4SC-05)
//     and `~fc4sc::global()` owns `dflt_scp` cleanup natively (FC4SC-06).
//   - `Sample()` uses `covergroup::sample_collect_illegal()` so an illegal-bin
//     hit records a structured `IllegalBinHit` and continues sibling coverpoints
//     (FC4SC-07, FC4SC-10).
//   - Duplicate instance names are disambiguated for `svpp` ergonomics; upstream
//     FC4SC also throws catchable `std::invalid_argument` (FC4SC-08).
//   - Dynamic transition bins use `fc4sc::trans<int64_t>(steps)` and vector
//     transition constructors natively (FC4SC-09).
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <stdexcept>

#include "fc4sc_internal.hpp"

namespace svpp::fc4sc_adapter {

namespace detail {

/// Exception-safe Error constructor for `noexcept` boundary methods (FC4SC-01).
[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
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

BinHitSnapshot CaptureBinHit(const fc4sc::bin_base_data_model* bd) {
  BinHitSnapshot snap;
  if (bd == nullptr) {
    return snap;
  }
  auto* mut = const_cast<fc4sc::bin_base_data_model*>(bd);
  snap.interval_hits = mut->get_interval_hits();
  if (const auto* def = dynamic_cast<const fc4sc::default_bin_data_model<int64_t>*>(bd)) {
    snap.default_value_hits = def->value_hits;
  }
  if (const auto* tr = dynamic_cast<const fc4sc::transition_bin_data_model<int64_t>*>(bd)) {
    snap.pattern_snaps.reserve(tr->patterns.size());
    for (const auto& pat : tr->patterns) {
      snap.pattern_snaps.push_back(
          BinHitSnapshot::PatternSnap{.threads = pat.threads, .last_sample = pat.last_sample});
    }
  }
  return snap;
}

void RestoreBinHit(fc4sc::bin_base_data_model* bd, const BinHitSnapshot& snap) {
  if (bd == nullptr) {
    return;
  }
  bd->get_interval_hits() = snap.interval_hits;
  if (auto* def = dynamic_cast<fc4sc::default_bin_data_model<int64_t>*>(bd)) {
    def->value_hits = snap.default_value_hits;
  }
  if (auto* tr = dynamic_cast<fc4sc::transition_bin_data_model<int64_t>*>(bd)) {
    const size_t n = std::min(tr->patterns.size(), snap.pattern_snaps.size());
    for (size_t i = 0; i < n; ++i) {
      tr->patterns[i].threads = snap.pattern_snaps[i].threads;
      tr->patterns[i].last_sample = snap.pattern_snaps[i].last_sample;
    }
  }
}

SvppFc4scCollector::~SvppFc4scCollector() {
  // Destroy instances and factories before freeing `ctx_` so FC4SC's
  // weak_ptr `valid_data` checks never observe dangling `cvg_data`.
  instances_.clear();
  types_.clear();
  ctx_.reset();
}

[[nodiscard]] Status SvppFc4scCollector::RegisterCovergroup(const ir::CovergroupIR& cg) noexcept {
  try {
    return RegisterCovergroupImpl(cg);
  } catch (const std::exception& ex) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc register error: ", ex.what()));
  } catch (...) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc register error: unknown exception"));
  }
}

[[nodiscard]] Result<uint32_t> SvppFc4scCollector::Instantiate(
    std::string_view type_name, std::string_view inst_name) noexcept {
  try {
    return InstantiateImpl(type_name, inst_name);
  } catch (const std::exception& ex) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc instantiate error: ", ex.what()));
  } catch (...) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc instantiate error: unknown exception"));
  }
}

[[nodiscard]] Result<std::vector<sim::IllegalBinHit>> SvppFc4scCollector::Sample(
    uint32_t inst_id, uint64_t sim_time, std::span<const sim::SamplePointValue> values) noexcept {
  try {
    return SampleImpl(inst_id, sim_time, values);
  } catch (const std::exception& ex) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc sample error: ", ex.what()));
  } catch (...) {
    return std::unexpected(
        MakeSafeErrorObj(ErrorCode::kInternal, "fc4sc sample error: unknown exception"));
  }
}

void SvppFc4scCollector::Start(uint32_t inst_id) noexcept {
  try {
    auto it = instances_.find(inst_id);
    if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
      return;
    }
    it->second->started = true;
    it->second->cg->start();
  } catch (...) {
    // Ignore invalid-handle errors in noexcept control path.
    (void)inst_id;
  }
}

void SvppFc4scCollector::Stop(uint32_t inst_id) noexcept {
  try {
    auto it = instances_.find(inst_id);
    if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
      return;
    }
    it->second->started = false;
    it->second->cg->stop();
  } catch (...) {
    (void)inst_id;
  }
}

Status SvppFc4scCollector::SetInstName(uint32_t inst_id, std::string_view inst_name) noexcept {
  try {
    auto it = instances_.find(inst_id);
    if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "SetInstName: unknown handle"));
    }
    if (inst_name.empty()) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kInvalidOption, "SetInstName: empty instance name"));
    }
    InstState& inst = *it->second;
    if (inst.inst_name == inst_name) {
      return OkStatus();
    }
    std::string unique_name(inst_name);
    uint32_t suffix = 1u;
    while (used_inst_names_.contains(unique_name)) {
      unique_name = fmt::format("{}_{}", inst_name, suffix++);
    }
    inst.cg->set_inst_name(unique_name);
    used_inst_names_.erase(inst.inst_name);
    used_inst_names_.insert(unique_name);
    inst.inst_name = std::move(unique_name);
    return OkStatus();
  } catch (const std::exception& ex) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "SetInstName: ", ex.what()));
  } catch (...) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "SetInstName: unknown error"));
  }
}

[[nodiscard]] double SvppFc4scCollector::GetInstCoverage(uint32_t inst_id) const noexcept {
  try {
    auto it = instances_.find(inst_id);
    if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
      return 0.0;
    }
    return it->second->cg->get_inst_coverage();
  } catch (...) {
    return 0.0;
  }
}

[[nodiscard]] double SvppFc4scCollector::GetTypeCoverage(
    std::string_view type_name) const noexcept {
  try {
    if (ctx_ == nullptr) {
      return 0.0;
    }
    const std::string tname(type_name);
    const auto& scopes = fc4sc::global::get_scopes_data(ctx_.get());
    const auto sit = scopes.find(_FC4SC_DEFAULT_SCOPE_TYPE_);
    if (sit == scopes.end() || sit->second == nullptr) {
      return 0.0;
    }
    if (sit->second->cvg_type_table.find(tname) == sit->second->cvg_type_table.end()) {
      return 0.0;
    }
    return fc4sc::global::get_coverage(_FC4SC_DEFAULT_SCOPE_TYPE_, tname, ctx_.get());
  } catch (...) {
    return 0.0;
  }
}

[[nodiscard]] double SvppFc4scCollector::GetTotalCoverage() const noexcept {
  try {
    if (ctx_ == nullptr || instances_.empty()) {
      return 0.0;
    }
    return fc4sc::global::get_coverage(ctx_.get());
  } catch (...) {
    return 0.0;
  }
}

[[nodiscard]] std::shared_ptr<const sim::CoverageSnapshotData> SvppFc4scCollector::CaptureSnapshot()
    const noexcept {
  try {
    auto snap = std::make_shared<Fc4scSnapshotData>();
    snap->illegal_hits = recorded_illegal_hits_;
    snap->instances.reserve(instance_order_.size());

    for (const uint32_t inst_id : instance_order_) {
      const auto it = instances_.find(inst_id);
      if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
        continue;
      }
      const InstState& inst = *it->second;
      InstanceSnapshot is;
      is.inst_id = inst_id;
      is.started = inst.started;
      is.collect = inst.cg->is_collecting();

      for (auto* cvp_base : inst.cg->cvps) {
        auto* data = cvp_base->get_data();
        if (auto* cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(data)) {
          CoverpointSnapshot cs;
          cs.misses = cpd->misses;
          for (const auto* b : cpd->bins_data) {
            cs.regular_bins.push_back(CaptureBinHit(b));
          }
          for (const auto* b : cpd->illegal_bins_data) {
            cs.illegal_bins.push_back(CaptureBinHit(b));
          }
          for (const auto* b : cpd->ignore_bins_data) {
            cs.ignore_bins.push_back(CaptureBinHit(b));
          }
          for (const auto* b : cpd->default_bins_data) {
            cs.default_bins.push_back(CaptureBinHit(b));
          }
          if (const auto* typed_cp = dynamic_cast<const fc4sc::coverpoint<int64_t>*>(cvp_base)) {
            cs.trans_state = typed_cp->snapshot_trans_state();
          }
          is.coverpoints.push_back(std::move(cs));
        } else if (auto* crsd = dynamic_cast<fc4sc::cross_data_model*>(data)) {
          CrossSnapshot xs;
          xs.misses = crsd->misses;
          xs.auto_bins = crsd->bins;
          xs.user_bin_hits.reserve(crsd->user_bins.size());
          for (const auto& ub : crsd->user_bins) {
            xs.user_bin_hits.push_back(ub.hits);
          }
          is.crosses.push_back(std::move(xs));
        }
      }
      snap->instances.push_back(std::move(is));
    }
    return snap;
  } catch (...) {
    return nullptr;
  }
}

void SvppFc4scCollector::RestoreSnapshot(
    const std::shared_ptr<const sim::CoverageSnapshotData>& snap) noexcept {
  try {
    const auto* fc_snap = dynamic_cast<const Fc4scSnapshotData*>(snap.get());
    if (fc_snap == nullptr) {
      return;
    }
    recorded_illegal_hits_ = fc_snap->illegal_hits;
    for (const InstanceSnapshot& is : fc_snap->instances) {
      auto it = instances_.find(is.inst_id);
      if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
        continue;
      }
      InstState& inst = *it->second;
      inst.started = is.started;
      if (is.collect) {
        inst.cg->start();
      } else {
        inst.cg->stop();
      }
      size_t cp_idx = 0;
      size_t crs_idx = 0;
      for (auto* cvp_base : inst.cg->cvps) {
        auto* data = cvp_base->get_data();
        if (auto* cpd = dynamic_cast<fc4sc::coverpoint_base_data_model*>(data)) {
          if (cp_idx >= is.coverpoints.size()) {
            break;
          }
          const CoverpointSnapshot& cs = is.coverpoints[cp_idx++];
          cpd->misses = cs.misses;
          for (size_t i = 0; i < std::min(cpd->bins_data.size(), cs.regular_bins.size()); ++i) {
            RestoreBinHit(cpd->bins_data[i], cs.regular_bins[i]);
          }
          for (size_t i = 0; i < std::min(cpd->illegal_bins_data.size(), cs.illegal_bins.size());
               ++i) {
            RestoreBinHit(cpd->illegal_bins_data[i], cs.illegal_bins[i]);
          }
          for (size_t i = 0; i < std::min(cpd->ignore_bins_data.size(), cs.ignore_bins.size());
               ++i) {
            RestoreBinHit(cpd->ignore_bins_data[i], cs.ignore_bins[i]);
          }
          for (size_t i = 0; i < std::min(cpd->default_bins_data.size(), cs.default_bins.size());
               ++i) {
            RestoreBinHit(cpd->default_bins_data[i], cs.default_bins[i]);
          }
          if (auto* typed_cp = dynamic_cast<fc4sc::coverpoint<int64_t>*>(cvp_base)) {
            typed_cp->restore_trans_state(cs.trans_state);
          }
        } else if (auto* crsd = dynamic_cast<fc4sc::cross_data_model*>(data)) {
          if (crs_idx >= is.crosses.size()) {
            break;
          }
          const CrossSnapshot& xs = is.crosses[crs_idx++];
          crsd->misses = xs.misses;
          crsd->bins = xs.auto_bins;
          for (size_t i = 0; i < std::min(crsd->user_bins.size(), xs.user_bin_hits.size()); ++i) {
            crsd->user_bins[i].hits = xs.user_bin_hits[i];
          }
        }
      }
    }
  } catch (...) {
    // Best-effort restore on noexcept path.
    (void)snap;
  }
}

Result<uint32_t> SvppFc4scCollector::InstantiateImpl(std::string_view type_name,
                                                     std::string_view inst_name) {
  const auto it = types_.find(std::string(type_name));
  if (it == types_.end() || it->second == nullptr) {
    return std::unexpected(MakeSafeErrorObj(
        ErrorCode::kRuntime, "unknown covergroup type '" + std::string(type_name) + "'"));
  }
  TypeState& type = *it->second;
  const uint32_t handle = next_inst_id_++;

  // Disambiguate duplicate instance names in the default scope (upstream FC4SC-08
  // now throws catchable `std::invalid_argument` on duplicates).
  std::string base_name =
      inst_name.empty() ? fmt::format("{}_{}", type_name, handle) : std::string(inst_name);
  if (type.ir.options.name.has_value() && !type.ir.options.name->empty() && inst_name.empty()) {
    base_name = *type.ir.options.name;
  }
  std::string unique_name = base_name;
  uint32_t suffix = 1;
  while (used_inst_names_.contains(unique_name)) {
    unique_name = fmt::format("{}_{}", base_name, suffix++);
  }
  used_inst_names_.insert(unique_name);

  auto inst = std::make_unique<InstState>();
  inst->type_name = std::string(type_name);
  inst->inst_name = unique_name;
  inst->loc = type.ir.loc;
  inst->type_state = &type;
  inst->cp_names = type.cp_names;
  inst->cp_count = type.cp_names.size();
  if (inst->cp_count > 0U) {
    inst->staged_vals.assign(inst->cp_count, 0);
    inst->staged_iffs.assign(inst->cp_count, false);
    for (size_t i = 0; i < inst->cp_count; ++i) {
      inst->cp_index[inst->cp_names[i]] = i;
    }
  }

  const std::string file_str =
      type.ir.loc.file == 0U ? std::string("<sv>") : fmt::format("file#{}", type.ir.loc.file);
  const int line_num = type.ir.loc.line > 0 ? static_cast<int>(type.ir.loc.line) : 1;

  inst->cg = std::make_unique<fc4sc::dynamic_covergroup>(*type.factory, unique_name,
                                                         file_str.c_str(), line_num, ctx_.get());
  ApplyCovergroupOptions(*inst->cg, type.ir.options, type.ir.type_options);

  for (size_t i = 0; i < inst->cp_count; ++i) {
    type.cp_factories[i].bind_sample(*inst->cg, inst->staged_vals[i]);
    type.cp_factories[i].bind_condition(*inst->cg, inst->staged_iffs[i]);
  }

  instance_order_.push_back(handle);
  instances_[handle] = std::move(inst);
  return handle;
}

Result<std::vector<sim::IllegalBinHit>> SvppFc4scCollector::SampleImpl(
    uint32_t inst_id, uint64_t sim_time, std::span<const sim::SamplePointValue> values) {
  auto it = instances_.find(inst_id);
  if (it == instances_.end() || it->second == nullptr || it->second->cg == nullptr) {
    return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime,
                                            fmt::format("unknown covergroup handle {}", inst_id)));
  }
  InstState& inst = *it->second;
  std::vector<sim::IllegalBinHit> hits;

  if (!inst.started) {
    for (auto* cvp : inst.cg->cvps) {
      cvp->on_stopped_sample();
    }
    return hits;
  }

  // Reset staging slots: missing coverpoints skip sampling via `iff = false`.
  for (size_t i = 0; i < inst.cp_count; ++i) {
    inst.staged_vals[i] = 0;
    inst.staged_iffs[i] = false;
  }
  for (const sim::SamplePointValue& sv : values) {
    if (sv.is_cross) {
      continue;
    }
    const auto idx_it = inst.cp_index.find(sv.coverpoint_name);
    if (idx_it == inst.cp_index.end()) {
      continue;
    }
    const size_t idx = idx_it->second;
    const bool allow_xz = inst.type_state != nullptr && idx < inst.type_state->cp_custom.size() &&
                          inst.type_state->cp_custom[idx].has_explicit_xz_bins;
    // IEEE 1800-2023 §19.5: X/Z values are excluded from sampling unless explicit 4-state bins
    // exist.
    if (!sv.iff_pass || (sv.has_xz && !allow_xz)) {
      inst.staged_iffs[idx] = false;
      continue;
    }
    inst.staged_vals[idx] = sv.is_signed ? sv.signed_val : static_cast<int64_t>(sv.unsigned_val);
    inst.staged_iffs[idx] = true;
  }

  // Use custom per-bin/cross `iff` & sparse-wildcard path when required; otherwise fast FC4SC path.
  bool has_cross_record = false;
  for (const sim::SamplePointValue& sv : values) {
    if (sv.is_cross || !sv.bin_iff_pass.empty()) {
      has_cross_record = true;
      break;
    }
  }
  if ((inst.type_state != nullptr && inst.type_state->needs_custom_sample) || has_cross_record) {
    SampleCovergroupCustom(inst, sim_time, values, hits, recorded_illegal_hits_);
    return hits;
  }

  // Sample via upstream `sample_collect_illegal()` (FC4SC-07, FC4SC-10): collects
  // illegal-bin hits without aborting sibling coverpoints or printing stderr noise.
  std::vector<fc4sc::illegal_bin_sample_exception> illegal_excs;
  inst.cg->sample_collect_illegal(illegal_excs);
  for (const auto& e : illegal_excs) {
    sim::IllegalBinHit hit;
    hit.time = sim_time;
    hit.covergroup = inst.type_name;
    hit.instance = inst.inst_name;
    hit.coverpoint = e.get_cvp_name();
    hit.bin_name = e.get_bin_name().empty() ? "illegal" : e.get_bin_name();
    hit.loc = inst.loc;
    const auto idx_it = inst.cp_index.find(hit.coverpoint);
    if (idx_it != inst.cp_index.end()) {
      hit.value = inst.staged_vals[idx_it->second];
    }
    ParseIllegalExceptionMessage(e.what(), hit.bin_name, hit.value);
    hits.push_back(hit);
    recorded_illegal_hits_.push_back(std::move(hit));
  }

  return hits;
}

}  // namespace detail

std::unique_ptr<sim::CoverageCollector> CreateFc4scCollector() noexcept {
  try {
    return std::make_unique<detail::SvppFc4scCollector>();
  } catch (...) {
    return nullptr;
  }
}

}  // namespace svpp::fc4sc_adapter
