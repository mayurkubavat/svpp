// =============================================================================
// svpp_ir/src/relocate_internal.hpp — Internal Clone & Link Helpers for Relocation
// =============================================================================

/// @file relocate_internal.hpp
/// @brief Private deep-clone and shared pure-IR linking helper routines shared
///        between `relocate_clone.cpp`, `relocate_link.cpp`, and
///        `relocate_partition_link.cpp`.

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/relocate.hpp"

namespace svpp::ir {

/// @brief Deep-clones a complete move-only `SimDesign` including all IR trees.
[[nodiscard]] SimDesign CloneSimDesign(const SimDesign& src);

/// @brief Deep-clones a single `SimProcess` and its owned statement/expression trees.
[[nodiscard]] SimProcess CloneSimProcess(const SimProcess& src);

/// @brief Deep-clones a single `SimSubprogram` and its body statement trees.
[[nodiscard]] SimSubprogram CloneSimSubprogram(const SimSubprogram& src);

/// @brief Deep-clones a single `SimCovergroup` and its runtime expression trees.
[[nodiscard]] SimCovergroup CloneSimCovergroup(const SimCovergroup& src);

namespace reloc_detail {

template <class T>
inline void AppendMove(std::vector<T>& dst, std::vector<T>& src) {
  dst.reserve(dst.size() + src.size());
  for (T& x : src) {
    dst.push_back(std::move(x));
  }
}

template <class T>
inline void SpliceStrong(std::vector<T>& dst, std::vector<T>& src) {
  for (T& x : src) {
    dst[x.id.Index()] = std::move(x);
  }
}

template <class T>
inline void SpliceU32(std::vector<T>& dst, std::vector<T>& src) {
  for (T& x : src) {
    dst[x.id] = std::move(x);
  }
}

[[nodiscard]] inline std::unexpected<Error> ElabErr(std::string msg) {
  return std::unexpected(Error::Make(ErrorCode::kElaboration, std::move(msg)));
}

[[nodiscard]] inline bool IsUnitPath(std::string_view p) noexcept {
  return p.starts_with("$unit::") ||
         (p.starts_with("__svpp_sfcu_unit_") && p.find("::") != std::string_view::npos);
}

[[nodiscard]] inline bool IsUnitScopePath(std::string_view p) noexcept {
  return p == "$unit" || p.starts_with("$unit.") || IsUnitPath(p) ||
         p.starts_with("__svpp_sfcu_unit_");
}

[[nodiscard]] inline bool IsPkgPath(std::string_view p) noexcept {
  return p.find("::") != std::string_view::npos && !IsUnitPath(p);
}

[[nodiscard]] inline std::string RenameUnitWithPrefix(std::string_view p,
                                                      std::string_view prefix) {
  if (p.starts_with("$unit::")) {
    return std::string(prefix) + "::" + std::string(p.substr(7u));
  }
  return std::string(prefix) + "_" + std::string(p);
}

[[nodiscard]] inline std::string RenameUnitScopePathWithPrefix(std::string_view p,
                                                               std::string_view prefix) {
  if (p == "$unit") {
    return std::string(prefix);
  }
  if (p.starts_with("$unit.")) {
    return std::string(prefix) + std::string(p.substr(5u));
  }
  return RenameUnitWithPrefix(p, prefix);
}

[[nodiscard]] inline std::string RenameUnitItemWithPrefix(std::string_view p,
                                                          std::string_view prefix) {
  if (IsUnitPath(p) || p.starts_with("$unit.")) {
    return RenameUnitScopePathWithPrefix(p, prefix);
  }
  return std::string(prefix) + "::" + std::string(p);
}

[[nodiscard]] inline std::optional<std::string_view> RelPath(std::string_view full,
                                                             std::string_view root) noexcept {
  if (full == root) {
    return std::string_view{};
  }
  if (full.size() > root.size() && full.starts_with(root) && full[root.size()] == '.') {
    return full.substr(root.size() + 1u);
  }
  return std::nullopt;
}

[[nodiscard]] inline NetKind MergeNetKind(NetKind a, NetKind b) noexcept {
  if (a == NetKind::kSupply0 || b == NetKind::kSupply0) {
    return NetKind::kSupply0;
  }
  if (a == NetKind::kSupply1 || b == NetKind::kSupply1) {
    return NetKind::kSupply1;
  }
  return (a == NetKind::kVar || a == NetKind::kWire) ? ((b == NetKind::kVar) ? a : b) : a;
}

[[nodiscard]] inline bool SameArrayDims(const std::vector<ArrayDimInfo>& a,
                                        const std::vector<ArrayDimInfo>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].left != b[i].left || a[i].right != b[i].right || a[i].count != b[i].count) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline bool ParamTextMatches(std::string_view expected, const Logic4& actual) {
  const auto u32 =
      (actual.IsKnown() && actual.IsSigned() && actual.Width() == 32u) ? actual.ToU64() : std::nullopt;
  if (u32 && expected == std::to_string(static_cast<int32_t>(*u32))) {
    return true;
  }
  const std::string compact = actual.FormatCompactSv();
  if (actual.IsSigned()) {
    std::string signed_compact = compact;
    if (const size_t tick = signed_compact.find('\''); tick != std::string::npos) {
      signed_compact.insert(tick + 1u, 1u, 's');
    }
    if (expected == signed_compact) {
      return true;
    }
  } else if (expected == compact) {
    return true;
  }
  if (expected.find('\'') != std::string_view::npos) {
    if (const auto parsed = Logic4::ParseSvLiteral(expected); parsed.has_value()) {
      return parsed->Width() == actual.Width() && parsed->IsSigned() == actual.IsSigned() &&
             *parsed == actual;
    }
    return false;
  }
  if (!actual.IsKnown()) {
    return false;
  }
  const auto u = actual.ToU64();
  if (!u.has_value()) {
    return false;
  }
  if (expected == std::to_string(*u)) {
    return true;
  }
  if (actual.IsSigned() && actual.Width() >= 1u && actual.Width() <= 64u) {
    const uint64_t sign_bit = uint64_t{1} << (actual.Width() - 1u);
    const uint64_t mask =
        (actual.Width() == 64u) ? ~uint64_t{0} : ((uint64_t{1} << actual.Width()) - 1u);
    const uint64_t raw = *u & mask;
    if (expected ==
        std::to_string(static_cast<int64_t>((raw & sign_bit) ? (raw | ~mask) : raw))) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] inline bool StmtTargetsOnly(const IrStmt* st,
                                          const std::unordered_set<uint32_t>& sigs,
                                          const std::unordered_set<uint32_t>& arrs) noexcept {
  if (!st) {
    return false;
  }
  bool saw = false;
  bool all_ok = true;
  auto check = [&](auto&& self, const IrStmt* s) -> void {
    if (!s || !all_ok) {
      return;
    }
    if (const auto* blk = std::get_if<BlockIrStmt>(&s->node)) {
      for (const IrStmtPtr& sub : blk->stmts) {
        self(self, sub.get());
      }
    } else if (const auto* fr = std::get_if<ForIrStmt>(&s->node)) {
      self(self, fr->body.get());
    } else if (const auto* asn = std::get_if<AssignIrStmt>(&s->node)) {
      saw = true;
      if (const auto* sl = std::get_if<SignalLval>(&asn->lhs.target)) {
        if (!sl->signal.IsValid() || !sigs.contains(sl->signal.raw)) {
          all_ok = false;
        }
      } else if (const auto* al = std::get_if<std::unique_ptr<ArrayLval>>(&asn->lhs.target)) {
        if (!(*al) || !(*al)->array.IsValid() || !arrs.contains((*al)->array.raw)) {
          all_ok = false;
        }
      } else if (const auto* arl = std::get_if<ArrayRefLval>(&asn->lhs.target)) {
        if (!arl->array.IsValid() || !arrs.contains(arl->array.raw)) {
          all_ok = false;
        }
      } else if (const auto* hl = std::get_if<std::unique_ptr<HvlIndexLval>>(&asn->lhs.target)) {
        if (!(*hl) || !(*hl)->handle_sig.IsValid() || !sigs.contains((*hl)->handle_sig.raw)) {
          all_ok = false;
        }
      } else {
        all_ok = false;
      }
    } else if (!std::holds_alternative<NopStmt>(s->node)) {
      all_ok = false;
    }
  };
  check(check, st);
  return saw && all_ok;
}

inline void CollectStmtWriteSignals(const IrStmt* st, std::vector<SignalId>& out) {
  if (!st) {
    return;
  }
  if (const auto* blk = std::get_if<BlockIrStmt>(&st->node)) {
    for (const IrStmtPtr& sub : blk->stmts) {
      CollectStmtWriteSignals(sub.get(), out);
    }
  } else if (const auto* fr = std::get_if<ForIrStmt>(&st->node)) {
    CollectStmtWriteSignals(fr->body.get(), out);
  } else if (const auto* asn = std::get_if<AssignIrStmt>(&st->node)) {
    if (const auto* sl = std::get_if<SignalLval>(&asn->lhs.target); sl && sl->signal.IsValid()) {
      out.push_back(sl->signal);
    } else if (const auto* hl = std::get_if<std::unique_ptr<HvlIndexLval>>(&asn->lhs.target);
               hl && (*hl) && (*hl)->handle_sig.IsValid()) {
      out.push_back((*hl)->handle_sig);
    }
  }
}

inline void DedupSignalIds(std::vector<SignalId>& v) {
  std::sort(v.begin(), v.end(), [](SignalId a, SignalId b) { return a.raw < b.raw; });
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

inline void RebuildGateSwitchMaps(GateSwitchIR& gs) {
  gs.net_meta_by_net.clear();
  gs.driver_meta_by_key.clear();
  gs.driver_meta_by_proc.clear();
  for (size_t i = 0; i < gs.net_meta.size(); ++i) {
    if (gs.net_meta[i].net.IsValid()) {
      gs.net_meta_by_net[gs.net_meta[i].net.raw] = i;
    }
  }
  for (size_t i = 0; i < gs.driver_meta.size(); ++i) {
    const auto& dm = gs.driver_meta[i];
    if (dm.net.IsValid() && dm.driver.IsValid()) {
      gs.driver_meta_by_key[GateSwitchIR::MakeDriverKey(dm.net, dm.driver)] = i;
    }
    if (dm.proc.IsValid()) {
      gs.driver_meta_by_proc[dm.proc.raw] = i;
    }
  }
}

[[nodiscard]] inline uint32_t MapSubprogramId(uint32_t id,
                                              const IdRelocationTable& reloc) noexcept {
  const auto it = reloc.subprogram_overrides.find(id);
  return (it != reloc.subprogram_overrides.end()) ? it->second : (id + reloc.subprogram_offset);
}

inline void MergeNet(const SimNet& p_net, SimNet& dst_net, uint32_t file_off,
                     IdRelocationTable& reloc) {
  const auto drv_base = static_cast<uint32_t>(dst_net.drivers.size());
  dst_net.kind = MergeNetKind(dst_net.kind, p_net.kind);
  if (!dst_net.resolution_fn && p_net.resolution_fn) {
    dst_net.resolution_fn = MapSubprogramId(*p_net.resolution_fn, reloc);
  }
  for (NetDriverSlot d : p_net.drivers) {
    if (d.id.IsValid()) {
      d.id = DriverId(drv_base + d.id.raw);
    }
    if (d.loc.file != 0u) {
      d.loc.file += file_off;
    }
    if (d.loc.expansion_file != 0u) {
      d.loc.expansion_file += file_off;
    }
    dst_net.drivers.push_back(d);
  }
  reloc.net_driver_overrides[p_net.id.raw] = {dst_net.id, DriverId(drv_base)};
  reloc.net_overrides[p_net.id.raw] = dst_net.id;
}

struct PartitionState {
  SimDesign base;
  ScopeId root_id = ScopeId::Invalid();
  std::string root_path;
  IdRelocationTable global_reloc;
  std::unordered_set<uint32_t> inst_scopes;
  std::unordered_set<uint32_t> global_sigs;
  std::unordered_set<uint32_t> global_arrs;
  std::unordered_set<uint32_t> global_nets;
  std::unordered_set<uint32_t> global_subs;
  std::unordered_set<uint32_t> global_cgs;
  std::unordered_set<uint32_t> global_procs;
  uint32_t inst_proc_count = 0u;
  std::unordered_map<std::string, ScopeId> scope_by_rel;
  std::unordered_map<std::string, SignalId> sig_by_rel;
  std::unordered_map<std::string, ArrayId> arr_by_rel;
  std::unordered_map<std::string, uint32_t> cb_by_key;
};

struct HostGlobalIndex {
  std::unordered_map<std::string, ScopeId> scopes;
  std::unordered_map<std::string, SignalId> signals;
  std::unordered_map<std::string, ArrayId> arrays;
  std::unordered_map<std::string, uint32_t> enums;
  std::unordered_map<std::string, uint32_t> subs;
};

[[nodiscard]] HostGlobalIndex BuildHostGlobalIndex(const SimDesign& d);
[[nodiscard]] Status DedupAndStagePartitionGlobals(PartitionState& part, size_t part_idx,
                                                   SimDesign& merged, HostGlobalIndex& host_idx,
                                                   uint32_t& deduped_pkg_syms);

}  // namespace reloc_detail
}  // namespace svpp::ir
