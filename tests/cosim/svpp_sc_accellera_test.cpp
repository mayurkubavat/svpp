/// @file svpp_sc_accellera_test.cpp
/// @brief Zero-FFI native in-process Accellera SystemC 3.0 + TLM-2.0 10-fixture Rung-3 suite.
///
/// Directly instantiates ALL 10 real Accellera `sc_core::sc_module` fixtures under
/// `tests/fixtures/systemc/*` alongside `svpp::sim::Kernel` in the SAME C++ process with
/// zero `extern "C"` FFI. Each fixture runs in an isolated child process (`--fixture <name>`)
/// so every fixture owns a pristine Accellera `sc_simcontext` starting at `t = 0 ns`.

#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "cdc_pulse_sync_ref.hpp"
#include "comb_alu_ref.hpp"
#include "dma_quantum_ref.hpp"
#include "pipelined_alu_ref.hpp"
#include "rr_arbiter_ref.hpp"
#include "sig_types_probe.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "sync_fifo_ref.hpp"
#include "tlm_regbank_ref.hpp"
#include "wide_crypto_crc_ref.hpp"
#include "x_sink_ref.hpp"

namespace {

std::filesystem::path FixturePath(std::string_view rel) {
  return std::filesystem::path(SVPP_SOURCE_DIR) / "tests/fixtures/systemc" / rel;
}

svpp::Result<svpp::ir::SimDesign> CompileFixture(const std::filesystem::path& rtl_path,
                                                 const std::filesystem::path& tb_path) {
  return svpp::frontend::CompileFiles({rtl_path, tb_path});
}

void AdvanceScTo(uint64_t target_time) {
  const uint64_t cur_ns = static_cast<uint64_t>(sc_core::sc_time_stamp().value() / 1000u);
  if (target_time > cur_ns) {
    sc_core::sc_start(static_cast<double>(target_time - cur_ns), sc_core::SC_NS);
  }
}

void SettleScDeltas(int max_deltas = 8) {
  for (int i = 0; i < max_deltas; ++i) {
    sc_core::sc_start(sc_core::SC_ZERO_TIME);
    if (!sc_core::sc_pending_activity_at_current_time()) {
      break;
    }
  }
}

template <int W>
sc_dt::sc_lv<W> Logic4ToScLvType(const svpp::Logic4& v) {
  const svpp::sc::ScLvWords w = svpp::sc::Logic4ToScLv(v);
  sc_dt::sc_lv<W> out;
  for (int i = 0; i < W; ++i) {
    const size_t wi = static_cast<size_t>(i / 32);
    const unsigned bi = static_cast<unsigned>(i % 32);
    const uint32_t d = (wi < w.data_words.size()) ? ((w.data_words[wi] >> bi) & 1u) : 0u;
    const uint32_t c = (wi < w.ctrl_words.size()) ? ((w.ctrl_words[wi] >> bi) & 1u) : 0u;
    if (c == 0u) {
      out.set_bit(i, d != 0u ? sc_dt::Log_1 : sc_dt::Log_0);
    } else {
      out.set_bit(i, d != 0u ? sc_dt::Log_X : sc_dt::Log_Z);
    }
  }
  return out;
}

template <int W>
svpp::Logic4 ScLvTypeToLogic4(const sc_dt::sc_lv<W>& lv) {
  svpp::sc::ScLvWords w;
  w.width = static_cast<uint32_t>(W);
  const size_t nw = (static_cast<size_t>(W) + 31u) / 32u;
  w.data_words.assign(nw, 0u);
  w.ctrl_words.assign(nw, 0u);
  for (int i = 0; i < W; ++i) {
    const auto b = lv.get_bit(i);
    const size_t wi = static_cast<size_t>(i / 32);
    const uint32_t mask = 1u << static_cast<unsigned>(i % 32);
    if (b == sc_dt::Log_1) {
      w.data_words[wi] |= mask;
    } else if (b == sc_dt::Log_Z) {
      w.ctrl_words[wi] |= mask;
    } else if (b == sc_dt::Log_X) {
      w.data_words[wi] |= mask;
      w.ctrl_words[wi] |= mask;
    }
  }
  return svpp::sc::ScLvToLogic4(w, false);
}

template <int W>
sc_dt::sc_bv<W> Logic4ToScBvType(const svpp::Logic4& v) {
  const svpp::Logic4 two = v.ToTwoState();
  sc_dt::sc_bv<W> out;
  for (int i = 0; i < W; ++i) {
    out.set_bit(
        i, two.Bit(static_cast<uint32_t>(i)) == svpp::Bit4::kOne ? sc_dt::Log_1 : sc_dt::Log_0);
  }
  return out;
}

template <int W>
svpp::Logic4 ScBvTypeToLogic4(const sc_dt::sc_bv<W>& bv) {
  svpp::Logic4 out = svpp::Logic4::Zero(static_cast<uint32_t>(W), false);
  for (int i = 0; i < W; ++i) {
    if (bv.get_bit(i) == sc_dt::Log_1) {
      out.SetBit(static_cast<uint32_t>(i), svpp::Bit4::kOne);
    }
  }
  return out;
}

sc_dt::sc_logic Bit4ToScLogic(svpp::Bit4 b) {
  switch (b) {
    case svpp::Bit4::kZero:
      return sc_dt::SC_LOGIC_0;
    case svpp::Bit4::kOne:
      return sc_dt::SC_LOGIC_1;
    case svpp::Bit4::kZ:
      return sc_dt::SC_LOGIC_Z;
    case svpp::Bit4::kX:
      return sc_dt::SC_LOGIC_X;
  }
  return sc_dt::SC_LOGIC_X;
}

svpp::Logic4 ScLogicToLogic4(const sc_dt::sc_logic& l) {
  svpp::Logic4 out(1, false);
  if (l == sc_dt::SC_LOGIC_0) {
    out.SetBit(0, svpp::Bit4::kZero);
  } else if (l == sc_dt::SC_LOGIC_1) {
    out.SetBit(0, svpp::Bit4::kOne);
  } else if (l == sc_dt::SC_LOGIC_Z) {
    out.SetBit(0, svpp::Bit4::kZ);
  } else {
    out.SetBit(0, svpp::Bit4::kX);
  }
  return out;
}

// =============================================================================
// 1. comb_alu (clean + bug)
// =============================================================================
int RunCombAlu(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<sc_dt::sc_uint<32>> a{"a"}, b{"b"}, y{"y"};
    sc_core::sc_signal<sc_dt::sc_uint<3>> op{"op"};
    sc_core::sc_signal<bool> zero{"zero"};
    svpp_sc_fixtures::CombAluRef dut{"comb_alu_ref"};
    Adapter() {
      dut.a(a);
      dut.b(b);
      dut.op(op);
      dut.y(y);
      dut.zero(zero);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      const uint32_t u = static_cast<uint32_t>(v.ToU64().value_or(0));
      if (p == "a")
        a.write(u);
      else if (p == "b")
        b.write(u);
      else if (p == "op")
        op.write(u & 7u);
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "y")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(y.read()), false);
      if (p == "zero")
        return svpp::Logic4::FromU64(1, zero.read() ? 1u : 0u, false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(
      FixturePath(buggy ? "comb_alu/rtl/comb_alu_dut_bug.sv" : "comb_alu/rtl/comb_alu_dut.sv"),
      FixturePath("comb_alu/tb/tb_comb_alu.sv"));
  if (!design.has_value()) {
    std::cerr << "comb_alu compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_comb_alu.a", "a", 32, true, true},       {"tb_comb_alu.b", "b", 32, true, true},
      {"tb_comb_alu.op", "op", 3, true, true},      {"tb_comb_alu.y", "y", 32, false, true},
      {"tb_comb_alu.zero", "zero", 1, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "comb_alu run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "comb_alu(" << (buggy ? "bug" : "clean") << ") unexpected eq=" << rep->equivalent
              << " diff=" << rep->diff_packet.ToJson() << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 2. pipelined_alu (clean + bug)
// =============================================================================
int RunPipelinedAlu(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, valid_in{"valid_in"},
        valid_out{"valid_out"}, ovf{"ovf"};
    sc_core::sc_signal<sc_dt::sc_uint<3>> op{"op"};
    sc_core::sc_signal<sc_dt::sc_int<32>> a{"a"}, b{"b"};
    sc_core::sc_signal<sc_dt::sc_int<64>> res{"res"};
    svpp_sc_fixtures::PipelinedAluRef dut{"pipelined_alu_ref"};
    Adapter() {
      dut.clk(clk);
      dut.rst_n(rst_n);
      dut.valid_in(valid_in);
      dut.op(op);
      dut.a(a);
      dut.b(b);
      dut.valid_out(valid_out);
      dut.res(res);
      dut.ovf(ovf);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "valid_in")
        valid_in.write(v.IsTrue());
      else if (p == "op")
        op.write(static_cast<uint32_t>(v.ToU64().value_or(0)) & 7u);
      else if (p == "a")
        a.write(static_cast<int32_t>(v.Resize(32, true).ToU64().value_or(0)));
      else if (p == "b")
        b.write(static_cast<int32_t>(v.Resize(32, true).ToU64().value_or(0)));
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "valid_out")
        return svpp::Logic4::FromU64(1, valid_out.read() ? 1u : 0u, false);
      if (p == "res")
        return svpp::Logic4::FromU64(64, static_cast<uint64_t>(res.read().to_int64()), false);
      if (p == "ovf")
        return svpp::Logic4::FromU64(1, ovf.read() ? 1u : 0u, false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath(buggy ? "pipelined_alu/rtl/pipelined_alu_bug.sv"
                                                 : "pipelined_alu/rtl/pipelined_alu.sv"),
                               FixturePath("pipelined_alu/tb/tb_pipelined_alu.sv"));
  if (!design.has_value()) {
    std::cerr << "pipelined_alu compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_pipelined_alu.clk", "clk", 1, true, true},
      {"tb_pipelined_alu.rst_n", "rst_n", 1, true, true},
      {"tb_pipelined_alu.valid_in", "valid_in", 1, true, true},
      {"tb_pipelined_alu.op", "op", 3, true, true},
      {"tb_pipelined_alu.a", "a", 32, true, true},
      {"tb_pipelined_alu.b", "b", 32, true, true},
      {"tb_pipelined_alu.valid_out", "valid_out", 1, false, true},
      {"tb_pipelined_alu.res", "res", 64, false, true},
      {"tb_pipelined_alu.ovf", "ovf", 1, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero, 5);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "pipelined_alu run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "pipelined_alu(" << (buggy ? "bug" : "clean")
              << ") unexpected eq=" << rep->equivalent << " diff=" << rep->diff_packet.ToJson()
              << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 3. sync_fifo (clean + xbug)
// =============================================================================
int RunSyncFifo(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, wr_en{"wr_en"}, rd_en{"rd_en"},
        full{"full"}, empty{"empty"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> din{"din"}, dout{"dout"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> count{"count"};
    svpp_sc_fixtures::SyncFifoRef dut{"sync_fifo_ref"};
    Adapter() {
      dut.clk(clk);
      dut.rst_n(rst_n);
      dut.wr_en(wr_en);
      dut.rd_en(rd_en);
      dut.din(din);
      dut.dout(dout);
      dut.full(full);
      dut.empty(empty);
      dut.count(count);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      const uint32_t u = static_cast<uint32_t>(v.ToU64().value_or(0));
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "wr_en")
        wr_en.write(v.IsTrue());
      else if (p == "rd_en")
        rd_en.write(v.IsTrue());
      else if (p == "din")
        din.write(u);
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "dout")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(dout.read()), false);
      if (p == "full")
        return svpp::Logic4::FromU64(1, full.read() ? 1u : 0u, false);
      if (p == "empty")
        return svpp::Logic4::FromU64(1, empty.read() ? 1u : 0u, false);
      if (p == "count")
        return svpp::Logic4::FromU64(4, static_cast<uint32_t>(count.read()), false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(
      FixturePath(buggy ? "sync_fifo/rtl/sync_fifo_xbug.sv" : "sync_fifo/rtl/sync_fifo.sv"),
      FixturePath("sync_fifo/tb/tb_sync_fifo.sv"));
  if (!design.has_value()) {
    std::cerr << "sync_fifo compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_sync_fifo.clk", "clk", 1, true, true},
      {"tb_sync_fifo.rst_n", "rst_n", 1, true, true},
      {"tb_sync_fifo.wr_en", "wr_en", 1, true, true},
      {"tb_sync_fifo.rd_en", "rd_en", 1, true, true},
      {"tb_sync_fifo.din", "din", 32, true, true},
      {"tb_sync_fifo.dout", "dout", 32, false, true},
      {"tb_sync_fifo.full", "full", 1, false, true},
      {"tb_sync_fifo.empty", "empty", 1, false, true},
      {"tb_sync_fifo.count", "count", 4, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "sync_fifo run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "sync_fifo(" << (buggy ? "xbug" : "clean") << ") unexpected eq=" << rep->equivalent
              << " diff=" << rep->diff_packet.ToJson() << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 4. rr_arbiter (clean + bug)
// =============================================================================
int RunRrArbiter(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, lock{"lock"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> req{"req"}, gnt{"gnt"};
    sc_core::sc_signal<sc_dt::sc_uint<2>> last_ptr{"last_ptr"};
    svpp_sc_fixtures::RrArbiterRef dut{"rr_arbiter_ref"};
    Adapter() {
      dut.clk(clk);
      dut.rst_n(rst_n);
      dut.req(req);
      dut.lock(lock);
      dut.gnt(gnt);
      dut.last_ptr(last_ptr);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "lock")
        lock.write(v.IsTrue());
      else if (p == "req")
        req.write(static_cast<uint32_t>(v.ToU64().value_or(0)) & 0xFu);
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "gnt")
        return svpp::Logic4::FromU64(4, static_cast<uint32_t>(gnt.read()), false);
      if (p == "last_ptr")
        return svpp::Logic4::FromU64(2, static_cast<uint32_t>(last_ptr.read()), false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(
      FixturePath(buggy ? "rr_arbiter/rtl/rr_arbiter_bug.sv" : "rr_arbiter/rtl/rr_arbiter.sv"),
      FixturePath("rr_arbiter/tb/tb_rr_arbiter.sv"));
  if (!design.has_value()) {
    std::cerr << "rr_arbiter compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_rr_arbiter.clk", "clk", 1, true, true},
      {"tb_rr_arbiter.rst_n", "rst_n", 1, true, true},
      {"tb_rr_arbiter.req", "req", 4, true, true},
      {"tb_rr_arbiter.lock", "lock", 1, true, true},
      {"tb_rr_arbiter.gnt", "gnt", 4, false, true},
      {"tb_rr_arbiter.last_ptr", "last_ptr", 2, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero, 5);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "rr_arbiter run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "rr_arbiter(" << (buggy ? "bug" : "clean") << ") unexpected eq=" << rep->equivalent
              << " diff=" << rep->diff_packet.ToJson() << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 5. cdc_async_rst_multiclk (clean + bug)
// =============================================================================
int RunCdcMulticlk(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk_a{"clk_a"}, clk_b{"clk_b"}, rst_n{"rst_n"}, pulse_in{"pulse_in"},
        pulse_out{"pulse_out"}, toggle_dbg{"toggle_dbg"};
    sc_core::sc_signal<sc_dt::sc_lv<8>> data_in{"data_in"}, data_out{"data_out"};
    svpp_sc_fixtures::CdcPulseSyncRef dut{"cdc_pulse_sync_ref"};
    Adapter() {
      dut.clk_a(clk_a);
      dut.clk_b(clk_b);
      dut.rst_n(rst_n);
      dut.pulse_in(pulse_in);
      dut.data_in(data_in);
      dut.pulse_out(pulse_out);
      dut.toggle_dbg(toggle_dbg);
      dut.data_out(data_out);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      if (p == "clk_a")
        clk_a.write(v.IsTrue());
      else if (p == "clk_b")
        clk_b.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "pulse_in")
        pulse_in.write(v.IsTrue());
      else if (p == "data_in")
        data_in.write(Logic4ToScLvType<8>(v));
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "pulse_out")
        return svpp::Logic4::FromU64(1, pulse_out.read() ? 1u : 0u, false);
      if (p == "toggle_dbg")
        return svpp::Logic4::FromU64(1, toggle_dbg.read() ? 1u : 0u, false);
      if (p == "data_out")
        return ScLvTypeToLogic4<8>(data_out.read());
      return std::nullopt;
    }
  } sc;

  auto design =
      CompileFixture(FixturePath(buggy ? "cdc_async_rst_multiclk/rtl/cdc_pulse_sync_bug.sv"
                                       : "cdc_async_rst_multiclk/rtl/cdc_pulse_sync.sv"),
                     FixturePath("cdc_async_rst_multiclk/tb/tb_cdc_pulse_sync.sv"));
  if (!design.has_value()) {
    std::cerr << "cdc_async_rst_multiclk compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_cdc_pulse_sync.clk_a", "clk_a", 1, true, true},
      {"tb_cdc_pulse_sync.clk_b", "clk_b", 1, true, true},
      {"tb_cdc_pulse_sync.rst_n", "rst_n", 1, true, true},
      {"tb_cdc_pulse_sync.pulse_in", "pulse_in", 1, true, true},
      {"tb_cdc_pulse_sync.data_in", "data_in", 8, true, false},
      {"tb_cdc_pulse_sync.pulse_out", "pulse_out", 1, false, true},
      {"tb_cdc_pulse_sync.toggle_dbg", "toggle_dbg", 1, false, true},
      {"tb_cdc_pulse_sync.data_out", "data_out", 8, false, false},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero,
                                   10);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "cdc_async_rst_multiclk run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "cdc_async_rst_multiclk(" << (buggy ? "bug" : "clean")
              << ") unexpected eq=" << rep->equivalent << " diff=" << rep->diff_packet.ToJson()
              << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 6. wide_crypto_delta (128-bit sc_lv/sc_bv + multi-delta chain, clean + bug)
// =============================================================================
int RunWideCryptoDelta(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, valid_in{"valid_in"},
        delta_ack{"delta_ack"};
    sc_core::sc_signal<sc_dt::sc_lv<128>> data_in{"data_in"}, digest_out{"digest_out"};
    sc_core::sc_signal<sc_dt::sc_bv<128>> key_in{"key_in"};
    svpp_sc_fixtures::WideCryptoCrcRef dut{"wide_crypto_crc_ref"};
    Adapter() {
      dut.clk(clk);
      dut.rst_n(rst_n);
      dut.valid_in(valid_in);
      dut.data_in(data_in);
      dut.key_in(key_in);
      dut.digest_out(digest_out);
      dut.delta_ack(delta_ack);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "valid_in")
        valid_in.write(v.IsTrue());
      else if (p == "data_in")
        data_in.write(Logic4ToScLvType<128>(v));
      else if (p == "key_in")
        key_in.write(Logic4ToScBvType<128>(v));
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(12); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "digest_out")
        return ScLvTypeToLogic4<128>(digest_out.read());
      if (p == "delta_ack")
        return svpp::Logic4::FromU64(1, delta_ack.read() ? 1u : 0u, false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath(buggy ? "wide_crypto_delta/rtl/wide_crypto_crc_bug.sv"
                                                 : "wide_crypto_delta/rtl/wide_crypto_crc.sv"),
                               FixturePath("wide_crypto_delta/tb/tb_wide_crypto_crc.sv"));
  if (!design.has_value()) {
    std::cerr << "wide_crypto_delta compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_wide_crypto_crc.clk", "clk", 1, true, true},
      {"tb_wide_crypto_crc.rst_n", "rst_n", 1, true, true},
      {"tb_wide_crypto_crc.valid_in", "valid_in", 1, true, true},
      {"tb_wide_crypto_crc.data_in", "data_in", 128, true, false},
      {"tb_wide_crypto_crc.key_in", "key_in", 128, true, true},
      {"tb_wide_crypto_crc.digest_out", "digest_out", 128, false, false},
      {"tb_wide_crypto_crc.delta_ack", "delta_ack", 1, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero, 5);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "wide_crypto_delta run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "wide_crypto_delta(" << (buggy ? "bug" : "clean")
              << ") unexpected eq=" << rep->equivalent << " diff=" << rep->diff_packet.ToJson()
              << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 7. axi_lite_regbank (AXI4-Lite RTL <-> TLM-2.0 RegBankTarget, clean + bug)
// =============================================================================
int RunAxiLiteRegbank(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, awvalid{"awvalid"}, awready{"awready"},
        wvalid{"wvalid"}, wready{"wready"}, bvalid{"bvalid"}, bready{"bready"}, arvalid{"arvalid"},
        arready{"arready"}, rvalid{"rvalid"}, rready{"rready"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> awaddr{"awaddr"}, wdata{"wdata"}, araddr{"araddr"},
        rdata{"rdata"};
    sc_core::sc_signal<sc_dt::sc_uint<4>> wstrb{"wstrb"};
    sc_core::sc_signal<sc_dt::sc_uint<2>> bresp{"bresp"}, rresp{"rresp"};
    svpp_sc_fixtures::AxiLiteRegBankRef dut{"axi_lite_regbank_ref"};
    Adapter() {
      dut.clk(clk);
      dut.rst_n(rst_n);
      dut.awvalid(awvalid);
      dut.awready(awready);
      dut.awaddr(awaddr);
      dut.wvalid(wvalid);
      dut.wready(wready);
      dut.wdata(wdata);
      dut.wstrb(wstrb);
      dut.bvalid(bvalid);
      dut.bready(bready);
      dut.bresp(bresp);
      dut.arvalid(arvalid);
      dut.arready(arready);
      dut.araddr(araddr);
      dut.rvalid(rvalid);
      dut.rready(rready);
      dut.rdata(rdata);
      dut.rresp(rresp);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      const uint32_t u = static_cast<uint32_t>(v.ToU64().value_or(0));
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "awvalid")
        awvalid.write(v.IsTrue());
      else if (p == "awaddr")
        awaddr.write(u);
      else if (p == "wvalid")
        wvalid.write(v.IsTrue());
      else if (p == "wdata")
        wdata.write(u);
      else if (p == "wstrb")
        wstrb.write(u & 0xFu);
      else if (p == "bready")
        bready.write(v.IsTrue());
      else if (p == "arvalid")
        arvalid.write(v.IsTrue());
      else if (p == "araddr")
        araddr.write(u);
      else if (p == "rready")
        rready.write(v.IsTrue());
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "awready")
        return svpp::Logic4::FromU64(1, awready.read() ? 1u : 0u, false);
      if (p == "wready")
        return svpp::Logic4::FromU64(1, wready.read() ? 1u : 0u, false);
      if (p == "bvalid")
        return svpp::Logic4::FromU64(1, bvalid.read() ? 1u : 0u, false);
      if (p == "bresp")
        return svpp::Logic4::FromU64(2, static_cast<uint32_t>(bresp.read()), false);
      if (p == "arready")
        return svpp::Logic4::FromU64(1, arready.read() ? 1u : 0u, false);
      if (p == "rvalid")
        return svpp::Logic4::FromU64(1, rvalid.read() ? 1u : 0u, false);
      if (p == "rdata")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(rdata.read()), false);
      if (p == "rresp")
        return svpp::Logic4::FromU64(2, static_cast<uint32_t>(rresp.read()), false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath(buggy ? "axi_lite_regbank/rtl/axi_lite_regbank_bug.sv"
                                                 : "axi_lite_regbank/rtl/axi_lite_regbank.sv"),
                               FixturePath("axi_lite_regbank/tb/tb_axi_lite_regbank.sv"));
  if (!design.has_value()) {
    std::cerr << "axi_lite_regbank compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_axi_lite_regbank.clk", "clk", 1, true, true},
      {"tb_axi_lite_regbank.rst_n", "rst_n", 1, true, true},
      {"tb_axi_lite_regbank.awvalid", "awvalid", 1, true, true},
      {"tb_axi_lite_regbank.awaddr", "awaddr", 32, true, true},
      {"tb_axi_lite_regbank.wvalid", "wvalid", 1, true, true},
      {"tb_axi_lite_regbank.wdata", "wdata", 32, true, true},
      {"tb_axi_lite_regbank.wstrb", "wstrb", 4, true, true},
      {"tb_axi_lite_regbank.bready", "bready", 1, true, true},
      {"tb_axi_lite_regbank.arvalid", "arvalid", 1, true, true},
      {"tb_axi_lite_regbank.araddr", "araddr", 32, true, true},
      {"tb_axi_lite_regbank.rready", "rready", 1, true, true},
      {"tb_axi_lite_regbank.awready", "awready", 1, false, true},
      {"tb_axi_lite_regbank.wready", "wready", 1, false, true},
      {"tb_axi_lite_regbank.bvalid", "bvalid", 1, false, true},
      {"tb_axi_lite_regbank.bresp", "bresp", 2, false, true},
      {"tb_axi_lite_regbank.arready", "arready", 1, false, true},
      {"tb_axi_lite_regbank.rvalid", "rvalid", 1, false, true},
      {"tb_axi_lite_regbank.rdata", "rdata", 32, false, true},
      {"tb_axi_lite_regbank.rresp", "rresp", 2, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "axi_lite_regbank run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "axi_lite_regbank(" << (buggy ? "bug" : "clean")
              << ") unexpected eq=" << rep->equivalent << " diff=" << rep->diff_packet.ToJson()
              << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 8. dma_quantum_tlm (DMA burst RTL <-> TLM-2.0 quantum keeper + SRAM, clean + bug)
// =============================================================================
int RunDmaQuantumTlm(bool buggy) {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, start{"start"}, done_irq{"done_irq"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> base_addr{"base_addr"}, len{"len"},
        beats_done{"beats_done"}, last_word{"last_word"};
    svpp_sc_fixtures::DmaQuantumSystem sys{"dma_sys"};
    Adapter() {
      sys.clk(clk);
      sys.rst_n(rst_n);
      sys.start(start);
      sys.base_addr(base_addr);
      sys.len(len);
      sys.done_irq(done_irq);
      sys.beats_done(beats_done);
      sys.last_word(last_word);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      const uint32_t u = static_cast<uint32_t>(v.ToU64().value_or(0));
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "start")
        start.write(v.IsTrue());
      else if (p == "base_addr")
        base_addr.write(u);
      else if (p == "len")
        len.write(u);
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "done_irq")
        return svpp::Logic4::FromU64(1, done_irq.read() ? 1u : 0u, false);
      if (p == "beats_done")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(beats_done.read()), false);
      if (p == "last_word")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(last_word.read()), false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath(buggy ? "dma_quantum_tlm/rtl/dma_burst_ctrl_bug.sv"
                                                 : "dma_quantum_tlm/rtl/dma_burst_ctrl.sv"),
                               FixturePath("dma_quantum_tlm/tb/tb_dma_burst_ctrl.sv"));
  if (!design.has_value()) {
    std::cerr << "dma_quantum_tlm compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  // TLM-2.0 quantum keeper defers intermediate beats_done/last_word until burst completion
  // (`done_irq == 1`), so `done_irq` is compared cycle-for-cycle while `beats_done` and
  // `last_word` are verified at every `done_irq == 1` burst completion boundary.
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_dma_burst_ctrl.clk", "clk", 1, true, true},
      {"tb_dma_burst_ctrl.rst_n", "rst_n", 1, true, true},
      {"tb_dma_burst_ctrl.start", "start", 1, true, true},
      {"tb_dma_burst_ctrl.base_addr", "base_addr", 32, true, true},
      {"tb_dma_burst_ctrl.len", "len", 32, true, true},
      {"tb_dma_burst_ctrl.done_irq", "done_irq", 1, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero, 5);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "dma_quantum_tlm run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (sc.sys.sram.txn_count == 0 || sc.sys.master.sync_count == 0 ||
      sc.sys.master.deferred_beats == 0) {
    std::cerr << "dma_quantum_tlm did not execute TLM quantum-keeper transactions!\n";
    return 1;
  }
  if (!buggy) {
    // Also verify final burst `beats_done` & `last_word` match SC TLM master & SRAM!
    const auto sv_beats = rep->sv_wavedb.ValueAtPath("tb_dma_burst_ctrl.beats_done", rep->end_time);
    const auto sv_word = rep->sv_wavedb.ValueAtPath("tb_dma_burst_ctrl.last_word", rep->end_time);
    if (!sv_beats.has_value() || !sv_word.has_value() ||
        sv_beats->value.ToU64().value_or(0) != sc.sys.beats_done.read().to_uint() ||
        sv_word->value.ToU64().value_or(0) != sc.sys.last_word.read().to_uint()) {
      std::cerr << "dma_quantum_tlm final beats/last_word mismatch!\n";
      return 1;
    }
  }
  if (buggy ? rep->equivalent : !rep->equivalent) {
    std::cerr << "dma_quantum_tlm(" << (buggy ? "bug" : "clean")
              << ") unexpected eq=" << rep->equivalent << " diff=" << rep->diff_packet.ToJson()
              << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 9. sig_types_probe (all IEEE 1666 SystemC signal types: bool/uint/int/bv/lv/logic)
// =============================================================================
int RunSigTypesProbe() {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> in_bool{"in_bool"}, out_bool{"out_bool"};
    sc_core::sc_signal<sc_dt::sc_uint<1>> in_u1{"in_u1"}, out_u1{"out_u1"};
    sc_core::sc_signal<sc_dt::sc_uint<32>> in_u32{"in_u32"}, out_u32{"out_u32"};
    sc_core::sc_signal<sc_dt::sc_uint<64>> in_u64{"in_u64"}, out_u64{"out_u64"};
    sc_core::sc_signal<sc_dt::sc_int<16>> in_i16{"in_i16"}, out_i16{"out_i16"};
    sc_core::sc_signal<sc_dt::sc_int<64>> in_i64{"in_i64"}, out_i64{"out_i64"};
    sc_core::sc_signal<sc_dt::sc_bv<128>> in_bv128{"in_bv128"}, out_bv128{"out_bv128"};
    sc_core::sc_signal<sc_dt::sc_lv<72>> in_lv72{"in_lv72"}, out_lv72{"out_lv72"};
    sc_core::sc_signal<sc_dt::sc_logic> in_l{"in_l"}, out_l{"out_l"};
    svpp_sc_fixtures::SigTypesProbe dut{"sig_types_probe"};
    Adapter() {
      dut.in_bool(in_bool);
      dut.out_bool(out_bool);
      dut.in_u1(in_u1);
      dut.out_u1(out_u1);
      dut.in_u32(in_u32);
      dut.out_u32(out_u32);
      dut.in_u64(in_u64);
      dut.out_u64(out_u64);
      dut.in_i16(in_i16);
      dut.out_i16(out_i16);
      dut.in_i64(in_i64);
      dut.out_i64(out_i64);
      dut.in_bv128(in_bv128);
      dut.out_bv128(out_bv128);
      dut.in_lv72(in_lv72);
      dut.out_lv72(out_lv72);
      dut.in_l(in_l);
      dut.out_l(out_l);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      if (p == "in_bool")
        in_bool.write(v.IsTrue());
      else if (p == "in_u1")
        in_u1.write(v.IsTrue() ? 1u : 0u);
      else if (p == "in_u32")
        in_u32.write(static_cast<uint32_t>(v.ToU64().value_or(0)));
      else if (p == "in_u64")
        in_u64.write(v.ToU64().value_or(0));
      else if (p == "in_i16")
        in_i16.write(static_cast<int16_t>(v.Resize(16, true).ToU64().value_or(0)));
      else if (p == "in_i64")
        in_i64.write(static_cast<int64_t>(v.Resize(64, true).ToU64().value_or(0)));
      else if (p == "in_bv128")
        in_bv128.write(Logic4ToScBvType<128>(v));
      else if (p == "in_lv72")
        in_lv72.write(Logic4ToScLvType<72>(v));
      else if (p == "in_l")
        in_l.write(Bit4ToScLogic(v.Bit(0)));
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "out_bool")
        return svpp::Logic4::FromU64(1, out_bool.read() ? 1u : 0u, false);
      if (p == "out_u1")
        return svpp::Logic4::FromU64(1, static_cast<uint32_t>(out_u1.read()), false);
      if (p == "out_u32")
        return svpp::Logic4::FromU64(32, static_cast<uint32_t>(out_u32.read()), false);
      if (p == "out_u64")
        return svpp::Logic4::FromU64(64, static_cast<uint64_t>(out_u64.read()), false);
      if (p == "out_i16")
        return svpp::Logic4::FromU64(16, static_cast<uint16_t>(out_i16.read().to_int()), false);
      if (p == "out_i64")
        return svpp::Logic4::FromU64(64, static_cast<uint64_t>(out_i64.read().to_int64()), false);
      if (p == "out_bv128")
        return ScBvTypeToLogic4<128>(out_bv128.read());
      if (p == "out_lv72")
        return ScLvTypeToLogic4<72>(out_lv72.read());
      if (p == "out_l")
        return ScLogicToLogic4(out_l.read());
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath("sig_types_probe/rtl/sig_types_dut.sv"),
                               FixturePath("sig_types_probe/tb/tb_sig_types.sv"));
  if (!design.has_value()) {
    std::cerr << "sig_types_probe compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_sig_types.in_bool", "in_bool", 1, true, true},
      {"tb_sig_types.in_u1", "in_u1", 1, true, true},
      {"tb_sig_types.in_u32", "in_u32", 32, true, true},
      {"tb_sig_types.in_u64", "in_u64", 64, true, true},
      {"tb_sig_types.in_i16", "in_i16", 16, true, true},
      {"tb_sig_types.in_i64", "in_i64", 64, true, true},
      {"tb_sig_types.in_bv128", "in_bv128", 128, true, true},
      {"tb_sig_types.in_lv72", "in_lv72", 72, true, false},
      {"tb_sig_types.in_l", "in_l", 1, true, false},
      {"tb_sig_types.out_bool", "out_bool", 1, false, true},
      {"tb_sig_types.out_u1", "out_u1", 1, false, true},
      {"tb_sig_types.out_u32", "out_u32", 32, false, true},
      {"tb_sig_types.out_u64", "out_u64", 64, false, true},
      {"tb_sig_types.out_i16", "out_i16", 16, false, true},
      {"tb_sig_types.out_i64", "out_i64", 64, false, true},
      {"tb_sig_types.out_bv128", "out_bv128", 128, false, true},
      {"tb_sig_types.out_lv72", "out_lv72", 72, false, false},
      {"tb_sig_types.out_l", "out_l", 1, false, false},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "sig_types_probe run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (!rep->equivalent) {
    std::cerr << "sig_types_probe mismatch: " << rep->diff_packet.ToJson() << "\n";
    return 1;
  }
  return 0;
}

// =============================================================================
// 10. x_leak_guard (SV->SC 2-state XGuard violation detection + divergence)
// =============================================================================
int RunXLeakGuard() {
  struct Adapter final : svpp::sc::ScModelAdapter {
    sc_core::sc_signal<bool> clk{"clk"}, rst_n{"rst_n"}, inject_x{"inject_x"}, parity{"parity"};
    sc_core::sc_signal<sc_dt::sc_uint<8>> din{"din"}, rtl_bus{"rtl_bus"}, dout{"dout"};
    sc_core::sc_signal<sc_dt::sc_uint<8>> sink_in{"sink_in"}, sink_out{"sink_out"};
    sc_core::sc_signal<bool> sink_nz{"sink_nz"};
    svpp_sc_fixtures::XSinkRef ref{"x_sink_ref"};
    svpp_sc_fixtures::XSinkConsumer consumer{"x_sink_consumer"};
    Adapter() {
      ref.clk(clk);
      ref.rst_n(rst_n);
      ref.inject_x(inject_x);
      ref.din(din);
      ref.rtl_bus(rtl_bus);
      ref.dout(dout);
      ref.parity(parity);
      consumer.bus_in(sink_in);
      consumer.bus_out(sink_out);
      consumer.nonzero(sink_nz);
    }
    void WritePort(std::string_view p, const svpp::Logic4& v) override {
      const uint32_t u = static_cast<uint32_t>(v.ToU64().value_or(0));
      if (p == "clk")
        clk.write(v.IsTrue());
      else if (p == "rst_n")
        rst_n.write(v.IsTrue());
      else if (p == "inject_x")
        inject_x.write(v.IsTrue());
      else if (p == "din")
        din.write(u & 0xFFu);
      else if (p == "bus_in")
        sink_in.write(u & 0xFFu);
    }
    void AdvanceTo(uint64_t t) override { AdvanceScTo(t); }
    void SettleDeltas(uint64_t) override { SettleScDeltas(); }
    std::optional<svpp::Logic4> ReadPort(std::string_view p) const override {
      if (p == "dout")
        return svpp::Logic4::FromU64(8, static_cast<uint32_t>(dout.read()), false);
      if (p == "parity")
        return svpp::Logic4::FromU64(1, parity.read() ? 1u : 0u, false);
      return std::nullopt;
    }
  } sc;

  auto design = CompileFixture(FixturePath("x_leak_guard/rtl/x_pipe_dut.sv"),
                               FixturePath("x_leak_guard/tb/tb_x_pipe.sv"));
  if (!design.has_value()) {
    std::cerr << "x_leak_guard compile failed: " << design.error().Format() << "\n";
    return 1;
  }
  const std::vector<svpp::sc::PortBinding> binds = {
      {"tb_x_pipe.clk", "clk", 1, true, true},
      {"tb_x_pipe.rst_n", "rst_n", 1, true, true},
      {"tb_x_pipe.inject_x", "inject_x", 1, true, true},
      {"tb_x_pipe.din", "din", 8, true, true},
      {"tb_x_pipe.rtl_bus", "bus_in", 8, true, true},  // 4-state SV X crossing into 2-state SC!
      {"tb_x_pipe.dout", "dout", 8, false, true},
      {"tb_x_pipe.parity", "parity", 1, false, true},
  };
  svpp::sc::CosimCoordinator coord(*design, sc, binds, svpp::sc::XGuardMode::kWarnAndCoerceZero);
  auto rep = coord.Run();
  if (!rep.has_value()) {
    std::cerr << "x_leak_guard run failed: " << rep.error().Format() << "\n";
    return 1;
  }
  if (rep->x_violations.empty() || rep->equivalent) {
    std::cerr << "x_leak_guard expected XGuard violation & divergence; violations="
              << rep->x_violations.size() << " eq=" << rep->equivalent << "\n";
    return 1;
  }
  return 0;
}

int RunOneFixture(std::string_view name) {
  if (name == "comb_alu_clean")
    return RunCombAlu(false);
  if (name == "comb_alu_bug")
    return RunCombAlu(true);
  if (name == "pipelined_alu_clean")
    return RunPipelinedAlu(false);
  if (name == "pipelined_alu_bug")
    return RunPipelinedAlu(true);
  if (name == "sync_fifo_clean")
    return RunSyncFifo(false);
  if (name == "sync_fifo_xbug")
    return RunSyncFifo(true);
  if (name == "rr_arbiter_clean")
    return RunRrArbiter(false);
  if (name == "rr_arbiter_bug")
    return RunRrArbiter(true);
  if (name == "cdc_multiclk_clean")
    return RunCdcMulticlk(false);
  if (name == "cdc_multiclk_bug")
    return RunCdcMulticlk(true);
  if (name == "wide_crypto_clean")
    return RunWideCryptoDelta(false);
  if (name == "wide_crypto_bug")
    return RunWideCryptoDelta(true);
  if (name == "axi_lite_clean")
    return RunAxiLiteRegbank(false);
  if (name == "axi_lite_bug")
    return RunAxiLiteRegbank(true);
  if (name == "dma_quantum_clean")
    return RunDmaQuantumTlm(false);
  if (name == "dma_quantum_bug")
    return RunDmaQuantumTlm(true);
  if (name == "sig_types_probe")
    return RunSigTypesProbe();
  if (name == "x_leak_guard")
    return RunXLeakGuard();
  std::cerr << "unknown fixture: " << name << "\n";
  return 2;
}

}  // namespace

int sc_main(int argc, char** argv) {
  sc_core::sc_report_handler::set_actions(sc_core::SC_ID_NO_SC_START_ACTIVITY_,
                                          sc_core::SC_DO_NOTHING);
  if (argc >= 3 && std::string_view(argv[1]) == "--fixture") {
    return RunOneFixture(argv[2]);
  }

  // Run all 10 fixture families (18 total clean + buggy/XGuard sub-runs) each in a fresh
  // Accellera SystemC 3.0 `sc_simcontext` child process!
  const std::vector<std::string> fixtures = {
      "comb_alu_clean",     "comb_alu_bug",     "pipelined_alu_clean", "pipelined_alu_bug",
      "sync_fifo_clean",    "sync_fifo_xbug",   "rr_arbiter_clean",    "rr_arbiter_bug",
      "cdc_multiclk_clean", "cdc_multiclk_bug", "wide_crypto_clean",   "wide_crypto_bug",
      "axi_lite_clean",     "axi_lite_bug",     "dma_quantum_clean",   "dma_quantum_bug",
      "sig_types_probe",    "x_leak_guard",
  };

  int failures = 0;
  for (const std::string& fx : fixtures) {
    const pid_t pid = ::fork();
    if (pid < 0) {
      std::cerr << "fork failed for " << fx << "\n";
      return 1;
    }
    if (pid == 0) {
      std::string flag = "--fixture";
      std::string fx_mut = fx;
      std::array<char*, 4> cargv{argv[0], flag.data(), fx_mut.data(), nullptr};
      ::execv(argv[0], cargv.data());
      ::_exit(127);
    }
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    const bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    std::cout << "  [" << (ok ? "PASS" : "FAIL") << "] " << fx << "\n";
    if (!ok) {
      ++failures;
    }
  }

  if (failures > 0) {
    std::cerr << "Accellera SystemC 3.0 10-fixture Rung-3 suite FAILED (" << failures << "/"
              << fixtures.size() << " failed)\n";
    return 1;
  }
  std::cout << "Accellera SystemC 3.0 + TLM-2.0 10-fixture Rung-3 suite PASSED (" << fixtures.size()
            << "/" << fixtures.size() << " sub-runs)\n";
  return 0;
}
