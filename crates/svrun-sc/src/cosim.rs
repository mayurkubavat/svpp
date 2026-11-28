//! Rung 3 lockstep IEEE 1666 SystemC 3.0 ↔ IEEE 1800-2023 SystemVerilog co-simulation.
//!
//! Couples [`svrun::Simulator`] and [`ScRuntime`] in exact delta-cycle and
//! time-wheel lockstep via [`svrun::scheduler::PhaseHook`], samples settled
//! SystemC reference ports into a [`WaveDb`], feeds [`svrun_wavedb::diff_traces`],
//! and merges live SV→SC two-state [`XGuardEvent`]s into an
//! `svrun.evidence/1` [`EvidencePacket`].

#![forbid(unsafe_code)]

#[cfg(svrun_has_systemc)]
use std::cell::RefCell;
#[cfg(svrun_has_systemc)]
use std::rc::Rc;

#[cfg(not(svrun_has_systemc))]
use svrun::ir::SimDesign;
#[cfg(svrun_has_systemc)]
use svrun::ir::{SignalId, SimDesign};
use svrun::scheduler::PhaseHook;
#[cfg(svrun_has_systemc)]
use svrun::{logic4_to_wave_value, Bit4, DebugSession, Logic4, Simulator, StateBuffer};
use svrun::{SimOptions, SimOutput};
#[cfg(svrun_has_systemc)]
use svrun_wavedb::{
    EvidenceKind, EvidencePayload, PortMapping, TraceMapping, WaveDb, WaveSignalId, WaveSignalSpec,
    EVIDENCE_SCHEMA_V1,
};
#[cfg(not(svrun_has_systemc))]
use svrun_wavedb::{EvidencePacket, PortMapping, WaveDb};

#[cfg(svrun_has_systemc)]
use svrun_wavedb::EvidencePacket;

#[cfg(svrun_has_systemc)]
use crate::bindings::{BindingDirection, BoundPortId, ScPortType};
use crate::bindings::{PortBindingSpec, SvrunScModuleBridge};
use crate::error::{ScError, ScResult};
use crate::runtime::{ScConfig, ScRuntime};
use crate::xguard::XGuardEvent;

/// Default maximum SystemC delta cycles permitted at a single timestamp.
pub const DEFAULT_MAX_SC_DELTAS: u64 = 10_000;

/// Configuration for a Rung 3 lockstep SystemC ↔ SystemVerilog co-simulation run.
#[derive(Clone, Debug)]
pub struct LockstepConfig {
    /// SystemVerilog simulation options (`record_trace_index` and
    /// `record_attribution` are forced `true` during co-simulation).
    pub sim_options: SimOptions,
    /// SystemC runtime configuration (timescale ps/tick and optional TLM global quantum).
    pub sc_config: ScConfig,
    /// Registered SystemC `SC_MODULE` type name (e.g., `"CombAluRef"`).
    pub sc_module_type: String,
    /// SystemC top-level instance name (defaults to `sc_module_type` if empty).
    pub sc_instance_name: String,
    /// Active SV ↔ SC pin bindings (`SvToSc`, `ScToSv`, `InOut`).
    pub bindings: Vec<PortBindingSpec>,
    /// Read-only comparison mappings between reference SystemC ports and SV DUT signals.
    pub comparisons: Vec<PortMapping>,
    /// Optional clock signal path for posedge-qualified comparisons (`TraceMapping::clock_signal`).
    pub clock_signal: Option<String>,
    /// Stop co-simulation immediately at the first Postponed divergence.
    pub stop_on_divergence: bool,
    /// Stop co-simulation immediately on the first SV→SC two-state X-guard violation.
    pub stop_on_x_guard: bool,
    /// Maximum SystemC delta cycles allowed at a single timestamp (`0` uses [`DEFAULT_MAX_SC_DELTAS`]).
    pub max_sc_deltas: u64,
    /// Backward active driver cone depth passed to [`svrun_wavedb::diff_traces`].
    pub cone_depth: usize,
    /// Maximum token budget for the emitted `svrun.evidence/1` packet.
    pub max_tokens: usize,
}

impl Default for LockstepConfig {
    fn default() -> Self {
        Self {
            sim_options: SimOptions::default(),
            sc_config: ScConfig::default(),
            sc_module_type: String::new(),
            sc_instance_name: String::new(),
            bindings: Vec::new(),
            comparisons: Vec::new(),
            clock_signal: None,
            stop_on_divergence: false,
            stop_on_x_guard: false,
            max_sc_deltas: DEFAULT_MAX_SC_DELTAS,
            cone_depth: 4,
            max_tokens: 1_800,
        }
    }
}

/// Complete output of a Rung 3 lockstep dual-DUT co-simulation run.
#[derive(Clone, Debug)]
pub struct LockstepResult {
    /// Final `svrun` simulation output (`stdout`, `end_time`, `delta_count`, `stop_reason`, `stats`).
    pub sim_output: SimOutput,
    /// Reference SystemC [`WaveDb`] aligned to the DUT timescale.
    pub ref_wavedb: WaveDb,
    /// SystemVerilog DUT [`WaveDb`] with full trace index and driver/branch attribution.
    pub dut_wavedb: WaveDb,
    /// `svrun.evidence/1` `DiffTraces` evidence packet (including merged SV→SC X-guard violations).
    pub evidence: EvidencePacket,
    /// Chronological SV→SC two-state [`XGuardEvent`]s captured at runtime.
    pub x_guard_events: Vec<XGuardEvent>,
    /// Total SystemC kernel delta cycles executed during co-simulation.
    pub sc_deltas: u64,
    /// `true` if simulation stopped early due to `stop_on_divergence` or `stop_on_x_guard`.
    pub early_stop: bool,
    /// `true` if SystemC teardown retired an un-collectable `sc_simcontext` (live `SC_THREAD`).
    pub sc_retired: bool,
}

#[cfg(svrun_has_systemc)]
#[derive(Clone, Debug)]
struct ObservedRefSignal {
    bound_id: BoundPortId,
    wave_id: WaveSignalId,
    last_value: Option<Logic4>,
}

#[cfg(svrun_has_systemc)]
#[derive(Clone, Debug)]
struct ComparisonCheck {
    obs_idx: usize,
    dut_sig_id: SignalId,
    is_two_state_ref: bool,
    ignore_x_on_ref: bool,
}

#[cfg(svrun_has_systemc)]
struct LockstepState {
    rt: Option<ScRuntime>,
    bridge: SvrunScModuleBridge,
    sc_config: ScConfig,
    ref_wavedb: WaveDb,
    observed: Vec<ObservedRefSignal>,
    checks: Vec<ComparisonCheck>,
    clock_signal: Option<SignalId>,
    prev_clock_bit: Bit4,
    stop_on_divergence: bool,
    stop_on_x_guard: bool,
    max_sc_deltas: u64,
    sc_deltas: u64,
    seen_x_guard_count: usize,
    early_stop: bool,
    first_error: Option<ScError>,
}

#[cfg(svrun_has_systemc)]
impl LockstepState {
    fn latch_error(&mut self, err: ScError) {
        if self.first_error.is_none() {
            self.first_error = Some(err);
        }
        self.early_stop = true;
    }

    fn drain_sc_deltas(&mut self) -> ScResult<()> {
        let Some(rt) = self.rt.as_mut() else {
            return Ok(());
        };
        let mut steps = 0u64;
        while rt.has_pending_current() {
            if steps >= self.max_sc_deltas {
                return Err(ScError::DeltaLimitExceeded {
                    time_ps: rt.time_ps(),
                    max_deltas: self.max_sc_deltas,
                });
            }
            let _more = rt.step_delta()?;
            steps = steps.saturating_add(1);
        }
        self.sc_deltas = rt.delta_count().max(self.sc_deltas);
        Ok(())
    }

    fn next_pending_ticks(&self, current_time: u64) -> Option<u64> {
        let rt = self.rt.as_ref()?;
        let ps_per_tick = self.sc_config.timescale_ps_per_tick.max(1);
        if rt.has_pending_current() {
            return Some(current_time);
        }
        rt.next_pending_ps().map(|ps| ps.div_ceil(ps_per_tick))
    }

    fn collect_changed_sc_to_sv_writes(
        &self,
        state: &StateBuffer,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> ScResult<()> {
        let Some(rt) = self.rt.as_ref() else {
            return Ok(());
        };
        let mut candidates = Vec::new();
        self.bridge.sync_sc_to_sv(rt, &mut candidates)?;
        for (sig_id, next_val) in candidates {
            if let Some(cur_val) = read_state_logic4(state, sig_id) {
                if cur_val.val_words() != next_val.val_words()
                    || cur_val.xz_words() != next_val.xz_words()
                {
                    writes.push((sig_id, next_val));
                }
            }
        }
        Ok(())
    }

    fn sample_ref_ports(&mut self, time: u64) -> ScResult<()> {
        let Some(rt) = self.rt.as_ref() else {
            return Ok(());
        };
        self.ref_wavedb.set_end_time(time);
        for entry in &mut self.observed {
            let val = self.bridge.read_port_logic4(rt, entry.bound_id)?;
            let changed = entry.last_value.as_ref().is_none_or(|prev| {
                prev.val_words() != val.val_words() || prev.xz_words() != val.xz_words()
            });
            if changed {
                let wave_val = logic4_to_wave_value(&val, false);
                self.ref_wavedb
                    .record_sample(entry.wave_id, time, 0, wave_val)?;
                entry.last_value = Some(val);
            }
        }
        Ok(())
    }

    fn check_postponed_stop(&mut self, state: &StateBuffer) -> bool {
        let cur_xg_len = self.bridge.x_guard_events().len();
        if self.stop_on_x_guard && cur_xg_len > self.seen_x_guard_count {
            self.seen_x_guard_count = cur_xg_len;
            self.early_stop = true;
            return true;
        }
        self.seen_x_guard_count = cur_xg_len;

        let is_eval_tick = match self.clock_signal {
            None => true,
            Some(clk_id) => {
                let cur = read_state_bit0(state, clk_id);
                let posedge = self.prev_clock_bit != Bit4::One && cur == Bit4::One;
                self.prev_clock_bit = cur;
                posedge
            }
        };

        if !is_eval_tick || (!self.stop_on_divergence && !self.stop_on_x_guard) {
            return false;
        }

        for chk in &self.checks {
            let Some(ref_val) = self.observed[chk.obs_idx].last_value.as_ref() else {
                continue;
            };
            let Some(dut_val) = read_state_logic4(state, chk.dut_sig_id) else {
                continue;
            };
            let ref_w_raw = logic4_to_wave_value(ref_val, false);
            let dut_w_raw = logic4_to_wave_value(&dut_val, false);
            let x_guard = chk.is_two_state_ref && !dut_w_raw.is_known();
            if self.stop_on_x_guard && x_guard {
                self.early_stop = true;
                return true;
            }
            if self.stop_on_divergence {
                let aligned_w = ref_w_raw.width().max(dut_w_raw.width());
                let aligned_s = ref_w_raw.is_signed() && dut_w_raw.is_signed();
                let ref_w = ref_w_raw.resize(aligned_w, aligned_s);
                let dut_w = dut_w_raw.resize(aligned_w, aligned_s);
                let skip_cmp = chk.ignore_x_on_ref && !ref_w.is_known();
                let value_differs = !skip_cmp
                    && (ref_w.val_words() != dut_w.val_words()
                        || ref_w.xz_words() != dut_w.xz_words());
                if value_differs || x_guard {
                    self.early_stop = true;
                    return true;
                }
            }
        }
        false
    }
}

/// [`svrun::scheduler::PhaseHook`] adapter driving lockstep SystemC ↔ SystemVerilog execution.
pub struct LockstepPhaseHook {
    #[cfg(svrun_has_systemc)]
    state: Rc<RefCell<LockstepState>>,
    #[cfg(not(svrun_has_systemc))]
    _stub: (),
}

#[cfg(svrun_has_systemc)]
impl LockstepPhaseHook {
    fn new(state: Rc<RefCell<LockstepState>>) -> Self {
        Self { state }
    }
}

#[cfg(svrun_has_systemc)]
impl PhaseHook for LockstepPhaseHook {
    fn on_initialize_with_state(
        &mut self,
        _design: &SimDesign,
        state: &StateBuffer,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        let mut st = self.state.borrow_mut();
        if st.first_error.is_some() {
            return None;
        }
        if let Some(clk_id) = st.clock_signal {
            st.prev_clock_bit = read_state_bit0(state, clk_id);
        }
        let step_res = (|| -> ScResult<Option<u64>> {
            let Some(mut rt) = st.rt.take() else {
                return Ok(None);
            };
            let init_res = (|| -> ScResult<()> {
                st.bridge.init_sv_to_sc(&mut rt, state)?;
                rt.elaborate()?;
                Ok(())
            })();
            st.rt = Some(rt);
            init_res?;
            st.drain_sc_deltas()?;
            st.collect_changed_sc_to_sv_writes(state, writes)?;
            Ok(st.next_pending_ticks(0))
        })();
        match step_res {
            Ok(wakeup) => wakeup,
            Err(err) => {
                st.latch_error(err);
                None
            }
        }
    }

    fn on_delta_end_with_state(
        &mut self,
        time: u64,
        delta: u64,
        state: &StateBuffer,
        writes: &mut Vec<(SignalId, Logic4)>,
    ) -> Option<u64> {
        let mut st = self.state.borrow_mut();
        if st.first_error.is_some() {
            return None;
        }
        let step_res = (|| -> ScResult<Option<u64>> {
            let target_ps = st.sc_config.tick_to_ps(time)?;
            let Some(mut rt) = st.rt.take() else {
                return Ok(None);
            };
            let sync_res = (|| -> ScResult<()> {
                if rt.time_ps() < target_ps {
                    rt.advance_to(target_ps)?;
                }
                let _tripped = st.bridge.sync_sv_to_sc(&mut rt, state, time, delta)?;
                Ok(())
            })();
            st.rt = Some(rt);
            sync_res?;
            st.drain_sc_deltas()?;
            st.collect_changed_sc_to_sv_writes(state, writes)?;
            Ok(st.next_pending_ticks(time))
        })();
        match step_res {
            Ok(wakeup) => wakeup,
            Err(err) => {
                st.latch_error(err);
                None
            }
        }
    }

    fn on_postponed_with_state(&mut self, time: u64, state: &StateBuffer) -> bool {
        let mut st = self.state.borrow_mut();
        if st.first_error.is_some() {
            return true;
        }
        if let Err(err) = st.sample_ref_ports(time) {
            st.latch_error(err);
            return true;
        }
        st.check_postponed_stop(state)
    }

    fn next_pending_time(&mut self, current_time: u64) -> Option<u64> {
        let st = self.state.borrow();
        if st.first_error.is_some() {
            return None;
        }
        st.next_pending_ticks(current_time)
    }
}

#[cfg(not(svrun_has_systemc))]
impl PhaseHook for LockstepPhaseHook {}

/// Runs Rung 3 lockstep co-simulation for the configured `SC_MODULE` and SystemVerilog RTL.
pub fn run_lockstep(config: &LockstepConfig) -> ScResult<LockstepResult> {
    if config.sc_module_type.trim().is_empty() {
        return Err(ScError::InvalidConfig(
            "LockstepConfig::sc_module_type must be non-empty".to_string(),
        ));
    }
    run_lockstep_with_setup(config, |_, _, _| Ok(()))
}

/// Runs Rung 3 lockstep co-simulation with a custom pre-run setup callback for
/// TLM-2.0 socket wiring, multi-module topologies, or [`crate::QuantumKeeper`] configuration.
pub fn run_lockstep_with_setup<F>(config: &LockstepConfig, setup: F) -> ScResult<LockstepResult>
where
    F: FnOnce(&mut ScRuntime, &mut SvrunScModuleBridge, &SimDesign) -> ScResult<()>,
{
    config.sc_config.validate()?;
    #[cfg(svrun_has_systemc)]
    {
        let max_sc_deltas = if config.max_sc_deltas == 0 {
            DEFAULT_MAX_SC_DELTAS
        } else {
            config.max_sc_deltas
        };

        let mut sim_opts = config.sim_options.clone();
        sim_opts.record_trace_index = true;
        sim_opts.record_attribution = true;

        let mut sim = Simulator::from_options(&sim_opts)?;
        let mut rt = ScRuntime::new(config.sc_config)?;
        rt.set_max_deltas(max_sc_deltas)?;
        let mut bridge = SvrunScModuleBridge::new();

        let inst_name = if config.sc_instance_name.trim().is_empty() {
            config.sc_module_type.as_str()
        } else {
            config.sc_instance_name.as_str()
        };
        if !config.sc_module_type.trim().is_empty() {
            bridge.attach_module(&mut rt, &config.sc_module_type, inst_name)?;
        }

        setup(&mut rt, &mut bridge, sim.design())?;

        let mut bound_specs: Vec<(PortBindingSpec, BoundPortId)> =
            Vec::with_capacity(config.bindings.len());
        for spec in &config.bindings {
            let id = bridge.bind_port(&mut rt, sim.design(), spec.clone())?;
            bound_specs.push((spec.clone(), id));
        }

        let clock_signal = match &config.clock_signal {
            Some(clk_path) => {
                let id = sim.design().signal_by_path(clk_path).ok_or_else(|| {
                    ScError::InvalidBinding(format!(
                        "clock signal `{clk_path}` not found in SimDesign"
                    ))
                })?;
                Some(id)
            }
            None => None,
        };

        let mut ref_wavedb = WaveDb::new();
        let mut observed = Vec::new();
        let mut checks = Vec::new();
        let mut obs_by_port: Vec<(String, usize)> = Vec::new();

        for pm in &config.comparisons {
            if pm.ref_signal.trim().is_empty() || pm.dut_signal.trim().is_empty() {
                return Err(ScError::InvalidBinding(
                    "comparison PortMapping must specify non-empty ref_signal and dut_signal"
                        .to_string(),
                ));
            }
            let dut_sig_id = sim.design().signal_by_path(&pm.dut_signal).ok_or_else(|| {
                ScError::InvalidBinding(format!(
                    "DUT signal `{}` not found in SimDesign",
                    pm.dut_signal
                ))
            })?;
            let dut_decl = sim.design().signal(dut_sig_id).ok_or_else(|| {
                ScError::InvalidBinding(format!(
                    "invalid SignalId {} for DUT signal `{}`",
                    dut_sig_id.0, pm.dut_signal
                ))
            })?;

            let sc_port_name = strip_sc_instance_prefix(&pm.ref_signal, inst_name);
            let obs_idx = if let Some(&(_, existing_obs)) =
                obs_by_port.iter().find(|(name, _)| name == &pm.ref_signal)
            {
                existing_obs
            } else {
                let (bound_id, port_type) = resolve_comparison_port(
                    &mut rt,
                    &mut bridge,
                    &bound_specs,
                    sc_port_name,
                    &pm.ref_signal,
                    &pm.dut_signal,
                    dut_decl.width,
                    dut_decl.signed,
                    pm.is_two_state_ref,
                    &config.sc_module_type,
                )?;
                let wave_id = ref_wavedb.add_signal(
                    WaveSignalSpec::new(&pm.ref_signal, port_type.width())
                        .with_four_state(!port_type.is_two_state())
                        .with_signed(port_type.is_signed()),
                )?;
                if sc_port_name != pm.ref_signal {
                    ref_wavedb.register_lookup_alias(sc_port_name, wave_id);
                }
                if !inst_name.is_empty() {
                    let qualified = format!("{inst_name}.{sc_port_name}");
                    if qualified != pm.ref_signal {
                        ref_wavedb.register_lookup_alias(qualified, wave_id);
                    }
                }
                let idx = observed.len();
                observed.push(ObservedRefSignal {
                    bound_id,
                    wave_id,
                    last_value: None,
                });
                obs_by_port.push((pm.ref_signal.clone(), idx));
                idx
            };

            checks.push(ComparisonCheck {
                obs_idx,
                dut_sig_id,
                is_two_state_ref: pm.is_two_state_ref,
                ignore_x_on_ref: pm.ignore_x_on_ref,
            });
        }

        // Also record any active `ScToSv` / `InOut` bound outputs into `ref_wavedb` when not
        // already covered by `comparisons`, so `auto_match_by_name` works out-of-the-box.
        for (spec, bound_id) in &bound_specs {
            if !spec.direction.allows_sc_to_sv() {
                continue;
            }
            if ref_wavedb.signal_id(&spec.sc_port).is_some()
                || ref_wavedb.signal_id(&spec.sv_path).is_some()
            {
                continue;
            }
            let wave_id = ref_wavedb.add_signal(
                WaveSignalSpec::new(&spec.sv_path, spec.port_type.width())
                    .with_four_state(!spec.port_type.is_two_state())
                    .with_signed(spec.port_type.is_signed()),
            )?;
            if spec.sc_port != spec.sv_path {
                ref_wavedb.register_lookup_alias(&spec.sc_port, wave_id);
            }
            if !inst_name.is_empty() {
                let qualified = format!("{inst_name}.{}", spec.sc_port);
                if qualified != spec.sv_path {
                    ref_wavedb.register_lookup_alias(qualified, wave_id);
                }
            }
            let obs_idx = observed.len();
            observed.push(ObservedRefSignal {
                bound_id: *bound_id,
                wave_id,
                last_value: None,
            });
            if config.comparisons.is_empty() && config.stop_on_divergence {
                if let Some(dut_sig_id) = sim.design().signal_by_path(&spec.sv_path) {
                    checks.push(ComparisonCheck {
                        obs_idx,
                        dut_sig_id,
                        is_two_state_ref: spec.port_type.is_two_state(),
                        ignore_x_on_ref: false,
                    });
                }
            }
        }

        if config.stop_on_divergence && checks.is_empty() {
            return Err(ScError::InvalidConfig(
                "LockstepConfig::stop_on_divergence requires non-empty `comparisons` or auto-matched `ScToSv`/`InOut` bindings"
                    .to_string(),
            ));
        }

        let shared_state = Rc::new(RefCell::new(LockstepState {
            rt: Some(rt),
            bridge,
            sc_config: config.sc_config,
            ref_wavedb,
            observed,
            checks,
            clock_signal,
            prev_clock_bit: Bit4::X,
            stop_on_divergence: config.stop_on_divergence,
            stop_on_x_guard: config.stop_on_x_guard,
            max_sc_deltas,
            sc_deltas: 0,
            seen_x_guard_count: 0,
            early_stop: false,
            first_error: None,
        }));

        let hook = LockstepPhaseHook::new(Rc::clone(&shared_state));
        sim.set_phase_hook(Some(Box::new(hook)));

        let sim_res = sim.run(sim_opts.max_time);
        drop(sim.take_phase_hook());

        let mut state = Rc::try_unwrap(shared_state)
            .map_err(|_| {
                ScError::Runtime("lockstep phase hook still retained after simulation".to_string())
            })?
            .into_inner();
        let x_guard_events = state.bridge.drain_x_guard_events();
        let sc_deltas = state.sc_deltas;
        let early_stop = state.early_stop;
        let first_error = state.first_error.take();
        let mut ref_wavedb = std::mem::take(&mut state.ref_wavedb);
        drop(state.bridge);
        drop(state.rt.take());
        let sc_retired = ScRuntime::last_teardown_retired();

        if let Some(err) = first_error {
            return Err(err);
        }
        let sim_output = sim_res?;

        let dut_wavedb = sim.wavedb();
        ref_wavedb.set_timescale_exponent(dut_wavedb.timescale_exponent());

        let mapping = TraceMapping {
            ports: config.comparisons.clone(),
            auto_match_by_name: config.comparisons.is_empty(),
            t_start: 0,
            t_end: None,
            clock_signal: config.clock_signal.clone(),
            cone_depth: config.cone_depth.max(1),
            max_tokens: config.max_tokens.max(128),
        };
        let mut evidence = svrun_wavedb::diff_traces(&ref_wavedb, &dut_wavedb, &mapping);
        merge_x_guard_events(
            &mut evidence,
            &x_guard_events,
            &dut_wavedb,
            &mapping,
            inst_name,
        );

        Ok(LockstepResult {
            sim_output,
            ref_wavedb,
            dut_wavedb,
            evidence,
            x_guard_events,
            sc_deltas,
            early_stop,
            sc_retired,
        })
    }
    #[cfg(not(svrun_has_systemc))]
    {
        let _ = setup;
        Err(ScError::Unsupported(
            "SystemC 3.0 not installed".to_string(),
        ))
    }
}

#[cfg(svrun_has_systemc)]
fn strip_sc_instance_prefix<'a>(ref_signal: &'a str, instance_name: &str) -> &'a str {
    if !instance_name.is_empty() {
        if let Some(rest) = ref_signal
            .strip_prefix(instance_name)
            .and_then(|s| s.strip_prefix('.'))
        {
            if !rest.is_empty() {
                return rest;
            }
        }
    }
    ref_signal
}

#[cfg(svrun_has_systemc)]
#[allow(clippy::too_many_arguments)]
fn resolve_comparison_port(
    rt: &mut ScRuntime,
    bridge: &mut SvrunScModuleBridge,
    bound_specs: &[(PortBindingSpec, BoundPortId)],
    sc_port_name: &str,
    ref_signal: &str,
    dut_signal: &str,
    dut_width: u32,
    dut_signed: bool,
    is_two_state_ref: bool,
    module_type: &str,
) -> ScResult<(BoundPortId, ScPortType)> {
    if let Some((spec, id)) = bound_specs
        .iter()
        .find(|(s, _)| s.sc_port == sc_port_name || s.sv_path == ref_signal)
    {
        if spec.port_type.width() != dut_width {
            return Err(ScError::InvalidBinding(format!(
                "width mismatch comparing SystemC `{ref_signal}` ({} bits) with DUT `{dut_signal}` ({dut_width} bits)",
                spec.port_type.width()
            )));
        }
        return Ok((*id, spec.port_type));
    }

    let candidates = candidate_port_types(dut_width, dut_signed, is_two_state_ref);
    for dir in [
        BindingDirection::ScToSv,
        BindingDirection::InOut,
        BindingDirection::SvToSc,
    ] {
        for &port_type in &candidates {
            match bridge.bind_sc_port(rt, sc_port_name, dir, port_type) {
                Ok(id) => return Ok((id, port_type)),
                Err(ScError::InvalidConfig(msg)) => {
                    if msg.contains("SystemC port not found") {
                        return Err(ScError::InvalidBinding(format!(
                            "SystemC port `{sc_port_name}` (for comparison `{ref_signal}`) not found on `{module_type}`: {msg}"
                        )));
                    }
                }
                Err(other) => return Err(other),
            }
        }
    }

    Err(ScError::InvalidBinding(format!(
        "could not bind SystemC comparison port `{sc_port_name}` (from `{ref_signal}`) on `{module_type}` matching {dut_width}-bit DUT signal"
    )))
}

#[cfg(svrun_has_systemc)]
fn candidate_port_types(width: u32, signed: bool, is_two_state_ref: bool) -> Vec<ScPortType> {
    let w = width.max(1);
    if w == 1 {
        if is_two_state_ref {
            vec![
                ScPortType::Bool,
                ScPortType::ScUint(1),
                ScPortType::ScInt(1),
                ScPortType::ScBv(1),
                ScPortType::ScLogic,
                ScPortType::ScLv(1),
            ]
        } else {
            vec![
                ScPortType::Bool,
                ScPortType::ScLogic,
                ScPortType::ScUint(1),
                ScPortType::ScInt(1),
                ScPortType::ScLv(1),
                ScPortType::ScBv(1),
            ]
        }
    } else if w <= 64 {
        if signed {
            vec![
                ScPortType::ScInt(w),
                ScPortType::ScUint(w),
                ScPortType::ScLv(w),
                ScPortType::ScBv(w),
            ]
        } else if is_two_state_ref {
            vec![
                ScPortType::ScUint(w),
                ScPortType::ScInt(w),
                ScPortType::ScBv(w),
                ScPortType::ScLv(w),
            ]
        } else {
            vec![
                ScPortType::ScUint(w),
                ScPortType::ScInt(w),
                ScPortType::ScLv(w),
                ScPortType::ScBv(w),
            ]
        }
    } else if is_two_state_ref {
        vec![ScPortType::ScBv(w), ScPortType::ScLv(w)]
    } else {
        vec![ScPortType::ScLv(w), ScPortType::ScBv(w)]
    }
}

#[cfg(svrun_has_systemc)]
fn read_state_logic4(state: &StateBuffer, sig: SignalId) -> Option<Logic4> {
    let lay = state.layout(sig.0 as usize)?;
    let mut val = vec![0u32; lay.word_len];
    let mut xz = vec![0u32; lay.word_len];
    state.read_effective_words(sig.0 as usize, &mut val, &mut xz)?;
    Some(Logic4::from_planes(lay.width, lay.signed, val, xz))
}

#[cfg(svrun_has_systemc)]
fn read_state_bit0(state: &StateBuffer, sig: SignalId) -> Bit4 {
    let Some(lay) = state.layout(sig.0 as usize) else {
        return Bit4::X;
    };
    let mut val = vec![0u32; lay.word_len];
    let mut xz = vec![0u32; lay.word_len];
    if state
        .read_effective_words(sig.0 as usize, &mut val, &mut xz)
        .is_none()
    {
        return Bit4::X;
    }
    let v0 = (val.first().copied().unwrap_or(0) & 1) != 0;
    let x0 = (xz.first().copied().unwrap_or(0) & 1) != 0;
    match (v0, x0) {
        (false, false) => Bit4::Zero,
        (true, false) => Bit4::One,
        (false, true) => Bit4::X,
        (true, true) => Bit4::Z,
    }
}

#[cfg(svrun_has_systemc)]
fn qualify_x_guard_ref_signal(ev: &XGuardEvent, mapping: &TraceMapping, inst_name: &str) -> String {
    if let Some(pm) = mapping.ports.iter().find(|pm| {
        pm.dut_signal == ev.signal_path
            && (pm.ref_signal == ev.sc_port
                || strip_sc_instance_prefix(&pm.ref_signal, inst_name) == ev.sc_port)
    }) {
        return pm.ref_signal.clone();
    }
    if !inst_name.is_empty()
        && strip_sc_instance_prefix(&ev.sc_port, inst_name) == ev.sc_port
        && !ev.sc_port.contains('.')
    {
        format!("{inst_name}.{}", ev.sc_port)
    } else {
        ev.sc_port.clone()
    }
}

#[cfg(svrun_has_systemc)]
fn merge_x_guard_events(
    packet: &mut EvidencePacket,
    events: &[XGuardEvent],
    dut_wavedb: &WaveDb,
    mapping: &TraceMapping,
    inst_name: &str,
) {
    if events.is_empty() {
        return;
    }
    let max_tokens = mapping.max_tokens.max(128);
    let EvidencePayload::DiffTraces(ref mut diff) = packet.payload else {
        return;
    };

    let Some(min_event_time) = events.iter().map(|ev| ev.time).min() else {
        return;
    };
    let mut updated_t_div = false;
    let target_t_div = if diff.equivalent || diff.t_div.is_none_or(|td| min_event_time < td) {
        diff.equivalent = false;
        diff.t_div = Some(min_event_time);
        updated_t_div = true;
        min_event_time
    } else if let Some(td) = diff.t_div {
        td
    } else {
        return;
    };

    let mut added = false;
    for ev in events {
        if ev.time > target_t_div {
            continue;
        }
        let ref_sig = qualify_x_guard_ref_signal(ev, mapping, inst_name);
        let viol = ev.to_wavedb_violation(&ref_sig);
        let already_present = diff.x_guard_violations.iter().any(|existing| {
            existing.time == viol.time
                && existing.dut_signal == viol.dut_signal
                && (existing.ref_signal == viol.ref_signal
                    || strip_sc_instance_prefix(&existing.ref_signal, inst_name) == ev.sc_port)
        });
        if !already_present {
            diff.x_guard_violations.push(viol);
            added = true;
        }
    }

    if updated_t_div {
        diff.x_guard_violations.retain(|v| v.time <= target_t_div);
    }

    if !added && !updated_t_div {
        return;
    }

    diff.x_guard_violations
        .sort_by_key(|v| (v.time, v.dut_signal.clone(), v.ref_signal.clone()));

    if updated_t_div {
        // Reconcile `divergences` with the earlier/initial `t_div` so downstream
        // consumers (`svrun_ai::compute_t_div_hash`, `UiBridge`) never observe
        // stale post-`t_div` divergences or an empty divergence list at `t_div`.
        diff.divergences.retain(|d| d.time <= target_t_div);
        for ev in events {
            if ev.time != target_t_div {
                continue;
            }
            let ref_sig = qualify_x_guard_ref_signal(ev, mapping, inst_name);
            let already_div = diff.divergences.iter().any(|d| {
                d.time == target_t_div
                    && d.dut_signal == ev.signal_path
                    && (d.ref_signal == ref_sig
                        || strip_sc_instance_prefix(&d.ref_signal, inst_name) == ev.sc_port)
            });
            if !already_div {
                let coerced_wave = logic4_to_wave_value(&ev.coerced_value, false);
                let dut_wave = logic4_to_wave_value(&ev.value, false);
                diff.divergences.push(svrun_wavedb::DivergenceEntry {
                    time: target_t_div,
                    ref_signal: ref_sig,
                    dut_signal: ev.signal_path.clone(),
                    ref_value: coerced_wave.format_compact_sv(),
                    dut_value: dut_wave.format_compact_sv(),
                    dut_has_x: ev.has_x,
                    dut_has_z: ev.has_z,
                    x_guard_violated: true,
                });
            }
        }
        diff.divergences
            .sort_by_key(|d| (d.time, d.dut_signal.clone(), d.ref_signal.clone()));
    }

    if let Some(td) = diff.t_div {
        let has_xz_or_xg_div_at_td = diff
            .divergences
            .iter()
            .any(|d| d.time == td && (d.dut_has_x || d.dut_has_z || d.x_guard_violated));
        if updated_t_div || has_xz_or_xg_div_at_td {
            if let Some(first_xg) = diff.x_guard_violations.iter().find(|v| v.time == td) {
                if (updated_t_div || diff.local_causal_cone.is_empty())
                    && dut_wavedb.signal_id(&first_xg.dut_signal).is_some()
                {
                    let cone_pkt = dut_wavedb.active_driver_cone_with_budget(
                        &first_xg.dut_signal,
                        td,
                        mapping.cone_depth,
                        None,
                        max_tokens,
                    );
                    if let EvidencePayload::ActiveDriverCone(cone) = cone_pkt.payload {
                        diff.local_causal_cone = cone.chain;
                    }
                }
                if updated_t_div {
                    diff.x_origin_summary = None;
                }
                if diff.x_origin_summary.is_none() {
                    for xg in diff.x_guard_violations.iter().filter(|v| v.time == td) {
                        if dut_wavedb.signal_id(&xg.dut_signal).is_none() {
                            continue;
                        }
                        let xo_pkt =
                            dut_wavedb.find_x_origin_with_budget(&xg.dut_signal, td, max_tokens);
                        if let EvidencePayload::FindXOrigin(xo) = xo_pkt.payload {
                            if xo.found {
                                diff.x_origin_summary = Some(svrun_wavedb::XOriginCompactSummary {
                                    target: xo.target,
                                    origin_signal: xo.origin_signal,
                                    origin_time: xo.origin_time,
                                    origin_delta: xo.origin_delta,
                                    injection_kind: xo.injection_kind,
                                    origin_loc: xo.origin_loc,
                                    origin_process: xo.origin_process,
                                });
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    if packet.status == "empty" && !diff.x_guard_violations.is_empty() {
        packet.status = "ok";
    }
    packet.schema = EVIDENCE_SCHEMA_V1;
    packet.kind = EvidenceKind::DiffTraces;
    *packet = packet.clone().compact_and_finalize();
}
