#include "svpp/sc/cosim.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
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

char VhdlStdLogicToChar(VhdlStdLogic v) noexcept {
  switch (v) {
    case VhdlStdLogic::kU:
      return 'U';
    case VhdlStdLogic::kX:
      return 'X';
    case VhdlStdLogic::k0:
      return '0';
    case VhdlStdLogic::k1:
      return '1';
    case VhdlStdLogic::kZ:
      return 'Z';
    case VhdlStdLogic::kW:
      return 'W';
    case VhdlStdLogic::kL:
      return 'L';
    case VhdlStdLogic::kH:
      return 'H';
    case VhdlStdLogic::kDash:
      return '-';
  }
  return 'X';
}

VhdlStdLogic CharToVhdlStdLogic(char c) noexcept {
  switch (c) {
    case 'U':
    case 'u':
      return VhdlStdLogic::kU;
    case '0':
      return VhdlStdLogic::k0;
    case '1':
      return VhdlStdLogic::k1;
    case 'Z':
    case 'z':
      return VhdlStdLogic::kZ;
    case 'W':
    case 'w':
      return VhdlStdLogic::kW;
    case 'L':
    case 'l':
      return VhdlStdLogic::kL;
    case 'H':
    case 'h':
      return VhdlStdLogic::kH;
    case '-':
      return VhdlStdLogic::kDash;
    default:
      return VhdlStdLogic::kX;
  }
}

Bit4 VhdlStdLogicToBit4(VhdlStdLogic v) noexcept {
  switch (v) {
    case VhdlStdLogic::k0:
    case VhdlStdLogic::kL:
      return Bit4::kZero;
    case VhdlStdLogic::k1:
    case VhdlStdLogic::kH:
      return Bit4::kOne;
    case VhdlStdLogic::kZ:
      return Bit4::kZ;
    case VhdlStdLogic::kU:
    case VhdlStdLogic::kX:
    case VhdlStdLogic::kW:
    case VhdlStdLogic::kDash:
      return Bit4::kX;
  }
  return Bit4::kX;
}

VhdlStdLogic Bit4ToVhdlStdLogic(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return VhdlStdLogic::k0;
    case Bit4::kOne:
      return VhdlStdLogic::k1;
    case Bit4::kZ:
      return VhdlStdLogic::kZ;
    case Bit4::kX:
      return VhdlStdLogic::kX;
  }
  return VhdlStdLogic::kX;
}

std::vector<VhdlStdLogic> Logic4ToVhdlStdLogicVec(const Logic4& v) {
  std::vector<VhdlStdLogic> out(v.Width(), VhdlStdLogic::kX);
  for (uint32_t i = 0; i < v.Width(); ++i) {
    out[i] = Bit4ToVhdlStdLogic(v.Bit(v.Width() - 1u - i));
  }
  return out;
}

Logic4 VhdlStdLogicVecToLogic4(std::span<const VhdlStdLogic> vec, bool is_signed) {
  const uint32_t w = std::max<uint32_t>(1u, static_cast<uint32_t>(vec.size()));
  Logic4 out = Logic4::AllX(w, is_signed);
  for (size_t i = 0; i < vec.size(); ++i) {
    out.SetBit(static_cast<uint32_t>(vec.size() - 1u - i), VhdlStdLogicToBit4(vec[i]));
  }
  return out;
}

Logic4 VhdlStdLogicStringToLogic4(std::string_view str, bool is_signed) {
  std::vector<VhdlStdLogic> vec;
  vec.reserve(str.size());
  for (char c : str) {
    if (c != '_') {
      vec.push_back(CharToVhdlStdLogic(c));
    }
  }
  return VhdlStdLogicVecToLogic4(vec, is_signed);
}

std::vector<StructFieldValue> UnpackStructSignal(const ir::SimSignal& meta, const Logic4& packed) {
  std::vector<StructFieldValue> out;
  out.reserve(meta.struct_fields.size());
  for (const ir::StructFieldInfo& f : meta.struct_fields) {
    Logic4 fv = Logic4::Zero(std::max<uint32_t>(1u, f.width), f.is_signed);
    for (uint32_t b = 0; b < f.width && (f.lsb_offset + b) < packed.Width(); ++b) {
      fv.SetBit(b, packed.Bit(f.lsb_offset + b));
    }
    StructFieldValue item;
    item.name = f.name;
    item.width = f.width;
    item.is_real = f.is_real;
    item.logic_val = fv;
    if (f.is_real) {
      item.real_val = std::bit_cast<double>(fv.Resize(64, false).ToU64().value_or(0));
    }
    out.push_back(std::move(item));
  }
  return out;
}

Logic4 PackStructSignal(const ir::SimSignal& meta, std::span<const StructFieldValue> fields) {
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, meta.width), meta.is_signed);
  for (const ir::StructFieldInfo& f : meta.struct_fields) {
    for (const StructFieldValue& fv : fields) {
      if (fv.name != f.name) {
        continue;
      }
      const Logic4 bits = fv.is_real
                              ? Logic4::FromU64(64, std::bit_cast<uint64_t>(fv.real_val), false)
                              : fv.logic_val;
      for (uint32_t b = 0; b < f.width && (f.lsb_offset + b) < out.Width(); ++b) {
        out.SetBit(f.lsb_offset + b, bits.Bit(b));
      }
      break;
    }
  }
  return out;
}

CosimCoordinator::CosimCoordinator(const ir::SimDesign& design, ScModelAdapter& sc_model,
                                   std::vector<PortBinding> bindings, XGuardMode xguard_mode,
                                   uint64_t compare_start_time)
    : design_(design),
      domains_{&sc_model},
      bindings_(std::move(bindings)),
      xguard_mode_(xguard_mode),
      compare_start_time_(compare_start_time) {}

uint32_t CosimCoordinator::AddDomain(ScModelAdapter& domain) {
  const auto id = static_cast<uint32_t>(domains_.size());
  domains_.push_back(&domain);
  return id;
}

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
    if (b.domain_id >= domains_.size()) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidOption,
          fmt::format("co-sim port '{}' references invalid domain_id {} (only {} domains)",
                      b.sv_path, b.domain_id, domains_.size())));
    }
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
    LockstepHook(sim::Kernel& kernel, const std::vector<ScModelAdapter*>& domains,
                 std::vector<ResolvedBinding>& binds, CosimReport& rep, XGuardMode mode,
                 std::optional<uint64_t> max_time, uint32_t max_deltas, std::optional<Error>& fatal)
        : kernel_(kernel),
          domains_(domains),
          binds_(binds),
          rep_(rep),
          mode_(mode),
          max_time_(max_time),
          max_deltas_(max_deltas),
          fatal_(fatal) {}

    void ArmForCurrentTime() {
      kernel_.ScheduleReadWriteSynch([this]() { SyncDeltaAtNow(); });
      kernel_.ScheduleNextSimTime([this]() {
        deltas_at_cur_time_ = 0;
        synced_cur_time_ = false;
        ArmForCurrentTime();
      });
    }

    void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                       ProcessId driver) override {
      rep_.sv_wavedb.RecordTransition(sig, time, delta, value, driver, false);
    }

    void SyncDeltaAtNow() {
      if (fatal_.has_value()) {
        return;
      }
      const uint64_t time = kernel_.CurrentTime();
      const StateBuffer& state = kernel_.State();

      // 1. Advance every domain to `time` BEFORE driving inputs at `time`.
      for (ScModelAdapter* dom : domains_) {
        dom->AdvanceTo(time);
      }

      // 2. Push SV -> external domain inputs with XGuard / real-finiteness enforcement.
      for (const ResolvedBinding& rb : binds_) {
        if (!rb.cfg.sv_to_sc) {
          continue;
        }
        const auto sv_val = state.ReadEffective(rb.sv_sig);
        if (!sv_val.has_value()) {
          continue;
        }
        ScModelAdapter& dom = *domains_[rb.cfg.domain_id];
        if (rb.cfg.is_real) {
          const auto rv = std::bit_cast<double>(sv_val->Resize(64, false).ToU64().value_or(0));
          if (rb.cfg.check_finite_real && !std::isfinite(rv)) {
            rep_.x_violations.push_back(XGuardViolation{
                .time = time,
                .sv_signal = rb.cfg.sv_path,
                .sc_port = rb.cfg.sc_port,
                .sv_value = fmt::format("{}", rv),
            });
            if (mode_ == XGuardMode::kStrictError) {
              fatal_ = Error::Make(
                  ErrorCode::kRuntime,
                  fmt::format("SV->RNM non-finite real violation at t={}: '{}' ({}) -> '{}'", time,
                              rb.cfg.sv_path, rv, rb.cfg.sc_port));
              kernel_.RequestFinish();
              return;
            }
          }
          dom.WriteRealPort(rb.cfg.sc_port, rv);
          rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, kernel_.CurrentDelta(),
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
            kernel_.RequestFinish();
            return;
          }
          to_sc = sv_val->ToTwoState();
        }
        dom.WritePort(rb.cfg.sc_port, to_sc);
        rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, kernel_.CurrentDelta(), to_sc);
      }

      // 3. Settle zero-time deltas in all domains in deterministic domain order.
      for (ScModelAdapter* dom : domains_) {
        dom->SettleDeltas(time);
      }
      synced_cur_time_ = true;

      // 4. Read external outputs and drive SV ports inside the active delta-cycle loop!
      bool any_sv_driven_change = false;
      for (const ResolvedBinding& rb : binds_) {
        if (rb.cfg.sv_to_sc) {
          continue;
        }
        ScModelAdapter& dom = *domains_[rb.cfg.domain_id];
        std::optional<Logic4> sc_val;
        if (rb.cfg.is_real) {
          if (const auto rv = dom.ReadRealPort(rb.cfg.sc_port); rv.has_value()) {
            sc_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(*rv), false);
          }
        } else {
          sc_val = dom.ReadPort(rb.cfg.sc_port);
        }
        if (rb.cfg.drive_sv && sc_val.has_value()) {
          const auto prev = state.ReadEffective(rb.sv_sig);
          const Logic4 sized = sc_val->Resize(rb.cfg.width, false);
          if (!prev.has_value() || *prev != sized) {
            const auto dep = kernel_.ExternalDeposit(rb.sv_sig, sized);
            if (!dep.has_value()) {
              fatal_ = dep.error();
              kernel_.RequestFinish();
              return;
            }
            any_sv_driven_change = true;
          }
        }
      }

      // If any domain drove a new value into SV, loop another zero-time delta at `time`!
      if (any_sv_driven_change) {
        ++deltas_at_cur_time_;
        ++rep_.cosim_delta_cycles;
        if (max_deltas_ > 0u && deltas_at_cur_time_ > max_deltas_) {
          fatal_ = Error::Make(ErrorCode::kWatchdogTimeout,
                               fmt::format("cross-domain delta-cycle limit ({}) exceeded at t={}",
                                           max_deltas_, time));
          kernel_.RequestFinish();
          return;
        }
        kernel_.ScheduleReadWriteSynch([this]() { SyncDeltaAtNow(); });
      }
    }

    void OnPostponed(uint64_t time, const StateBuffer& state) override {
      if (fatal_.has_value()) {
        return;
      }
      if (!synced_cur_time_) {
        SyncDeltaAtNow();
        if (fatal_.has_value()) {
          return;
        }
      }
      // Record final settled traces at `time` for `DiffTraces`.
      for (const ResolvedBinding& rb : binds_) {
        if (rb.cfg.sv_to_sc) {
          continue;
        }
        ScModelAdapter& dom = *domains_[rb.cfg.domain_id];
        std::optional<Logic4> sc_val;
        if (rb.cfg.is_real) {
          if (const auto rv = dom.ReadRealPort(rb.cfg.sc_port); rv.has_value()) {
            sc_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(*rv), false);
          }
        } else {
          sc_val = dom.ReadPort(rb.cfg.sc_port);
        }
        if (const auto sv_val = state.ReadEffective(rb.sv_sig); sv_val.has_value()) {
          rep_.sv_wavedb.RecordTransition(rb.sv_sig, time, 0, *sv_val);
        }
        if (sc_val.has_value()) {
          rep_.sc_wavedb.RecordTransition(rb.sc_wave_sig, time, 0, *sc_val);
        }
      }

      // Schedule earliest independent event timestamp across all external domains.
      std::optional<uint64_t> earliest_next;
      for (const ScModelAdapter* dom : domains_) {
        if (const auto next_t = dom->NextEventTime(time);
            next_t.has_value() && *next_t > time &&
            (!max_time_.has_value() || *next_t <= *max_time_)) {
          if (!earliest_next.has_value() || *next_t < *earliest_next) {
            earliest_next = *next_t;
          }
        }
      }
      if (earliest_next.has_value() && scheduled_sc_times_.insert(*earliest_next).second) {
        kernel_.ScheduleAfterDelay(*earliest_next - time, []() {});
      }
    }

   private:
    sim::Kernel& kernel_;
    const std::vector<ScModelAdapter*>& domains_;
    std::vector<ResolvedBinding>& binds_;
    CosimReport& rep_;
    XGuardMode mode_;
    std::optional<uint64_t> max_time_;
    uint32_t max_deltas_ = 1024;
    uint32_t deltas_at_cur_time_ = 0;
    bool synced_cur_time_ = false;
    std::unordered_set<uint64_t> scheduled_sc_times_;
    std::optional<Error>& fatal_;
  };

  std::optional<Error> fatal_err;
  const std::optional<uint64_t> max_time_opt = options.max_time;
  sim::Kernel kernel(design_, std::move(options));
  LockstepHook hook(kernel, domains_, resolved, report, xguard_mode_, max_time_opt,
                    max_cosim_deltas_per_time_, fatal_err);
  for (const ir::SimSignal& s : design_.signals) {
    if (const auto init_v = kernel.State().ReadEffective(s.id); init_v.has_value()) {
      report.sv_wavedb.RecordTransition(s.id, 0, 0, *init_v);
    }
  }
  kernel.SetPhaseHook(&hook);
  hook.ArmForCurrentTime();

  SVPP_ASSIGN_OR_RETURN(const sim::RunResult sim_res, kernel.Run());
  if (fatal_err.has_value()) {
    return std::unexpected(std::move(*fatal_err));
  }

  report.end_time = sim_res.end_time;

  // Compare bound output ports between SV DUT and external domain reference (at t >=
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
