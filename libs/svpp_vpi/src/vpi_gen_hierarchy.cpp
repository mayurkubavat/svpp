// =============================================================================
// libs/svpp_vpi/src/vpi_gen_hierarchy.cpp — Generate-Scope Hierarchy Builder
// =============================================================================
//
// @file vpi_gen_hierarchy.cpp
// @brief Synthesizes IEEE 1800-2023 §37 `vpiGenScopeArray` and `vpiGenScope`
//        hierarchy nodes from elaborated generate-prefixed signal/array names.
//
// Invariants:
//   - Every synthesized `GenScopeArrayNode` and `GenScopeNode` records its
//     owning `ScopeId` so IEEE 1735 IP-protection checks apply uniformly.
//   - `scope_ids` inside every `GenScopeArrayNode` are sorted ascending by
//     `gen_index` for deterministic VPI iteration.
// =============================================================================

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

struct ParsedGenPrefix {
  std::string_view array_name;
  int32_t gen_index = 0;
  std::string_view rest;
};

std::optional<ParsedGenPrefix> SplitGenPrefix(std::string_view name) {
  const size_t lb = name.find('[');
  if (lb == std::string_view::npos || lb == 0u) {
    return std::nullopt;
  }
  const size_t rb = name.find(']', lb + 1u);
  if (rb == std::string_view::npos || rb + 1u >= name.size() || name[rb + 1u] != '.') {
    return std::nullopt;
  }
  const std::string_view idx_sv = name.substr(lb + 1u, rb - lb - 1u);
  int32_t idx = 0;
  const auto [ptr, ec] = std::from_chars(idx_sv.data(), idx_sv.data() + idx_sv.size(), idx);
  if (ec != std::errc{} || ptr != idx_sv.data() + idx_sv.size()) {
    return std::nullopt;
  }
  return ParsedGenPrefix{
      .array_name = name.substr(0u, lb),
      .gen_index = idx,
      .rest = name.substr(rb + 2u),
  };
}

}  // namespace

void VpiSession::Impl::BuildGenScopeHierarchy() {
  auto get_or_create_array = [&](std::vector<uint32_t>& parent_list, ScopeId owner_sc,
                                 vpiHandle parent_hdl, const std::string& parent_path,
                                 std::string_view arr_name) -> uint32_t {
    for (uint32_t aid : parent_list) {
      if (gen_arrays[aid].name == arr_name) {
        return aid;
      }
    }
    const auto aid = static_cast<uint32_t>(gen_arrays.size());
    GenScopeArrayNode node;
    node.id = aid;
    node.owner_scope = owner_sc;
    node.parent_scope = parent_hdl;
    node.name = std::string(arr_name);
    node.full_path = parent_path + "." + node.name;
    node.left_idx = std::numeric_limits<int32_t>::max();
    node.right_idx = std::numeric_limits<int32_t>::min();
    gen_arrays.push_back(std::move(node));
    vpiHandle h = AllocStatic(HandleKind::kGenScopeArray, aid);
    gen_array_handles.push_back(h);
    gen_by_path.emplace(gen_arrays[aid].full_path, h);
    parent_list.push_back(aid);
    return aid;
  };

  auto get_or_create_gen_scope = [&](uint32_t aid, ScopeId owner_sc, int32_t gen_idx) -> uint32_t {
    for (uint32_t gid : gen_arrays[aid].scope_ids) {
      if (gen_scopes[gid].gen_index == gen_idx) {
        return gid;
      }
    }
    const auto gid = static_cast<uint32_t>(gen_scopes.size());
    GenScopeNode gs;
    gs.id = gid;
    gs.array_id = aid;
    gs.owner_scope = owner_sc;
    gs.gen_index = gen_idx;
    gs.parent_scope = gen_array_handles[aid];
    gs.name = gen_arrays[aid].name + "[" + std::to_string(gen_idx) + "]";
    gs.full_path = gen_arrays[aid].full_path + "[" + std::to_string(gen_idx) + "]";
    gen_scopes.push_back(std::move(gs));
    vpiHandle h = AllocStatic(HandleKind::kGenScope, gid);
    gen_scope_handles.push_back(h);
    gen_by_path.emplace(gen_scopes[gid].full_path, h);
    gen_arrays[aid].scope_ids.push_back(gid);
    gen_arrays[aid].left_idx = std::min(gen_arrays[aid].left_idx, gen_idx);
    gen_arrays[aid].right_idx = std::max(gen_arrays[aid].right_idx, gen_idx);
    return gid;
  };

  auto insert_entry = [&](ScopeId owner_sc, uint32_t sc_idx, std::string_view raw_name,
                          vpiHandle leaf_hdl, bool is_array) -> bool {
    auto split = SplitGenPrefix(raw_name);
    if (!split.has_value()) {
      return false;
    }
    std::vector<uint32_t>* cur_list = &scope_gen_arrays[sc_idx];
    vpiHandle cur_parent = scope_handles[sc_idx];
    std::string cur_path = design.scopes[sc_idx].full_path;
    uint32_t cur_gid = 0;

    while (split.has_value()) {
      const uint32_t aid =
          get_or_create_array(*cur_list, owner_sc, cur_parent, cur_path, split->array_name);
      cur_gid = get_or_create_gen_scope(aid, owner_sc, split->gen_index);
      cur_path = gen_scopes[cur_gid].full_path;
      cur_parent = gen_scope_handles[cur_gid];
      cur_list = &gen_scopes[cur_gid].child_gen_arrays;
      const std::string_view next_rest = split->rest;
      auto next_split = SplitGenPrefix(next_rest);
      if (!next_split.has_value()) {
        if (is_array) {
          gen_scopes[cur_gid].arrays.push_back(
              GenScopeEntry{.local_name = std::string(next_rest), .handle = leaf_hdl});
        } else {
          gen_scopes[cur_gid].signals.push_back(
              GenScopeEntry{.local_name = std::string(next_rest), .handle = leaf_hdl});
        }
        break;
      }
      split = next_split;
    }
    return true;
  };

  for (const ir::SimScope& sc : design.scopes) {
    const auto sc_idx = static_cast<uint32_t>(sc.id.Index());
    for (SignalId sid : sc.signals) {
      const auto sidx = static_cast<uint32_t>(sid.Index());
      if (insert_entry(sc.id, sc_idx, design.signals[sidx].name, signal_handles[sidx], false)) {
        signal_in_gen_scope[sidx] = true;
      }
    }
    for (ArrayId aid : sc.arrays) {
      const auto aidx = static_cast<uint32_t>(aid.Index());
      if (insert_entry(sc.id, sc_idx, design.arrays[aidx].name, array_handles[aidx], true)) {
        array_in_gen_scope[aidx] = true;
      }
    }
  }

  for (GenScopeArrayNode& arr : gen_arrays) {
    std::ranges::sort(arr.scope_ids, [&](uint32_t a, uint32_t b) {
      return gen_scopes[a].gen_index < gen_scopes[b].gen_index;
    });
  }
}

}  // namespace svpp::vpi
