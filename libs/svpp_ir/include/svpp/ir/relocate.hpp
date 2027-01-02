// =============================================================================
// svpp/ir/relocate.hpp — Pure-IR Relocation, Timescale Rescaling & MSIE-Lite
//                        Primary + Overlay Linker
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Provides format-neutral, AST-independent `SimDesign` transformation passes
// enabling Multi-Snapshot Incremental Elaboration (MSIE-Lite):
//
//   1. `StampMissingTimescales()` stamps the design default timescale onto all
//      scopes and subprograms that lack an explicit timescale so merging two
//      designs never leaks default timescales across snapshot boundaries.
//   2. `RescaleDesignTimescale()` refines a design's global precision exponent
//      and rescales all pre-scaled clocking skews, GLS timing scales, and
//      gate/switch delay scales.
//   3. `RemapSimDesignIds()` exhaustively relocates all 16 dense/sparse ID
//      spaces and hierarchical paths while preserving template-relative slots
//      (`kTemplateSlotBit`).
//   4. `LinkPrimaryAndOverlay()` deterministically mounts an immutable primary
//      DUT `SimDesign` into one or more stub instances inside a TB overlay
//      `SimDesign`, merging boundary `inout` nets, deduplicating shared package
//      symbols, isolating `$unit` symbols, reparenting `bind` scopes, and
//      preserving `is_var_init` startup ordering.
// =============================================================================

/// @file relocate.hpp
/// @brief Pure-IR timescale rescaling, 16-ID relocation, and MSIE-Lite primary
///        plus testbench overlay linking for `SimDesign`.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// @brief Stamps `design.timescale` onto every `SimScope` and `SimSubprogram`
///        where `!has_timescale` so merging two designs with different default
///        timescales never leaks across snapshot boundaries.
/// @param design Simulation design IR modified in place.
void StampMissingTimescales(SimDesign& design);

/// @brief Refines `design.timescale.precision_exp` to @p target_precision_exp
///        and rescales all pre-scaled clocking skews, GLS scales, and
///        gate/switch delay scales.
///
/// Requires `target_precision_exp <= design.timescale.precision_exp` and
/// `design.timescale.precision_exp - target_precision_exp <= 18`.
/// When `target_precision_exp == design.timescale.precision_exp`, this is a
/// no-op returning `OkStatus()`.
/// @param design Simulation design IR modified in place.
/// @param target_precision_exp Target finest global precision exponent (base-10 seconds).
/// @return `OkStatus()` on success, or `ErrorCode::kInvalidOption` if the
///         target precision is coarser than current or exceeds scaling bounds.
[[nodiscard]] Status RescaleDesignTimescale(SimDesign& design, int32_t target_precision_exp);

/// @brief Relocation offsets, sparse overrides, and path reprefixing rules for
///        `RemapSimDesignIds()`.
///
/// Additive base offsets apply to every valid concrete ID that does not match
/// a sparse override. `FileId` is 1-based (`0` stays `0`), all `Invalid()` IDs
/// stay `Invalid()`, and template-relative signal/array slots carrying
/// `kTemplateSlotBit` inside expressions, statements, and lvalues are never
/// remapped.
struct IdRelocationTable {
  uint32_t file_offset = 0;        ///< Additive offset for non-zero 1-based `FileId`s.
  uint32_t scope_offset = 0;       ///< Additive base offset for `ScopeId`.
  uint32_t signal_offset = 0;      ///< Additive base offset for concrete `SignalId`.
  uint32_t alias_offset = 0;       ///< Additive base offset for `SimScope::signal_aliases`.
  uint32_t array_offset = 0;       ///< Additive base offset for concrete `ArrayId`.
  uint32_t net_offset = 0;         ///< Additive base offset for `NetId`.
  uint32_t process_offset = 0;     ///< Additive base offset for `ProcessId`.
  uint32_t template_offset = 0;    ///< Additive base offset for `TemplateId`.
  uint32_t subprogram_offset = 0;  ///< Additive base offset for `SimSubprogram` IDs.
  uint32_t class_offset = 0;       ///< Additive base offset for `ClassId`.
  uint32_t enum_offset = 0;        ///< Additive base offset for `SimEnumDef` IDs.
  uint32_t covergroup_offset = 0;  ///< Additive base offset for `SimCovergroup` IDs.
  uint32_t clocking_offset = 0;    ///< Additive base offset for `SimClockingBlock` IDs.
  uint32_t assertion_offset = 0;   ///< Additive base offset for `SimConcurrentAssert` IDs.
  uint32_t udp_def_offset = 0;     ///< Additive base offset for `GlsTimingIR::udp_defs` indices.

  /// Sparse explicit `ScopeId::raw -> ScopeId` overrides.
  std::unordered_map<uint32_t, ScopeId> scope_overrides;
  /// Sparse explicit `SignalId::raw -> SignalId` overrides.
  std::unordered_map<uint32_t, SignalId> signal_overrides;
  /// Sparse explicit `ArrayId::raw -> ArrayId` overrides.
  std::unordered_map<uint32_t, ArrayId> array_overrides;
  /// Per-net merge overrides keyed by original `NetId::raw`, mapping to
  /// `(target_net, driver_id_base_offset)` so `(old_net, d)` relocates to
  /// `(target_net, DriverId(d.raw + driver_id_base_offset.raw))`.
  std::unordered_map<uint32_t, std::pair<NetId, DriverId>> net_driver_overrides;
  /// Sparse explicit `NetId::raw -> NetId` overrides.
  std::unordered_map<uint32_t, NetId> net_overrides;
  /// Sparse explicit `subprogram_id -> subprogram_id` overrides.
  std::unordered_map<uint32_t, uint32_t> subprogram_overrides;
  /// Sparse explicit `ClassId::raw -> ClassId` overrides.
  std::unordered_map<uint32_t, ClassId> class_overrides;
  /// Sparse explicit `enum_id -> enum_id` overrides.
  std::unordered_map<uint32_t, uint32_t> enum_overrides;
  /// Sparse explicit `clocking_block_id -> clocking_block_id` overrides.
  std::unordered_map<uint32_t, uint32_t> clocking_overrides;
  /// Sparse explicit `covergroup_id -> covergroup_id` overrides.
  std::unordered_map<uint32_t, uint32_t> covergroup_overrides;
  /// Sparse explicit `udp_def_idx -> udp_def_idx` overrides.
  std::unordered_map<uint32_t, uint32_t> udp_def_overrides;

  /// Optional source root hierarchical path prefix to rewrite (empty disables reprefixing).
  std::string old_root_prefix;
  /// Replacement hierarchical path prefix paired with `old_root_prefix`.
  std::string new_root_prefix;
};

/// @brief Exhaustively relocates all 16 ID spaces, sparse dimension/lookup maps,
///        and hierarchical paths in @p design according to @p reloc.
///
/// Preserves template-relative slots (`IsTemplateSignalSlot`/`IsTemplateArraySlot`)
/// inside IR trees while remapping concrete IDs inside `SimScope::template_sig_table`
/// and `SimScope::template_arr_table`. Package (`pkg::*`) and compilation-unit
/// (`$unit::*`) paths are excluded from hierarchical path reprefixing.
/// @param design Simulation design IR modified in place.
/// @param reloc Offsets, sparse overrides, and optional root path reprefix rule.
void RemapSimDesignIds(SimDesign& design, const IdRelocationTable& reloc);

/// @brief Options controlling MSIE-Lite primary + overlay linking.
struct LinkSplitOptions {
  std::string primary_top_module;  ///< Module name of the primary DUT snapshot.
  /// Optional per-instance expected parameter verification metadata.
  std::unordered_map<std::string, std::string> primary_resolved_params;
};

/// @brief Result and telemetry from linking a primary DUT snapshot with a TB overlay.
struct LinkSplitResult {
  SimDesign design;                ///< Linked runnable simulation design.
  uint32_t mounted_instances = 0;  ///< Number of stub DUT instances replaced by primary.
  uint32_t remapped_signals = 0;   ///< Number of stub signals/XMRs mapped to primary signals.
  uint32_t merged_inout_nets = 0;  ///< Number of boundary `inout` nets merged.
  uint32_t deduped_pkg_syms = 0;   ///< Shared package signals/subprograms/classes deduplicated.
};

/// @brief Links an immutable primary DUT `SimDesign` into a TB overlay `SimDesign`
///        that instantiated empty-body stub(s) of `opts.primary_top_module`.
/// @param primary_dut Immutable primary DUT `SimDesign` snapshot.
/// @param tb_overlay Testbench overlay `SimDesign` containing stub instance(s) of the primary.
/// @param opts Linking options specifying the primary top module and optional parameter metadata.
/// @return `LinkSplitResult` with the linked runnable `SimDesign` and telemetry, or an error
///         status when no stub instance matches or a shared package symbol is incompatible.
[[nodiscard]] Result<LinkSplitResult> LinkPrimaryAndOverlay(const SimDesign& primary_dut,
                                                            SimDesign&& tb_overlay,
                                                            const LinkSplitOptions& opts);

/// @brief Specification for mounting one cached module partition into one or more
///        explicit stub instance paths inside a host skeleton `SimDesign`.
struct PartitionMountSpec {
  /// Immutable cached `SimDesign` for this module specialization (non-owning).
  const SimDesign* partition_design = nullptr;
  /// Module name of the partition root scope.
  std::string module_name;
  /// Explicit hierarchical full paths of stub scopes in `host_skeleton` to replace.
  std::vector<std::string> target_stub_full_paths;
  /// Expected resolved parameter key-value strings checked against stub and root `localparams`.
  std::unordered_map<std::string, std::string> expected_params;
};

/// @brief Execution options controlling `LinkModulePartitions()`.
struct LinkPartitionsOptions {
  /// Worker concurrency limit (`0` = automatic hardware concurrency, `1` = deterministic serial).
  uint32_t max_jobs = 0u;
};

/// @brief Linked design and telemetry produced by `LinkModulePartitions()`.
struct LinkPartitionsResult {
  SimDesign design;                 ///< Linked runnable simulation design.
  uint32_t mounted_partitions = 0;  ///< Number of distinct partition specs mounted.
  uint32_t mounted_instances = 0;   ///< Total stub instances replaced across all partitions.
  uint32_t remapped_signals = 0;    ///< Total stub signals/XMRs mapped to partition signals.
  uint32_t merged_inout_nets = 0;   ///< Total boundary `inout` nets merged into host nets.
  uint32_t deduped_pkg_syms = 0;    ///< Shared package symbols deduplicated against host.
};

/// @brief Links one or more cached module partition `SimDesign`s into a host skeleton
///        `SimDesign` in a single deterministic pass with optional parallel clone/remap.
///
/// Mount tasks are sorted canonically by stub full path so serial (`max_jobs = 1`) and
/// parallel (`max_jobs != 1`) runs produce bit-identical `SimDesign` output.
/// @param host_skeleton Host skeleton `SimDesign` containing empty-body stubs at each target path.
/// @param mounts Partition mount specifications binding each partition to explicit stub paths.
/// @param opts Parallelism and linking options.
/// @return `LinkPartitionsResult` with the linked runnable `SimDesign` and telemetry, or an
///         error status on missing/duplicate stub paths, parameter mismatch, incompatible
///         package symbols, or unbound top-level ports.
[[nodiscard]] Result<LinkPartitionsResult> LinkModulePartitions(
    SimDesign&& host_skeleton, std::span<const PartitionMountSpec> mounts,
    const LinkPartitionsOptions& opts = {});

}  // namespace svpp::ir
