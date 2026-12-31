// =============================================================================
// libs/svpp_wavedb/src/fst_recorder.cpp — Live `FstRecorder` Hook & `WriteFst`
// =============================================================================
//
// @file fst_recorder.cpp
// @brief Implements the live `FstRecorder` `PhaseHook` adapter and
//        `WaveDb::WriteFst()` offline binary FST exporter.
// =============================================================================

#include <cstdint>
#include <string>
#include <vector>

#include "svpp/wavedb/fst.hpp"
#include "wavedb_internal.hpp"

namespace svpp::wavedb {

FstRecorder::FstRecorder(FstWriter& writer, const ir::SimDesign& design, sim::PhaseHook* chained)
    : writer_(writer), design_(design), chained_(chained) {}

void FstRecorder::CaptureInitial(const StateBuffer& state) {
  std::vector<Logic4> init_vals;
  init_vals.reserve(design_.signals.size());
  for (const ir::SimSignal& s : design_.signals) {
    init_vals.push_back(state.ReadEffective(s.id).value_or(Logic4::AllX(s.width, s.is_signed)));
  }
  writer_.WriteInitial(0, init_vals);
  writer_.WriteInitialArrays(0, design_, state);
}

void FstRecorder::OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                                ProcessId driver) {
  writer_.RecordChange(time, sig, value);
  if (chained_ != nullptr) {
    chained_->OnValueChange(time, delta, sig, value, driver);
  }
}

void FstRecorder::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                     uint32_t linear_idx, const Logic4& value, ProcessId driver) {
  writer_.RecordArrayChange(time, arr, linear_idx, value);
  if (chained_ != nullptr) {
    chained_->OnArrayValueChange(time, delta, arr, linear_idx, value, driver);
  }
}

void FstRecorder::OnDumpControl(const sim::DumpControlEvent& event) {
  switch (event.kind) {
    case sim::DumpControlEvent::Kind::kDumpOff:
      writer_.SetDumpingEnabled(false);
      break;
    case sim::DumpControlEvent::Kind::kDumpOn:
      writer_.SetDumpingEnabled(true);
      break;
    case sim::DumpControlEvent::Kind::kDumpLimit:
      writer_.SetDumpLimitBytes(event.limit_bytes);
      break;
    case sim::DumpControlEvent::Kind::kDumpFlush:
    case sim::DumpControlEvent::Kind::kDumpAll: {
      const Status st = writer_.Flush();
      (void)st;
      break;
    }
    default:
      break;
  }
  if (chained_ != nullptr) {
    chained_->OnDumpControl(event);
  }
}

void FstRecorder::OnTransactionEvent(const sim::TransactionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnTransactionEvent(event);
  }
}

void FstRecorder::OnBranchDecision(const sim::BranchDecision& decision) {
  if (chained_ != nullptr) {
    chained_->OnBranchDecision(decision);
  }
}

void FstRecorder::OnAssertionEvent(const sim::AssertionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnAssertionEvent(event);
  }
}

void FstRecorder::OnIllegalBinHit(const sim::IllegalBinHit& hit) {
  if (chained_ != nullptr) {
    chained_->OnIllegalBinHit(hit);
  }
}

void FstRecorder::OnPowerDomainEvent(const sim::PowerDomainEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPowerDomainEvent(event);
  }
}

void FstRecorder::OnPstTransitionEvent(const sim::PstTransitionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPstTransitionEvent(event);
  }
}

void FstRecorder::OnPostponed(uint64_t time, const StateBuffer& state) {
  if (chained_ != nullptr) {
    chained_->OnPostponed(time, state);
  }
}

Status WaveDb::WriteFst(const std::filesystem::path& path, const FstDumpFilter& filter) const {
  FstDumpFilter eff = filter;
  if (filter.timescale_exp == -9 && timescale_exp_ != -9) {
    eff.timescale_exp = timescale_exp_;
  }
  std::vector<FstWriter::SignalSpec> specs;
  specs.reserve(signals_.size());
  for (const WaveSignalRecord& rec : signals_) {
    specs.push_back(FstWriter::SignalSpec{
        .path = rec.ip_protected_hidden ? std::string{} : rec.path,
        .width = rec.width,
        .is_wire = false,
        .is_real = rec.is_real,
    });
  }

  FstWriter writer;
  SVPP_RETURN_IF_ERROR(writer.OpenSignals(path, specs, eff));

  const std::vector<detail::TimedEvent> events = detail::CollectSortedTimedEvents(signals_, eff);
  if (!events.empty()) {
    const uint64_t t0 = events.front().time;
    std::vector<Logic4> init_vals;
    init_vals.reserve(signals_.size());
    bool any_init = false;
    for (const WaveSignalRecord& s : signals_) {
      if (!s.transitions.empty() && s.transitions.front().time == t0) {
        init_vals.push_back(s.transitions.front().value);
        any_init = true;
      } else {
        init_vals.push_back(Logic4::AllX(s.width, s.is_signed));
      }
    }
    if (any_init) {
      writer.WriteInitial(t0, init_vals);
    }
    for (const detail::TimedEvent& ev : events) {
      const WaveTransition& tr = signals_[ev.sig_idx].transitions[ev.tx_idx];
      if (any_init && ev.tx_idx == 0u && tr.time == t0) {
        continue;
      }
      writer.RecordChange(tr.time, SignalId(ev.sig_idx), tr.value);
    }
  }

  return writer.Close();
}

}  // namespace svpp::wavedb
