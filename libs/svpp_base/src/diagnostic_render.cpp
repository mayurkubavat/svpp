#include <yyjson.h>

#include <cstdlib>
#include <string>
#include <string_view>
#include <unordered_set>

#include "svpp/base/diagnostic.hpp"

namespace svpp {

namespace {

std::string WriteJsonDoc(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string_view ResolvePath(const DiagnosticSpan& span, const SourceLookup& src) {
  if (!span.file_path.empty()) {
    return span.file_path;
  }
  if (span.file_id != 0 && src.file_path) {
    const std::string_view p = src.file_path(span.file_id);
    if (!p.empty()) {
      return p;
    }
  }
  return "";
}

std::string_view ResolveLine(const DiagnosticSpan& span, const SourceLookup& src) {
  if (span.file_id != 0 && span.line != 0 && src.line_text) {
    return src.line_text(span.file_id, span.line);
  }
  return "";
}

void AddSpanJson(yyjson_mut_doc* doc, yyjson_mut_val* parent, const char* key,
                 const DiagnosticSpan& span, const SourceLookup& src) {
  if (!span.IsKnown()) {
    return;
  }
  yyjson_mut_val* loc = yyjson_mut_obj(doc);
  const std::string_view path = ResolvePath(span, src);
  yyjson_mut_obj_add_strncpy(doc, loc, "file", path.data(), path.size());
  yyjson_mut_obj_add_uint(doc, loc, "line", span.line);
  yyjson_mut_obj_add_uint(doc, loc, "column", span.column > 0 ? span.column : 1u);
  yyjson_mut_obj_add_uint(doc, loc, "length", span.length > 0 ? span.length : 1u);
  if (!span.label.empty()) {
    yyjson_mut_obj_add_strncpy(doc, loc, "label", span.label.data(), span.label.size());
  }
  yyjson_mut_obj_add_val(doc, parent, key, loc);
}

yyjson_mut_val* MakeSarifPhysicalLocation(yyjson_mut_doc* doc, const DiagnosticSpan& span,
                                          const SourceLookup& src) {
  yyjson_mut_val* phys = yyjson_mut_obj(doc);
  yyjson_mut_val* art = yyjson_mut_obj(doc);
  const std::string_view path = ResolvePath(span, src);
  const std::string_view uri = path.empty() ? std::string_view("<unknown>") : path;
  yyjson_mut_obj_add_strncpy(doc, art, "uri", uri.data(), uri.size());
  yyjson_mut_obj_add_val(doc, phys, "artifactLocation", art);

  yyjson_mut_val* reg = yyjson_mut_obj(doc);
  const uint32_t start_line = span.line > 0 ? span.line : 1u;
  const uint32_t start_col = span.column > 0 ? span.column : 1u;
  const uint32_t span_len = span.length > 0 ? span.length : 1u;
  yyjson_mut_obj_add_uint(doc, reg, "startLine", start_line);
  yyjson_mut_obj_add_uint(doc, reg, "startColumn", start_col);
  yyjson_mut_obj_add_uint(doc, reg, "endLine", span.end_line > 0 ? span.end_line : start_line);
  yyjson_mut_obj_add_uint(doc, reg, "endColumn",
                          span.end_column > 0 ? span.end_column : (start_col + span_len));

  const std::string_view snippet_text = ResolveLine(span, src);
  if (!snippet_text.empty()) {
    yyjson_mut_val* snip = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, snip, "text", snippet_text.data(), snippet_text.size());
    yyjson_mut_obj_add_val(doc, reg, "snippet", snip);
  }
  yyjson_mut_obj_add_val(doc, phys, "region", reg);
  return phys;
}

}  // namespace

std::string RenderJson(const DiagnosticBag& bag, const SourceLookup& src) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.diagnostics/1");
  yyjson_mut_obj_add_uint(doc, root, "error_count", bag.ErrorCount());
  yyjson_mut_obj_add_uint(doc, root, "warning_count", bag.WarningCount());
  yyjson_mut_obj_add_uint(doc, root, "suppressed_count", bag.SuppressedCount());
  yyjson_mut_obj_add_bool(doc, root, "truncated", bag.Truncated());

  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  for (const Diagnostic& d : bag.Diagnostics()) {
    yyjson_mut_val* item = yyjson_mut_obj(doc);
    const std::string_view sev = DiagnosticSeverityName(d.severity);
    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view slug = DiagnosticCodeSlug(d.code);
    yyjson_mut_obj_add_strncpy(doc, item, "severity", sev.data(), sev.size());
    yyjson_mut_obj_add_strncpy(doc, item, "code", cid.data(), cid.size());
    yyjson_mut_obj_add_strncpy(doc, item, "slug", slug.data(), slug.size());
    yyjson_mut_obj_add_strncpy(doc, item, "message", d.message.data(), d.message.size());
    if (d.promoted_from_warning) {
      yyjson_mut_obj_add_bool(doc, item, "promoted_from_warning", true);
    }

    AddSpanJson(doc, item, "location", d.span, src);

    const std::string_view snippet = ResolveLine(d.span, src);
    if (!snippet.empty()) {
      yyjson_mut_obj_add_strncpy(doc, item, "snippet", snippet.data(), snippet.size());
    }

    if (!d.suggestions.empty()) {
      yyjson_mut_val* suggs = yyjson_mut_arr(doc);
      for (const std::string& s : d.suggestions) {
        yyjson_mut_arr_add_strncpy(doc, suggs, s.data(), s.size());
      }
      yyjson_mut_obj_add_val(doc, item, "suggestions", suggs);
    }

    if (!d.notes.empty()) {
      yyjson_mut_val* notes = yyjson_mut_arr(doc);
      for (const DiagnosticNote& n : d.notes) {
        yyjson_mut_val* nobj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, nobj, "message", n.message.data(), n.message.size());
        AddSpanJson(doc, nobj, "location", n.span, src);
        yyjson_mut_arr_append(notes, nobj);
      }
      yyjson_mut_obj_add_val(doc, item, "notes", notes);
    }

    yyjson_mut_arr_append(arr, item);
  }
  yyjson_mut_obj_add_val(doc, root, "diagnostics", arr);
  return WriteJsonDoc(doc);
}

std::string RenderSarif(const DiagnosticBag& bag, const SourceLookup& src,
                        std::string_view tool_version) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "$schema", "https://json.schemastore.org/sarif-2.1.0.json");
  yyjson_mut_obj_add_str(doc, root, "version", "2.1.0");

  yyjson_mut_val* runs = yyjson_mut_arr(doc);
  yyjson_mut_val* run = yyjson_mut_obj(doc);

  // tool.driver
  yyjson_mut_val* tool = yyjson_mut_obj(doc);
  yyjson_mut_val* driver = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_str(doc, driver, "name", "sv++");
  yyjson_mut_obj_add_strncpy(doc, driver, "version", tool_version.data(), tool_version.size());
  yyjson_mut_obj_add_str(doc, driver, "informationUri", "https://github.com/svpp-sim/svpp");

  yyjson_mut_val* rules = yyjson_mut_arr(doc);
  std::unordered_set<uint16_t> seen_rules;
  for (const Diagnostic& d : bag.Diagnostics()) {
    const auto key = static_cast<uint16_t>(d.code);
    if (!seen_rules.insert(key).second) {
      continue;
    }
    yyjson_mut_val* rule = yyjson_mut_obj(doc);
    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view slug = DiagnosticCodeSlug(d.code);
    yyjson_mut_obj_add_strncpy(doc, rule, "id", cid.data(), cid.size());
    yyjson_mut_obj_add_strncpy(doc, rule, "name", slug.data(), slug.size());
    yyjson_mut_val* desc = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, desc, "text", slug.data(), slug.size());
    yyjson_mut_obj_add_val(doc, rule, "shortDescription", desc);
    yyjson_mut_arr_append(rules, rule);
  }
  yyjson_mut_obj_add_val(doc, driver, "rules", rules);
  yyjson_mut_obj_add_val(doc, tool, "driver", driver);
  yyjson_mut_obj_add_val(doc, run, "tool", tool);

  // results
  yyjson_mut_val* results = yyjson_mut_arr(doc);
  for (const Diagnostic& d : bag.Diagnostics()) {
    yyjson_mut_val* res = yyjson_mut_obj(doc);
    const std::string_view cid = DiagnosticCodeId(d.code);
    const std::string_view level = DiagnosticSeverityName(d.severity);
    yyjson_mut_obj_add_strncpy(doc, res, "ruleId", cid.data(), cid.size());
    yyjson_mut_obj_add_strncpy(doc, res, "level", level.data(), level.size());

    std::string full_msg = d.message;
    if (!d.suggestions.empty()) {
      full_msg += " (did you mean: ";
      for (size_t i = 0; i < d.suggestions.size(); ++i) {
        if (i > 0) {
          full_msg += ", ";
        }
        full_msg += d.suggestions[i];
      }
      full_msg += "?)";
    }
    yyjson_mut_val* msg_obj = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, msg_obj, "text", full_msg.data(), full_msg.size());
    yyjson_mut_obj_add_val(doc, res, "message", msg_obj);

    if (d.span.IsKnown()) {
      yyjson_mut_val* locs = yyjson_mut_arr(doc);
      yyjson_mut_val* loc_item = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_val(doc, loc_item, "physicalLocation",
                             MakeSarifPhysicalLocation(doc, d.span, src));
      yyjson_mut_arr_append(locs, loc_item);
      yyjson_mut_obj_add_val(doc, res, "locations", locs);
    }

    if (!d.notes.empty()) {
      yyjson_mut_val* rels = yyjson_mut_arr(doc);
      uint32_t rel_id = 1;
      for (const DiagnosticNote& n : d.notes) {
        yyjson_mut_val* rel = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_uint(doc, rel, "id", rel_id++);
        yyjson_mut_val* rmsg = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, rmsg, "text", n.message.data(), n.message.size());
        yyjson_mut_obj_add_val(doc, rel, "message", rmsg);
        if (n.span.IsKnown()) {
          yyjson_mut_obj_add_val(doc, rel, "physicalLocation",
                                 MakeSarifPhysicalLocation(doc, n.span, src));
        }
        yyjson_mut_arr_append(rels, rel);
      }
      yyjson_mut_obj_add_val(doc, res, "relatedLocations", rels);
    }

    yyjson_mut_arr_append(results, res);
  }
  yyjson_mut_obj_add_val(doc, run, "results", results);

  yyjson_mut_arr_append(runs, run);
  yyjson_mut_obj_add_val(doc, root, "runs", runs);
  return WriteJsonDoc(doc);
}

}  // namespace svpp
