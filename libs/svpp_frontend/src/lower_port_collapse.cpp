/**
 * @file lower_port_collapse.cpp
 * @brief Guarded input/output port feedthrough collapsing via `svpp::ir::SimSignalAlias`.
 */
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config_libmap.hpp"
#include "lower_gate_switch_util.hpp"
#include "lower_internal.hpp"
#include "lower_port_conn_util.hpp"

namespace svpp::frontend::detail {

namespace {

template <typename KeyT>
bool MapHasKeyName(const std::unordered_map<KeyT, std::unordered_set<std::string>>& tbl, KeyT key,
                   const std::string& name) noexcept {
  if (key == nullptr) {
    return false;
  }
  const auto it = tbl.find(key);
  return it != tbl.end() && it->second.contains(name);
}

struct UpMemoKey {
  const lang::ElaboratedInstance* inst = nullptr;
  std::string_view pfx;
  bool operator==(const UpMemoKey&) const noexcept = default;
};

struct UpMemoHash {
  size_t operator()(const UpMemoKey& k) const noexcept {
    return std::hash<const void*>{}(k.inst) ^
           (std::hash<std::string_view>{}(k.pfx) * 0x9e3779b97f4a7c15ULL);
  }
};

template <typename MapT, typename KeyT>
void InsertMapByKind(PortCollapseXmrKind kind, MapT& forced_m, MapT& write_m, MapT& clk_m, KeyT key,
                     const std::string& name) {
  if (kind == PortCollapseXmrKind::kForce) {
    forced_m[key].insert(name);
    write_m[key].insert(name);
  } else if (kind == PortCollapseXmrKind::kWrite) {
    write_m[key].insert(name);
  } else {
    clk_m[key].insert(name);
  }
}

bool IsHandleOrInterfaceType(const lang::ResolvedType& rt) noexcept {
  return rt.kind == lang::BaseTypeKind::kVirtualInterface ||
         (rt.kind == lang::BaseTypeKind::kNamed && rt.struct_fields.empty());
}

void SplitDotTokens(std::string_view sv, std::vector<std::string_view>& out) {
  out.clear();
  while (!sv.empty()) {
    const size_t dot = sv.find('.');
    if (dot == std::string_view::npos) {
      out.push_back(sv);
      break;
    }
    out.push_back(sv.substr(0u, dot));
    sv.remove_prefix(dot + 1u);
  }
}

bool SegmentMatchesToken(const RecordedXmrSegment& seg, std::string_view tok) noexcept {
  if (!seg.index.has_value() && !seg.has_dynamic_index) {
    return tok == seg.name;
  }
  if (!tok.starts_with(seg.name) || tok.size() < seg.name.size() + 3u ||
      tok[seg.name.size()] != '[' || tok.back() != ']') {
    return false;
  }
  if (!seg.index.has_value()) {
    return true;
  }
  const std::string_view inner =
      tok.substr(seg.name.size() + 1u, tok.size() - seg.name.size() - 2u);
  int64_t parsed = 0;
  const auto [ptr, ec] = std::from_chars(inner.data(), inner.data() + inner.size(), parsed);
  return ec == std::errc{} && ptr == inner.data() + inner.size() && parsed == *seg.index;
}

RecordedXmrSegment ParseConcreteToken(std::string_view tok) {
  const size_t lb = tok.find('[');
  if (lb == std::string_view::npos || tok.back() != ']') {
    return RecordedXmrSegment{.name = std::string(tok)};
  }
  RecordedXmrSegment seg{.name = std::string(tok.substr(0u, lb))};
  const std::string_view inner = tok.substr(lb + 1u, tok.size() - lb - 2u);
  int64_t v = 0;
  const auto [ptr, ec] = std::from_chars(inner.data(), inner.data() + inner.size(), v);
  if (ec == std::errc{} && ptr == inner.data() + inner.size()) {
    seg.index = v;
  } else {
    seg.has_dynamic_index = true;
  }
  return seg;
}

bool MatchesScopeSeg(const lang::ElaboratedInstance& inst, const RecordedXmrSegment& seg) noexcept {
  if (seg.index.has_value() || seg.has_dynamic_index) {
    return SegmentMatchesToken(seg, inst.inst_name);
  }
  if (inst.inst_name == seg.name || inst.module_name == seg.name ||
      StripLibMangle(inst.module_name) == seg.name) {
    return true;
  }
  if (const size_t dot = inst.inst_name.rfind('.'); dot != std::string::npos) {
    return std::string_view(inst.inst_name).substr(dot + 1u) == seg.name;
  }
  return false;
}

template <typename EmitFn>
bool MatchSignalsOnInstance(const lang::ElaboratedInstance& inst,
                            std::span<const RecordedXmrSegment> rem, bool allow_gen_suffix,
                            bool& saw_handle_access, EmitFn&& emit) {
  if (rem.empty()) {
    return false;
  }
  bool matched = false;
  std::vector<std::string_view> s_toks;
  auto check_list = [&](const std::vector<lang::ElaboratedSignal>& sigs) {
    for (const lang::ElaboratedSignal& esig : sigs) {
      SplitDotTokens(esig.name, s_toks);
      const size_t m = s_toks.size();
      if (m == 0u) {
        continue;
      }
      auto try_match = [&](size_t tok_start) -> bool {
        const size_t len = m - tok_start;
        if (rem.size() < len) {
          return false;
        }
        for (size_t t = 0u; t + 1u < len; ++t) {
          if (!SegmentMatchesToken(rem[t], s_toks[tok_start + t])) {
            return false;
          }
        }
        if (rem[len - 1u].name != s_toks[m - 1u]) {
          return false;
        }
        if (rem.size() > len) {
          saw_handle_access |= IsHandleOrInterfaceType(esig.type);
          // Only structs/unions have `.member` subfields; handles and plain scalars must not match.
          if (IsHandleOrInterfaceType(esig.type) || esig.type.struct_fields.empty()) {
            return false;
          }
        }
        return true;
      };
      if (try_match(0u)) {
        emit(&inst, esig.name);
        matched = true;
      } else if (allow_gen_suffix && m > 1u) {
        for (size_t s = 1u; s < m; ++s) {
          if (try_match(s)) {
            emit(&inst, esig.name);
            matched = true;
            break;
          }
        }
      }
    }
  };
  check_list(inst.Ports());
  check_list(inst.Signals());
  if (!matched && rem.size() >= 2u && !rem[0].index.has_value() && !rem[0].has_dynamic_index) {
    for (const lang::ClockingDecl* cb : inst.Body().clockings) {
      if (cb != nullptr && cb->name == rem[0].name) {
        emit(&inst, rem[1].name);
        matched = true;
        break;
      }
    }
  }
  return matched;
}

template <typename EmitFn>
bool WalkDownElab(const lang::ElaboratedInstance& inst, std::span<const RecordedXmrSegment> segs,
                  size_t seg_idx, bool allow_gen_suffix, bool& saw_handle_access, EmitFn&& emit) {
  if (seg_idx >= segs.size()) {
    return false;
  }
  bool matched = false;
  std::vector<std::string_view> c_toks;
  for (const lang::ElaboratedInstance& child : inst.children) {
    SplitDotTokens(child.inst_name, c_toks);
    const size_t k = c_toks.size();
    if (k == 0u) {
      continue;
    }
    auto try_child = [&](size_t tok_start) -> bool {
      const size_t len = k - tok_start;
      if (seg_idx + len >= segs.size()) {
        return false;
      }
      for (size_t t = 0u; t < len; ++t) {
        if (!SegmentMatchesToken(segs[seg_idx + t], c_toks[tok_start + t])) {
          return false;
        }
      }
      return true;
    };
    if (try_child(0u)) {
      if (WalkDownElab(child, segs, seg_idx + k, false, saw_handle_access, emit)) {
        matched = true;
      }
    } else if (allow_gen_suffix && seg_idx == 0u && k > 1u) {
      for (size_t s = 1u; s < k; ++s) {
        if (try_child(s)) {
          if (WalkDownElab(child, segs, seg_idx + (k - s), false, saw_handle_access, emit)) {
            matched = true;
          }
          break;
        }
      }
    }
  }
  if (matched) {
    return true;
  }
  return MatchSignalsOnInstance(inst, segs.subspan(seg_idx), allow_gen_suffix, saw_handle_access,
                                emit);
}

template <typename EmitFn>
bool TryWalkWithGenPrefix(const lang::ElaboratedInstance& inst, std::string_view gen_pfx,
                          std::span<const RecordedXmrSegment> segs, bool try_unprefixed,
                          bool& saw_handle_access, EmitFn&& emit) {
  std::vector<std::string_view> p_toks;
  while (!gen_pfx.empty()) {
    SplitDotTokens(gen_pfx, p_toks);
    std::vector<RecordedXmrSegment> prefixed;
    prefixed.reserve(p_toks.size() + segs.size());
    for (std::string_view pt : p_toks) {
      prefixed.push_back(ParseConcreteToken(pt));
    }
    prefixed.insert(prefixed.end(), segs.begin(), segs.end());
    if (WalkDownElab(inst, prefixed, 0u, false, saw_handle_access, emit)) {
      return true;
    }
    const size_t dot = gen_pfx.rfind('.');
    gen_pfx = (dot == std::string_view::npos) ? std::string_view{} : gen_pfx.substr(0u, dot);
  }
  return try_unprefixed && WalkDownElab(inst, segs, 0u, false, saw_handle_access, emit);
}

bool StructFieldsEqual(std::span<const ir::StructFieldInfo> psig_fields,
                       const std::vector<lang::ResolvedStructField>& port_fields) noexcept {
  if (psig_fields.size() != port_fields.size()) {
    return false;
  }
  for (size_t i = 0u; i < psig_fields.size(); ++i) {
    const ir::StructFieldInfo& a = psig_fields[i];
    const lang::ResolvedStructField& b = port_fields[i];
    if (a.name != b.name || a.lsb_offset != b.lsb_offset || a.width != b.width ||
        a.is_signed != b.is_signed || a.four_state != b.four_state || a.is_real != b.is_real) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] std::string_view StripRootScopePrefix(std::string_view full_path) noexcept {
  const size_t dot = full_path.find('.');
  return (dot == std::string_view::npos) ? std::string_view{} : full_path.substr(dot + 1u);
}

}  // namespace

void ApplyHrefManifestToPortCollapse(const lang::ElaboratedDesign& elab, const HrefManifest& href,
                                     PortCollapseAnalysis& analysis) {
  constexpr uint8_t kWriteMask = static_cast<uint8_t>(HrefPermission::kDrive) |
                                 static_cast<uint8_t>(HrefPermission::kForce);
  bool has_writable_rule = false;
  for (const HrefRule& rule : href.rules) {
    if ((rule.permissions & kWriteMask) != 0u) {
      has_writable_rule = true;
      break;
    }
  }
  if (!has_writable_rule) {
    return;
  }
  auto walk = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    const std::string_view rel_scope = StripRootScopePrefix(inst.full_path);
    auto mark_list = [&](const std::vector<lang::ElaboratedSignal>& sigs) {
      for (const lang::ElaboratedSignal& esig : sigs) {
        const std::string rel_sig =
            rel_scope.empty() ? esig.name : JoinHierPath(rel_scope, esig.name);
        if (href.MatchesPath(rel_sig, static_cast<uint8_t>(HrefPermission::kForce)) ||
            href.MatchesPath(rel_sig, static_cast<uint8_t>(HrefPermission::kDrive))) {
          analysis.forced_inst_signals[&inst].insert(esig.name);
          analysis.xmr_written_inst_signals[&inst].insert(esig.name);
        }
      }
    };
    mark_list(inst.Ports());
    mark_list(inst.Signals());
    for (const lang::ElaboratedInstance& ch : inst.children) {
      self(self, ch);
    }
  };
  for (const lang::ElaboratedInstance& root : elab.roots) {
    walk(walk, root);
  }
}

void ResolvePortCollapseXmrs(const lang::ElaboratedDesign& elab, PortCollapseAnalysis& analysis) {
  if (analysis.recorded_xmrs.empty()) {
    PropagateClockingPortRefs(elab, analysis);
    return;
  }
  std::sort(analysis.recorded_xmrs.begin(), analysis.recorded_xmrs.end());
  analysis.recorded_xmrs.erase(
      std::unique(analysis.recorded_xmrs.begin(), analysis.recorded_xmrs.end()),
      analysis.recorded_xmrs.end());

  struct ModInstGroup {
    std::vector<const lang::ElaboratedInstance*> insts;
    const lang::CanonicalInstanceBody* first_body = nullptr;
    bool all_same_body = true;
    bool any_has_children = false;
  };
  std::unordered_map<const lang::ModuleDecl*, ModInstGroup> insts_by_mod;
  std::unordered_map<const lang::ElaboratedInstance*, const lang::ElaboratedInstance*> parent_of;
  auto index_tree = [&](auto&& self, const lang::ElaboratedInstance& inst,
                        const lang::ElaboratedInstance* parent) -> void {
    parent_of.emplace(&inst, parent);
    if (inst.decl != nullptr) {
      ModInstGroup& grp = insts_by_mod[inst.decl];
      if (grp.insts.empty()) {
        grp.first_body = inst.canonical_body.get();
      } else if (grp.first_body != inst.canonical_body.get()) {
        grp.all_same_body = false;
      }
      grp.any_has_children |= !inst.children.empty();
      grp.insts.push_back(&inst);
    }
    for (const lang::ElaboratedInstance& ch : inst.children) {
      self(self, ch, &inst);
    }
  };
  for (const lang::ElaboratedInstance& root : elab.roots) {
    index_tree(index_tree, root, nullptr);
  }

  for (const RecordedXmrTarget& target : analysis.recorded_xmrs) {
    if (target.segments.empty()) {
      continue;
    }
    auto emit_inst = [&](const lang::ElaboratedInstance* inst, const std::string& sig) {
      InsertMapByKind(target.kind, analysis.forced_inst_signals, analysis.xmr_written_inst_signals,
                      analysis.clocking_inst_signals, inst, sig);
    };
    auto emit_fallback = [&]() {
      const std::string& leaf = target.segments.back().name;
      if (leaf.empty()) {
        return;
      }
      if (target.kind == PortCollapseXmrKind::kForce) {
        analysis.forced_xmr_leaf_names.insert(leaf);
        analysis.xmr_written_leaf_names.insert(leaf);
      } else {
        (target.kind == PortCollapseXmrKind::kWrite ? analysis.xmr_written_leaf_names
                                                    : analysis.clocking_xmr_leaf_names)
            .insert(leaf);
      }
    };

    bool saw_handle = false;
    auto resolve_from_roots = [&]() -> bool {
      bool ok = false;
      for (const lang::ElaboratedInstance& root : elab.roots) {
        if (MatchesScopeSeg(root, target.segments[0]) &&
            WalkDownElab(root, target.segments, 1u, false, saw_handle, emit_inst)) {
          ok = true;
        }
      }
      return ok;
    };

    if (target.is_rooted || target.owner_mod == nullptr) {
      if (!resolve_from_roots() || saw_handle) {
        emit_fallback();
      }
      continue;
    }

    const auto git = insts_by_mod.find(target.owner_mod);
    if (git == insts_by_mod.end() || git->second.insts.empty()) {
      continue;
    }
    const ModInstGroup& grp = git->second;

    // Fast path: purely local struct/signal access inside a leaf module.
    if (grp.all_same_body && !grp.any_has_children && !target.in_generate) {
      bool local_handle = false;
      std::string local_sig;
      const bool is_local = MatchSignalsOnInstance(
          *grp.insts[0], target.segments, false, local_handle,
          [&](const lang::ElaboratedInstance*, const std::string& sig) { local_sig = sig; });
      if (is_local && !local_handle && !local_sig.empty()) {
        InsertMapByKind(target.kind, analysis.forced_local_names, analysis.body_written_local_names,
                        analysis.clocking_local_names, target.owner_mod, local_sig);
        continue;
      }
    }

    bool any_resolved = false;
    bool need_root_fallback = false;
    std::unordered_map<UpMemoKey, bool, UpMemoHash> up_memo;
    std::unordered_set<const lang::ElaboratedInstance*> failed_unprefixed;
    std::vector<UpMemoKey> up_visited;
    for (const lang::ElaboratedInstance* owner_inst : grp.insts) {
      // 1. Direct downward (or local struct) lookup from owner instance.
      auto emit_down = [&](const lang::ElaboratedInstance* inst, const std::string& sig) {
        if (inst == owner_inst && target.kind == PortCollapseXmrKind::kWrite &&
            sig.find('.') == std::string::npos) {
          analysis.body_written_local_names[target.owner_mod].insert(sig);
          return;
        }
        emit_inst(inst, sig);
      };
      if (WalkDownElab(*owner_inst, target.segments, 0u, target.in_generate, saw_handle,
                       emit_down)) {
        any_resolved = true;
        continue;
      }
      // 2. Upward search through enclosing instance chain (IEEE 1800-2023 §23.8), memoized per
      //    `(walk, prev_gen_pfx)` so shared ancestors are searched at most once per target.
      bool found_up = false;
      up_visited.clear();
      const lang::ElaboratedInstance* walk = owner_inst;
      std::string_view prev_gen_pfx;
      for (uint32_t guard = 0u; guard < 128u && walk != nullptr; ++guard) {
        if (walk != owner_inst) {
          if (const auto mit = up_memo.find(UpMemoKey{walk, prev_gen_pfx}); mit != up_memo.end()) {
            found_up = mit->second;
            break;
          }
          up_visited.push_back(UpMemoKey{walk, prev_gen_pfx});
        }
        if (MatchesScopeSeg(*walk, target.segments[0]) && !failed_unprefixed.contains(walk) &&
            WalkDownElab(*walk, target.segments, 1u, false, saw_handle, emit_inst)) {
          found_up = true;
        }
        if (!found_up && walk != owner_inst) {
          const bool try_unprefixed = !failed_unprefixed.contains(walk);
          if (TryWalkWithGenPrefix(*walk, prev_gen_pfx, target.segments, try_unprefixed, saw_handle,
                                   emit_inst)) {
            found_up = true;
          } else {
            failed_unprefixed.insert(walk);
          }
        }
        if (found_up) {
          break;
        }
        const size_t dot = walk->inst_name.rfind('.');
        prev_gen_pfx = (dot == std::string::npos)
                           ? std::string_view{}
                           : std::string_view(walk->inst_name).substr(0u, dot);
        const auto pit = parent_of.find(walk);
        walk = (pit != parent_of.end()) ? pit->second : nullptr;
      }
      for (const UpMemoKey& k : up_visited) {
        up_memo.emplace(k, found_up);
      }
      if (found_up) {
        any_resolved = true;
      } else {
        need_root_fallback = true;
      }
    }
    // 3. Top-level root module/instance name (IEEE 1800-2023 §23.6) — at most once per target.
    if (need_root_fallback && resolve_from_roots()) {
      any_resolved = true;
    }
    if (!any_resolved || saw_handle) {
      emit_fallback();
    }
  }
  analysis.recorded_xmrs.clear();
  PropagateClockingPortRefs(elab, analysis);
}

void Lowerer::PopulateChildWriterCounts(size_t ctx_idx) {
  if (preserve_port_signals_ || ctx_idx >= scopes_.size()) {
    return;
  }
  ScopeContext& ctx = scopes_[ctx_idx];
  if (ctx.elab == nullptr) {
    return;
  }
  auto record_init = [&](const lang::ElaboratedSignal& esig) {
    if (esig.init_expr == nullptr) {
      return;
    }
    ctx.signals_with_init.insert(esig.name);
    if (ConvertNetKind(esig.type.net_kind) != NetKind::kVar) {
      return;
    }
    uint8_t mask = kPortEventAny | kPortEventPosedge | kPortEventNegedge;
    if (const auto val = TryParsePortCollapseIndex(esig.init_expr); val.has_value()) {
      const bool lsb_one = (static_cast<uint64_t>(*val) & 1u) != 0u;
      mask = esig.type.four_state
                 ? static_cast<uint8_t>(kPortEventAny |
                                        (lsb_one ? kPortEventPosedge : kPortEventNegedge))
                 : (*val == 0
                        ? uint8_t{0u}
                        : static_cast<uint8_t>(kPortEventAny | (lsb_one ? kPortEventPosedge : 0u)));
    }
    if (mask != 0u) {
      ctx.init_var_edge_mask[esig.name] = mask;
    }
  };
  for (const lang::ElaboratedSignal& esig : ctx.elab->Signals()) {
    record_init(esig);
  }
  for (const lang::ElaboratedSignal& esig : ctx.elab->Ports()) {
    record_init(esig);
  }
  for (const lang::ElaboratedInstance& child : ctx.elab->children) {
    if (child.inst_ast == nullptr) {
      continue;
    }
    const auto pmap = BuildPortConnMap(*child.inst_ast, child.Ports());
    for (const lang::ElaboratedSignal& cport : child.Ports()) {
      if (cport.port_dir == lang::PortDir::kInput) {
        continue;
      }
      const auto pit = pmap.find(cport.name);
      if (pit == pmap.end()) {
        continue;
      }
      if (pit->second.expr == nullptr) {
        ctx.child_non_input_port_writers[cport.name] += 1u;
      } else {
        std::unordered_set<std::string> touched;
        CollectAllPlainIdents(pit->second.expr, touched);
        for (const std::string& id : touched) {
          ctx.child_non_input_port_writers[id] += 1u;
        }
      }
    }
  }
}

bool Lowerer::TryCollapsePort(size_t ctx_idx, size_t parent_ctx_idx,
                              const lang::ElaboratedSignal& eff_port,
                              const std::unordered_map<std::string, PortConnEntry>& port_conn_map,
                              const lang::PortDecl* port_decl,
                              const lang::ElaboratedSignal* body_sig, bool esig_is_borrowed) {
  if (preserve_port_signals_) {
    return false;
  }
  if (eff_port.port_dir != lang::PortDir::kInput && eff_port.port_dir != lang::PortDir::kOutput) {
    return false;
  }

  ScopeContext& ctx = scopes_[ctx_idx];
  ScopeContext& pctx = scopes_[parent_ctx_idx];
  if (ctx.elab == nullptr || pctx.elab == nullptr) {
    return false;
  }
  const lang::ElaboratedInstance& inst = *ctx.elab;
  const lang::ElaboratedInstance& parent_inst = *pctx.elab;

  // Common predicate 1: regular non-root, non-array, non-protected, non-specify module.
  if (inst.is_interface || inst.is_program || inst.is_checker ||
      (inst.decl != nullptr && inst.decl->is_primitive) || inst.array_elem_index.has_value()) {
    return false;
  }
  const ir::SimScope& child_sc = design_.scopes[ctx.scope_id.Index()];
  const ir::SimScope& parent_sc = design_.scopes[pctx.scope_id.Index()];
  if (stub_port_preserve_modules_ != nullptr &&
      (stub_port_preserve_modules_->contains(child_sc.module_name) ||
       stub_port_preserve_modules_->contains(inst.module_name))) {
    return false;
  }
  if (href_manifest_ != nullptr && !href_manifest_->Empty()) {
    const std::string_view rel_scope = StripRootScopePrefix(child_sc.full_path);
    const std::string rel_port =
        rel_scope.empty() ? eff_port.name : JoinHierPath(rel_scope, eff_port.name);
    if (href_manifest_->MatchesPath(rel_port) || href_manifest_->MatchesScope(rel_scope)) {
      return false;
    }
  }
  if (child_sc.ip_protected || parent_sc.ip_protected ||
      protected_modules_.contains(child_sc.module_name) ||
      protected_modules_.contains(parent_sc.module_name)) {
    return false;
  }
  if (inst.decl != nullptr && port_collapse_.modules_with_specify.contains(inst.decl)) {
    return false;
  }

  // Common predicate 2: no init_expr, drive/charge strength, #delay, force, or clocking ref.
  if (eff_port.init_expr != nullptr || (body_sig != nullptr && body_sig->init_expr != nullptr) ||
      (port_decl != nullptr && port_decl->default_value != nullptr)) {
    return false;
  }
  if (!eff_port.type.drive_strength.Empty() ||
      eff_port.type.charge_strength != lang::ChargeStrength::kNone) {
    return false;
  }
  if (HasPortDelayToken(eff_port.loc) ||
      (body_sig != nullptr && HasPortDelayToken(body_sig->loc))) {
    return false;
  }
  if (port_collapse_.forced_xmr_leaf_names.contains(eff_port.name) ||
      port_collapse_.xmr_written_leaf_names.contains(eff_port.name) ||
      port_collapse_.clocking_xmr_leaf_names.contains(eff_port.name) ||
      MapHasKeyName(port_collapse_.forced_inst_signals, ctx.elab, eff_port.name) ||
      MapHasKeyName(port_collapse_.xmr_written_inst_signals, ctx.elab, eff_port.name) ||
      MapHasKeyName(port_collapse_.clocking_inst_signals, ctx.elab, eff_port.name) ||
      MapHasKeyName(port_collapse_.has_strength_or_delay, inst.decl, eff_port.name) ||
      MapHasKeyName(port_collapse_.forced_local_names, inst.decl, eff_port.name) ||
      MapHasKeyName(port_collapse_.clocking_local_names, inst.decl, eff_port.name) ||
      ClockingRefsName(inst, eff_port.name)) {
    return false;
  }

  // Common predicate 3: explicit plain whole-signal IdentExpr or implicit `.name`/`.*`.
  const auto cit = port_conn_map.find(eff_port.name);
  if (cit == port_conn_map.end()) {
    return false;
  }
  if (cit->second.expr == nullptr && (inst.is_bind || vcs_compat_ops_) &&
      cit->second.from_wildcard && !ParentHasWildcardPortMatch(parent_ctx_idx, eff_port.name)) {
    return false;
  }
  std::string parent_name;
  if (cit->second.expr == nullptr) {
    parent_name = eff_port.name;
  } else if (const auto* pid = std::get_if<lang::IdentExpr>(&cit->second.expr->node);
             pid != nullptr && pid->package_scope.empty() && pid->scope_chain.empty()) {
    parent_name = pid->name;
  } else {
    return false;
  }
  if (pctx.inout_aliases.contains(parent_name) ||
      LookupScopeArray(parent_ctx_idx, parent_name).has_value()) {
    return false;
  }
  const auto psig_opt = LookupScopeSignal(parent_ctx_idx, parent_name);
  if (!psig_opt.has_value() || psig_opt->Index() >= design_.signals.size()) {
    return false;
  }
  const SignalId psig_id = *psig_opt;
  const ir::SimSignal& psig = design_.signals[psig_id.Index()];

  // Common predicate 4: exact type/layout match with parent SimSignal.
  if (psig.hvl_kind != ir::HvlKind::kNone || !eff_port.unpacked_dims.empty() ||
      !eff_port.type.unpacked_dims.empty() ||
      ClassifyHvlKind(eff_port.type, eff_port.unpacked_dims, ctx_idx) != ir::HvlKind::kNone) {
    return false;
  }
  if (!eff_port.type.is_packed && !eff_port.type.struct_fields.empty()) {
    return false;
  }
  if (eff_port.type.packed_dims.size() >= 2u || design_.signal_packed_dims.contains(psig_id.raw)) {
    return false;
  }
  if (psig.width != eff_port.type.width || psig.msb != eff_port.type.msb ||
      psig.lsb != eff_port.type.lsb || psig.is_signed != eff_port.type.is_signed ||
      psig.four_state != eff_port.type.four_state) {
    return false;
  }
  const bool child_is_real = (eff_port.type.kind == lang::BaseTypeKind::kReal);
  if (psig.is_real != child_is_real || psig.is_shortreal != eff_port.type.is_shortreal ||
      psig.is_user_nettype || eff_port.type.is_user_nettype) {
    return false;
  }
  const NetKind child_nk = ConvertNetKind(eff_port.type.net_kind);
  const auto is_var_or_wire = [](NetKind nk) noexcept {
    return nk == NetKind::kVar || nk == NetKind::kWire;
  };
  if (!is_var_or_wire(psig.net_kind) || !is_var_or_wire(child_nk)) {
    return false;
  }
  if (psig.enum_id.has_value() != !eff_port.type.enum_members.empty()) {
    return false;
  }
  if (psig.enum_id.has_value() && psig.enum_id != RegisterEnumType(eff_port.type)) {
    return false;
  }
  if (!StructFieldsEqual(psig.StructFields(), eff_port.type.struct_fields)) {
    return false;
  }

  // Direction-specific predicates.
  const bool psig_has_gen_name = (psig.scope == pctx.scope_id && psig.name != parent_name);
  const bool parent_in_clocking = IsParentSignalInClocking(parent_ctx_idx, parent_name, psig_id);
  if (eff_port.port_dir == lang::PortDir::kInput) {
    // Input predicate 5: strictly read-only in child and not backing a clocking signal/event wire.
    if (parent_in_clocking || ctx.child_non_input_port_writers.contains(eff_port.name) ||
        MapHasKeyName(port_collapse_.body_written_local_names, inst.decl, eff_port.name) ||
        MapHasKeyName(port_collapse_.child_written_local_names, inst.decl, eff_port.name)) {
      return false;
    }
    // Input predicate 6: preserve time-0 `DefaultInit -> init_expr` edge/level transitions
    // (IEEE 1800-2023 §6.8 / Table 9-2) when the backing variable has a declaration initializer
    // and this input port is sensitive to a matching edge/event in `inst.decl`.
    if (psig.scope.IsValid() && psig.scope.Index() < scopes_.size() &&
        scopes_[psig.scope.Index()].scope_id == psig.scope) {
      const auto& init_map = scopes_[psig.scope.Index()].init_var_edge_mask;
      if (const auto iit = init_map.find(psig.name); iit != init_map.end() && iit->second != 0u) {
        uint8_t port_edges =
            port_collapse_.modules_with_star_event.contains(inst.decl) ? kPortEventAny : 0u;
        if (const auto mit = port_collapse_.event_sensitive_local_edges.find(inst.decl);
            mit != port_collapse_.event_sensitive_local_edges.end()) {
          if (const auto eit = mit->second.find(eff_port.name); eit != mit->second.end()) {
            port_edges |= eit->second;
          }
        }
        if ((iit->second & port_edges) != 0u) {
          return false;
        }
      }
    }
  } else {
    // Output predicate 5: exact net_kind match so CheckProceduralTarget stays 100% sound.
    if (child_nk != psig.net_kind || psig.is_const) {
      return false;
    }
    // Output predicate 6: parent signal not forced, no XMR/clocking ref, no net delay/strength,
    // no parent-body writer/init/input/inout, and strictly single child output writer.
    if (parent_in_clocking || port_collapse_.forced_xmr_leaf_names.contains(parent_name) ||
        port_collapse_.xmr_written_leaf_names.contains(parent_name) ||
        MapHasKeyName(port_collapse_.forced_inst_signals, pctx.elab, parent_name) ||
        MapHasKeyName(port_collapse_.xmr_written_inst_signals, pctx.elab, parent_name) ||
        (psig_has_gen_name &&
         (MapHasKeyName(port_collapse_.forced_inst_signals, pctx.elab, psig.name) ||
          MapHasKeyName(port_collapse_.xmr_written_inst_signals, pctx.elab, psig.name))) ||
        HasPortDelayToken(psig.loc) ||
        MapHasKeyName(port_collapse_.has_strength_or_delay, parent_inst.decl, parent_name) ||
        pctx.signals_with_init.contains(parent_name) ||
        (psig_has_gen_name && pctx.signals_with_init.contains(psig.name)) ||
        MapHasKeyName(port_collapse_.forced_local_names, parent_inst.decl, parent_name) ||
        MapHasKeyName(port_collapse_.body_written_local_names, parent_inst.decl, parent_name)) {
      return false;
    }
    for (const lang::ElaboratedSignal& pp : parent_inst.Ports()) {
      if (pp.name == parent_name && pp.port_dir != lang::PortDir::kOutput) {
        return false;
      }
    }
    if (const auto wit = pctx.child_non_input_port_writers.find(parent_name);
        wit != pctx.child_non_input_port_writers.end() && wit->second > 1u) {
      return false;
    }
    if (!pctx.collapsed_output_claimed.insert(psig_id.raw).second) {
      return false;
    }
  }

  // Collapse port onto parent SimSignal and emit SimSignalAlias metadata!
  ctx.signals.emplace(eff_port.name, psig_id);
  ctx.signal_types.emplace(eff_port.name, InternScopeType(eff_port.type, esig_is_borrowed));
  ctx.collapsed_ports.insert(eff_port.name);

  const auto alias_idx = static_cast<uint32_t>(design_.signal_aliases.size());
  design_.signal_aliases.push_back(ir::SimSignalAlias{
      .scope = ctx.scope_id,
      .name = eff_port.name,
      .full_path = JoinHierPath(child_sc.full_path, eff_port.name),
      .target = psig_id,
      .net_kind = child_nk,
      .is_port = true,
      .is_input_port = (eff_port.port_dir == lang::PortDir::kInput),
      .is_inout = false,
      .ip_protected = false,
  });
  design_.scopes[ctx.scope_id.Index()].signal_aliases.push_back(alias_idx);
  design_.InsertSignalAliasPath(alias_idx);
  return true;
}

}  // namespace svpp::frontend::detail
