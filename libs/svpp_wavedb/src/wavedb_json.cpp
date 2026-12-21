// =============================================================================
// libs/svpp_wavedb/src/wavedb_json.cpp — Bounded `svpp.evidence/1` JSON Codec
// =============================================================================
//
// @file wavedb_json.cpp
// @brief Implements 4-stage byte-budgeted JSON serialization for
//        `EvidencePacket`, `WaveDbStats`, and `WaveDb::TransactionsToJson()`.
// =============================================================================

#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>

#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace {

std::string SerializePacket(const EvidencePacket& pkt, uint32_t stage, bool truncated) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_strncpy(doc, root, "schema", kEvidenceSchemaV1.data(),
                             kEvidenceSchemaV1.size());
  const std::string_view kname = EvidenceKindName(pkt.kind);
  yyjson_mut_obj_add_strncpy(doc, root, "kind", kname.data(), kname.size());
  yyjson_mut_obj_add_uint(doc, root, "query_time", pkt.query_time);
  yyjson_mut_obj_add_strncpy(doc, root, "query", pkt.query.data(), pkt.query.size());
  yyjson_mut_obj_add_strncpy(doc, root, "summary", pkt.summary.data(), pkt.summary.size());
  yyjson_mut_obj_add_bool(doc, root, "truncated", truncated || pkt.truncated);
  if (pkt.wavedb_truncated) {
    yyjson_mut_obj_add_bool(doc, root, "wavedb_truncated", true);
    yyjson_mut_obj_add_uint(doc, root, "wavedb_dropped_transitions",
                            pkt.wavedb_dropped_transitions);
  }
  yyjson_mut_obj_add_uint(doc, root, "compaction_stage", stage);

  if (pkt.kind == EvidenceKind::kInspectState) {
    yyjson_mut_obj_add_uint(doc, root, "total_matched", pkt.total_matched);
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : pkt.signals.size());
    const size_t n = std::min(pkt.signals.size(), cap);
    yyjson_mut_obj_add_uint(doc, root, "returned", n);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < n; ++i) {
      const InspectSignalEntry& e = pkt.signals[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", e.path.data(), e.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "width", e.width);
      yyjson_mut_obj_add_strncpy(doc, obj, "value", e.value.data(), e.value.size());
      if (e.hex.has_value() && stage < 3u) {
        yyjson_mut_obj_add_strncpy(doc, obj, "hex", e.hex->data(), e.hex->size());
      }
      yyjson_mut_obj_add_bool(doc, obj, "has_x", e.has_x);
      yyjson_mut_obj_add_bool(doc, obj, "has_z", e.has_z);
      yyjson_mut_obj_add_uint(doc, obj, "xz_bit_count", e.xz_bit_count);
      if (stage == 0u && !e.xz_bits.empty()) {
        yyjson_mut_val* xzb = yyjson_mut_arr(doc);
        for (uint32_t b : e.xz_bits) {
          yyjson_mut_arr_add_uint(doc, xzb, b);
        }
        yyjson_mut_obj_add_val(doc, obj, "xz_bits", xzb);
      }
      yyjson_mut_obj_add_bool(doc, obj, "forced", e.forced);
      yyjson_mut_obj_add_uint(doc, obj, "sample_time", e.sample_time);
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "signals", arr);
  } else if (pkt.kind == EvidenceKind::kActiveDriverCone ||
             pkt.kind == EvidenceKind::kFindXOrigin) {
    if (pkt.x_origin_signal.has_value()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_signal", pkt.x_origin_signal->data(),
                                 pkt.x_origin_signal->size());
    }
    if (pkt.x_origin_time.has_value()) {
      yyjson_mut_obj_add_uint(doc, root, "x_origin_time", *pkt.x_origin_time);
    }
    if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_loc", pkt.x_origin_loc->data(),
                                 pkt.x_origin_loc->size());
    }
    if (pkt.x_origin_power_domain.has_value() && !pkt.x_origin_power_domain->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_domain",
                                 pkt.x_origin_power_domain->data(),
                                 pkt.x_origin_power_domain->size());
    }
    if (pkt.x_origin_power_event.has_value() && !pkt.x_origin_power_event->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_event",
                                 pkt.x_origin_power_event->data(),
                                 pkt.x_origin_power_event->size());
    }
    if (pkt.x_origin_power_detail.has_value() && !pkt.x_origin_power_detail->empty()) {
      yyjson_mut_obj_add_strncpy(doc, root, "x_origin_power_detail",
                                 pkt.x_origin_power_detail->data(),
                                 pkt.x_origin_power_detail->size());
    }
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 12u : pkt.cone.size());
    const size_t n = std::min(pkt.cone.size(), cap);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < n; ++i) {
      const DriverConeNode& c = pkt.cone[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "signal", c.signal.data(), c.signal.size());
      yyjson_mut_obj_add_uint(doc, obj, "depth", c.depth);
      yyjson_mut_obj_add_strncpy(doc, obj, "value", c.value.data(), c.value.size());
      yyjson_mut_obj_add_uint(doc, obj, "last_change_time", c.last_change_time);
      if (!c.source_loc.empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "source_loc", c.source_loc.data(),
                                   c.source_loc.size());
      }
      if (c.power_domain.has_value() && !c.power_domain->empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "power_domain", c.power_domain->data(),
                                   c.power_domain->size());
      }
      if (c.power_cause.has_value() && !c.power_cause->empty()) {
        yyjson_mut_obj_add_strncpy(doc, obj, "power_cause", c.power_cause->data(),
                                   c.power_cause->size());
      }
      if (stage < 3u && !c.inputs.empty()) {
        yyjson_mut_val* ins = yyjson_mut_arr(doc);
        for (const std::string& in_sig : c.inputs) {
          yyjson_mut_arr_add_strncpy(doc, ins, in_sig.data(), in_sig.size());
        }
        yyjson_mut_obj_add_val(doc, obj, "inputs", ins);
      }
      if (stage < 3u && !c.loads.empty()) {
        yyjson_mut_val* lds = yyjson_mut_arr(doc);
        for (const std::string& ld_sig : c.loads) {
          yyjson_mut_arr_add_strncpy(doc, lds, ld_sig.data(), ld_sig.size());
        }
        yyjson_mut_obj_add_val(doc, obj, "loads", lds);
      }
      if (stage < 3u && !c.branches.empty()) {
        yyjson_mut_val* brs = yyjson_mut_arr(doc);
        for (const BranchProvenance& br : c.branches) {
          yyjson_mut_val* bo = yyjson_mut_obj(doc);
          if (!br.loc.empty()) {
            yyjson_mut_obj_add_strncpy(doc, bo, "loc", br.loc.data(), br.loc.size());
          } else {
            yyjson_mut_obj_add_null(doc, bo, "loc");
          }
          yyjson_mut_obj_add_uint(doc, bo, "line", br.line);
          yyjson_mut_obj_add_uint(doc, bo, "col", br.col);
          yyjson_mut_obj_add_strncpy(doc, bo, "kind", br.kind.data(), br.kind.size());
          yyjson_mut_obj_add_strncpy(doc, bo, "condition", br.condition.data(),
                                     br.condition.size());
          yyjson_mut_obj_add_strncpy(doc, bo, "evaluated", br.evaluated.data(),
                                     br.evaluated.size());
          yyjson_mut_obj_add_bool(doc, bo, "taken", br.taken);
          yyjson_mut_obj_add_sint(doc, bo, "arm_index", br.arm_index);
          yyjson_mut_obj_add_uint(doc, bo, "time", br.time);
          yyjson_mut_obj_add_uint(doc, bo, "delta", br.delta);
          yyjson_mut_arr_append(brs, bo);
        }
        yyjson_mut_obj_add_val(doc, obj, "branches", brs);
      }
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "cone", arr);
  } else if (pkt.kind == EvidenceKind::kQueryWaveWindow) {
    const size_t s_cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : pkt.series.size());
    const size_t t_cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 16u : 1024u);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < std::min(pkt.series.size(), s_cap); ++i) {
      const WindowSignalSeries& ser = pkt.series[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", ser.path.data(), ser.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "width", ser.width);
      yyjson_mut_obj_add_uint(doc, obj, "total_transitions", ser.total_transitions);
      yyjson_mut_val* samps = yyjson_mut_arr(doc);
      for (size_t k = 0; k < std::min(ser.samples.size(), t_cap); ++k) {
        const auto& sp = ser.samples[k];
        yyjson_mut_val* so = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, so, "time", sp.time);
        yyjson_mut_obj_add_uint(doc, so, "delta", sp.delta);
        yyjson_mut_obj_add_strncpy(doc, so, "value", sp.value.data(), sp.value.size());
        yyjson_mut_obj_add_bool(doc, so, "has_x", sp.has_x);
        yyjson_mut_arr_append(samps, so);
      }
      yyjson_mut_obj_add_val(doc, obj, "samples", samps);
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "series", arr);
  } else if (pkt.kind == EvidenceKind::kDiffTraces) {
    if (pkt.first_divergence_time.has_value()) {
      yyjson_mut_obj_add_uint(doc, root, "first_divergence_time", *pkt.first_divergence_time);
    }
    const size_t cap = (stage >= 4u) ? 4u : ((stage >= 2u) ? 12u : pkt.diffs.size());
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < std::min(pkt.diffs.size(), cap); ++i) {
      const TraceDiffEntry& d = pkt.diffs[i];
      yyjson_mut_val* obj = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, obj, "path", d.path.data(), d.path.size());
      yyjson_mut_obj_add_uint(doc, obj, "time", d.time);
      yyjson_mut_obj_add_strncpy(doc, obj, "lhs", d.lhs_value.data(), d.lhs_value.size());
      yyjson_mut_obj_add_strncpy(doc, obj, "rhs", d.rhs_value.data(), d.rhs_value.size());
      yyjson_mut_obj_add_strncpy(doc, obj, "classification", d.classification.data(),
                                 d.classification.size());
      yyjson_mut_arr_append(arr, obj);
    }
    yyjson_mut_obj_add_val(doc, root, "diffs", arr);
  }

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace

std::string_view EvidenceKindName(EvidenceKind kind) noexcept {
  switch (kind) {
    case EvidenceKind::kInspectState:
      return "inspect_state";
    case EvidenceKind::kActiveDriverCone:
      return "active_driver_cone";
    case EvidenceKind::kFindXOrigin:
      return "find_x_origin";
    case EvidenceKind::kQueryWaveWindow:
      return "query_wave_window";
    case EvidenceKind::kDiffTraces:
      return "diff_traces";
  }
  return "inspect_state";
}

std::string EvidencePacket::ToJson(size_t budget_bytes) const {
  for (uint32_t stage = 0; stage <= 4u; ++stage) {
    std::string candidate = SerializePacket(*this, stage, stage > 0u);
    if (candidate.size() <= budget_bytes || stage == 4u) {
      return candidate;
    }
  }
  return SerializePacket(*this, 4u, true);
}

std::string WaveDbStats::ToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.wavedb_stats/1");
  yyjson_mut_obj_add_uint(doc, root, "signals", signal_count);
  yyjson_mut_obj_add_uint(doc, root, "total_transitions", total_transitions);
  yyjson_mut_obj_add_uint(doc, root, "estimated_bytes", estimated_bytes);
  yyjson_mut_obj_add_uint(doc, root, "memory_cap_bytes", memory_cap_bytes);
  yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
  yyjson_mut_obj_add_uint(doc, root, "dropped_transitions", dropped_transitions);
  yyjson_mut_obj_add_uint(doc, root, "dropped_branches", dropped_branches);
  yyjson_mut_obj_add_uint(doc, root, "dropped_events", dropped_events);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string WaveDb::TransactionsToJson() const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.transactions/1");
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const TransactionRecord& tr : transactions_) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "id", tr.id);
    yyjson_mut_obj_add_strncpy(doc, o, "stream", tr.stream.data(), tr.stream.size());
    yyjson_mut_obj_add_strncpy(doc, o, "label", tr.label.data(), tr.label.size());
    yyjson_mut_obj_add_uint(doc, o, "start_time", tr.start_time);
    yyjson_mut_obj_add_uint(doc, o, "end_time", tr.end_time);
    yyjson_mut_obj_add_bool(doc, o, "active", tr.active);
    yyjson_mut_obj_add_strncpy(doc, o, "status", tr.status.data(), tr.status.size());
    yyjson_mut_obj_add_uint(doc, o, "parent_id", tr.parent_id);
    yyjson_mut_arr_append(arr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "transactions", arr);
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace svpp::wavedb
