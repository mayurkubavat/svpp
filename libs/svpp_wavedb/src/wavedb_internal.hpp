// =============================================================================
// libs/svpp_wavedb/src/wavedb_internal.hpp — Private WaveDb Shared Helpers
// =============================================================================
//
// @file wavedb_internal.hpp
// @brief Shared formatting, hierarchy-tree, array-suffix, and timed-event
//        sorting utilities used across `wavedb.cpp`, `wavedb_vcd.cpp`,
//        `wavedb_json.cpp`, `wavedb_evidence.cpp`, `fst_writer.cpp`, and
//        `fst_recorder.cpp`.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/wavedb/wavedb.hpp"

namespace svpp::wavedb::detail {

/// Compact SV literal formatter for 4-state `Logic4` values.
std::string FormatSvValue(const Logic4& v);

/// Analyzes `X`/`Z` bit presence, total count, and up to `max_bits` indices.
void AnalyzeXz(const Logic4& v, bool& has_x, bool& has_z, uint32_t& count,
               std::vector<uint32_t>& bits, size_t max_bits = 32);

/// Formats a `SourceLoc` against `design.files`.
std::string FormatLoc(const ir::SimDesign& design, SourceLoc loc);

/// Formats multidimensional unpacked array indices (`[i0][i1]...`) for linear element `k`.
std::string FormatArrayElementSuffix(const ir::SimArray& arr, uint32_t linear_idx);

/// Flattened transition coordinate for deterministic VCD/FST export sorting.
struct TimedEvent {
  uint64_t time = 0;
  uint32_t delta = 0;
  uint32_t sig_idx = 0;
  size_t tx_idx = 0;
};

/// Collects and sorts all transitions of visible signals matching `filter` in
/// deterministic `(time, delta, sig_idx, tx_idx)` order.
std::vector<TimedEvent> CollectSortedTimedEvents(const std::vector<WaveSignalRecord>& signals,
                                                 const FstDumpFilter& filter);

/// Hierarchical scope/signal tree shared by VCD and FST exporters.
struct HierNode {
  std::string name;
  std::vector<std::unique_ptr<HierNode>> children;
  std::unordered_map<std::string, size_t> child_index;
  struct VarEntry {
    std::string leaf_name;
    uint32_t width = 1;
    bool is_wire = false;
    bool is_real = false;
    uint32_t orig_index = 0;
    std::optional<uint32_t> enum_handle;
    std::vector<WaveStructField> packed_struct_fields;
  };
  std::vector<VarEntry> vars;
};

/// Inserts a dotted hierarchical signal path into a `HierNode` tree.
void InsertSignalIntoTree(HierNode& root, std::string_view full_path, uint32_t width, bool is_wire,
                          uint32_t orig_index, bool is_real = false,
                          std::optional<uint32_t> enum_handle = std::nullopt,
                          std::vector<WaveStructField> packed_struct_fields = {});

/// Converts `SimDesign::enums` into `WaveEnumTable` descriptors for WaveDb and FST export.
std::vector<WaveEnumTable> BuildWaveEnumTablesFromDesign(const ir::SimDesign& design);

/// Converts a `SimSignal`'s packed struct fields into `WaveStructField` descriptors.
std::vector<WaveStructField> BuildWaveStructFields(const ir::SimSignal& sig);

}  // namespace svpp::wavedb::detail
