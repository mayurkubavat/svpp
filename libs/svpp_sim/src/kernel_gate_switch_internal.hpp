// =============================================================================
// kernel_gate_switch_internal.hpp — Runtime Gate/Switch/Strength/Trireg Engine
// =============================================================================
/// @file kernel_gate_switch_internal.hpp
/// @brief Private data structures for the gate/switch/strength/trireg runtime engine.

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/gls_timing.hpp"

namespace svpp::sim {

/// Runtime solver for IEEE 1800-2023 §6.6 / §10.11 / §28 strengths, switches,
/// `trireg` capacitive charge/decay, net/gate `#(r,f,t)` delays, and `alias`es.
class GateSwitchEngine {
 public:
  using CommitSignalFn = std::function<void(SignalId, const Logic4&, ProcessId)>;
  using ScheduleWakeFn = std::function<void(uint64_t)>;

  GateSwitchEngine(const ir::SimDesign& design, ir::MtmCorner corner, GlsDelayMode delay_mode,
                   CommitSignalFn commit_fn, ScheduleWakeFn wake_fn);

  /// Initializes supply rails, `pullup`/`pulldown`, MOS/passive switches, aliases, and `trireg`s.
  void InitializeAtZero(StateBuffer& state);

  /// Handles a multi-driver `SimNet` driver write (strength + inertial delay + resolution).
  void OnNetDriverWrite(StateBuffer& state, NetId net_id, DriverId drv_id, const Logic4& slice_val,
                        ProcessId driver, uint64_t now);

  /// Intercepts direct (non-net) continuous-assign/gate writes that carry `#(r,f,t)` delays.
  [[nodiscard]] bool InterceptDirectDriverWrite(StateBuffer& state, SignalId sig,
                                                const Logic4& new_val, ProcessId driver,
                                                uint64_t now);

  /// Notifies the engine of any committed signal change (wakes MOS & passive switch inputs/ctrls).
  void OnSignalChanged(StateBuffer& state, SignalId sig, uint64_t now);

  /// Delivers all pending delayed driver, net, switch-control, and `trireg` decay events at `now`.
  void FlushEventsAtTime(StateBuffer& state, uint64_t now);

  /// Returns live resolved 8-level strength for `(sig, bit)` (for VPI `vpiStrengthVal`).
  [[nodiscard]] std::optional<ir::StrengthBit> GetSignalBitStrength(
      SignalId sig, uint32_t bit = 0) const noexcept;

  /// Appends all `SignalId`s referenced by active gate/switch/pull/alias/strength/trireg/delay
  /// topology into @p out (deduplicated).
  void CollectHookedSignals(std::vector<SignalId>& out) const;

  /// Populates @p out_mask (sized to `design_.nets.size()`) with `1` for every net that
  /// participates in switches, pulls, aliases, array bridges, trireg/supply/tri0/tri1,
  /// non-default drive strength, or net/driver delays, and `0` for ordinary nets.
  void CollectActiveNets(std::vector<uint8_t>& out_mask) const;

  /// Seeds a previously bypassed net's driver strength vectors from @p drivers when dynamic VPI
  /// mutation activates gate/switch handling for that net.
  void SyncBypassedNetDrivers(NetId net_id, const std::vector<Logic4>& drivers);

  /// Returns the number of nets whose per-net strength/resolved state has been lazily allocated.
  [[nodiscard]] size_t AllocatedNetCount() const noexcept { return allocated_net_count_; }

  // Live VPI delay reflection & mutation (IEEE 1800-2023 §38.17 / §38.28).
  struct PrimitiveDelayView {
    ScopeId scope = ScopeId::Invalid();
    std::string name;
    ir::DelayTuple delays;
    double scale = 1.0;
  };
  [[nodiscard]] size_t PrimitiveCount() const noexcept;
  [[nodiscard]] std::optional<PrimitiveDelayView> GetPrimitiveDelay(size_t idx) const;
  [[nodiscard]] bool PutPrimitiveDelay(size_t idx, const ir::DelayTuple& delays, double scale,
                                       bool append);
  [[nodiscard]] std::optional<std::pair<ir::DelayTuple, double>> GetNetDelay(SignalId sig) const;
  [[nodiscard]] bool PutNetDelay(SignalId sig, const ir::DelayTuple& delays, double scale,
                                 bool append);

 private:
  struct PendingDriverWrite {
    NetId net = NetId::Invalid();
    DriverId driver = DriverId::Invalid();
    ProcessId proc = ProcessId::Invalid();
    uint64_t gen = 0;
    std::vector<ir::StrengthBit> sbits;
  };

  struct PendingDirectWrite {
    SignalId sig = SignalId::Invalid();
    ProcessId proc = ProcessId::Invalid();
    uint64_t gen = 0;
    Logic4 value;
  };

  struct PendingNetCommit {
    NetId net = NetId::Invalid();
    uint64_t gen = 0;
    Logic4 value;
    std::vector<ir::StrengthBit> sbits;
  };

  struct PendingSwitchCtrl {
    size_t sw_idx = 0;
    uint32_t bit = 0;
    uint64_t gen = 0;
    Bit4 ctrl_state = Bit4::kX;
  };

  struct PendingTriregDecay {
    NetId net = NetId::Invalid();
    uint32_t bit = 0;
    uint64_t gen = 0;
  };

  struct BidiEdge {
    uint32_t node_a = 0;
    uint32_t node_b = 0;
    bool is_alias = false;
    bool is_resistive = false;
    size_t sw_idx = 0;
    uint32_t sw_bit = 0;
  };

  struct SwitchComponent {
    std::vector<uint32_t> nets;
    /// Flat node list `(net_idx, bit_idx)` in this component.
    std::vector<std::pair<uint32_t, uint32_t>> nodes;
    std::unordered_map<uint64_t, uint32_t> node_id_by_net_bit;
    std::vector<BidiEdge> edges;
    /// Effective wired kind per alias equivalence class (if any aliased member is wand/wor).
    std::vector<NetKind> alias_net_kind;
  };

  struct NetRuntimeState {
    std::vector<std::vector<ir::StrengthBit>> driver_strengths;
    std::vector<ir::StrengthBit> resolved;
    Logic4 last_committed;
    Logic4 last_scheduled;
    std::vector<Bit4> trireg_charge;
    std::vector<bool> trireg_is_cap;
    std::vector<uint64_t> trireg_decay_gen;
  };

  void BuildTopology();
  [[nodiscard]] NetRuntimeState& EnsureNetState(size_t net_idx);
  [[nodiscard]] ir::StrengthBit DefaultInitialBitStrength(size_t net_idx) const noexcept;
  void ApplyDriverStrength(StateBuffer& state, NetId net_id, DriverId drv_id,
                           const std::vector<ir::StrengthBit>& sbits, ProcessId driver,
                           uint64_t now);
  void ResolveNetOrComponent(StateBuffer& state, NetId net_id, ProcessId driver, uint64_t now);
  void ResolveSingleNet(StateBuffer& state, uint32_t net_idx, ProcessId driver, uint64_t now);
  void ResolveComponent(StateBuffer& state, size_t comp_idx, ProcessId driver, uint64_t now);
  void CommitResolvedNet(StateBuffer& state, uint32_t net_idx, const Logic4& new_logic,
                         const std::vector<ir::StrengthBit>& new_sbits, ProcessId driver,
                         uint64_t now);
  void EvalMosSwitch(StateBuffer& state, size_t sw_idx, uint64_t now);
  void UpdatePassiveSwitchCtrl(StateBuffer& state, size_t sw_idx, uint64_t now, bool immediate);
  [[nodiscard]] ir::StrengthBit ReadTerminalStrengthBit(const StateBuffer& state,
                                                        const ir::SignalBitRef& ref,
                                                        uint32_t bit_offset) const noexcept;
  [[nodiscard]] Bit4 ReadTerminalBit(const StateBuffer& state, const ir::SignalBitRef& ref,
                                     uint32_t bit_offset) const noexcept;
  [[nodiscard]] uint64_t ComputeTransitionTicks(const ir::DelayTuple& tup, double scale, Bit4 from,
                                                Bit4 to) const noexcept;
  [[nodiscard]] static uint64_t PackNetBit(uint32_t net_idx, uint32_t bit) noexcept {
    return (static_cast<uint64_t>(net_idx) << 32u) | bit;
  }

  const ir::SimDesign& design_;
  ir::MtmCorner corner_ = ir::MtmCorner::kTyp;
  GlsDelayMode delay_mode_ = GlsDelayMode::kSpecify;
  CommitSignalFn commit_fn_;
  ScheduleWakeFn wake_fn_;

  // Mutable copies of delay/strength metadata for live VPI `vpi_put_delays` mutation.
  std::vector<ir::NetStrengthDelayIR> net_meta_;
  std::unordered_map<uint32_t, size_t> net_meta_by_net_;
  std::vector<ir::DriverStrengthDelayIR> driver_meta_;
  std::unordered_map<uint64_t, size_t> driver_meta_by_key_;
  std::unordered_map<uint32_t, size_t> driver_meta_by_proc_;
  std::vector<ir::DelayTuple> switch_delays_;
  std::vector<double> switch_scales_;

  // Lazily allocated per-net driver strengths, resolved strengths & `trireg` state.
  std::vector<std::unique_ptr<NetRuntimeState>> net_state_;
  size_t allocated_net_count_ = 0u;

  // Bidirectional switch & alias connected components.
  std::vector<SwitchComponent> components_;
  std::vector<uint32_t> net_to_comp_;

  // Passive switch live control state (`kOne`=ON, `kZero`=OFF, `kX`=uncertain) per bit.
  std::vector<std::vector<Bit4>> passive_ctrl_state_;
  std::vector<std::vector<uint64_t>> passive_ctrl_gen_;

  // Signal -> sensitive MOS switches and passive switches.
  std::vector<std::vector<size_t>> mos_by_sig_;
  std::vector<std::vector<size_t>> passive_by_ctrl_sig_;

  // Generation guards for inertial delay cancellation.
  std::unordered_map<uint64_t, uint64_t> drv_write_gen_;
  std::unordered_map<uint64_t, Logic4> drv_last_scheduled_;
  std::unordered_map<uint32_t, uint64_t> direct_write_gen_;
  std::unordered_map<uint32_t, Logic4> direct_last_scheduled_;
  std::vector<uint64_t> net_commit_gen_;

  // Scheduled future events on the time wheel.
  std::map<uint64_t, std::vector<PendingDriverWrite>> pending_drv_writes_;
  std::map<uint64_t, std::vector<PendingDirectWrite>> pending_direct_writes_;
  std::map<uint64_t, std::vector<PendingNetCommit>> pending_net_commits_;
  std::map<uint64_t, std::vector<PendingSwitchCtrl>> pending_sw_ctrls_;
  std::map<uint64_t, std::vector<PendingTriregDecay>> pending_trireg_decays_;

  std::vector<uint8_t> resolving_net_;
  std::vector<uint8_t> resolving_comp_;
  bool initialized_ = false;
};

}  // namespace svpp::sim
