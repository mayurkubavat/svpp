#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <string>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace detail {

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
  const std::optional<std::string>& active =
      status.coder_model.has_value() ? status.coder_model : status.fast_model;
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

yyjson_mut_val* BuildOllamaJobObj(yyjson_mut_doc* doc, const OllamaJobSnapshot& job) {
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_strncpy(doc, obj, "job_id", job.job_id.data(), job.job_id.size());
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
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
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
  yyjson_mut_obj_add_str(doc, sc, "stop_reason",
                         last_run_.finished_by_system_task ? "finished" : "time_limit");
  yyjson_mut_obj_add_bool(doc, sc, "finished", last_run_.finished_by_system_task);
  yyjson_mut_obj_add_uint(doc, sc, "max_time", max_time_);
  yyjson_mut_obj_add_str(doc, sc, "backend", "cpp23-scalar");
  yyjson_mut_obj_add_bool(doc, sc, "under_ai", false);
  yyjson_mut_obj_add_uint(doc, sc, "forced_count", 0u);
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
  for (const auto& [fp, _] : source_texts_) {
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
  const uint64_t te = t_end.value_or(std::max<uint64_t>(st.viewport.t_end, last_run_.end_time));
  const uint64_t c1 = st.viewport.cursor_primary.value_or(last_run_.end_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_uint(doc, root, "t_start", ts);
  yyjson_mut_obj_add_uint(doc, root, "t_end", te);
  yyjson_mut_obj_add_uint(doc, root, "end_time", last_run_.end_time);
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
    const auto& tx = wavedb_.Signals()[sid->Index()].transitions;
    const auto tv1 = wavedb_.ValueAt(*sid, c1);
    const Logic4 lv1 = tv1.has_value() ? tv1->value : Logic4::AllX(s.width, s.is_signed);
    const std::string v1 = lv1.FormatCompactSv();
    const std::string b1 = lv1.ToVcdBits();

    yyjson_mut_val* row = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, row, "path", s.full_path.data(), s.full_path.size());
    const std::string& sc_path = design_.scopes[s.scope.Index()].full_path;
    yyjson_mut_obj_add_strncpy(doc, row, "scope", sc_path.data(), sc_path.size());
    yyjson_mut_obj_add_strncpy(doc, row, "name", s.name.data(), s.name.size());
    yyjson_mut_obj_add_uint(doc, row, "width", s.width);
    yyjson_mut_obj_add_bool(doc, row, "signed", s.is_signed);
    yyjson_mut_obj_add_bool(
        doc, row, "in_cone",
        std::ranges::find(st.highlighted_cone, s.full_path) != st.highlighted_cone.end());
    yyjson_mut_obj_add_strncpy(doc, row, "value_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "hex_at_c1", v1.data(), v1.size());
    yyjson_mut_obj_add_strncpy(doc, row, "bin_at_c1", b1.data(), b1.size());
    yyjson_mut_obj_add_null(doc, row, "dec_at_c1");
    yyjson_mut_obj_add_null(doc, row, "signed_dec_at_c1");
    yyjson_mut_obj_add_bool(doc, row, "has_x_at_c1", lv1.HasX());
    yyjson_mut_obj_add_bool(doc, row, "has_z_at_c1", lv1.HasZ());
    yyjson_mut_obj_add_uint(doc, row, "transitions", tx.size());

    yyjson_mut_val* segs = yyjson_mut_arr(doc);
    for (size_t i = 0; i < tx.size(); ++i) {
      const uint64_t seg_start = tx[i].time;
      const uint64_t seg_end = (i + 1u < tx.size()) ? tx[i + 1u].time : std::max(te, seg_start + 1);
      const std::string sv = tx[i].value.FormatCompactSv();
      const std::string sb = tx[i].value.ToVcdBits();
      yyjson_mut_val* seg = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_uint(doc, seg, "t_start", seg_start);
      yyjson_mut_obj_add_uint(doc, seg, "t_end", seg_end);
      yyjson_mut_obj_add_strncpy(doc, seg, "value", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "hex", sv.data(), sv.size());
      yyjson_mut_obj_add_strncpy(doc, seg, "bin", sb.data(), sb.size());
      yyjson_mut_obj_add_null(doc, seg, "dec");
      yyjson_mut_obj_add_null(doc, seg, "signed_dec");
      if (s.width == 1u) {
        const char ch = Bit4ToChar(tx[i].value.Bit(0));
        const char upper = (ch == 'x') ? 'X' : ((ch == 'z') ? 'Z' : ch);
        const std::string one(1, upper);
        yyjson_mut_obj_add_strncpy(doc, seg, "bit4", one.data(), one.size());
      } else {
        yyjson_mut_obj_add_null(doc, seg, "bit4");
      }
      yyjson_mut_obj_add_bool(doc, seg, "has_x", tx[i].value.HasX());
      yyjson_mut_obj_add_bool(doc, seg, "has_z", tx[i].value.HasZ());
      yyjson_mut_obj_add_bool(doc, seg, "forced", tx[i].forced);
      yyjson_mut_arr_append(segs, seg);
    }
    yyjson_mut_obj_add_val(doc, row, "segments", segs);
    yyjson_mut_arr_append(rows, row);
  }
  yyjson_mut_obj_add_val(doc, root, "rows", rows);
  return detail::WriteMut(doc);
}

}  // namespace svpp::studio
