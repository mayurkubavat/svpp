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

TEST(SvppFstTest, RejectsMalformedSlebInt64MinOverflowAndOversizedVarLen) {
  TempDir tmp("malformed_sleb");

  auto append_be64 = [](std::vector<uint8_t>& out, uint64_t v) {
    for (int sh = 56; sh >= 0; sh -= 8) {
      out.push_back(static_cast<uint8_t>((v >> static_cast<unsigned>(sh)) & 0xFFu));
    }
  };
  auto append_uleb = [](std::vector<uint8_t>& out, uint64_t v) {
    do {
      auto b = static_cast<uint8_t>(v & 0x7Fu);
      v >>= 7u;
      if (v != 0u) {
        b = static_cast<uint8_t>(b | 0x80u);
      }
      out.push_back(b);
    } while (v != 0u);
  };
  auto append_block = [&](std::vector<uint8_t>& dst, uint8_t type,
                          const std::vector<uint8_t>& payload) {
    dst.push_back(type);
    append_be64(dst, static_cast<uint64_t>(payload.size()) + 8u);
    dst.insert(dst.end(), payload.begin(), payload.end());
  };
  auto make_hdr = [&]() {
    std::vector<uint8_t> h;
    append_be64(h, 0u);  // start
    append_be64(h, 1u);  // end
    append_be64(h, 0u);  // real_endianness
    append_be64(h, 0u);  // mem
    append_be64(h, 1u);  // scopes
    append_be64(h, 1u);  // vars
    append_be64(h, 1u);  // maxhandle
    append_be64(h, 1u);  // vc blocks
    h.push_back(static_cast<uint8_t>(-9));
    h.insert(h.end(), 128u + 26u + 93u + 1u + 8u, 0u);
    return h;
  };
  auto make_geom = [&](uint64_t width) {
    std::vector<uint8_t> gu;
    append_uleb(gu, width);
    std::vector<uint8_t> gp;
    append_be64(gp, gu.size());
    append_be64(gp, 1u);
    gp.insert(gp.end(), gu.begin(), gu.end());
    return gp;
  };
  auto make_hier = [&](uint64_t var_len) {
    std::vector<uint8_t> hu = {254u, 0u, 't', 0u, 0u, 16u, 0u, 'a', 0u};
    append_uleb(hu, var_len);
    append_uleb(hu, 0u);
    hu.push_back(255u);
    std::vector<uint8_t> hp;
    append_be64(hp, hu.size());
    hp.insert(hp.end(), hu.begin(), hu.end());
    return hp;
  };
  auto make_vcdata = [&](uint8_t btype, const std::vector<uint8_t>& pt_bytes) {
    std::vector<uint8_t> vc;
    append_be64(vc, 0u);
    append_be64(vc, 1u);
    append_be64(vc, 1u);
    append_uleb(vc, 1u);
    append_uleb(vc, 1u);
    append_uleb(vc, 1u);
    vc.push_back('0');
    append_uleb(vc, 1u);
    vc.push_back('Z');
    vc.insert(vc.end(), pt_bytes.begin(), pt_bytes.end());
    append_be64(vc, pt_bytes.size());
    vc.push_back(0u);  // time table: single timestamp 0
    append_be64(vc, 1u);
    append_be64(vc, 1u);
    append_be64(vc, 1u);
    std::vector<uint8_t> out;
    append_block(out, 0u, make_hdr());
    append_block(out, btype, vc);
    append_block(out, 3u, make_geom(1u));
    append_block(out, 4u, make_hier(1u));
    return out;
  };

  // 1. Legacy FST_BL_VCDATA (1) with INT64_MIN SLEB128 in position table (must not UBSan-overflow).
  {
    const std::vector<uint8_t> sleb_int64_min = {0x80, 0x80, 0x80, 0x80, 0x80,
                                                 0x80, 0x80, 0x80, 0x80, 0x7F};
    const auto bytes = make_vcdata(1u, sleb_int64_min);
    const auto p = tmp.dir / "int64_min.fst";
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    f.close();
    EXPECT_FALSE(WaveDb::LoadFst(p).has_value());
  }

  // 2. Legacy FST_BL_VCDATA (1) with INT64_MAX SLEB128 positive delta (must not overflow).
  {
    const std::vector<uint8_t> sleb_int64_max = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    const auto bytes = make_vcdata(1u, sleb_int64_max);
    const auto p = tmp.dir / "int64_max.fst";
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    f.close();
    EXPECT_FALSE(WaveDb::LoadFst(p).has_value());
  }

  // 3. GEOM width=0 with oversized hierarchy var_len > 65536 (must be rejected).
  {
    std::vector<uint8_t> bytes;
    append_block(bytes, 0u, make_hdr());
    append_block(bytes, 3u, make_geom(0u));
    append_block(bytes, 4u, make_hier(1'000'000u));
    const auto p = tmp.dir / "huge_varlen.fst";
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    f.close();
    EXPECT_FALSE(WaveDb::LoadFst(p).has_value());
  }
}

}  // namespace
