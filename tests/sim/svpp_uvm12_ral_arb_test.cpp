// =============================================================================
// tests/sim/svpp_uvm12_ral_arb_test.cpp — UVM 1.2 Sequencer Arbitration & RAL
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

[[nodiscard]] svpp::frontend::CompileResult CompileWithUvm(const std::string& tb_src,
                                                           const std::string& tb_name) {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / "uvm";
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm12_compliance";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / tb_name;
  {
    std::ofstream out(tb_path);
    out << tb_src;
  }

  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.include_dirs.push_back(uvm_dir);
  opts.defines.emplace("UVM_HDL_NO_DPI", "1");
  opts.defines.emplace("UVM_REGEX_NO_DPI", "1");

  std::vector<std::filesystem::path> files;
  files.push_back(uvm_dir / "uvm_pkg.sv");
  files.push_back(tb_path);
  return svpp::frontend::CompileFilesWithDiagnostics(files, opts);
}

[[nodiscard]] std::string FormatErrors(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] uint64_t ReadU64(const svpp::ir::SimDesign& design, const svpp::sim::Kernel& kernel,
                               std::string_view name) {
  auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id) {
    return 0;
  }
  auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  return val ? val->ToU64().value_or(0) : 0;
}

TEST(SvppUvm12ComplianceTest, UvmSequencerArbitrationLockGrabAndResponses) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class arb_tx extends uvm_sequence_item;
  `uvm_object_utils(arb_tx)
  int src_id;
  int seq_idx;
  int rsp_code;

  function new(string name = "arb_tx");
    super.new(name);
    src_id = 0;
    seq_idx = 0;
    rsp_code = 0;
  endfunction
endclass

class arb_driver extends uvm_driver #(arb_tx);
  `uvm_component_utils(arb_driver)
  int observed_ids[$];

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual task run_phase(uvm_phase phase);
    arb_tx item;
    arb_tx resp;
    forever begin
      seq_item_port.get_next_item(item);
      #5;
      observed_ids.push_back(item.src_id);
      resp = arb_tx::type_id::create("resp");
      resp.set_id_info(item);
      resp.src_id = item.src_id;
      resp.rsp_code = item.src_id * 100 + item.seq_idx;
      seq_item_port.item_done(resp);
    end
  endtask
endclass

class tagged_seq extends uvm_sequence #(arb_tx);
  `uvm_object_utils(tagged_seq)
  int tag;
  int count;
  bit use_lock;
  bit use_grab;
  int start_delay;
  int rsp_sum;

  function new(string name = "tagged_seq");
    super.new(name);
    tag = 0;
    count = 1;
    use_lock = 1'b0;
    use_grab = 1'b0;
    start_delay = 0;
    rsp_sum = 0;
  endfunction

  virtual task body();
    arb_tx tx;
    arb_tx r;
    if (start_delay > 0) begin
      #(start_delay);
    end
    if (use_grab) begin
      grab();
    end else if (use_lock) begin
      lock();
    end
    for (int i = 0; i < count; i = i + 1) begin
      tx = arb_tx::type_id::create("tx");
      tx.src_id = tag;
      tx.seq_idx = i;
      start_item(tx);
      finish_item(tx);
      get_response(r);
      rsp_sum = rsp_sum + r.rsp_code;
    end
    if (use_grab) begin
      ungrab();
    end else if (use_lock) begin
      unlock();
    end
  endtask
endclass

class arb_test extends uvm_test;
  `uvm_component_utils(arb_test)
  static int s_strict_ok;
  static int s_fifo_ok;
  static int s_lock_grab_ok;
  static int s_weighted_ok;
  uvm_sequencer #(arb_tx) seqr;
  arb_driver drv;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    seqr = new("seqr", this);
    drv = arb_driver::type_id::create("drv", this);
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(seqr.seq_item_export);
  endfunction

  virtual task run_phase(uvm_phase phase);
    phase.raise_objection(this);

    // Phase 1: STRICT_FIFO with priorities 10, 100, 50 -> must grant 100, 50, 10!
    begin
      tagged_seq s_lo;
      tagged_seq s_hi;
      tagged_seq s_mid;
      seqr.set_arbitration(UVM_SEQ_ARB_STRICT_FIFO);
      drv.observed_ids.delete();
      s_lo = new("s_lo"); s_lo.tag = 1; s_lo.count = 1;
      s_hi = new("s_hi"); s_hi.tag = 3; s_hi.count = 1;
      s_mid = new("s_mid"); s_mid.tag = 2; s_mid.count = 1;
      fork
        s_lo.start(seqr, null, 10);
        s_hi.start(seqr, null, 100);
        s_mid.start(seqr, null, 50);
      join
      if (drv.observed_ids.size() == 3 &&
          drv.observed_ids[0] == 3 && drv.observed_ids[1] == 2 && drv.observed_ids[2] == 1 &&
          s_hi.rsp_sum == 300 && s_mid.rsp_sum == 200 && s_lo.rsp_sum == 100) begin
        s_strict_ok = 1;
      end
    end

    // Phase 2: FIFO -> arrival order 1, 2, 3
    begin
      tagged_seq a1;
      tagged_seq a2;
      tagged_seq a3;
      seqr.set_arbitration(UVM_SEQ_ARB_FIFO);
      drv.observed_ids.delete();
      a1 = new("a1"); a1.tag = 1; a1.count = 1;
      a2 = new("a2"); a2.tag = 2; a2.count = 1;
      a3 = new("a3"); a3.tag = 3; a3.count = 1;
      fork
        a1.start(seqr, null, 10);
        a2.start(seqr, null, 100);
        a3.start(seqr, null, 50);
      join
      if (drv.observed_ids.size() == 3 &&
          drv.observed_ids[0] == 1 && drv.observed_ids[1] == 2 && drv.observed_ids[2] == 3) begin
        s_fifo_ok = 1;
      end
    end

    // Phase 3: lock() exclusive atomic burst + grab() preempting a queued sequence.
    // Note: waiter is a normal queued sequence (avoiding upstream Accellera UVM 1.2 Mantis #5040
    // where two consecutive SEQ_TYPE_LOCK entries with no intervening REQ are both granted at once).
    begin
      tagged_seq holder;
      tagged_seq waiter;
      tagged_seq grabber;
      seqr.set_arbitration(UVM_SEQ_ARB_FIFO);
      drv.observed_ids.delete();
      holder = new("holder"); holder.tag = 1; holder.count = 2; holder.use_lock = 1'b1;
      waiter = new("waiter"); waiter.tag = 2; waiter.count = 2; waiter.start_delay = 1;
      grabber = new("grabber"); grabber.tag = 3; grabber.count = 2; grabber.use_grab = 1'b1; grabber.start_delay = 2;
      fork
        holder.start(seqr, null, 50);
        waiter.start(seqr, null, 50);
        grabber.start(seqr, null, 50);
      join
      if (drv.observed_ids.size() == 6 &&
          drv.observed_ids[0] == 1 && drv.observed_ids[1] == 1 &&
          drv.observed_ids[2] == 3 && drv.observed_ids[3] == 3 &&
          drv.observed_ids[4] == 2 && drv.observed_ids[5] == 2) begin
        s_lock_grab_ok = 1;
      end
    end

    // Phase 4: WEIGHTED arbitration -> high-weight (90) wins majority over low-weight (10)
    begin
      tagged_seq w_hi;
      tagged_seq w_lo;
      int hi_first_half;
      seqr.set_arbitration(UVM_SEQ_ARB_WEIGHTED);
      drv.observed_ids.delete();
      w_hi = new("w_hi"); w_hi.tag = 9; w_hi.count = 10;
      w_lo = new("w_lo"); w_lo.tag = 1; w_lo.count = 10;
      fork
        w_lo.start(seqr, null, 10);
        w_hi.start(seqr, null, 90);
      join
      hi_first_half = 0;
      for (int i = 0; i < 10 && i < drv.observed_ids.size(); i = i + 1) begin
        if (drv.observed_ids[i] == 9) hi_first_half = hi_first_half + 1;
      end
      if (drv.observed_ids.size() == 20 && hi_first_half >= 7) begin
        s_weighted_ok = 1;
      end
    end

    phase.drop_objection(this);
  endtask
endclass

module top;
  int strict_ok;
  int fifo_ok;
  int lock_grab_ok;
  int weighted_ok;

  initial begin
    uvm_root r;
    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    arb_test::s_strict_ok = 0;
    arb_test::s_fifo_ok = 0;
    arb_test::s_lock_grab_ok = 0;
    arb_test::s_weighted_ok = 0;
    uvm_top.finish_on_completion = 0;
    run_test("arb_test");
    strict_ok = arb_test::s_strict_ok;
    fifo_ok = arb_test::s_fifo_ok;
    lock_grab_ok = arb_test::s_lock_grab_ok;
    weighted_ok = arb_test::s_weighted_ok;
    $finish;
  end
endmodule
)sv";

  auto res = CompileWithUvm(kSrc, "uvm12_arb_test.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  svpp::sim::Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.strict_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.fifo_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.lock_grab_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.weighted_ok"), 1u);
}

TEST(SvppUvm12ComplianceTest, UvmRegRalEndToEndLiveRtlRegfile) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

interface reg_bus_if(input logic clk, input logic rst_n);
  logic        req;
  logic        we;
  logic [15:0] addr;
  logic [31:0] wdata;
  logic [31:0] rdata;
  logic        ack;
endinterface

module rtl_regfile(reg_bus_if bus);
  logic [31:0] reg_ctrl;
  logic [31:0] reg_data;
  logic [31:0] reg_irq;

  always_ff @(posedge bus.clk or negedge bus.rst_n) begin
    if (!bus.rst_n) begin
      reg_ctrl <= 32'h0000_0005;
      reg_data <= 32'h0000_0000;
      reg_irq  <= 32'h0000_000F;
      bus.rdata <= 32'h0;
      bus.ack <= 1'b0;
    end else begin
      bus.ack <= 1'b0;
      if (bus.req) begin
        bus.ack <= 1'b1;
        if (bus.we) begin
          if (bus.addr == 16'h0100) begin
            reg_ctrl <= bus.wdata;
          end else if (bus.addr == 16'h0104) begin
            reg_data <= bus.wdata;
          end else if (bus.addr == 16'h010C) begin
            reg_irq <= reg_irq & (~bus.wdata);
          end
        end else begin
          if (bus.addr == 16'h0100) begin
            bus.rdata <= reg_ctrl;
          end else if (bus.addr == 16'h0104) begin
            bus.rdata <= reg_data;
          end else if (bus.addr == 16'h0108) begin
            bus.rdata <= 32'hCAFE_0001;
          end else if (bus.addr == 16'h010C) begin
            bus.rdata <= reg_irq;
          end else begin
            bus.rdata <= 32'h0;
          end
        end
      end
    end
  end
endmodule

class reg_bus_tx extends uvm_sequence_item;
  `uvm_object_utils(reg_bus_tx)
  bit is_write;
  bit [15:0] addr;
  bit [31:0] data;

  function new(string name = "reg_bus_tx");
    super.new(name);
    is_write = 1'b0;
    addr = 16'h0;
    data = 32'h0;
  endfunction
endclass

class reg_bus_adapter extends uvm_reg_adapter;
  `uvm_object_utils(reg_bus_adapter)

  function new(string name = "reg_bus_adapter");
    super.new(name);
    provides_responses = 1'b1;
  endfunction

  virtual function uvm_sequence_item reg2bus(const ref uvm_reg_bus_op rw);
    reg_bus_tx tx;
    tx = reg_bus_tx::type_id::create("tx");
    tx.is_write = (rw.kind == UVM_WRITE);
    tx.addr = rw.addr[15:0];
    tx.data = rw.data[31:0];
    return tx;
  endfunction

  virtual function void bus2reg(uvm_sequence_item bus_item, ref uvm_reg_bus_op rw);
    reg_bus_tx tx;
    if (!$cast(tx, bus_item)) begin
      rw.status = UVM_NOT_OK;
      return;
    end
    rw.kind = tx.is_write ? UVM_WRITE : UVM_READ;
    rw.addr = tx.addr;
    rw.data = tx.data;
    rw.status = UVM_IS_OK;
  endfunction
endclass

class reg_bus_driver extends uvm_driver #(reg_bus_tx);
  `uvm_component_utils(reg_bus_driver)
  virtual reg_bus_if vif;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    if (!uvm_config_db #(virtual reg_bus_if)::get(this, "", "vif", vif)) begin
      `uvm_fatal("NOVIF", "Missing reg_bus_if vif")
    end
  endfunction

  virtual task run_phase(uvm_phase phase);
    reg_bus_tx item;
    reg_bus_tx rsp_item;
    @(posedge vif.rst_n);
    forever begin
      seq_item_port.get_next_item(item);
      @(negedge vif.clk);
      vif.req   = 1'b1;
      vif.we    = item.is_write;
      vif.addr  = item.addr;
      vif.wdata = item.data;
      @(posedge vif.clk);
      @(negedge vif.clk);
      rsp_item = reg_bus_tx::type_id::create("rsp");
      rsp_item.set_id_info(item);
      rsp_item.is_write = item.is_write;
      rsp_item.addr = item.addr;
      rsp_item.data = item.is_write ? item.data : vif.rdata;
      vif.req = 1'b0;
      vif.we  = 1'b0;
      seq_item_port.item_done(rsp_item);
    end
  endtask
endclass

class ctrl_reg_t extends uvm_reg;
  `uvm_object_utils(ctrl_reg_t)
  uvm_reg_field en;
  uvm_reg_field mode;

  function new(string name = "ctrl_reg");
    super.new(name, 32, 0);
  endfunction

  virtual function void build();
    en = new("en");
    en.configure(this, 1, 0, "RW", 1'b0, 64'd1, 1'b1, 1'b0, 1'b1);
    mode = new("mode");
    mode.configure(this, 3, 1, "RW", 1'b0, 64'd2, 1'b1, 1'b0, 1'b1);
  endfunction
endclass

class data_reg_t extends uvm_reg;
  `uvm_object_utils(data_reg_t)
  uvm_reg_field value;

  function new(string name = "data_reg");
    super.new(name, 32, 0);
  endfunction

  virtual function void build();
    value = new("value");
    value.configure(this, 32, 0, "RW", 1'b0, 64'd0, 1'b1, 1'b0, 1'b1);
  endfunction
endclass

class status_reg_t extends uvm_reg;
  `uvm_object_utils(status_reg_t)
  uvm_reg_field rev;

  function new(string name = "status_reg");
    super.new(name, 32, 0);
  endfunction

  virtual function void build();
    rev = new("rev");
    rev.configure(this, 32, 0, "RO", 1'b0, 64'hCAFE_0001, 1'b1, 1'b0, 1'b1);
  endfunction
endclass

class irq_reg_t extends uvm_reg;
  `uvm_object_utils(irq_reg_t)
  uvm_reg_field flags;

  function new(string name = "irq_reg");
    super.new(name, 32, 0);
  endfunction

  virtual function void build();
    flags = new("flags");
    flags.configure(this, 4, 0, "W1C", 1'b0, 64'hF, 1'b1, 1'b0, 1'b1);
  endfunction
endclass

class dut_reg_block extends uvm_reg_block;
  `uvm_object_utils(dut_reg_block)
  ctrl_reg_t   ctrl;
  data_reg_t   data;
  status_reg_t status;
  irq_reg_t    irq;

  function new(string name = "dut_reg_block");
    super.new(name, 0);
  endfunction

  virtual function void build();
    default_map = create_map("default_map", 64'h0100, 4, UVM_LITTLE_ENDIAN);

    ctrl = ctrl_reg_t::type_id::create("ctrl");
    ctrl.configure(this);
    ctrl.build();
    default_map.add_reg(ctrl, 64'h00, "RW");

    data = data_reg_t::type_id::create("data");
    data.configure(this);
    data.build();
    default_map.add_reg(data, 64'h04, "RW");

    status = status_reg_t::type_id::create("status");
    status.configure(this);
    status.build();
    default_map.add_reg(status, 64'h08, "RO");

    irq = irq_reg_t::type_id::create("irq");
    irq.configure(this);
    irq.build();
    default_map.add_reg(irq, 64'h0C, "RW");

    lock_model();
  endfunction
endclass

class reg_mismatch_catcher extends uvm_report_catcher;
  int caught;
  function new(string name = "reg_mismatch_catcher");
    super.new(name);
    caught = 0;
  endfunction
  virtual function action_e catch();
    if (get_severity() == UVM_ERROR && get_id() == "RegModel") begin
      caught = caught + 1;
      set_severity(UVM_INFO);
    end
    return THROW;
  endfunction
endclass

class ral_test extends uvm_test;
  `uvm_component_utils(ral_test)
  static int s_reset_ok;
  static int s_reset_mirror_ok;
  static int s_set_get_ok;
  static int s_rw_ok;
  static int s_ro_ok;
  static int s_w1c_ok;
  static int s_mismatch_detect_ok;
  uvm_sequencer #(reg_bus_tx) seqr;
  reg_bus_driver drv;
  reg_bus_adapter adapter;
  dut_reg_block regmodel;

  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    seqr = new("seqr", this);
    drv = reg_bus_driver::type_id::create("drv", this);
    adapter = reg_bus_adapter::type_id::create("adapter");
    regmodel = dut_reg_block::type_id::create("regmodel");
    regmodel.build();
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(seqr.seq_item_export);
    regmodel.default_map.set_sequencer(seqr, adapter);
    regmodel.default_map.set_auto_predict(1);
  endfunction

  virtual task run_phase(uvm_phase phase);
    uvm_status_e st;
    uvm_reg_data_t rval;
    reg_mismatch_catcher mc;
    phase.raise_objection(this);

    regmodel.reset();
    if (regmodel.is_locked() && regmodel.ctrl.get_mirrored_value() == 64'h5) begin
      s_reset_ok = 1;
    end
    regmodel.ctrl.mirror(st, UVM_CHECK);
    if (st == UVM_IS_OK) begin
      s_reset_mirror_ok = 1;
    end

    regmodel.data.set(64'h1234_5678);
    if (regmodel.data.get() == 64'h1234_5678 && regmodel.data.get_mirrored_value() == 64'h0) begin
      s_set_get_ok = 1;
    end
    regmodel.data.update(st);
    regmodel.data.read(st, rval);
    if (st == UVM_IS_OK && rval == 64'h1234_5678 &&
        regmodel.data.get_mirrored_value() == 64'h1234_5678) begin
      s_rw_ok = 1;
    end

    regmodel.status.write(st, 64'h0000_0000);
    regmodel.status.mirror(st, UVM_CHECK);
    if (st == UVM_IS_OK && regmodel.status.get_mirrored_value() == 64'hCAFE_0001) begin
      s_ro_ok = 1;
    end

    regmodel.irq.write(st, 64'h5);
    regmodel.irq.mirror(st, UVM_CHECK);
    if (st == UVM_IS_OK && regmodel.irq.get_mirrored_value() == 64'hA) begin
      s_w1c_ok = 1;
    end

    mc = new("mc");
    uvm_report_cb::add(null, mc);
    void'(regmodel.data.predict(64'h9999_9999));
    regmodel.data.mirror(st, UVM_CHECK);
    uvm_report_cb::delete(null, mc);
    if (mc.caught == 1 && regmodel.data.get_mirrored_value() == 64'h1234_5678) begin
      s_mismatch_detect_ok = 1;
    end

    phase.drop_objection(this);
  endtask
endclass

module top;
  logic clk;
  logic rst_n;
  int reset_ok;
  int reset_mirror_ok;
  int set_get_ok;
  int rw_ok;
  int ro_ok;
  int w1c_ok;
  int mismatch_detect_ok;

  reg_bus_if bus(.clk(clk), .rst_n(rst_n));
  rtl_regfile dut(.bus(bus));

  initial begin
    clk = 1'b0;
    forever #5 clk = ~clk;
  end

  initial begin
    rst_n = 1'b0;
    bus.req = 1'b0;
    bus.we = 1'b0;
    bus.addr = 16'h0;
    bus.wdata = 32'h0;
    #12;
    rst_n = 1'b1;
  end

  initial begin
    uvm_root r;
    r = uvm_root::get();
    r.finish_on_completion = 1'b0;
    ral_test::s_reset_ok = 0;
    ral_test::s_reset_mirror_ok = 0;
    ral_test::s_set_get_ok = 0;
    ral_test::s_rw_ok = 0;
    ral_test::s_ro_ok = 0;
    ral_test::s_w1c_ok = 0;
    ral_test::s_mismatch_detect_ok = 0;
    uvm_config_db #(virtual reg_bus_if)::set(null, "*", "vif", bus);
    uvm_top.finish_on_completion = 0;
    run_test("ral_test");
    reset_ok = ral_test::s_reset_ok;
    reset_mirror_ok = ral_test::s_reset_mirror_ok;
    set_get_ok = ral_test::s_set_get_ok;
    rw_ok = ral_test::s_rw_ok;
    ro_ok = ral_test::s_ro_ok;
    w1c_ok = ral_test::s_w1c_ok;
    mismatch_detect_ok = ral_test::s_mismatch_detect_ok;
    $finish;
  end
endmodule
)sv";

  auto res = CompileWithUvm(kSrc, "uvm12_ral_test.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  svpp::sim::Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.reset_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.reset_mirror_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.set_get_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.rw_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.ro_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.w1c_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.mismatch_detect_ok"), 1u);
}

}  // namespace
