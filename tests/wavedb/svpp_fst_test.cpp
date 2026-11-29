#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

using namespace svpp;
using namespace svpp::wavedb;

struct TempDir {
  std::filesystem::path dir;
  explicit TempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_fst_test_" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

TEST(SvppFstTest, LosslessVcdFstRoundtripWith4StateAndHierarchy) {
  TempDir tmp("roundtrip");
  WaveDb orig;
  orig.SetTimescaleExp(-12);

  const SignalId s_clk = orig.AddSignal("top.clk", 1);
  const SignalId s_data = orig.AddSignal("top.data", 8);
  const SignalId s_sub = orig.AddSignal("top.u_alu.state", 4);
  const SignalId s_odd = orig.AddSignal("top.u_alu.u_sub.odd13", 13);
  const SignalId s_wide = orig.AddSignal("top.wide128", 128);
  const SignalId s_const = orig.AddSignal("top.const_sig", 8);

  // t=0 initial values (including X, Z, wide 128-bit)
  orig.RecordTransition(s_clk, 0, 0, Logic4::Zero(1));
  orig.RecordTransition(s_data, 0, 0, Logic4::Zero(8));
  orig.RecordTransition(s_sub, 0, 0, Logic4::AllX(4));
  orig.RecordTransition(s_odd, 0, 0, Logic4::ParseSvLiteral("13'b1_0101_1010_1100").value());
  orig.RecordTransition(s_wide, 0, 0,
                        Logic4::ParseSvLiteral("128'hdeadbeef_cafebabe_12345678_9abcdef0").value());
  orig.RecordTransition(s_const, 0, 0, Logic4::FromU64(8, 0x5Au));

  // t=5: 2-state + mixed 4-state X/Z transitions
  orig.RecordTransition(s_clk, 5, 0, Logic4::FromU64(1, 1));
  orig.RecordTransition(s_data, 5, 0, Logic4::FromU64(8, 0xA5u));
  orig.RecordTransition(s_sub, 5, 0, Logic4::ParseSvLiteral("4'b1z0x").value());
  orig.RecordTransition(s_odd, 5, 0, Logic4::ParseSvLiteral("13'b0_xz10_1111_00z1").value());

  // t=10: scalar X transition, 4-state -> 2-state recovery, wide X/Z
  orig.RecordTransition(s_clk, 10, 0, Logic4::AllX(1));
  orig.RecordTransition(s_data, 10, 0, Logic4::FromU64(8, 0xF0u));
  orig.RecordTransition(s_sub, 10, 0, Logic4::FromU64(4, 0x6u));
  orig.RecordTransition(s_wide, 10, 0,
                        Logic4::ParseSvLiteral("128'h00001111_zzzzxxxx_ffff0000_a5a55a5a").value());

  // t=25: scalar Z transition and return to 0
  orig.RecordTransition(s_clk, 25, 0, Logic4::AllZ(1));
  orig.RecordTransition(s_clk, 30, 0, Logic4::Zero(1));

  const auto fst_path = tmp.dir / "trace.fst";
  const auto vcd_path = tmp.dir / "trace.vcd";
  ASSERT_TRUE(orig.WriteFst(fst_path).has_value());
  ASSERT_TRUE(orig.WriteVcd(vcd_path).has_value());

  auto loaded_fst = WaveDb::LoadFst(fst_path);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  EXPECT_EQ(loaded_fst->TimescaleExp(), -12);

  auto loaded_vcd = WaveDb::LoadVcd(vcd_path);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();

  auto loaded_auto = WaveDb::LoadAuto(fst_path);
  ASSERT_TRUE(loaded_auto.has_value()) << loaded_auto.error().Format();

  // Verify exact parity between original, VCD, and FST at every timestamp & signal.
  const std::vector<uint64_t> check_times = {0, 5, 10, 25, 30};
  EXPECT_EQ(loaded_fst->Signals().size(), orig.Signals().size());
  for (const WaveSignalRecord& rec : orig.Signals()) {
    const auto fsid = loaded_fst->FindSignal(rec.path);
    const auto vsid = loaded_vcd->FindSignal(rec.path);
    const auto asid = loaded_auto->FindSignal(rec.path);
    ASSERT_TRUE(fsid.has_value()) << "missing in FST: " << rec.path;
    ASSERT_TRUE(vsid.has_value()) << "missing in VCD: " << rec.path;
    ASSERT_TRUE(asid.has_value()) << "missing in LoadAuto: " << rec.path;
    EXPECT_EQ(loaded_fst->Signals()[fsid->Index()].width, rec.width);

    for (uint64_t t : check_times) {
      const auto vo = orig.ValueAt(rec.id, t);
      const auto vf = loaded_fst->ValueAt(*fsid, t);
      const auto vv = loaded_vcd->ValueAt(*vsid, t);
      const auto va = loaded_auto->ValueAt(*asid, t);
      ASSERT_TRUE(vo.has_value());
      ASSERT_TRUE(vf.has_value()) << "missing FST val for " << rec.path << " at t=" << t;
      ASSERT_TRUE(vv.has_value()) << "missing VCD val for " << rec.path << " at t=" << t;
      ASSERT_TRUE(va.has_value());
      EXPECT_EQ(vf->value, vo->value) << "FST mismatch on " << rec.path << " at t=" << t;
      EXPECT_EQ(vf->value, vv->value) << "VCD<->FST mismatch on " << rec.path << " at t=" << t;
      EXPECT_EQ(va->value, vo->value);
    }
  }

  // DiffTraces between VCD and FST must show zero divergences!
  const EvidencePacket diff = WaveDb::DiffTraces(*loaded_vcd, *loaded_fst, "*");
  EXPECT_FALSE(diff.first_divergence_time.has_value()) << diff.summary;
}

TEST(SvppFstTest, SelectiveDumpvarsDepthAndScopeFiltering) {
  TempDir tmp("dumpvars");
  WaveDb db;
  (void)db.AddSignal("top.clk", 1);
  (void)db.AddSignal("top.u0.a", 8);
  (void)db.AddSignal("top.u0.sub.b", 8);
  (void)db.AddSignal("top.u1.c", 8);
  for (const auto& s : db.Signals()) {
    db.RecordTransition(s.id, 0, 0, Logic4::FromU64(s.width, 1u));
    db.RecordTransition(s.id, 10, 0, Logic4::FromU64(s.width, 0u));
  }

  // depth=1, scope="top" => only top.clk
  {
    const auto p = tmp.dir / "d1.fst";
    FstDumpFilter f;
    f.depth = 1;
    f.scope = "top";
    ASSERT_TRUE(db.WriteFst(p, f).has_value());
    auto loaded = WaveDb::LoadFst(p);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->Signals().size(), 1u);
    EXPECT_TRUE(loaded->FindSignal("top.clk").has_value());
    EXPECT_FALSE(loaded->FindSignal("top.u0.a").has_value());
  }

  // depth=0, scope="top.u0" => top.u0.a and top.u0.sub.b (NOT top.clk or top.u1.c)
  {
    const auto p = tmp.dir / "u0_all.fst";
    FstDumpFilter f;
    f.depth = 0;
    f.scope = "top.u0";
    ASSERT_TRUE(db.WriteFst(p, f).has_value());
    auto loaded = WaveDb::LoadFst(p);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->Signals().size(), 2u);
    EXPECT_TRUE(loaded->FindSignal("top.u0.a").has_value());
    EXPECT_TRUE(loaded->FindSignal("top.u0.sub.b").has_value());
    EXPECT_FALSE(loaded->FindSignal("top.clk").has_value());
    EXPECT_FALSE(loaded->FindSignal("top.u1.c").has_value());
  }

  // depth=1, scope="top.u0" => only top.u0.a
  {
    const auto p = tmp.dir / "u0_d1.fst";
    FstDumpFilter f;
    f.depth = 1;
    f.scope = "top.u0";
    ASSERT_TRUE(db.WriteFst(p, f).has_value());
    auto loaded = WaveDb::LoadFst(p);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->Signals().size(), 1u);
    EXPECT_TRUE(loaded->FindSignal("top.u0.a").has_value());
  }
}

TEST(SvppFstTest, StreamingMultiBlockCompressionSmallerThanVcd) {
  TempDir tmp("large");
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [31:0] cnt = 0;
  logic [63:0] accum = 0;
  always #5 clk = ~clk;
  always @(posedge clk) begin
    cnt <= cnt + 32'd1;
    accum <= accum + {32'd0, cnt};
  end
  initial begin
    #2000;
    $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("large_fst.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto fst_path = tmp.dir / "large.fst";
  const auto vcd_path = tmp.dir / "large.vcd";

  FstWriter writer;
  FstDumpFilter filter;
  filter.vc_block_max_bytes = 512;  // force multiple VCDATA blocks!
  ASSERT_TRUE(writer.Open(fst_path, *design, filter).has_value());

  WaveDb live_db;
  WaveDbRecorder db_rec(live_db, *design);
  FstRecorder fst_rec(writer, *design, &db_rec);

  sim::RunOptions opts;
  opts.vcd_path = vcd_path;
  sim::Kernel kernel(*design, opts);
  db_rec.CaptureInitial(kernel.State());
  fst_rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&fst_rec);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  ASSERT_TRUE(writer.Close().has_value());

  const auto fst_size = std::filesystem::file_size(fst_path);
  const auto vcd_size = std::filesystem::file_size(vcd_path);
  EXPECT_GT(fst_size, 330u);
  EXPECT_LT(fst_size, vcd_size) << "expected FST (" << fst_size << "B) < VCD (" << vcd_size << "B)";

  auto loaded_fst = WaveDb::LoadFst(fst_path);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  auto loaded_vcd = WaveDb::LoadVcd(vcd_path);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().Format();

  const EvidencePacket diff = WaveDb::DiffTraces(*loaded_vcd, *loaded_fst, "*");
  EXPECT_FALSE(diff.first_divergence_time.has_value()) << diff.summary;
}

TEST(SvppFstTest, CorruptedAndTruncatedFstRejectedSafely) {
  TempDir tmp("corrupt");

  // 1. Non-existent file
  EXPECT_FALSE(WaveDb::LoadFst(tmp.dir / "missing.fst").has_value());

  // 2. Empty file
  {
    const auto p = tmp.dir / "empty.fst";
    std::ofstream f(p, std::ios::binary);
    f.close();
    EXPECT_FALSE(WaveDb::LoadFst(p).has_value());
  }

  // 3. Garbage header
  {
    const auto p = tmp.dir / "garbage.fst";
    std::ofstream f(p, std::ios::binary);
    std::string junk(512, 'Z');
    f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
    f.close();
    EXPECT_FALSE(WaveDb::LoadFst(p).has_value());
  }

  // 4. Valid FST truncated at multiple cut points + byte-flipped payloads
  WaveDb db;
  const SignalId s = db.AddSignal("top.sig", 16);
  for (uint64_t t = 0; t < 200; t += 10) {
    db.RecordTransition(s, t, 0, Logic4::FromU64(16, t * 3u));
  }
  const auto valid_path = tmp.dir / "valid.fst";
  ASSERT_TRUE(db.WriteFst(valid_path).has_value());

  std::ifstream vf(valid_path, std::ios::binary);
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(vf)), std::istreambuf_iterator<char>());
  ASSERT_GT(raw.size(), 350u);

  for (size_t cut : {10ul, 100ul, 329ul, 335ul, raw.size() - 20u, raw.size() - 1u}) {
    const auto tp = tmp.dir / ("trunc_" + std::to_string(cut) + ".fst");
    std::ofstream out(tp, std::ios::binary);
    out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(cut));
    out.close();
    EXPECT_FALSE(WaveDb::LoadFst(tp).has_value()) << "cut=" << cut;
  }

  // Flip bytes near end (corrupting HIER gzip stream)
  {
    std::vector<uint8_t> flipped = raw;
    flipped[flipped.size() - 5u] ^= 0xFFu;
    flipped[flipped.size() - 6u] ^= 0xAAu;
    const auto fp = tmp.dir / "flipped.fst";
    std::ofstream out(fp, std::ios::binary);
    out.write(reinterpret_cast<const char*>(flipped.data()),
              static_cast<std::streamsize>(flipped.size()));
    out.close();
    EXPECT_FALSE(WaveDb::LoadFst(fp).has_value());
  }
}

TEST(SvppFstTest, GtkwaveFst2VcdInteropAndEmptyTrace) {
  TempDir tmp("interop");

  // 1. Empty trace roundtrip (signals declared, 0 transitions)
  {
    WaveDb empty;
    (void)empty.AddSignal("top.a", 1);
    (void)empty.AddSignal("top.b", 8);
    const auto ep = tmp.dir / "empty.fst";
    ASSERT_TRUE(empty.WriteFst(ep).has_value());
    auto loaded = WaveDb::LoadFst(ep);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
    EXPECT_EQ(loaded->Signals().size(), 2u);
    EXPECT_EQ(loaded->TotalTransitions(), 0u);
  }

  // 2. If GTKWave `fst2vcd` is installed on host, verify real external decoder parity!
  if (std::system("command -v fst2vcd >/dev/null 2>&1") == 0) {
    WaveDb db;
    const SignalId s0 = db.AddSignal("top.clk", 1);
    const SignalId s1 = db.AddSignal("top.u0.bus", 13);
    db.RecordTransition(s0, 0, 0, Logic4::Zero(1));
    db.RecordTransition(s1, 0, 0, Logic4::AllX(13));
    db.RecordTransition(s0, 10, 0, Logic4::FromU64(1, 1));
    db.RecordTransition(s1, 10, 0, Logic4::ParseSvLiteral("13'b1_0101_1010_1100").value());
    db.RecordTransition(s0, 20, 0, Logic4::AllZ(1));
    db.RecordTransition(s1, 20, 0, Logic4::ParseSvLiteral("13'b0_xz10_1111_00z1").value());

    const auto fp = tmp.dir / "interop.fst";
    const auto vp = tmp.dir / "interop_from_gtkwave.vcd";
    ASSERT_TRUE(db.WriteFst(fp).has_value());
    const std::string cmd = "fst2vcd \"" + fp.string() + "\" > \"" + vp.string() + "\" 2>/dev/null";
    ASSERT_EQ(std::system(cmd.c_str()), 0);

    auto via_gtkwave = WaveDb::LoadVcd(vp);
    ASSERT_TRUE(via_gtkwave.has_value()) << via_gtkwave.error().Format();
    const EvidencePacket diff = WaveDb::DiffTraces(db, *via_gtkwave, "*");
    EXPECT_FALSE(diff.first_divergence_time.has_value()) << diff.summary;
  }
}

}  // namespace
