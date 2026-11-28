#include "svpp/sc/cosim.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace svpp::sc {

ScLvWords Logic4ToScLv(const Logic4& v) {
  ScLvWords out;
  out.width = v.Width();
  const auto val = v.ValWords();
  const auto xz = v.XzWords();
  out.data_words.resize(val.size(), 0u);
  out.ctrl_words.resize(xz.size(), 0u);
  for (size_t i = 0; i < val.size(); ++i) {
    // IEEE 1666 sc_lv encoding:
    //   '0': ctrl=0, data=0  (svpp: xz=0, val=0)
    //   '1': ctrl=0, data=1  (svpp: xz=0, val=1)
    //   'Z': ctrl=1, data=0  (svpp: xz=1, val=1) -> data = val ^ xz = 0!
    //   'X': ctrl=1, data=1  (svpp: xz=1, val=0) -> data = val ^ xz = 1!
    out.data_words[i] = val[i] ^ xz[i];
    out.ctrl_words[i] = xz[i];
  }
  return out;
}

Logic4 ScLvToLogic4(const ScLvWords& lv, bool is_signed) {
  std::vector<uint32_t> val(lv.data_words.size(), 0u);
  std::vector<uint32_t> xz = lv.ctrl_words;
  for (size_t i = 0; i < lv.data_words.size(); ++i) {
    const uint32_t c = (i < lv.ctrl_words.size()) ? lv.ctrl_words[i] : 0u;
    val[i] = lv.data_words[i] ^ c;
  }
  return Logic4::FromPlanes(lv.width, is_signed, std::move(val), std::move(xz));
}

CosimCoordinator::CosimCoordinator(const ir::SimDesign& design, ScModelAdapter& sc_model,
                                   std::vector<PortBinding> bindings, XGuardMode xguard_mode,
                                   uint64_t compare_start_time)
    : design_(design),
      sc_model_(sc_model),
      bindings_(std::move(bindings)),
      xguard_mode_(xguard_mode),
      compare_start_time_(compare_start_time) {}

Result<CosimReport> CosimCoordinator::Run(sim::RunOptions options) {
  CosimReport report;
  report.sv_wavedb.RegisterDesign(design_);

  struct ResolvedBinding {
    PortBinding cfg;
    SignalId sv_sig = SignalId::Invalid();
    SignalId sc_wave_sig = SignalId::Invalid();
  };

  std::vector<ResolvedBinding> resolved;
  resolved.reserve(bindings_.size());
  for (const PortBinding& b : bindings_) {
    const auto sid = design_.FindSignal(b.sv_path);
    if (!sid.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kSignalNotFound,
          fmt::format("SystemC binding signal '{}' not found in SV design", b.sv_path)));
    }
    const SignalId sc_wid = report.sc_wavedb.AddSignal(b.sv_path, b.width, false);
    resolved.push_back(ResolvedBinding{.cfg = b, .sv_sig = *sid, .sc_wave_sig = sc_wid});
  }

  class LockstepHook final : public sim::PhaseHook {
   public:
    LockstepHook(ScModelAdapter& sc, std::vector<ResolvedBinding>& binds, CosimReport& rep,
                 XGuardMode mode, std::optional<Error>& fatal)
        : sc_(sc), binds_(binds), rep_(rep), mode_(mode), fatal_(fatal) {}

    void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                       ProcessId driver) override {
      rep_.sv_wavedb.RecordTransition(sig, time, delta, value, driver, false);
    }

    void OnPostponed(uint64_t time, const StateBuffer& state) override {
      if (fatal_.has_value()) {
        return;
      }
      // 1. Advance SystemC time to `time` BEFORE driving inputs at `time` so timed SC_THREADs
      //    (e.g. TLM-2.0 quantum keeper `qk.sync()`) wake at their exact timestamp.
      sc_.AdvanceTo(time);

      // 2. Push SV -> SC inputs with X-Guard enforcement at `time`.
      for (const ResolvedBinding& rb : binds_) {
        if (!rb.cfg.sv_to_sc) {
          continue;
        }
        const auto sv_val = state.ReadEffective(rb.sv_sig);
        if (!sv_val.has_value()) {
          continue;
        }
        Logic4 to_sc = *sv_val;
        if (rb.cfg.sc_is_2state && sv_val->HasUnknown()) {
          rep_.x_violations.push_back(XGuardViolation{
              .time = time,
              .sv_signal = rb.cfg.sv_path,
              .sc_port = rb.cfg.sc_port,
              .sv_value = sv_val->FormatCompactSv(),
          });
          if (mode_ == XGuardMode::kStrictError) {
            fatal_ = Error::Make(
                ErrorCode::kRuntime,
                fmt::format("SV->SC XGuard violation at t={}: '{}' ({}) crossing to 2-state '{}'",
                            time, rb.cfg.sv_path, sv_val->FormatCompactSv(), rb.cfg.sc_port));
            return;
          }
          to_sc = sv_val->ToTwoState();
        }
        sc_.WritePort(rb.cfg.sc_port, to_sc);
        rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, 0, to_sc);
      }

      // 3. Settle zero-time SystemC delta cycles at `time` (combinational & clocked SC_METHODs).
      sc_.SettleDeltas(time);

      // 4. Read SC outputs & record both SV and SC settled values for `DiffTraces`.
      for (const ResolvedBinding& rb : binds_) {
        if (rb.cfg.sv_to_sc) {
          continue;
        }
        if (const auto sv_val = state.ReadEffective(rb.sv_sig); sv_val.has_value()) {
          rep_.sv_wavedb.RecordTransition(rb.sv_sig, time, 0, *sv_val);
        }
        if (const auto sc_val = sc_.ReadPort(rb.cfg.sc_port); sc_val.has_value()) {
          rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, 0, *sc_val);
        }
      }
    }

   private:
    ScModelAdapter& sc_;
    std::vector<ResolvedBinding>& binds_;
    CosimReport& rep_;
    XGuardMode mode_;
    std::optional<Error>& fatal_;
  };

  std::optional<Error> fatal_err;
  LockstepHook hook(sc_model_, resolved, report, xguard_mode_, fatal_err);

  sim::Kernel kernel(design_, std::move(options));
  for (const ir::SimSignal& s : design_.signals) {
    if (const auto init_v = kernel.State().ReadEffective(s.id); init_v.has_value()) {
      report.sv_wavedb.RecordTransition(s.id, 0, 0, *init_v);
    }
  }
  kernel.SetPhaseHook(&hook);

  SVPP_ASSIGN_OR_RETURN(const sim::RunResult sim_res, kernel.Run());
  if (fatal_err.has_value()) {
    return std::unexpected(std::move(*fatal_err));
  }

  report.end_time = sim_res.end_time;

  // Compare only the bound output ports between SV DUT and SystemC reference (at t >=
  // compare_start_time_).
  wavedb::WaveDb sv_outs;
  wavedb::WaveDb sc_outs;
  for (const ResolvedBinding& rb : resolved) {
    if (rb.cfg.sv_to_sc) {
      continue;
    }
    const SignalId sid_l = sv_outs.AddSignal(rb.cfg.sv_path, rb.cfg.width, false);
    const SignalId sid_r = sc_outs.AddSignal(rb.cfg.sv_path, rb.cfg.width, false);
    for (const auto& w : report.sv_wavedb.Signals()[rb.sv_sig.Index()].transitions) {
      if (w.time >= compare_start_time_) {
        sv_outs.RecordTransition(sid_l, w.time, w.delta, w.value);
      }
    }
    for (const auto& w : report.sc_wavedb.Signals()[rb.sc_wave_sig.Index()].transitions) {
      if (w.time >= compare_start_time_) {
        sc_outs.RecordTransition(sid_r, w.time, w.delta, w.value);
      }
    }
  }

  report.diff_packet = wavedb::WaveDb::DiffTraces(sv_outs, sc_outs, "*");
  report.equivalent = !report.diff_packet.first_divergence_time.has_value();
  return report;
}

}  // namespace svpp::sc
