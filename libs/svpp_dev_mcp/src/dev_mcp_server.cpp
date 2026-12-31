/// @file dev_mcp_server.cpp
/// @brief JSON-RPC 2.0 transport, progressive disclosure catalog, bounded JSON engine,
///        stale-file session management, and diagnostic clustering (`libs/svpp_dev_mcp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unordered_map>

#include "dev_mcp_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::dev_mcp {

namespace {

constexpr std::array<ToolDescriptor, 16> kToolCatalog = {{
    {
        "svdev_open",
        "0",
        "Load inline SV source or files with includes/defines/top into a session with stale-file "
        "reload tracking.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"source":{"type":"string"},"files":{"type":"array","items":{"type":"string"}},"includes":{"type":"array","items":{"type":"string"}},"defines":{"type":"object"},"top":{"type":"string"},"virtual_path":{"type":"string"},"budget_bytes":{"type":"integer"}}})",
        R"({"source":"module top; initial $display(\"hi\"); endmodule"})",
    },
    {
        "svdev_discover_tools",
        "0",
        "Progressive disclosure catalog returning detailed schemas and example calls for a rung.",
        R"({"type":"object","properties":{"rung":{"type":"string","enum":["0","1","2","3","5","6","all"]},"budget_bytes":{"type":"integer"}}})",
        R"({"rung":"0"})",
    },
    {
        "svdev_compile_check",
        "0",
        "Run staged preprocess->parse->elaborate->lower check with top-K diagnostic clustering.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"top_k":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"top_k":10})",
    },
    {
        "svdev_run_triage",
        "0",
        "Compile and run bounded simulation returning verdicts, stdout excerpt, SV stacktrace, "
        "and top phase timings.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"max_time":{"type":"integer"},"threads":{"type":"integer"},"backend":{"type":"string"},"initreg":{"type":"string"},"initreg_seed":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"max_time":1000})",
    },
    {
        "svdev_pp_expand",
        "1",
        "Run preprocessor returning bounded expanded tokens/text, macro counts, and directives.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"cursor":{"type":"integer"},"limit":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"cursor":0,"limit":200})",
    },
    {
        "svdev_ast_query",
        "1",
        "Query parsed AST modules, packages, classes, functions/tasks, assertions, and binds.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"kind":{"type":"string"},"name_glob":{"type":"string"},"cursor":{"type":"integer"},"limit":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"kind":"all","name_glob":"*"})",
    },
    {
        "svdev_elab_inspect",
        "1",
        "Inspect elaborated hierarchy instances, params, ports, signals, typedefs, class "
        "specializations, and active binds.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"scope_glob":{"type":"string"},"cursor":{"type":"integer"},"limit":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"scope_glob":"*"})",
    },
    {
        "svdev_ir_inspect",
        "2",
        "Inspect lowered SimDesign scopes, signals, arrays, processes, classes, or assertions.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"section":{"type":"string","enum":["scopes","signals","arrays","processes","classes","assertions"]},"name_glob":{"type":"string"},"cursor":{"type":"integer"},"limit":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"section":"signals","name_glob":"*"})",
    },
    {
        "svdev_ir_memory",
        "2",
        "Return itemized SimDesign IR memory bucket breakdown in bytes.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"budget_bytes":{"type":"integer"}}})",
        R"({})",
    },
    {
        "svdev_ircache_inspect",
        "2",
        "Inspect an .ircache file on disk or round-trip validate the active session IR cache.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"path":{"type":"string"},"budget_bytes":{"type":"integer"}}})",
        R"({})",
    },
    {
        "svdev_sim_control",
        "3",
        "Interactive simulation control: reset, run, run_until, snapshot, restore, read_signal, "
        "and status.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"action":{"type":"string","enum":["reset","run","run_until","snapshot","restore","read_signal","status"]},"time":{"type":"integer"},"duration":{"type":"integer"},"name":{"type":"string"},"signal_path":{"type":"string"},"index":{"type":"integer"},"budget_bytes":{"type":"integer"}},"required":["action"]})",
        R"({"action":"status"})",
    },
    {
        "svdev_signal_connectivity",
        "3",
        "Inspect signal metadata, current value, force status, fanout processes, continuous "
        "assigns, and assertions.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"signal_path":{"type":"string"},"budget_bytes":{"type":"integer"}},"required":["signal_path"]})",
        R"({"signal_path":"top.clk"})",
    },
    {
        "svdev_profile_report",
        "3",
        "Run phase-profiled simulation returning phase timings, preponed dirty-sync metrics, and "
        "HVL heap/GC stats.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"max_time":{"type":"integer"},"threads":{"type":"integer"},"backend":{"type":"string"},"budget_bytes":{"type":"integer"}}})",
        R"({"max_time":1000})",
    },
    {
        "svdev_diff_backends",
        "5",
        "Differentially compare scalar vs parallel execution or source compile vs .ircache "
        "round-trip.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"mode":{"type":"string","enum":["scalar_vs_parallel","source_vs_ircache"]},"threads":{"type":"integer"},"max_time":{"type":"integer"},"budget_bytes":{"type":"integer"}}})",
        R"({"mode":"scalar_vs_parallel","threads":4})",
    },
    {
        "svdev_reduce_repro",
        "6",
        "Syntax-guided hierarchical SystemVerilog reproducer reducer driven by an AST and failure "
        "predicate.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"source":{"type":"string"},"predicate":{"type":"object","properties":{"kind":{"type":"string"},"match":{"type":"string"},"max_time":{"type":"integer"}},"required":["kind"]},"max_iterations":{"type":"integer"},"budget_bytes":{"type":"integer"}},"required":["predicate"]})",
        R"({"predicate":{"kind":"assert_fail"}})",
    },
    {
        "svdev_anonymize_sv",
        "6",
        "Deterministic lexer-guided SystemVerilog anonymizer with leak gate and optional GTest "
        "emission.",
        R"({"type":"object","properties":{"session_id":{"type":"string"},"source":{"type":"string"},"denylist":{"type":"array","items":{"type":"string"}},"emit_gtest":{"type":"boolean"},"test_name":{"type":"string"},"budget_bytes":{"type":"integer"}}})",
        R"({"emit_gtest":true,"test_name":"ReducedCase"})",
    },
}};

void CopyRpcId(yyjson_mut_doc* doc, yyjson_mut_val* root, yyjson_val* id_val) {
  if (id_val == nullptr || yyjson_is_null(id_val)) {
    yyjson_mut_obj_add_null(doc, root, "id");
  } else if (yyjson_is_sint(id_val)) {
    yyjson_mut_obj_add_sint(doc, root, "id", yyjson_get_sint(id_val));
  } else if (yyjson_is_uint(id_val)) {
    yyjson_mut_obj_add_uint(doc, root, "id", yyjson_get_uint(id_val));
  } else if (yyjson_is_str(id_val)) {
    yyjson_mut_obj_add_strncpy(doc, root, "id", yyjson_get_str(id_val), yyjson_get_len(id_val));
  } else {
    yyjson_mut_obj_add_null(doc, root, "id");
  }
}

std::string MakeRpcError(yyjson_val* id_val, int code, std::string_view message) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
  CopyRpcId(doc, root, id_val);
  yyjson_mut_val* err = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_sint(doc, err, "code", code);
  yyjson_mut_obj_add_strncpy(doc, err, "message", message.data(), message.size());
  yyjson_mut_obj_add_val(doc, root, "error", err);
  return WriteMutDoc(doc);
}

std::string MakeToolCallResult(yyjson_val* id_val, std::string_view payload, bool is_error) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "jsonrpc", "2.0");
  CopyRpcId(doc, root, id_val);

  yyjson_mut_val* res = yyjson_mut_obj(doc);
  yyjson_mut_val* content = yyjson_mut_arr(doc);
  yyjson_mut_val* item = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_str(doc, item, "type", "text");
  yyjson_mut_obj_add_strncpy(doc, item, "text", payload.data(), payload.size());
  yyjson_mut_arr_append(content, item);
  yyjson_mut_obj_add_val(doc, res, "content", content);
  if (is_error) {
    yyjson_mut_obj_add_bool(doc, res, "isError", true);
  }
  yyjson_mut_obj_add_val(doc, root, "result", res);
  return WriteMutDoc(doc);
}

std::string MakeStructuredErrorJson(const Error& err) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_bool(doc, root, "ok", false);
  const std::string_view code_name = ErrorCodeName(err.code);
  yyjson_mut_obj_add_strncpy(doc, root, "error_code", code_name.data(), code_name.size());
  yyjson_mut_obj_add_strncpy(doc, root, "error", err.message.data(), err.message.size());
  return WriteMutDoc(doc);
}

}  // namespace

std::string WriteMutDoc(yyjson_mut_doc* doc) {
  size_t len = 0;
  yyjson_write_err err{};
  char* raw = yyjson_mut_write_opts(doc, YYJSON_WRITE_NOFLAG, nullptr, &len, &err);
  if (raw == nullptr && err.code == YYJSON_WRITE_ERROR_INVALID_STRING) {
    raw = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE | YYJSON_WRITE_ESCAPE_UNICODE,
                           &len);
  }
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2u);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::optional<std::string> GetOptStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_str(v)) {
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
  }
  return std::nullopt;
}

std::optional<bool> GetOptBool(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_bool(v)) {
    return yyjson_get_bool(v);
  }
  return std::nullopt;
}

std::optional<uint64_t> GetOptU64(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (v != nullptr && yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return std::nullopt;
}

std::vector<std::string> GetStrArray(yyjson_val* obj, const char* key) {
  std::vector<std::string> out;
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return out;
  }
  yyjson_val* arr = yyjson_obj_get(obj, key);
  if (arr == nullptr || !yyjson_is_arr(arr)) {
    return out;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* val = nullptr;
  yyjson_arr_foreach(arr, idx, max, val) {
    if (yyjson_is_str(val)) {
      out.emplace_back(yyjson_get_str(val), yyjson_get_len(val));
    }
  }
  return out;
}

std::unordered_map<std::string, std::string> GetStrMap(yyjson_val* obj, const char* key) {
  std::unordered_map<std::string, std::string> out;
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return out;
  }
  yyjson_val* map_obj = yyjson_obj_get(obj, key);
  if (map_obj == nullptr || !yyjson_is_obj(map_obj)) {
    return out;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* k = nullptr;
  yyjson_val* v = nullptr;
  yyjson_obj_foreach(map_obj, idx, max, k, v) {
    if (!yyjson_is_str(k)) {
      continue;
    }
    std::string key_s(yyjson_get_str(k), yyjson_get_len(k));
    if (yyjson_is_str(v)) {
      out.emplace(std::move(key_s), std::string(yyjson_get_str(v), yyjson_get_len(v)));
    } else if (yyjson_is_uint(v)) {
      out.emplace(std::move(key_s), fmt::format("{}", yyjson_get_uint(v)));
    } else if (yyjson_is_sint(v)) {
      out.emplace(std::move(key_s), fmt::format("{}", yyjson_get_sint(v)));
    } else if (yyjson_is_bool(v)) {
      out.emplace(std::move(key_s), yyjson_get_bool(v) ? "1" : "0");
    } else {
      out.emplace(std::move(key_s), std::string{});
    }
  }
  return out;
}

size_t ResolveBudgetBytes(yyjson_val* args, const DevMcpOptions& opts) noexcept {
  const uint64_t raw = GetOptU64(args, "budget_bytes").value_or(opts.default_budget_bytes);
  const size_t clamped_lo = std::max<size_t>(opts.min_budget_bytes, 512u);
  const size_t clamped_hi = std::max<size_t>(opts.max_budget_bytes, clamped_lo);
  if (raw < clamped_lo) {
    return clamped_lo;
  }
  if (raw > clamped_hi) {
    return clamped_hi;
  }
  return static_cast<size_t>(raw);
}

bool MatchGlob(std::string_view pattern, std::string_view text) noexcept {
  if (pattern.empty() || pattern == "*") {
    return true;
  }
  size_t p = 0;
  size_t t = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;
  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_t = t;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1u;
      t = ++star_t;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

std::vector<DiagCluster> ClusterDiagnostics(const DiagnosticBag& bag,
                                            const sv::syntax::SourceManager* sources,
                                            size_t top_k) {
  std::unordered_map<std::string, size_t> index_by_key;
  std::vector<DiagCluster> clusters;
  for (const Diagnostic& d : bag.Diagnostics()) {
    const std::string code_id(DiagnosticCodeId(d.code));
    const std::string sev(DiagnosticSeverityName(d.severity));
    const std::string key = code_id + "|" + sev + "|" + d.message;
    std::string sample_loc;
    if (d.span.IsKnown()) {
      std::string fname = d.span.file_path;
      if (fname.empty() && sources != nullptr && d.span.file_id != 0u) {
        if (const auto* sf = sources->GetFile(d.span.file_id); sf != nullptr) {
          fname = sf->path;
        }
      }
      sample_loc = fmt::format("{}:{}:{}", fname.empty() ? "<unknown>" : fname, d.span.line,
                               d.span.column);
    }
    const auto it = index_by_key.find(key);
    if (it == index_by_key.end()) {
      index_by_key.emplace(key, clusters.size());
      DiagCluster c;
      c.code = code_id;
      c.severity = sev;
      c.message = d.message;
      c.count = 1u;
      if (!sample_loc.empty()) {
        c.samples.push_back(std::move(sample_loc));
      }
      clusters.push_back(std::move(c));
    } else {
      DiagCluster& c = clusters[it->second];
      ++c.count;
      if (!sample_loc.empty() && c.samples.size() < 3u) {
        c.samples.push_back(std::move(sample_loc));
      }
    }
  }
  std::stable_sort(clusters.begin(), clusters.end(),
                   [](const DiagCluster& a, const DiagCluster& b) {
                     if (a.severity != b.severity) {
                       return a.severity == "error";
                     }
                     return a.count > b.count;
                   });
  if (top_k > 0u && clusters.size() > top_k) {
    clusters.resize(top_k);
  }
  return clusters;
}

void AppendDiagClusters(yyjson_mut_doc* doc, yyjson_mut_val* parent, const char* key,
                        const std::vector<DiagCluster>& clusters) {
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const DiagCluster& c : clusters) {
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, obj, "code", c.code.data(), c.code.size());
    yyjson_mut_obj_add_strncpy(doc, obj, "severity", c.severity.data(), c.severity.size());
    yyjson_mut_obj_add_strncpy(doc, obj, "message", c.message.data(), c.message.size());
    yyjson_mut_obj_add_uint(doc, obj, "count", c.count);
    yyjson_mut_val* samples = yyjson_mut_arr(doc);
    for (const std::string& s : c.samples) {
      yyjson_mut_arr_add_strncpy(doc, samples, s.data(), s.size());
    }
    yyjson_mut_obj_add_val(doc, obj, "samples", samples);
    yyjson_mut_arr_append(arr, obj);
  }
  yyjson_mut_obj_add_val(doc, parent, key, arr);
}

std::string EnforceBudgetJson(std::string payload, size_t budget_bytes) {
  if (payload.size() <= budget_bytes) {
    return payload;
  }
  const size_t safe_budget = std::max<size_t>(budget_bytes, 128u);
  size_t excerpt_cap = (safe_budget > 192u) ? (safe_budget - 192u) : 0u;
  // Shrink excerpt until serialized envelope strictly satisfies `<= budget_bytes`.
  while (true) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_bool(doc, root, "truncated", true);
    yyjson_mut_obj_add_uint(doc, root, "original_bytes", payload.size());
    yyjson_mut_obj_add_uint(doc, root, "budget_bytes", budget_bytes);
    const std::string_view slice =
        Utf8SafePrefix(payload, std::min(excerpt_cap, payload.size()));
    yyjson_mut_obj_add_strncpy(doc, root, "preview", slice.data(), slice.size());
    std::string out = WriteMutDoc(doc);
    if (out.size() <= budget_bytes || excerpt_cap == 0u) {
      return out;
    }
    excerpt_cap = (excerpt_cap > 32u) ? (excerpt_cap / 2u) : 0u;
  }
}

std::string BuildBoundedListJson(
    std::string_view array_key, const std::vector<std::string>& items, size_t cursor, size_t limit,
    size_t budget_bytes,
    const std::function<void(yyjson_mut_doc*, yyjson_mut_val*)>& add_extra_fields) {
  const size_t total = items.size();
  const size_t start = std::min(cursor, total);
  const size_t max_take = (limit == 0u) ? (total - start) : std::min(limit, total - start);

  auto render_with_count = [&](size_t take_count) -> std::string {
    const size_t next_idx = start + take_count;
    const bool truncated = (next_idx < total);
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (add_extra_fields) {
      add_extra_fields(doc, root);
    }
    yyjson_mut_obj_add_uint(doc, root, "total_count", total);
    yyjson_mut_obj_add_uint(doc, root, "cursor", start);
    yyjson_mut_obj_add_uint(doc, root, "returned_count", take_count);
    yyjson_mut_obj_add_bool(doc, root, "truncated", truncated);
    if (truncated) {
      yyjson_mut_obj_add_uint(doc, root, "next_cursor", next_idx);
    } else {
      yyjson_mut_obj_add_null(doc, root, "next_cursor");
    }
    yyjson_mut_obj_add_uint(doc, root, "budget_bytes", budget_bytes);
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (size_t i = 0; i < take_count; ++i) {
      const std::string& elem = items[start + i];
      yyjson_mut_arr_append(arr, yyjson_mut_rawncpy(doc, elem.data(), elem.size()));
    }
    yyjson_mut_obj_add(root, yyjson_mut_strncpy(doc, array_key.data(), array_key.size()), arr);
    return WriteMutDoc(doc);
  };

  // Binary search the largest count of items that fits strictly within `budget_bytes`.
  size_t lo = 0;
  size_t hi = max_take;
  std::string best = render_with_count(0u);
  if (hi > 0u) {
    std::string full = render_with_count(hi);
    if (full.size() <= budget_bytes) {
      return full;
    }
    while (lo < hi) {
      const size_t mid = lo + (hi - lo + 1u) / 2u;
      std::string cand = render_with_count(mid);
      if (cand.size() <= budget_bytes) {
        lo = mid;
        best = std::move(cand);
      } else {
        hi = mid - 1u;
      }
    }
  }
  return EnforceBudgetJson(std::move(best), budget_bytes);
}

std::string BuildCompactToolsListJson() {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const ToolDescriptor& td : kToolCatalog) {
    yyjson_mut_val* item = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, item, "name", td.name);
    const std::string desc = fmt::format("[Rung {}] {}", td.rung, td.summary);
    yyjson_mut_obj_add_strncpy(doc, item, "description", desc.data(), desc.size());
    yyjson_mut_val* schema = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_str(doc, schema, "type", "object");
    yyjson_mut_obj_add_val(doc, item, "inputSchema", schema);
    yyjson_mut_arr_append(arr, item);
  }
  yyjson_mut_obj_add_val(doc, root, "tools", arr);
  return WriteMutDoc(doc);
}

std::string BuildToolCatalogJson(std::string_view rung_filter, size_t budget_bytes) {
  const std::string filter = rung_filter.empty() ? "all" : std::string(rung_filter);
  std::vector<std::string> entries;
  for (const ToolDescriptor& td : kToolCatalog) {
    if (filter != "all" && filter != td.rung) {
      continue;
    }
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* o = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, o);
    yyjson_mut_obj_add_str(d, o, "name", td.name);
    yyjson_mut_obj_add_str(d, o, "rung", td.rung);
    yyjson_mut_obj_add_str(d, o, "summary", td.summary);
    yyjson_mut_obj_add_val(d, o, "inputSchema", yyjson_mut_raw(d, td.params_schema_json));
    yyjson_mut_obj_add_val(d, o, "example_args", yyjson_mut_raw(d, td.example_args_json));
    entries.push_back(WriteMutDoc(d));
  }
  return BuildBoundedListJson("tools", entries, 0u, entries.size(), budget_bytes,
                              [&](yyjson_mut_doc* doc, yyjson_mut_val* root) {
                                yyjson_mut_obj_add_strncpy(doc, root, "rung", filter.data(),
                                                           filter.size());
                              });
}

DevMcpServer::DevMcpServer(DevMcpOptions options) : state_(std::make_unique<DevMcpState>()) {
  state_->options = options;
}

DevMcpServer::~DevMcpServer() = default;

std::string DevMcpServer::ListToolsJson() const {
  return BuildCompactToolsListJson();
}

std::string DevMcpServer::ListToolCatalogJson(std::string_view rung_filter) const {
  return BuildToolCatalogJson(rung_filter, state_->options.max_budget_bytes);
}

Result<std::string> DevMcpServer::CallTool(std::string_view name, std::string_view args_json) {
  std::string_view trimmed = base::TrimAscii(args_json);
  if (trimmed.empty()) {
    trimmed = "{}";
  }
  yyjson_doc* arg_doc = yyjson_read(trimmed.data(), trimmed.size(), 0);
  if (arg_doc == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "malformed JSON in tool arguments"));
  }
  yyjson_val* args = yyjson_doc_get_root(arg_doc);
  if (args == nullptr || !yyjson_is_obj(args)) {
    yyjson_doc_free(arg_doc);
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "tool arguments must be a JSON object"));
  }

  const size_t budget_bytes = ResolveBudgetBytes(args, state_->options);
  Result<std::string> result =
      std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                  fmt::format("unknown development-mcp tool '{}'", name)));

  if (name == "svdev_open" || name == "svdev_discover_tools" || name == "svdev_compile_check" ||
      name == "svdev_run_triage" || name == "svdev_pp_expand" || name == "svdev_ast_query" ||
      name == "svdev_elab_inspect" || name == "svdev_ir_inspect" || name == "svdev_ir_memory" ||
      name == "svdev_ircache_inspect") {
    result = DispatchRung012(*state_, name, args, budget_bytes);
  } else if (name == "svdev_sim_control" || name == "svdev_signal_connectivity" ||
             name == "svdev_profile_report" || name == "svdev_diff_backends") {
    result = DispatchRung35(*state_, name, args, budget_bytes);
  } else if (name == "svdev_reduce_repro" || name == "svdev_anonymize_sv") {
    result = DispatchRung6(*state_, name, args, budget_bytes);
  }

  yyjson_doc_free(arg_doc);
  if (!result.has_value()) {
    return std::unexpected(result.error());
  }
  return EnforceBudgetJson(std::move(*result), budget_bytes);
}

std::optional<std::string> DevMcpServer::HandleRequestJson(std::string_view request_json) {
  yyjson_doc* doc = yyjson_read(request_json.data(), request_json.size(), 0);
  if (doc == nullptr) {
    return MakeRpcError(nullptr, -32700, "invalid JSON");
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return MakeRpcError(nullptr, -32600, "expected JSON-RPC object");
  }

  yyjson_val* id_val = yyjson_obj_get(root, "id");
  const auto method = GetOptStr(root, "method");
  if (!method.has_value()) {
    std::string resp = MakeRpcError(id_val, -32600, "missing method");
    yyjson_doc_free(doc);
    return resp;
  }

  if (id_val == nullptr || method->starts_with("notifications/")) {
    yyjson_doc_free(doc);
    return std::nullopt;
  }

  if (*method == "initialize") {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyRpcId(rdoc, rroot, id_val);
    yyjson_mut_val* res = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_str(rdoc, res, "protocolVersion", "2024-11-05");
    yyjson_mut_val* caps = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_val(rdoc, caps, "tools", yyjson_mut_obj(rdoc));
    yyjson_mut_obj_add_val(rdoc, res, "capabilities", caps);
    yyjson_mut_val* info = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_str(rdoc, info, "name", "svpp-development-mcp");
    yyjson_mut_obj_add_str(rdoc, info, "version", "1.15.0");
    yyjson_mut_obj_add_val(rdoc, res, "serverInfo", info);
    yyjson_mut_obj_add_val(rdoc, rroot, "result", res);
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method == "ping") {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyRpcId(rdoc, rroot, id_val);
    yyjson_mut_obj_add_val(rdoc, rroot, "result", yyjson_mut_obj(rdoc));
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method == "tools/list") {
    const std::string compact = BuildCompactToolsListJson();
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_str(rdoc, rroot, "jsonrpc", "2.0");
    CopyRpcId(rdoc, rroot, id_val);
    yyjson_mut_obj_add_val(rdoc, rroot, "result",
                           yyjson_mut_rawncpy(rdoc, compact.data(), compact.size()));
    yyjson_doc_free(doc);
    return WriteMutDoc(rdoc);
  }

  if (*method != "tools/call") {
    std::string resp =
        MakeRpcError(id_val, -32601, fmt::format("unknown method '{}'", *method));
    yyjson_doc_free(doc);
    return resp;
  }

  yyjson_val* params = yyjson_obj_get(root, "params");
  const auto tool_name = GetOptStr(params, "name");
  if (!tool_name.has_value()) {
    std::string resp = MakeRpcError(id_val, -32602, "missing tool name");
    yyjson_doc_free(doc);
    return resp;
  }

  std::string args_str = "{}";
  yyjson_val* args_val =
      (params != nullptr && yyjson_is_obj(params)) ? yyjson_obj_get(params, "arguments") : nullptr;
  if (args_val != nullptr && !yyjson_is_null(args_val)) {
    size_t len = 0;
    char* raw = yyjson_val_write(args_val, YYJSON_WRITE_NOFLAG, &len);
    if (raw != nullptr) {
      args_str.assign(raw, len);
      std::free(raw);
    }
  }

  const size_t budget_bytes = ResolveBudgetBytes(
      (args_val != nullptr && yyjson_is_obj(args_val)) ? args_val : nullptr, state_->options);
  const Result<std::string> call_res = CallTool(*tool_name, args_str);
  std::string resp =
      call_res.has_value()
          ? MakeToolCallResult(id_val, *call_res, false)
          : MakeToolCallResult(
                id_val, EnforceBudgetJson(MakeStructuredErrorJson(call_res.error()), budget_bytes),
                true);
  yyjson_doc_free(doc);
  return resp;
}

int DevMcpServer::RunStdio(std::istream& in, std::ostream& out) {
  while (true) {
    const StdioFrame frame = ReadNextStdioFrame(in);
    if (frame.status == StdioReadStatus::kEof) {
      break;
    }
    if (frame.status == StdioReadStatus::kLineTooLong) {
      WriteStdioFrame(out, MakeRpcError(nullptr, -32600, frame.error_message), false);
      continue;
    }
    if (frame.status == StdioReadStatus::kInvalidFrame ||
        frame.status == StdioReadStatus::kOversizedFrame) {
      WriteStdioFrame(out, MakeRpcError(nullptr, -32600, frame.error_message),
                      frame.content_length_framed);
      break;
    }
    if (const auto resp = HandleRequestJson(frame.payload); resp.has_value()) {
      WriteStdioFrame(out, *resp, frame.content_length_framed);
    }
  }
  return 0;
}

}  // namespace svpp::dev_mcp
