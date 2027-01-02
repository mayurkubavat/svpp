// =============================================================================
// svpp/wavedb/fst.hpp — Native C++23 Binary FST Streaming Writer & PhaseHook
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the standard Fast Signal Trace (FST) binary waveform format in
// C++23 (`-fno-exceptions -fno-rtti`) using system `zlib` compression:
//
//   FST File Layout:
//     [Block 0: FST_BL_HDR (330B)]     start/end time, handle count, timescale
//     [Block 8: FST_BL_VCDATA_DYN_ALIAS2] * N
//       ├── Frame initial bit-values (zlib)
//       ├── Per-handle value-change streams (2-state packed / 4-state ASCII, zlib)
//       ├── Signed-LEB128 position table (with zero-run compression)
//       └── Delta-encoded LEB128 time table (zlib)
//     [Block 3: FST_BL_GEOM]           LEB128 signal bit-widths (zlib)
//     [Block 4: FST_BL_HIER]           Scope tree & `$var` declarations (gzip)
//
// `FstWriter` streams transitions directly to disk in bounded VCDATA blocks and
// supports IEEE 1800 §21.7.1.2 selective `$dumpvars(depth, scope)` filtering.
// `FstRecorder` wraps `FstWriter` as a live `svpp::sim::PhaseHook`.
// =============================================================================

/// @file fst.hpp
/// @brief Public streaming binary FST waveform writer (`FstWriter`) and live
///        simulation recorder hook (`FstRecorder`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::wavedb {

/// @brief Streaming binary FST waveform writer with zlib block compression.
class FstWriter {
 public:
  /// @brief Descriptor for an explicit signal passed to `OpenSignals()`.
  struct SignalSpec {
    std::string path;      ///< Full hierarchical signal path (empty skips/hides signal).
    uint32_t width = 1;    ///< Signal bit width (`64` when `is_real` is `true`).
    bool is_wire = false;  ///< `true` for net/wire variables; `false` for reg/logic variables.
    bool is_real = false;  ///< `true` for IEEE-754 `real` variables.
    std::optional<uint32_t>
        enum_table_idx;  ///< Optional 0-based index into `enum_tables` passed to `OpenSignals()`.
    std::vector<WaveStructField>
        packed_struct_fields;  ///< Optional packed struct member descriptors for FST attributes.
  };

  /// @brief Constructs an unopened FST writer.
  FstWriter();

  /// @brief Automatically flushes and closes the FST file if still open.
  ~FstWriter();

  FstWriter(const FstWriter&) = delete;
  FstWriter& operator=(const FstWriter&) = delete;

  /// @brief Opens an FST file from an elaborated `SimDesign`, applying optional `$dumpvars`
  /// filtering.
  /// @param path Output `.fst` filesystem path.
  /// @param design Elaborated simulation design.
  /// @param filter Selective scope/depth/timescale/limit filter.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on failure.
  [[nodiscard]] Status Open(const std::filesystem::path& path, const ir::SimDesign& design,
                            const FstDumpFilter& filter = {});

  /// @brief Opens an FST file from explicit signal metadata (used by `WaveDb::WriteFst`).
  /// @param path Output `.fst` filesystem path.
  /// @param signals Ordered signal specifications.
  /// @param filter Selective scope/depth/timescale/limit filter.
  /// @param enum_tables Optional list of enum tables referenced by `SignalSpec::enum_table_idx`.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on failure.
  [[nodiscard]] Status OpenSignals(const std::filesystem::path& path,
                                   const std::vector<SignalSpec>& signals,
                                   const FstDumpFilter& filter = {},
                                   const std::vector<WaveEnumTable>* enum_tables = nullptr);

  /// @brief Records t=0 initial values for all signals (indexed by `SignalId` or spec index).
  /// @param time Initial simulation timestamp.
  /// @param values Initial 4-state values matching signal declaration order.
  void WriteInitial(uint64_t time, const std::vector<Logic4>& values);

  /// @brief Records t=0 initial values for all included multidimensional unpacked array elements.
  /// @param time Initial simulation timestamp.
  /// @param design Elaborated simulation design.
  /// @param state Initial kernel `StateBuffer`.
  void WriteInitialArrays(uint64_t time, const ir::SimDesign& design, const StateBuffer& state);

  /// @brief Records a single signal value transition at non-decreasing timestamp @p time.
  /// @param time Simulation timestamp.
  /// @param id Target signal ID.
  /// @param value Committed 4-state value.
  void RecordChange(uint64_t time, SignalId id, const Logic4& value);

  /// @brief Records a multidimensional unpacked array element transition at @p time.
  /// @param time Simulation timestamp.
  /// @param arr Target array ID.
  /// @param linear_idx Zero-based flattened element index.
  /// @param value Committed 4-state element value.
  void RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx, const Logic4& value);

  /// @brief Enables or disables value-change recording (`$dumpoff` / `$dumpon`).
  /// @param enabled `true` to record transitions, `false` to pause recording.
  void SetDumpingEnabled(bool enabled) noexcept;

  /// @brief Sets the `$dumplimit(bytes)` hard size cap (`0` = unlimited).
  /// @param limit_bytes Maximum output size in bytes.
  void SetDumpLimitBytes(uint64_t limit_bytes) noexcept;

  /// @brief Explicitly flushes the buffered VCDATA block and output stream (`$dumpflush`).
  /// @return `OkStatus()` on success, or any deferred/flush I/O error.
  [[nodiscard]] Status Flush();

  /// @brief Flushes pending VCDATA, writes GEOM + HIER blocks, back-patches HDR, and closes.
  /// @return `OkStatus()` on success, or any deferred/close I/O error.
  [[nodiscard]] Status Close();

  /// @brief Returns whether the FST file is currently open.
  /// @return `true` if open.
  [[nodiscard]] bool IsOpen() const noexcept;

  /// @brief Returns whether value-change recording is currently enabled.
  /// @return `true` if dumping is enabled.
  [[nodiscard]] bool IsDumpingEnabled() const noexcept;

  /// @brief Returns whether recording stopped due to reaching `$dumplimit`.
  /// @return `true` if the byte dump limit was reached.
  [[nodiscard]] bool HitDumpLimit() const noexcept;

  /// @brief Returns the total number of bytes written to the FST stream so far.
  /// @return Written byte count.
  [[nodiscard]] uint64_t BytesWritten() const noexcept;

  /// @brief Returns the number of VCDATA blocks flushed to disk so far.
  /// @return Flushed VCDATA block count.
  [[nodiscard]] uint64_t FlushedBlockCount() const noexcept;

  /// @brief Returns the number of signals included after applying `FstDumpFilter`.
  /// @return Included FST handle count.
  [[nodiscard]] uint64_t IncludedSignalCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// @brief Live `svpp::sim::PhaseHook` streaming value changes directly into an `FstWriter`
///        (optionally chaining every hook event to a secondary `PhaseHook`, e.g. `WaveDbRecorder`).
class FstRecorder final : public sim::PhaseHook {
 public:
  /// @brief Constructs an FST recorder bound to @p writer and @p design.
  /// @param writer Open `FstWriter` destination (must outlive this recorder).
  /// @param design Elaborated simulation design.
  /// @param chained Optional secondary `PhaseHook` receiving all forwarded events.
  FstRecorder(FstWriter& writer, const ir::SimDesign& design, sim::PhaseHook* chained = nullptr);

  /// @brief Captures initial t=0 signal and array values into `writer_`.
  /// @param state Initial kernel `StateBuffer`.
  void CaptureInitial(const StateBuffer& state);

  /// @brief Records a signal change into FST and forwards to `chained_`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param sig Changed signal ID.
  /// @param value Newly committed 4-state value.
  /// @param driver Driving process ID.
  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;

  /// @brief Records an array element change into FST and forwards to `chained_`.
  /// @param time Simulation timestamp.
  /// @param delta Delta-cycle index.
  /// @param arr Modified array ID.
  /// @param linear_idx Zero-based flattened element index.
  /// @param value Newly committed 4-state value.
  /// @param driver Driving process ID.
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;

  /// @brief Reports whether `writer_` is actively recording signal changes or `chained_`
  ///        observes signal changes.
  /// @return True when `writer_` is open and dumping (before any dump limit) or
  ///         `chained_->WantsSignalChanges()`.
  [[nodiscard]] bool WantsSignalChanges() const noexcept override {
    return (writer_.IsOpen() && writer_.IsDumpingEnabled() && !writer_.HitDumpLimit()) ||
           (chained_ != nullptr && chained_->WantsSignalChanges());
  }

  /// @brief Reports whether the optional chained hook may mutate simulator state.
  /// @return True iff `chained_` is attached and may mutate simulator state; `false` otherwise.
  [[nodiscard]] bool MayMutateState() const noexcept override {
    return chained_ != nullptr && chained_->MayMutateState();
  }

  /// @brief Reports whether the optional chained hook observes exact delta boundaries.
  /// @return True iff `chained_` is attached and wants delta events; `false` otherwise.
  [[nodiscard]] bool WantsDeltaEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsDeltaEvents();
  }

  /// @brief Reports whether the optional chained hook requests procedural branch decisions.
  /// @return True iff `chained_` is attached and wants branch decisions; `false` otherwise.
  [[nodiscard]] bool WantsBranchDecisions() const noexcept override {
    return chained_ != nullptr && chained_->WantsBranchDecisions();
  }

  /// @brief Forwards a branch decision event to `chained_`.
  /// @param decision Branch decision metadata.
  void OnBranchDecision(const sim::BranchDecision& decision) override;

  /// @brief Reports whether the optional chained hook requests assertion events.
  /// @return True iff `chained_` is attached and wants assertion events; `false` otherwise.
  [[nodiscard]] bool WantsAssertionEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsAssertionEvents();
  }

  /// @brief Reports whether the optional chained hook requests vacuous assertion events.
  /// @return True iff `chained_` is attached and wants vacuous assertion events; `false` otherwise.
  [[nodiscard]] bool WantsVacuousAssertionEvents() const noexcept override {
    return chained_ != nullptr && chained_->WantsVacuousAssertionEvents();
  }

  /// @brief Forwards an SVA assertion event to `chained_`.
  /// @param event Assertion event.
  void OnAssertionEvent(const sim::AssertionEvent& event) override;

  /// @brief Forwards a coverage `illegal_bins` hit to `chained_`.
  /// @param hit Illegal-bin hit record.
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) override;

  /// @brief Forwards a UPF power-domain event to `chained_`.
  /// @param event Power-domain event.
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override;

  /// @brief Forwards a UPF PST transition event to `chained_`.
  /// @param event PST transition event.
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override;

  /// @brief Applies `$dumpoff`/`$dumpon`/`$dumplimit`/`$dumpflush` to `writer_` and forwards.
  /// @param event Dump control event.
  void OnDumpControl(const sim::DumpControlEvent& event) override;

  /// @brief Forwards a transaction stream event to `chained_`.
  /// @param event Transaction event.
  void OnTransactionEvent(const sim::TransactionEvent& event) override;

  /// @brief Forwards a Postponed region callback to `chained_`.
  /// @param time Current quiescent timestamp.
  /// @param state Read-only settled `StateBuffer`.
  void OnPostponed(uint64_t time, const StateBuffer& state) override;

 private:
  FstWriter& writer_;
  const ir::SimDesign& design_;
  sim::PhaseHook* chained_ = nullptr;
};

}  // namespace svpp::wavedb
