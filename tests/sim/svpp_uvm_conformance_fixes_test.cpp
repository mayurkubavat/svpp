// =============================================================================
// tests/sim/svpp_uvm_conformance_fixes_test.cpp — IEEE 1800.2 / UVM 1.2 Fixes
// =============================================================================
// Regression suite covering the 8 IEEE 1800.2 / UVM 1.2 conformance fixes plus
// associative-array element bit/part-select writes:
//   1. UVM-RSRC-REGEX       (built-in DPI POSIX regex enabled by default)
//   2. UVM-SEQ-LIBRARY      (canonical class spec default params + CRV queue.size() +
//                            bare randomize(field) preservation)
//   3. UVM-SEQ-DO-MACROS    (static method dispatch on null class handle, §8.9)
//   4. UVM-OBJ-COMPARE      (element-wise queue/dynarray/assoc-array equality)
//   5. UVM-OBJ-PACK-PRINT   (local-over-static index shadowing, string[i]=b,
//                            inline `= new` field initializers, static local HVL vars)
//   6. UVM-CFG-AUTOCFG      (apply_config_settings with inline `= new` scope stack)
//   7. UVM-TLM2-SOCKETS     (package enum typedef specialization matching for nb_transport_fw)
//   8. UVM-RPT-CATCHER-CLI  (+uvm_set_verbosity per-component phase verbosity via struct strings)
//   9. Assoc-array element bit/part-select writes (`regs[0][7:0] = val;`)
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/vcd.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

[[nodiscard]] std::string FormatErrors(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] svpp::frontend::CompileResult CompileWithUvmDir(const std::string& tb_src,
                                                              const std::string& tb_name,
                                                              const std::string& uvm_subdir) {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / uvm_subdir;
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm_conformance_fixes";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / tb_name;
  {
    std::ofstream out(tb_path);
    out << tb_src;
  }

  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.include_dirs.push_back(uvm_dir);
  // Matches `-uvm` CLI defaults: HDL backdoor uses pure SV; POSIX regex uses built-in DPI bridge.
  opts.defines.emplace("UVM_HDL_NO_DPI", "1");

  std::vector<std::filesystem::path> files;
  files.push_back(uvm_dir / "uvm_pkg.sv");
  files.push_back(tb_path);
  return svpp::frontend::CompileFilesWithDiagnostics(files, opts);
}

[[nodiscard]] std::string RunUvmTestWithSubdir(const std::string& tb_src,
                                               const std::string& tb_name,
                                               const std::string& uvm_subdir,
                                               std::vector<std::string> plusargs = {},
                                               uint64_t max_time = 200000) {
  auto comp = CompileWithUvmDir(tb_src, tb_name, uvm_subdir);
  EXPECT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  if (!comp.Ok() || !comp.design.has_value()) {
    return {};
  }
  svpp::sim::RunOptions kopts;
  kopts.max_time = max_time;
  kopts.plusargs = std::move(plusargs);
  svpp::sim::Kernel kernel(*comp.design, kopts);
#ifdef SVPP_HAS_CRAVE
  auto solver = svpp::crave_adapter::CreateCraveSolver(svpp::crave_adapter::CraveOptions{
      .backend = svpp::crave_adapter::CraveBackend::kZ3, .seed = 42});
  kernel.SetConstraintSolver(solver.get());
#endif
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

[[nodiscard]] std::string RunUvmTest(const std::string& tb_src, const std::string& tb_name,
                                     std::vector<std::string> plusargs = {},
                                     uint64_t max_time = 200000) {
  return RunUvmTestWithSubdir(tb_src, tb_name, "uvm", std::move(plusargs), max_time);
}

TEST(SvppUvmConformanceFixesTest, UvmRsrcRegexDpiEnabled) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class rx_leaf extends uvm_component;
  `uvm_component_utils(rx_leaf)
  int rx_cfg = -1;
  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    void'(uvm_config_db#(int)::get(this, "", "rx_k", rx_cfg));
    $display("CHK:cfg_rx:%s=%0d", get_name(), rx_cfg);
  endfunction
endclass

class rx_test extends uvm_test;
  `uvm_component_utils(rx_test)
  rx_leaf ag1, ag9;
  function new(string name, uvm_component parent);
    super.new(name, parent);
  endfunction
  virtual function void build_phase(uvm_phase phase);
    int rv;
    bit hit, miss, ghit, gmiss;
    super.build_phase(phase);
    uvm_resource_db#(int)::set("/^re\\.ag[0-2]$/", "rx1", 333);
    rv = -1;
    hit = uvm_resource_db#(int)::read_by_name("re.ag1", "rx1", rv);
    miss = uvm_resource_db#(int)::read_by_name("re.ag9", "rx1", rv);
    $display("CHK:rsrc_rx=%0d:%0d:%0d", hit, miss, rv);

    uvm_resource_db#(int)::set("glob.a?", "gk", 55);
    rv = -1;
    ghit = uvm_resource_db#(int)::read_by_name("glob.a7", "gk", rv);
    gmiss = uvm_resource_db#(int)::read_by_name("glob.a77", "gk", rv);
    $display("CHK:glob=%0d:%0d:%0d", ghit, gmiss, rv);

    uvm_config_db#(int)::set(null, "/^uvm_test_top\\.ag[0-2]$/", "rx_k", 77);
    ag1 = rx_leaf::type_id::create("ag1", this);
    ag9 = rx_leaf::type_id::create("ag9", this);
  endfunction
endclass

module top;
  initial run_test("rx_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_rsrc_regex_fix.sv");
  EXPECT_NE(out.find("CHK:rsrc_rx=1:0:333"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:glob=1:0:55"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:cfg_rx:ag1=77"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:cfg_rx:ag9=-1"), std::string::npos) << out;
  EXPECT_EQ(out.find("UVM/RSRC/NOREGEX"), std::string::npos) << out;
}

#ifdef SVPP_HAS_CRAVE
TEST(SvppUvmConformanceFixesTest, UvmSequenceLibraryCanonicalizationAndRand) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class sl_item extends uvm_sequence_item;
  rand bit [7:0] val;
  `uvm_object_utils(sl_item)
  function new(string name = "sl_item"); super.new(name); endfunction
endclass

class sl_drv extends uvm_driver#(sl_item);
  `uvm_component_utils(sl_drv)
  int cnt = 0;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual task run_phase(uvm_phase phase);
    sl_item r;
    forever begin
      seq_item_port.get_next_item(r);
      cnt++;
      #1;
      seq_item_port.item_done();
    end
  endtask
endclass

class sl_seq_a extends uvm_sequence#(sl_item);
  `uvm_object_utils(sl_seq_a)
  function new(string name = "sl_seq_a"); super.new(name); endfunction
  virtual task body();
    sl_item it = sl_item::type_id::create("it");
    start_item(it); it.val = 1; finish_item(it);
  endtask
endclass

class sl_seq_b extends uvm_sequence#(sl_item);
  `uvm_object_utils(sl_seq_b)
  function new(string name = "sl_seq_b"); super.new(name); endfunction
  virtual task body();
    sl_item it = sl_item::type_id::create("it");
    start_item(it); it.val = 2; finish_item(it);
  endtask
endclass

class my_sl_lib extends uvm_sequence_library#(sl_item);
  `uvm_object_utils(my_sl_lib)
  `uvm_sequence_library_utils(my_sl_lib)
  function new(string name = "my_sl_lib");
    super.new(name);
    init_sequence_library();
  endfunction
endclass

class sl_test extends uvm_test;
  `uvm_component_utils(sl_test)
  uvm_sequencer#(sl_item) sqr;
  sl_drv drv;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    sqr = uvm_sequencer#(sl_item)::type_id::create("sqr", this);
    drv = sl_drv::type_id::create("drv", this);
  endfunction
  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(sqr.seq_item_export);
  endfunction
  virtual task run_phase(uvm_phase phase);
    my_sl_lib slib;
    phase.raise_objection(this);
    slib = my_sl_lib::type_id::create("slib");
    slib.add_sequence(sl_seq_a::get_type());
    slib.add_sequence(sl_seq_b::get_type());
    slib.selection_mode = UVM_SEQ_LIB_RAND;
    slib.min_random_count = 4;
    slib.max_random_count = 4;
    void'(slib.randomize());
    slib.start(sqr);
    $display("CHK:seq_lib_rand_cnt=%0d", drv.cnt);
    phase.drop_objection(this);
  endtask
endclass

module top;
  initial run_test("sl_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_seq_library_fix.sv");
  EXPECT_NE(out.find("CHK:seq_lib_rand_cnt=4"), std::string::npos) << out;
  EXPECT_NE(out.find("UVM_ERROR :    0"), std::string::npos) << out;
  EXPECT_NE(out.find("UVM_FATAL :    0"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, UvmSeqDoMacrosStaticMethodOnNullHandle) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class do_item extends uvm_sequence_item;
  rand bit [7:0] val;
  `uvm_object_utils(do_item)
  function new(string name = "do_item"); super.new(name); endfunction
endclass

class do_drv extends uvm_driver#(do_item);
  `uvm_component_utils(do_drv)
  int last_v = -1;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual task run_phase(uvm_phase phase);
    do_item r;
    forever begin
      seq_item_port.get_next_item(r);
      last_v = r.val;
      #1;
      seq_item_port.item_done();
    end
  endtask
endclass

class do_seq extends uvm_sequence#(do_item);
  `uvm_object_utils(do_seq)
  function new(string name = "do_seq"); super.new(name); endfunction
  virtual task body();
    `uvm_do_with(req, { val == 8'h42; })
  endtask
endclass

class do_test extends uvm_test;
  `uvm_component_utils(do_test)
  uvm_sequencer#(do_item) sqr;
  do_drv drv;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    sqr = uvm_sequencer#(do_item)::type_id::create("sqr", this);
    drv = do_drv::type_id::create("drv", this);
  endfunction
  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    drv.seq_item_port.connect(sqr.seq_item_export);
  endfunction
  virtual task run_phase(uvm_phase phase);
    do_seq seq = do_seq::type_id::create("seq");
    phase.raise_objection(this);
    seq.start(sqr);
    $display("CHK:uvm_do_with=%0h", drv.last_v);
    phase.drop_objection(this);
  endtask
endclass

module top;
  initial run_test("do_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_seq_do_macros_fix.sv");
  EXPECT_NE(out.find("CHK:uvm_do_with=42"), std::string::npos) << out;
}
#endif

TEST(SvppUvmConformanceFixesTest, UvmObjCompareQueueField) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

typedef enum bit [1:0] { E0 = 0, E1 = 1, E2 = 2 } cmp_e_t;

class cmp_sub extends uvm_object;
  bit [15:0] x;
  `uvm_object_utils_begin(cmp_sub)
    `uvm_field_int(x, UVM_ALL_ON)
  `uvm_object_utils_end
  function new(string name = "cmp_sub"); super.new(name); endfunction
endclass

class cmp_pkt extends uvm_object;
  bit [7:0] a;
  string s;
  cmp_e_t e;
  cmp_sub sub;
  int q[$];
  `uvm_object_utils_begin(cmp_pkt)
    `uvm_field_int(a, UVM_ALL_ON)
    `uvm_field_string(s, UVM_ALL_ON)
    `uvm_field_enum(cmp_e_t, e, UVM_ALL_ON)
    `uvm_field_object(sub, UVM_ALL_ON)
    `uvm_field_queue_int(q, UVM_ALL_ON)
  `uvm_object_utils_end
  function new(string name = "cmp_pkt");
    super.new(name);
    sub = new("sub");
  endfunction
endclass

module top;
  initial begin
    cmp_pkt p1, p2, p3;
    p1 = cmp_pkt::type_id::create("p1");
    p1.a = 8'hAB; p1.s = "hi"; p1.e = E2; p1.sub.x = 16'hCAFE; p1.q = '{10, 20, 30};
    p2 = cmp_pkt::type_id::create("p2");
    p2.copy(p1);
    $display("CHK:copy_cmp=%0d", p1.compare(p2));
    $cast(p3, p1.clone());
    $display("CHK:clone_cmp=%0d", p1.compare(p3));
    p2.q[1] = 99;
    $display("CHK:qdiff_cmp=%0d", p1.compare(p2));
  end
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_obj_compare_fix.sv");
  EXPECT_NE(out.find("CHK:copy_cmp=1"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:clone_cmp=1"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:qdiff_cmp=0"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, UvmObjPackUnpackAndSprint) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class pack_obj extends uvm_object;
  bit [7:0] a;
  string s;
  `uvm_object_utils_begin(pack_obj)
    `uvm_field_int(a, UVM_ALL_ON)
    `uvm_field_string(s, UVM_ALL_ON)
  `uvm_object_utils_end
  function new(string name = "pack_obj"); super.new(name); endfunction
endclass

module top;
  initial begin
    pack_obj p1, p2;
    bit bits[];
    byte unsigned bytes[];
    int nb, unb;
    string sp;

    p1 = new("p1"); p1.a = 8'h5A; p1.s = "abc";
    p2 = new("p2");
    nb = p1.pack(bits);
    unb = p2.unpack(bits);
    $display("CHK:pack_bits=%0d:%0h:%s", (nb > 0 && unb == nb && p2.a == 8'h5A && p2.s == "abc"), p2.a, p2.s);

    p2 = new("p2b");
    nb = p1.pack_bytes(bytes);
    unb = p2.unpack_bytes(bytes);
    $display("CHK:pack_bytes=%0d:%0h:%s", (nb > 0 && unb == nb && p2.a == 8'h5A && p2.s == "abc"), p2.a, p2.s);

    sp = p1.sprint();
    $display("CHK:sprint=%0d", (sp.len() > 0));
  end
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_obj_pack_print_fix.sv");
  EXPECT_NE(out.find("CHK:pack_bits=1:5a:abc"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:pack_bytes=1:5a:abc"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:sprint=1"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, UvmCfgAutocfgApplyConfigSettings) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class ac_comp extends uvm_component;
  int auto_x = -1;
  string auto_s = "none";
  `uvm_component_utils_begin(ac_comp)
    `uvm_field_int(auto_x, UVM_ALL_ON)
    `uvm_field_string(auto_s, UVM_ALL_ON)
  `uvm_component_utils_end
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    $display("CHK:auto_cfg=%0d:%s", auto_x, auto_s);
  endfunction
endclass

class ac_test extends uvm_test;
  `uvm_component_utils(ac_test)
  ac_comp ac;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    uvm_config_db#(int)::set(this, "ac", "auto_x", 777);
    uvm_config_db#(string)::set(this, "ac", "auto_s", "auto_ok");
    ac = ac_comp::type_id::create("ac", this);
  endfunction
endclass

module top;
  initial run_test("ac_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_cfg_autocfg_fix.sv");
  EXPECT_NE(out.find("CHK:auto_cfg=777:auto_ok"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, UvmTlm2BlockingAndNonBlockingSockets) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class tlm_nb_init extends uvm_component;
  `uvm_component_utils(tlm_nb_init)
  uvm_tlm_nb_initiator_socket#(tlm_nb_init) nb_sock;
  function new(string name, uvm_component parent);
    super.new(name, parent);
    nb_sock = new("nb_sock", this);
  endfunction
  function uvm_tlm_sync_e nb_transport_bw(uvm_tlm_generic_payload t, ref uvm_tlm_phase_e p, input uvm_tlm_time delay);
    return UVM_TLM_COMPLETED;
  endfunction
endclass

class tlm_nb_tgt extends uvm_component;
  `uvm_component_utils(tlm_nb_tgt)
  uvm_tlm_nb_target_socket#(tlm_nb_tgt) nb_sock;
  function new(string name, uvm_component parent);
    super.new(name, parent);
    nb_sock = new("nb_sock", this);
  endfunction
  function uvm_tlm_sync_e nb_transport_fw(uvm_tlm_generic_payload t, ref uvm_tlm_phase_e p, input uvm_tlm_time delay);
    t.set_response_status(UVM_TLM_OK_RESPONSE);
    p = END_REQ;
    return UVM_TLM_UPDATED;
  endfunction
endclass

class tlm_test extends uvm_test;
  `uvm_component_utils(tlm_test)
  tlm_nb_init nbi;
  tlm_nb_tgt nbt;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    nbi = tlm_nb_init::type_id::create("nbi", this);
    nbt = tlm_nb_tgt::type_id::create("nbt", this);
  endfunction
  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    nbi.nb_sock.connect(nbt.nb_sock);
  endfunction
  virtual task run_phase(uvm_phase phase);
    uvm_tlm_generic_payload gp = new("gp");
    uvm_tlm_time dly = new("dly");
    uvm_tlm_phase_e ph = BEGIN_REQ;
    uvm_tlm_sync_e sync;
    phase.raise_objection(this);
    sync = nbi.nb_sock.nb_transport_fw(gp, ph, dly);
    $display("CHK:nb=%0d:%0d:%0d",
             (sync == UVM_TLM_UPDATED), (ph == END_REQ),
             (gp.get_response_status() == UVM_TLM_OK_RESPONSE));
    phase.drop_objection(this);
  endtask
endclass

module top;
  initial run_test("tlm_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_tlm2_sockets_fix.sv");
  EXPECT_NE(out.find("CHK:nb=1:1:1"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, UvmRptCatcherAndSetVerbosityCli) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class v_leaf extends uvm_component;
  `uvm_component_utils(v_leaf)
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual task run_phase(uvm_phase phase);
    #1;
    $display("CHK:verb:%s=%0d", get_name(), get_report_verbosity_level());
  endtask
endclass

class v_test extends uvm_test;
  `uvm_component_utils(v_test)
  v_leaf l0, l1;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    l0 = v_leaf::type_id::create("l0", this);
    l1 = v_leaf::type_id::create("l1", this);
  endfunction
  virtual task run_phase(uvm_phase phase);
    phase.raise_objection(this);
    #2;
    phase.drop_objection(this);
  endtask
endclass

module top;
  initial run_test();
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm_rpt_set_verbosity_fix.sv",
                                     {"UVM_TESTNAME=v_test", "UVM_VERBOSITY=UVM_LOW",
                                      "uvm_set_verbosity=uvm_test_top.l1,_ALL_,UVM_HIGH,run"});
  EXPECT_NE(out.find("CHK:verb:l0=100"), std::string::npos) << out;
  EXPECT_NE(out.find("CHK:verb:l1=300"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, AssocArrayElementBitAndPartSelectWrites) {
  constexpr const char* kSrc = R"sv(
module top;
  logic [31:0] regs[int];
  logic [15:0] smap[string];
  initial begin
    regs[0] = 32'hAABB_CCDD;
    regs[0][7:0] = 8'h42;
    regs[0][15:8] = 8'h19;
    regs[0][31] = 1'b0;
    regs[1][7:0] = 8'h5A;
    smap["k"] = 16'h1234;
    smap["k"][7:0] = 8'hEF;
    $display("CHK:aa=%08h:%08h:%04h", regs[0], regs[1], smap["k"]);
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("aa_part_select.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:aa=2abb1942:0000005a:12ef"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, IntegralDefaultArgFromStringLiteralAndUvm12Topology) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class sep_helper #(byte SEP = ".", int TAG = "AB");
  static function int get_sep(byte s = ".");
    return int'(s);
  endfunction
  static function int get_tag();
    return TAG;
  endfunction
endclass

class topo_leaf extends uvm_component;
  `uvm_component_utils(topo_leaf)
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
endclass

class topo_test extends uvm_test;
  `uvm_component_utils(topo_test)
  topo_leaf child_h;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    child_h = topo_leaf::type_id::create("child_h", this);
  endfunction
  virtual function void end_of_elaboration_phase(uvm_phase phase);
    $display("CHK:sep=%0d:tag=%04h", sep_helper#()::get_sep(), sep_helper#()::get_tag());
    uvm_top.print_topology();
  endfunction
endclass

module top;
  initial run_test("topo_test");
endmodule
)sv";

  const std::string out = RunUvmTest(kSrc, "uvm12_string_default_topo.sv", {"UVM_NO_RELNOTES"});
  EXPECT_NE(out.find("CHK:sep=46:tag=4142"), std::string::npos) << out;
  EXPECT_NE(out.find("child_h"), std::string::npos) << out;
  EXPECT_NE(out.find("topo_leaf"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, ParenlessZeroArgMethodAndUvm2020DriverAndPrinter) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class paren_item extends uvm_sequence_item;
  `uvm_object_utils(paren_item)
  int val = 123;
  function new(string name = "paren_item"); super.new(name); endfunction
  virtual function int get_val(); return val; endfunction
  function int nonvirt_val(); return val + 1; endfunction
  static function int static_val(); return 77; endfunction
  virtual function void do_print(uvm_printer printer);
    super.do_print(printer);
    printer.print_field_int("val", val, 32, UVM_DEC);
  endfunction
endclass

class paren_drv extends uvm_driver #(paren_item);
  `uvm_component_utils(paren_drv)
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
endclass

class paren_test extends uvm_test;
  `uvm_component_utils(paren_test)
  paren_drv drv_h;
  uvm_sequencer #(paren_item) sqr_h;
  function new(string name, uvm_component parent); super.new(name, parent); endfunction
  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    drv_h = paren_drv::type_id::create("drv_h", this);
    sqr_h = uvm_sequencer#(paren_item)::type_id::create("sqr_h", this);
  endfunction
  virtual function void connect_phase(uvm_phase phase);
    drv_h.seq_item_port.connect(sqr_h.seq_item_export);
  endfunction
  virtual function void end_of_elaboration_phase(uvm_phase phase);
    paren_item it = new("it");
    $display("CHK:paren=%0d:%0d:%0d:port=%0d",
             it.get_val, it.nonvirt_val, it.static_val, drv_h.seq_item_port.size);
    it.print();
    uvm_top.print_topology();
  endfunction
endclass

module top;
  initial run_test("paren_test");
endmodule
)sv";

  const std::string out =
      RunUvmTestWithSubdir(kSrc, "uvm2020_parenless_printer.sv", "uvm2020", {"UVM_NO_RELNOTES"});
  EXPECT_NE(out.find("CHK:paren=123:124:77:port=1"), std::string::npos) << out;
  EXPECT_EQ(out.find("DRVCONNECT"), std::string::npos) << out;
  EXPECT_NE(out.find("val"), std::string::npos) << out;
  EXPECT_NE(out.find("'d123"), std::string::npos) << out;
  EXPECT_NE(out.find("drv_h"), std::string::npos) << out;
  EXPECT_NE(out.find("sqr_h"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, StaticLocalDynamicInitInClassMethod) {
  constexpr const char* kSrc = R"sv(
module top;
  class Counter;
    int n;
    function new(int init_n); n = init_n; endfunction
    function int bump(); n = n + 1; return n; endfunction
  endclass
  class Holder;
    function int next_val();
      static Counter c = new(10);
      return c.bump();
    endfunction
  endclass
  initial begin
    automatic Holder h = new();
    $display("CHK:static_local=%0d:%0d:%0d", h.next_val(), h.next_val(), h.next_val());
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("static_local_init.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:static_local=11:12:13"), std::string::npos)
      << res->stdout_text;
}

[[nodiscard]] svpp::frontend::CompileResult CompileCrvEnumCase() {
  constexpr const char* kSrc = R"sv(
package crv_enum_pkg;
  typedef enum bit [2:0] {
    BURST_SINGLE = 3'd1,
    BURST_INCR4  = 3'd3,
    BURST_WRAP8  = 3'd5
  } burst_t;
  localparam int MIN_ADDR = 16;
endpackage

typedef enum bit [1:0] {
  UNIT_LO = 2'd1,
  UNIT_HI = 2'd3
} unit_mode_t;

module top;
  import crv_enum_pkg::*;
  class Packet;
    rand bit [31:0] addr;
    rand bit [31:0] data;
    rand burst_t    burst;
    rand unit_mode_t mode;
    constraint c_addr { addr >= MIN_ADDR; }
  endclass

  initial begin
    automatic Packet p = new();
    automatic bit [31:0] seen_data = 0;
    automatic int non_zero_data = 0;
    automatic int legal_enums = 0;
    automatic int ok_inline = 1;
    for (int i = 0; i < 8; ++i) begin
      if (!p.randomize()) ok_inline = 0;
      if (p.data != 0) non_zero_data++;
      seen_data |= p.data;
      if ((p.burst == BURST_SINGLE || p.burst == BURST_INCR4 || p.burst == BURST_WRAP8) &&
          (p.mode == UNIT_LO || p.mode == UNIT_HI) && (p.addr >= MIN_ADDR)) begin
        legal_enums++;
      end
    end
    if (!p.randomize() with { burst == BURST_WRAP8; mode == UNIT_HI; }) ok_inline = 0;
    $display("CHK:crv=%0d:%0d:%0d:%0d:%0d",
             ok_inline, (non_zero_data > 0 && seen_data != 0), legal_enums, p.burst, p.mode);
  end
endmodule
)sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  return svpp::frontend::CompileStringWithDiagnostics("crv_enum_div.sv", kSrc, copts);
}

// The kernel must diagnose the missing solver even in builds that can attach one.
TEST(SvppUvmConformanceFixesTest, CrvEnumRandomizeRequiresAttachedSolver) {
  auto comp = CompileCrvEnumCase();
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, svpp::ErrorCode::kUnsupportedConstruct);
  EXPECT_EQ(res.error().message,
            "randomize() invoked without a ConstraintSolver attached (disabled in --sim-only mode "
            "or built with SVPP_ENABLE_CRAVE=OFF)");
}

#ifdef SVPP_HAS_CRAVE
TEST(SvppUvmConformanceFixesTest, CrvEnumConstantsAndUnconstrainedDiversity) {
  auto comp = CompileCrvEnumCase();
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto solver = svpp::crave_adapter::CreateCraveSolver(svpp::crave_adapter::CraveOptions{
      .backend = svpp::crave_adapter::CraveBackend::kZ3, .seed = 12345});
  kernel.SetConstraintSolver(solver.get());
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:crv=1:1:8:5:3"), std::string::npos) << res->stdout_text;
}
#endif

TEST(SvppUvmConformanceFixesTest, StringCastFromIntegralAndStringConversions) {
  constexpr const char* kSrc = R"sv(
module top;
  initial begin
    automatic byte unsigned c = 8'h41;
    automatic bit [31:0] packed_chars = 32'h48_00_69_21;
    automatic string s = "";
    automatic string num_s = "3.5";
    automatic string bin_s = "1011_01";
    automatic string oct_s = "75";
    automatic string fmt_s = "";
    s = {s, string'(c), ":", string'(packed_chars)};
    fmt_s.hextoa(255);
    $display("CHK:str=%s:r=%.2f:b=%0d:o=%0d:h=%s",
             s, num_s.atoreal(), bin_s.atobin(), oct_s.atooct(), fmt_s);
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("str_cast_conv.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:str=A:Hi!:r=3.50:b=45:o=61:h=ff"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, RealClassParamNew) {
  constexpr const char* kSrc = R"sv(
module top;
  class box #(type T = int);
    string name;
    T      val;
    function new(string n = "");
      name = n;
    endfunction
  endclass

  function automatic void run_test_fn();
    box#(real) b = new("pi");
    b.val = 3.14;
    $display("CHK:real_box=%s:%.2f", b.name, b.val);
  endfunction

  initial begin
    run_test_fn();
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("real_class_param_new.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:real_box=pi:3.14"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, BindInterfaceTypeParameter) {
  constexpr const char* kSrc = R"sv(
package demo_pkg;
  typedef enum logic [1:0] {
    ST_IDLE = 2'd0,
    ST_RUN  = 2'd1
  } my_state_e;
endpackage

interface probe_if #(type T = logic) (
  input logic clk,
  input T     sig
);
endinterface

module dut (
  input logic clk
);
  import demo_pkg::*;
  my_state_e state;
  initial state = ST_RUN;
endmodule

module top;
  import demo_pkg::*;
  logic clk = 1'b0;
  dut u_dut (.clk(clk));

  bind dut probe_if #(.T(my_state_e)) u_prb (
    .clk(clk),
    .sig(state)
  );

  initial begin
    #1;
    $display("CHK:bind_sig=%s:%0d", u_dut.u_prb.sig.name(), u_dut.u_prb.sig);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("bind_type_param.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:bind_sig=ST_RUN:1"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, AssocQueueOfStructsEmptyPattern) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef struct {
    longint unsigned ts;
    int unsigned     len;
    int unsigned     lane;
    string           tag;
  } beg_t;

  class tracker;
    beg_t m_q[longint][$];

    function int push_then_clear(longint key);
      beg_t item;
      int sz_before;
      item = '{ts: 64'd10, len: 32'd4, lane: 32'd1, tag: "a"};
      m_q[key].push_back(item);
      sz_before = m_q[key].size();
      m_q[key] = '{};
      return sz_before;
    endfunction
  endclass

  initial begin
    tracker tr;
    int before_sz;
    tr = new();
    before_sz = tr.push_then_clear(64'd7);
    $display("CHK:assoc_q=%0d:%0d", before_sz, tr.m_q[64'd7].size());
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("assoc_queue_struct_empty.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:assoc_q=1:0"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, DynArrayUnpackedStructFieldAccess) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef struct {
    int unsigned     ded_max;
    int unsigned     ded_avail;
    int unsigned     ded_in_use;
    longint unsigned total_consumed;
  } vc_state_t;

  class vc_pool;
    vc_state_t   m_vc[];
    int unsigned m_shared_avail;

    function void configure(
      input int unsigned num_vc,
      const ref int unsigned vc_ded[],
      input int unsigned shr
    );
      m_shared_avail = shr;
      m_vc = new[num_vc];
      for (int unsigned v = 32'd0; v < num_vc; v++) begin
        m_vc[v].ded_max        = vc_ded[v];
        m_vc[v].ded_avail      = vc_ded[v];
        m_vc[v].ded_in_use     = 32'd0;
        m_vc[v].total_consumed = 64'd0;
      end
    endfunction

    function int unsigned avail(input int unsigned v);
      return m_vc[v].ded_avail + m_shared_avail;
    endfunction
  endclass

  initial begin
    vc_pool      p;
    int unsigned ded[];
    int unsigned av;
    p = new();
    ded = new[3];
    ded[0] = 32'd4;
    ded[1] = 32'd4;
    ded[2] = 32'd2;
    p.configure(32'd3, ded, 32'd6);
    av = p.avail(32'd0);
    $display("CHK:dyn_struct=%0d:%0d:%0d", p.m_vc[0].ded_avail, p.m_vc[2].ded_max, av);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("dyn_array_struct_field.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:dyn_struct=4:2:10"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ClassScopedTypedefEnclosingLocalparam) {
  constexpr const char* kSrc = R"sv(
package fifo_demo_pkg;
  class fifo_ref #(type T = logic [31:0], int unsigned DEPTH = 32'd16);
    function int unsigned get_depth();
      return DEPTH;
    endfunction
  endclass
endpackage

module top;
  import fifo_demo_pkg::*;
  localparam int unsigned MY_DEPTH = 32'd8;

  class fifo_test;
    typedef fifo_ref #(logic [31:0], MY_DEPTH) ref_t;
    ref_t r;

    function void run();
      r = new();
      $display("CHK:nested_depth=%0d:%0d", r.DEPTH, r.get_depth());
    endfunction
  endclass

  initial begin
    fifo_test t;
    t = new();
    t.run();
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("param_class_nested_depth.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:nested_depth=8:8"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ParamClassLocalparamTypedefWidth) {
  constexpr const char* kSrc = R"sv(
module top;
  class codec #(
    int unsigned DATA_W = 32'd64,
    int unsigned ECC_W  = 32'd8
  );
    localparam int unsigned HAM_W = (ECC_W > 32'd1) ? (ECC_W - 32'd1) : 32'd1;
    typedef logic [ECC_W-1:0] ecc_t;
    typedef logic [HAM_W-1:0] ham_t;

    extern static function ham_t mask_ham(ecc_t e);
    extern static function int unsigned ham_bits();
  endclass

  function codec::ham_t codec::mask_ham(ecc_t e);
    ham_t h;
    h = e[HAM_W-1:0];
    return h;
  endfunction

  function int unsigned codec::ham_bits();
    return $bits(ham_t);
  endfunction

  initial begin
    int unsigned bw;
    logic [3:0]  h;
    bw = codec#(32'd8, 32'd5)::ham_bits();
    h  = codec#(32'd8, 32'd5)::mask_ham(5'h03);
    $display("CHK:localparam_td=%0d:%0d:%0h", codec#(32'd8, 32'd5)::HAM_W, bw, h);
    $finish;
  end
endmodule
)sv";

  auto comp =
      svpp::frontend::CompileStringWithDiagnostics("param_class_localparam_typedef.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:localparam_td=4:4:3"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, NestedVoidFuncQueueLocalInNonVoidFunc) {
  constexpr const char* kSrc = R"sv(
module top;
  function automatic void split_tok(input string raw, output string num_part, output string unit_part);
    string parts[$];
    int i;
    num_part = "";
    unit_part = "";
    for (i = 0; i < raw.len(); i++) begin
      if (raw[i] >= "0" && raw[i] <= "9") begin
        parts.push_back(raw.substr(i, i));
      end else begin
        unit_part = {unit_part, raw.substr(i, i)};
      end
    end
    foreach (parts[idx]) begin
      num_part = {num_part, parts[idx]};
    end
  endfunction

  function automatic bit parse_time_ps(input string raw, output longint unsigned ps);
    string n, u;
    longint unsigned v;
    split_tok(raw, n, u);
    if (n.len() == 0) return 1'b0;
    v = n.atoi();
    if (u == "us") ps = v * 64'd1_000_000;
    else if (u == "ps") ps = v;
    else return 1'b0;
    return 1'b1;
  endfunction

  initial begin
    longint unsigned ps1, ps2;
    bit ok1, ok2;
    ok1 = parse_time_ps("250us", ps1);
    ok2 = parse_time_ps("750ps", ps2);
    $display("CHK:nested_q=%0b:%0d:%0b:%0d", ok1, ps1, ok2, ps2);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("nested_void_func_queue.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:nested_q=1:250000000:1:750"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ChainedParamClassTypedefStructMember) {
  constexpr const char* kSrc = R"sv(
package chained_td_pkg;
  class z_ref_c #(type T = logic [31:0], int D = 8);
    typedef struct packed {
      logic push_accepted;
      logic pop_accepted;
      T     pop_data;
    } step_res_t;

    function void step(input logic push, input T data, output step_res_t res);
      res = '0;
      res.push_accepted = push;
      res.pop_accepted = 1'b1;
      res.pop_data = data;
    endfunction
  endclass

  // Deliberately ordered alphabetically before `z_ref_c` to test order independence.
  class a_mon_c #(type T = logic [31:0], int D = 8);
    typedef z_ref_c#(T, D) ref_t;
    typedef ref_t::step_res_t step_res_t;
    ref_t m_ref;

    function new();
      m_ref = new();
    endfunction

    function void sample();
      step_res_t res;
      m_ref.step(1'b1, 32'hDEAD_BEEF, res);
      $display("CHK:chained_td=%0d:%0b:%0b:%0h", $bits(res), res.push_accepted, res.pop_accepted,
               res.pop_data);
    endfunction
  endclass
endpackage

module top;
  import chained_td_pkg::*;
  initial begin
    a_mon_c#(logic [31:0], 8) m;
    m = new();
    m.sample();
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("chained_param_typedef.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:chained_td=34:1:1:deadbeef"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, Uvm2020ParamVifConfigDbAndParamAnalysisPort) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

typedef struct packed {
  logic [15:0] payload;
} rv_pkt_t;

interface rv_if #(type T = logic [7:0]);
  T data;
endinterface

class ecc_item #(int unsigned DW = 64, int unsigned EW = 8) extends uvm_object;
  logic [DW-1:0] data;
  logic [EW-1:0] ecc;
  `uvm_object_param_utils(ecc_item#(DW, EW))
  function new(string name = "ecc_item");
    super.new(name);
  endfunction
endclass

class ecc_sub #(int unsigned DW = 64, int unsigned EW = 8)
    extends uvm_subscriber#(ecc_item#(DW, EW));
  `uvm_component_param_utils(ecc_sub#(DW, EW))
  ecc_item#(DW, EW) items[$];
  function new(string name = "ecc_sub", uvm_component parent = null);
    super.new(name, parent);
  endfunction
  virtual function void write(ecc_item#(DW, EW) t);
    items.push_back(t);
  endfunction
endclass

class param_uvm2020_test extends uvm_test;
  `uvm_component_utils(param_uvm2020_test)
  uvm_analysis_port#(ecc_item#(64, 8)) ap;
  ecc_sub#(64, 8) sub;
  virtual rv_if#(rv_pkt_t) vif;

  function new(string name = "param_uvm2020_test", uvm_component parent = null);
    super.new(name, parent);
  endfunction

  virtual function void build_phase(uvm_phase phase);
    super.build_phase(phase);
    ap = new("ap", this);
    sub = ecc_sub#(64, 8)::type_id::create("sub", this);
    if (!uvm_config_db#(virtual rv_if#(rv_pkt_t))::get(this, "", "vif", vif)) begin
      `uvm_fatal("NO_VIF", "uvm_config_db get failed")
    end
  endfunction

  virtual function void connect_phase(uvm_phase phase);
    super.connect_phase(phase);
    ap.connect(sub.analysis_export);
  endfunction

  virtual task run_phase(uvm_phase phase);
    ecc_item#(64, 8) tr;
    phase.raise_objection(this);
    tr = ecc_item#(64, 8)::type_id::create("tr");
    tr.data = 64'hCAFE_BABE_1234_5678;
    tr.ecc = 8'h5A;
    ap.write(tr);
    $display("CHK:uvm2020_param=vif:%0b:ap_sz:%0d:sub_n:%0d:ecc:%0h",
             (vif != null), ap.size(), sub.items.size(),
             (sub.items.size() > 0) ? sub.items[0].ecc : 8'h00);
    phase.drop_objection(this);
  endtask
endclass

module top;
  rv_if#(rv_pkt_t) u_if();
  initial begin
    uvm_config_db#(virtual rv_if#(rv_pkt_t))::set(null, "*", "vif", u_if);
    run_test("param_uvm2020_test");
  end
endmodule
)sv";

  const std::string out =
      RunUvmTestWithSubdir(kSrc, "uvm2020_param_vif_ap.sv", "uvm2020", {"UVM_NO_RELNOTES"});
  EXPECT_NE(out.find("CHK:uvm2020_param=vif:1:ap_sz:1:sub_n:1:ecc:5a"), std::string::npos) << out;
  EXPECT_NE(out.find("UVM_ERROR :    0"), std::string::npos) << out;
  EXPECT_NE(out.find("UVM_FATAL :    0"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, VoidCastFunctionFormSilentlyDiscardsMismatch) {
  constexpr const char* kSrc = R"sv(
class alpha_c;
  int a = 1;
endclass
class beta_c;
  int b = 2;
endclass
module top;
  function automatic int try_void_cast();
    alpha_c a;
    beta_c b = new();
    void'($cast(a, b));
    return (a == null) ? 1 : 0;
  endfunction
  initial begin
    automatic alpha_c a;
    automatic beta_c b = new();
    void'($cast(a, b));
    $display("CHK:void_cast=%0d:%0d", (a == null), try_void_cast());
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("void_cast_fn_form.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:void_cast=1:1"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, RealToIntegralStaticCastsRoundPerIeee) {
  constexpr const char* kSrc = R"sv(
typedef real my_real_t;
module top;
  initial begin
    automatic real r1 = 5200.0;
    automatic real r2 = 2.5;
    automatic real r3 = -2.5;
    automatic longint li = longint'(r1);
    automatic shortint si = shortint'(r2);
    automatic byte by = byte'(r3);
    automatic integer ig = integer'(r2);
    automatic time tm = time'(r1);
    automatic bit b1 = bit'(1.0);
    automatic my_real_t mr = my_real_t'(42);
    $display("CHK:real_cast=%0d:%0d:%0d:%0d:%0d:%0d:%0d", li, si, by, ig, tm, b1, longint'(mr));
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("real_to_integral_casts.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:real_cast=5200:3:-3:3:5200:1:42"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, HierarchicalStringQueueIndexAndFixedArrayForeach) {
  constexpr const char* kSrc = R"sv(
module sub_probe #(parameter string NAMES = "retiring,frontend,backend,bad_spec") ();
  string names[$];
  longint cnt[4];
  longint desc_arr[3:0];
  initial begin
    automatic int s = 0;
    for (int i = 0; i <= NAMES.len(); i++) begin
      if (i == NAMES.len() || NAMES.substr(i, i) == ",") begin
        names.push_back(NAMES.substr(s, i - 1));
        s = i + 1;
      end
    end
    cnt[0] = 10; cnt[1] = 20; cnt[2] = 30; cnt[3] = 40;
    desc_arr[3] = 300; desc_arr[2] = 200; desc_arr[1] = 100; desc_arr[0] = 50;
  end
  function automatic longint sum_and_clear();
    longint tot = 0;
    foreach (cnt[i]) begin
      tot += cnt[i];
      cnt[i] = 0;
    end
    foreach (desc_arr[j]) begin
      tot += desc_arr[j];
      desc_arr[j] = 0;
    end
    return tot;
  endfunction
endmodule

module top;
  sub_probe u_td();
  initial begin
    #1;
    $display("CHK:hier_q=%s:%s:%0d:%0d", u_td.names[0], u_td.names[3],
             u_td.sum_and_clear(), u_td.sum_and_clear());
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("hier_q_and_foreach.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:hier_q=retiring:bad_spec:750:0"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, NestedArraysOfQueuesAndTwoDimAssocForeach) {
  constexpr const char* kSrc = R"sv(
typedef longint long_q_t[$];

class box_c;
  longint arr_q[4][$];
endclass

module top;
  longint mod_arr_q[4][$];
  longint mod_aa_q[int][$];
  longint mod_dyn_q[][$];

  initial begin
    automatic box_c b = new();
    automatic long_q_t all[int];
    automatic longint acc = 0;

    mod_arr_q[0].push_back(11);
    mod_arr_q[2].push_back(22);
    mod_arr_q[0].push_back(33);
    mod_aa_q[5].push_back(44);
    mod_dyn_q = new[2];
    mod_dyn_q[1].push_back(55);
    b.arr_q[3].push_back(66);

    all[10].push_back(1);
    all[10].push_back(2);
    all[20].push_back(3);
    foreach (all[k, j]) begin
      acc += all[k][j];
    end

    $display("CHK:nested_q=%0d:%0d:%0d:%0d:%0d:%0d:%0d",
             mod_arr_q[0].pop_front(), mod_arr_q[2].pop_front(), mod_arr_q[0].pop_front(),
             mod_aa_q[5].pop_front(), mod_dyn_q[1].pop_front(), b.arr_q[3].pop_front(), acc);
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("nested_arrays_of_queues.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:nested_q=11:22:33:44:55:66:6"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, NestedQueuePushEvaluatesIndexOnce) {
  constexpr const char* kSrc = R"sv(
class queue_box;
  longint q[0:2][$];
endclass

module top;
  queue_box boxes[2];
  int receivers;
  longint fixed_q[0:2][$];
  longint dyn_q[][$];
  longint assoc_q[int][$];
  int count;

  function automatic int choose();
    receivers = receivers + 1;
    return 0;
  endfunction

  function automatic int key();
    int n;
    n = count;
    count = count + 1;
    return n;
  endfunction

  function automatic void add_one();
    dyn_q[key()].push_front(42);
  endfunction

  initial begin
    dyn_q = new[3];
    count = 0;
    fixed_q[key()].push_back(41);
    $display("CHK:fixed=%0d:%0d:%0d", count, fixed_q[0].size(), fixed_q[1].size());
    count = 0;
    add_one();
    $display("CHK:dyn=%0d:%0d:%0d", count, dyn_q[0].size(), dyn_q[1].size());
    count = 0;
    assoc_q[key()].insert(0, 43);
    $display("CHK:assoc=%0d:%0d:%0d", count, assoc_q[0].size(), assoc_q[1].size());
    count = 0;
    fixed_q[key()].push_back(44);
    $display("CHK:values=%0d:%0d:%0d:%0d:%0d", count, fixed_q[0][0], dyn_q[0][0],
             assoc_q[0][0], fixed_q[0][1]);
    boxes[0] = new();
    receivers = 0;
    count = 0;
    boxes[choose()].q[key()].push_back(45);
    $display("CHK:receiver=%0d:%0d:%0d", receivers, count, boxes[0].q[0][0]);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("nested_queue_index.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  for (const char* check : {"CHK:fixed=1:1:0", "CHK:dyn=1:1:0", "CHK:assoc=1:1:0",
                            "CHK:values=1:41:42:43:44", "CHK:receiver=1:1:45"}) {
    EXPECT_NE(res->stdout_text.find(check), std::string::npos) << res->stdout_text;
  }
}

TEST(SvppUvmConformanceFixesTest, UnknownNestedQueueIndexDoesNotSelectZero) {
  constexpr const char* kSrc = R"sv(
module top;
  longint fixed_q[0:2][$];
  longint dyn_q[][$];
  logic [3:0] k;

  function automatic void add_one();
    dyn_q[k].push_front(99);
  endfunction

  initial begin
    dyn_q = new[3];
    fixed_q[0].push_back(11);
    dyn_q[0].push_back(12);
    k = 4'b00x0;
    fixed_q[k].push_back(99);
    k = 4'b0z00;
    add_one();
    $display("CHK:unknown=%0d:%0d:%0d:%0d", fixed_q[0].size(), dyn_q[0].size(),
             fixed_q[0][0], dyn_q[0][0]);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("nested_queue_unknown.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:unknown=1:1:11:12"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ClassMethodAssignPatternFormalArgHintAndLeftAlignFmt) {
  constexpr const char* kSrc = R"sv(
typedef struct {
  string name;
  string tag;
} pair_s;

class my_q #(type T = int);
  T q[$];
  function void push_back(T item);
    q.push_back(item);
  endfunction
  function T pop_front();
    return q.pop_front();
  endfunction
endclass

module top;
  initial begin
    automatic my_q#(pair_s) mq = new();
    automatic pair_s p1, p2;
    automatic string fmt_s;
    mq.push_back('{"alpha", "one"});
    mq.push_back('{name:"beta", tag:"two"});
    p1 = mq.pop_front();
    p2 = mq.pop_front();
    fmt_s = $sformatf("[%-6s][%-4d]", "hi", 7);
    $display("CHK:pat_fmt=%s:%s:%s:%s:%s", p1.name, p1.tag, p2.name, p2.tag, fmt_s);
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("class_method_pat_hint.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:pat_fmt=alpha:one:beta:two:[hi    ][7   ]"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, HvlGcPreservesEmbeddedStringsAndHandlesInStructQueues) {
  constexpr const char* kSrc = R"sv(
class leaf_c;
  int id;
  function new(int i);
    id = i;
  endfunction
endclass

typedef struct {
  string name;
  bit [1:0] flags;
  string tag;
  leaf_c obj;
} entry_s;

class churn_c;
  int dummy;
endclass

module top;
  function automatic void run_gc_stress();
    entry_s q[$];
    int ok = 1;
    for (int i = 0; i < 6; i++) begin
      entry_s e;
      leaf_c leaf_h = new(100 + i);
      e.name = $sformatf("fld_%0d", i);
      e.flags = i[1:0];
      e.tag = $sformatf("tag_%0d", i);
      e.obj = leaf_h;
      q.push_back(e);
    end
    for (int i = 0; i < q.size(); i++) begin
      entry_s cur = q[i];
      // Churn >600 short-lived objects to trigger auto-GC safepoint mid-loop.
      for (int k = 0; k < 150; k++) begin
        churn_c tmp = new();
        tmp.dummy = k;
      end
      if (cur.name != $sformatf("fld_%0d", i) || cur.tag != $sformatf("tag_%0d", i) ||
          cur.obj == null || cur.obj.id != (100 + i)) begin
        ok = 0;
      end
    end
    $display("CHK:gc_struct_q=%0d", ok);
  endfunction

  initial begin
    run_gc_stress();
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("gc_struct_queue.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::RunOptions opts;
  opts.enable_hvl_gc = true;
  opts.hvl_gc_threshold = 64u;
  svpp::sim::Kernel kernel(*comp.design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:gc_struct_q=1"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, Uvm2020FieldCheckAndResourceSortByPrecedence) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

class cfg_obj extends uvm_object;
  int writable_a = 1;
  int readonly_b = 2;
  `uvm_object_utils_begin(cfg_obj)
    `uvm_field_int(writable_a, UVM_DEFAULT)
    `uvm_field_int(readonly_b, UVM_DEFAULT | UVM_READONLY)
  `uvm_object_utils_end
  function new(string name = "cfg_obj");
    super.new(name);
  endfunction
endclass

module top;
  initial begin
    automatic cfg_obj c = cfg_obj::type_id::create("c");
    automatic uvm_field_op op = uvm_field_op::m_get_available_op();
    automatic uvm_queue#(uvm_acs_name_struct) names = new("names");
    automatic uvm_resource_pool rp = uvm_resource_pool::get();
    automatic uvm_resource_types::rsrc_q_t rq;
    automatic uvm_acs_name_struct item;
    op.set(UVM_CHECK_FIELDS, null, names);
    c.do_execute_op(op);
    op.m_recycle();
    if (names.size() == 1) begin
      item = names.pop_front();
    end
    uvm_config_db#(int)::set(null, "top.c", "writable_a", 77);
    rq = rp.lookup_name("top.c", "writable_a", null, 0);
    uvm_resource_pool::sort_by_precedence(rq);
    $display("CHK:uvm2020_cfg=%s:%0d", item.name, (rq != null) ? rq.size() : -1);
  end
endmodule
)sv";

  const std::string out =
      RunUvmTestWithSubdir(kSrc, "uvm2020_field_check_sort.sv", "uvm2020", {"UVM_NO_RELNOTES"});
  EXPECT_NE(out.find("CHK:uvm2020_cfg=writable_a:1"), std::string::npos) << out;
  EXPECT_EQ(out.find("UVM_WARNING"), std::string::npos) << out;
  EXPECT_EQ(out.find("UVM_ERROR"), std::string::npos) << out;
}

TEST(SvppUvmConformanceFixesTest, NestedBoundedQueueEnforcesCapacityAcrossFixedDynAndAssoc) {
  constexpr const char* kSrc = R"sv(
module top;
  longint fixed_q[0:2][$:1];
  longint dyn_q[][$:1];
  longint assoc_q[int][$:1];
  initial begin
    dyn_q = new[3];
    fixed_q[0].push_back(1);
    fixed_q[0].push_back(2);
    fixed_q[0].push_back(3);
    fixed_q[0].push_front(4);
    dyn_q[0].push_back(1);
    dyn_q[0].push_back(2);
    dyn_q[0].push_back(3);
    dyn_q[0].push_front(4);
    assoc_q[0].push_back(1);
    assoc_q[0].push_back(2);
    assoc_q[0].push_back(3);
    assoc_q[0].push_front(4);
    $display("CHK:bounded=%0d:%0d:%0d:%0d:%0d:%0d",
             fixed_q[0].size(), fixed_q[0][1],
             dyn_q[0].size(), dyn_q[0][1],
             assoc_q[0].size(), assoc_q[0][1]);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("nested_bounded_queue.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:bounded=2:1:2:1:2:1"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, FixedArrayOfStringQueuesPreservesValues) {
  constexpr const char* kSrc = R"sv(
module top;
  string fixed_sq[0:2][$];
  string assoc_sq[int][$];
  initial begin
    fixed_sq[0].push_back("blue");
    fixed_sq[2].push_back("red");
    assoc_sq[5].push_back("green");
    $display("CHK:sq=%0s:%0s:%0s", fixed_sq[0][0], fixed_sq[2].pop_front(), assoc_sq[5][0]);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("fixed_string_queues.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:sq=blue:red:green"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, MultiDimForeachOnRawAndTypedefAssocAndNestedQueues) {
  constexpr const char* kSrc = R"sv(
typedef longint unit_q_t[$];
package p_fe;
  typedef longint pkg_q_t[$];
endpackage

module top;
  typedef longint mod_q_t[$];
  longint raw_aa[int][$];
  mod_q_t mod_aa[int];
  unit_q_t unit_aa[int];
  p_fe::pkg_q_t pkg_aa[int];
  longint fixed_q[0:1][$];
  longint s_raw, s_mod, s_unit, s_pkg, s_fix;
  initial begin
    raw_aa[23].push_back(21); raw_aa[23].push_back(22); raw_aa[17].push_back(11);
    mod_aa[23].push_back(21); mod_aa[23].push_back(22); mod_aa[17].push_back(11);
    unit_aa[23].push_back(21); unit_aa[23].push_back(22); unit_aa[17].push_back(11);
    pkg_aa[23].push_back(21); pkg_aa[23].push_back(22); pkg_aa[17].push_back(11);
    fixed_q[0].push_back(5); fixed_q[1].push_back(7); fixed_q[1].push_back(9);
    foreach (raw_aa[i, j]) s_raw += raw_aa[i][j];
    foreach (mod_aa[i, j]) s_mod += mod_aa[i][j];
    foreach (unit_aa[i, j]) s_unit += unit_aa[i][j];
    foreach (pkg_aa[i, j]) s_pkg += pkg_aa[i][j];
    foreach (fixed_q[i, j]) s_fix += fixed_q[i][j];
    $display("CHK:fe=%0d:%0d:%0d:%0d:%0d", s_raw, s_mod, s_unit, s_pkg, s_fix);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("multidim_foreach_nested.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:fe=54:54:54:54:21"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, StaticClassAndPackageEnumNameMethod) {
  constexpr const char* kSrc = R"sv(
package modes_pkg;
  typedef enum {ALL_ACTIVE, ONE_ACTIVE, ANY_ACTIVE, NO_MODE} mode_t;
  mode_t pkg_mode = ONE_ACTIVE;
endpackage

package mon_pkg;
  import modes_pkg::*;
  class monitor_c;
    static protected mode_t m_mode = ANY_ACTIVE;
    extern static task check_mode();
  endclass
  task monitor_c::check_mode();
    mode_t copy;
    string label;
    copy = m_mode;
    label = m_mode.name();
    $display("CHK:enum=%0d:%s:%s:%s:%s", copy, copy.name(), m_mode.name(), label, pkg_mode.name());
  endtask
endpackage

module top;
  import mon_pkg::*;
  initial begin
    monitor_c::check_mode();
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("static_enum_name.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:enum=2:ANY_ACTIVE:ANY_ACTIVE:ANY_ACTIVE:ONE_ACTIVE"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, UnknownIndexIgnoredForDynArrayAssocArrayAndString) {
  constexpr const char* kSrc = R"sv(
module top;
  int da[];
  int aa[int];
  string s;
  logic [3:0] xidx;
  int rd_da, rd_aa;
  byte rd_ch;
  initial begin
    da = new[2];
    da[0] = 11;
    da[1] = 22;
    aa[0] = 33;
    s = "AB";
    xidx = 4'b00x0;
    da[xidx] = 99;
    aa[xidx] = 88;
    rd_da = da[xidx];
    rd_aa = aa[xidx];
    rd_ch = s[xidx];
    $display("CHK:xidx=%0d:%0d:%0d:%0d:%0d", da[0], aa[0], rd_da, rd_aa, rd_ch);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("unknown_index_safety.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:xidx=11:33:0:0:0"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ConstEvalAndRuntimeArrayPatternHardening) {
  constexpr const char* kSrc = R"sv(
package pat_hard_pkg;
  localparam int SZW = 9;
  typedef enum int {
    M_A = 0,
    M_B = 1,
    M_C = 2,
    M_D = 3
  } mode_e;

  typedef struct packed {
    logic       vld;
    logic [3:0] id;
  } cmd_t;

  function automatic int first_valid_id(input cmd_t [3:0] q);
    for (int i = 0; i < 4; i = i + 1) begin
      if (q[i].vld) begin
        return int'(q[i].id);
      end
    end
    return -1;
  endfunction

  function automatic logic [3:0][7:0] make_masks(input int base);
    for (int g = 0; g < 4; g = g + 1) begin
      make_masks[g] = 8'(base + g * 16);
    end
    make_masks[2][3:0] = 4'hA;
  endfunction

  localparam logic [SZW-1:0] CONST_REP [0:3] = '{
    {SZW{1'b1}}, {SZW{1'b0}}, {SZW{1'b1}}, {SZW{1'b0}}
  };
  localparam cmd_t [3:0] CONST_Q = '{
    '{vld: 1'b1, id: 4'd13},
    '{vld: 1'b1, id: 4'd7},
    '{vld: 1'b0, id: 4'd5},
    '{vld: 1'b0, id: 4'd2}
  };
  localparam int CONST_VLD = first_valid_id(CONST_Q);
  localparam logic [3:0][7:0] CONST_MASKS = make_masks(1);
  localparam int CONST_LUT [0:3] = '{ M_A: 10, M_C: 30, default: 99 };
  localparam logic [7:0] A2 [0:1] = '{8'h11, 8'h22};
  localparam logic [7:0] B2 [0:1] = '{8'h33, 8'h44};
  localparam logic [7:0] AB [0:3] = {A2, B2};
endpackage

module top;
  import pat_hard_pkg::*;
  logic [SZW-1:0] rt_rep [0:3] = '{ {SZW{1'b1}}, {SZW{1'b0}}, {SZW{1'b1}}, {SZW{1'b0}} };
  int rt_lut [0:3] = '{ M_B: 25, pat_hard_pkg::M_D: 45, default: 7 };
  initial begin
    #1;
    $display("CHK:const=%0h:%0d:%0h:%0d:%0d:%0h:%0h",
             CONST_REP[0], CONST_VLD, CONST_MASKS[2],
             CONST_LUT[M_A], CONST_LUT[M_B], AB[0], AB[3]);
    $display("CHK:rt=%0h:%0h:%0d:%0d:%0d:%0d",
             rt_rep[0], rt_rep[1], rt_lut[0], rt_lut[1], rt_lut[2], rt_lut[3]);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("const_and_rt_pattern.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:const=1ff:7:2a:10:99:11:44"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CHK:rt=1ff:0:7:25:7:45"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, CompatImplicitStaticInitAndNonLvalueInoutFallback) {
  constexpr const char* kSrc = R"sv(
module leaf(inout wire io, output logic seen);
  assign seen = io;
endmodule

module sub(inout wire io, output logic seen);
  leaf u_leaf(.io(io), .seen(seen));
endmodule

module top;
  logic clk = 1'b0;
  logic s1, s2;
  sub u_sub(.io(~clk), .seen(s1));
  leaf u_const(.io(1'b1), .seen(s2));

  task automatic check_all();
    int count = 5;
    $display("CHK:cnt=%0d", count);
  endtask

  initial begin
    int implicit_static_v = 11;
    #1;
    $display("CHK:io0=%0b:%0b:%0d", s1, s2, implicit_static_v);
    clk = 1'b1;
    #1;
    $display("CHK:io1=%0b:%0b", s1, s2);
    check_all();
    $finish;
  end
endmodule
)sv";
  svpp::frontend::CompileOptions copts;
  copts.vcs_compat_ops = true;
  auto comp =
      svpp::frontend::CompileStringWithDiagnostics("compat_nonlvalue_inout.sv", kSrc, copts);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:io0=1:1:11"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CHK:io1=0:1"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CHK:cnt=5"), std::string::npos) << res->stdout_text;

  // Genuine out-of-range slice on an inout port must still be rejected.
  constexpr const char* kOobSrc = R"sv(
module child(inout wire [1:0] p);
endmodule
module top;
  wire [3:0] bus;
  child u(.p(bus[9:8]));
endmodule
)sv";
  auto oob_comp = svpp::frontend::CompileStringWithDiagnostics("oob_inout.sv", kOobSrc, copts);
  EXPECT_FALSE(oob_comp.Ok());
}

TEST(SvppUvmConformanceFixesTest, ProceduralAssignDeassignOnTaskLocalVariable) {
  constexpr const char* kSrc = R"sv(
module top;
  task automatic run_local(output int out_v);
    int lv;
    lv = 3;
    assign lv = 19;
    out_v = lv;
    deassign lv;
    lv = lv + 1;
    out_v = out_v * 100 + lv;
  endtask

  int res_v;
  initial begin
    run_local(res_v);
    $display("CHK:local_assign=%0d", res_v);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("proc_assign_local.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:local_assign=1920"), std::string::npos) << res->stdout_text;

  // `force` on a local variable must still be rejected.
  constexpr const char* kForceLocalSrc = R"sv(
module top;
  task automatic bad_force();
    int lv;
    force lv = 1;
  endtask
  initial bad_force();
endmodule
)sv";
  auto bad_comp =
      svpp::frontend::CompileStringWithDiagnostics("force_local_err.sv", kForceLocalSrc);
  EXPECT_FALSE(bad_comp.Ok());
}

TEST(SvppUvmConformanceFixesTest, DefaultArgLoweredInCalleePackageScope) {
  constexpr const char* kSrc = R"sv(
package def_callee_pkg;
  localparam int K_BASE = 40;
  int pkg_bias = 7;
  function int compute(int a = K_BASE, int b = pkg_bias);
    return a + b;
  endfunction
endpackage

package def_caller_pkg;
  // Does NOT import def_callee_pkg; shadows names locally to verify callee-scope binding.
  localparam int K_BASE = 999;
  int pkg_bias = 888;
  function automatic int call_both();
    int r1 = def_callee_pkg::compute();
    int r2 = def_callee_pkg::compute(.b(5));
    int r3 = def_callee_pkg::compute(10);
    return r1 * 10000 + r2 * 100 + r3;
  endfunction
endpackage

module top;
  initial begin
    automatic int v = def_caller_pkg::call_both();
    automatic int v2;
    def_callee_pkg::pkg_bias = 2;
    v2 = def_callee_pkg::compute();
    $display("CHK:defarg=%0d:%0d", v, v2);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("default_arg_callee_scope.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  // r1=47, r2=45, r3=17 -> 474517; after pkg_bias=2 -> v2=42.
  EXPECT_NE(res->stdout_text.find("CHK:defarg=474517:42"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, LocalTypedefEnumLiteralsAndNestedBlockShadowing) {
  constexpr const char* kSrc = R"sv(
module top;
  function automatic int sub_enum_fn();
    localparam int BASE = 10;
    typedef enum int { K0 = BASE, K1 = BASE + 15 } e_t;
    e_t v = K1;
    enum int { A0 = 3, A1 = 4 } a = A1;
    return int'(v) + int'(a);
  endfunction

  initial begin
    typedef enum int { K0 = 100, K1 = 200 } outer_e_t;
    automatic outer_e_t ov = K1;
    automatic int inner_v = 0;
    begin
      typedef enum int { K0 = 1, K1 = 2 } inner_e_t;
      automatic inner_e_t iv = K1;
      inner_v = int'(iv) * 10 + int'(K0);
    end
    $display("CHK:local_enum=%0d:%0d:%0d:%0d", sub_enum_fn(), int'(ov), inner_v, int'(K0));
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("local_typedef_enum.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:local_enum=29:200:21:100"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, BareParamClassMemberWithAllDefaultsAndMissingDefaultError) {
  constexpr const char* kSrc = R"sv(
class RegProxy #(type T = int);
  static function T make_val(int x);
    return T'(x + 1);
  endfunction
endclass

class ParamItem #(int W = 8, type U = int);
  localparam int N = W * 2;
  typedef RegProxy#(U) type_id;
  static int cnt = 3;
  static int q[$] = '{10, 20};
endclass

module top;
  localparam int LP_N = ParamItem::N;
  initial begin
    automatic int made = ParamItem::type_id::make_val(40);
    ParamItem::cnt = ParamItem::cnt + 4;
    ParamItem#(8, int)::cnt = ParamItem#(8, int)::cnt + 10;
    $display("CHK:pcls=%0d:%0d:%0d:%0d:%0d",
             LP_N, made, ParamItem::cnt, ParamItem#(8, int)::cnt, ParamItem::q.size());
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("bare_param_class_defaults.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:pcls=16:41:17:17:2"), std::string::npos) << res->stdout_text;

  // Missing default on any non-localparam parameter must still fail with explicit specialization.
  constexpr const char* kNegSrc = R"sv(
class MissingDef #(int W, int H = 4);
  localparam int N = W + H;
  static int cnt = 0;
endclass
module top;
  localparam int X = MissingDef::N;
endmodule
)sv";
  auto neg_comp =
      svpp::frontend::CompileStringWithDiagnostics("bare_param_missing_def.sv", kNegSrc);
  EXPECT_FALSE(neg_comp.Ok());
  EXPECT_NE(FormatErrors(neg_comp).find("explicit specialization"), std::string::npos)
      << FormatErrors(neg_comp);
}

TEST(SvppUvmConformanceFixesTest, StreamingOperatorTypedefsAndDynamicHvlTargets) {
  constexpr const char* kSrc = R"sv(
typedef logic [3:0] unit_nib_t;

package stream_td_pkg;
  typedef logic [7:0] pkg_byte_t;
  byte unsigned pkg_q[$];
  function automatic logic [15:0] rev_pkg_bytes(logic [15:0] v);
    localparam int SL = 8;
    logic [15:0] a = {<< pkg_byte_t{v}};
    logic [15:0] b = {<< SL{v}};
    return (a == b) ? a : 16'hFFFF;
  endfunction
  function automatic logic [15:0] pack_pkg_q();
    pkg_q = '{8'h12, 8'h34};
    return {>>{pkg_q}};
  endfunction
endpackage

module top;
  import stream_td_pkg::*;
  byte unsigned shad[$];

  function automatic logic [15:0] test_shadowed_local();
    logic [15:0] shad;
    shad = 16'hBEEF;
    return {<< 8{shad}};
  endfunction

  function automatic logic [15:0] test_static_and_local();
    static byte unsigned sq[$];
    byte unsigned lq[$];
    byte unsigned da[];
    logic [15:0] r_sq, r_lq, r_da;
    sq = '{8'hAB, 8'hCD};
    lq = '{8'h11, 8'h22};
    da = '{8'h55, 8'h66};
    r_sq = {>>{sq}};
    r_lq = {>>{lq}};
    r_da = {>>{da}};
    {>>{lq}} = 16'h7788;
    {>>{sq}} = 16'h99AA;
    return (r_sq == 16'hABCD && r_lq == 16'h1122 && r_da == 16'h5566 &&
            lq.size() == 2 && lq[0] == 8'h77 && lq[1] == 8'h88 &&
            sq.size() == 2 && sq[0] == 8'h99 && sq[1] == 8'hAA) ? 16'h0001 : 16'h0000;
  endfunction

  initial begin
    automatic logic [15:0] p_rev = rev_pkg_bytes(16'hA1B2);
    automatic logic [15:0] q_rev = {<< stream_td_pkg::pkg_byte_t{16'hA1B2}};
    automatic logic [15:0] u_rev = {<< unit_nib_t{16'h1234}};
    automatic logic [15:0] pq_val = pack_pkg_q();
    automatic logic [15:0] sh_val = test_shadowed_local();
    automatic string s;
    automatic string s_rev;
    automatic byte unsigned bs[$];
    automatic byte unsigned bs2[$];
    automatic logic [39:0] w_pad;
    {>>{s}} = 32'h4142_4344;
    s_rev = {<< byte{s}};
    {>>{bs}} = s;
    bs2 = {>>{s}};
    w_pad = {>>{s}};
    $display("CHK:stream=%04h:%04h:%04h:%04h:%04h:%0d:%s:%s:%0d:%02h:%02h:%0d:%02h:%02h:%010h",
             p_rev, q_rev, u_rev, pq_val, sh_val, test_static_and_local(),
             s, s_rev, bs.size(), bs[0], bs[3], bs2.size(), bs2[0], bs2[3], w_pad);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("stream_typedef_hvl.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find(
                "CHK:stream=b2a1:b2a1:4321:1234:efbe:1:ABCD:DCBA:4:41:44:4:41:44:4142434400"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, StringKeyedAssocArrayLiterals) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef int smap_t[string];
  localparam string K_MODE = "mode";

  class Holder;
    int cfg[string];
    int nested[int][string];
    function void init();
      cfg = '{"access": 10, K_MODE: 20, default: 99};
      nested[0] = '{"x": 7, "y": 8, default: 3};
    endfunction
  endclass

  int mod_map[string];
  smap_t mod_nested[int];

  initial begin
    automatic int loc_map[string] = '{"access": 1, "mode": 2, default: 9};
    automatic string str_map[string] = '{"a": "alpha", default: "none"};
    automatic Holder h = new();
    mod_map = '{"rw": 4, "ro": 5, default: 6};
    mod_nested[1] = '{"k": 77, default: 11};
    h.init();
    $display("CHK:saa=%0d:%0d:%0d:%0d:%0d:%0d:%s:%s:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%0d",
             loc_map["access"], loc_map["mode"], loc_map["missing"],
             loc_map.num(), loc_map.exists("access"), loc_map.exists("missing"),
             str_map["a"], str_map["z"],
             mod_map["rw"], mod_map["other"],
             mod_nested[1]["k"], mod_nested[1]["other"],
             h.cfg["access"], h.cfg["mode"], h.cfg["other"],
             h.nested[0]["x"] + h.nested[0]["other"]);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("string_assoc_lit.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:saa=1:2:9:2:1:0:alpha:none:4:6:77:11:10:20:99:10"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, PackedArrayOfPackedStructsAssignPattern) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } pair_t;

  initial begin
    automatic pair_t [1:0] pos = '{'{4'h1, 4'h2}, '{4'h3, 4'h4}};
    automatic pair_t [1:0] rep = '{2{'{4'hA, 4'h5}}};
    automatic pair_t [1:0] keyed = '{0: '{4'h7, 4'h8}, 1: '{4'h9, 4'hB}};
    automatic pair_t [1:0] def_p = '{default: '{4'hC, 4'hD}};
    automatic pair_t [1:0] def_z = '{default: '0};
    automatic pair_t [0:1] asc = '{0: '{4'hE, 4'hF}, 1: '{4'h5, 4'h6}};
    automatic pair_t [1:0][1:0] mat = '{
      '{'{4'h1, 4'h2}, '{4'h3, 4'h4}},
      '{'{4'h5, 4'h6}, '{4'h7, 4'h8}}
    };
    $display("CHK:pstruct=%04h:%04h:%04h:%04h:%04h:%04h:%08h",
             pos, rep, keyed, def_p, def_z, asc, mat);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("packed_struct_arr_pat.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:pstruct=1234:a5a5:9b78:cdcd:0000:ef56:12345678"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, CrossInterfaceSameFieldNameNoHvlKindCollision) {
  constexpr const char* kSrc = R"sv(
interface scalar_bus_if;
  logic [7:0] data;
  logic [15:0] payload;
endinterface

interface queue_bus_if;
  int data[$];
  string payload;
endinterface

module top;
  scalar_bus_if s_if();
  queue_bus_if q_if();

  virtual scalar_bus_if vs;
  virtual queue_bus_if vq;

  function automatic virtual scalar_bus_if get_vs();
    return vs;
  endfunction

  function automatic virtual queue_bus_if get_vq();
    return vq;
  endfunction

  initial begin
    automatic int bits_s, bits_q, bits_fs, bits_fq;
    automatic int eq_s, neq_s, eq_q, neq_q;
    automatic int sz_call, sz_parenless, popped, q_cat_sz, q_cat_last;
    automatic logic [15:0] packed_cat;
    automatic int q_ext[$];
    automatic int bits_sp, len_qp, sp_eq, qp_eq;

    vs = s_if;
    vq = q_if;

    vs.data = 8'hA5;
    vs.payload = 16'hBEEF;

    vq.data.push_back(11);
    vq.data.push_back(22);
    vq.data.push_back(33);
    vq.payload = "hello";

    bits_s = $bits(vs.data);
    bits_q = $bits(vq.data);
    bits_fs = $bits(get_vs().data);
    bits_fq = $bits(get_vq().data);

    eq_s = (vs.data == 8'hA5);
    neq_s = (vs.data != 8'h5A);
    eq_q = (vq.data == '{11, 22, 33});
    neq_q = (vq.data != '{11, 22});

    sz_call = vq.data.size();
    sz_parenless = vq.data.size;

    packed_cat = {vs.data, 8'h3C};
    q_ext = {vq.data, 44};
    q_cat_sz = q_ext.size();
    q_cat_last = q_ext[3];

    popped = vq.data.pop_front();

    bits_sp = $bits(vs.payload);
    len_qp = vq.payload.len();
    sp_eq = (vs.payload == 16'hBEEF);
    qp_eq = (vq.payload == "hello");

    $display("CHK:vif_col=%0d:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%04h:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%0d:%02h",
             bits_s, bits_q, bits_fs, bits_fq,
             eq_s, neq_s, eq_q, neq_q,
             sz_call, sz_parenless, packed_cat,
             q_cat_sz, q_cat_last, popped, vq.data.size(),
             bits_sp, len_qp, sp_eq, qp_eq, vs.data);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("vif_same_field_collision.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("CHK:vif_col=8:96:8:96:1:1:1:1:3:3:a53c:4:44:11:2:16:5:1:1:a5"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, LazyRuntimeHvlKindParenlessAndHandleComparisons) {
  constexpr const char* kSrc = R"sv(
interface plain_if;
  logic [7:0] sig;
endinterface

module top;
  class Box;
    int id;
    int q[$];
    int aa[string];
    function new(int v);
      id = v;
      q.push_back(v);
      q.push_back(v + 1);
      aa["k"] = v * 2;
    endfunction
    function int is_self(Box other);
      return (this == other);
    endfunction
    function int get_id();
      return id;
    endfunction
  endclass

  plain_if p_if();
  virtual plain_if v_null;
  virtual plain_if v_set;

  initial begin
    automatic Box b1 = new(10);
    automatic Box b2 = new(20);
    automatic Box b_null = null;
    automatic int da[] = new[3];
    automatic int lq[$] = '{1, 2, 3, 4};
    automatic int laa[int];
    automatic string s = "abc";
    automatic int sum_sizes;
    automatic int cmp_mask;

    v_set = p_if;
    v_set.sig = 8'h42;
    laa[1] = 100;
    laa[2] = 200;
    da[0] = 5;

    sum_sizes = lq.size + da.size + laa.num + laa.size + b1.q.size + b1.aa.num + s.len();

    cmp_mask = 0;
    if (b_null == null) cmp_mask |= (1 << 0);
    if (b1 != null) cmp_mask |= (1 << 1);
    if (b1 == b1) cmp_mask |= (1 << 2);
    if (b1 != b2) cmp_mask |= (1 << 3);
    if (b1.is_self(b1) == 1) cmp_mask |= (1 << 4);
    if (b1.is_self(b2) == 0) cmp_mask |= (1 << 5);
    if (v_null == null) cmp_mask |= (1 << 6);
    if (v_set != null) cmp_mask |= (1 << 7);
    if ((lq.size + 1) == 5) cmp_mask |= (1 << 8);
    if (int'(v_set.sig) == 66) cmp_mask |= (1 << 9);
    if (b1.get_id() == 10) cmp_mask |= (1 << 10);
    if (s.toupper() == "ABC") cmp_mask |= (1 << 11);

    $display("CHK:lazy_hvl=%0d:%03x", sum_sizes, cmp_mask);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("lazy_runtime_hvl_kind.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  // sum_sizes = 4 + 3 + 2 + 2 + 2 + 1 + 3 = 17; all 12 bits set = 0xfff.
  EXPECT_NE(res->stdout_text.find("CHK:lazy_hvl=17:fff"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, PhaseHeartbeatReportsFanoutCallsAndStaticEdgeCount) {
  constexpr const char* kSrc = R"sv(
module top;
  logic clk = 1'b0;
  logic [7:0] cnt0 = 8'h00;
  logic [7:0] cnt1 = 8'h00;

  always #5 clk = ~clk;

  always_ff @(posedge clk) cnt0 <= cnt0 + 8'h01;
  always_ff @(posedge clk) cnt1 <= cnt1 + 8'h02;

  initial begin
    repeat (300) @(posedge clk);
    $finish;
  end
endmodule
)sv";

  auto comp = svpp::frontend::CompileStringWithDiagnostics("phase_heartbeat_fanout.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);

  svpp::sim::RunOptions ro;
  ro.profile.phase_profile = true;
  ro.profile.phase_heartbeat_sec = 1e-9;

  testing::internal::CaptureStderr();
  svpp::sim::Kernel kernel(*comp.design, ro);
  auto res = kernel.Run();
  const std::string err_text = testing::internal::GetCapturedStderr();

  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(err_text.find("[svpp phase]"), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("fanout="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find("(calls="), std::string::npos) << err_text;
  EXPECT_NE(err_text.find(",static_edge=2)"), std::string::npos) << err_text;
}

TEST(SvppUvmConformanceFixesTest, TernaryNullHandleKindInferenceClassAndEvent) {
  // 1. `(0 ? obj : null).id` must raise a null-handle dereference error (not silent 0).
  constexpr const char* kClassNullDeref = R"sv(
module top;
  class Item;
    int id = 42;
  endclass
  initial begin
    automatic Item obj = new();
    automatic int v = (0 ? obj : null).id;
    $display("BAD:%0d", v);
    $finish;
  end
endmodule
)sv";
  auto c1 =
      svpp::frontend::CompileStringWithDiagnostics("ternary_null_obj_deref.sv", kClassNullDeref);
  ASSERT_TRUE(c1.Ok() && c1.design.has_value()) << FormatErrors(c1);
  svpp::sim::Kernel k1(*c1.design);
  auto r1 = k1.Run();
  ASSERT_FALSE(r1.has_value());
  EXPECT_EQ(r1.error().code, svpp::ErrorCode::kRuntime);
  EXPECT_NE(r1.error().message.find("null class handle dereference"), std::string::npos)
      << r1.error().message;

  // 2. `(0 ? ev : null).triggered` returns 1-bit 0; `(1 ? ev : null).triggered` tracks trigger.
  constexpr const char* kEventNullTernary = R"sv(
interface data_if;
  logic [7:0] data;
endinterface

module top;
  event ev;
  data_if dif();
  virtual data_if vs;

  initial begin
    automatic logic t_null;
    automatic logic t_live;
    automatic int w_null;
    automatic logic x_vif;
    vs = dif;
    vs.data = 8'h5A;
    -> ev;
    t_null = (0 ? ev : null).triggered;
    t_live = (1 ? ev : null).triggered;
    w_null = $bits((0 ? ev : null).triggered);
    x_vif = ((0 ? vs : null).data === 1'bx);
    $display("CHK:tern_null=%0b:%0b:%0d:%0b", t_null, t_live, w_null, x_vif);
    $finish;
  end
endmodule
)sv";
  auto c2 =
      svpp::frontend::CompileStringWithDiagnostics("ternary_null_event_vif.sv", kEventNullTernary);
  ASSERT_TRUE(c2.Ok() && c2.design.has_value()) << FormatErrors(c2);
  svpp::sim::Kernel k2(*c2.design);
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().message;
  EXPECT_NE(r2->stdout_text.find("CHK:tern_null=0:1:1:1"), std::string::npos) << r2->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, XmrAndVifIndexedPackedStructChains) {
  constexpr const char* kSrc = R"sv(
typedef struct packed {
  logic [7:0] id;
  logic [7:0] flags;
} hdr_t;

typedef struct packed {
  hdr_t hdr;
  logic [15:0] payload;
} pkt_t;

class Distractor;
  int hdr;
  function new();
    hdr = 32'h0BAD_F00D;
  endfunction
endclass

interface pkt_if;
  pkt_t [3:0] arr;
  pkt_t pkt;
endinterface

module sub_m;
  pkt_t pkt_arr[4];
  pkt_t [3:0] pkt_pvec;
  initial begin
    pkt_arr[1] = '{hdr: '{id: 8'h11, flags: 8'h22}, payload: 16'h3344};
    pkt_pvec[2] = '{hdr: '{id: 8'h55, flags: 8'h66}, payload: 16'h7788};
  end
endmodule

module dut_m;
  sub_m sub();
  genvar gi;
  generate
    for (gi = 0; gi < 2; gi = gi + 1) begin : g
      pkt_t pkt_arr[4];
      pkt_t [3:0] pkt_pvec;
      pkt_t pkt;
      initial begin
        pkt_arr[1] = '{hdr: '{id: 8'hA0 + gi, flags: 8'hB0 + gi}, payload: 16'h1000 + gi};
        pkt_pvec[1] = '{hdr: '{id: 8'hC0 + gi, flags: 8'hD0 + gi}, payload: 16'h2000 + gi};
        pkt = '{hdr: '{id: 8'hE0 + gi, flags: 8'hF0 + gi}, payload: 16'h3000 + gi};
      end
    end
  endgenerate
endmodule

class VifAccessor;
  virtual pkt_if vif;

  function logic [7:0] read_arr_id(int idx);
    return vif.arr[idx].hdr.id;
  endfunction

  function logic [7:0] read_pkt_id();
    return vif.pkt.hdr.id;
  endfunction

  function void write_arr_id(int idx, logic [7:0] v);
    vif.arr[idx].hdr.id = v;
  endfunction

  function void write_pkt_flags(logic [7:0] v);
    vif.pkt.hdr.flags = v;
  endfunction
endclass

module top;
  dut_m dut();
  pkt_if u_if();
  virtual pkt_if vif;

  initial begin
    automatic Distractor dist_obj = new();
    automatic VifAccessor acc = new();
    automatic int idx;
    automatic logic [7:0] r_sub_u;
    automatic logic [7:0] r_sub_p;
    automatic logic [7:0] r_gen_u;
    automatic logic [7:0] r_gen_p;
    automatic logic [7:0] r_gen_s;
    automatic logic [7:0] r_vif_c;
    automatic logic [7:0] r_vif_d;
    automatic logic [7:0] r_vif_s;
    automatic logic [15:0] r_gen_slice;
    automatic logic [15:0] r_vif_slice;
    #1;
    vif = u_if;
    acc.vif = u_if;
    u_if.arr[1] = '{hdr: '{id: 8'h41, flags: 8'h42}, payload: 16'h4344};
    u_if.arr[2] = '{hdr: '{id: 8'h51, flags: 8'h52}, payload: 16'h5354};
    u_if.pkt = '{hdr: '{id: 8'h61, flags: 8'h62}, payload: 16'h6364};

    // Reads before writes.
    r_sub_u = dut.sub.pkt_arr[1].hdr.id;
    r_sub_p = dut.sub.pkt_pvec[2].hdr.id;
    r_gen_u = dut.g[0].pkt_arr[1].hdr.id;
    r_gen_p = dut.g[1].pkt_pvec[1].hdr.id;
    r_gen_s = dut.g[1].pkt.hdr.id;
    r_vif_c = vif.arr[1].hdr.id;
    idx = 2;
    r_vif_d = vif.arr[idx].hdr.id;
    r_vif_s = vif.pkt.hdr.id;
    r_gen_slice = dut.g[0].pkt_pvec[1][15:0];
    r_vif_slice = vif.arr[1][15:0];
    $display("RD:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%04x:%04x:%02x:%02x",
             r_sub_u, r_sub_p, r_gen_u, r_gen_p, r_gen_s, r_vif_c, r_vif_d, r_vif_s,
             r_gen_slice, r_vif_slice, acc.read_arr_id(2), acc.read_pkt_id());

    // Writes via XMR, local vif, dynamic vif index, and class-field vif.
    dut.sub.pkt_arr[1].hdr.id = 8'h91;
    dut.sub.pkt_pvec[2].hdr.id = 8'h92;
    dut.g[0].pkt_arr[1].hdr.id = 8'h93;
    dut.g[1].pkt_pvec[1].hdr.id = 8'h94;
    dut.g[1].pkt.hdr.id = 8'h95;
    vif.arr[1].hdr.id = 8'h96;
    vif.arr[idx].hdr.id = 8'h97;
    acc.write_arr_id(idx, 8'h98);
    acc.write_pkt_flags(8'h99);

    $display("WR:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x:%04x:%04x:%0d",
             dut.sub.pkt_arr[1].hdr.id, dut.sub.pkt_pvec[2].hdr.id,
             dut.g[0].pkt_arr[1].hdr.id, dut.g[1].pkt_pvec[1].hdr.id,
             dut.g[1].pkt.hdr.id, u_if.arr[1].hdr.id, u_if.arr[2].hdr.id,
             u_if.pkt.hdr.flags, dut.sub.pkt_arr[1].payload, u_if.arr[1].payload,
             dist_obj.hdr == 32'h0BAD_F00D);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("xmr_vif_indexed_struct.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("RD:11:55:a0:c1:e1:41:51:61:2000:4344:51:61"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("WR:91:92:93:94:95:96:98:99:3344:4344:1"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, ClassContainerElementSignednessWideArithmetic) {
  constexpr const char* kSrc = R"sv(
class MemMap;
  bit [47:0] base[];
  bit [47:0] q[$];
  bit [47:0] aa[int];
  int signed_arr[];
  string s;

  function new();
    base = new[2];
    base[0] = 48'h84ff_0000_0000;
    base[1] = 48'h8000_0000_0001;
    q.push_back(48'h84ff_0000_0000);
    aa[7] = 48'h84ff_0000_0000;
    signed_arr = new[1];
    signed_arr[0] = -5;
    s = "A";
    s[0] = 8'hfe;
  endfunction

  function bit [63:0] calc_da(int i, int n);
    bit [63:0] end_a = base[i] + n * 16 - 1;
    return end_a;
  endfunction

  function bit [63:0] calc_q(int n);
    bit [63:0] end_q = q[0] + n * 16 - 1;
    return end_q;
  endfunction

  function bit [63:0] calc_aa(int n);
    bit [63:0] end_aa = aa[7] + n * 16 - 1;
    return end_aa;
  endfunction

  function bit [63:0] calc_signed_sext();
    bit [63:0] v = signed_arr[0] + 0;
    return v;
  endfunction

  function bit [63:0] calc_signed_plus_unsigned();
    bit [63:0] v = signed_arr[0] + 32'd1;
    return v;
  endfunction

  function bit [63:0] calc_unary_not();
    bit [63:0] v = ~base[0];
    return v;
  endfunction

  function bit [63:0] calc_shift();
    bit [63:0] v = base[0] << 4;
    return v;
  endfunction

  function bit [63:0] calc_ternary(int n);
    bit [63:0] v = (1 ? base[0] : n) + 1;
    return v;
  endfunction

  function bit [31:0] calc_str_byte();
    bit [31:0] v = s[0] + 0;
    return v;
  endfunction
endclass

module top;
  MemMap g_map;
  MemMap maps[];

  function automatic MemMap get_map();
    return g_map;
  endfunction

  initial begin
    automatic MemMap obj = new();
    automatic int n = 4;
    automatic int neg_n = -4;
    automatic bit [63:0] ext_obj;
    automatic bit [63:0] dyn_call;
    automatic bit [63:0] ext_sext;
    automatic bit [63:0] ext_uext;
    automatic bit [63:0] neg_obj;
    automatic bit [63:0] neg_call;
    automatic bit [63:0] neg_idx;
    g_map = obj;
    maps = new[1];
    maps[0] = obj;

    ext_obj = obj.base[0] + n * 16 - 1;
    dyn_call = get_map().base[0] + n * 16 - 1;
    ext_sext = obj.signed_arr[0] + 0;
    ext_uext = obj.signed_arr[0] + 32'd1;
    neg_obj = obj.base[0] + neg_n * 16 - 1;
    neg_call = get_map().base[0] + neg_n * 16 - 1;
    neg_idx = maps[0].base[0] + neg_n * 16 - 1;

    $display("THIS:%016x:%016x:%016x", obj.calc_da(0, 4), obj.calc_q(4), obj.calc_aa(4));
    $display("SIGN:%016x:%016x:%016x:%016x:%016x:%08x",
             obj.calc_signed_sext(), obj.calc_signed_plus_unsigned(),
             obj.calc_unary_not(), obj.calc_shift(), obj.calc_ternary(4), obj.calc_str_byte());
    $display("EXT:%016x:%016x:%016x:%016x", ext_obj, dyn_call, ext_sext, ext_uext);
    $display("NEG:%016x:%016x:%016x", neg_obj, neg_call, neg_idx);
    $finish;
  end
endmodule
)sv";
  auto comp =
      svpp::frontend::CompileStringWithDiagnostics("class_container_elem_signedness.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("THIS:000084ff0000003f:000084ff0000003f:000084ff0000003f"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find(
                "SIGN:fffffffffffffffb:00000000fffffffc:ffff7b00ffffffff:00084ff000000000:"
                "000084ff00000001:000000fe"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find(
                "EXT:000084ff0000003f:000084ff0000003f:fffffffffffffffb:00000000fffffffc"),
            std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("NEG:0000850effffffbf:0000850effffffbf:0000850effffffbf"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, PackedStructArrayContainerAssignPatterns) {
  constexpr const char* kSrc = R"sv(
typedef struct packed {
  logic [7:0] a;
  logic [7:0] b;
} pair_t;

interface pair_if;
  pair_t [1:0] da[];
endinterface

class PairHolder;
  pair_t [1:0] arr[2];
  pair_t [1:0] c_da[];

  function void init_fields();
    arr[0] = '{'{a: 8'h81, b: 8'h82}, '{a: 8'h83, b: 8'h84}};
    c_da = new[1];
    c_da[0] = '{'{a: 8'h91, b: 8'h92}, '{a: 8'h93, b: 8'h94}};
  endfunction
endclass

module top;
  pair_t [1:0] da[];
  pair_t [1:0] q[$];
  pair_t [1:0] p;
  pair_if u_if();

  initial begin
    automatic pair_t [1:0] local_arr[2];
    automatic PairHolder holder = new();

    da = new[2];
    da[0] = '{'{a: 8'h11, b: 8'h22}, '{a: 8'h33, b: 8'h44}};
    da[1][1] = '{a: 8'h51, b: 8'h52};
    da[1][0] = '{a: 8'h53, b: 8'h54};
    da[0][0][0] = 1'b1;

    q.push_back('0);
    q[0] = '{'{a: 8'h61, b: 8'h62}, '{a: 8'h63, b: 8'h64}};

    local_arr[0] = '{'{a: 8'h71, b: 8'h72}, '{a: 8'h73, b: 8'h74}};
    local_arr[1][0] = '{a: 8'h75, b: 8'h76};

    holder.init_fields();
    holder.arr[1] = '{'{a: 8'ha1, b: 8'ha2}, '{a: 8'ha3, b: 8'ha4}};

    u_if.da = new[1];
    u_if.da[0] = '{'{a: 8'hb1, b: 8'hb2}, '{a: 8'hb3, b: 8'hb4}};

    p[1] = '{a: 8'hc1, b: 8'hc2};
    p[1][0] = 1'b1;

    $display("DA:%08x:%08x", da[0], da[1]);
    $display("Q:%08x:LOC:%08x:%04x", q[0], local_arr[0], local_arr[1][0]);
    $display("CLS:%08x:%08x:%08x:IF:%08x:P:%04x",
             holder.arr[0], holder.arr[1], holder.c_da[0], u_if.da[0], p[1]);
    $finish;
  end
endmodule
)sv";
  auto comp =
      svpp::frontend::CompileStringWithDiagnostics("packed_struct_container_assign.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("DA:11223345:51525354"), std::string::npos) << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("Q:61626364:LOC:71727374:7576"), std::string::npos)
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("CLS:81828384:a1a2a3a4:91929394:IF:b1b2b3b4:P:c1c3"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, QueueSizeNotConfusedWithElemClassField) {
  constexpr const char* kSrc = R"sv(
class Txn;
  bit [15:0] size;
  function new(bit [15:0] s = 0);
    size = s;
  endfunction
endclass

class TxnHolder;
  Txn q[$];
endclass

module top;
  Txn q[$];

  initial begin
    automatic Txn t0 = new(16'd10);
    automatic Txn t1 = new(16'd20);
    automatic Txn t2 = new(16'd30);
    automatic Txn t3 = new(16'd40);
    automatic Txn lq[$];
    automatic TxnHolder h = new();
    automatic bit sig_empty_lt0 = ((q.size - 1) < 0);
    automatic bit loc_empty_lt0 = ((lq.size - 1) < 0);
    automatic bit fld_empty_lt0 = ((h.q.size - 1) < 0);
    automatic bit sig_nonempty_lt0;
    automatic bit loc_nonempty_lt0;
    automatic bit fld_nonempty_lt0;

    q.push_back(t0);
    lq.push_back(t1);
    h.q.push_back(t2);
    sig_nonempty_lt0 = ((q.size - 1) < 0);
    loc_nonempty_lt0 = ((lq.size - 1) < 0);
    fld_nonempty_lt0 = ((h.q.size - 1) < 0);

    $display("QSIZE:%0d:%0d:%0d:%0d:%0d:%0d:%0d",
             sig_empty_lt0, loc_empty_lt0, fld_empty_lt0,
             sig_nonempty_lt0, loc_nonempty_lt0, fld_nonempty_lt0, t3.size);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("queue_size_elem_field_guard.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);
  svpp::sim::Kernel kernel(*comp.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("QSIZE:1:1:1:0:0:0:40"), std::string::npos) << res->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, RegisterEnumTypeDistinctSameNamedEnumsAndLazyArrayCheckpoint) {
  constexpr const char* kSrc = R"sv(
package pkg_alpha;
  typedef enum logic [7:0] {
    ST_IDLE = 8'd0,
    ST_RUN  = 8'd1
  } state_e;
endpackage

package pkg_beta;
  typedef enum logic [7:0] {
    ST_ZERO = 8'd0,
    ST_DONE = 8'd1
  } state_e;
endpackage

module sub_one;
  typedef enum logic [3:0] { M_OFF = 4'd0, M_ON = 4'd1 } mode_e;
  mode_e m;
  initial begin
    m = M_ON;
    #10;
    $display("SUB1:%s", m.name());
  end
endmodule

module sub_two;
  typedef enum logic [3:0] { M_LOW = 4'd0, M_HIGH = 4'd1 } mode_e;
  mode_e m;
  initial begin
    m = M_HIGH;
    #10;
    $display("SUB2:%s", m.name());
  end
endmodule

module top;
  pkg_alpha::state_e sa;
  pkg_beta::state_e  sb;
  sub_one u1();
  sub_two u2();

  logic [31:0] hot_mem  [0:4095];
  logic [31:0] cold_mem [0:4095];
  wire [7:0]   sig_f;
  assign sig_f = 8'h12;

  initial begin
    sa = pkg_alpha::ST_RUN;
    sb = pkg_beta::ST_DONE;
    hot_mem[17] = 32'hCAFE_1234;
    #5;
    force sig_f = 8'hA5;
    #5;
    hot_mem[3000] = 32'hBEEF_5678;
    $display("ENUM:%s:%s", sa.name(), sb.name());
    $display("MEM:%h:%h:%b:%h", hot_mem[17], hot_mem[3000], (cold_mem[500] === 32'hx), sig_f);
    release sig_f;
    #1;
    $display("REL:%h", sig_f);
    $finish;
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("enum_cache_lazy_ckpt.sv", kSrc);
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatErrors(comp);

  const std::filesystem::path ckpt_path =
      std::filesystem::temp_directory_path() / "svpp_lazy_enum_ckpt_test.svck";
  std::error_code ec;
  std::filesystem::remove(ckpt_path, ec);

  // Run first half, save checkpoint (with active force + partially written lazy array + untouched
  // lazy array), restore into a fresh Kernel, and run to completion.
  svpp::sim::Kernel k1(*comp.design);
  auto r1 = k1.RunUntil(7);
  ASSERT_TRUE(r1.has_value()) << r1.error().message;
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());

  svpp::sim::Kernel k2(*comp.design);
  auto load_st = k2.LoadCheckpoint(ckpt_path);
  ASSERT_TRUE(load_st.has_value()) << load_st.error().message;
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().message;
  std::filesystem::remove(ckpt_path, ec);

  EXPECT_NE(r2->stdout_text.find("ENUM:ST_RUN:ST_DONE"), std::string::npos) << r2->stdout_text;
  EXPECT_NE(r2->stdout_text.find("SUB1:M_ON"), std::string::npos) << r2->stdout_text;
  EXPECT_NE(r2->stdout_text.find("SUB2:M_HIGH"), std::string::npos) << r2->stdout_text;
  EXPECT_NE(r2->stdout_text.find("MEM:cafe1234:beef5678:1:a5"), std::string::npos)
      << r2->stdout_text;
  EXPECT_NE(r2->stdout_text.find("REL:12"), std::string::npos) << r2->stdout_text;
}

TEST(SvppUvmConformanceFixesTest, PortFeedthroughCollapsingInputOutputAndIsolation) {
  // (a) Multi-level input/output collapsing: preserves FindSignal, XMR, VCD aliases, and values
  // while eliminating intermediate child port SimSignals and kContinuousAssign processes.
  const std::string kMultiLevelSv = R"sv(
module leaf(
  input  logic [7:0] d_in,
  output logic [7:0] d_out
);
  assign d_out = d_in + 8'h10;
endmodule

module mid(
  input  logic [7:0] d_in,
  output logic [7:0] d_out
);
  leaf u_leaf(.d_in(d_in), .d_out(d_out));
endmodule

module top;
  logic [7:0] root_in = 8'h21;
  logic [7:0] root_out;

  mid u_mid(.d_in(root_in), .d_out(root_out));

  initial begin
    #5;
    $display("T5:out=%h:xmr_in=%h:xmr_out=%h", root_out, top.u_mid.u_leaf.d_in,
             top.u_mid.u_leaf.d_out);
    root_in = 8'h45;
    #5;
    $display("T10:out=%h:xmr_in=%h:xmr_out=%h", root_out, top.u_mid.u_leaf.d_in,
             top.u_mid.u_leaf.d_out);
    $finish;
  end
endmodule
)sv";

  auto collapsed_comp =
      svpp::frontend::CompileStringWithDiagnostics("port_collapse_a.sv", kMultiLevelSv);
  ASSERT_TRUE(collapsed_comp.Ok() && collapsed_comp.design.has_value())
      << FormatErrors(collapsed_comp);

  svpp::frontend::CompileOptions preserved_opts;
  preserved_opts.preserve_port_signals = true;
  auto preserved_comp = svpp::frontend::CompileStringWithDiagnostics("port_collapse_a_preserved.sv",
                                                                     kMultiLevelSv, preserved_opts);
  ASSERT_TRUE(preserved_comp.Ok() && preserved_comp.design.has_value())
      << FormatErrors(preserved_comp);

  const auto& d_col = *collapsed_comp.design;
  const auto& d_pre = *preserved_comp.design;

  // All 4 child ports (u_mid.d_in, u_mid.d_out, u_leaf.d_in, u_leaf.d_out) collapsed!
  EXPECT_EQ(d_col.signal_aliases.size(), 4u);
  EXPECT_EQ(d_col.signals.size() + 4u, d_pre.signals.size());

  auto count_cont = [](const svpp::ir::SimDesign& d) {
    size_t n = 0;
    for (const auto& p : d.processes) {
      if (p.kind == svpp::ir::SimProcessKind::kContinuousAssign) {
        ++n;
      }
    }
    return n;
  };
  // Only leaf's `assign d_out = d_in + 8'h10;` remains (4 port-copy assigns eliminated).
  EXPECT_EQ(count_cont(d_col), 1u);
  EXPECT_EQ(count_cont(d_pre), 5u);

  // FindSignal resolves all collapsed hierarchical paths to their canonical root SignalIds.
  const auto s_root_in = d_col.FindSignal("top.root_in");
  const auto s_root_out = d_col.FindSignal("top.root_out");
  ASSERT_TRUE(s_root_in.has_value());
  ASSERT_TRUE(s_root_out.has_value());
  EXPECT_EQ(d_col.FindSignal("top.u_mid.d_in"), s_root_in);
  EXPECT_EQ(d_col.FindSignal("top.u_mid.u_leaf.d_in"), s_root_in);
  EXPECT_EQ(d_col.FindSignal("top.u_mid.d_out"), s_root_out);
  EXPECT_EQ(d_col.FindSignal("top.u_mid.u_leaf.d_out"), s_root_out);

  // VCD emits native `$var` aliases sharing the target's VCD ID with zero extra runtime writes.
  const auto vcd_path = std::filesystem::temp_directory_path() / "svpp_port_collapse_test.vcd";
  {
    svpp::sim::VcdWriter vcd;
    ASSERT_TRUE(vcd.Open(vcd_path, d_col).has_value());
    svpp::sim::Kernel k_col(d_col);
    auto r_col = k_col.Run();
    ASSERT_TRUE(r_col.has_value()) << r_col.error().message;
    svpp::sim::Kernel k_pre(d_pre);
    auto r_pre = k_pre.Run();
    ASSERT_TRUE(r_pre.has_value()) << r_pre.error().message;
    EXPECT_EQ(r_col->stdout_text, r_pre->stdout_text);
    EXPECT_NE(r_col->stdout_text.find("T5:out=31:xmr_in=21:xmr_out=31"), std::string::npos)
        << r_col->stdout_text;
    EXPECT_NE(r_col->stdout_text.find("T10:out=55:xmr_in=45:xmr_out=55"), std::string::npos)
        << r_col->stdout_text;
    vcd.Close();
  }
  {
    std::ifstream ifs(vcd_path);
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string vcd_text = ss.str();
    EXPECT_NE(vcd_text.find("$scope module u_mid $end"), std::string::npos) << vcd_text;
    EXPECT_NE(vcd_text.find("$scope module u_leaf $end"), std::string::npos) << vcd_text;
    EXPECT_NE(vcd_text.find("d_in $end"), std::string::npos) << vcd_text;
    EXPECT_NE(vcd_text.find("d_out $end"), std::string::npos) << vcd_text;
  }
  std::error_code ec;
  std::filesystem::remove(vcd_path, ec);

  // (b) `force top.u_a.in_p = 8'hFF` must NOT corrupt parent `top.shared_in` or sibling `u_b.in_p`.
  const std::string kForceIsoSv = R"sv(
module sink_mod(
  input  logic [7:0] in_p,
  output logic [7:0] out_p
);
  assign out_p = in_p;
endmodule

module top;
  logic [7:0] shared_in = 8'h12;
  logic [7:0] out_a;
  logic [7:0] out_b;

  sink_mod u_a(.in_p(shared_in), .out_p(out_a));
  sink_mod u_b(.in_p(shared_in), .out_p(out_b));

  initial begin
    #5;
    $display("PRE:p=%h:a=%h:b=%h", shared_in, out_a, out_b);
    force top.u_a.in_p = 8'hFF;
    #5;
    $display("FORCED:p=%h:a=%h:b=%h", shared_in, out_a, out_b);
    shared_in = 8'h34;
    #5;
    $display("CHANGED:p=%h:a=%h:b=%h", shared_in, out_a, out_b);
    release top.u_a.in_p;
    #5;
    $display("RELEASED:p=%h:a=%h:b=%h", shared_in, out_a, out_b);
    $finish;
  end
endmodule
)sv";

  auto force_comp =
      svpp::frontend::CompileStringWithDiagnostics("port_collapse_force.sv", kForceIsoSv);
  ASSERT_TRUE(force_comp.Ok() && force_comp.design.has_value()) << FormatErrors(force_comp);
  EXPECT_FALSE(force_comp.design->FindSignalAlias("top.u_a.in_p").has_value());
  EXPECT_FALSE(force_comp.design->FindSignalAlias("top.u_b.in_p").has_value());
  {
    svpp::sim::Kernel kf(*force_comp.design);
    auto rf = kf.Run();
    ASSERT_TRUE(rf.has_value()) << rf.error().message;
    EXPECT_NE(rf->stdout_text.find("PRE:p=12:a=12:b=12"), std::string::npos) << rf->stdout_text;
    EXPECT_NE(rf->stdout_text.find("FORCED:p=12:a=ff:b=12"), std::string::npos) << rf->stdout_text;
    EXPECT_NE(rf->stdout_text.find("CHANGED:p=34:a=ff:b=34"), std::string::npos) << rf->stdout_text;
    EXPECT_NE(rf->stdout_text.find("RELEASED:p=34:a=34:b=34"), std::string::npos)
        << rf->stdout_text;
  }

  // (c) Width mismatch, 2-state vs 4-state mismatch, signedness mismatch, and multi-driver
  // parent outputs MUST NOT collapse.
  const std::string kNoCollapseSv = R"sv(
module m_width(input logic [3:0] w_in, output logic [3:0] w_out);
  assign w_out = w_in;
endmodule

module m_2state(input bit [7:0] b_in, output bit [7:0] b_out);
  assign b_out = b_in;
endmodule

module m_signed(input logic signed [7:0] s_in, output logic signed [7:0] s_out);
  assign s_out = s_in;
endmodule

module m_drv(input logic en, input logic [7:0] val, output wire [7:0] y);
  assign y = en ? val : 8'hzz;
endmodule

module top;
  logic [7:0] wide_in = 8'hA5;
  logic [7:0] wide_out;
  logic [7:0] four_state_in = 8'hXX;
  logic [7:0] four_state_out;
  logic [7:0] unsigned_in = 8'hFE;
  logic [7:0] unsigned_out;
  logic en1 = 1'b1;
  logic en2 = 1'b0;
  logic [7:0] v1 = 8'h5A;
  logic [7:0] v2 = 8'hC3;
  wire  [7:0] shared_out;

  m_width  u_w(.w_in(wide_in), .w_out(wide_out));
  m_2state u_2(.b_in(four_state_in), .b_out(four_state_out));
  m_signed u_s(.s_in(unsigned_in), .s_out(unsigned_out));
  m_drv    u_d1(.en(en1), .val(v1), .y(shared_out));
  m_drv    u_d2(.en(en2), .val(v2), .y(shared_out));

  initial begin
    #5;
    $display("NC:w=%h:b=%h:s=%0d:sh=%h", wide_out, four_state_out, $signed(u_s.s_out), shared_out);
    en1 = 1'b0;
    en2 = 1'b1;
    #5;
    $display("NC2:sh=%h", shared_out);
    $finish;
  end
endmodule
)sv";

  auto nc_comp =
      svpp::frontend::CompileStringWithDiagnostics("port_collapse_guards.sv", kNoCollapseSv);
  ASSERT_TRUE(nc_comp.Ok() && nc_comp.design.has_value()) << FormatErrors(nc_comp);
  const auto& d_nc = *nc_comp.design;
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_w.w_in").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_w.w_out").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_2.b_in").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_2.b_out").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_s.s_in").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_s.s_out").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_d1.y").has_value());
  EXPECT_FALSE(d_nc.FindSignalAlias("top.u_d2.y").has_value());
  {
    svpp::sim::Kernel knc(d_nc);
    auto rnc = knc.Run();
    ASSERT_TRUE(rnc.has_value()) << rnc.error().message;
    EXPECT_NE(rnc->stdout_text.find("NC:w=05:b=00:s=-2:sh=5a"), std::string::npos)
        << rnc->stdout_text;
    EXPECT_NE(rnc->stdout_text.find("NC2:sh=c3"), std::string::npos) << rnc->stdout_text;
  }
}

TEST(SvppUvmConformanceFixes, Wave3BPortCollapseXmrAndDelayGuards) {
  // 1. Hierarchical XMR write to a child input port (`u1.in_p = 8'hFF;`) must block collapsing
  //    so writing `u1.in_p` does not corrupt `shared_in` or sibling `u2.in_p`.
  constexpr std::string_view kXmrSv = R"sv(
module sink(input var logic [7:0] in_p, output logic [7:0] out_p);
  assign out_p = in_p;
endmodule

module top;
  logic [7:0] shared_in = 8'h12;
  logic [7:0] o1, o2;

  sink u1(.in_p(shared_in), .out_p(o1));
  sink u2(.in_p(shared_in), .out_p(o2));

  initial begin
    #1;
    u1.in_p = 8'hFF;
    #1;
    $display("XMR:sh=%h:u1=%h:u2=%h:o1=%h:o2=%h", shared_in, u1.in_p, u2.in_p, o1, o2);
    $finish;
  end
endmodule
)sv";

  auto xmr_comp =
      svpp::frontend::CompileStringWithDiagnostics("wave3b_xmr_port_guard.sv", std::string(kXmrSv));
  ASSERT_TRUE(xmr_comp.Ok() && xmr_comp.design.has_value()) << FormatErrors(xmr_comp);
  EXPECT_FALSE(xmr_comp.design->FindSignalAlias("top.u1.in_p").has_value());
  EXPECT_FALSE(xmr_comp.design->FindSignalAlias("top.u2.in_p").has_value());
  {
    svpp::sim::Kernel kx(*xmr_comp.design);
    auto rx = kx.Run();
    ASSERT_TRUE(rx.has_value()) << rx.error().message;
    EXPECT_NE(rx->stdout_text.find("XMR:sh=12:u1=ff:u2=12:o1=ff:o2=12"), std::string::npos)
        << rx->stdout_text;
  }

  // 2. Comma-separated net delay (`wire #5 a, b;`) and parent net delay (`wire #5 y;`) must
  //    block port collapsing and preserve exact propagation timing.
  constexpr std::string_view kDelaySv = R"sv(
`timescale 1ns/1ns
module dly_in(a, b, ya, yb);
  input a, b;
  wire #5 a, b;
  output wire ya, yb;
  assign ya = a;
  assign yb = b;
endmodule

module dly_out(input wire x, output wire out_p);
  assign out_p = x;
endmodule

module top;
  logic drv_a = 1'b0;
  logic drv_b = 1'b0;
  logic drv_x = 1'b0;
  wire ya, yb;
  wire #5 y;

  dly_in  u_in(.a(drv_a), .b(drv_b), .ya(ya), .yb(yb));
  dly_out u_out(.x(drv_x), .out_p(y));

  initial begin
    #10;
    drv_a = 1'b1;
    drv_b = 1'b1;
    drv_x = 1'b1;
    #2;
    $display("T12:ya=%b:yb=%b:outp=%b:y=%b", ya, yb, u_out.out_p, y);
    #5;
    $display("T17:ya=%b:yb=%b:outp=%b:y=%b", ya, yb, u_out.out_p, y);
    $finish;
  end
endmodule
)sv";

  auto dly_comp = svpp::frontend::CompileStringWithDiagnostics("wave3b_net_delay_guard.sv",
                                                               std::string(kDelaySv));
  ASSERT_TRUE(dly_comp.Ok() && dly_comp.design.has_value()) << FormatErrors(dly_comp);
  EXPECT_FALSE(dly_comp.design->FindSignalAlias("top.u_in.a").has_value());
  EXPECT_FALSE(dly_comp.design->FindSignalAlias("top.u_in.b").has_value());
  EXPECT_FALSE(dly_comp.design->FindSignalAlias("top.u_out.out_p").has_value());
  {
    svpp::sim::Kernel kd(*dly_comp.design);
    auto rd = kd.Run();
    ASSERT_TRUE(rd.has_value()) << rd.error().message;
    EXPECT_NE(rd->stdout_text.find("T12:ya=0:yb=0:outp=1:y=0"), std::string::npos)
        << rd->stdout_text;
    EXPECT_NE(rd->stdout_text.find("T17:ya=1:yb=1:outp=1:y=1"), std::string::npos)
        << rd->stdout_text;
  }
}

}  // namespace
