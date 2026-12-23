/// @file query.cpp
/// @brief Implementation of `svpp::query` (`TraceIndex`, `RunWhatIf`, `ActionJournal`,
///        `SyncUiFromEvidence`, and recovering `AnalyzeSourceOutline`).
///
/// Architectural invariants:
///   - `TraceIndex::FindEdge` uses binary search (`std::upper_bound`) over sorted `WaveDb`
///     transitions with strict `time > after_time` semantics and IEEE 1800 Table 9-2 edge rules.
///   - `RunWhatIf` creates isolated baseline and mutated kernels so live sessions remain intact.
///   - `BuildClassNode` and `AppendMemberChildren` share a single member-serialization helper.

#include "svpp/query/query.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <limits>

#include "sv/sema/design_index.hpp"
#include "sv/sema/type_format.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace svpp::query {

namespace {

Result<Logic4> ParseMutationValue(std::string_view lit, uint32_t width, bool is_signed) {
  if (lit.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "empty mutation value literal"));
  }
  if (lit.find('\'') != std::string_view::npos) {
    auto parsed = Logic4::ParseSvLiteral(lit);
    if (!parsed.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid SV literal '{}'", lit)));
    }
    return parsed->Resize(width, is_signed);
  }
  const std::string s(lit);
  char* end = nullptr;
  errno = 0;
  const long long v = std::strtoll(s.c_str(), &end, 0);
  if (end == s.c_str() || errno == ERANGE) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("invalid literal value '{}'", lit)));
  }
  while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end)) != 0) {
    ++end;
  }
  if (*end != '\0') {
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
  if (tx.size() < 2u) {
    return std::nullopt;
  }

  // Binary search for the first transition with time > after_time (skipping index 0, which has no
  // predecessor transition).
  auto it =
      std::upper_bound(tx.begin() + 1, tx.end(), after_time,
                       [](uint64_t t, const wavedb::WaveTransition& w) { return t < w.time; });
  const size_t start_idx = static_cast<size_t>(it - tx.begin());

  for (size_t i = start_idx; i < tx.size(); ++i) {
    bool match = false;
    if (kind == EdgeQueryKind::kAnyEdge) {
      match = (tx[i - 1].value != tx[i].value);
    } else {
      const Bit4 prev = tx[i - 1].value.Bit(0);
      const Bit4 cur = tx[i].value.Bit(0);
      if (kind == EdgeQueryKind::kPosedge) {
        // IEEE 1800 Table 9-2: 0->1, 0->X, 0->Z, X->1, Z->1.
        match = (prev == Bit4::kZero && cur != Bit4::kZero) ||
                (prev != Bit4::kOne && cur == Bit4::kOne);
      } else {
        // IEEE 1800 Table 9-2: 1->0, 1->X, 1->Z, X->0, Z->0.
        match = (prev == Bit4::kOne && cur != Bit4::kOne) ||
                (prev != Bit4::kZero && cur == Bit4::kZero);
      }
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
  constexpr uint64_t kMaxU64 = std::numeric_limits<uint64_t>::max();
  const uint64_t t_end = (focus_t > kMaxU64 - 20u) ? kMaxU64 : (focus_t + 20u);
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

namespace {

SourceSpan EffectiveNodeSpan(const SourceSpan& span, SourceLoc loc) noexcept {
  if (span.IsKnown()) {
    return span;
  }
  return SourceSpan{.start = loc, .end = loc, .start_offset = 0, .end_offset = 0};
}

SourceOutlineNode BuildClassNode(const sv::sema::DesignIndex& idx, const sv::sema::ClassSymbol& cls,
                                 const sv::syntax::SourceManager& sm);

void AppendMemberChildren(const sv::sema::DesignIndex& idx, const sv::syntax::SourceManager& sm,
                          const std::vector<uint32_t>& param_ids,
                          const std::vector<uint32_t>& typedef_ids,
                          const std::vector<uint32_t>& var_ids,
                          const std::vector<uint32_t>& sub_ids,
                          const std::vector<uint32_t>& cls_ids, std::vector<SourceOutlineNode>& out,
                          std::string_view var_kind_override = {}) {
  for (const uint32_t pid : param_ids) {
    if (const auto* p = idx.GetParam(pid); p != nullptr) {
      out.push_back(SourceOutlineNode{
          .kind = p->is_localparam ? "localparam" : "param",
          .name = p->name,
          .qualified_name = p->qualified_name,
          .type_detail = (p->decl != nullptr && !p->is_type_param)
                             ? sv::sema::FormatDataType(p->decl->type)
                             : (p->is_type_param ? "type" : ""),
          .span = EffectiveNodeSpan(p->span, p->loc),
          .call_site_loc = sm.ResolveCallSiteLoc(p->loc),
          .children = {},
      });
    }
  }
  for (const uint32_t tid : typedef_ids) {
    if (const auto* td = idx.GetTypedef(tid); td != nullptr) {
      out.push_back(SourceOutlineNode{
          .kind = "typedef",
          .name = td->name,
          .qualified_name = td->qualified_name,
          .type_detail = td->decl != nullptr ? sv::sema::FormatDataType(td->decl->type) : "",
          .span = EffectiveNodeSpan(td->span, td->loc),
          .call_site_loc = sm.ResolveCallSiteLoc(td->loc),
          .children = {},
      });
    }
  }
  for (const uint32_t vid : var_ids) {
    if (const auto* v = idx.GetVar(vid); v != nullptr) {
      std::string vkind = !var_kind_override.empty()
                              ? std::string(var_kind_override)
                              : std::string((v->port_decl != nullptr) ? "port" : "var");
      out.push_back(SourceOutlineNode{
          .kind = std::move(vkind),
          .name = v->name,
          .qualified_name = v->qualified_name,
          .type_detail = v->canonical_type,
          .span = EffectiveNodeSpan(v->span, v->loc),
          .call_site_loc = sm.ResolveCallSiteLoc(v->loc),
          .children = {},
      });
    }
  }
  for (const uint32_t sid : sub_ids) {
    if (const auto* s = idx.GetSubprogram(sid); s != nullptr) {
      out.push_back(SourceOutlineNode{
          .kind = s->is_task ? "task" : "function",
          .name = s->name,
          .qualified_name = s->qualified_name,
          .type_detail = (s->decl != nullptr && !s->is_task)
                             ? sv::sema::FormatDataType(s->decl->return_type)
                             : "",
          .span = EffectiveNodeSpan(s->span, s->loc),
          .call_site_loc = sm.ResolveCallSiteLoc(s->loc),
          .children = {},
      });
    }
  }
  for (const uint32_t cid : cls_ids) {
    if (const auto* c = idx.GetClass(cid); c != nullptr) {
      out.push_back(BuildClassNode(idx, *c, sm));
    }
  }
}

SourceOutlineNode BuildClassNode(const sv::sema::DesignIndex& idx, const sv::sema::ClassSymbol& cls,
                                 const sv::syntax::SourceManager& sm) {
  SourceOutlineNode node;
  node.kind = cls.is_interface_class ? "interface class" : "class";
  node.name = cls.name;
  node.qualified_name = cls.qualified_name;
  node.span = EffectiveNodeSpan(cls.span, cls.loc);
  node.call_site_loc = sm.ResolveCallSiteLoc(cls.loc);
  AppendMemberChildren(idx, sm, cls.param_ids, cls.typedef_ids, cls.field_ids, cls.method_ids,
                       cls.nested_class_ids, node.children, "field");
  return node;
}

yyjson_mut_val* SerializeOutlineNode(yyjson_mut_doc* doc, const SourceOutlineNode& node) {
  yyjson_mut_val* obj = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_strncpy(doc, obj, "kind", node.kind.data(), node.kind.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "name", node.name.data(), node.name.size());
  yyjson_mut_obj_add_strncpy(doc, obj, "qualified_name", node.qualified_name.data(),
                             node.qualified_name.size());
  if (!node.type_detail.empty()) {
    yyjson_mut_obj_add_strncpy(doc, obj, "type_detail", node.type_detail.data(),
                               node.type_detail.size());
  }
  yyjson_mut_obj_add_uint(doc, obj, "start_line", node.span.start.line);
  yyjson_mut_obj_add_uint(doc, obj, "start_col", node.span.start.column);
  yyjson_mut_obj_add_uint(doc, obj, "end_line", node.span.end.line);
  yyjson_mut_obj_add_uint(doc, obj, "end_col", node.span.end.column);
  yyjson_mut_obj_add_uint(doc, obj, "start_offset", node.span.start_offset);
  yyjson_mut_obj_add_uint(doc, obj, "end_offset", node.span.end_offset);
  if (node.call_site_loc.IsKnown()) {
    yyjson_mut_obj_add_uint(doc, obj, "call_site_file", node.call_site_loc.file);
    yyjson_mut_obj_add_uint(doc, obj, "call_site_line", node.call_site_loc.line);
    yyjson_mut_obj_add_uint(doc, obj, "call_site_col", node.call_site_loc.column);
  }
  yyjson_mut_val* children = yyjson_mut_arr(doc);
  for (const SourceOutlineNode& ch : node.children) {
    yyjson_mut_arr_append(children, SerializeOutlineNode(doc, ch));
  }
  yyjson_mut_obj_add_val(doc, obj, "children", children);
  return obj;
}

}  // namespace

SourceOutlineResult AnalyzeSourceOutline(std::string_view virtual_path, std::string_view content,
                                         const SourceOutlineOptions& options) {
  SourceOutlineResult res;
  sv::syntax::SourceManager sm;
  for (const std::string& inc : options.include_dirs) {
    sm.AddIncludeDir(inc);
  }
  if (options.vfs != nullptr) {
    sm.SetVfsSnapshot(options.vfs);
  }

  uint32_t fid = 0;
  if (!content.empty()) {
    fid = sm.AddBuffer(std::string(virtual_path), std::string(content));
  } else if (options.vfs != nullptr) {
    auto loaded = sm.LoadFile(std::filesystem::path(virtual_path));
    if (!loaded.has_value()) {
      Diagnostic d = Diagnostic::FromError(loaded.error());
      res.diagnostics.Emit(std::move(d));
      res.had_errors = true;
      return res;
    }
    fid = *loaded;
  } else {
    fid = sm.AddBuffer(std::string(virtual_path), "");
  }

  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.defines;
  pp_opts.max_macro_expansions = options.max_macro_expansions;
  if (options.max_macro_depth > 0u) {
    pp_opts.max_macro_depth = options.max_macro_depth;
  }
  pp_opts.max_expanded_bytes = options.max_expanded_bytes;
  pp_opts.vcs_compat_ops = options.vcs_compat_ops;
  pp_opts.record_metadata = true;
  pp_opts.vfs = options.vfs;
  pp_opts.diagnostics = &res.diagnostics;

  sv::syntax::Preprocessor pp(sm, std::move(pp_opts));
  auto pp_out = pp.PreprocessFiles({fid});
  if (!pp_out.has_value()) {
    if (!res.diagnostics.HasErrors()) {
      Diagnostic d = Diagnostic::FromError(pp_out.error());
      sm.EnrichDiagnostic(d, pp_out.error().loc);
      res.diagnostics.Emit(std::move(d));
    }
    res.had_errors = true;
    return res;
  }

  for (const sv::syntax::InactiveRange& irng : pp_out->inactive_ranges) {
    const sv::syntax::SourceFile* sf = sm.GetFile(irng.file_id);
    res.inactive_ranges.push_back(InactiveCodeRange{
        .file_id = irng.file_id,
        .file_path = (sf != nullptr) ? sf->path : std::string{},
        .start_line = irng.start_line,
        .end_line = irng.end_line,
        .start_offset = irng.start_offset,
        .end_offset = irng.end_offset,
    });
  }

  const sv::syntax::FeatureFlags features{
      .enable_crv = options.enable_crv,
      .enable_coverage = options.enable_coverage,
  };
  sv::syntax::RecoveringParseResult parsed =
      sv::syntax::ParseTokensRecovering(*pp_out, features, &sm, res.diagnostics);
  res.had_errors = parsed.had_errors || res.diagnostics.HasErrors();

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(parsed.unit);
  for (const sv::sema::PackageSymbol& pkg : idx.Packages()) {
    SourceOutlineNode pnode;
    pnode.kind = "package";
    pnode.name = pkg.name;
    pnode.qualified_name = pkg.name;
    pnode.span = EffectiveNodeSpan(pkg.span, pkg.loc);
    pnode.call_site_loc = sm.ResolveCallSiteLoc(pkg.loc);
    AppendMemberChildren(idx, sm, pkg.param_ids, pkg.typedef_ids, pkg.var_ids, pkg.subprogram_ids,
                         pkg.class_ids, pnode.children);
    res.nodes.push_back(std::move(pnode));
  }
  for (const sv::sema::ModuleSymbol& mod : idx.Modules()) {
    SourceOutlineNode mnode;
    if (mod.is_interface) {
      mnode.kind = "interface";
    } else if (mod.is_program) {
      mnode.kind = "program";
    } else if (mod.is_checker) {
      mnode.kind = "checker";
    } else {
      mnode.kind = "module";
    }
    mnode.name = mod.name;
    mnode.qualified_name = mod.name;
    mnode.span = EffectiveNodeSpan(mod.span, mod.loc);
    mnode.call_site_loc = sm.ResolveCallSiteLoc(mod.loc);
    AppendMemberChildren(idx, sm, mod.param_ids, mod.typedef_ids, mod.var_ids, mod.subprogram_ids,
                         mod.class_ids, mnode.children);
    res.nodes.push_back(std::move(mnode));
  }
  for (const sv::sema::ClassSymbol& cls : idx.Classes()) {
    if (cls.enclosing_kind == sv::sema::ScopeKind::kUnit) {
      res.nodes.push_back(BuildClassNode(idx, cls, sm));
    }
  }
  for (const sv::sema::SubprogramSymbol& sub : idx.Subprograms()) {
    if (sub.owner_kind == sv::sema::ScopeKind::kUnit) {
      res.nodes.push_back(SourceOutlineNode{
          .kind = sub.is_task ? "task" : "function",
          .name = sub.name,
          .qualified_name = sub.qualified_name,
          .type_detail = (sub.decl != nullptr && !sub.is_task)
                             ? sv::sema::FormatDataType(sub.decl->return_type)
                             : "",
          .span = EffectiveNodeSpan(sub.span, sub.loc),
          .call_site_loc = sm.ResolveCallSiteLoc(sub.loc),
          .children = {},
      });
    }
  }
  return res;
}

std::string ExportSourceOutlineJson(const SourceOutlineResult& outline) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.outline/1");
  yyjson_mut_obj_add_bool(doc, root, "had_errors", outline.had_errors);
  yyjson_mut_obj_add_uint(doc, root, "error_count", outline.diagnostics.ErrorCount());

  yyjson_mut_val* narr = yyjson_mut_arr(doc);
  for (const SourceOutlineNode& n : outline.nodes) {
    yyjson_mut_arr_append(narr, SerializeOutlineNode(doc, n));
  }
  yyjson_mut_obj_add_val(doc, root, "nodes", narr);

  yyjson_mut_val* iarr = yyjson_mut_arr(doc);
  for (const InactiveCodeRange& irng : outline.inactive_ranges) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "file_id", irng.file_id);
    yyjson_mut_obj_add_strncpy(doc, o, "file_path", irng.file_path.data(), irng.file_path.size());
    yyjson_mut_obj_add_uint(doc, o, "start_line", irng.start_line);
    yyjson_mut_obj_add_uint(doc, o, "end_line", irng.end_line);
    yyjson_mut_obj_add_uint(doc, o, "start_offset", irng.start_offset);
    yyjson_mut_obj_add_uint(doc, o, "end_offset", irng.end_offset);
    yyjson_mut_arr_append(iarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "inactive_ranges", iarr);

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace svpp::query
