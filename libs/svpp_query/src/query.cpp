#include "svpp/query/query.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>

namespace svpp::query {

namespace {

Result<Logic4> ParseMutationValue(std::string_view lit, uint32_t width, bool is_signed) {
  if (lit.find('\'') != std::string_view::npos) {
    auto parsed = Logic4::ParseSvLiteral(lit);
    if (!parsed.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid SV literal '{}'", lit)));
    }
    return parsed->Resize(width, is_signed);
  }
  char* end = nullptr;
  const std::string s(lit);
  const long long v = std::strtoll(s.c_str(), &end, 0);
  if (end == s.c_str()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid literal value '{}'", lit)));
  }
  return Logic4::FromI64(width, static_cast<int64_t>(v), is_signed);
}

std::string FormatVal(const Logic4& v) {
  return v.FormatCompactSv();
}

}  // namespace

std::optional<EdgeHit> TraceIndex::FindEdge(std::string_view signal_path, EdgeQueryKind kind,
                                            uint64_t after_time) const {
  const auto sid = db_.FindSignal(signal_path);
  if (!sid.has_value()) {
    return std::nullopt;
  }
  const auto& tx = db_.Signals()[sid->Index()].transitions;
  for (size_t i = 1; i < tx.size(); ++i) {
    if (tx[i].time < after_time) {
      continue;
    }
    const Bit4 prev = tx[i - 1].value.Bit(0);
    const Bit4 cur = tx[i].value.Bit(0);
    bool match = false;
    if (kind == EdgeQueryKind::kPosedge) {
      match = (prev != Bit4::kOne && cur == Bit4::kOne);
    } else if (kind == EdgeQueryKind::kNegedge) {
      match = (prev != Bit4::kZero && cur == Bit4::kZero);
    } else {
      match = (prev != cur);
    }
    if (match) {
      return EdgeHit{
          .time = tx[i].time,
          .delta = tx[i].delta,
          .prev_value = FormatVal(tx[i - 1].value),
          .new_value = FormatVal(tx[i].value),
      };
    }
  }
  return std::nullopt;
}

std::optional<FirstXHit> TraceIndex::FindFirstX(std::string_view glob_pattern) const {
  std::optional<FirstXHit> best;
  for (const wavedb::WaveSignalRecord& rec : db_.Signals()) {
    if (!wavedb::MatchGlob(glob_pattern, rec.path)) {
      continue;
    }
    for (const wavedb::WaveTransition& w : rec.transitions) {
      if (w.value.HasX()) {
        if (!best.has_value() || w.time < best->time) {
          best = FirstXHit{
              .path = rec.path,
              .time = w.time,
              .delta = w.delta,
              .value = FormatVal(w.value),
          };
        }
        break;
      }
    }
  }
  return best;
}

Result<WhatIfReport> RunWhatIf(const ir::SimDesign& design,
                               const std::vector<WhatIfMutation>& mutations,
                               std::optional<uint64_t> max_time,
                               const sim::KernelSnapshot* base_snapshot) {
  sim::RunOptions opts;
  opts.max_time = max_time;

  // 1. Baseline run.
  sim::Kernel base_kernel(design, opts);
  if (base_snapshot != nullptr) {
    base_kernel.RestoreSnapshot(*base_snapshot);
  }
  SVPP_ASSIGN_OR_RETURN(const sim::RunResult base_res, base_kernel.Run());

  // 2. Speculative mutated run.
  sim::Kernel mut_kernel(design, opts);
  if (base_snapshot != nullptr) {
    mut_kernel.RestoreSnapshot(*base_snapshot);
  }
  for (const WhatIfMutation& m : mutations) {
    const auto sid = design.FindSignal(m.signal_path);
    if (!sid.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                         fmt::format("unknown signal '{}'", m.signal_path)));
    }
    const ir::SimSignal& meta = design.signals[sid->Index()];
    SVPP_ASSIGN_OR_RETURN(const Logic4 val,
                          ParseMutationValue(m.value_literal, meta.width, meta.is_signed));
    if (m.is_force) {
      SVPP_RETURN_IF_ERROR(mut_kernel.MutableState().Force(*sid, val).has_value()
                               ? OkStatus()
                               : std::unexpected(Error::Make(ErrorCode::kRuntime, "force failed")));
    } else {
      SVPP_RETURN_IF_ERROR(
          mut_kernel.MutableState().Deposit(*sid, val).has_value()
              ? OkStatus()
              : std::unexpected(Error::Make(ErrorCode::kRuntime, "deposit failed")));
    }
  }
  SVPP_ASSIGN_OR_RETURN(const sim::RunResult mut_res, mut_kernel.Run());

  WhatIfReport rep;
  rep.end_time = mut_res.end_time;
  rep.baseline_stdout = base_res.stdout_text;
  rep.mutated_stdout = mut_res.stdout_text;
  for (const ir::SimSignal& s : design.signals) {
    const auto bv = base_kernel.State().ReadEffective(s.id);
    const auto mv = mut_kernel.State().ReadEffective(s.id);
    if (bv.has_value() && mv.has_value()) {
      const std::string bs = FormatVal(*bv);
      const std::string ms = FormatVal(*mv);
      if (bs != ms) {
        rep.signal_diffs.push_back(SignalDiff{
            .path = s.full_path,
            .baseline_value = bs,
            .mutated_value = ms,
        });
      }
    }
  }
  return rep;
}

void ActionJournal::Record(uint64_t sim_time, std::string action, std::string target,
                           std::string detail) {
  const uint64_t next_seq = entries_.size() + 1u;
  entries_.push_back(JournalEntry{
      .seq = next_seq,
      .sim_time = sim_time,
      .action = std::move(action),
      .target = std::move(target),
      .detail = std::move(detail),
  });
}

std::string ActionJournal::ExportJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.journal/1");
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const JournalEntry& e : entries_) {
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, obj, "seq", e.seq);
    yyjson_mut_obj_add_uint(doc, obj, "sim_time", e.sim_time);
    yyjson_mut_obj_add_strncpy(doc, obj, "action", e.action.data(), e.action.size());
    yyjson_mut_obj_add_strncpy(doc, obj, "target", e.target.data(), e.target.size());
    yyjson_mut_obj_add_strncpy(doc, obj, "detail", e.detail.data(), e.detail.size());
    yyjson_mut_arr_append(arr, obj);
  }
  yyjson_mut_obj_add_val(doc, root, "entries", arr);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

void SyncUiFromEvidence(UiBridge& bridge, const wavedb::EvidencePacket& pkt) {
  const uint64_t focus_t =
      pkt.x_origin_time.value_or(pkt.first_divergence_time.value_or(pkt.query_time));
  const uint64_t t_start = (focus_t > 20u) ? (focus_t - 20u) : 0u;
  const uint64_t t_end = focus_t + 20u;
  bridge.Apply(CmdFocusTime{
      .t_start = t_start,
      .t_end = t_end,
      .cursor_primary = focus_t,
      .cursor_secondary = std::nullopt,
  });

  std::vector<std::string> cone_paths;
  cone_paths.reserve(pkt.cone.size() + pkt.diffs.size());
  for (const wavedb::DriverConeNode& n : pkt.cone) {
    cone_paths.push_back(n.signal);
  }
  for (const wavedb::TraceDiffEntry& d : pkt.diffs) {
    cone_paths.push_back(d.path);
  }
  if (!cone_paths.empty()) {
    bridge.Apply(CmdHighlightCone{.signals = cone_paths});
  }

  bridge.Apply(CmdAddAnnotation{
      .time = focus_t,
      .signal_path = pkt.x_origin_signal.value_or(pkt.query),
      .label = pkt.summary,
      .severity =
          (pkt.kind == wavedb::EvidenceKind::kFindXOrigin || pkt.first_divergence_time.has_value())
              ? AnnotationSeverity::kWarning
              : AnnotationSeverity::kInfo,
  });
}

}  // namespace svpp::query
