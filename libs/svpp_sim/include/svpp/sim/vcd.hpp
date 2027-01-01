// =============================================================================
// svpp/sim/vcd.hpp — IEEE 1800-2023 §21.7 Value Change Dump (VCD) Writer
// =============================================================================

/// @file vcd.hpp
/// @brief IEEE 1800-2023 §21.7 Value Change Dump (VCD) streaming writer
///        (`svpp::sim::VcdWriter`) and `$dumpvars` scope-filtering rules
///        (`svpp::sim::VcdDumpRule`).
///
/// Streams hierarchical `$scope` / `$var` headers and Postponed value-change
/// records (`#time`, scalar `0!`, vector `b1010 "`, real `r1.5 #`) to disk with
/// compact base-94 ASCII VCD identifiers, supporting IEEE 1735-2014 IP
/// redaction, scoped `$dumpvars(level, scope...)` filtering, `$dumpoff` /
/// `$dumpon` gating, `$dumplimit(bytes)` hard size caps, `$dumpflush`, and
/// multidimensional unpacked array element capture.

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// @brief Single `$dumpvars(depth, target)` inclusion rule.
struct VcdDumpRule {
  uint32_t depth = 0;  ///< `0` = all levels under `target`; `1` = direct signals in `target` only.
  std::string target;  ///< Empty = entire design; otherwise hierarchical scope or signal path.
};

/// @brief Streaming IEEE 1800-2023 §21.7 Value Change Dump (VCD) file writer.
class VcdWriter {
 public:
  /// @brief Default constructor creating a closed VCD writer.
  VcdWriter() = default;

  /// @brief Destructor flushing and closing the underlying output stream if open.
  ~VcdWriter();

  /// @brief Deleted copy constructor.
  VcdWriter(const VcdWriter&) = delete;

  /// @brief Deleted copy assignment operator.
  VcdWriter& operator=(const VcdWriter&) = delete;

  /// @brief Opens @p path and writes the VCD timescale, `$scope`/`$var` hierarchy, and
  ///        `$enddefinitions` header for @p design filtered by @p rules.
  /// @param path Destination VCD file path.
  /// @param design Elaborated simulation design providing hierarchy and signal metadata.
  /// @param rules Optional `$dumpvars` filtering rules (empty includes the full design).
  /// @param max_array_elems Maximum unpacked array elements registered per array (`0` = unlimited).
  /// @return `OkStatus()` on success, or an I/O error status.
  [[nodiscard]] Status Open(const std::filesystem::path& path, const ir::SimDesign& design,
                            const std::vector<VcdDumpRule>& rules = {},
                            uint32_t max_array_elems = 65536u);

  /// @brief Writes the initial `$dumpvars` block at timestamp @p time for all included signals.
  /// @param time Initial simulation timestamp.
  /// @param values Initial 4-state signal values indexed by `SignalId`.
  void WriteInitial(uint64_t time, const std::vector<Logic4>& values);

  /// @brief Writes initial values for all included unpacked memory array elements.
  /// @param design Elaborated simulation design describing array dimensions.
  /// @param state Initial simulation `StateBuffer` holding array element values.
  void WriteInitialArrays(const ir::SimDesign& design, const StateBuffer& state);

  /// @brief Records a scalar/vector/real value change for signal @p id at @p time.
  /// @param time Current simulation timestamp.
  /// @param id Changed signal identifier.
  /// @param value New 4-state value of @p id.
  void RecordChange(uint64_t time, SignalId id, const Logic4& value);

  /// @brief Records a value change for flattened element @p linear_idx of unpacked array @p arr.
  /// @param time Current simulation timestamp.
  /// @param arr Changed array identifier.
  /// @param linear_idx Zero-based flattened element index.
  /// @param value New 4-state element value.
  void RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx, const Logic4& value);

  /// @brief Toggles `$dumpoff` / `$dumpon` recording state at @p time.
  /// @param enabled True for `$dumpon`; false for `$dumpoff`.
  /// @param time Current simulation timestamp.
  /// @param state Optional current `StateBuffer` used to emit re-sync values on `$dumpon`.
  void SetDumpEnabled(bool enabled, uint64_t time, const StateBuffer* state = nullptr);

  /// @brief Sets a hard maximum output byte limit (`$dumplimit`; `0` = unlimited).
  /// @param limit_bytes Maximum number of bytes to write before stopping output.
  void SetDumpLimitBytes(uint64_t limit_bytes) noexcept { dump_limit_bytes_ = limit_bytes; }

  /// @brief Enables or disables unpacked memory array declarations and value dumps.
  ///
  /// Must be called before `Open()` to omit unpacked array `$var` declarations from the header.
  ///
  /// @param include True to include unpacked memory arrays; false to exclude them.
  void SetIncludeMemories(bool include) noexcept { include_memories_ = include; }

  /// @brief Writes a `$dumpall` checkpoint of all included signals at @p time.
  /// @param time Current simulation timestamp.
  /// @param state Current `StateBuffer` holding effective signal values.
  void DumpAll(uint64_t time, const StateBuffer& state);

  /// @brief Flushes buffered VCD output to disk (`$dumpflush`).
  void Flush();

  /// @brief Flushes and closes the VCD file stream.
  void Close();

  /// @brief Returns true if the VCD output stream is currently open.
  /// @return True when open.
  [[nodiscard]] bool IsOpen() const noexcept { return file_.is_open(); }

  /// @brief Returns true if no I/O error has occurred on the VCD output stream.
  /// @return True when healthy (no latched write, flush, or close error).
  [[nodiscard]] bool Good() const noexcept {
    return !has_error_ && (!file_.is_open() || file_.good());
  }

  /// @brief Returns true if an I/O write, flush, or close error occurred on the VCD stream.
  /// @return True when an I/O error has been observed.
  [[nodiscard]] bool HasError() const noexcept {
    return has_error_ || (file_.is_open() && !file_.good());
  }

  /// @brief Returns true if waveform recording is currently enabled (`$dumpon`).
  /// @return True when recording is active.
  [[nodiscard]] bool IsDumpEnabled() const noexcept { return dump_enabled_; }

  /// @brief Returns true if writing stopped because `dump_limit_bytes_` was reached.
  /// @return True when the byte limit was hit.
  [[nodiscard]] bool HitDumpLimit() const noexcept { return hit_limit_; }

  /// @brief Returns the total number of VCD bytes written so far.
  /// @return Cumulative written byte count.
  [[nodiscard]] uint64_t BytesWritten() const noexcept { return bytes_written_; }

  /// @brief Tests whether hierarchical signal/scope @p path satisfies at least one rule in @p
  /// rules.
  /// @param path Hierarchical signal or scope path.
  /// @param rules List of `VcdDumpRule` filters (empty matches all paths).
  /// @return True if @p path should be included in the VCD output.
  [[nodiscard]] static bool MatchesRules(std::string_view path,
                                         const std::vector<VcdDumpRule>& rules) noexcept;

 private:
  void EmitScopeTree(const ir::SimDesign& design, ScopeId sid,
                     const std::vector<VcdDumpRule>& rules);
  void EmitValue(SignalId id, const Logic4& value);
  void EmitArrayElemValue(ArrayId arr, uint32_t linear_idx, const Logic4& value);
  bool WriteChecked(std::string_view chunk);
  [[nodiscard]] static std::string EncodeId(uint32_t index);

  std::ofstream file_;
  std::vector<std::string> vcd_ids_;
  std::vector<uint32_t> signal_widths_;
  std::vector<bool> signal_is_real_;
  std::vector<bool> signal_included_;
  std::vector<std::vector<std::string>> array_elem_ids_;
  std::vector<uint32_t> array_elem_widths_;
  uint64_t last_time_ = UINT64_MAX;
  uint64_t bytes_written_ = 0;
  uint64_t dump_limit_bytes_ = 0;  ///< `0` = unlimited.
  bool dump_enabled_ = true;
  bool hit_limit_ = false;
  bool include_memories_ = true;
  bool has_error_ = false;
};

}  // namespace svpp::sim
