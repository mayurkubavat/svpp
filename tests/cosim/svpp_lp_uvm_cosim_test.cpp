// =============================================================================
// tests/cosim/svpp_lp_uvm_cosim_test.cpp — M8.3 Integrated Accellera Stack
// Co-Verification & Fork Bug-Flushing Testbed
// =============================================================================
//
// Exercises ALL five installed Accellera forks together with `svl` under ONE
// shared IEEE 1801 UPF 3.1 script inside `sc_lp::sclp_simcontext::instance()`:
//   1. `svl` 4-state SV RTL DUT + `svpp_lp` (`use_global_simcontext = true`) +
//      `WaveDb::FindXOrigin` UPF power-collapse causality attribution
//   2. `SystemC 3.0.3` (`development`): `sc_domain_policy_if` &
//      `sc_channel_power_if` on `sc_module` / `sc_signal<sc_lv<8>>`
//   3. `uvm-systemc` (`development`): `UVM_OBJECT_ABSTRACT_UTILS` &
//      `UVM_COMPONENT_ABSTRACT_UTILS` factory proxy overrides, `uvm_reg_block`,
//      `uvm_reg`, `uvm_reg_tlm_adapter`, `sclp_uvm_reg_guard_cb` (cold-collapse
//      unread detection, retention save/restore, `notify_uvm_domain_por`)
//   4. `systemc-lp` (`main`): `sclp_tlm_domain_guard` (DMI grant + automatic
//      `invalidate_direct_mem_ptr` on `ENTER_CORRUPT` + OFF access gating)
//   5. `FC4SC` (`development`) + `sclp_fc4sc`: automatic PST state & legal
//      transition covergroups + UCIS XML export
//   6. `CRAVE` (`development`) + `sclp_crave`: `sclp_pst_rand_item` constrained
//      randomization driving PST stimulus
// =============================================================================

// clang-format off
#include <systemc>
#include <tlm>
#include <uvm>
#include <fc4sc.hpp>
#include <crave/ConstrainedRandom.hpp>
#include <crave/experimental/Experimental.hpp>
#include <systemc-lp>
#include <sysc_lp/bridges/crave.h>
#include <sysc_lp/bridges/fc4sc.h>
#include <sysc_lp/bridges/tlm.h>
#include <sysc_lp/bridges/uvm.h>
// clang-format on

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/lp/lp_engine.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

int g_failures = 0;

void CheckImpl(bool cond, const char* expr, int line, const std::string& detail = {}) {
  if (!cond) {
    ++g_failures;
    std::cerr << "[FAIL] svpp_lp_uvm_cosim_test.cpp:" << line << ": " << expr;
    if (!detail.empty()) {
      std::cerr << " (" << detail << ")";
    }
    std::cerr << "\n";
  }
}

// Note Fork Issue `CRAVE-07`: `<crave/utils/Logging.hpp:91>` leaks an unprefixed `#define CHECK`.
#define COSIM_CHECK(expr) CheckImpl(static_cast<bool>(expr), #expr, __LINE__)
#define COSIM_CHECK_MSG(expr, msg) CheckImpl(static_cast<bool>(expr), #expr, __LINE__, (msg))

// Custom `sc_report_handler` to intercept & count `sc_lp::SCLP_ID_RAL_CORRUPT_` without aborting.
std::atomic<int> g_ral_corrupt_errors{0};
sc_core::sc_report_handler_proc g_prev_report_handler = nullptr;

void CosimReportHandler(const sc_core::sc_report& rep, const sc_core::sc_actions& actions) {
  const char* mt = rep.get_msg_type();
  if (mt != nullptr && std::string(mt) == std::string(sc_lp::SCLP_ID_RAL_CORRUPT_)) {
    g_ral_corrupt_errors.fetch_add(1, std::memory_order_relaxed);
    return;  // Swallowed intentionally after recording proof of detection.
  }
  if (g_prev_report_handler != nullptr) {
    g_prev_report_handler(rep, actions);
  }
}

// =============================================================================
// 1. UVM-SystemC `development` Abstract Object & Component Registry Proxies
// =============================================================================

class AbstractPwrSeqItem : public uvm::uvm_sequence_item {
 public:
  UVM_OBJECT_ABSTRACT_UTILS(AbstractPwrSeqItem)
  explicit AbstractPwrSeqItem(const std::string& name = "abstract_pwr_item")
      : uvm::uvm_sequence_item(name) {}
  virtual uint32_t TargetState() const = 0;
};

class ConcretePwrSeqItem : public AbstractPwrSeqItem {
 public:
  UVM_OBJECT_UTILS(ConcretePwrSeqItem)
  uint32_t target = 1;
  explicit ConcretePwrSeqItem(const std::string& name = "concrete_pwr_item")
      : AbstractPwrSeqItem(name) {}
  uint32_t TargetState() const override { return target; }
};

class AbstractPwrAgent : public uvm::uvm_component {
 public:
  UVM_COMPONENT_ABSTRACT_UTILS(AbstractPwrAgent)
  explicit AbstractPwrAgent(uvm::uvm_component_name name) : uvm::uvm_component(name) {}
  virtual std::string AgentKind() const = 0;
};

class ConcretePwrAgent : public AbstractPwrAgent {
 public:
  UVM_COMPONENT_UTILS(ConcretePwrAgent)
  explicit ConcretePwrAgent(uvm::uvm_component_name name) : AbstractPwrAgent(name) {}
  std::string AgentKind() const override { return "concrete_upf_agent"; }
};

// =============================================================================
// 2. UVM-SystemC RAL Block (`cfg_reg` retained, `scratch_reg` non-retained)
// =============================================================================

class SimpleReg8 : public uvm::uvm_reg {
 public:
  uvm::uvm_reg_field* val = nullptr;

  explicit SimpleReg8(const std::string& name) : uvm::uvm_reg(name, 8, uvm::UVM_NO_COVERAGE) {}

  void build() {
    val = uvm::uvm_reg_field::type_id::create("val");
    val->configure(this, 8, 0, "RW", false, 0x00, true, true, true);
  }
};

class SocRegBlock : public uvm::uvm_reg_block {
 public:
  SimpleReg8* cfg_reg = nullptr;
  SimpleReg8* scratch_reg = nullptr;
  uvm::uvm_reg_map* bus_map = nullptr;

  explicit SocRegBlock(const std::string& name = "soc_regs")
      : uvm::uvm_reg_block(name, uvm::UVM_NO_COVERAGE) {}

  void build() {
    configure(nullptr, "top");

    cfg_reg = new SimpleReg8("cfg_reg");
    cfg_reg->configure(this);
    cfg_reg->build();
    cfg_reg->add_hdl_path_slice("u_sc_core.cfg_reg", 0, 8);

    scratch_reg = new SimpleReg8("scratch_reg");
    scratch_reg->configure(this);
    scratch_reg->build();
    scratch_reg->add_hdl_path_slice("u_sc_core.scratch_reg", 0, 8);

    bus_map = create_map("bus_map", 0x0, 4, uvm::UVM_LITTLE_ENDIAN);
    bus_map->add_reg(cfg_reg, 0x00, "RW");
    bus_map->add_reg(scratch_reg, 0x04, "RW");
    lock_model();
  }
};

// =============================================================================
// 3. SystemC `development` DUT Module + TLM-2.0 Target Guarded by UPF Domain
// =============================================================================

struct ScCoreDomainMod : sc_core::sc_module {
  sc_core::sc_signal<sc_dt::sc_lv<8>> data_out{"data_out"};
  sc_core::sc_signal<uint32_t> cfg_reg{"cfg_reg"};
  sc_core::sc_signal<uint32_t> scratch_reg{"scratch_reg"};

  explicit ScCoreDomainMod(sc_core::sc_module_name nm) : sc_core::sc_module(nm) {
    data_out.write(sc_dt::sc_lv<8>("10100101"));
    cfg_reg.write(0x5Au);
    scratch_reg.write(0xA5u);
  }
};

struct GuardedTlmTarget {
  sc_lp::sclp_tlm_domain_guard guard;
  std::array<uint8_t, 64> mem{};
  uint64_t invalidations_seen = 0;

  explicit GuardedTlmTarget(std::string dom) : guard(std::move(dom), false) {
    mem.fill(0);
    guard.add_dmi_invalidator(
        [this](sc_dt::uint64 /*s*/, sc_dt::uint64 /*e*/) { ++invalidations_seen; }, 0, 63);
  }

  void b_transport(tlm::tlm_generic_payload& trans) {
    if (!guard.check_and_gate(trans)) {
      return;
    }
    const uint64_t addr = trans.get_address();
    const unsigned int len = trans.get_data_length();
    unsigned char* ptr = trans.get_data_ptr();
    if (addr + len > mem.size() || ptr == nullptr) {
      trans.set_response_status(tlm::TLM_ADDRESS_ERROR_RESPONSE);
      return;
    }
    if (trans.is_write()) {
      for (unsigned int i = 0; i < len; ++i) {
        mem[addr + i] = ptr[i];
      }
    } else if (trans.is_read()) {
      for (unsigned int i = 0; i < len; ++i) {
        ptr[i] = mem[addr + i];
      }
    }
    trans.set_dmi_allowed(true);
    trans.set_response_status(tlm::TLM_OK_RESPONSE);
  }

  bool get_direct_mem_ptr(tlm::tlm_generic_payload& trans, tlm::tlm_dmi& dmi_data) {
    if (!guard.gate_dmi(trans, dmi_data)) {
      return false;
    }
    dmi_data.allow_read_write();
    dmi_data.set_dmi_ptr(mem.data());
    dmi_data.set_start_address(0);
    dmi_data.set_end_address(mem.size() - 1u);
    return true;
  }
};

// =============================================================================
// 4. Shared UPF 3.1 Script + SV RTL DUT (Single UPF Governs Both Worlds!)
// =============================================================================

constexpr const char* kSharedUpf = R"upf(
upf_version 3.1
set_design_top top

create_supply_port VDD_AO
create_supply_port VSS
create_supply_net  VDD_AO
create_supply_net  VDD_CORE
create_supply_net  VSS

connect_supply_net VDD_AO -ports {VDD_AO}
connect_supply_net VSS    -ports {VSS}

add_port_state VDD_AO   -state {ON  1.0}
add_port_state VDD_CORE -state {ON  1.0} -state {OFF off}
add_port_state VSS      -state {GND 0.0}

create_supply_set SS_AO   -function {power VDD_AO}   -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_CORE} -function {ground VSS}

create_power_domain PD_AO   -include_scope -supply {primary SS_AO}
create_power_domain PD_CORE -elements {u_sc_core u_sv_core} -supply {primary SS_CORE}

create_power_switch SW_CORE \
  -domain PD_CORE \
  -input_supply_port  {in  VDD_AO} \
  -output_supply_port {out VDD_CORE} \
  -control_port       {ctrl pwr_en} \
  -on_state           {ON  in {ctrl}} \
  -off_state          {OFF {!ctrl}}

add_power_state PD_AO   -state {ON  -supply_expr {power == {FULL_ON 1.0}} -simstate NORMAL}
add_power_state PD_CORE -state {ON  -supply_expr {power == {FULL_ON 1.0}} -simstate NORMAL}
add_power_state PD_CORE -state {OFF -supply_expr {power == {OFF}}         -simstate CORRUPT}

set_isolation ISO_CORE \
  -domain PD_CORE \
  -isolation_supply_set SS_AO \
  -clamp_value 0 \
  -applies_to outputs \
  -elements {u_sc_core.data_out u_sv_core.iso_out}
set_isolation_control ISO_CORE \
  -domain PD_CORE \
  -isolation_signal iso_en \
  -isolation_sense high \
  -location parent

set_retention RET_CORE \
  -domain PD_CORE \
  -retention_supply_set SS_AO \
  -elements {u_sc_core.cfg_reg u_sv_core.cfg_reg}
set_retention_control RET_CORE \
  -domain PD_CORE \
  -save_signal    {ret_save    posedge} \
  -restore_signal {ret_restore posedge}

create_pst PST_SOC -supplies {VDD_AO VDD_CORE}
add_pst_state RUN   -pst PST_SOC -state {ON ON}
add_pst_state SLEEP -pst PST_SOC -state {ON OFF}
)upf";

constexpr const char* kSvDut = R"sv(
module sv_core(
  input  logic       clk,
  input  logic       load,
  output logic [7:0] cfg_reg,
  output logic [7:0] scratch_reg,
  output logic [7:0] iso_out
);
  always_ff @(posedge clk) begin
    if (load) begin
      cfg_reg     <= 8'h5A;
      scratch_reg <= 8'hA5;
    end
  end
  assign iso_out = scratch_reg;
endmodule

module top;
  logic       clk = 0;
  logic       load = 1;
  logic       pwr_en = 1;
  logic       iso_en = 0;
  logic       ret_save = 0;
  logic       ret_restore = 0;
  logic [7:0] cfg_reg;
  logic [7:0] scratch_reg;
  logic [7:0] iso_out;
  logic [7:0] obs_uniso;

  sv_core u_sv_core(
    .clk(clk),
    .load(load),
    .cfg_reg(cfg_reg),
    .scratch_reg(scratch_reg),
    .iso_out(iso_out)
  );
  assign obs_uniso = scratch_reg ^ 8'hFF;

  always #5 clk = ~clk;

  initial begin
    #10 load = 0;
    #50 $finish;
  end
endmodule
)sv";

}  // namespace

int sc_main(int /*argc*/, char* /*argv*/[]) {
  // Silence CRAVE INFO solver spam (`CRAVE-02`).
  crave::logging_severity = crave::ERROR;

  // Install custom report handler to observe `sc_lp::SCLP_ID_RAL_CORRUPT_` cleanly.
  g_prev_report_handler = sc_core::sc_report_handler::get_handler();
  sc_core::sc_report_handler::set_handler(&CosimReportHandler);

  const auto tmp_dir =
      std::filesystem::temp_directory_path() / ("svpp_lp_uvm_cosim_" + std::to_string(::getpid()));
  std::filesystem::create_directories(tmp_dir);
  const auto ucis_path = tmp_dir / "sclp_fc4sc_pst.xml";

  // ---------------------------------------------------------------------------
  // 1. Verify UVM-SystemC `development` Abstract Factory Proxy Overrides
  // ---------------------------------------------------------------------------
  uvm::uvm_factory* factory = uvm::uvm_factory::get();
  COSIM_CHECK(factory != nullptr);
  AbstractPwrSeqItem::type_id::set_type_override(ConcretePwrSeqItem::get_type());
  AbstractPwrAgent::type_id::set_type_override(ConcretePwrAgent::get_type());

  std::unique_ptr<AbstractPwrSeqItem> created_item(
      AbstractPwrSeqItem::type_id::create("item_from_abstract"));
  COSIM_CHECK(created_item != nullptr);
  if (created_item != nullptr) {
    COSIM_CHECK(created_item->TargetState() == 1u);
  }
  std::unique_ptr<AbstractPwrAgent> created_agent(
      AbstractPwrAgent::type_id::create("agent_from_abstract", nullptr));
  COSIM_CHECK(created_agent != nullptr);
  if (created_agent != nullptr) {
    COSIM_CHECK(created_agent->AgentKind() == "concrete_upf_agent");
  }

  // Verify `uvm_reg_tlm_adapter` round-trip (`reg2bus` -> `bus2reg`).
  uvm::uvm_reg_tlm_adapter tlm_adapter("tlm_adapter");
  uvm::uvm_reg_bus_op rw_in;
  rw_in.kind = uvm::UVM_WRITE;
  rw_in.addr = 0x04;
  rw_in.data = 0xA5;
  rw_in.n_bits = 8;
  std::unique_ptr<uvm::uvm_sequence_item> bus_item(tlm_adapter.reg2bus(rw_in));
  COSIM_CHECK(bus_item != nullptr);
  if (bus_item != nullptr) {
    uvm::uvm_reg_bus_op rw_out;
    tlm_adapter.bus2reg(bus_item.get(), rw_out);
    COSIM_CHECK(rw_out.kind == uvm::UVM_WRITE);
    COSIM_CHECK(rw_out.addr == 0x04);
    COSIM_CHECK((rw_out.data & 0xFFu) == 0xA5u);
  }

  // ---------------------------------------------------------------------------
  // 2. Construct SystemC Hierarchy + UVM RAL + TLM Guard + SV Kernel (Shared UPF)
  // ---------------------------------------------------------------------------
  sc_core::sc_clock clk("clk", 10, sc_core::SC_NS);
  sc_core::sc_signal<bool> pwr_en("pwr_en");
  sc_core::sc_signal<bool> iso_en("iso_en");
  sc_core::sc_signal<bool> ret_save("ret_save");
  sc_core::sc_signal<bool> ret_restore("ret_restore");
  pwr_en.write(true);
  iso_en.write(false);
  ret_save.write(false);
  ret_restore.write(false);

  ScCoreDomainMod u_sc_core("u_sc_core");
  SocRegBlock reg_block("soc_regs");
  reg_block.build();

  GuardedTlmTarget tlm_target("PD_CORE");

  // Load the SINGLE shared UPF 3.1 script into `sclp_simcontext::instance()` and set the
  // programmatic UCIS output path (`SCLP-10`) so `sclp_fc4sc`'s stop hook exports automatically.
  auto& gctx = sc_lp::sclp_simcontext::instance();
  COSIM_CHECK(gctx.load_upf_string(kSharedUpf));
  gctx.set_ucis_output_path(ucis_path.string());

  // Compile SV RTL DUT and bind onto `sclp_simcontext::instance()` (`use_global_simcontext=true`).
  auto sv_design = svpp::frontend::CompileString("cosim_dut.sv", kSvDut);
  COSIM_CHECK(sv_design.has_value());
  svpp::wavedb::WaveDb sv_db;
  std::unique_ptr<svpp::wavedb::WaveDbRecorder> sv_rec;
  std::unique_ptr<svpp::sim::PowerIntentEngine> sv_lp;
  std::unique_ptr<svpp::sim::Kernel> sv_kernel;
  if (sv_design.has_value()) {
    svpp::sim::LpOptions lp_opts;
    lp_opts.upf_inline = kSharedUpf;
    lp_opts.corrupt_policy = svpp::sim::LpCorruptPolicy::kX;
    lp_opts.use_global_simcontext = true;
    sv_lp = svpp::lp::CreateLpEngine(lp_opts);
    sv_rec = std::make_unique<svpp::wavedb::WaveDbRecorder>(sv_db, *sv_design);
    svpp::sim::RunOptions ropts;
    ropts.max_time = 12;
    sv_kernel = std::make_unique<svpp::sim::Kernel>(*sv_design, ropts);
    sv_kernel->SetPowerIntentEngine(sv_lp.get());
    sv_rec->CaptureInitial(sv_kernel->State());
    sv_kernel->SetPhaseHook(sv_rec.get());
  }

  // Elaborate & advance SV kernel to t=12 FIRST so `sv_lp` registers SV `external_var_ops`
  // (including `clamp_fn`/`release_clamp_fn` for `SCLP-02`) before `sclp_simcontext` elaborates
  // at `sc_start(SC_ZERO_TIME)`, loading `cfg_reg=8'h5A` and `scratch_reg=8'hA5`.
  if (sv_kernel != nullptr && sv_lp != nullptr) {
    auto r0 = sv_kernel->Run();
    COSIM_CHECK(r0.has_value());
  }

  // Trigger SystemC elaboration (`sc_start(SC_ZERO_TIME)`) -> binds `sc_domain_policy_if`,
  // `sc_channel_power_if`, SV `external_var_ops` isolation/retention (`SCLP-02`),
  // `sclp_uvm_ral_manager`, and `sclp_fc4sc_manager` with ZERO elaboration warnings!
  sc_core::sc_start(sc_core::SC_ZERO_TIME);
  COSIM_CHECK(gctx.is_enabled());
  COSIM_CHECK(gctx.corrupt_policy() == sc_lp::corrupt_policy_e::ALL_X);
  COSIM_CHECK(sc_core::sc_report_handler::get_count(sc_lp::SCLP_ID_ELABORATION_) == 0);
  COSIM_CHECK(u_sc_core.get_power_domain_policy() != nullptr);
  COSIM_CHECK(u_sc_core.data_out.get_power_policy() != nullptr);
  COSIM_CHECK(gctx.get_domain_simstate("PD_CORE") == sc_lp::simstate_e::NORMAL);

  // ---------------------------------------------------------------------------
  // 3. Phase A (ON): TLM DMI granted, UVM RAL writes mirrored
  // ---------------------------------------------------------------------------
  tlm::tlm_generic_payload dmi_req;
  dmi_req.set_command(tlm::TLM_READ_COMMAND);
  dmi_req.set_address(0x0);
  dmi_req.set_data_length(4);
  tlm::tlm_dmi dmi_info;
  COSIM_CHECK(tlm_target.get_direct_mem_ptr(dmi_req, dmi_info));
  COSIM_CHECK(dmi_info.is_read_write_allowed());

  uint8_t wr_byte = 0x5Au;
  tlm::tlm_generic_payload wr_tx;
  wr_tx.set_command(tlm::TLM_WRITE_COMMAND);
  wr_tx.set_address(0x0);
  wr_tx.set_data_ptr(&wr_byte);
  wr_tx.set_data_length(1);
  tlm_target.b_transport(wr_tx);
  COSIM_CHECK(wr_tx.get_response_status() == tlm::TLM_OK_RESPONSE);

  // Mirror initial writes in UVM RAL (firing `post_write` callbacks cleanly).
  reg_block.cfg_reg->predict(0x5A);
  reg_block.scratch_reg->predict(0xA5);

  sc_core::sc_start(10, sc_core::SC_NS);
  COSIM_CHECK(gctx.get_active_pst_state("PST_SOC") == "RUN");

  // ---------------------------------------------------------------------------
  // 4. Phase B (Retention Save -> Isolation -> Power Collapse)
  // ---------------------------------------------------------------------------
  ret_save.write(true);
  sc_core::sc_start(5, sc_core::SC_NS);
  ret_save.write(false);
  iso_en.write(true);
  sc_core::sc_start(5, sc_core::SC_NS);
  // Check SystemC isolation clamped `data_out` to 0 (`00000000`) AND `systemc-lp` natively
  // clamped SV `top.u_sv_core.iso_out` via `external_var_ops::clamp_fn` (`SCLP-02`).
  COSIM_CHECK_MSG(u_sc_core.data_out.read().to_string() == "00000000",
                  "actual data_out=" + u_sc_core.data_out.read().to_string());
  if (sv_design.has_value() && sv_kernel != nullptr) {
    const auto iso_sid = sv_design->FindSignal("top.u_sv_core.iso_out");
    COSIM_CHECK(iso_sid.has_value());
    if (iso_sid.has_value()) {
      const auto eff = sv_kernel->State().ReadEffective(*iso_sid);
      COSIM_CHECK(eff.has_value() && eff->IsKnown() && eff->ToU64() == 0u);
    }
  }

  // Collapse PD_CORE!
  pwr_en.write(false);
  sc_core::sc_start(10, sc_core::SC_NS);

  COSIM_CHECK(gctx.get_domain_simstate("PD_CORE") == sc_lp::simstate_e::CORRUPT);
  COSIM_CHECK(gctx.get_active_pst_state("PST_SOC") == "SLEEP");
  // Verify TLM DMI invalidation fired automatically on `ENTER_CORRUPT`!
  COSIM_CHECK(tlm_target.guard.dmi_invalidation_count() >= 1u);
  COSIM_CHECK(tlm_target.invalidations_seen >= 1u);

  // Verify TLM transaction & DMI request are gated while OFF!
  tlm::tlm_generic_payload off_tx;
  off_tx.set_command(tlm::TLM_READ_COMMAND);
  off_tx.set_address(0x0);
  off_tx.set_data_ptr(&wr_byte);
  off_tx.set_data_length(1);
  tlm_target.b_transport(off_tx);
  COSIM_CHECK(off_tx.get_response_status() == tlm::TLM_ADDRESS_ERROR_RESPONSE);
  COSIM_CHECK(!tlm_target.get_direct_mem_ptr(dmi_req, dmi_info));

  // Verify SV RTL `u_sv_core.scratch_reg` was corrupted to 4-state X by the shared UPF collapse!
  if (sv_design.has_value() && sv_kernel != nullptr && sv_lp != nullptr) {
    for (const auto& pev : sv_lp->DrainPendingEvents()) {
      sv_db.RecordPowerDomainEvent(pev);
    }
    const auto sid = sv_design->FindSignal("top.u_sv_core.scratch_reg");
    COSIM_CHECK(sid.has_value());
    if (sid.has_value()) {
      const auto v = sv_kernel->State().ReadDriven(*sid);
      COSIM_CHECK(v.has_value() && v->HasX());
    }
    COSIM_CHECK(!sv_db.PowerEvents().empty());
  }

  // ---------------------------------------------------------------------------
  // 5. Phase C (Power Restore -> Retention Restore -> UVM RAL Guard Verification)
  // ---------------------------------------------------------------------------
  pwr_en.write(true);
  sc_core::sc_start(5, sc_core::SC_NS);
  ret_restore.write(true);
  sc_core::sc_start(5, sc_core::SC_NS);
  ret_restore.write(false);
  iso_en.write(false);
  sc_core::sc_start(10, sc_core::SC_NS);

  COSIM_CHECK(gctx.get_domain_simstate("PD_CORE") == sc_lp::simstate_e::NORMAL);
  COSIM_CHECK(gctx.get_active_pst_state("PST_SOC") == "RUN");
  // Retained register mirror preserved (`0x5A`)!
  COSIM_CHECK(reg_block.cfg_reg->get_mirrored_value() == 0x5Au);

  // Trigger `post_read` on retained `cfg_reg` -> ZERO `SCLP_ID_RAL_CORRUPT_` error!
  {
    auto& ral_mgr = sc_lp::bridge::sclp_uvm_ral_manager::instance();
    COSIM_CHECK(ral_mgr.entries.size() == 2u);
    for (auto& ent : ral_mgr.entries) {
      if (ent->reg == reg_block.cfg_reg) {
        COSIM_CHECK(ent->is_retained);
        COSIM_CHECK(!ent->corrupt_uninit);
        uvm::uvm_reg_item rw("read_cfg");
        rw.element = reg_block.cfg_reg;
        rw.status = uvm::UVM_IS_OK;
        ent->cb->post_read(&rw);
      }
    }
    COSIM_CHECK(g_ral_corrupt_errors.load() == 0);

    // Trigger `post_read` on non-retained `scratch_reg` -> MUST fire `SCLP_ID_RAL_CORRUPT_`!
    for (auto& ent : ral_mgr.entries) {
      if (ent->reg == reg_block.scratch_reg) {
        COSIM_CHECK(!ent->is_retained);
        COSIM_CHECK(ent->corrupt_uninit);
        uvm::uvm_reg_item rw("read_scratch");
        rw.element = reg_block.scratch_reg;
        rw.status = uvm::UVM_IS_OK;
        ent->cb->post_read(&rw);
      }
    }
    COSIM_CHECK(g_ral_corrupt_errors.load() == 1);

    // Notify domain POR reset -> clears `corrupt_uninit`; subsequent read succeeds with ZERO
    // errors!
    sc_lp::bridge::notify_uvm_domain_por("PD_CORE");
    for (auto& ent : ral_mgr.entries) {
      if (ent->reg == reg_block.scratch_reg) {
        COSIM_CHECK(!ent->corrupt_uninit);
        uvm::uvm_reg_item rw("read_scratch_after_por");
        rw.element = reg_block.scratch_reg;
        rw.status = uvm::UVM_IS_OK;
        ent->cb->post_read(&rw);
      }
    }
    COSIM_CHECK(g_ral_corrupt_errors.load() == 1);
  }

  // ---------------------------------------------------------------------------
  // 6. Phase D: Upstream `sc_lp::bridge::sclp_pst_rand_item` Constrained PST Randomization
  // ---------------------------------------------------------------------------
  {
    sc_lp::bridge::sclp_pst_rand_item pst_item("pst_rand");
    pst_item.num_pst_states = 2u;
    bool saw_state0 = false;
    bool saw_state1 = false;
    for (int iter = 0; iter < 16; ++iter) {
      COSIM_CHECK(pst_item.randomize());
      const uint32_t st = pst_item.target_pst_idx;
      const uint32_t ret = pst_item.retain_state;
      const uint32_t dwell = pst_item.dwell_cycles;
      COSIM_CHECK(st < 2u);
      COSIM_CHECK(ret <= 1u);
      COSIM_CHECK(dwell >= 2u && dwell <= 8u);
      if (st == 0u) {
        saw_state0 = true;
      } else {
        saw_state1 = true;
      }
    }
    COSIM_CHECK(saw_state0 || saw_state1);
  }

  // ---------------------------------------------------------------------------
  // 7. Phase E: `sclp_fc4sc` Automatic PST State & Transition Coverage + UCIS XML
  // ---------------------------------------------------------------------------
  const auto& fc_mgr = sc_lp::bridge::sclp_fc4sc_manager::instance();
  COSIM_CHECK_MSG(fc_mgr.get_pst_state_coverage("PST_SOC") >= 99.9,
                  "state_cov=" + std::to_string(fc_mgr.get_pst_state_coverage("PST_SOC")));
  COSIM_CHECK_MSG(fc_mgr.get_pst_transition_coverage("PST_SOC") >= 99.9,
                  "trans_cov=" + std::to_string(fc_mgr.get_pst_transition_coverage("PST_SOC")));

  // Verify `SCLP-07` & `SCLP-10`: stepped `sc_start(dt)` pauses did NOT fire `m_stop_hooks`
  // prematurely, and `sc_stop()` automatically triggers `sclp_fc4sc`'s UCIS XML export to
  // `ucis_path` without any manual `xml_printer::coverage_save()` workaround!
  COSIM_CHECK(!std::filesystem::exists(ucis_path));
  sc_core::sc_stop();
  COSIM_CHECK(std::filesystem::exists(ucis_path));
  {
    std::ifstream in(ucis_path);
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string xml = ss.str();
    COSIM_CHECK(xml.find("cg_pst_state_PST_SOC") != std::string::npos);
    COSIM_CHECK(xml.find("cg_pst_trans_PST_SOC") != std::string::npos);
  }

  // ---------------------------------------------------------------------------
  // 8. Phase F: Standalone `sclp_simcontext::reset()` + External-Mode & `FLIP_CURRENT` Checks
  //             (`SCLP-01`, `SCLP-04`, `SCLP-05`, `SCLP-08`)
  // ---------------------------------------------------------------------------
  {
    sc_lp::sclp_simcontext local_ctx;
    COSIM_CHECK(local_ctx.load_upf_string(kSharedUpf));
    uint32_t ext_reg = 0x5Au;
    bool ext_pwr = true;
    bool ext_iso = false;
    bool ext_iso_clamped = false;

    sc_lp::external_var_ops pwr_ops;
    pwr_ops.hier_path = "top.pwr_en";
    pwr_ops.is_sequential = false;
    pwr_ops.read_bool_fn = [&]() { return ext_pwr; };
    local_ctx.register_external_var(std::move(pwr_ops));

    sc_lp::external_var_ops iso_ctrl_ops;
    iso_ctrl_ops.hier_path = "top.iso_en";
    iso_ctrl_ops.is_sequential = false;
    iso_ctrl_ops.read_bool_fn = [&]() { return ext_iso; };
    local_ctx.register_external_var(std::move(iso_ctrl_ops));

    sc_lp::external_var_ops iso_out_ops;
    iso_out_ops.hier_path = "top.u_sv_core.iso_out";
    iso_out_ops.is_sequential = false;
    iso_out_ops.sink_domain = "PD_AO";
    iso_out_ops.clamp_fn = [&](sc_lp::clamp_value_e) { ext_iso_clamped = true; };
    iso_out_ops.release_clamp_fn = [&]() { ext_iso_clamped = false; };
    local_ctx.register_external_var(std::move(iso_out_ops));

    sc_lp::external_var_ops reg_ops;
    reg_ops.hier_path = "top.u_sv_core.uniso_boundary";
    reg_ops.is_sequential = true;
    reg_ops.sink_domain = "PD_AO";
    reg_ops.corrupt_fn = [&](sc_lp::corrupt_policy_e pol, uint64_t /*seed*/) {
      if (pol == sc_lp::corrupt_policy_e::FLIP_CURRENT) {
        ext_reg = (~ext_reg) & 0xFFu;
      }
    };
    local_ctx.register_external_var(std::move(reg_ops));

    local_ctx.set_corrupt_policy(sc_lp::corrupt_policy_e::FLIP_CURRENT, 1u);
    local_ctx.elaborate_external();
    // Static lint (`SCLP-08`) detects un-isolated external boundary `top.u_sv_core.uniso_boundary`.
    COSIM_CHECK(local_ctx.run_static_lint(false) >= 1u);

    // Assert isolation first (via `SCLP-02` `clamp_fn`), then collapse domain -> `FLIP_CURRENT`
    // flips 0x5A -> 0xA5 ONCE, and repeated `evaluate_power_network()` calls do NOT double-flip
    // it back to 0x5A (`SCLP-04`).
    ext_iso = true;
    local_ctx.evaluate_power_network();
    COSIM_CHECK(ext_iso_clamped);
    ext_pwr = false;
    local_ctx.evaluate_power_network();
    COSIM_CHECK(ext_reg == 0xA5u);
    local_ctx.evaluate_power_network();
    local_ctx.evaluate_power_network();
    COSIM_CHECK(ext_reg == 0xA5u);

    // `reset()` (`SCLP-01`) cleanly clears state for reuse.
    local_ctx.reset();
    COSIM_CHECK(!local_ctx.is_enabled());
    COSIM_CHECK(local_ctx.runtime_domains().empty());
    COSIM_CHECK(local_ctx.external_vars().empty());
  }

  std::filesystem::remove_all(tmp_dir);

  if (g_failures == 0) {
    std::cout << "[PASS] svpp_lp_uvm_cosim_test: SV RTL + SystemC + UVM-SystemC + systemc-lp + "
                 "FC4SC + CRAVE unified UPF co-verification passed!\n";
  }
  return g_failures == 0 ? 0 : 1;
}
