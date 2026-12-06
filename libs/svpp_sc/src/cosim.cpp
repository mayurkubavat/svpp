#include "svpp/sc/cosim.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <unordered_set>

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
    PortBinding cfg = b;
    if (design_.signals[sid->Index()].is_real) {
      cfg.is_real = true;
      cfg.width = 64u;
    }
    const SignalId sc_wid = report.sc_wavedb.AddSignal(cfg.sv_path, cfg.width, false, cfg.is_real);
    resolved.push_back(
        ResolvedBinding{.cfg = std::move(cfg), .sv_sig = *sid, .sc_wave_sig = sc_wid});
  }

  class LockstepHook final : public sim::PhaseHook {
   public:
    LockstepHook(sim::Kernel& kernel, ScModelAdapter& sc, std::vector<ResolvedBinding>& binds,
                 CosimReport& rep, XGuardMode mode, std::optional<uint64_t> max_time,
                 std::optional<Error>& fatal)
        : kernel_(kernel),
          sc_(sc),
          binds_(binds),
          rep_(rep),
          mode_(mode),
          max_time_(max_time),
          fatal_(fatal) {}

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
        if (rb.cfg.is_real) {
          const auto rv = std::bit_cast<double>(sv_val->Resize(64, false).ToU64().value_or(0));
          sc_.WriteRealPort(rb.cfg.sc_port, rv);
          rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, 0,
                                          Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false));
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

      // 4. Read SC outputs, optionally drive SC->SV ports, and record both sides for `DiffTraces`.
      for (const ResolvedBinding& rb : binds_) {
        if (rb.cfg.sv_to_sc) {
          continue;
        }
        std::optional<Logic4> sc_val;
        if (rb.cfg.is_real) {
          if (const auto rv = sc_.ReadRealPort(rb.cfg.sc_port); rv.has_value()) {
            sc_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(*rv), false);
          }
        } else {
          sc_val = sc_.ReadPort(rb.cfg.sc_port);
        }
        if (rb.cfg.drive_sv && sc_val.has_value()) {
          const auto dep = kernel_.ExternalDeposit(rb.sv_sig, *sc_val);
          if (!dep.has_value()) {
            fatal_ = dep.error();
            return;
          }
        }
        if (const auto sv_val = state.ReadEffective(rb.sv_sig); sv_val.has_value()) {
          rep_.sv_wavedb.RecordTransition(rb.sv_sig, time, 0, *sv_val);
        }
        if (sc_val.has_value()) {
          rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, 0, *sc_val);
        }
      }

      // 5. Schedule next independent SystemC event timestamp (e.g. asynchronous SC clock domain)
      //    onto `sv++`'s time wheel so multi-clock lockstep never skips an SC clock edge.
      if (const auto next_sc = sc_.NextEventTime(time);
          next_sc.has_value() && *next_sc > time &&
          (!max_time_.has_value() || *next_sc <= *max_time_) &&
          scheduled_sc_times_.insert(*next_sc).second) {
        kernel_.ScheduleAfterDelay(*next_sc - time, []() {});
      }
    }

   private:
    sim::Kernel& kernel_;
    ScModelAdapter& sc_;
    std::vector<ResolvedBinding>& binds_;
    CosimReport& rep_;
    XGuardMode mode_;
    std::optional<uint64_t> max_time_;
    std::unordered_set<uint64_t> scheduled_sc_times_;
    std::optional<Error>& fatal_;
  };

  std::optional<Error> fatal_err;
  const std::optional<uint64_t> max_time_opt = options.max_time;
  sim::Kernel kernel(design_, std::move(options));
  LockstepHook hook(kernel, sc_model_, resolved, report, xguard_mode_, max_time_opt, fatal_err);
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
    const SignalId sid_l = sv_outs.AddSignal(rb.cfg.sv_path, rb.cfg.width, false, rb.cfg.is_real);
    const SignalId sid_r = sc_outs.AddSignal(rb.cfg.sv_path, rb.cfg.width, false, rb.cfg.is_real);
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
