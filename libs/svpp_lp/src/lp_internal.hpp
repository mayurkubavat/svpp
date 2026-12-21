// =============================================================================
// libs/svpp_lp/src/lp_internal.hpp — Internal Runtime Declarations for svpp_lp
// =============================================================================
//
// ARCHITECTURAL INVARIANTS
// ------------------------
// * This header is private to `libs/svpp_lp/src/` and is the ONLY place where
//   `systemc-lp`, `SystemC`, and `yyjson` headers are pulled in.
// * Every public virtual override of `SvppLpEngine` catches all exceptions at
//   the `noexcept` boundary via `GuardStatus` or explicit `try`/`catch`.
// * In global SystemC co-sim mode (`options_.use_global_simcontext == true`),
//   every callback registered onto `sc_lp::sclp_simcontext::instance()` captures
//   `std::shared_ptr<CallbackGuard>` rather than raw `this`, so destroying or
//   re-elaborating `SvppLpEngine` cleanly detaches all callbacks with zero UAF.
// * Quiescent power-state legality checks (`CheckPsts`, `CheckPowerStateLegality`)
//   and cross-domain violation reporting run at `OnPreTimestep` / `OnPostStop`,
//   while delta-cycle signal corruptions (`SolveSupplySwitches`,
//   `EvaluateIsolations`, `EvaluateRetentions`, `ApplySimstateTransitions`,
//   and level-shifter force/release) settle during `OnPostDelta`.
// =============================================================================

/// @file lp_internal.hpp
/// @brief Private `svpp_lp` runtime types, expression evaluators, UPF extension
///        preprocessor declarations, and `SvppLpEngine` class definition.

#pragma once

#include <sysc/kernel/sc_power_policy_if.h>
#include <sysc_lp/datatypes/sclp_corrupt_policy.h>
#include <sysc_lp/datatypes/sclp_supply_types.h>
#include <sysc_lp/kernel/sclp_simcontext.h>
#include <sysc_lp/supply/sclp_upf_pkg.h>
#include <sysc_lp/upf/sclp_tcl_loader.h>
#include <sysc_lp/upf/sclp_upf_ir.h>
#include <yyjson.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/lp/lp_engine.hpp"

namespace svpp::lp::detail {

/// @brief Process-wide mutex serializing libtcl interpreter usage and global
///        `sc_lp::sclp_simcontext::instance()` accesses.
std::mutex& LpGlobalMutex();

/// @brief Allocates an `Error` safely inside a `noexcept` catch block without rethrowing.
[[nodiscard]] Error MakeSafeErrorObj(ErrorCode code, std::string_view prefix,
                                     std::string_view detail = {}) noexcept;

/// @brief Constructs a `sc_lp::supply_net_type` from supply state and microvolts.
[[nodiscard]] constexpr sc_lp::supply_net_type MakeSupplyNet(sc_lp::supply_state_e st,
                                                             int32_t uv) noexcept {
  return sc_lp::supply_net_type{.state = st, .voltage_uv = uv};
}

/// @brief Returns true if @p obj_path equals @p scope_prefix or descends from it via `.` or `[`.
bool PathMatchesPrefix(std::string_view obj_path, std::string_view scope_prefix) noexcept;

/// @brief Matches a normalized SystemVerilog path against a UPF glob or hierarchical prefix.
bool SinglePatternMatches(std::string_view sc_path, std::string_view pat);

/// @brief Matches a raw SV path against a UPF element pattern with optional design-top stripping.
bool UpfPathMatches(std::string_view raw_sv_path, std::string_view raw_upf_path,
                    std::string_view design_top);

/// @brief Builds a `Logic4` vector of all-`1` bits of width @p width.
Logic4 MakeAllOnes(uint32_t width, bool is_signed);

/// @brief Builds a deterministic SplitMix64-scrambled 2-state `Logic4` value from @p seed.
Logic4 MakeScrambledLogic4(uint32_t width, bool is_signed, uint64_t seed);

/// @brief Computes the corrupted `Logic4` replacement value under @p policy.
Logic4 ComputeCorruptValue(const Logic4& cur, uint32_t width, bool is_signed, bool four_state,
                           sim::LpCorruptPolicy policy, uint64_t seed);

/// @brief Converts `sim::LpCorruptPolicy` to `sc_lp::corrupt_policy_e`.
sc_lp::corrupt_policy_e ToSclpPolicy(sim::LpCorruptPolicy pol) noexcept;

/// @brief Converts `sc_lp::simstate_e` to `sim::LpSimState`.
sim::LpSimState FromSclpSimstate(sc_lp::simstate_e s) noexcept;

/// @brief Exact bitwise equality over both value and X/Z planes of two `Logic4` vectors.
bool Logic4EqualsExact(const Logic4& a, const Logic4& b) noexcept;

/// @brief Serializes a mutable `yyjson` document to a compact string and frees @p doc.
std::string WriteMutJson(yyjson_mut_doc* doc);

/// @brief Recursive-descent evaluator for UPF boolean switch/retention control expressions.
class BoolExprEval {
 public:
  BoolExprEval(std::string_view expr, const std::unordered_map<std::string, bool>& vars)
      : src_(expr), vars_(vars) {}
  bool Eval() { return ParseOr(); }

 private:
  std::string_view src_;
  size_t pos_ = 0;
  const std::unordered_map<std::string, bool>& vars_;
  void SkipWs();
  bool ParseOr();
  bool ParseXor();
  bool ParseAnd();
  bool ParseEq();
  bool ParseUnary();
};

/// @brief Recursive-descent evaluator for UPF `-supply_expr` supply-state/voltage predicates.
class SupplyExprEval {
 public:
  using SupplyLookupFn = std::function<sc_lp::supply_net_type(const std::string&)>;
  using StateLookupFn = std::function<std::string(const std::string&)>;
  SupplyExprEval(std::string_view expr, SupplyLookupFn sup_fn, StateLookupFn st_fn)
      : src_(expr), sup_fn_(std::move(sup_fn)), st_fn_(std::move(st_fn)) {}
  bool Eval();

 private:
  std::string_view src_;
  size_t pos_ = 0;
  SupplyLookupFn sup_fn_;
  StateLookupFn st_fn_;
  void SkipWs();
  std::string ReadIdent();
  bool ParseOr();
  bool ParseAnd();
  bool ParseUnary();
  bool MatchSupplyRhs(const sc_lp::supply_net_type& actual, const std::string& lhs_name);
  bool ParseAtom();
};

/// @brief Parsed `map_power_switch`, `map_isolation_cell`, or `map_retention_cell` record.
struct UpfCellMapDef {
  std::string kind;  ///< `"power_switch"`, `"isolation_cell"`, or `"retention_cell"`.
  std::string strategy_name;
  std::string domain;
  std::string scope;
  std::string lib_cell_type;
  std::vector<std::string> lib_cells;
  std::vector<std::pair<std::string, std::string>> port_map;
  std::vector<std::string> elements;
  bool resolved = false;
};

/// @brief Parsed UPF `bind_checker` power-aware monitor declaration.
struct UpfBoundCheckerDef {
  std::string instance_name;
  std::string checker_module;
  std::string target_scope;
  std::vector<std::string> elements;
  std::vector<std::pair<std::string, std::string>> port_connections;
};

/// @brief Sideband metadata extracted by `PreprocessUpfExtensions` for commands outside the
///        core `systemc-lp` Tcl loader.
struct UpfExtData {
  std::vector<UpfCellMapDef> cell_maps;
  std::vector<UpfBoundCheckerDef> checkers;
  std::unordered_map<std::string, std::string> ls_shifter_supply;
  std::set<std::string> any_clamp_isos;

  void Clear() {
    cell_maps.clear();
    checkers.clear();
    ls_shifter_supply.clear();
    any_clamp_isos.clear();
  }
};

/// @brief Preprocesses a UPF 3.1 script to expand hierarchical `load_upf <file> -scope
/// <hier_inst>`,
///        extract `map_*` / `bind_checker` / `-internal_supply_set` / `-clamp_value any`, and
///        emit clean Tcl for `sc_lp::sclp_tcl_loader`.
[[nodiscard]] Result<std::string> PreprocessUpfExtensions(std::string_view script,
                                                          const std::filesystem::path& base_dir,
                                                          UpfExtData& ext_out);

/// @brief Concrete IEEE 1801 UPF 3.1 implementation of `sim::PowerIntentEngine`.
class SvppLpEngine final : public sim::PowerIntentEngine {
 public:
  explicit SvppLpEngine(sim::LpOptions options);
  ~SvppLpEngine() override;

  SvppLpEngine(const SvppLpEngine&) = delete;
  SvppLpEngine& operator=(const SvppLpEngine&) = delete;

  std::string_view BackendName() const noexcept override { return "systemc-lp:upf3.1"; }

  Status OnElaborate(const ir::SimDesign& design, StateBuffer& state) noexcept override;
  Status OnPostDelta(uint64_t time, uint32_t delta, StateBuffer& state,
                     std::vector<SignalId>& changed_signals) noexcept override;
  Status OnPreTimestep(uint64_t time, StateBuffer& state,
                       std::vector<SignalId>& changed_signals) noexcept override;
  [[nodiscard]] std::optional<uint64_t> NextWakeupTime() const noexcept override;
  Status OnPostStop(StateBuffer& state) noexcept override;
  sim::LpSimState QueryDomainSimstate(std::string_view domain) const noexcept override;
  std::string QueryActivePst(std::string_view pst) const noexcept override;
  std::optional<std::string> DomainForSignal(std::string_view hier_path) const noexcept override;
  sim::PowerSummaryReport Summary() const noexcept override;
  std::vector<sim::PowerDomainEvent> DrainPendingEvents() noexcept override;
  std::vector<sim::PstTransitionEvent> DrainPendingPstTransitions() noexcept override;
  bool SupplyOn(std::string_view net_or_port, double voltage_v) noexcept override;
  bool SupplyOff(std::string_view net_or_port) noexcept override;
  bool SupplyPartialOn(std::string_view net_or_port, double voltage_v) noexcept override;
  bool SupplyUndetermined(std::string_view net_or_port) noexcept override;
  bool SupplyExists(std::string_view net_or_port) const noexcept override;
  int GetSupplyState(std::string_view net_or_port) const noexcept override;
  double GetSupplyVoltage(std::string_view net_or_port) const noexcept override;
  int GetDomainSimstateInt(std::string_view domain) const noexcept override;
  bool BindRuntimeChecker(std::string_view instance_name, std::string_view checker_module,
                          std::string_view target_scope) noexcept override;
  void RegisterBindCheckerHook(std::string_view checker_module,
                               sim::LpCheckerCallback callback) noexcept override;
  Result<std::vector<uint8_t>> SerializeState() const noexcept override;
  Status DeserializeState(std::span<const uint8_t> data, StateBuffer& state) noexcept override;

 private:
  /// @brief Lifetime guard captured by `systemc-lp` callbacks to prevent UAF after destruction
  ///        or re-elaboration in global SystemC co-simulation mode.
  struct CallbackGuard {
    std::mutex mu;
    SvppLpEngine* engine = nullptr;
  };

  /// @brief Runtime metadata and `external_var_ops` binding for one packed SV signal.
  struct BoundSignal {
    SignalId id = SignalId::Invalid();
    std::string hier_path;
    uint32_t width = 1;
    bool is_signed = false;
    bool four_state = true;
    bool is_sequential = false;
    bool is_input_port = false;
    std::string domain;
    std::string sink_domain;
    bool is_boundary = false;
    bool is_retained = false;
    bool has_iso_rule = false;
    bool no_isolation = false;
    bool iso_clamped = false;
    bool has_level_shifter = false;
    bool ls_corrupt_forced = false;
    bool simstate_enabled = true;
    sc_lp::corruption_control_e corrupt_control = sc_lp::corruption_control_e::ALL;
    std::shared_ptr<Logic4> retained_shadow;
    std::optional<Logic4> last_corrupted_val;
    sc_lp::external_var_ops ops;
  };

  /// @brief Runtime metadata and dual-rail `memory_array_ops` binding for one unpacked SV array.
  struct BoundMemory {
    ArrayId id = ArrayId::Invalid();
    std::string hier_path;
    uint32_t elem_width = 1;
    uint32_t elem_count = 0;
    bool elem_signed = false;
    bool elem_four_state = true;
    std::string periph_domain;
    std::string array_net;
    bool has_retention_rail = false;
    bool in_retention = false;
    bool array_was_off = false;
    std::vector<SignalId> comb_readers;
    std::shared_ptr<std::vector<Logic4>> snapshot_words;
    sc_lp::memory_array_ops ops;
  };

  /// @brief Runtime power-domain state tracked across delta cycles and timesteps.
  struct RuntimeDomain {
    std::string name;
    std::string primary_supply_set;
    std::string primary_power_net;
    std::string primary_ground_net;
    std::string controlling_switch;
    std::string active_power_state;
    std::string prev_active_power_state;
    sc_lp::simstate_e simstate = sc_lp::simstate_e::NORMAL;
    uint64_t collapse_epoch = 0;
    uint64_t jitter_step = 0;
    bool retention_valid = false;
    bool awaiting_restore = false;
    bool restored_ok = false;
    bool iso_asserted = false;
    bool has_iso_strategy = false;
    bool has_ret_strategy = false;
    bool simstate_behavior_enabled = true;
    sc_lp::corruption_control_e corrupt_control = sc_lp::corruption_control_e::ALL;
  };

  /// @brief Runtime ack-port state and pending `-ack_delay` wakeup schedule for a power switch.
  struct BoundAck {
    std::string port_name;
    double delay_ns = 0.0;
    SignalId ack_sig = SignalId::Invalid();
    bool initialized = false;
    bool target_high = false;
    bool actual_high = false;
    bool pending_rise = false;
    uint64_t rise_ready_time = 0;
  };

  /// @brief Bound power-switch runtime instance.
  struct BoundSwitch {
    sc_lp::upf_power_switch_def def;
    std::vector<std::pair<std::string, SignalId>> ctrls;
    std::vector<BoundAck> acks;
    bool fault_latched = false;
  };

  /// @brief Bound isolation strategy runtime instance.
  struct BoundIso {
    sc_lp::upf_isolation_def def;
    std::string domain;
    SignalId ctrl_sig = SignalId::Invalid();
    bool last_active = false;
    bool clamp_any = false;
    bool ctrl_unknown_viol_fired = false;
    std::vector<SignalId> target_signals;
    std::unordered_map<uint32_t, Logic4> latched_values;
  };

  /// @brief Bound retention strategy runtime instance.
  struct BoundRet {
    sc_lp::upf_retention_def def;
    std::string domain;
    SignalId save_sig = SignalId::Invalid();
    SignalId restore_sig = SignalId::Invalid();
    std::vector<std::pair<std::string, SignalId>> cond_vars;
    bool prev_save = false;
    bool prev_restore = false;
    bool initialized = false;
    bool sim_sr_hazard_fired = false;
    bool brownout_hazard_fired = false;
    bool ret_supply_off_hazard_fired = false;
    bool ret_cond_hazard_fired = false;
    std::vector<size_t> bound_sig_indices;
  };

  /// @brief Runtime Power State Table (PST) coverage and legality tracker.
  struct RuntimePst {
    std::string name;
    std::string active_state;
    std::string prev_active_state;
    bool is_legal = true;
    std::vector<std::string> legal_states;
    std::set<std::string> hit_states;
    std::set<std::string> hit_transitions;
  };

  /// @brief Bound level-shifter strategy runtime instance.
  struct BoundLevelShifter {
    sc_lp::upf_level_shifter_def def;
    std::string domain;
    std::string shifter_supply_set;
    std::vector<size_t> bound_sig_indices;
  };

  /// @brief Bound `bind_checker` power-aware monitor runtime instance.
  struct BoundCheckerRuntime {
    UpfBoundCheckerDef def;
    std::string domain;
    std::vector<std::pair<std::string, SignalId>> bound_ports;
    size_t eval_count = 0;
    size_t violation_count = 0;
    std::string last_violation_key;
  };

  template <typename Fn>
  static Status GuardStatus(Fn&& fn) noexcept {
    try {
      return fn();
    } catch (const std::exception& e) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", e.what()));
    } catch (const std::string& s) {
      return std::unexpected(MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", s));
    } catch (const char* s) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp exception: ", s != nullptr ? s : ""));
    } catch (...) {
      return std::unexpected(
          MakeSafeErrorObj(ErrorCode::kRuntime, "systemc-lp threw an unknown exception"));
    }
  }

  void DetachGlobalCallbacks() noexcept;
  [[nodiscard]] uint64_t NsToSimTicks(double delay_ns) const noexcept;
  std::string FindDomainForPath(std::string_view hier_path) const;
  bool MatchesRetentionElements(std::string_view hier_path, const std::vector<std::string>& elems,
                                const std::vector<std::string>& excls) const;
  bool IsElementRetained(std::string_view hier_path, std::string* domain_out = nullptr) const;
  SignalId FindSvSignal(std::string_view raw_path) const;
  bool ReadBoolSignal(SignalId sig, const StateBuffer& state) const;
  void RecordChanged(SignalId sig, std::vector<SignalId>& out) const;
  void EmitEvent(sim::PowerDomainEvent ev);
  void EmitPstTransition(sim::PstTransitionEvent ev);
  std::string ResolveSupplyTarget(std::string_view net_or_port) const;
  sc_lp::supply_net_type GetSupplyImpl(std::string_view net_or_port) const;
  bool SetSupplyImpl(std::string_view net_or_port, sc_lp::supply_state_e st,
                     int32_t voltage_uv) noexcept;
  Status LoadUpfIntent();
  Status OnElaborateImpl(const ir::SimDesign& design, StateBuffer& state);
  void ApplySimstateAndCorruptionOverrides();
  void BindPowerSwitches();
  void BindIsolations();
  void BindRetentions();
  void BindMemories(const ir::SimDesign& design,
                    const std::vector<std::vector<SignalId>>& array_comb_readers);
  void BindPsts();
  void RegisterGlobalSimcontextBindings();
  void CollectDomainSignals(std::string_view domain_name, std::vector<SignalId>& ids_out,
                            std::vector<std::string>& paths_out) const;
  static bool SignalAllowsCorruption(const BoundSignal& bs) noexcept;
  void EvaluateIsolations(uint64_t time, uint32_t delta, StateBuffer& state,
                          std::vector<SignalId>& changed);
  Status OnPostDeltaImpl(uint64_t time, uint32_t delta, StateBuffer& state,
                         std::vector<SignalId>& changed);
  Status OnPreTimestepImpl(uint64_t time, StateBuffer& state, std::vector<SignalId>& changed);
  Status OnPostStopImpl(StateBuffer& state);
  void SolveSupplySwitches(uint64_t time, const StateBuffer& state, std::vector<SignalId>& changed);
  void EvaluatePowerStates(const StateBuffer& state,
                           std::unordered_map<std::string, bool>& logic_vars_out,
                           std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates_out);
  void EvaluateRetentions(uint64_t time, uint32_t delta, const StateBuffer& state,
                          const std::unordered_map<std::string, bool>& logic_vars,
                          const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates);
  void ApplySimstateTransitions(
      uint64_t time, uint32_t delta,
      const std::unordered_map<std::string, sc_lp::simstate_e>& next_simstates);
  void CheckDualRailSrams(uint64_t time, uint32_t delta);
  void CheckPsts(uint64_t time);
  void BindLevelShiftersAndExtensions();
  void RunExtensionLint();
  void CheckPowerStateLegality(uint64_t time, uint32_t delta);
  void EvaluateCrossDomainChecks(uint64_t time, uint32_t delta, StateBuffer& state,
                                 std::vector<SignalId>& changed, bool emit_violations);
  void EvaluateBoundCheckers(uint64_t time, uint32_t delta, const StateBuffer& state);
  void AppendExtensionSummary(sim::PowerSummaryReport& rep) const;
  void RunStaticLint();
  sim::PowerSummaryReport BuildSummaryImpl() const;

  sim::LpOptions options_;
  sc_lp::upf_design_intent intent_;
  UpfExtData ext_data_;
  std::string upf_source_;
  bool enabled_ = false;
  bool elaborated_ = false;
  uint64_t last_time_ = 0;
  uint32_t last_delta_ = 0;
  int32_t timescale_prec_exp_ = -9;

  std::shared_ptr<CallbackGuard> callback_guard_;
  StateBuffer* live_state_ = nullptr;
  std::vector<SignalId>* active_changed_ = nullptr;

  std::map<std::string, sc_lp::supply_net_type> net_values_;
  std::map<std::string, RuntimeDomain> domains_;
  std::map<std::string, RuntimePst> psts_;
  std::unordered_map<std::string, std::string> active_ss_states_;
  std::unordered_map<std::string, std::string> prev_ss_states_;

  std::vector<BoundSignal> bound_signals_;
  std::vector<BoundMemory> bound_memories_;
  std::vector<BoundSwitch> switches_;
  std::vector<BoundIso> isolations_;
  std::vector<BoundRet> retentions_;
  std::vector<BoundLevelShifter> level_shifters_;
  std::vector<BoundCheckerRuntime> bound_checkers_;
  std::unordered_map<std::string, sim::LpCheckerCallback> checker_hooks_;
  std::unordered_map<std::string, std::string> last_xdom_violation_;
  std::unordered_map<std::string, std::string> last_illegal_state_;

  std::vector<std::string> lint_findings_;
  std::vector<sim::PowerDomainEvent> all_events_;
  std::vector<sim::PowerDomainEvent> pending_events_;
  std::vector<sim::PstTransitionEvent> all_pst_transitions_;
  std::vector<sim::PstTransitionEvent> pending_pst_transitions_;
};

}  // namespace svpp::lp::detail
