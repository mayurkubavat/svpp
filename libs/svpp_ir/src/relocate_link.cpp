// =============================================================================
// svpp_ir/src/relocate_link.cpp — MSIE-Lite Deterministic Primary+Overlay Linker
// =============================================================================

/// @file relocate_link.cpp
/// @brief Implements `LinkPrimaryAndOverlay()` for MSIE-Lite multi-instance
///        mounting, boundary net merging, package deduplication, `$unit`
///        isolation, `bind` reparenting, and `is_var_init` ordering.

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "relocate_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/ir/relocate.hpp"

namespace svpp::ir {

namespace {

template <class T> void AppendMove(std::vector<T>& dst, std::vector<T>& src) {
  dst.reserve(dst.size() + src.size());
  for (T& x : src) dst.push_back(std::move(x));
}
template <class T> void SpliceStrong(std::vector<T>& dst, std::vector<T>& src) { for (T& x : src) dst[x.id.Index()] = std::move(x); }
template <class T> void SpliceU32(std::vector<T>& dst, std::vector<T>& src) { for (T& x : src) dst[x.id] = std::move(x); }
[[nodiscard]] std::unexpected<Error> ElabErr(std::string msg) { return std::unexpected(Error::Make(ErrorCode::kElaboration, std::move(msg))); }
[[nodiscard]] bool IsUnitPath(std::string_view p) noexcept {
  return p.starts_with("$unit::") || (p.starts_with("__svpp_sfcu_unit_") && p.find("::") != std::string_view::npos);
}
[[nodiscard]] bool IsUnitScopePath(std::string_view p) noexcept {
  return p == "$unit" || p.starts_with("$unit.") || IsUnitPath(p) || p.starts_with("__svpp_sfcu_unit_");
}
[[nodiscard]] bool IsPkgPath(std::string_view p) noexcept { return p.find("::") != std::string_view::npos && !IsUnitPath(p); }
[[nodiscard]] std::string RenameUnitPrimary(std::string_view p) {
  return p.starts_with("$unit::") ? ("$unit_primary::" + std::string(p.substr(7u))) : ("$unit_primary_" + std::string(p));
}
[[nodiscard]] std::string RenameUnitScopePath(std::string_view p) {
  if (p == "$unit") return "$unit_primary";
  if (p.starts_with("$unit.")) return "$unit_primary" + std::string(p.substr(5u));
  return RenameUnitPrimary(p);
}
[[nodiscard]] std::string RenameUnitItem(std::string_view p) {
  return (IsUnitPath(p) || p.starts_with("$unit.")) ? RenameUnitScopePath(p) : ("$unit_primary::" + std::string(p));
}
[[nodiscard]] std::optional<std::string_view> RelPath(std::string_view full, std::string_view root) noexcept {
  if (full == root) return std::string_view{};
  if (full.size() > root.size() && full.starts_with(root) && full[root.size()] == '.') return full.substr(root.size() + 1u);
  return std::nullopt;
}
[[nodiscard]] NetKind MergeNetKind(NetKind a, NetKind b) noexcept {
  if (a == NetKind::kSupply0 || b == NetKind::kSupply0) return NetKind::kSupply0;
  if (a == NetKind::kSupply1 || b == NetKind::kSupply1) return NetKind::kSupply1;
  return (a == NetKind::kVar || a == NetKind::kWire) ? ((b == NetKind::kVar) ? a : b) : a;
}
[[nodiscard]] bool SameArrayDims(const std::vector<ArrayDimInfo>& a, const std::vector<ArrayDimInfo>& b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (a[i].left != b[i].left || a[i].right != b[i].right || a[i].count != b[i].count) return false;
  return true;
}
[[nodiscard]] bool ParamTextMatches(std::string_view expected, const Logic4& actual) {
  const auto u32 = (actual.IsKnown() && actual.IsSigned() && actual.Width() == 32u) ? actual.ToU64() : std::nullopt;
  if (expected == actual.FormatCompactSv() || (u32 && expected == std::to_string(static_cast<int32_t>(*u32)))) return true;
  if (!actual.IsKnown()) return false;
  const auto u = actual.ToU64();
  if (!u.has_value()) return false;
  if (expected == std::to_string(*u)) return true;
  if (actual.IsSigned() && actual.Width() >= 1u && actual.Width() <= 64u) {
    const uint64_t sign_bit = uint64_t{1} << (actual.Width() - 1u);
    const uint64_t mask = (actual.Width() == 64u) ? ~uint64_t{0} : ((uint64_t{1} << actual.Width()) - 1u);
    const uint64_t raw = *u & mask;
    if (expected == std::to_string(static_cast<int64_t>((raw & sign_bit) ? (raw | ~mask) : raw))) return true;
  }
  return false;
}
[[nodiscard]] bool StmtTargetsOnly(const IrStmt* st, const std::unordered_set<uint32_t>& sigs,
                                   const std::unordered_set<uint32_t>& arrs) noexcept {
  if (!st) return false;
  bool saw = false, all_ok = true;
  auto check = [&](auto&& self, const IrStmt* s) -> void {
    if (!s || !all_ok) return;
    if (const auto* blk = std::get_if<BlockIrStmt>(&s->node)) {
      for (const IrStmtPtr& sub : blk->stmts) self(self, sub.get());
    } else if (const auto* fr = std::get_if<ForIrStmt>(&s->node)) {
      self(self, fr->body.get());
    } else if (const auto* asn = std::get_if<AssignIrStmt>(&s->node)) {
      saw = true;
      if (const auto* sl = std::get_if<SignalLval>(&asn->lhs.target)) {
        if (!sl->signal.IsValid() || !sigs.contains(sl->signal.raw)) all_ok = false;
      } else if (const auto* al = std::get_if<std::unique_ptr<ArrayLval>>(&asn->lhs.target)) {
        if (!(*al) || !(*al)->array.IsValid() || !arrs.contains((*al)->array.raw)) all_ok = false;
      } else if (const auto* arl = std::get_if<ArrayRefLval>(&asn->lhs.target)) {
        if (!arl->array.IsValid() || !arrs.contains(arl->array.raw)) all_ok = false;
      } else if (const auto* hl = std::get_if<std::unique_ptr<HvlIndexLval>>(&asn->lhs.target)) {
        if (!(*hl) || !(*hl)->handle_sig.IsValid() || !sigs.contains((*hl)->handle_sig.raw)) all_ok = false;
      } else { all_ok = false; }
    } else if (!std::holds_alternative<NopStmt>(s->node)) {
      all_ok = false;
    }
  };
  check(check, st);
  return saw && all_ok;
}
void CollectStmtWriteSignals(const IrStmt* st, std::vector<SignalId>& out) {
  if (!st) return;
  if (const auto* blk = std::get_if<BlockIrStmt>(&st->node)) {
    for (const IrStmtPtr& sub : blk->stmts) CollectStmtWriteSignals(sub.get(), out);
  } else if (const auto* fr = std::get_if<ForIrStmt>(&st->node)) {
    CollectStmtWriteSignals(fr->body.get(), out);
  } else if (const auto* asn = std::get_if<AssignIrStmt>(&st->node)) {
    if (const auto* sl = std::get_if<SignalLval>(&asn->lhs.target); sl && sl->signal.IsValid())
      out.push_back(sl->signal);
    else if (const auto* hl = std::get_if<std::unique_ptr<HvlIndexLval>>(&asn->lhs.target);
             hl && (*hl) && (*hl)->handle_sig.IsValid())
      out.push_back((*hl)->handle_sig);
  }
}
void DedupSignalIds(std::vector<SignalId>& v) {
  std::sort(v.begin(), v.end(), [](SignalId a, SignalId b) { return a.raw < b.raw; });
  v.erase(std::unique(v.begin(), v.end()), v.end());
}
void RebuildGateSwitchMaps(GateSwitchIR& gs) {
  gs.net_meta_by_net.clear(); gs.driver_meta_by_key.clear(); gs.driver_meta_by_proc.clear();
  for (size_t i = 0; i < gs.net_meta.size(); ++i)
    if (gs.net_meta[i].net.IsValid()) gs.net_meta_by_net[gs.net_meta[i].net.raw] = i;
  for (size_t i = 0; i < gs.driver_meta.size(); ++i) {
    const auto& dm = gs.driver_meta[i];
    if (dm.net.IsValid() && dm.driver.IsValid()) gs.driver_meta_by_key[GateSwitchIR::MakeDriverKey(dm.net, dm.driver)] = i;
    if (dm.proc.IsValid()) gs.driver_meta_by_proc[dm.proc.raw] = i;
  }
}
[[nodiscard]] uint32_t MapSubprogramId(uint32_t id, const IdRelocationTable& reloc) noexcept {
  const auto it = reloc.subprogram_overrides.find(id);
  return (it != reloc.subprogram_overrides.end()) ? it->second : (id + reloc.subprogram_offset);
}
void MergeNet(const SimNet& p_net, SimNet& dst_net, uint32_t file_off, IdRelocationTable& reloc) {
  const auto drv_base = static_cast<uint32_t>(dst_net.drivers.size());
  dst_net.kind = MergeNetKind(dst_net.kind, p_net.kind);
  if (!dst_net.resolution_fn && p_net.resolution_fn) dst_net.resolution_fn = MapSubprogramId(*p_net.resolution_fn, reloc);
  for (NetDriverSlot d : p_net.drivers) {
    if (d.id.IsValid()) d.id = DriverId(drv_base + d.id.raw);
    if (d.loc.file != 0u) d.loc.file += file_off;
    if (d.loc.expansion_file != 0u) d.loc.expansion_file += file_off;
    dst_net.drivers.push_back(d);
  }
  reloc.net_driver_overrides[p_net.id.raw] = {dst_net.id, DriverId(drv_base)};
  reloc.net_overrides[p_net.id.raw] = dst_net.id;
}

}  // namespace

Result<LinkSplitResult> LinkPrimaryAndOverlay(const SimDesign& primary_dut, SimDesign&& tb_overlay,
                                              const LinkSplitOptions& opts) {
  if (opts.primary_top_module.empty())
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "primary_top_module is empty"));
  std::vector<ScopeId> stub_roots;
  for (const SimScope& sc : tb_overlay.scopes)
    if (sc.module_name == opts.primary_top_module) stub_roots.push_back(sc.id);
  if (stub_roots.empty())
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       fmt::format("no stub instance of primary top module '{}' found in overlay", opts.primary_top_module)));
  ScopeId primary_root_id = ScopeId::Invalid();
  for (const SimScope& sc : primary_dut.scopes) {
    if (sc.module_name != opts.primary_top_module) continue;
    if (!sc.parent.IsValid()) { primary_root_id = sc.id; break; }
    if (!primary_root_id.IsValid()) primary_root_id = sc.id;
  }
  if (!primary_root_id.IsValid())
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       fmt::format("primary snapshot has no scope for top module '{}'", opts.primary_top_module)));

  // Validate stub parameter values against primary root localparams and/or resolved metadata.
  const auto& lps = primary_dut.scopes[primary_root_id.Index()].localparams;
  if (!lps.empty() || !opts.primary_resolved_params.empty()) {
    std::unordered_map<std::string_view, const Logic4*> prim_lps;
    for (const auto& [k, v] : lps) prim_lps.emplace(k, &v);
    for (ScopeId sr : stub_roots) {
      for (const auto& [k, v] : tb_overlay.scopes[sr.Index()].localparams) {
        if (const auto it = prim_lps.find(k); it != prim_lps.end()) {
          if (*it->second != v)
            return ElabErr(fmt::format("parameter '{}' mismatch between stub '{}' and primary '{}'", k,
                                       tb_overlay.scopes[sr.Index()].full_path, opts.primary_top_module));
        } else if (const auto oit = opts.primary_resolved_params.find(k);
                   oit != opts.primary_resolved_params.end() && !ParamTextMatches(oit->second, v)) {
          return ElabErr(fmt::format("parameter '{}' mismatch between stub '{}' and primary '{}'", k,
                                     tb_overlay.scopes[sr.Index()].full_path, opts.primary_top_module));
        }
      }
    }
  }

  LinkSplitResult res;
  SimDesign merged = std::move(tb_overlay);
  SimDesign primary_base = CloneSimDesign(primary_dut);

  // 1. Timescale alignment & instance scope discovery.
  StampMissingTimescales(primary_base); StampMissingTimescales(merged);
  const int32_t finest_prec = std::min(primary_base.timescale.precision_exp, merged.timescale.precision_exp);
  SVPP_RETURN_IF_ERROR(RescaleDesignTimescale(primary_base, finest_prec));
  SVPP_RETURN_IF_ERROR(RescaleDesignTimescale(merged, finest_prec));
  merged.RebuildPathIndices();

  const std::string prim_root_path = primary_base.scopes[primary_root_id.Index()].full_path;
  std::unordered_set<uint32_t> inst_scopes{primary_root_id.raw};
  for (std::queue<ScopeId> q({primary_root_id}); !q.empty(); q.pop())
    for (ScopeId ch : primary_base.scopes[q.front().Index()].children)
      if (ch.IsValid() && ch.Index() < primary_base.scopes.size() && inst_scopes.insert(ch.raw).second) q.push(ch);

  // 2. Global / package deduplication & `$unit` isolation (once across all instances).
  IdRelocationTable global_reloc;
  global_reloc.file_offset = static_cast<uint32_t>(merged.files.size());
  for (SourceFileInfo f : primary_base.files) { if (f.id != 0u) f.id += global_reloc.file_offset; merged.files.push_back(std::move(f)); }
  std::unordered_set<uint32_t> unit_scopes, global_sigs, deduped_pkg_sigs, global_arrs, deduped_pkg_arrs, global_nets;
  std::unordered_set<uint32_t> global_subs, deduped_subs, global_cgs, global_procs, deduped_classes;
  SimDesign gstage;
  std::unordered_map<std::string_view, uint32_t> tb_enums, tb_subs;
  for (const auto& e : merged.enums) if (!e.name.empty()) tb_enums.emplace(e.name, e.id);
  for (const auto& s : merged.subprograms) if (!s.full_path.empty()) tb_subs.emplace(s.full_path, s.id);

  for (const SimScope& sc : primary_base.scopes) {
    if (inst_scopes.contains(sc.id.raw)) continue;
    const bool is_unit_sc = IsUnitScopePath(sc.full_path);
    if (is_unit_sc) unit_scopes.insert(sc.id.raw);
    if (!is_unit_sc) {
      if (const auto ex = merged.FindScope(sc.full_path)) { global_reloc.scope_overrides[sc.id.raw] = *ex; continue; }
    }
    global_reloc.scope_overrides[sc.id.raw] = ScopeId(static_cast<uint32_t>(merged.scopes.size()));
    merged.scopes.emplace_back();
    SimScope copy = sc;
    if (is_unit_sc) {
      copy.full_path = RenameUnitScopePath(sc.full_path);
      if (copy.name == "$unit") copy.name = "$unit_primary";
      else if (copy.name.starts_with("__svpp_sfcu_unit_")) copy.name = RenameUnitPrimary(copy.name);
    }
    gstage.scopes.push_back(std::move(copy));
  }
  for (const SimEnumDef& e : primary_base.enums) {
    const auto it = (!e.name.empty()) ? tb_enums.find(e.name) : tb_enums.end();
    if (it != tb_enums.end() && merged.enums[it->second].width == e.width &&
        merged.enums[it->second].is_signed == e.is_signed && merged.enums[it->second].members == e.members) {
      global_reloc.enum_overrides[e.id] = it->second; ++res.deduped_pkg_syms;
    } else {
      const auto nid = static_cast<uint32_t>(merged.enums.size());
      global_reloc.enum_overrides[e.id] = nid; SimEnumDef copy = e; copy.id = nid; merged.enums.push_back(std::move(copy));
    }
  }
  for (const SimSignal& s : primary_base.signals) {
    const bool is_unit_sig = IsUnitPath(s.full_path) || (s.scope.IsValid() && unit_scopes.contains(s.scope.raw));
    if (!IsPkgPath(s.full_path) && !is_unit_sig && s.scope.IsValid() && inst_scopes.contains(s.scope.raw)) continue;
    global_sigs.insert(s.id.raw);
    if (IsPkgPath(s.full_path)) {
      if (const auto tb_sid = merged.FindSignal(s.full_path)) {
        const SimSignal& ts = merged.signals[tb_sid->Index()];
        if (s.width != ts.width || s.is_signed != ts.is_signed || s.four_state != ts.four_state || s.hvl_kind != ts.hvl_kind)
          return ElabErr(fmt::format("incompatible package signal '{}' between primary and overlay", s.full_path));
        global_reloc.signal_overrides[s.id.raw] = *tb_sid; deduped_pkg_sigs.insert(s.id.raw); ++res.deduped_pkg_syms; continue;
      }
    }
    global_reloc.signal_overrides[s.id.raw] = SignalId(static_cast<uint32_t>(merged.signals.size()));
    merged.signals.emplace_back(); SimSignal copy = s;
    if (is_unit_sig) copy.full_path = RenameUnitItem(copy.full_path);
    gstage.signals.push_back(std::move(copy));
    if (const auto it = primary_base.signal_packed_dims.find(s.id.raw); it != primary_base.signal_packed_dims.end())
      gstage.signal_packed_dims.emplace(s.id.raw, it->second);
    if (const auto it = primary_base.signal_unpacked_dims.find(s.id.raw); it != primary_base.signal_unpacked_dims.end())
      gstage.signal_unpacked_dims.emplace(s.id.raw, it->second);
  }
  for (const SimArray& a : primary_base.arrays) {
    const bool is_unit_arr = IsUnitPath(a.full_path) || (a.scope.IsValid() && unit_scopes.contains(a.scope.raw));
    if (!IsPkgPath(a.full_path) && !is_unit_arr && a.scope.IsValid() && inst_scopes.contains(a.scope.raw)) continue;
    global_arrs.insert(a.id.raw);
    if (IsPkgPath(a.full_path)) {
      if (const auto tb_aid = merged.FindArray(a.full_path)) {
        const SimArray& ta = merged.arrays[tb_aid->Index()];
        if (a.elem_width != ta.elem_width || a.elem_signed != ta.elem_signed ||
            a.elem_four_state != ta.elem_four_state || a.net_kind != ta.net_kind ||
            a.elem_is_real != ta.elem_is_real || a.hvl_elem_kind != ta.hvl_elem_kind ||
            a.total_elems != ta.total_elems || !SameArrayDims(a.dims, ta.dims))
          return ElabErr(fmt::format("incompatible package array '{}' between primary and overlay", a.full_path));
        global_reloc.array_overrides[a.id.raw] = *tb_aid; deduped_pkg_arrs.insert(a.id.raw); ++res.deduped_pkg_syms; continue;
      }
    }
    global_reloc.array_overrides[a.id.raw] = ArrayId(static_cast<uint32_t>(merged.arrays.size()));
    merged.arrays.emplace_back(); SimArray copy = a;
    if (is_unit_arr) copy.full_path = RenameUnitItem(copy.full_path);
    gstage.arrays.push_back(std::move(copy));
  }
  for (const SimNet& net : primary_base.nets) {
    if (!net.signal.IsValid() || !global_sigs.contains(net.signal.raw)) continue;
    global_nets.insert(net.id.raw);
    if (deduped_pkg_sigs.contains(net.signal.raw)) {
      if (const NetId bn = merged.signals[global_reloc.signal_overrides[net.signal.raw].Index()].backing_net; bn.IsValid())
        global_reloc.net_overrides[net.id.raw] = bn;
    } else {
      global_reloc.net_overrides[net.id.raw] = NetId(static_cast<uint32_t>(merged.nets.size()));
      merged.nets.emplace_back(); gstage.nets.push_back(net);
    }
  }
  std::unordered_map<uint32_t, std::vector<std::string>> prim_class_keys;
  for (const auto& [k, cid] : primary_base.class_by_name) prim_class_keys[cid.raw].push_back(k);
  for (const SimClassDef& c : primary_base.classes) {
    bool is_unit_cls = IsUnitPath(c.name);
    std::string pkg_key = IsPkgPath(c.name) ? c.name : std::string{};
    if (const auto kit = prim_class_keys.find(c.id.raw); kit != prim_class_keys.end()) {
      for (const std::string& k : kit->second) {
        if (IsUnitPath(k)) is_unit_cls = true;
        else if (pkg_key.empty() && IsPkgPath(k)) pkg_key = k;
      }
    }
    if (!is_unit_cls && !pkg_key.empty()) {
      if (const auto it = merged.class_by_name.find(pkg_key); it != merged.class_by_name.end()) {
        global_reloc.class_overrides[c.id.raw] = it->second; deduped_classes.insert(c.id.raw); ++res.deduped_pkg_syms; continue;
      }
    }
    const auto nid = ClassId(static_cast<uint32_t>(merged.classes.size()));
    global_reloc.class_overrides[c.id.raw] = nid; merged.classes.emplace_back();
    SimClassDef copy = c;
    if (is_unit_cls) copy.name = RenameUnitItem(copy.name);
    if (!is_unit_cls && !pkg_key.empty()) merged.class_by_name.try_emplace(pkg_key, nid);
    if (is_unit_cls) {
      merged.class_by_name.try_emplace(copy.name, nid);
      if (const auto kit = prim_class_keys.find(c.id.raw); kit != prim_class_keys.end()) {
        for (const std::string& k : kit->second) {
          if (IsUnitPath(k)) merged.class_by_name.try_emplace(RenameUnitItem(k), nid);
        }
      }
    } else {
      merged.class_by_name.try_emplace(copy.name, nid);
    }
    gstage.classes.push_back(std::move(copy));
  }
  for (const auto& cc : primary_base.constraint_classes)
    if (!deduped_classes.contains(cc.class_id.raw)) gstage.constraint_classes.push_back(cc);
  for (const SimCovergroup& cg : primary_base.covergroups) {
    if (cg.owner_scope.IsValid() && inst_scopes.contains(cg.owner_scope.raw)) continue;
    global_cgs.insert(cg.id);
    if (cg.owner_class.IsValid()) {
      if (deduped_classes.contains(cg.owner_class.raw)) {
        const ClassId target_cls = global_reloc.class_overrides[cg.owner_class.raw];
        const auto tit = std::ranges::find_if(merged.covergroups, [&](const SimCovergroup& cur) {
          return cur.owner_class == target_cls && cur.name == cg.name;
        });
        if (tit != merged.covergroups.end()) {
          global_reloc.covergroup_overrides[cg.id] = tit->id; ++res.deduped_pkg_syms; continue;
        }
      }
      const auto nid = static_cast<uint32_t>(merged.covergroups.size());
      global_reloc.covergroup_overrides[cg.id] = nid; merged.covergroups.emplace_back();
      SimCovergroup copy = CloneSimCovergroup(cg);
      merged.covergroup_by_name.try_emplace(copy.name, nid); gstage.covergroups.push_back(std::move(copy));
      continue;
    }
    const bool is_unit_cg = IsUnitPath(cg.name) || (cg.owner_scope.IsValid() && unit_scopes.contains(cg.owner_scope.raw));
    if (!is_unit_cg && IsPkgPath(cg.name)) {
      if (const auto it = merged.covergroup_by_name.find(cg.name); it != merged.covergroup_by_name.end()) {
        global_reloc.covergroup_overrides[cg.id] = it->second; ++res.deduped_pkg_syms; continue;
      }
    }
    const auto nid = static_cast<uint32_t>(merged.covergroups.size());
    global_reloc.covergroup_overrides[cg.id] = nid; merged.covergroups.emplace_back();
    SimCovergroup copy = CloneSimCovergroup(cg);
    if (is_unit_cg || !IsPkgPath(cg.name)) {
      copy.name = RenameUnitItem(copy.name);
      copy.spec.name = copy.name;
    }
    merged.covergroup_by_name.try_emplace(copy.name, nid); gstage.covergroups.push_back(std::move(copy));
  }
  for (const SimSubprogram& sub : primary_base.subprograms) {
    const bool is_unit_sub = IsUnitPath(sub.full_path) || (sub.owner_scope.IsValid() && unit_scopes.contains(sub.owner_scope.raw));
    if (!IsPkgPath(sub.full_path) && !is_unit_sub && sub.owner_scope.IsValid() && inst_scopes.contains(sub.owner_scope.raw)) continue;
    global_subs.insert(sub.id);
    if (!is_unit_sub) {
      if (const auto it = tb_subs.find(sub.full_path); it != tb_subs.end()) {
        global_reloc.subprogram_overrides[sub.id] = it->second; deduped_subs.insert(sub.id); ++res.deduped_pkg_syms; continue;
      }
    }
    global_reloc.subprogram_overrides[sub.id] = static_cast<uint32_t>(merged.subprograms.size());
    merged.subprograms.emplace_back(); SimSubprogram copy = CloneSimSubprogram(sub);
    if (is_unit_sub) copy.full_path = RenameUnitItem(copy.full_path);
    gstage.subprograms.push_back(std::move(copy));
  }
  for (const SimDpiExport& ex : primary_base.dpi_exports) {
    if (!global_subs.contains(ex.subprogram_id)) continue;
    const bool dup_in_tb = deduped_subs.contains(ex.subprogram_id) &&
                           std::ranges::any_of(merged.dpi_exports, [&](const SimDpiExport& cur) {
                             return cur.c_name == ex.c_name && cur.sv_name == ex.sv_name;
                           });
    if (!dup_in_tb) gstage.dpi_exports.push_back(ex);
  }
  for (uint32_t i = 0; i < static_cast<uint32_t>(primary_base.gls.udp_defs.size()); ++i) {
    const UdpDefIR& u = primary_base.gls.udp_defs[i];
    if (const auto it = merged.gls.udp_def_by_name.find(u.name); it != merged.gls.udp_def_by_name.end()) {
      global_reloc.udp_def_overrides[i] = it->second; ++res.deduped_pkg_syms;
    } else {
      const auto nid = static_cast<uint32_t>(merged.gls.udp_defs.size());
      global_reloc.udp_def_overrides[i] = nid; merged.gls.udp_def_by_name.emplace(u.name, nid); merged.gls.udp_defs.push_back(u);
    }
  }
  global_reloc.template_offset = static_cast<uint32_t>(merged.process_templates.size());
  for (ProcessTemplate& t : primary_base.process_templates) { merged.process_templates.emplace_back(); gstage.process_templates.push_back(std::move(t)); }
  primary_base.process_templates.clear();
  for (SimProcess& p : primary_base.processes) {
    if (p.is_var_init && p.body != nullptr) {
      if (StmtTargetsOnly(p.body.get(), deduped_pkg_sigs, deduped_pkg_arrs)) {
        global_procs.insert(p.id.raw); continue;
      }
      if (auto* blk = std::get_if<BlockIrStmt>(&p.body->node)) {
        std::vector<IrStmtPtr> glob_stmts, inst_stmts;
        for (IrStmtPtr& st : blk->stmts) {
          if (StmtTargetsOnly(st.get(), deduped_pkg_sigs, deduped_pkg_arrs)) continue;
          if (StmtTargetsOnly(st.get(), global_sigs, global_arrs)) glob_stmts.push_back(std::move(st));
          else inst_stmts.push_back(std::move(st));
        }
        if (!glob_stmts.empty()) {
          SimProcess gp = CloneSimProcess(p);
          gp.body = std::make_unique<IrStmt>(IrStmt{BlockIrStmt{blk->label, std::move(glob_stmts), blk->auto_local_slots}, p.body->loc});
          gp.write_signals.clear(); CollectStmtWriteSignals(gp.body.get(), gp.write_signals); DedupSignalIds(gp.write_signals);
          std::erase_if(gp.read_signals, [&](SignalId s) { return !global_sigs.contains(s.raw); });
          std::erase_if(gp.read_arrays, [&](ArrayId a) { return !global_arrs.contains(a.raw); });
          if (gp.scope.IsValid() && inst_scopes.contains(gp.scope.raw)) gp.scope = ScopeId::Invalid();
          gstage.processes.push_back(std::move(gp));
        }
        if (inst_stmts.empty()) { global_procs.insert(p.id.raw); continue; }
        blk->stmts = std::move(inst_stmts);
        p.write_signals.clear(); CollectStmtWriteSignals(p.body.get(), p.write_signals); DedupSignalIds(p.write_signals);
      } else if (StmtTargetsOnly(p.body.get(), global_sigs, global_arrs)) {
        SimProcess gp = CloneSimProcess(p);
        std::erase_if(gp.read_signals, [&](SignalId s) { return !global_sigs.contains(s.raw); });
        std::erase_if(gp.read_arrays, [&](ArrayId a) { return !global_arrs.contains(a.raw); });
        if (gp.scope.IsValid() && inst_scopes.contains(gp.scope.raw)) gp.scope = ScopeId::Invalid();
        global_procs.insert(p.id.raw); gstage.processes.push_back(std::move(gp)); continue;
      }
    }
    if (!p.scope.IsValid() || !inst_scopes.contains(p.scope.raw)) {
      global_procs.insert(p.id.raw); gstage.processes.push_back(CloneSimProcess(p));
    }
  }

  RemapSimDesignIds(gstage, global_reloc);
  SpliceStrong(merged.scopes, gstage.scopes); SpliceStrong(merged.signals, gstage.signals); SpliceStrong(merged.arrays, gstage.arrays);
  SpliceStrong(merged.nets, gstage.nets); SpliceStrong(merged.classes, gstage.classes); SpliceStrong(merged.process_templates, gstage.process_templates);
  SpliceU32(merged.covergroups, gstage.covergroups); SpliceU32(merged.subprograms, gstage.subprograms);
  AppendMove(merged.dpi_exports, gstage.dpi_exports); AppendMove(merged.constraint_classes, gstage.constraint_classes);
  for (auto& [k, v] : gstage.signal_packed_dims) merged.signal_packed_dims.emplace(k, std::move(v));
  for (auto& [k, v] : gstage.signal_unpacked_dims) merged.signal_unpacked_dims.emplace(k, std::move(v));
  for (auto& p : gstage.processes) { p.id = ProcessId(static_cast<uint32_t>(merged.processes.size())); merged.processes.push_back(std::move(p)); }

  // Relative-path tables over Primary's instance subtree & TB alias net pre-allocation.
  std::unordered_map<std::string, ScopeId> prim_scope_by_rel;
  std::unordered_map<std::string, SignalId> prim_sig_by_rel;
  std::unordered_map<std::string, ArrayId> prim_arr_by_rel;
  std::unordered_map<std::string, uint32_t> prim_cb_by_key;
  for (const auto& sc : primary_base.scopes) if (inst_scopes.contains(sc.id.raw)) if (const auto r = RelPath(sc.full_path, prim_root_path)) prim_scope_by_rel.emplace(std::string(*r), sc.id);
  for (const auto& s : primary_base.signals) if (!global_sigs.contains(s.id.raw)) if (const auto r = RelPath(s.full_path, prim_root_path)) prim_sig_by_rel.emplace(std::string(*r), s.id);
  for (const auto& al : primary_base.signal_aliases) if (const auto r = RelPath(al.full_path, prim_root_path)) prim_sig_by_rel.try_emplace(std::string(*r), al.target);
  for (const auto& a : primary_base.arrays) if (!global_arrs.contains(a.id.raw)) if (const auto r = RelPath(a.full_path, prim_root_path)) prim_arr_by_rel.emplace(std::string(*r), a.id);
  for (uint32_t i = 0; i < static_cast<uint32_t>(primary_base.clockings.size()); ++i) {
    const auto& cb = primary_base.clockings[i];
    if (cb.owner_scope.IsValid() && inst_scopes.contains(cb.owner_scope.raw))
      if (const auto r = RelPath(primary_base.scopes[cb.owner_scope.Index()].full_path, prim_root_path)) prim_cb_by_key.emplace(std::string(*r) + ":" + cb.name, i);
  }
  for (ScopeId sr : stub_roots) {
    const std::string mpath = merged.scopes[sr.Index()].full_path;
    for (const SimSignalAlias& al : merged.signal_aliases) {
      const auto r = RelPath(al.full_path, mpath);
      if (!r || !al.target.IsValid() || al.target.Index() >= merged.signals.size()) continue;
      const auto pit = prim_sig_by_rel.find(std::string(*r));
      if (pit == prim_sig_by_rel.end()) continue;
      const SimSignal& psig = primary_base.signals[pit->second.Index()];
      SimSignal& tsig = merged.signals[al.target.Index()];
      if (psig.backing_net.IsValid() && !tsig.backing_net.IsValid()) {
        const auto nid = NetId(static_cast<uint32_t>(merged.nets.size()));
        merged.nets.push_back(SimNet{nid, tsig.id, primary_base.nets[psig.backing_net.Index()].kind, tsig.width, tsig.is_real, std::nullopt, {}});
        tsig.backing_net = nid;
      }
    }
  }

  // 3. Per-instance planning, boundary matching, and cloning.
  const auto pre_scope = static_cast<uint32_t>(merged.scopes.size()), pre_sig = static_cast<uint32_t>(merged.signals.size());
  const auto pre_arr = static_cast<uint32_t>(merged.arrays.size()), pre_net = static_cast<uint32_t>(merged.nets.size());
  const auto pre_sub = static_cast<uint32_t>(merged.subprograms.size()), pre_cg = static_cast<uint32_t>(merged.covergroups.size());
  uint32_t next_scope = pre_scope, next_sig = pre_sig, next_arr = pre_arr, next_net = pre_net, next_sub = pre_sub, next_cg = pre_cg;
  auto next_alias = static_cast<uint32_t>(merged.signal_aliases.size()), next_cb = static_cast<uint32_t>(merged.clockings.size());
  auto next_assert = static_cast<uint32_t>(merged.assertions.size()), next_proc = static_cast<uint32_t>(merged.processes.size());

  IdRelocationTable tb_reloc;
  std::unordered_set<uint32_t> dead_scopes, dead_sigs, dead_arrs;
  struct MountedInstance {
    SimDesign design;
    ScopeId mounted_root = ScopeId::Invalid(), stub_parent = ScopeId::Invalid();
    std::string stub_name;
    std::unordered_set<uint32_t> absorbed_sigs, merged_nets;
    std::vector<std::pair<ScopeId, ScopeId>> reparent_children;
    std::vector<std::pair<ScopeId, uint32_t>> attach_aliases;
    std::vector<std::pair<SignalId, NetId>> adopt_stub_nets;
  };
  std::vector<MountedInstance> mounted_insts;
  mounted_insts.reserve(stub_roots.size());

  for (size_t idx = 0; idx < stub_roots.size(); ++idx) {
    const ScopeId stub_root = stub_roots[idx];
    const std::string mount_path = merged.scopes[stub_root.Index()].full_path;
    MountedInstance mi;
    mi.stub_parent = merged.scopes[stub_root.Index()].parent; mi.stub_name = merged.scopes[stub_root.Index()].name;
    IdRelocationTable inst_reloc = global_reloc;
    inst_reloc.old_root_prefix = prim_root_path; inst_reloc.new_root_prefix = mount_path;
    inst_reloc.alias_offset = next_alias; inst_reloc.clocking_offset = next_cb; inst_reloc.assertion_offset = next_assert;

    // Pre-allocate instance-local subprograms & arrays so MergeNet and stub matching see resolved IDs.
    for (const SimSubprogram& sub : primary_base.subprograms)
      if (!global_subs.contains(sub.id)) inst_reloc.subprogram_overrides[sub.id] = next_sub++;
    for (const SimArray& a : primary_base.arrays)
      if (!global_arrs.contains(a.id.raw)) inst_reloc.array_overrides[a.id.raw] = ArrayId(next_arr++);
    for (const SimScope& sc : primary_base.scopes) {
      if (!inst_scopes.contains(sc.id.raw)) continue;
      const auto nid = ScopeId(next_scope++); inst_reloc.scope_overrides[sc.id.raw] = nid;
      if (sc.id == primary_root_id) mi.mounted_root = nid;
    }

    std::unordered_map<uint32_t, ScopeId> matched_stub;
    for (std::queue<ScopeId> q({stub_root}); !q.empty(); q.pop()) {
      const ScopeId ssc = q.front(); const SimScope& sc = merged.scopes[ssc.Index()];
      const auto r = RelPath(sc.full_path, mount_path);
      if (!r) continue;
      const auto pit = prim_scope_by_rel.find(std::string(*r));
      if (pit == prim_scope_by_rel.end()) continue;
      const ScopeId msc = inst_reloc.scope_overrides[pit->second.raw];
      matched_stub[ssc.raw] = msc; tb_reloc.scope_overrides[ssc.raw] = msc; dead_scopes.insert(ssc.raw);
      for (ScopeId ch : sc.children) {
        if (!ch.IsValid() || ch.Index() >= merged.scopes.size()) continue;
        const auto cr = RelPath(merged.scopes[ch.Index()].full_path, mount_path);
        if (cr && prim_scope_by_rel.contains(std::string(*cr))) q.push(ch);
        else mi.reparent_children.emplace_back(msc, ch);
      }
    }

    std::unordered_set<uint32_t> bound_prim_sigs;
    for (const auto& [ssc, msc] : matched_stub) {
      for (const uint32_t aidx : merged.scopes[ssc].signal_aliases) {
        if (aidx >= merged.signal_aliases.size()) continue;
        const SimSignalAlias& al = merged.signal_aliases[aidx];
        const auto r = RelPath(al.full_path, mount_path);
        if (!r || !al.target.IsValid()) continue;
        const auto pit = prim_sig_by_rel.find(std::string(*r));
        if (pit == prim_sig_by_rel.end() || global_sigs.contains(pit->second.raw)) continue;
        const SignalId p_sid = pit->second;
        bound_prim_sigs.insert(p_sid.raw);
        if (mi.absorbed_sigs.contains(p_sid.raw)) continue;
        const SimSignal& p_sig = primary_base.signals[p_sid.Index()], &tb_tgt = merged.signals[al.target.Index()];
        inst_reloc.signal_overrides[p_sid.raw] = al.target;
        mi.absorbed_sigs.insert(p_sid.raw); mi.attach_aliases.emplace_back(msc, aidx); ++res.remapped_signals;
        if (p_sig.backing_net.IsValid() && tb_tgt.backing_net.IsValid()) {
          MergeNet(primary_base.nets[p_sig.backing_net.Index()], merged.nets[tb_tgt.backing_net.Index()], global_reloc.file_offset, inst_reloc);
          mi.merged_nets.insert(p_sig.backing_net.raw); ++res.merged_inout_nets;
        }
      }
    }
    for (const SimSignal& s : primary_base.signals)
      if (!global_sigs.contains(s.id.raw) && !mi.absorbed_sigs.contains(s.id.raw)) inst_reloc.signal_overrides[s.id.raw] = SignalId(next_sig++);
    for (const auto& [ssc, msc] : matched_stub) {
      (void)msc; const SimScope& sc = merged.scopes[ssc];
      for (const SignalId stub_sid : sc.signals) {
        if (!stub_sid.IsValid() || stub_sid.Index() >= merged.signals.size()) continue;
        const SimSignal& stub_sig = merged.signals[stub_sid.Index()];
        const auto r = RelPath(stub_sig.full_path, mount_path);
        if (!r) continue;
        const auto pit = prim_sig_by_rel.find(std::string(*r));
        if (pit == prim_sig_by_rel.end()) continue;
        const SignalId p_sid = pit->second; bound_prim_sigs.insert(p_sid.raw);
        const SignalId real_sid = inst_reloc.signal_overrides.at(p_sid.raw);
        tb_reloc.signal_overrides[stub_sid.raw] = real_sid; dead_sigs.insert(stub_sid.raw); ++res.remapped_signals;
        const SimSignal& p_sig = primary_base.signals[p_sid.Index()];
        if (stub_sig.backing_net.IsValid()) {
          if (p_sig.backing_net.IsValid() && !mi.merged_nets.contains(p_sig.backing_net.raw)) {
            MergeNet(primary_base.nets[p_sig.backing_net.Index()], merged.nets[stub_sig.backing_net.Index()], global_reloc.file_offset, inst_reloc);
            mi.merged_nets.insert(p_sig.backing_net.raw); ++res.merged_inout_nets;
          } else if (!p_sig.backing_net.IsValid()) mi.adopt_stub_nets.emplace_back(real_sid, stub_sig.backing_net);
        }
      }
      for (const ArrayId stub_aid : sc.arrays) {
        if (!stub_aid.IsValid() || stub_aid.Index() >= merged.arrays.size()) continue;
        if (const auto r = RelPath(merged.arrays[stub_aid.Index()].full_path, mount_path))
          if (const auto pit = prim_arr_by_rel.find(std::string(*r)); pit != prim_arr_by_rel.end()) {
            tb_reloc.array_overrides[stub_aid.raw] = inst_reloc.array_overrides.at(pit->second.raw); dead_arrs.insert(stub_aid.raw);
          }
      }
    }

    // Fail closed if any primary top-level port could not be bound to the stub boundary.
    for (const SimSignal& s : primary_base.signals) {
      if (s.scope == primary_root_id && s.is_port && !bound_prim_sigs.contains(s.id.raw)) {
        return ElabErr(fmt::format("primary top-level port '{}' on instance '{}' could not be bound to stub boundary",
                                   s.name, mount_path));
      }
    }

    for (uint32_t i = 0; i < static_cast<uint32_t>(merged.clockings.size()); ++i) {
      const auto& cb = merged.clockings[i];
      if (!cb.owner_scope.IsValid() || !matched_stub.contains(cb.owner_scope.raw)) continue;
      if (const auto r = RelPath(merged.scopes[cb.owner_scope.Index()].full_path, mount_path))
        if (const auto pit = prim_cb_by_key.find(std::string(*r) + ":" + cb.name); pit != prim_cb_by_key.end())
          tb_reloc.clocking_overrides[i] = pit->second + next_cb;
    }
    for (const SimNet& n : primary_base.nets)
      if (!global_nets.contains(n.id.raw) && !mi.merged_nets.contains(n.id.raw)) inst_reloc.net_overrides[n.id.raw] = NetId(next_net++);
    for (const SimCovergroup& cg : primary_base.covergroups)
      if (!global_cgs.contains(cg.id)) inst_reloc.covergroup_overrides[cg.id] = next_cg++;
    next_alias += static_cast<uint32_t>(primary_base.signal_aliases.size());
    next_cb += static_cast<uint32_t>(primary_base.clockings.size());
    next_assert += static_cast<uint32_t>(primary_base.assertions.size());

    mi.design = (idx + 1u == stub_roots.size()) ? std::move(primary_base) : CloneSimDesign(primary_base);
    std::erase_if(mi.design.dpi_exports, [&](const SimDpiExport& ex) { return global_subs.contains(ex.subprogram_id); });

    std::vector<SimProcess> inst_procs; std::unordered_map<uint32_t, ProcessId> proc_map;
    for (SimProcess& p : mi.design.processes) {
      if (global_procs.contains(p.id.raw)) continue;
      const auto npid = ProcessId(static_cast<uint32_t>(inst_procs.size()));
      proc_map[p.id.raw] = npid; p.id = npid; inst_procs.push_back(std::move(p));
    }
    mi.design.processes = std::move(inst_procs);
    for (auto& dm : mi.design.gate_switch.driver_meta)
      if (dm.proc.IsValid()) { const auto it = proc_map.find(dm.proc.raw); dm.proc = (it != proc_map.end()) ? it->second : ProcessId::Invalid(); }
    inst_reloc.process_offset = next_proc; next_proc += static_cast<uint32_t>(mi.design.processes.size());
    RemapSimDesignIds(mi.design, inst_reloc);
    mounted_insts.push_back(std::move(mi)); ++res.mounted_instances;
  }

  // 4. Remap TB overlay stub references -> mounted Primary IDs & clear dead stub slots.
  RemapSimDesignIds(merged, tb_reloc);
  for (uint32_t sc_raw : dead_scopes) merged.scopes[sc_raw] = SimScope{.id = ScopeId(sc_raw)};
  for (uint32_t sig_raw : dead_sigs) { auto& s = merged.signals[sig_raw]; s.id = SignalId(sig_raw); s.scope = ScopeId::Invalid(); s.full_path.clear(); s.backing_net = NetId::Invalid(); }
  for (uint32_t arr_raw : dead_arrs) { auto& a = merged.arrays[arr_raw]; a.id = ArrayId(arr_raw); a.scope = ScopeId::Invalid(); a.full_path.clear(); }

  // 5. Splice mounted Primary instances into `merged`.
  merged.scopes.resize(next_scope); merged.signals.resize(next_sig); merged.arrays.resize(next_arr);
  merged.nets.resize(next_net); merged.subprograms.resize(next_sub); merged.covergroups.resize(next_cg);
  for (MountedInstance& mi : mounted_insts) {
    std::unordered_set<uint32_t> absorbed_targets;
    for (const auto& [msc, aidx] : mi.attach_aliases) { (void)msc; if (aidx < merged.signal_aliases.size() && merged.signal_aliases[aidx].target.IsValid()) absorbed_targets.insert(merged.signal_aliases[aidx].target.raw); }
    for (SimScope& sc : mi.design.scopes) {
      if (!sc.id.IsValid() || sc.id.raw < pre_scope) continue;
      if (!absorbed_targets.empty()) std::erase_if(sc.signals, [&](SignalId sid) { return absorbed_targets.contains(sid.raw); });
      if (sc.id == mi.mounted_root) { sc.name = mi.stub_name; sc.parent = mi.stub_parent; }
      merged.scopes[sc.id.Index()] = std::move(sc);
    }
    for (const auto& [msc, ch] : mi.reparent_children) merged.scopes[msc.Index()].children.push_back(ch);
    for (const auto& [msc, aidx] : mi.attach_aliases) merged.scopes[msc.Index()].signal_aliases.push_back(aidx);
    std::unordered_set<uint32_t> keep_sigs;
    for (SimSignal& s : mi.design.signals) if (s.id.IsValid() && s.id.raw >= pre_sig) { keep_sigs.insert(s.id.raw); merged.signals[s.id.Index()] = std::move(s); }
    for (const auto& [rsid, snet] : mi.adopt_stub_nets) merged.signals[rsid.Index()].backing_net = snet;
    for (auto& [k, v] : mi.design.signal_packed_dims) if (keep_sigs.contains(k)) merged.signal_packed_dims.emplace(k, std::move(v));
    for (auto& [k, v] : mi.design.signal_unpacked_dims) if (keep_sigs.contains(k)) merged.signal_unpacked_dims.emplace(k, std::move(v));
    for (SimArray& a : mi.design.arrays) if (a.id.IsValid() && a.id.raw >= pre_arr) merged.arrays[a.id.Index()] = std::move(a);
    for (auto& n : mi.design.nets) if (n.id.IsValid() && n.id.raw >= pre_net) merged.nets[n.id.Index()] = std::move(n);
    for (auto& cg : mi.design.covergroups) if (cg.id >= pre_cg) { merged.covergroup_by_name.try_emplace(cg.name, cg.id); merged.covergroups[cg.id] = std::move(cg); }
    for (auto& sub : mi.design.subprograms) if (sub.id >= pre_sub) merged.subprograms[sub.id] = std::move(sub);
    AppendMove(merged.signal_aliases, mi.design.signal_aliases); AppendMove(merged.clockings, mi.design.clockings);
    AppendMove(merged.assertions, mi.design.assertions); AppendMove(merged.dpi_exports, mi.design.dpi_exports);
    AppendMove(merged.processes, mi.design.processes); AppendMove(merged.gls.udp_instances, mi.design.gls.udp_instances);
    AppendMove(merged.gls.specify_paths, mi.design.gls.specify_paths); AppendMove(merged.gls.timing_checks, mi.design.gls.timing_checks);
    AppendMove(merged.gate_switch.switches, mi.design.gate_switch.switches); AppendMove(merged.gate_switch.pulls, mi.design.gate_switch.pulls);
    AppendMove(merged.gate_switch.aliases, mi.design.gate_switch.aliases); AppendMove(merged.gate_switch.array_bridges, mi.design.gate_switch.array_bridges);
    AppendMove(merged.gate_switch.net_meta, mi.design.gate_switch.net_meta); AppendMove(merged.gate_switch.driver_meta, mi.design.gate_switch.driver_meta);
  }

  // 6. Partition `is_var_init` processes ahead of behavioral processes & rebuild indices.
  for (uint32_t i = 0; i < static_cast<uint32_t>(merged.processes.size()); ++i) merged.processes[i].id = ProcessId(i);
  std::stable_partition(merged.processes.begin(), merged.processes.end(), [](const SimProcess& p) { return p.is_var_init; });
  std::vector<ProcessId> old_to_new(merged.processes.size(), ProcessId::Invalid());
  for (uint32_t i = 0; i < static_cast<uint32_t>(merged.processes.size()); ++i) {
    if (const auto old_idx = static_cast<uint32_t>(merged.processes[i].id.Index()); old_idx < old_to_new.size()) old_to_new[old_idx] = ProcessId(i);
    merged.processes[i].id = ProcessId(i);
  }
  for (auto& dm : merged.gate_switch.driver_meta)
    if (dm.proc.IsValid() && dm.proc.Index() < old_to_new.size()) dm.proc = old_to_new[dm.proc.Index()];
  RebuildGateSwitchMaps(merged.gate_switch);
  merged.RebuildPathIndices(); PrecomputeExprTypes(merged);
  res.design = std::move(merged);
  return res;
}

}  // namespace svpp::ir
