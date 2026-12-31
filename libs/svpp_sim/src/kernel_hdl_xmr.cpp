// =============================================================================
// kernel_hdl_xmr.cpp — Native Event-Driven Hierarchical HDL Control & Mirrors
// =============================================================================

/// @file kernel_hdl_xmr.cpp
/// @brief Shared hierarchical HDL target resolution (`ResolveKernelHdlTarget`)
///        and native event-driven execution for `$hdl_xmr_force`,
///        `$hdl_xmr_release`, `$hdl_xmr_deposit`, `$hdl_xmr_mirror`,
///        `$hdl_xmr_mirror_force`, and `$hdl_xmr`.

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

namespace {

std::string_view TrimHdlSpaces(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1u);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1u);
  }
  return sv;
}

std::string NormalizeHdlPath(std::string_view raw) {
  raw = TrimHdlSpaces(raw);
  while (!raw.empty() && (raw.front() == '.' || raw.front() == '/')) {
    raw.remove_prefix(1u);
  }
  std::string out(raw);
  for (char& ch : out) {
    if (ch == '/') {
      ch = '.';
    }
  }
  return out;
}

bool ParseHdlInt32(std::string_view sv, int32_t& out) noexcept {
  sv = TrimHdlSpaces(sv);
  if (sv.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}

enum class PartSelectKind : uint8_t { kNone, kRange, kPlus, kMinus };

struct ParsedPart {
  PartSelectKind kind = PartSelectKind::kNone;
  int32_t lhs = 0;
  int32_t rhs = 0;
};

std::optional<uint64_t> DimElemOffset(int32_t msb, int32_t lsb, int64_t user_idx) noexcept {
  const int64_t lo = std::min(msb, lsb);
  const int64_t hi = std::max(msb, lsb);
  if (user_idx < lo || user_idx > hi) {
    return std::nullopt;
  }
  const int64_t lsb64 = lsb;
  return static_cast<uint64_t>((msb >= lsb) ? (user_idx - lsb64) : (lsb64 - user_idx));
}

std::optional<std::pair<uint64_t, uint64_t>> ResolveDimPart(int32_t msb, int32_t lsb,
                                                            const ParsedPart& part) noexcept {
  const int64_t end_a = part.lhs;
  int64_t end_b = part.rhs;
  if (part.kind == PartSelectKind::kPlus || part.kind == PartSelectKind::kMinus) {
    if (part.rhs <= 0) {
      return std::nullopt;
    }
    const int64_t delta = static_cast<int64_t>(part.rhs) - 1;
    end_b = (part.kind == PartSelectKind::kPlus) ? (end_a + delta) : (end_a - delta);
  }
  const auto off_a = DimElemOffset(msb, lsb, end_a);
  const auto off_b = DimElemOffset(msb, lsb, end_b);
  if (!off_a.has_value() || !off_b.has_value() ||
      (part.kind == PartSelectKind::kRange && *off_a < *off_b)) {
    return std::nullopt;
  }
  const auto [lo, hi] = std::minmax(*off_a, *off_b);
  return std::pair<uint64_t, uint64_t>{lo, (hi - lo) + 1u};
}

bool IsCollapsedInputAliasPath(const ir::SimDesign& design, std::string_view path) noexcept {
  const auto aidx = design.FindSignalAlias(path);
  return aidx.has_value() && *aidx < design.signal_aliases.size() &&
         design.signal_aliases[*aidx].is_input_port;
}

std::optional<KernelHdlTarget> ResolvePackedSignalSlice(const ir::SimDesign& design, SignalId sid,
                                                        const std::vector<int32_t>& indices,
                                                        const ParsedPart& part,
                                                        bool from_collapsed_in) {
  const ir::SimSignal& sig = design.signals[sid.Index()];
  const bool has_part = (part.kind != PartSelectKind::kNone);
  const size_t total_sel = indices.size() + (has_part ? 1u : 0u);
  if (sig.width == 0u || total_sel == 0u) {
    return std::nullopt;
  }

  std::vector<std::pair<int32_t, int32_t>> dims;
  std::vector<uint64_t> strides;
  if (const auto pdit = design.signal_packed_dims.find(sid.raw);
      pdit != design.signal_packed_dims.end() && pdit->second.size() >= 2u) {
    dims = pdit->second;
    strides.resize(dims.size(), 1u);
    uint64_t rem_w = sig.width;
    for (size_t d = 0u; d < dims.size(); ++d) {
      const int64_t msb = dims[d].first;
      const int64_t lsb = dims[d].second;
      const uint64_t span = static_cast<uint64_t>(msb >= lsb ? (msb - lsb) : (lsb - msb)) + 1u;
      if (span == 0u || rem_w < span || (rem_w % span) != 0u) {
        return std::nullopt;
      }
      rem_w /= span;
      strides[d] = rem_w;
    }
    if (rem_w > 1u && rem_w <= static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) + 1u) {
      dims.emplace_back(static_cast<int32_t>(rem_w - 1u), 0);
      strides.push_back(1u);
    }
  } else {
    dims.emplace_back(sig.msb, sig.lsb);
    strides.push_back(1u);
  }
  if (total_sel > dims.size()) {
    return std::nullopt;
  }

  uint64_t bit_lsb = 0u;
  for (size_t d = 0u; d < indices.size(); ++d) {
    const auto off = DimElemOffset(dims[d].first, dims[d].second, indices[d]);
    if (!off.has_value() || *off > (sig.width - bit_lsb) / strides[d]) {
      return std::nullopt;
    }
    bit_lsb += (*off) * strides[d];
  }

  uint64_t slice_w = 0u;
  if (has_part) {
    const size_t pd = indices.size();
    const auto pr = ResolveDimPart(dims[pd].first, dims[pd].second, part);
    if (!pr.has_value() || pr->first > (sig.width - bit_lsb) / strides[pd]) {
      return std::nullopt;
    }
    bit_lsb += pr->first * strides[pd];
    if (pr->second == 0u || pr->second > (sig.width - bit_lsb) / strides[pd]) {
      return std::nullopt;
    }
    slice_w = pr->second * strides[pd];
  } else {
    slice_w = strides[indices.size() - 1u];
  }
  if (slice_w == 0u || bit_lsb >= sig.width || slice_w > (sig.width - bit_lsb)) {
    return std::nullopt;
  }
  return KernelHdlTarget{.sig = sid,
                         .is_slice = true,
                         .slice_lsb = static_cast<uint32_t>(bit_lsb),
                         .slice_width = static_cast<uint32_t>(slice_w),
                         .from_collapsed_input_alias = from_collapsed_in};
}

std::optional<KernelHdlTarget> ResolveNormalizedTarget(const ir::SimDesign& design,
                                                       std::string_view norm) {
  if (norm.empty()) {
    return std::nullopt;
  }
  if (const auto sid = design.FindSignal(norm); sid.has_value()) {
    if (!design.IsSignalVpiAllowed(*sid)) {
      return std::nullopt;
    }
    return KernelHdlTarget{
        .sig = *sid,
        .from_collapsed_input_alias = IsCollapsedInputAliasPath(design, norm),
    };
  }

  std::string_view cur = norm;
  ParsedPart part;
  if (!cur.empty() && cur.back() == ']') {
    if (const size_t lb = cur.rfind('['); lb != std::string_view::npos) {
      const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
      if (const size_t colon = inside.find(':'); colon != std::string_view::npos) {
        std::string_view lhs_sv = inside.substr(0u, colon);
        PartSelectKind kind = PartSelectKind::kRange;
        if (colon > 0u && (inside[colon - 1u] == '+' || inside[colon - 1u] == '-')) {
          kind = (inside[colon - 1u] == '+') ? PartSelectKind::kPlus : PartSelectKind::kMinus;
          lhs_sv.remove_suffix(1u);
        }
        int32_t lhs = 0;
        int32_t rhs = 0;
        if (ParseHdlInt32(lhs_sv, lhs) && ParseHdlInt32(inside.substr(colon + 1u), rhs)) {
          part = ParsedPart{.kind = kind, .lhs = lhs, .rhs = rhs};
          cur = cur.substr(0u, lb);
        }
      }
    }
  }

  std::vector<int32_t> rev_indices;
  while (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    int32_t idx = 0;
    if (lb == std::string_view::npos ||
        !ParseHdlInt32(cur.substr(lb + 1u, cur.size() - lb - 2u), idx)) {
      break;
    }
    rev_indices.push_back(idx);
    cur = cur.substr(0u, lb);
  }
  const std::vector<int32_t> indices(rev_indices.rbegin(), rev_indices.rend());

  // Try unpacked array match first when trailing indices exist.
  if (!indices.empty() && part.kind == PartSelectKind::kNone) {
    const auto aid_opt = design.FindArray(cur);
    if (aid_opt.has_value() && aid_opt->Index() < design.arrays.size()) {
      const ArrayId aid = *aid_opt;
      if (!design.IsArrayVpiAllowed(aid)) {
        return std::nullopt;
      }
      const ir::SimArray& arr = design.arrays[aid.Index()];
      if (indices.size() == arr.dims.size() && arr.total_elems > 0u) {
        uint64_t lin = 0u;
        bool ok = true;
        for (size_t d = 0u; d < arr.dims.size(); ++d) {
          const auto off = arr.NormalizeIndex(d, indices[d]);
          const uint64_t cnt = std::max<uint32_t>(1u, arr.dims[d].count);
          if (!off.has_value() || lin > arr.total_elems / cnt) {
            ok = false;
            break;
          }
          lin = lin * cnt + *off;
          if (lin >= arr.total_elems) {
            ok = false;
            break;
          }
        }
        if (ok) {
          return KernelHdlTarget{.arr = aid, .linear_idx = static_cast<uint32_t>(lin)};
        }
      }
    }
  }

  // Try signal with 1D or multi-dimensional packed index / part-select.
  if (const auto sid = design.FindSignal(cur);
      sid.has_value() && sid->Index() < design.signals.size() && design.IsSignalVpiAllowed(*sid)) {
    return ResolvePackedSignalSlice(design, *sid, indices, part,
                                    IsCollapsedInputAliasPath(design, cur));
  }
  return std::nullopt;
}

uint64_t MakeMirrorArrKey(ArrayId arr, uint32_t linear_idx) noexcept {
  return (static_cast<uint64_t>(arr.raw) << 32u) | static_cast<uint64_t>(linear_idx);
}

bool TargetsIdentical(const KernelHdlTarget& a, const KernelHdlTarget& b) noexcept {
  return a.sig == b.sig && a.arr == b.arr && a.linear_idx == b.linear_idx &&
         a.is_slice == b.is_slice && a.slice_lsb == b.slice_lsb &&
         a.slice_width == b.slice_width;
}

bool TargetsOverlapForRelease(const KernelHdlTarget& active,
                              const KernelHdlTarget& rel) noexcept {
  if (rel.arr.IsValid()) {
    if (active.arr != rel.arr || active.linear_idx != rel.linear_idx) {
      return false;
    }
    if (!rel.is_slice || !active.is_slice) {
      return true;
    }
    const uint32_t a_end = active.slice_lsb + active.slice_width;
    const uint32_t r_end = rel.slice_lsb + rel.slice_width;
    return active.slice_lsb < r_end && rel.slice_lsb < a_end;
  }
  if (rel.sig.IsValid()) {
    if (active.sig != rel.sig) {
      return false;
    }
    if (!rel.is_slice || !active.is_slice) {
      return true;
    }
    const uint32_t a_end = active.slice_lsb + active.slice_width;
    const uint32_t r_end = rel.slice_lsb + rel.slice_width;
    return active.slice_lsb < r_end && rel.slice_lsb < a_end;
  }
  return false;
}

uint32_t TargetBitWidth(const ir::SimDesign& design, const KernelHdlTarget& tgt) noexcept {
  if (tgt.is_slice && tgt.slice_width > 0u) {
    return tgt.slice_width;
  }
  if (tgt.arr.IsValid() && tgt.arr.Index() < design.arrays.size()) {
    return std::max<uint32_t>(1u, design.arrays[tgt.arr.Index()].elem_width);
  }
  if (tgt.sig.IsValid() && tgt.sig.Index() < design.signals.size()) {
    return std::max<uint32_t>(1u, design.signals[tgt.sig.Index()].width);
  }
  return 32u;
}

}  // namespace

Logic4 ExtractHdlSlice(const Logic4& sv, const KernelHdlTarget& tgt, uint32_t out_w) {
  const uint32_t dst_w = std::max<uint32_t>(1u, out_w);
  if (!tgt.is_slice) {
    return sv.Resize(dst_w, false);
  }
  Logic4 sl = Logic4::Zero(std::max<uint32_t>(1u, tgt.slice_width), false);
  for (uint32_t b = 0u; b < tgt.slice_width && (tgt.slice_lsb + b) < sv.Width(); ++b) {
    sl.SetBit(b, sv.Bit(tgt.slice_lsb + b));
  }
  return sl.Resize(dst_w, false);
}

std::optional<KernelHdlTarget> ResolveKernelHdlTarget(const ir::SimDesign& design,
                                                      std::string_view raw_path,
                                                      ScopeId caller_scope) {
  const std::string norm = NormalizeHdlPath(raw_path);
  if (norm.empty()) {
    return std::nullopt;
  }
  if (auto exact = ResolveNormalizedTarget(design, norm); exact.has_value()) {
    return exact;
  }
  if (caller_scope.IsValid() && caller_scope.Index() < design.scopes.size()) {
    const ir::SimScope& sc = design.scopes[caller_scope.Index()];
    if (!sc.full_path.empty()) {
      if (auto rel = ResolveNormalizedTarget(design, sc.full_path + "." + norm); rel.has_value()) {
        return rel;
      }
    }
    if (sc.parent.IsValid() && sc.parent.Index() < design.scopes.size()) {
      const ir::SimScope& parent = design.scopes[sc.parent.Index()];
      if (!parent.full_path.empty()) {
        if (auto prel = ResolveNormalizedTarget(design, parent.full_path + "." + norm);
            prel.has_value()) {
          return prel;
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Logic4> Kernel::Impl::ReadHdlTargetValue(const ir::SimDesign& design,
                                                       const StateBuffer& state,
                                                       const KernelHdlTarget& tgt) const {
  const uint32_t w = TargetBitWidth(design, tgt);
  if (tgt.arr.IsValid()) {
    const auto ev = ReadArrayElemWithOverlay(state, tgt.arr, tgt.linear_idx);
    if (!ev.has_value()) {
      return std::nullopt;
    }
    return ExtractHdlSlice(*ev, tgt, w);
  }
  if (tgt.sig.IsValid()) {
    const auto sv = ReadEffectiveSignal(state, tgt.sig);
    if (!sv.has_value()) {
      return std::nullopt;
    }
    return ExtractHdlSlice(*sv, tgt, w);
  }
  return std::nullopt;
}

void Kernel::Impl::WriteHdlTargetValue(const ir::SimDesign& design, StateBuffer& state,
                                       const KernelHdlTarget& tgt, const Logic4& val, bool is_force,
                                       ProcessId driver) {
  if (tgt.arr.IsValid() && tgt.arr.Index() < design.arrays.size()) {
    const ir::SimArray& arr = design.arrays[tgt.arr.Index()];
    if (is_force) {
      if (tgt.is_slice) {
        Logic4 cur = state.ReadArrayElem(tgt.arr, tgt.linear_idx)
                         .value_or(Logic4::Zero(arr.elem_width, arr.elem_signed));
        const Logic4 sized_in = val.Resize(tgt.slice_width, false);
        for (uint32_t b = 0u; b < tgt.slice_width && (tgt.slice_lsb + b) < arr.elem_width; ++b) {
          cur.SetBit(tgt.slice_lsb + b, sized_in.Bit(b));
        }
        (void)ApplyForceArrayElem(design, state, tgt.arr, tgt.linear_idx, cur);
      } else {
        (void)ApplyForceArrayElem(design, state, tgt.arr, tgt.linear_idx,
                                  val.Resize(arr.elem_width, arr.elem_signed));
      }
    } else {
      if (tgt.is_slice) {
        CommitArrayWrite(state, tgt.arr, tgt.linear_idx, val.Resize(tgt.slice_width, false),
                         static_cast<int64_t>(tgt.slice_lsb), tgt.slice_width);
      } else {
        CommitArrayWrite(state, tgt.arr, tgt.linear_idx,
                         val.Resize(arr.elem_width, arr.elem_signed), std::nullopt, 0u);
      }
    }
    return;
  }
  if (tgt.sig.IsValid() && tgt.sig.Index() < design.signals.size() &&
      !tgt.from_collapsed_input_alias) {
    const ir::SimSignal& meta = design.signals[tgt.sig.Index()];
    if (is_force) {
      if (tgt.is_slice) {
        (void)ApplyForceSlice(design, state, tgt.sig, tgt.slice_lsb, tgt.slice_width, val, driver);
      } else {
        (void)ApplyForce(design, state, tgt.sig, val.Resize(meta.width, meta.is_signed), driver);
      }
    } else {
      Logic4 full_val = val.Resize(meta.width, meta.is_signed);
      if (tgt.is_slice) {
        full_val = state.ReadDriven(tgt.sig).value_or(Logic4::Zero(meta.width, meta.is_signed));
        const Logic4 sized_in = val.Resize(tgt.slice_width, false);
        for (uint32_t b = 0u; b < tgt.slice_width && (tgt.slice_lsb + b) < meta.width; ++b) {
          full_val.SetBit(tgt.slice_lsb + b, sized_in.Bit(b));
        }
      }
      CommitSignalWrite(design, state, tgt.sig, full_val, ProcessId::Invalid());
    }
  }
}

void Kernel::Impl::RemoveHdlMirrorsForTarget(const KernelHdlTarget& dst) {
  if (active_hdl_mirrors_.empty()) {
    return;
  }
  std::vector<uint64_t> removed_ids;
  std::vector<KernelHdlTarget> force_releases;
  std::erase_if(active_hdl_mirrors_, [&](const ActiveHdlMirror& m) {
    if (TargetsOverlapForRelease(m.dst, dst)) {
      removed_ids.push_back(m.id);
      if (m.is_force) {
        force_releases.push_back(m.dst);
      }
      return true;
    }
    return false;
  });
  if (removed_ids.empty()) {
    return;
  }
  auto prune_map = [&](auto& mp) {
    for (auto it = mp.begin(); it != mp.end();) {
      std::erase_if(it->second, [&](uint64_t id) {
        return std::ranges::find(removed_ids, id) != removed_ids.end();
      });
      if (it->second.empty()) {
        it = mp.erase(it);
      } else {
        ++it;
      }
    }
  };
  prune_map(hdl_mirror_by_src_sig_);
  prune_map(hdl_mirror_by_src_arr_);
  if (owner_kernel_ != nullptr) {
    for (const KernelHdlTarget& ft : force_releases) {
      if (ft.arr.IsValid()) {
        (void)ApplyReleaseArrayElem(owner_kernel_->design_, owner_kernel_->state_, ft.arr,
                                    ft.linear_idx);
      } else if (ft.sig.IsValid() && !ft.from_collapsed_input_alias) {
        if (ft.is_slice) {
          (void)ApplyReleaseSlice(owner_kernel_->design_, owner_kernel_->state_, ft.sig,
                                  ft.slice_lsb, ft.slice_width, ProcessId::Invalid());
        } else {
          (void)ApplyRelease(owner_kernel_->design_, owner_kernel_->state_, ft.sig,
                             ProcessId::Invalid());
        }
      }
    }
  }
}

void Kernel::Impl::PropagateHdlMirrorIds(const ir::SimDesign& design, StateBuffer& state,
                                         const std::vector<uint64_t>& ids) {
  constexpr uint32_t kMaxMirrorDepth = 64u;
  if (ids.empty() || hdl_mirror_eval_depth_ >= kMaxMirrorDepth) {
    return;
  }
  ++hdl_mirror_eval_depth_;
  for (uint64_t id : ids) {
    if (std::ranges::find(active_hdl_mirror_eval_, id) != active_hdl_mirror_eval_.end()) {
      continue;
    }
    active_hdl_mirror_eval_.push_back(id);
    std::optional<ActiveHdlMirror> copy;
    for (const ActiveHdlMirror& m : active_hdl_mirrors_) {
      if (m.id == id) {
        copy = m;
        break;
      }
    }
    if (copy.has_value()) {
      if (const auto v = ReadHdlTargetValue(design, state, copy->src); v.has_value()) {
        WriteHdlTargetValue(design, state, copy->dst, *v, copy->is_force, ProcessId::Invalid());
      }
    }
    std::erase(active_hdl_mirror_eval_, id);
  }
  --hdl_mirror_eval_depth_;
}

void Kernel::Impl::PropagateHdlMirrorsOnSignalChange(const ir::SimDesign& design,
                                                     StateBuffer& state, SignalId sig) {
  if (hdl_mirror_by_src_sig_.empty()) {
    return;
  }
  const auto it = hdl_mirror_by_src_sig_.find(sig.raw);
  if (it == hdl_mirror_by_src_sig_.end() || it->second.empty()) {
    return;
  }
  const std::vector<uint64_t> ids = it->second;
  PropagateHdlMirrorIds(design, state, ids);
}

void Kernel::Impl::PropagateHdlMirrorsOnArrayChange(const ir::SimDesign& design, StateBuffer& state,
                                                    ArrayId arr, uint32_t linear_idx) {
  if (hdl_mirror_by_src_arr_.empty()) {
    return;
  }
  const auto it = hdl_mirror_by_src_arr_.find(MakeMirrorArrKey(arr, linear_idx));
  if (it == hdl_mirror_by_src_arr_.end() || it->second.empty()) {
    return;
  }
  const std::vector<uint64_t> ids = it->second;
  PropagateHdlMirrorIds(design, state, ids);
}

void Kernel::Impl::ExecHdlXmrOpStmt(const ir::SimDesign& design, StateBuffer& state,
                                    const ir::HdlXmrOpIrStmt& stmt,
                                    const std::vector<Logic4>& locals, uint64_t now,
                                    ProcessId driver) {
  if (stmt.arg0 == nullptr) {
    return;
  }
  const std::string path0 = EvalExpr(design, state, *stmt.arg0, locals, now, 0).str;
  if (path0.empty()) {
    return;
  }

  switch (stmt.kind) {
    case ir::HdlXmrOpIrStmt::Kind::kForce:
    case ir::HdlXmrOpIrStmt::Kind::kDeposit: {
      if (stmt.arg1 == nullptr) {
        return;
      }
      const auto tgt = ResolveKernelHdlTarget(design, path0, stmt.caller_scope);
      if (!tgt.has_value()) {
        return;
      }
      const bool is_force = (stmt.kind == ir::HdlXmrOpIrStmt::Kind::kForce);
      const uint32_t w = TargetBitWidth(design, *tgt);
      const EvalVal val = EvalExpr(design, state, *stmt.arg1, locals, now, 0, w);
      if (is_force) {
        RemoveHdlMirrorsForTarget(*tgt);
      }
      WriteHdlTargetValue(design, state, *tgt, val.logic, is_force, driver);
      return;
    }
    case ir::HdlXmrOpIrStmt::Kind::kRelease: {
      const auto tgt = ResolveKernelHdlTarget(design, path0, stmt.caller_scope);
      if (!tgt.has_value()) {
        return;
      }
      RemoveHdlMirrorsForTarget(*tgt);
      if (tgt->arr.IsValid()) {
        (void)ApplyReleaseArrayElem(design, state, tgt->arr, tgt->linear_idx);
      } else if (tgt->sig.IsValid() && !tgt->from_collapsed_input_alias) {
        if (tgt->is_slice) {
          (void)ApplyReleaseSlice(design, state, tgt->sig, tgt->slice_lsb, tgt->slice_width,
                                  driver);
        } else {
          (void)ApplyRelease(design, state, tgt->sig, driver);
        }
      }
      return;
    }
    case ir::HdlXmrOpIrStmt::Kind::kMirror:
    case ir::HdlXmrOpIrStmt::Kind::kMirrorForce: {
      if (stmt.arg1 == nullptr) {
        return;
      }
      const std::string path1 = EvalExpr(design, state, *stmt.arg1, locals, now, 0).str;
      if (path1.empty()) {
        return;
      }
      const auto src = ResolveKernelHdlTarget(design, path0, stmt.caller_scope);
      const auto dst = ResolveKernelHdlTarget(design, path1, stmt.caller_scope);
      if (!src.has_value() || !dst.has_value() || TargetsIdentical(*src, *dst)) {
        return;
      }
      const bool is_force = (stmt.kind == ir::HdlXmrOpIrStmt::Kind::kMirrorForce);
      RemoveHdlMirrorsForTarget(*dst);
      const uint64_t id = next_hdl_mirror_id_++;
      active_hdl_mirrors_.push_back(
          ActiveHdlMirror{.id = id, .src = *src, .dst = *dst, .is_force = is_force});
      if (src->arr.IsValid()) {
        hdl_mirror_by_src_arr_[MakeMirrorArrKey(src->arr, src->linear_idx)].push_back(id);
      } else if (src->sig.IsValid()) {
        hdl_mirror_by_src_sig_[src->sig.raw].push_back(id);
        SetSignalHookFlag(src->sig, kHookDynamicWaiterOrAssignForce);
      }
      PropagateHdlMirrorIds(design, state, {id});
      return;
    }
  }
}

}  // namespace svpp::sim
