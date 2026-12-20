// Copyright (c) 2026 Mayur Kubavat. All rights reserved.
// M4_IEEE1800_2_Uvm Differential Oracle Suite (mode = 3: scalar == parallel == golden oracle):
//   - area = 1: UVM phases & objections (build/connect/eoe/sos/run/extract/check/report,
//   drain_time)
//   - area = 3: uvm_config_db#(T)::set/get hierarchical wildcards & precedence
//   - area = 4: UVM TLM ports, exports, uvm_tlm_analysis_fifo, uvm_analysis_port::write
//   - area = 5: uvm_sequence start_item/finish_item arbitration & uvm_virtual_sequence

#include <gtest/gtest.h>

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::frontend::CompileOptions;
using svpp::frontend::CompileResult;
using svpp::sim::BackendKind;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;

std::string FormatDiags(const CompileResult& res) {
  std::ostringstream oss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    oss << "[" << svpp::DiagnosticCodeId(d.code) << "] " << d.message << " (L" << d.span.line
        << ")\n";
  }
  return oss.str();
}

std::string ExtractMarkerLines(const std::string& stdout_text, std::string_view prefix) {
  std::istringstream iss(stdout_text);
  std::string line;
  std::string out;
  while (std::getline(iss, line)) {
    if (line.rfind(prefix, 0) == 0) {
      out += line;
      out.push_back('\n');
    }
  }
  return out;
}

void RunUvmDiffAndCompareOracle(std::string_view src, std::string_view filename,
                                std::string_view marker_prefix,
                                std::string_view expected_oracle_transcript,
                                const char* library = "uvm") {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / library;
  SCOPED_TRACE(library);
  CompileOptions copts;
  copts.features.enable_crv = true;
  copts.features.enable_coverage = true;
  copts.include_dirs.push_back(uvm_dir);

  std::string combined = "`include \"uvm_pkg.sv\"\n";
  combined += src;
  CompileResult comp = svpp::frontend::CompileStringWithDiagnostics(std::string(filename),
                                                                    std::move(combined), copts);
  ASSERT_TRUE(comp.Ok()) << FormatDiags(comp);

  auto run_with = [&](BackendKind backend) -> std::string {
    RunOptions ropts;
    ropts.backend = backend;
    ropts.threads = 4;
    ropts.max_time = 10000;
    ropts.plusargs = {"UVM_NO_RELNOTES"};
    Kernel kernel(*comp.design, ropts);
    auto r = kernel.Run();
    EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
    if (!r.has_value()) {
      return "";
    }
    EXPECT_FALSE(r->hit_time_limit);
    EXPECT_FALSE(r->stopped_externally);
    EXPECT_TRUE(r->finished_by_system_task);
    EXPECT_NE(r->stdout_text.find("UVM_ERROR :    0"), std::string::npos) << r->stdout_text;
    EXPECT_NE(r->stdout_text.find("UVM_FATAL :    0"), std::string::npos) << r->stdout_text;
    return ExtractMarkerLines(r->stdout_text, marker_prefix);
  };

  const std::string scalar_trace = run_with(BackendKind::kCpuScalar);
  const std::string parallel_trace = run_with(BackendKind::kCpuParallel);

  EXPECT_EQ(scalar_trace, expected_oracle_transcript);
  EXPECT_EQ(parallel_trace, scalar_trace);
}

// -----------------------------------------------------------------------------
// area = 1: UVM Phases, Objections & Drain Time
// -----------------------------------------------------------------------------
TEST(SvppUvmDiffTest, Area1PhasesObjectionsAndDrainTimeOracle) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package diff_a1_pkg;
  import uvm_pkg::*;

  class leaf_comp extends uvm_component;
    `uvm_component_utils(leaf_comp)
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      $display("ORACLE:build:%s", get_full_name());
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      $display("ORACLE:connect:%s", get_full_name());
    endfunction
    virtual task run_phase(uvm_phase phase);
      phase.raise_objection(this);
      #5;
      $display("ORACLE:run_leaf:%s@%0t", get_full_name(), $time);
      phase.drop_objection(this);
    endtask
    virtual function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      $display("ORACLE:check:%s@%0t", get_full_name(), $time);
    endfunction
    virtual function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      $display("ORACLE:report:%s@%0t", get_full_name(), $time);
    endfunction
  endclass

  class phase_test extends uvm_test;
    `uvm_component_utils(phase_test)
    leaf_comp c0;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      $display("ORACLE:build:%s", get_full_name());
      c0 = leaf_comp::type_id::create("c0", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      $display("ORACLE:connect:%s", get_full_name());
    endfunction
    virtual task run_phase(uvm_phase phase);
      phase.phase_done.set_drain_time(this, 10);
      phase.raise_objection(this);
      #10;
      $display("ORACLE:run_top:%s@%0t", get_full_name(), $time);
      phase.drop_objection(this);
    endtask
    virtual function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      $display("ORACLE:check:%s@%0t", get_full_name(), $time);
    endfunction
    virtual function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      $display("ORACLE:report:%s@%0t", get_full_name(), $time);
    endfunction
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import diff_a1_pkg::*;
  initial run_test("phase_test");
endmodule
)sv";

  // IEEE 1800.2: build=top-down, connect/check/report=bottom-up, run ends at
  // max(5,10)+drain(10)=20.
  constexpr const char* kGolden =
      "ORACLE:build:uvm_test_top\n"
      "ORACLE:build:uvm_test_top.c0\n"
      "ORACLE:connect:uvm_test_top.c0\n"
      "ORACLE:connect:uvm_test_top\n"
      "ORACLE:run_leaf:uvm_test_top.c0@5\n"
      "ORACLE:run_top:uvm_test_top@10\n"
      "ORACLE:check:uvm_test_top.c0@20\n"
      "ORACLE:check:uvm_test_top@20\n"
      "ORACLE:report:uvm_test_top.c0@20\n"
      "ORACLE:report:uvm_test_top@20\n";

  RunUvmDiffAndCompareOracle(kSrc, "uvm_diff_area1_phases.sv", "ORACLE:", kGolden);
}

TEST(SvppUvmDiffTest, Area1ReraiseCancelsPendingDrain) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package drain_test_pkg;
  import uvm_pkg::*;
  class drain_test extends uvm_test;
    `uvm_component_utils(drain_test)
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual task run_phase(uvm_phase phase);
      uvm_objection obj;
      obj = phase.get_objection();
      obj.set_drain_time(this, 10);
      phase.raise_objection(this);
      #10;
      phase.drop_objection(this);
      $display("ORACLE:drop@%0d", $time);
      #5;
      phase.raise_objection(this);
      $display("ORACLE:raise@%0d", $time);
      #2;
      phase.drop_objection(this);
      $display("ORACLE:drop@%0d", $time);
    endtask
    virtual function void check_phase(uvm_phase phase);
      super.check_phase(phase);
      $display("ORACLE:check@%0d", $time);
    endfunction
    virtual function void report_phase(uvm_phase phase);
      super.report_phase(phase);
      $display("ORACLE:report@%0d", $time);
    endfunction
  endclass
endpackage
module top;
  import uvm_pkg::*;
  import drain_test_pkg::*;
  initial run_test("drain_test");
endmodule
)sv";

  // Raising at 15 must cancel the drain due at 20. The last drop starts a full new drain.
  constexpr const char* kGolden =
      "ORACLE:drop@10\n"
      "ORACLE:raise@15\n"
      "ORACLE:drop@17\n"
      "ORACLE:check@27\n"
      "ORACLE:report@27\n";
  RunUvmDiffAndCompareOracle(kSrc, "uvm_diff_drain.sv", "ORACLE:", kGolden);
  RunUvmDiffAndCompareOracle(kSrc, "uvm2020_diff_drain.sv", "ORACLE:", kGolden, "uvm2020");
}

// -----------------------------------------------------------------------------
// area = 3: uvm_config_db#(T)::set/get Wildcards & Precedence
// -----------------------------------------------------------------------------
TEST(SvppUvmDiffTest, Area3ConfigDbWildcardAndPrecedenceOracle) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package diff_a3_pkg;
  import uvm_pkg::*;

  class cfg_leaf extends uvm_component;
    `uvm_component_utils(cfg_leaf)
    int width_v = -1;
    int depth_v = -1;
    int miss_ok = -1;
    string tag_v = "none";
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      int tmp;
      super.build_phase(phase);
      void'(uvm_config_db#(int)::get(this, "", "width", width_v));
      void'(uvm_config_db#(int)::get(this, "", "depth", depth_v));
      void'(uvm_config_db#(string)::get(this, "", "tag", tag_v));
      miss_ok = uvm_config_db#(int)::get(this, "", "absent_key", tmp) ? 1 : 0;
      $display("ORACLE:leaf:%s:w=%0d:d=%0d:tag=%s:miss=%0d",
               get_name(), width_v, depth_v, tag_v, miss_ok);
    endfunction
  endclass

  class cfg_env extends uvm_env;
    `uvm_component_utils(cfg_env)
    cfg_leaf a0, a1;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      // Lower-precedence set in env: test's set for `width` must win over env's!
      uvm_config_db#(int)::set(this, "*", "width", 16);
      uvm_config_db#(int)::set(this, "a0", "depth", 64);
      uvm_config_db#(int)::set(this, "a1", "depth", 128);
      a0 = cfg_leaf::type_id::create("a0", this);
      a1 = cfg_leaf::type_id::create("a1", this);
    endfunction
  endclass

  class cfg_test extends uvm_test;
    `uvm_component_utils(cfg_test)
    cfg_env env;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      // Higher-precedence parent (`uvm_test_top`) wins for `width` on `a0` and wildcard `tag`.
      uvm_config_db#(int)::set(this, "env.a0", "width", 32);
      uvm_config_db#(string)::set(this, "env.*", "tag", "wild_ok");
      uvm_config_db#(string)::set(this, "env.a1", "tag", "exact_a1");
      env = cfg_env::type_id::create("env", this);
    endfunction
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import diff_a3_pkg::*;
  initial run_test("cfg_test");
endmodule
)sv";

  constexpr const char* kGolden =
      "ORACLE:leaf:a0:w=32:d=64:tag=wild_ok:miss=0\n"
      "ORACLE:leaf:a1:w=16:d=128:tag=exact_a1:miss=0\n";

  RunUvmDiffAndCompareOracle(kSrc, "uvm_diff_area3_config_db.sv", "ORACLE:", kGolden);
}

// -----------------------------------------------------------------------------
// area = 4: UVM TLM Ports, Exports, uvm_tlm_analysis_fifo & Broadcast
// -----------------------------------------------------------------------------
TEST(SvppUvmDiffTest, Area4TlmPortsExportsAnalysisFifoOracle) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package diff_a4_pkg;
  import uvm_pkg::*;

  class tlm_item extends uvm_object;
    `uvm_object_utils(tlm_item)
    int val;
    function new(string name = "tlm_item");
      super.new(name);
    endfunction
  endclass

  class tlm_producer extends uvm_component;
    `uvm_component_utils(tlm_producer)
    uvm_analysis_port#(tlm_item) ap;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      ap = new("ap", this);
    endfunction
    function void emit(int v);
      tlm_item it = tlm_item::type_id::create("it");
      it.val = v;
      ap.write(it);
    endfunction
  endclass

  class tlm_sub extends uvm_subscriber#(tlm_item);
    `uvm_component_utils(tlm_sub)
    int sum = 0;
    int cnt = 0;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void write(tlm_item t);
      sum += t.val;
      cnt++;
    endfunction
  endclass

  class tlm_test extends uvm_test;
    `uvm_component_utils(tlm_test)
    tlm_producer prod;
    tlm_sub sub1, sub2;
    uvm_tlm_analysis_fifo#(tlm_item) fifo;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      prod = tlm_producer::type_id::create("prod", this);
      sub1 = tlm_sub::type_id::create("sub1", this);
      sub2 = tlm_sub::type_id::create("sub2", this);
      fifo = new("fifo", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      prod.ap.connect(sub1.analysis_export);
      prod.ap.connect(sub2.analysis_export);
      prod.ap.connect(fifo.analysis_export);
    endfunction
    virtual task run_phase(uvm_phase phase);
      tlm_item got;
      int fifo_sum = 0;
      phase.raise_objection(this);
      prod.emit(10);
      prod.emit(25);
      prod.emit(7);
      $display("ORACLE:fifo_used=%0d", fifo.used());
      for (int i = 0; i < 3; i++) begin
        fifo.get(got);
        fifo_sum += got.val;
      end
      $display("ORACLE:sub1=%0d/%0d:sub2=%0d/%0d:fifo_sum=%0d:left=%0d",
               sub1.cnt, sub1.sum, sub2.cnt, sub2.sum, fifo_sum, fifo.used());
      phase.drop_objection(this);
    endtask
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import diff_a4_pkg::*;
  initial run_test("tlm_test");
endmodule
)sv";

  constexpr const char* kGolden =
      "ORACLE:fifo_used=3\n"
      "ORACLE:sub1=3/42:sub2=3/42:fifo_sum=42:left=0\n";

  RunUvmDiffAndCompareOracle(kSrc, "uvm_diff_area4_tlm.sv", "ORACLE:", kGolden);
}

// -----------------------------------------------------------------------------
// area = 5: uvm_sequence start_item/finish_item Arbitration & Virtual Sequence
// -----------------------------------------------------------------------------
TEST(SvppUvmDiffTest, Area5SequenceArbitrationAndVirtualSequenceOracle) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
package diff_a5_pkg;
  import uvm_pkg::*;

  class bus_item extends uvm_sequence_item;
    `uvm_object_utils(bus_item)
    int ch;
    int data;
    function new(string name = "bus_item");
      super.new(name);
    endfunction
  endclass

  class bus_seq extends uvm_sequence#(bus_item);
    `uvm_object_utils(bus_seq)
    int ch_id = 0;
    int base_val = 0;
    int count = 2;
    function new(string name = "bus_seq");
      super.new(name);
    endfunction
    virtual task body();
      for (int i = 0; i < count; i++) begin
        bus_item req = bus_item::type_id::create("req");
        start_item(req);
        req.ch = ch_id;
        req.data = base_val + i;
        finish_item(req);
      end
    endtask
  endclass

  class bus_driver extends uvm_driver#(bus_item);
    `uvm_component_utils(bus_driver)
    int rx_count = 0;
    int rx_sum = 0;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual task run_phase(uvm_phase phase);
      bus_item req;
      forever begin
        seq_item_port.get_next_item(req);
        #2;
        rx_count++;
        rx_sum += req.data;
        $display("ORACLE:drv:%s:ch=%0d:data=%0d", get_name(), req.ch, req.data);
        seq_item_port.item_done();
      end
    endtask
  endclass

  class vseq_dual extends uvm_sequence#(uvm_sequence_item);
    `uvm_object_utils(vseq_dual)
    uvm_sequencer#(bus_item) sqr_a;
    uvm_sequencer#(bus_item) sqr_b;
    function new(string name = "vseq_dual");
      super.new(name);
    endfunction
    virtual task body();
      bus_seq sa = bus_seq::type_id::create("sa");
      bus_seq sb = bus_seq::type_id::create("sb");
      sa.ch_id = 0; sa.base_val = 10; sa.count = 2;
      sb.ch_id = 1; sb.base_val = 100; sb.count = 2;
      fork
        sa.start(sqr_a);
        sb.start(sqr_b);
      join
    endtask
  endclass

  class seq_test extends uvm_test;
    `uvm_component_utils(seq_test)
    uvm_sequencer#(bus_item) sqr_a, sqr_b;
    bus_driver drv_a, drv_b;
    function new(string name, uvm_component parent);
      super.new(name, parent);
    endfunction
    virtual function void build_phase(uvm_phase phase);
      super.build_phase(phase);
      sqr_a = new("sqr_a", this);
      sqr_b = new("sqr_b", this);
      drv_a = bus_driver::type_id::create("drv_a", this);
      drv_b = bus_driver::type_id::create("drv_b", this);
    endfunction
    virtual function void connect_phase(uvm_phase phase);
      super.connect_phase(phase);
      drv_a.seq_item_port.connect(sqr_a.seq_item_export);
      drv_b.seq_item_port.connect(sqr_b.seq_item_export);
    endfunction
    virtual task run_phase(uvm_phase phase);
      vseq_dual vseq = vseq_dual::type_id::create("vseq");
      phase.raise_objection(this);
      vseq.sqr_a = sqr_a;
      vseq.sqr_b = sqr_b;
      vseq.start(null);
      $display("ORACLE:totals:a=%0d/%0d:b=%0d/%0d",
               drv_a.rx_count, drv_a.rx_sum, drv_b.rx_count, drv_b.rx_sum);
      phase.drop_objection(this);
    endtask
  endclass
endpackage

module top;
  import uvm_pkg::*;
  import diff_a5_pkg::*;
  initial run_test("seq_test");
endmodule
)sv";

  constexpr const char* kGolden =
      "ORACLE:drv:drv_a:ch=0:data=10\n"
      "ORACLE:drv:drv_b:ch=1:data=100\n"
      "ORACLE:drv:drv_a:ch=0:data=11\n"
      "ORACLE:drv:drv_b:ch=1:data=101\n"
      "ORACLE:totals:a=2/21:b=2/201\n";

  RunUvmDiffAndCompareOracle(kSrc, "uvm_diff_area5_sequences.sv", "ORACLE:", kGolden);
}

}  // namespace
