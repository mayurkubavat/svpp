// =============================================================================
// svpp/wavedb/fst.hpp — Native Pure-C++23 GTKWave FST Streaming Writer & Hook
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the standard GTKWave Fast Signal Trace (FST) binary waveform format
// in pure C++23 (`-fno-exceptions -fno-rtti`) using system `zlib` compression:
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

/// Streaming GTKWave FST binary waveform writer with zlib compression.
class FstWriter {
 public:
  FstWriter();
  ~FstWriter();

  FstWriter(const FstWriter&) = delete;
  FstWriter& operator=(const FstWriter&) = delete;

  /// Opens an FST file from a compiled `SimDesign`, applying optional `$dumpvars` filtering.
  [[nodiscard]] Status Open(const std::filesystem::path& path, const ir::SimDesign& design,
                            const FstDumpFilter& filter = {});

  /// Opens an FST file from explicit signal metadata (used by `WaveDb::WriteFst`).
  struct SignalSpec {
    std::string path;
    uint32_t width = 1;
    bool is_wire = false;
    bool is_real = false;
  };
  [[nodiscard]] Status OpenSignals(const std::filesystem::path& path,
                                   const std::vector<SignalSpec>& signals,
                                   const FstDumpFilter& filter = {});

  /// Records t=0 initial values for all signals (indexed by `SignalId` or spec index).
  void WriteInitial(uint64_t time, const std::vector<Logic4>& values);

  /// Records t=0 initial values for all included multidimensional unpacked array elements.
  void WriteInitialArrays(uint64_t time, const ir::SimDesign& design, const StateBuffer& state);

  /// Records a single signal value transition at `time` (non-decreasing).
  void RecordChange(uint64_t time, SignalId id, const Logic4& value);

  /// Records a multidimensional unpacked array element transition at `time`.
  void RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx, const Logic4& value);

  /// Enables or disables value-change recording (`$dumpoff` / `$dumpon`).
  void SetDumpingEnabled(bool enabled) noexcept;

  /// Sets `$dumplimit(bytes)` hard size cap (`0` = unlimited).
  void SetDumpLimitBytes(uint64_t limit_bytes) noexcept;

  /// Explicitly flushes buffered VCDATA block and output stream (`$dumpflush`).
  [[nodiscard]] Status Flush();

  /// Flushes pending VCDATA block, writes GEOM + HIER blocks, back-patches HDR, and closes.
  [[nodiscard]] Status Close();

  [[nodiscard]] bool IsOpen() const noexcept;
  [[nodiscard]] bool IsDumpingEnabled() const noexcept;
  [[nodiscard]] bool HitDumpLimit() const noexcept;
  [[nodiscard]] uint64_t BytesWritten() const noexcept;
  [[nodiscard]] uint64_t FlushedBlockCount() const noexcept;
  [[nodiscard]] uint64_t IncludedSignalCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/// Live `svpp::sim::PhaseHook` streaming value changes directly into an `FstWriter`
/// (optionally forwarding every hook event to a secondary `PhaseHook`, e.g. `WaveDbRecorder`).
class FstRecorder final : public sim::PhaseHook {
 public:
  FstRecorder(FstWriter& writer, const ir::SimDesign& design, sim::PhaseHook* chained = nullptr);

  void CaptureInitial(const StateBuffer& state);

  void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                     ProcessId driver) override;
  void OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr, uint32_t linear_idx,
                          const Logic4& value, ProcessId driver) override;
  void OnBranchDecision(const sim::BranchDecision& decision) override;
  void OnAssertionEvent(const sim::AssertionEvent& event) override;
  void OnIllegalBinHit(const sim::IllegalBinHit& hit) override;
  void OnPowerDomainEvent(const sim::PowerDomainEvent& event) override;
  void OnPstTransitionEvent(const sim::PstTransitionEvent& event) override;
  void OnDumpControl(const sim::DumpControlEvent& event) override;
  void OnTransactionEvent(const sim::TransactionEvent& event) override;
  void OnPostponed(uint64_t time, const StateBuffer& state) override;

 private:
  FstWriter& writer_;
  const ir::SimDesign& design_;
  sim::PhaseHook* chained_ = nullptr;
};

}  // namespace svpp::wavedb
