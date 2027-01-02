/**
 * @file msie_stub.cpp
 * @brief MSIE-Lite primary snapshot metadata extraction, validation, FlatBuffers codec,
 *        and IEEE 1800-2023 blackbox stub synthesis.
 */
#include <flatbuffers/flatbuffers.h>
#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>
#include <vector>

#include "svpp/frontend/msie_split.hpp"

namespace svpp::frontend {

namespace {

[[nodiscard]] constexpr bool IsAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

[[nodiscard]] bool IsValidSvIdent(std::string_view s) noexcept {
  return !s.empty() &&
         ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_') &&
         std::ranges::all_of(s.substr(1u),
                             [](char c) noexcept { return IsAlnum(c) || c == '_' || c == '$'; });
}

[[nodiscard]] bool IsValidDotPath(std::string_view path) noexcept {
  if (path.empty()) return false;
  for (size_t pos = 0u;;) {
    const size_t dot = path.find('.', pos);
    const std::string_view seg =
        (dot == std::string_view::npos) ? path.substr(pos) : path.substr(pos, dot - pos);
    if (!IsValidSvIdent(seg)) return false;
    if (dot == std::string_view::npos) return true;
    pos = dot + 1u;
  }
}

[[nodiscard]] bool IsSafeParamValueText(std::string_view val) noexcept {
  if (val.empty()) return false;
  if (val.find("//") != std::string_view::npos || val.find("/*") != std::string_view::npos) {
    return false;
  }
  return std::ranges::all_of(val, [](char c) noexcept {
    return IsAlnum(c) || c == '_' || c == '\'' || c == '.' || c == '+' || c == '-' || c == ':' ||
           c == '$' || c == '[' || c == ']' || c == ' ';
  });
}

[[nodiscard]] std::string SanitizeStubIdent(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = (IsAlnum(c) || c == '_') ? c : '_';
  return out.empty() ? std::string("root") : out;
}

[[nodiscard]] constexpr std::string_view NetKindKeyword(NetKind nk) noexcept {
  constexpr std::array<std::string_view, 11> kNames = {
      "logic",  "wire",  "tri0",    "tri1",    "wand",   "wor",
      "triand", "trior", "supply0", "supply1", "trireg"};
  return static_cast<size_t>(nk) < kNames.size() ? kNames[static_cast<size_t>(nk)]
                                                 : std::string_view("wire");
}

[[nodiscard]] std::string FormatTimescaleUnit(int32_t exp) {
  constexpr std::array<std::string_view, 6> kSfx = {"s", "ms", "us", "ns", "ps", "fs"};
  const int32_t clamped = std::clamp(exp, -15, 2);
  const int32_t group = (clamped >= 0) ? 0 : ((-clamped + 2) / 3);
  const int32_t rem = clamped + group * 3;
  return fmt::format("{}{}", (rem == 2) ? 100 : (rem == 1 ? 10 : 1),
                     kSfx[static_cast<size_t>(group)]);
}

[[nodiscard]] bool StmtHasNonOneStepDelay(const ir::IrStmt* stmt) noexcept {
  if (stmt == nullptr) return false;
  auto any_v = [](const std::vector<ir::IrStmtPtr>& v) noexcept {
    return std::ranges::any_of(
        v, [](const auto& s) noexcept { return StmtHasNonOneStepDelay(s.get()); });
  };
  return std::visit(
      [&](const auto& n) noexcept -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          return !n.is_step || StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return n.IntraDelay() != nullptr;
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          return n.delay != nullptr;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          return any_v(n.stmts);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return StmtHasNonOneStepDelay(n.then_branch.get()) ||
                 StmtHasNonOneStepDelay(n.else_branch.get());
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          return std::ranges::any_of(
              n.items, [](const auto& it) noexcept { return StmtHasNonOneStepDelay(it.body.get()); });
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          return any_v(n.init) || any_v(n.step) || StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          return any_v(n.branches);
        } else if constexpr (requires { n.body; }) {
          return StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (requires { n.pass_stmt; n.fail_stmt; }) {
          return StmtHasNonOneStepDelay(n.pass_stmt.get()) ||
                 StmtHasNonOneStepDelay(n.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          return n != nullptr && (StmtHasNonOneStepDelay(n->pass_stmt.get()) ||
                                  StmtHasNonOneStepDelay(n->fail_stmt.get()));
        } else {
          return false;
        }
      },
      stmt->node);
}

template <typename VecT, typename Fn>
void ForEachFb(const VecT* vec, Fn&& fn) {
  if (vec == nullptr) return;
  for (const auto* item : *vec) {
    if (item != nullptr) fn(*item);
  }
}

[[nodiscard]] std::string FbStr(const flatbuffers::String* s) {
  return s != nullptr ? s->str() : std::string{};
}

struct StubScopeNode {
  std::string rel_path, stub_mod_name;
  bool is_interface = false;
  std::vector<PrimaryExportSignalMeta> signals;
  std::map<std::string, StubScopeNode> children;
};

void AssignStubModuleNames(StubScopeNode& node, std::string_view top_san, uint32_t& next_idx) {
  for (auto& [cname, child] : node.children) {
    (void)cname;
    child.stub_mod_name = fmt::format("__svpp_stub_{}_{}_{}", top_san, next_idx++,
                                      SanitizeStubIdent(child.rel_path));
    AssignStubModuleNames(child, top_san, next_idx);
  }
}

void EmitScopeBody(std::string& out, const StubScopeNode& node,
                   const std::unordered_set<std::string>* skip_names) {
  for (const auto& sig : node.signals) {
    const size_t dot = sig.rel_path.rfind('.');
    const std::string_view leaf =
        (dot == std::string::npos) ? std::string_view(sig.rel_path)
                                   : std::string_view(sig.rel_path).substr(dot + 1u);
    if (!IsValidSvIdent(leaf) ||
        (skip_names != nullptr && skip_names->contains(std::string(leaf)))) {
      continue;
    }
    const std::string_view kw = sig.is_net
                                    ? NetKindKeyword(sig.net_kind)
                                    : std::string_view(sig.four_state ? "logic" : "bit");
    const uint32_t w = (sig.width == 0u) ? 1u : sig.width;
    std::string arr_dims_sv;
    if (sig.is_array) {
      if (sig.array_dims.size() >= 2u) {
        arr_dims_sv.push_back(' ');
        for (size_t u = 0u; u + 1u < sig.array_dims.size(); u += 2u) {
          arr_dims_sv.append(fmt::format("[{}:{}]", sig.array_dims[u], sig.array_dims[u + 1u]));
        }
      } else {
        const int32_t hi =
            (sig.array_low == 0 && sig.array_high == 0 && sig.array_elem_count > 1u)
                ? static_cast<int32_t>(sig.array_elem_count - 1u)
                : sig.array_high;
        arr_dims_sv = fmt::format(" [{}:{}]", sig.array_low, hi);
      }
    }
    out.append(fmt::format("  {}{}{} {}{};\n", kw, sig.is_signed ? " signed" : "",
                           w > 1u ? fmt::format(" [{}:0]", w - 1u) : "", leaf, arr_dims_sv));
  }
  for (const auto& [child_name, child] : node.children) {
    if (IsValidSvIdent(child_name)) {
      out.append(fmt::format("  {} {} ();\n", child.stub_mod_name, child_name));
    }
  }
}

void EmitSyntheticSubmodules(std::string& out, const StubScopeNode& node) {
  for (const auto& [cname, child] : node.children) {
    (void)cname;
    EmitSyntheticSubmodules(out, child);
  }
  if (!node.rel_path.empty()) {
    out.append(fmt::format("{} {};\n", node.is_interface ? "interface" : "module",
                           node.stub_mod_name));
    EmitScopeBody(out, node, nullptr);
    out.append(node.is_interface ? "endinterface\n\n" : "endmodule\n\n");
  }
}

}  // namespace

Status ValidatePrimarySnapshotMetadata(const PrimarySnapshotMetadata& meta) {
  if (meta.schema_tag != kPrimarySnapshotSchemaTag) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid primary snapshot manifest schema_tag '{}' (expected '{}')",
                                    meta.schema_tag, kPrimarySnapshotSchemaTag)));
  }
  if (!IsValidSvIdent(meta.top_module)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("invalid primary snapshot top_module identifier '{}'", meta.top_module)));
  }
  for (const auto& p : meta.params) {
    if (!IsValidSvIdent(p.name) || !IsSafeParamValueText(p.value_text)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid primary snapshot parameter '{}'", p.name)));
    }
  }
  for (const auto& pt : meta.ports) {
    if (!IsValidSvIdent(pt.name) || (pt.unpacked_dims.size() % 2u) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid primary snapshot port '{}'", pt.name)));
    }
  }
  for (const auto& sc : meta.export_scopes) {
    if (!IsValidDotPath(sc.rel_path)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("invalid primary snapshot exported scope path '{}'", sc.rel_path)));
    }
  }
  for (const auto& sig : meta.export_signals) {
    if (!IsValidDotPath(sig.rel_path) || (sig.array_dims.size() % 2u) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo,
          fmt::format("invalid primary snapshot exported signal '{}'", sig.rel_path)));
    }
  }
  return OkStatus();
}

Result<PrimarySnapshotMetadata> ExtractPrimarySnapshotMetadata(
    const ir::SimDesign& d, const HrefManifest& href, std::span<const std::string> dep_files) {
  const auto root_it = std::ranges::find_if(
      d.scopes, [](const ir::SimScope& s) noexcept { return !s.parent.IsValid(); });
  if (root_it == d.scopes.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "primary design contains no root scope"));
  }
  const ir::SimScope& root = *root_it;
  PrimarySnapshotMetadata meta;
  meta.top_module = root.module_name.empty() ? root.name : root.module_name;
  meta.unit_exp = d.timescale.unit_exp;
  meta.precision_exp = d.timescale.precision_exp;
  meta.has_non_delay_one_step =
      !d.gls.specify_paths.empty() || !d.gls.timing_checks.empty() ||
      std::ranges::any_of(d.gate_switch.net_meta, [](const auto& m) noexcept {
        return m.has_net_delay || m.has_trireg_decay;
      }) ||
      std::ranges::any_of(d.gate_switch.driver_meta,
                          [](const auto& m) noexcept { return m.has_delay; }) ||
      std::ranges::any_of(d.process_templates, [](const auto& t) noexcept {
        return StmtHasNonOneStepDelay(t.body.get());
      }) ||
      std::ranges::any_of(d.processes, [](const auto& p) noexcept {
        return !p.template_id.IsValid() && StmtHasNonOneStepDelay(p.body.get());
      }) ||
      std::ranges::any_of(d.subprograms, [](const auto& sub) noexcept {
        return std::ranges::any_of(
            sub.body, [](const auto& s) noexcept { return StmtHasNonOneStepDelay(s.get()); });
      });
  meta.href_rules = href.rules;
  meta.source_dep_files.assign(dep_files.begin(), dep_files.end());

  for (const auto& [pname, pval] : root.localparams) {
    const auto u =
        (pval.IsKnown() && pval.IsSigned() && pval.Width() == 32u) ? pval.ToU64() : std::nullopt;
    meta.params.push_back(
        {pname, u ? std::to_string(static_cast<int32_t>(*u)) : pval.FormatCompactSv(), false});
  }
  // Top-level fixed unpacked array ports lower to `ir::SimArray` in `root.arrays`, which currently
  // carries no `is_port` / direction metadata in `svpp_ir`; extract all scalar/packed ports here.
  for (const SignalId sid : root.signals) {
    if (sid.IsValid() && sid.Index() < d.signals.size() && d.signals[sid.Index()].is_port) {
      const auto& s = d.signals[sid.Index()];
      const auto dir = s.is_ref
                           ? PrimaryPortDir::kRef
                           : (s.is_inout ? PrimaryPortDir::kInout
                                         : (s.is_input_port ? PrimaryPortDir::kInput
                                                            : PrimaryPortDir::kOutput));
      meta.ports.push_back({s.name, dir, s.width, s.is_signed, s.four_state,
                            s.net_kind != NetKind::kVar, s.net_kind, s.msb, s.lsb, {}});
    }
  }
  std::unordered_set<uint32_t> vif_scopes;
  for (const auto& sig : d.signals) {
    if (sig.hvl_kind == ir::HvlKind::kVirtualInterface) {
      if (const auto u = sig.init_val.ToU64(); u && *u < d.scopes.size()) {
        vif_scopes.insert(static_cast<uint32_t>(*u));
      }
    }
  }
  const std::string root_pfx = root.full_path + ".";
  std::map<std::string, const ir::SimScope*> scope_by_rel;
  std::vector<std::string> req_scopes;
  std::unordered_set<std::string> req_set, emitted;
  auto mark_ancestors = [&](std::string_view rs) {
    for (; !rs.empty();
         rs = (rs.rfind('.') == std::string_view::npos) ? std::string_view{}
                                                        : rs.substr(0u, rs.rfind('.'))) {
      if (req_set.emplace(rs).second) req_scopes.emplace_back(rs);
    }
  };
  for (const ir::SimScope& sc : d.scopes) {
    std::string rel_scope;
    if (sc.id != root.id) {
      if (!sc.full_path.starts_with(root_pfx)) continue;
      rel_scope = sc.full_path.substr(root_pfx.size());
      scope_by_rel.emplace(rel_scope, &sc);
      if (href.MatchesScope(rel_scope)) mark_ancestors(rel_scope);
    }
    const bool sc_exp = !rel_scope.empty() && href.MatchesScope(rel_scope);
    auto emit = [&](const std::string& name, uint32_t w, bool sgn, bool fs, NetKind nk, bool arr,
                    uint32_t cnt, int32_t lo, int32_t hi, std::vector<int32_t> adims) {
      const std::string rel = rel_scope.empty() ? name : (rel_scope + "." + name);
      if ((!sc_exp && !href.MatchesPath(rel)) || !emitted.insert(rel).second) return;
      mark_ancestors(rel_scope);
      meta.export_signals.push_back(
          {rel, w, sgn, fs, nk != NetKind::kVar, nk, arr, cnt, lo, hi, std::move(adims)});
    };
    for (const SignalId sid : sc.signals) {
      if (sid.IsValid() && sid.Index() < d.signals.size() &&
          (!rel_scope.empty() || !d.signals[sid.Index()].is_port)) {
        const auto& s = d.signals[sid.Index()];
        emit(s.name, s.width, s.is_signed, s.four_state, s.net_kind, false, 0u, 0, 0, {});
      }
    }
    for (const uint32_t aidx : sc.signal_aliases) {
      if (aidx < d.signal_aliases.size() && d.signal_aliases[aidx].target.IsValid() &&
          d.signal_aliases[aidx].target.Index() < d.signals.size()) {
        const auto& al = d.signal_aliases[aidx];
        const auto& t = d.signals[al.target.Index()];
        emit(al.name, t.width, t.is_signed, t.four_state, al.net_kind, false, 0u, 0, 0, {});
      }
    }
    for (const ArrayId aid : sc.arrays) {
      if (aid.IsValid() && aid.Index() < d.arrays.size()) {
        const auto& a = d.arrays[aid.Index()];
        const int32_t lo = a.dims.empty() ? 0 : a.dims[0].left;
        const int32_t hi =
            a.dims.empty() ? static_cast<int32_t>(a.total_elems > 0u ? a.total_elems - 1u : 0u)
                           : a.dims[0].right;
        std::vector<int32_t> adims;
        adims.reserve(a.dims.size() * 2u);
        for (const ir::ArrayDimInfo& dim : a.dims) {
          adims.push_back(dim.left);
          adims.push_back(dim.right);
        }
        emit(a.name, a.elem_width, a.elem_signed, a.elem_four_state, a.net_kind, true,
             a.total_elems, lo, hi, std::move(adims));
      }
    }
  }
  std::ranges::sort(req_scopes);
  for (const std::string& rs : req_scopes) {
    const auto sit = scope_by_rel.find(rs);
    const ir::SimScope* sc = (sit != scope_by_rel.end()) ? sit->second : nullptr;
    meta.export_scopes.push_back(
        {rs, (sc != nullptr && !sc->module_name.empty()) ? sc->module_name : rs,
         sc != nullptr && vif_scopes.contains(sc->id.raw)});
  }
  return meta;
}

std::vector<uint8_t> EncodePrimarySnapshotManifest(const PrimarySnapshotMetadata& meta) {
  flatbuffers::FlatBufferBuilder fbb(1024u);
  auto map_vec = [](const auto& src, auto&& fn) {
    std::vector<decltype(fn(src[0]))> out;
    out.reserve(src.size());
    for (const auto& x : src) out.push_back(fn(x));
    return out;
  };
  auto params_fb = map_vec(meta.params, [&](const auto& p) {
    return cache::CreatePrimaryParamFbDirect(fbb, p.name.c_str(), p.value_text.c_str(), p.is_type);
  });
  auto ports_fb = map_vec(meta.ports, [&](const auto& pt) {
    return cache::CreatePrimaryPortFbDirect(
        fbb, pt.name.c_str(), static_cast<uint8_t>(pt.dir), pt.width, pt.is_signed, pt.four_state,
        pt.is_net, static_cast<uint8_t>(pt.net_kind), pt.packed_msb, pt.packed_lsb,
        pt.unpacked_dims.empty() ? nullptr : &pt.unpacked_dims);
  });
  auto href_fb = map_vec(meta.href_rules, [&](const auto& r) {
    return cache::CreateHrefRuleFbDirect(fbb, r.path_pattern.c_str(), r.permissions);
  });
  auto sigs_fb = map_vec(meta.export_signals, [&](const auto& s) {
    return cache::CreatePrimaryExportSignalFbDirect(
        fbb, s.rel_path.c_str(), s.width, s.is_signed, s.four_state, s.is_net,
        static_cast<uint8_t>(s.net_kind), s.is_array, s.array_elem_count, s.array_low, s.array_high,
        s.array_dims.empty() ? nullptr : &s.array_dims);
  });
  auto scopes_fb = map_vec(meta.export_scopes, [&](const auto& sc) {
    return cache::CreatePrimaryExportScopeFbDirect(fbb, sc.rel_path.c_str(), sc.module_name.c_str(),
                                                   sc.is_interface);
  });
  auto deps_fb =
      map_vec(meta.source_dep_files, [&](const auto& d) { return fbb.CreateString(d); });
  const std::string tag =
      meta.schema_tag.empty() ? std::string(kPrimarySnapshotSchemaTag) : meta.schema_tag;
  cache::FinishPrimarySnapshotManifestBuffer(
      fbb, cache::CreatePrimarySnapshotManifestDirect(
               fbb, tag.c_str(), meta.top_module.c_str(), meta.primary_key_hex.c_str(),
               meta.ir_blob_key_hex.c_str(), meta.ir_layout_fingerprint, meta.ir_schema_version,
               meta.unit_exp, meta.precision_exp, meta.has_non_delay_one_step, &params_fb,
               &ports_fb, &href_fb, &sigs_fb, &scopes_fb, &deps_fb));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

PrimarySnapshotMetadata DecodePrimarySnapshotManifest(const cache::PrimarySnapshotManifest& fb) {
  auto to_nk = [](uint8_t b) noexcept {
    return b <= static_cast<uint8_t>(NetKind::kTrireg) ? static_cast<NetKind>(b) : NetKind::kVar;
  };
  auto to_dir = [](uint8_t b) noexcept {
    return b <= static_cast<uint8_t>(PrimaryPortDir::kRef) ? static_cast<PrimaryPortDir>(b)
                                                           : PrimaryPortDir::kInput;
  };
  PrimarySnapshotMetadata m{
      .schema_tag = FbStr(fb.schema_tag()),
      .top_module = FbStr(fb.top_module()),
      .primary_key_hex = FbStr(fb.primary_key_hex()),
      .ir_blob_key_hex = FbStr(fb.ir_blob_key_hex()),
      .ir_layout_fingerprint = fb.ir_layout_fingerprint(),
      .ir_schema_version = fb.ir_schema_version(),
      .unit_exp = fb.unit_exp(),
      .precision_exp = fb.precision_exp(),
      .has_non_delay_one_step = fb.has_non_delay_one_step(),
  };
  ForEachFb(fb.params(), [&](const auto& p) {
    m.params.push_back({FbStr(p.name()), FbStr(p.value_text()), p.is_type()});
  });
  ForEachFb(fb.ports(), [&](const auto& pt) {
    std::vector<int32_t> udims;
    if (const auto* ud = pt.unpacked_dims(); ud != nullptr) udims.assign(ud->begin(), ud->end());
    m.ports.push_back({FbStr(pt.name()), to_dir(pt.dir()), pt.width(), pt.is_signed(),
                       pt.four_state(), pt.is_net(), to_nk(pt.net_kind()), pt.packed_msb(),
                       pt.packed_lsb(), std::move(udims)});
  });
  ForEachFb(fb.href_rules(),
            [&](const auto& r) { m.href_rules.push_back({FbStr(r.path_pattern()), r.perms()}); });
  ForEachFb(fb.export_signals(), [&](const auto& s) {
    std::vector<int32_t> adims;
    if (const auto* ad = s.array_dims(); ad != nullptr) adims.assign(ad->begin(), ad->end());
    m.export_signals.push_back({FbStr(s.rel_path()), s.width(), s.is_signed(), s.four_state(),
                                s.is_net(), to_nk(s.net_kind()), s.is_array(),
                                s.array_elem_count(), s.array_low(), s.array_high(),
                                std::move(adims)});
  });
  ForEachFb(fb.export_scopes(), [&](const auto& sc) {
    m.export_scopes.push_back({FbStr(sc.rel_path()), FbStr(sc.module_name()), sc.is_interface()});
  });
  ForEachFb(fb.source_dep_files(),
            [&](const flatbuffers::String& d) { m.source_dep_files.push_back(d.str()); });
  return m;
}

std::string GeneratePrimaryBlackboxStub(const PrimarySnapshotMetadata& meta) {
  if (!ValidatePrimarySnapshotMetadata(meta).has_value()) return {};
  const std::string top_san = SanitizeStubIdent(meta.top_module);
  StubScopeNode root_node;
  auto ensure_scope = [&](std::string_view rel_scope, bool is_iface) -> StubScopeNode* {
    StubScopeNode* cur = &root_node;
    std::string acc;
    for (size_t pos = 0u; pos < rel_scope.size();) {
      const size_t dot = rel_scope.find('.', pos);
      const std::string_view seg = (dot == std::string_view::npos)
                                       ? rel_scope.substr(pos)
                                       : rel_scope.substr(pos, dot - pos);
      pos = (dot == std::string_view::npos) ? rel_scope.size() : (dot + 1u);
      if (!seg.empty()) {
        acc = acc.empty() ? std::string(seg) : fmt::format("{}.{}", acc, seg);
        auto& child = cur->children[std::string(seg)];
        if (child.rel_path.empty()) child.rel_path = acc;
        cur = &child;
      }
    }
    if (is_iface && cur != &root_node) cur->is_interface = true;
    return cur;
  };
  for (const auto& sc : meta.export_scopes) {
    if (!sc.rel_path.empty()) (void)ensure_scope(sc.rel_path, sc.is_interface);
  }
  for (const auto& sig : meta.export_signals) {
    if (!sig.rel_path.empty()) {
      const size_t dot = sig.rel_path.rfind('.');
      StubScopeNode* owner =
          (dot == std::string::npos)
              ? &root_node
              : ensure_scope(std::string_view(sig.rel_path).substr(0u, dot), false);
      owner->signals.push_back(sig);
    }
  }
  uint32_t next_stub_idx = 0u;
  AssignStubModuleNames(root_node, top_san, next_stub_idx);

  std::string out = fmt::format(
      "// Auto-generated svpp MSIE-Lite primary blackbox stub (do not edit)\n`timescale {} / {}\n\n",
      FormatTimescaleUnit(meta.unit_exp), FormatTimescaleUnit(meta.precision_exp));
  EmitSyntheticSubmodules(out, root_node);
  out.append(fmt::format("module {}", meta.top_module));

  std::vector<const PrimaryParamMeta*> valid_params;
  for (const auto& p : meta.params) {
    if (IsValidSvIdent(p.name) && IsSafeParamValueText(p.value_text)) valid_params.push_back(&p);
  }
  if (!valid_params.empty()) {
    out.append(" #(\n");
    for (size_t i = 0u; i < valid_params.size(); ++i) {
      out.append(fmt::format("  parameter {}{} = {}{}\n", valid_params[i]->is_type ? "type " : "",
                             valid_params[i]->name, valid_params[i]->value_text,
                             (i + 1u < valid_params.size()) ? "," : ""));
    }
    out.append(")");
  }

  std::unordered_set<std::string> port_names;
  if (meta.ports.empty()) {
    out.append(" ();\n");
  } else {
    constexpr std::array<std::string_view, 4> kDirs = {"input", "output", "inout", "ref"};
    out.append(" (\n");
    for (size_t i = 0u; i < meta.ports.size(); ++i) {
      const auto& pt = meta.ports[i];
      port_names.insert(pt.name);
      const auto di = static_cast<size_t>(pt.dir);
      const std::string_view tkw =
          pt.is_net ? NetKindKeyword(pt.net_kind)
                    : std::string_view(pt.dir == PrimaryPortDir::kInout
                                           ? "wire"
                                           : (pt.four_state ? "logic" : "bit"));
      const uint32_t w = (pt.width == 0u) ? 1u : pt.width;
      const int64_t diff =
          static_cast<int64_t>(pt.packed_msb) - static_cast<int64_t>(pt.packed_lsb);
      const std::string rng =
          (w > 1u || pt.packed_msb != 0 || pt.packed_lsb != 0)
              ? (((diff < 0 ? -diff : diff) + 1) == static_cast<int64_t>(w)
                     ? fmt::format(" [{}:{}]", pt.packed_msb, pt.packed_lsb)
                     : fmt::format(" [{}:0]", w - 1u))
              : std::string{};
      out.append(fmt::format("  {} {}{}{} {}", di < kDirs.size() ? kDirs[di] : "input", tkw,
                             pt.is_signed ? " signed" : "", rng, pt.name));
      for (size_t u = 0u; u + 1u < pt.unpacked_dims.size(); u += 2u) {
        out.append(fmt::format(" [{}:{}]", pt.unpacked_dims[u], pt.unpacked_dims[u + 1u]));
      }
      out.append((i + 1u < meta.ports.size()) ? ",\n" : "\n");
    }
    out.append(");\n");
  }
  EmitScopeBody(out, root_node, &port_names);
  out.append("endmodule\n");
  return out;
}

}  // namespace svpp::frontend
