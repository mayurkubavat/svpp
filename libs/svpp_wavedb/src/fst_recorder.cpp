// =============================================================================
// libs/svpp_wavedb/src/fst_recorder.cpp — Live `FstRecorder` Hook & `WriteFst`
// =============================================================================
//
// @file fst_recorder.cpp
// @brief Implements the live `FstRecorder` `PhaseHook` adapter and
//        `WaveDb::WriteFst()` offline binary FST exporter.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "svpp/wavedb/fst.hpp"
#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace detail {

std::vector<WaveEnumTable> BuildWaveEnumTablesFromDesign(const ir::SimDesign& design) {
  std::vector<WaveEnumTable> out;
  out.reserve(design.enums.size());
  for (const ir::SimEnumDef& edef : design.enums) {
    WaveEnumTable tbl;
    tbl.name = edef.name.empty() ? fmt::format("enum_{}", edef.id) : edef.name;
    tbl.width = std::max<uint32_t>(1u, edef.width);
    tbl.members.reserve(edef.members.size());
    for (const auto& [mname, mval] : edef.members) {
      const Logic4 resized = mval.Resize(tbl.width, edef.is_signed);
      std::string bits(tbl.width, 'x');
      for (uint32_t i = 0u; i < tbl.width; ++i) {
        bits[i] = Bit4ToChar(resized.Bit(tbl.width - 1u - i));
      }
      tbl.members.emplace_back(mname, std::move(bits));
    }
    out.push_back(std::move(tbl));
  }
  return out;
}

std::vector<WaveStructField> BuildWaveStructFields(const ir::SimSignal& sig) {
  std::vector<WaveStructField> out;
  const auto fields = sig.StructFields();
  out.reserve(fields.size());
  for (const ir::StructFieldInfo& f : fields) {
    out.push_back(WaveStructField{
        .name = f.name,
        .lsb_offset = f.lsb_offset,
        .width = f.width,
    });
  }
  return out;
}

size_t CountDots(std::string_view sv) noexcept {
  size_t c = 0;
  for (char ch : sv) {
    if (ch == '.') {
      ++c;
    }
  }
  return c;
}

bool MatchesSingleDumpScope(std::string_view path, uint32_t depth,
                            std::string_view scope) noexcept {
  const size_t last_dot = path.rfind('.');
  const std::string_view scope_path =
      (last_dot == std::string_view::npos) ? std::string_view{} : path.substr(0, last_dot);

  if (scope.empty()) {
    if (depth == 0u || scope_path.empty()) {
      return true;
    }
    const size_t scope_levels = CountDots(scope_path) + 1u;
    return scope_levels <= depth;
  }

  if (path == scope || scope_path == scope) {
    return true;
  }
  if (scope_path.size() > scope.size() && scope_path.starts_with(scope) &&
      scope_path[scope.size()] == '.') {
    if (depth == 0u) {
      return true;
    }
    const std::string_view suffix = scope_path.substr(scope.size() + 1u);
    const size_t rel_depth = 2u + CountDots(suffix);
    return rel_depth <= depth;
  }
  return false;
}

}  // namespace detail

bool MatchesDumpFilter(std::string_view path, const FstDumpFilter& filter) noexcept {
  if (detail::MatchesSingleDumpScope(path, filter.depth, filter.scope)) {
    return true;
  }
  for (const auto& [d, sc] : filter.extra_scopes) {
    if (detail::MatchesSingleDumpScope(path, d, sc)) {
      return true;
    }
  }
  return false;
}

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
        .enum_table_idx = rec.enum_table_idx,
        .packed_struct_fields = rec.packed_struct_fields,
    });
  }

  FstWriter writer;
  SVPP_RETURN_IF_ERROR(writer.OpenSignals(path, specs, eff, &enum_tables_));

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
