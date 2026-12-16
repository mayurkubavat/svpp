#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <bit>
#include <string>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace detail {

std::vector<std::string> ExtractCitations(const wavedb::EvidencePacket& pkt) {
  std::vector<std::string> citations;
  if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
    citations.push_back(*pkt.x_origin_loc);
  }
  for (const auto& node : pkt.cone) {
    if (!node.source_loc.empty() &&
        std::ranges::find(citations, node.source_loc) == citations.end()) {
      citations.push_back(node.source_loc);
    }
  }
  return citations;
}

std::vector<std::string> ParseStringArray(yyjson_val* args, const char* key) {
  std::vector<std::string> out;
  if (args == nullptr || !yyjson_is_obj(args)) {
    return out;
  }
  yyjson_val* arr = yyjson_obj_get(args, key);
  if (arr == nullptr || !yyjson_is_arr(arr)) {
    return out;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* it = nullptr;
  yyjson_arr_foreach(arr, idx, max, it) {
    if (yyjson_is_str(it)) {
      out.emplace_back(yyjson_get_str(it), yyjson_get_len(it));
    }
  }
  return out;
}

std::string TruncateTitle(std::string_view q) {
  std::string t;
  t.reserve(std::min<size_t>(q.size(), 44u));
  for (char c : q) {
    if (c == '\n' || c == '\r') {
      t.push_back(' ');
    } else {
      t.push_back(c);
    }
    if (t.size() >= 42u) {
      t.append("…");
      break;
    }
  }
  return t.empty() ? "New Chat" : t;
}

yyjson_mut_val* BuildOllamaStatusObj(yyjson_mut_doc* doc, const CachedOllamaStatus& status) {
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, obj, "checked", status.checked);
  yyjson_mut_obj_add_bool(doc, obj, "reachable", status.reachable);
  yyjson_mut_obj_add_strncpy(doc, obj, "url", status.url.data(), status.url.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "host", status.host.data(), status.host.size());
  yyjson_mut_obj_add_uint(doc, obj, "port", status.port);
  yyjson_mut_val* models = yyjson_mut_arr(doc);
  for (const std::string& m : status.models) {
    yyjson_mut_arr_add_strncpy(doc, models, m.data(), m.size());
  }
  yyjson_mut_obj_add_val(doc, obj, "models", models);

  yyjson_mut_val* infos = yyjson_mut_arr(doc);
  for (const ai::OllamaModelInfo& mi : status.model_infos) {
    yyjson_mut_val* io = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, io, "name", mi.name.data(), mi.name.size());
    yyjson_mut_obj_add_uint(doc, io, "size_bytes", mi.size_bytes);
    yyjson_mut_obj_add_strncpy(doc, io, "parameter_size", mi.parameter_size.data(),
                               mi.parameter_size.size());
    yyjson_mut_obj_add_strncpy(doc, io, "quantization", mi.quantization.data(),
                               mi.quantization.size());
    yyjson_mut_obj_add_strncpy(doc, io, "family", mi.family.data(), mi.family.size());
    yyjson_mut_obj_add_bool(doc, io, "loaded_in_vram", mi.loaded_in_vram);
    yyjson_mut_obj_add_uint(doc, io, "context_length", mi.context_length);
    yyjson_mut_val* caps = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_bool(doc, caps, "tools", mi.capabilities.tools);
    yyjson_mut_obj_add_bool(doc, caps, "chat", mi.capabilities.chat);
    yyjson_mut_obj_add_bool(doc, caps, "vision", mi.capabilities.vision);
    yyjson_mut_obj_add_bool(doc, caps, "vision_only_warning", mi.capabilities.vision_only_warning);
    yyjson_mut_obj_add_val(doc, io, "capabilities", caps);
    yyjson_mut_arr_append(infos, io);
  }
  yyjson_mut_obj_add_val(doc, obj, "model_infos", infos);

  if (status.fast_model.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "fast_model", status.fast_model->data(),
                               status.fast_model->size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "fast_model");
  }
  if (status.coder_model.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "coder_model", status.coder_model->data(),
                               status.coder_model->size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "coder_model");
  }
  if (status.selected_model.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "selected_model", status.selected_model->data(),
                               status.selected_model->size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "selected_model");
  }
  const std::optional<std::string>& active =
      status.selected_model.has_value()
          ? status.selected_model
          : (status.coder_model.has_value() ? status.coder_model : status.fast_model);
  if (active.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "active_model", active->data(), active->size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "active_model");
  }
  if (!status.error.empty()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "error", status.error.data(), status.error.size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "error");
  }
  yyjson_mut_obj_add_uint(doc, obj, "checked_at_ms", status.checked_at_ms);
  return obj;
}

std::string SerializeOllamaStatusJson(const CachedOllamaStatus& status) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_doc_set_root(doc, BuildOllamaStatusObj(doc, status));
  return WriteMut(doc);
}

yyjson_mut_val* BuildChatMetricsObj(yyjson_mut_doc* doc, const ai::ChatMetrics& metrics) {
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, obj, "prompt_eval_count", metrics.prompt_eval_count);
  yyjson_mut_obj_add_uint(doc, obj, "prompt_eval_duration_ns", metrics.prompt_eval_duration_ns);
  yyjson_mut_obj_add_uint(doc, obj, "eval_count", metrics.eval_count);
  yyjson_mut_obj_add_uint(doc, obj, "eval_duration_ns", metrics.eval_duration_ns);
  yyjson_mut_obj_add_uint(doc, obj, "context_length", metrics.context_length);
  yyjson_mut_obj_add_real(doc, obj, "context_pct", metrics.context_pct);
  yyjson_mut_obj_add_real(doc, obj, "prompt_eval_ms", metrics.prompt_eval_ms);
  yyjson_mut_obj_add_bool(doc, obj, "kv_cache_likely_hit", metrics.kv_cache_likely_hit);
  yyjson_mut_obj_add_bool(doc, obj, "auto_compact_recommended", metrics.auto_compact_recommended);
  return obj;
}

namespace {

yyjson_mut_val* BuildToolRecordObj(yyjson_mut_doc* doc, const ai::ChatUiToolRecord& tr) {
  yyjson_mut_val* o = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_strncpy(doc, o, "call_id", tr.call_id.data(), tr.call_id.size());
  yyjson_mut_obj_add_strncpy(doc, o, "tool", tr.tool_name.data(), tr.tool_name.size());
  yyjson_mut_obj_add_strncpy(doc, o, "arguments_json", tr.arguments_json.data(),
                             tr.arguments_json.size());
  yyjson_mut_obj_add_bool(doc, o, "ok", tr.ok);
  yyjson_mut_obj_add_strncpy(doc, o, "summary", tr.summary.data(), tr.summary.size());
  yyjson_mut_obj_add_strncpy(doc, o, "output_json", tr.output_json.data(), tr.output_json.size());
  if (tr.evidence_json.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, o, "evidence_json", tr.evidence_json->data(),
                               tr.evidence_json->size());
  } else {
    yyjson_mut_obj_add_null(doc, o, "evidence_json");
  }
  yyjson_mut_obj_add_bool(doc, o, "proposed_decision", tr.proposed_decision);
  return o;
}

std::string_view FormatTimescaleExpPart(int32_t exp) noexcept {
  switch (exp) {
    case 0:
      return "1s";
    case -1:
      return "100ms";
    case -2:
      return "10ms";
    case -3:
      return "1ms";
    case -4:
      return "100us";
    case -5:
      return "10us";
    case -6:
      return "1us";
    case -7:
      return "100ns";
    case -8:
      return "10ns";
    case -9:
      return "1ns";
    case -10:
      return "100ps";
    case -11:
      return "10ps";
    case -12:
      return "1ps";
    case -13:
      return "100fs";
    case -14:
      return "10fs";
    case -15:
      return "1fs";
    default:
      return "";
  }
}

std::string_view TimeUnitLabelForExp(int32_t exp) noexcept {
  if (exp > 0 || exp < -15) {
    return "ticks";
  }
  if (exp == 0) {
    return "s";
  }
  if (exp >= -3) {
    return "ms";
  }
  if (exp >= -6) {
    return "us";
  }
  if (exp >= -9) {
    return "ns";
  }
  if (exp >= -12) {
    return "ps";
  }
  return "fs";
}

void AddTimescaleFields(yyjson_mut_doc* doc, yyjson_mut_val* obj, int32_t unit_exp,
                        int32_t precision_exp) {
  const std::string_view unit_part = FormatTimescaleExpPart(unit_exp);
  const std::string_view prec_part = FormatTimescaleExpPart(precision_exp);
  const std::string_view label = TimeUnitLabelForExp(precision_exp);
  const std::string ts_str = (!unit_part.empty() && !prec_part.empty())
                                 ? fmt::format("{} / {}", unit_part, prec_part)
                                 : std::string("1 tick");
  yyjson_mut_obj_add_int(doc, obj, "timeunit_exp", unit_exp);
  yyjson_mut_obj_add_int(doc, obj, "timeprecision_exp", precision_exp);
  yyjson_mut_obj_add_uint(doc, obj, "time_precision_step", 1u);
  yyjson_mut_obj_add_strncpy(doc, obj, "time_unit_label", label.data(), label.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "timescale_str", ts_str.data(), ts_str.size());
}

yyjson_mut_val* BuildDeltaTransitionsArr(yyjson_mut_doc* doc,
                                         const std::vector<wavedb::DeltaTransitionEntry>& entries) {
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const wavedb::DeltaTransitionEntry& e : entries) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "path", e.path.data(), e.path.size());
    yyjson_mut_obj_add_uint(doc, o, "width", e.width);
    yyjson_mut_obj_add_uint(doc, o, "time", e.time);
    yyjson_mut_obj_add_uint(doc, o, "delta", e.delta);
    yyjson_mut_obj_add_strncpy(doc, o, "value", e.value.data(), e.value.size());
    yyjson_mut_obj_add_strncpy(doc, o, "hex", e.hex.data(), e.hex.size());
    yyjson_mut_obj_add_bool(doc, o, "has_x", e.has_x);
    yyjson_mut_obj_add_bool(doc, o, "has_z", e.has_z);
    yyjson_mut_obj_add_bool(doc, o, "forced", e.forced);
    if (!e.source_loc.empty()) {
      yyjson_mut_obj_add_strncpy(doc, o, "source_loc", e.source_loc.data(), e.source_loc.size());
    } else {
      yyjson_mut_obj_add_null(doc, o, "source_loc");
    }
    yyjson_mut_arr_append(arr, o);
  }
  return arr;
}

}  // namespace

yyjson_mut_val* BuildOllamaJobObj(yyjson_mut_doc* doc, const OllamaJobSnapshot& job) {
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_strncpy(doc, obj, "job_id", job.job_id.data(), job.job_id.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "thread_id", job.thread_id.data(), job.thread_id.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "status", job.status.data(), job.status.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "mode", job.mode.data(), job.mode.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "intent", job.intent.data(), job.intent.size());
  yyjson_mut_obj_add_bool(doc, obj, "used_evidence", job.attach_evidence);
  yyjson_mut_obj_add_strncpy(doc, obj, "model", job.model.data(), job.model.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "headline", job.headline.data(), job.headline.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "detail", job.detail.data(), job.detail.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "partial_text", job.partial_text.data(),
                             job.partial_text.size());
  yyjson_mut_val* cits = yyjson_mut_arr(doc);
  for (const std::string& c : job.citations) {
    yyjson_mut_arr_add_strncpy(doc, cits, c.data(), c.size());
  }
  yyjson_mut_obj_add_val(doc, obj, "citations", cits);
  yyjson_mut_val* tcs = yyjson_mut_arr(doc);
  for (const ai::ChatUiToolRecord& tr : job.tool_calls) {
    yyjson_mut_arr_append(tcs, BuildToolRecordObj(doc, tr));
  }
  yyjson_mut_obj_add_val(doc, obj, "tool_calls", tcs);
  yyjson_mut_obj_add_val(doc, obj, "metrics", BuildChatMetricsObj(doc, job.metrics));
  yyjson_mut_obj_add_bool(doc, obj, "tools_fallback_used", job.tools_fallback_used);
  if (!job.error.empty()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "error", job.error.data(), job.error.size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, "error");
  }
  yyjson_mut_obj_add_bool(doc, obj, "cancelled", job.cancelled);
  yyjson_mut_obj_add_uint(doc, obj, "updated_at_ms", job.updated_at_ms);
  return obj;
}

std::string SerializeOllamaJobJson(const OllamaJobSnapshot& job) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_doc_set_root(doc, BuildOllamaJobObj(doc, job));
  return WriteMut(doc);
}

std::string SerializeCopilotSettingsJson(const CopilotSettings& settings) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, r);
  yyjson_mut_obj_add_strncpy(doc, r, "mode", settings.mode.data(), settings.mode.size());
  yyjson_mut_obj_add_strncpy(doc, r, "keep_alive", settings.keep_alive.data(),
                             settings.keep_alive.size());
  yyjson_mut_obj_add_strncpy(doc, r, "custom_instructions", settings.custom_instructions.data(),
                             settings.custom_instructions.size());
  if (settings.selected_model.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, r, "selected_model", settings.selected_model->data(),
                               settings.selected_model->size());
  } else {
    yyjson_mut_obj_add_null(doc, r, "selected_model");
  }
  return WriteMut(doc);
}

std::string SerializeThreadListJson(const std::vector<ai::ChatThread>& threads,
                                    std::string_view active_thread_id) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, r);
  yyjson_mut_obj_add_strncpy(doc, r, "active_thread_id", active_thread_id.data(),
                             active_thread_id.size());
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const ai::ChatThread& th : threads) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, o, "id", th.id.data(), th.id.size());
    yyjson_mut_obj_add_strncpy(doc, o, "title", th.title.data(), th.title.size());
    yyjson_mut_obj_add_uint(doc, o, "turn_count", th.turn_count);
    yyjson_mut_obj_add_uint(doc, o, "compaction_count", th.compaction_count);
    yyjson_mut_obj_add_uint(doc, o, "message_count", th.ui_messages.size());
    yyjson_mut_obj_add_uint(doc, o, "updated_at_ms", th.updated_at_ms);
    yyjson_mut_obj_add_val(doc, o, "metrics", BuildChatMetricsObj(doc, th.last_metrics));
    yyjson_mut_arr_append(arr, o);
  }
  yyjson_mut_obj_add_val(doc, r, "threads", arr);
  return WriteMut(doc);
}

std::string SerializeThreadDetailJson(const ai::ChatThread& thread) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, r);
  yyjson_mut_obj_add_strncpy(doc, r, "id", thread.id.data(), thread.id.size());
  yyjson_mut_obj_add_strncpy(doc, r, "title", thread.title.data(), thread.title.size());
  yyjson_mut_obj_add_uint(doc, r, "turn_count", thread.turn_count);
  yyjson_mut_obj_add_uint(doc, r, "compaction_count", thread.compaction_count);
  yyjson_mut_obj_add_strncpy(doc, r, "keep_alive", thread.keep_alive.data(),
                             thread.keep_alive.size());
  yyjson_mut_obj_add_val(doc, r, "metrics", BuildChatMetricsObj(doc, thread.last_metrics));
  yyjson_mut_val* msgs = yyjson_mut_arr(doc);
  for (const ai::ChatUiMessage& m : thread.ui_messages) {
    yyjson_mut_val* mo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, mo, "id", m.id.data(), m.id.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "job_id", m.job_id.data(), m.job_id.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "role", m.role.data(), m.role.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "headline", m.headline.data(), m.headline.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "detail", m.detail.data(), m.detail.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "model", m.model.data(), m.model.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "intent", m.intent.data(), m.intent.size());
    yyjson_mut_obj_add_bool(doc, mo, "used_evidence", m.used_evidence);
    yyjson_mut_obj_add_bool(doc, mo, "cancelled", m.cancelled);
    yyjson_mut_val* cits = yyjson_mut_arr(doc);
    for (const std::string& c : m.citations) {
      yyjson_mut_arr_add_strncpy(doc, cits, c.data(), c.size());
    }
    yyjson_mut_obj_add_val(doc, mo, "citations", cits);
    yyjson_mut_val* tcs = yyjson_mut_arr(doc);
    for (const ai::ChatUiToolRecord& tr : m.tool_calls) {
      yyjson_mut_arr_append(tcs, BuildToolRecordObj(doc, tr));
    }
    yyjson_mut_obj_add_val(doc, mo, "tool_calls", tcs);
    yyjson_mut_arr_append(msgs, mo);
  }
  yyjson_mut_obj_add_val(doc, r, "messages", msgs);
  return WriteMut(doc);
}

std::string SerializeTokenEventJson(std::string_view job_id, std::string_view thread_id,
                                    std::string_view delta, size_t accumulated_len) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "thread_id", thread_id.data(), thread_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "delta", delta.data(), delta.size());
  yyjson_mut_obj_add_uint(d, r, "accumulated_len", accumulated_len);
  return WriteMut(d);
}

std::string SerializeToolStartJson(std::string_view job_id, std::string_view thread_id,
                                   const ai::ToolCallEvent& ev) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "thread_id", thread_id.data(), thread_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "call_id", ev.call_id.data(), ev.call_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "tool", ev.tool_name.data(), ev.tool_name.size());
  yyjson_mut_obj_add_strncpy(d, r, "arguments_json", ev.arguments_json.data(),
                             ev.arguments_json.size());
  return WriteMut(d);
}

std::string SerializeToolDoneJson(std::string_view job_id, std::string_view thread_id,
                                  const ai::ToolDoneEvent& ev) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "thread_id", thread_id.data(), thread_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "call_id", ev.call_id.data(), ev.call_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "tool", ev.tool_name.data(), ev.tool_name.size());
  yyjson_mut_obj_add_bool(d, r, "ok", ev.result.ok);
  yyjson_mut_obj_add_strncpy(d, r, "summary", ev.result.summary.data(), ev.result.summary.size());
  yyjson_mut_obj_add_strncpy(d, r, "output_json", ev.result.output_json.data(),
                             ev.result.output_json.size());
  if (ev.result.evidence_json.has_value()) {
    yyjson_mut_obj_add_strncpy(d, r, "evidence_json", ev.result.evidence_json->data(),
                               ev.result.evidence_json->size());
  } else {
    yyjson_mut_obj_add_null(d, r, "evidence_json");
  }
  yyjson_mut_val* cits = yyjson_mut_arr(d);
  for (const std::string& c : ev.result.citations) {
    yyjson_mut_arr_add_strncpy(d, cits, c.data(), c.size());
  }
  yyjson_mut_obj_add_val(d, r, "citations", cits);
  yyjson_mut_obj_add_bool(d, r, "proposed_decision", ev.result.proposed_decision);
  return WriteMut(d);
}

std::string SerializeCopilotErrorJson(std::string_view job_id, std::string_view thread_id,
                                      std::string_view error) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "thread_id", thread_id.data(), thread_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "error", error.data(), error.size());
  return WriteMut(d);
}

std::string BuildDiffTracesEvidenceJson(const wavedb::EvidencePacket& pkt, size_t compared_ports) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_str(d, r, "schema", "svpp.evidence/1");
  yyjson_mut_obj_add_str(d, r, "kind", "diff_traces");
  const bool equiv = !pkt.first_divergence_time.has_value() && pkt.diffs.empty();
  yyjson_mut_obj_add_str(d, r, "status", equiv ? "ok" : "diverged");
  yyjson_mut_obj_add_uint(d, r, "token_estimate", 256u);
  yyjson_mut_obj_add_uint(d, r, "max_tokens", 1800u);
  yyjson_mut_obj_add_bool(d, r, "truncated", pkt.truncated);

  yyjson_mut_val* payload = yyjson_mut_obj(d);
  yyjson_mut_obj_add_bool(d, payload, "equivalent", equiv);
  if (pkt.first_divergence_time.has_value()) {
    yyjson_mut_obj_add_uint(d, payload, "t_div", *pkt.first_divergence_time);
  } else {
    yyjson_mut_obj_add_null(d, payload, "t_div");
  }
  yyjson_mut_obj_add_uint(d, payload, "compared_ports", compared_ports);
  yyjson_mut_val* divs = yyjson_mut_arr(d);
  yyjson_mut_val* xgs = yyjson_mut_arr(d);
  for (const auto& de : pkt.diffs) {
    yyjson_mut_val* o = yyjson_mut_obj(d);
    yyjson_mut_obj_add_uint(d, o, "time", de.time);
    yyjson_mut_obj_add_strncpy(d, o, "ref_signal", de.path.data(), de.path.size());
    yyjson_mut_obj_add_strncpy(d, o, "dut_signal", de.path.data(), de.path.size());
    yyjson_mut_obj_add_strncpy(d, o, "ref_value", de.lhs_value.data(), de.lhs_value.size());
    yyjson_mut_obj_add_strncpy(d, o, "dut_value", de.rhs_value.data(), de.rhs_value.size());
    yyjson_mut_obj_add_strncpy(d, o, "kind", de.classification.data(), de.classification.size());
    yyjson_mut_arr_append(divs, o);
    if (de.classification == "x_mismatch") {
      yyjson_mut_val* xo = yyjson_mut_obj(d);
      yyjson_mut_obj_add_uint(d, xo, "time", de.time);
      yyjson_mut_obj_add_strncpy(d, xo, "ref_signal", de.path.data(), de.path.size());
      yyjson_mut_obj_add_strncpy(d, xo, "dut_signal", de.path.data(), de.path.size());
      yyjson_mut_obj_add_strncpy(d, xo, "dut_value", de.rhs_value.data(), de.rhs_value.size());
      yyjson_mut_arr_append(xgs, xo);
    }
  }
  yyjson_mut_obj_add_val(d, payload, "divergences", divs);
  yyjson_mut_obj_add_val(d, payload, "x_guard_violations", xgs);
  yyjson_mut_obj_add_val(d, payload, "local_causal_cone", yyjson_mut_arr(d));
  yyjson_mut_obj_add_val(d, r, "payload", payload);
  return WriteMut(d);
}

}  // namespace detail

yyjson_mut_val* StudioController::BuildActiveForcesJsonUnlocked(yyjson_mut_doc* doc) const {
  auto* list = yyjson_mut_arr(doc);
  if (kernel_ == nullptr) {
    return list;
  }
  // Kernel state includes SV procedural force/release, which can supersede RPC actions.
  for (const auto& force : kernel_->ActiveForces()) {
    auto* item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, item, "path", force.path.data(), force.path.size());
    yyjson_mut_obj_add_strncpy(doc, item, "value", force.value.data(), force.value.size());
    yyjson_mut_obj_add_str(doc, item, "kind", "force");
    const auto it = std::ranges::find_if(active_forces_, [&](const ActiveForceState& entry) {
      return entry.path == force.path && entry.value == force.value &&
             entry.applied_at_time == kernel_->CurrentTime();
    });
    if (it != active_forces_.end()) {
      yyjson_mut_obj_add_uint(doc, item, "applied_at_time", it->applied_at_time);
    } else {
      yyjson_mut_obj_add_null(doc, item, "applied_at_time");
    }
    yyjson_mut_arr_append(list, item);
  }
  return list;
}

std::string StudioController::BuildWorkspaceSummaryJsonUnlocked() const {
  const UiState st = ui_.Snapshot();
  const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

  CachedOllamaStatus ai_status;
  OllamaJobSnapshot ai_job;
  {
    const std::scoped_lock ai_lk(ai_mu_);
    ai_status = ollama_status_;
    ai_job = active_job_;
  }

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_strncpy(doc, root, "title", title_.data(), title_.size());
  if (demo_key_.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, root, "demo_key", demo_key_->data(), demo_key_->size());
  } else {
    yyjson_mut_obj_add_null(doc, root, "demo_key");
  }
  yyjson_mut_obj_add_strncpy(doc, root, "source_path", source_path_.data(), source_path_.size());
  yyjson_mut_obj_add_uint(doc, root, "source_revision", source_revision_);
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
  detail::AddTimescaleFields(doc, root, design_.timescale.unit_exp,
                             design_.timescale.precision_exp);
  yyjson_mut_obj_add_uint(doc, root, "signal_count", design_.signals.size());
  yyjson_mut_obj_add_uint(doc, root, "assertions_passed", last_run_.assertions_passed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_failed", last_run_.assertions_failed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_covered", last_run_.assertions_covered);
  yyjson_mut_obj_add_uint(doc, root, "driver_port", driver_port_);

  yyjson_mut_val* mb = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, mb, "enabled", mailbox_dir_.has_value());
  if (mailbox_dir_.has_value()) {
    const std::string d = mailbox_dir_->string();
    yyjson_mut_obj_add_strncpy(doc, mb, "dir", d.data(), d.size());
  } else {
    yyjson_mut_obj_add_null(doc, mb, "dir");
  }
  yyjson_mut_obj_add_uint(doc, mb, "commands_processed", mcp_commands_processed_);
  if (mcp_last_command_.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, mb, "last_command", mcp_last_command_->data(),
                               mcp_last_command_->size());
  } else {
    yyjson_mut_obj_add_null(doc, mb, "last_command");
  }
  yyjson_mut_obj_add_val(doc, root, "mcp_bridge", mb);

  yyjson_mut_val* sc = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_bool(doc, sc, "available", kernel_ != nullptr);
  yyjson_mut_obj_add_uint(doc, sc, "time", kernel_ != nullptr ? kernel_->CurrentTime() : 0u);
  yyjson_mut_obj_add_uint(doc, sc, "delta_count", last_run_.delta_count);
  const std::string_view stop_name =
      (last_run_.stop_event.reason != sim::StopReason::kNone)
          ? sim::StopReasonName(last_run_.stop_event.reason)
          : (last_run_.finished_by_system_task ? std::string_view("finished")
                                               : std::string_view("paused"));
  yyjson_mut_obj_add_strncpy(doc, sc, "stop_reason", stop_name.data(), stop_name.size());
  yyjson_mut_obj_add_bool(
      doc, sc, "finished",
      kernel_ != nullptr ? kernel_->IsFinished() : last_run_.finished_by_system_task);
  yyjson_mut_obj_add_uint(doc, sc, "max_time", max_time_);
  yyjson_mut_obj_add_str(doc, sc, "backend", "cpp23-scalar");
  yyjson_mut_obj_add_bool(doc, sc, "under_ai", false);
  auto* active = BuildActiveForcesJsonUnlocked(doc);
  yyjson_mut_obj_add_uint(doc, sc, "forced_count", yyjson_mut_arr_size(active));
  yyjson_mut_obj_add_val(doc, sc, "active_forces", active);
  yyjson_mut_obj_add_val(doc, root, "sim_control", sc);

  yyjson_mut_obj_add_val(doc, root, "mcp_decision_ids", yyjson_mut_arr(doc));
  const std::string ollama_url =
      fmt::format("http://{}:{}", ollama_endpoint_.host, ollama_endpoint_.port);
  yyjson_mut_obj_add_strncpy(doc, root, "ollama_url", ollama_url.data(), ollama_url.size());
  yyjson_mut_obj_add_bool(doc, root, "ai_busy", ai_job.status == "running");
  yyjson_mut_obj_add_val(doc, root, "ollama_status", detail::BuildOllamaStatusObj(doc, ai_status));
  if (!ai_job.job_id.empty()) {
    yyjson_mut_obj_add_val(doc, root, "ai_job", detail::BuildOllamaJobObj(doc, ai_job));
  } else {
    yyjson_mut_obj_add_null(doc, root, "ai_job");
  }
  yyjson_mut_obj_add_strncpy(doc, root, "sim_stdout", last_run_.stdout_text.data(),
                             last_run_.stdout_text.size());
  if (focused_source_.has_value()) {
    yyjson_mut_val* fs = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, fs, "file", focused_source_->file.data(),
                               focused_source_->file.size());
    yyjson_mut_obj_add_uint(doc, fs, "line", focused_source_->line);
    yyjson_mut_obj_add_val(doc, root, "focused_source", fs);
  } else {
    yyjson_mut_obj_add_null(doc, root, "focused_source");
  }

  yyjson_mut_val* sfiles = yyjson_mut_arr(doc);
  std::vector<std::string> sorted_sfiles;
  sorted_sfiles.reserve(source_texts_.size());
  for (const auto& [fp, _] : source_texts_) {
    sorted_sfiles.push_back(fp);
  }
  std::ranges::sort(sorted_sfiles);
  for (const std::string& fp : sorted_sfiles) {
    yyjson_mut_arr_add_strncpy(doc, sfiles, fp.data(), fp.size());
  }
  yyjson_mut_obj_add_val(doc, root, "source_files", sfiles);

  yyjson_mut_val* scopes = yyjson_mut_arr(doc);
  for (const ir::SimScope& scope : design_.scopes) {
    yyjson_mut_val* so = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, so, "scope", scope.full_path.data(), scope.full_path.size());
    yyjson_mut_val* sigs = yyjson_mut_arr(doc);
    for (SignalId sid : scope.signals) {
      const ir::SimSignal& s = design_.signals[sid.Index()];
      const auto tv = wavedb_.ValueAt(sid, c1);
      const Logic4 lv = tv.has_value() ? tv->value : Logic4::AllX(s.width, s.is_signed);
      const std::string vs = lv.FormatCompactSv();
      yyjson_mut_val* sjo = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, sjo, "path", s.full_path.data(), s.full_path.size());
      yyjson_mut_obj_add_strncpy(doc, sjo, "name", s.name.data(), s.name.size());
      yyjson_mut_obj_add_strncpy(doc, sjo, "scope", scope.full_path.data(), scope.full_path.size());
      yyjson_mut_obj_add_uint(doc, sjo, "width", s.width);
      yyjson_mut_obj_add_bool(doc, sjo, "signed", s.is_signed);
      yyjson_mut_obj_add_strncpy(doc, sjo, "value_at_c1", vs.data(), vs.size());
      yyjson_mut_obj_add_bool(doc, sjo, "has_x", lv.HasX());
      yyjson_mut_obj_add_bool(doc, sjo, "has_z", lv.HasZ());
      yyjson_mut_obj_add_bool(
          doc, sjo, "watched",
          std::ranges::find(st.watched_signals, s.full_path) != st.watched_signals.end());
      yyjson_mut_obj_add_bool(
          doc, sjo, "in_cone",
          std::ranges::find(st.highlighted_cone, s.full_path) != st.highlighted_cone.end());
      yyjson_mut_arr_append(sigs, sjo);
    }
    yyjson_mut_obj_add_val(doc, so, "signals", sigs);
    yyjson_mut_arr_append(scopes, so);
  }
  yyjson_mut_obj_add_val(doc, root, "scopes", scopes);

  yyjson_mut_val* cons = yyjson_mut_arr(doc);
  for (const ConsoleLine& cl : console_) {
    yyjson_mut_val* co = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, co, "source", cl.source.data(), cl.source.size());
    yyjson_mut_obj_add_strncpy(doc, co, "headline", cl.headline.data(), cl.headline.size());
    yyjson_mut_obj_add_strncpy(doc, co, "detail", cl.detail.data(), cl.detail.size());
    yyjson_mut_arr_append(cons, co);
  }
  yyjson_mut_obj_add_val(doc, root, "console", cons);

  const std::string ui_json = st.ToJson();
  if (yyjson_doc* udoc = yyjson_read(ui_json.data(), ui_json.size(), 0); udoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "ui_state",
                           yyjson_val_mut_copy(doc, yyjson_doc_get_root(udoc)));
    yyjson_doc_free(udoc);
  }

  if (last_evidence_json_.has_value()) {
    if (yyjson_doc* edoc = yyjson_read(last_evidence_json_->data(), last_evidence_json_->size(), 0);
        edoc != nullptr) {
      yyjson_mut_obj_add_val(doc, root, "last_evidence",
                             yyjson_val_mut_copy(doc, yyjson_doc_get_root(edoc)));
      yyjson_doc_free(edoc);
    }
  } else {
    yyjson_mut_obj_add_null(doc, root, "last_evidence");
  }

  return detail::WriteMut(doc);
}

std::string StudioController::BuildWaveformWindowJsonUnlocked(
    const std::vector<std::string>& filter_sigs, std::optional<uint64_t> t_start,
    std::optional<uint64_t> t_end) const {
  const UiState st = ui_.Snapshot();
  const uint64_t ts = t_start.value_or(st.viewport.t_start);
  const uint64_t default_te = (st.viewport.t_end > ts)
                                  ? st.viewport.t_end
                                  : std::max<uint64_t>(ts + 1u, last_run_.end_time);
  const uint64_t te = t_end.value_or(default_te);
  const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_uint(doc, root, "t_start", ts);
  yyjson_mut_obj_add_uint(doc, root, "t_end", te);
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
  detail::AddTimescaleFields(doc, root, design_.timescale.unit_exp,
                             design_.timescale.precision_exp);
  if (st.viewport.cursor_primary.has_value()) {
    yyjson_mut_obj_add_uint(doc, root, "cursor_primary", *st.viewport.cursor_primary);
  } else {
    yyjson_mut_obj_add_null(doc, root, "cursor_primary");
  }
  if (st.viewport.cursor_secondary.has_value()) {
    yyjson_mut_obj_add_uint(doc, root, "cursor_secondary", *st.viewport.cursor_secondary);
  } else {
    yyjson_mut_obj_add_null(doc, root, "cursor_secondary");
  }

  const std::vector<std::string>& target_list =
      !filter_sigs.empty() ? filter_sigs : st.watched_signals;
  yyjson_mut_val* rows = yyjson_mut_arr(doc);
  for (const std::string& path : target_list) {
    const auto sid = design_.FindSignal(path);
    if (!sid.has_value()) {
      continue;
    }
    const ir::SimSignal& s = design_.signals[sid->Index()];
    const bool is_real = s.is_real || wavedb_.Signals()[sid->Index()].is_real;
    const auto& tx = wavedb_.Signals()[sid->Index()].transitions;
    const auto tv1 = wavedb_.ValueAt(*sid, c1);
    const Logic4 lv1 = tv1.has_value() ? tv1->value : Logic4::AllX(s.width, s.is_signed);
    const auto format_real_str = [](const Logic4& lv) -> std::string {
      const double rv = std::bit_cast<double>(lv.Resize(64, false).ToU64().value_or(0));
      return fmt::format("{:.6g}", rv);
    };
    const std::string v1 = is_real ? format_real_str(lv1) : lv1.FormatCompactSv();
    const std::string b1 = lv1.ToVcdBits();

    yyjson_mut_val* row = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, row, "path", s.full_path.data(), s.full_path.size());
    const std::string& sc_path = design_.scopes[s.scope.Index()].full_path;
    yyjson_mut_obj_add_strncpy(doc, row, "scope", sc_path.data(), sc_path.size());
    yyjson_mut_obj_add_strncpy(doc, row, "name", s.name.data(), s.name.size());
    yyjson_mut_obj_add_uint(doc, row, "width", s.width);
    yyjson_mut_obj_add_bool(doc, row, "signed", s.is_signed);
    yyjson_mut_obj_add_bool(doc, row, "is_real", is_real);
    yyjson_mut_obj_add_bool(
        doc, row, "in_cone",
        std::ranges::find(st.highlighted_cone, s.full_path) != st.highlighted_cone.end());
    yyjson_mut_obj_add_strncpy(doc, row, "value_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "hex_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "bin_at_c1", b1.data(), b1.size());
    if (is_real) {
      yyjson_mut_obj_add_strncpy(doc, row, "dec_at_c1", v1.data(), v1.size());
      yyjson_mut_obj_add_strncpy(doc, row, "signed_dec_at_c1", v1.data(), v1.size());
    } else {
      yyjson_mut_obj_add_null(doc, row, "dec_at_c1");
      yyjson_mut_obj_add_null(doc, row, "signed_dec_at_c1");
    }
    yyjson_mut_obj_add_bool(doc, row, "has_x_at_c1", !is_real && lv1.HasX());
    yyjson_mut_obj_add_bool(doc, row, "has_z_at_c1", !is_real && lv1.HasZ());
    yyjson_mut_obj_add_uint(doc, row, "transitions", tx.size());

    yyjson_mut_val* segs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < tx.size(); ++i) {
      const uint64_t seg_start = tx[i].time;
      const uint64_t seg_end = (i + 1u < tx.size())
                                   ? tx[i + 1u].time
                                   : std::max<uint64_t>({te, last_run_.end_time, seg_start + 1u});
      const std::string sv = is_real ? format_real_str(tx[i].value) : tx[i].value.FormatCompactSv();
      const std::string sb = tx[i].value.ToVcdBits();
      yyjson_mut_val* seg = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, seg, "t_start", seg_start);
      yyjson_mut_obj_add_uint(doc, seg, "t_end", seg_end);
      yyjson_mut_obj_add_strncpy(doc, seg, "value", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "hex", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "bin", sb.data(), sb.size());
      if (is_real) {
        yyjson_mut_obj_add_strncpy(doc, seg, "dec", sv.data(), sv.size());
        yyjson_mut_obj_add_strncpy(doc, seg, "signed_dec", sv.data(), sv.size());
      } else {
        yyjson_mut_obj_add_null(doc, seg, "dec");
        yyjson_mut_obj_add_null(doc, seg, "signed_dec");
      }
      if (!is_real && s.width == 1u) {
        const char ch = Bit4ToChar(tx[i].value.Bit(0));
        const char upper = (ch == 'x') ? 'X' : ((ch == 'z') ? 'Z' : ch);
        const std::string one(1, upper);
        yyjson_mut_obj_add_strncpy(doc, seg, "bit4", one.data(), one.size());
      } else {
        yyjson_mut_obj_add_null(doc, seg, "bit4");
      }
      yyjson_mut_obj_add_bool(doc, seg, "has_x", !is_real && tx[i].value.HasX());
      yyjson_mut_obj_add_bool(doc, seg, "has_z", !is_real && tx[i].value.HasZ());
      yyjson_mut_obj_add_bool(doc, seg, "forced", tx[i].forced);
      yyjson_mut_arr_append(segs, seg);
    }
    yyjson_mut_obj_add_val(doc, row, "segments", segs);
    yyjson_mut_arr_append(rows, row);
  }
  yyjson_mut_obj_add_val(doc, root, "rows", rows);
  const auto deltas = wavedb_.TransitionsAtTime(c1, target_list, 128u);
  yyjson_mut_obj_add_val(doc, root, "delta_cycles", detail::BuildDeltaTransitionsArr(doc, deltas));
  return detail::WriteMut(doc);
}

std::string StudioController::BuildDeltaCyclesJsonUnlocked(
    uint64_t query_time, const std::vector<std::string>& filter_sigs) const {
  const auto deltas = wavedb_.TransitionsAtTime(query_time, filter_sigs, 256u);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_uint(doc, root, "time", query_time);
  detail::AddTimescaleFields(doc, root, design_.timescale.unit_exp,
                             design_.timescale.precision_exp);
  yyjson_mut_obj_add_uint(doc, root, "total", deltas.size());
  yyjson_mut_obj_add_val(doc, root, "transitions", detail::BuildDeltaTransitionsArr(doc, deltas));
  return detail::WriteMut(doc);
}

}  // namespace svpp::studio
