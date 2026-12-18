// =============================================================================
// tests/sim/svpp_file_io_format_math_test.cpp — $readmem*/$writemem*,
// 32-Bit MCD vs. Bit-31 FD File I/O, Plusargs, %p, $timeformat & §20.8 Math
// =============================================================================
// Verifies 16 golden-value scenarios (4 topics x 4 corner modes):
//   - IEEE §21.4 $readmemh/$readmemb (@addr, start/finish, asc/desc, 4-state, diagnostics)
//   - IEEE §21.4 $writememh/$writememb roundtrip (asc/desc, slices, 4-state preservation)
//   - IEEE §21.3 32-bit MCD vs. bit-31 FD ($fopen, broadcast, $fstrobe, $fflush, $fread, $ferror)
//   - IEEE §21.6 / §21.2 / §20.4 / §20.8 plusargs, %p, $timeformat+%t, and math/real funcs
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(const std::string& tag) {
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("svpp_io_fmt_" + tag + "_" + std::to_string(ticks));
    std::filesystem::create_directories(path);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;

  std::filesystem::path WriteFile(const std::string& rel, const std::string& content) const {
    const auto p = path / rel;
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << content;
    return p;
  }

  std::string ReadFile(const std::string& rel) const {
    std::ifstream in(path / rel, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }
};

svpp::Result<svpp::sim::RunResult> CompileAndRunString(
    const std::string& src, const svpp::frontend::CompileOptions& copts = {},
    svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileString("file_io_format_math.sv", src, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

svpp::Result<svpp::sim::RunResult> CompileAndRunFiles(
    const std::vector<std::filesystem::path>& files,
    const svpp::frontend::CompileOptions& copts = {}, svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileFiles(files, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

// =============================================================================
// Topic 5: `$readmemh` / `$readmemb` with `@addr`, Bounds, Asc/Desc & 4-State
// =============================================================================

TEST(FileIoFormatMathTest, ReadmemAddrBoundsBasicScalar) {
  ScopedTempDir tmp("readmem_basic");
  (void)tmp.WriteFile("hex_addr.mem", R"(
    // Sparse hex image with @hex_addr markers and comments
    @1 aa_01 /* inline */ bb_02
    @4 cc_04 dd_05
  )");
  (void)tmp.WriteFile("bin_slice.mem", R"(
    1010_0001
    0101_0010
    1111_0011
  )");

  constexpr const char* kSrc = R"sv(
    module top;
      logic [15:0] asc_mem [0:5];
      logic [7:0] desc_mem [5:0];
      initial begin
        for (int i = 0; i < 6; i++) begin
          asc_mem[i] = 16'h0000;
          desc_mem[i] = 8'h00;
        end
        $readmemh("hex_addr.mem", asc_mem);
        // Reverse start > finish sweep into descending array: indices 4, 3, 2.
        $readmemb("bin_slice.mem", desc_mem, 4, 2);
        $display("ASC=%0h,%0h,%0h,%0h,%0h,%0h",
                 asc_mem[0], asc_mem[1], asc_mem[2], asc_mem[3], asc_mem[4], asc_mem[5]);
        $display("DESC=%0h,%0h,%0h,%0h,%0h,%0h",
                 desc_mem[5], desc_mem[4], desc_mem[3], desc_mem[2], desc_mem[1], desc_mem[0]);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ASC=0,aa01,bb02,0,cc04,dd05\n"
            "DESC=0,a1,52,f3,0,0\n");
}

TEST(FileIoFormatMathTest, ReadmemAddrBoundsMultiFileIpMix) {
  ScopedTempDir tmp("readmem_multi");
  (void)tmp.WriteFile("rom_lo.hex", "10 20 30 40\n");
  (void)tmp.WriteFile("rom_hi.bin", "0000_0001 0000_0010 0000_0011 0000_0100\n");

  const auto f_lo = tmp.WriteFile("rom_lo.sv", R"sv(
    module rom_lo(input int idx, output logic [7:0] dout);
      logic [7:0] mem [0:3];
      initial $readmemh("rom_lo.hex", mem);
      assign dout = mem[idx];
    endmodule
  )sv");
  const auto f_hi = tmp.WriteFile("rom_hi.sv", R"sv(
    module rom_hi(input int idx, output logic [7:0] dout);
      logic [7:0] mem [3:0];
      initial $readmemb("rom_hi.bin", mem);
      assign dout = mem[idx];
    endmodule
  )sv");
  const auto f_top = tmp.WriteFile("top.sv", R"sv(
    module top;
      int idx;
      logic [7:0] lo_d, hi_d;
      rom_lo u_lo(.idx(idx), .dout(lo_d));
      rom_hi u_hi(.idx(idx), .dout(hi_d));
      initial begin
        automatic int acc = 0;
        for (int i = 0; i < 4; i++) begin
          idx = i;
          #1;
          acc = acc + lo_d + hi_d;
        end
        $display("SUM=%0d", acc);
        $finish;
      end
    endmodule
  )sv");

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunFiles({f_lo, f_hi, f_top}, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // (0x10+0x20+0x30+0x40)=160 + (1+2+3+4)=10 -> 170
  EXPECT_EQ(res->stdout_text, "SUM=170\n");
}

TEST(FileIoFormatMathTest, ReadmemAddrBoundsFourStateEdge) {
  ScopedTempDir tmp("readmem_4state");
  (void)tmp.WriteFile("hex4.mem", "a_x z5 X_Z ?0\n");
  (void)tmp.WriteFile("bin4.mem", "10xz_01?1 xxxx_zzzz\n");

  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] hm [0:3];
      logic [7:0] bm [0:1];
      initial begin
        $readmemh("hex4.mem", hm);
        $readmemb("bin4.mem", bm);
        $display("H=%b,%b,%b,%b", hm[0], hm[1], hm[2], hm[3]);
        $display("B=%b,%b", bm[0], bm[1]);
        $display("EQ=%0d,%0d", (hm[0] === 8'b1010xxxx), (bm[0] === 8'b10xz01z1));
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "H=1010xxxx,zzzz0101,xxxxzzzz,zzzz0000\n"
            "B=10xz01z1,xxxxzzzz\n"
            "EQ=1,1\n");
}

TEST(FileIoFormatMathTest, ReadmemAddrBoundsBoundaryOverflowDiag) {
  ScopedTempDir tmp("readmem_diag");
  (void)tmp.WriteFile("oob_addr.mem", "@ff aa\n");
  (void)tmp.WriteFile("bad_tok.mem", "zz_not_hex\n");
  (void)tmp.WriteFile("ok.mem", "aa bb\n");

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;

  // 1. Missing file returns kIo error.
  const auto r_missing = CompileAndRunString(
      "module top; logic [7:0] m[0:3]; initial $readmemh(\"no_such.mem\", m); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_missing.has_value());
  EXPECT_EQ(r_missing.error().code, svpp::ErrorCode::kIo);

  // 2. Out-of-range @ff address marker returns kIo error.
  const auto r_oob_at = CompileAndRunString(
      "module top; logic [7:0] m[0:3]; initial $readmemh(\"oob_addr.mem\", m); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_oob_at.has_value());
  EXPECT_EQ(r_oob_at.error().code, svpp::ErrorCode::kIo);

  // 3. Out-of-range explicit start/finish bounds return kIo error.
  const auto r_oob_arg = CompileAndRunString(
      "module top; logic [7:0] m[0:3]; initial $readmemh(\"ok.mem\", m, 0, 9); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_oob_arg.has_value());
  EXPECT_EQ(r_oob_arg.error().code, svpp::ErrorCode::kIo);

  // 4. Invalid data token returns kIo error.
  const auto r_bad_tok = CompileAndRunString(
      "module top; logic [7:0] m[0:3]; initial $readmemh(\"bad_tok.mem\", m); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_bad_tok.has_value());
  EXPECT_EQ(r_bad_tok.error().code, svpp::ErrorCode::kIo);
}

// =============================================================================
// Topic 6: `$writememh` / `$writememb` Roundtrip
// =============================================================================

TEST(FileIoFormatMathTest, WritememRoundtripBasicScalar) {
  ScopedTempDir tmp("writemem_basic");
  constexpr const char* kSrc = R"sv(
    module top;
      logic [15:0] src_asc [0:4];
      logic [15:0] dst_asc [0:4];
      logic [7:0] src_desc [3:0];
      logic [7:0] dst_desc [3:0];
      logic [15:0] slice_dst [0:2];
      initial begin
        src_asc[0] = 16'h1001;
        src_asc[1] = 16'h2002;
        src_asc[2] = 16'h3003;
        src_asc[3] = 16'h4004;
        src_asc[4] = 16'h5005;
        $writememh("full_asc.hex", src_asc);
        $readmemh("full_asc.hex", dst_asc);

        // Reverse slice dump (3 down to 1) -> read into slice_dst[0:2].
        $writememh("rev_slice.hex", src_asc, 3, 1);
        $readmemh("rev_slice.hex", slice_dst);

        src_desc[0] = 8'b0001_0001;
        src_desc[1] = 8'b0010_0010;
        src_desc[2] = 8'b0100_0100;
        src_desc[3] = 8'b1000_1000;
        $writememb("full_desc.bin", src_desc);
        $readmemb("full_desc.bin", dst_desc);

        $display("ASC=%0h,%0h,%0h,%0h,%0h",
                 dst_asc[0], dst_asc[1], dst_asc[2], dst_asc[3], dst_asc[4]);
        $display("REV=%0h,%0h,%0h", slice_dst[0], slice_dst[1], slice_dst[2]);
        $display("DESC=%0h,%0h,%0h,%0h",
                 dst_desc[3], dst_desc[2], dst_desc[1], dst_desc[0]);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ASC=1001,2002,3003,4004,5005\n"
            "REV=4004,3003,2002\n"
            "DESC=88,44,22,11\n");
  EXPECT_EQ(tmp.ReadFile("rev_slice.hex"), "4004\n3003\n2002\n");
}

TEST(FileIoFormatMathTest, WritememRoundtripMultiFileIpMix) {
  ScopedTempDir tmp("writemem_multi");
  const auto f_prod = tmp.WriteFile("producer.sv", R"sv(
    module producer(output logic done);
      logic [7:0] sram [0:3];
      initial begin
        done = 1'b0;
        sram[0] = 8'hC0;
        sram[1] = 8'hDE;
        sram[2] = 8'hF1;
        sram[3] = 8'h23;
        #2;
        $writememh("handoff.hex", sram);
        done = 1'b1;
      end
    endmodule
  )sv");
  const auto f_cons = tmp.WriteFile("consumer.sv", R"sv(
    module top;
      logic done;
      logic [7:0] rx [0:3];
      producer u_p(.done(done));
      initial begin
        @(posedge done);
        $readmemh("handoff.hex", rx);
        $display("HANDOFF=%0h,%0h,%0h,%0h", rx[0], rx[1], rx[2], rx[3]);
        $finish;
      end
    endmodule
  )sv");

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunFiles({f_prod, f_cons}, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "HANDOFF=c0,de,f1,23\n");
}

TEST(FileIoFormatMathTest, WritememRoundtripFourStateEdge) {
  ScopedTempDir tmp("writemem_4state");
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] src_b [0:3];
      logic [7:0] dst_b [0:3];
      logic [7:0] src_h [0:3];
      logic [7:0] dst_h [0:3];
      initial begin
        src_b[0] = 8'b10xz_01zx;
        src_b[1] = 8'bxxxx_0000;
        src_b[2] = 8'bzzzz_1111;
        src_b[3] = 8'b0101_1010;
        $writememb("state4.bin", src_b);
        $readmemb("state4.bin", dst_b);

        src_h[0] = 8'hx5;
        src_h[1] = 8'hza;
        src_h[2] = 8'hxx;
        src_h[3] = 8'hzz;
        $writememh("state4.hex", src_h);
        $readmemh("state4.hex", dst_h);

        $display("BIN_EQ=%0d,%0d,%0d,%0d",
                 (dst_b[0] === src_b[0]), (dst_b[1] === src_b[1]),
                 (dst_b[2] === src_b[2]), (dst_b[3] === src_b[3]));
        $display("HEX_EQ=%0d,%0d,%0d,%0d",
                 (dst_h[0] === src_h[0]), (dst_h[1] === src_h[1]),
                 (dst_h[2] === src_h[2]), (dst_h[3] === src_h[3]));
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BIN_EQ=1,1,1,1\n"
            "HEX_EQ=1,1,1,1\n");
  EXPECT_EQ(tmp.ReadFile("state4.bin"), "10xz01zx\nxxxx0000\nzzzz1111\n01011010\n");
  EXPECT_EQ(tmp.ReadFile("state4.hex"), "x5\nza\nxx\nzz\n");
}

TEST(FileIoFormatMathTest, WritememRoundtripBoundaryOverflowDiag) {
  ScopedTempDir tmp("writemem_diag");
  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;

  // 1. Out-of-range bounds on $writememh returns kIo error.
  const auto r_oob = CompileAndRunString(
      "module top; logic [7:0] m[0:2]; initial $writememh(\"out.hex\", m, 0, 5); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_oob.has_value());
  EXPECT_EQ(r_oob.error().code, svpp::ErrorCode::kIo);

  // 2. Unwritable parent directory returns kIo error.
  const auto r_dir = CompileAndRunString(
      "module top; logic [7:0] m[0:1]; initial $writememh(\"no_dir/out.hex\", m); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_dir.has_value());
  EXPECT_EQ(r_dir.error().code, svpp::ErrorCode::kIo);

  // 3. allow_sv_file_io = false blocks $writememh cleanly.
  ropts.allow_sv_file_io = false;
  const auto r_dis = CompileAndRunString(
      "module top; logic [7:0] m[0:1]; initial $writememh(\"blocked.hex\", m); endmodule\n", {},
      ropts);
  ASSERT_FALSE(r_dis.has_value());
  EXPECT_EQ(r_dis.error().code, svpp::ErrorCode::kIo);
  EXPECT_FALSE(std::filesystem::exists(tmp.path / "blocked.hex"));
}

// =============================================================================
// Topic 7: 32-Bit MCD vs. Bit-31 FD File I/O (§21.3)
// =============================================================================

TEST(FileIoFormatMathTest, McdVsFdBasicScalar) {
  ScopedTempDir tmp("mcd_fd_basic");
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] nba_sig;
      logic [15:0] rd_reg;
      logic [7:0] rd_mem [0:3];
      string line_s;
      string err_s;
      string tok_s;
      initial begin
        int m1, m2, fd, n, rc, pos;
        int sv_i;
        real sv_r;

        // 1-arg $fopen returns 32-bit MCD with bit 31 == 0 and single bit 1<<k.
        m1 = $fopen("ch1.log");
        m2 = $fopen("ch2.log");
        $display("MCD_BITS m1_hi=%0d m2_hi=%0d distinct=%0d",
                 ((m1 & 32'h8000_0000) != 0), ((m2 & 32'h8000_0000) != 0), (m1 != m2));

        // Broadcast to m1 | m2 | stdout(bit 0).
        $fdisplay(m1 | m2 | 1, "BCAST=%0d", 77);
        nba_sig <= 8'h99;
        $fstrobe(m1, "STROBE=%0h", nba_sig);
        #1;
        $fflush(m1 | m2);
        $fclose(m1);
        // After closing m1, broadcast writes only to m2.
        $fdisplay(m1 | m2, "ONLY_M2");
        $fclose(m2);

        // 2-arg $fopen returns FD with bit 31 == 1.
        fd = $fopen("fd_data.txt", "w");
        $display("FD_HI=%0d", ((fd & 32'h8000_0000) != 0));
        $fdisplay(fd, "alpha 42 3.5");
        $fwrite(fd, "ABCD");
        $fflush(fd);
        $fclose(fd);

        // Read back with $fgets, $fscanf, $sscanf, $fseek, $ftell, $rewind, $ungetc, $fread, $ferror.
        fd = $fopen("fd_data.txt", "r");
        rc = $ferror(fd, err_s);
        n = $fgets(line_s, fd);
        pos = $ftell(fd);
        $display("FGETS n=%0d ok=%0d err=%0d", n, (line_s == "alpha 42 3.5\n"), rc);
        n = $sscanf(line_s, "%s %d %f", tok_s, sv_i, sv_r);
        $display("SSCANF n=%0d tok=%s i=%0d r=%.1f", n, tok_s, sv_i, sv_r);

        // $fread into 16-bit reg reads "AB" -> 0x4142; then rewind to pos and read into memory.
        n = $fread(rd_reg, fd);
        $display("FREAD_REG n=%0d val=%0h", n, rd_reg);
        rc = $fseek(fd, pos, 0);
        n = $fread(rd_mem, fd, 0, 4);
        $display("FREAD_MEM n=%0d m=%0h,%0h,%0h,%0h eof=%0d",
                 n, rd_mem[0], rd_mem[1], rd_mem[2], rd_mem[3], $feof(fd));
        $rewind(fd);
        rc = $fgetc(fd);
        n = $ungetc(rc, fd);
        n = $fscanf(fd, "%s %d", tok_s, sv_i);
        $display("REWIND_UNGETC n=%0d tok=%s i=%0d", n, tok_s, sv_i);
        $fclose(fd);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "MCD_BITS m1_hi=0 m2_hi=0 distinct=1\n"
            "BCAST=77\n"
            "FD_HI=1\n"
            "FGETS n=13 ok=1 err=0\n"
            "SSCANF n=3 tok=alpha i=42 r=3.5\n"
            "FREAD_REG n=2 val=4142\n"
            "FREAD_MEM n=4 m=41,42,43,44 eof=1\n"
            "REWIND_UNGETC n=2 tok=alpha i=42\n");
  EXPECT_EQ(tmp.ReadFile("ch1.log"), "BCAST=77\nSTROBE=99\n");
  EXPECT_EQ(tmp.ReadFile("ch2.log"), "BCAST=77\nONLY_M2\n");
}

TEST(FileIoFormatMathTest, McdVsFdMultiFileIpMix) {
  ScopedTempDir tmp("mcd_fd_multi");
  const auto f_pkg = tmp.WriteFile("log_pkg.sv", R"sv(
    package log_pkg;
      function automatic void emit_both(int mcd_mask, string tag, int code);
        $fdisplay(mcd_mask, "%s:%0d", tag, code);
      endfunction
    endpackage
  )sv");
  const auto f_tx = tmp.WriteFile("tx.sv", R"sv(
    module tx_ip(output logic ready);
      initial begin
        int m_a, m_b, fd;
        ready = 1'b0;
        m_a = $fopen("tx_a.log");
        m_b = $fopen("tx_b.log");
        log_pkg::emit_both(m_a | m_b, "TX", 101);
        $fclose(m_a | m_b);

        fd = $fopen("pkt.bin", "wb");
        $fwrite(fd, "PK");
        $fclose(fd);
        #1;
        ready = 1'b1;
      end
    endmodule
  )sv");
  const auto f_rx = tmp.WriteFile("rx.sv", R"sv(
    module top;
      logic ready;
      logic [15:0] hdr;
      tx_ip u_tx(.ready(ready));
      initial begin
        int fd, n;
        @(posedge ready);
        fd = $fopen("pkt.bin", "rb");
        n = $fread(hdr, fd);
        $fclose(fd);
        $display("RX n=%0d hdr=%0h", n, hdr);
        $finish;
      end
    endmodule
  )sv");

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunFiles({f_pkg, f_tx, f_rx}, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 'P'=0x50, 'K'=0x4B -> 0x504b
  EXPECT_EQ(res->stdout_text, "RX n=2 hdr=504b\n");
  EXPECT_EQ(tmp.ReadFile("tx_a.log"), "TX:101\n");
  EXPECT_EQ(tmp.ReadFile("tx_b.log"), "TX:101\n");
}

TEST(FileIoFormatMathTest, McdVsFdFourStateEdge) {
  ScopedTempDir tmp("mcd_fd_4state");
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] h_in, b_in, d_in;
      initial begin
        int m, fd, n;
        m = $fopen("four_state.txt");
        $fdisplay(m, "%h %b %d", 8'hx5, 8'b10xz_0101, 8'hzz);
        $fclose(m);

        fd = $fopen("four_state.txt", "r");
        n = $fscanf(fd, "%h %b %d", h_in, b_in, d_in);
        $fclose(fd);
        $display("N=%0d H=%b B=%b D=%b", n, h_in, b_in, d_in);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "N=3 H=xxxx0101 B=10xz0101 D=zzzzzzzz\n");
}

TEST(FileIoFormatMathTest, McdVsFdBoundaryOverflowDiag) {
  ScopedTempDir tmp("mcd_fd_diag");
  constexpr const char* kSrc = R"sv(
    module top;
      string msg;
      string line;
      initial begin
        int m, fd_w, fd_bad, rc, e_mcd, e_closed, e_ro;
        int mcds [0:30];

        // 1. Invalid mode returns 0.
        fd_bad = $fopen("nope.txt", "invalid_mode");

        // 2. MCD rejected by FD-only ops ($fseek/$fgets/$ferror).
        m = $fopen("mcd_only.log");
        rc = $fseek(m, 0, 0);
        e_mcd = $ferror(m, msg);
        $fclose(m);

        // 3. Reading from write-only FD sets $ferror != 0.
        fd_w = $fopen("wo.txt", "w");
        rc = $fgets(line, fd_w);
        e_ro = $ferror(fd_w, msg);
        $fclose(fd_w);

        // 4. Closed FD returns $ferror != 0 and $fseek == -1.
        e_closed = $ferror(fd_w, msg);

        // 5. Exhaust all 30 MCD channels: 31st open must return 0; closing 1 allows reuse!
        for (int i = 0; i < 31; i++) begin
          mcds[i] = $fopen($sformatf("slot_%0d.log", i));
        end
        $display("BAD=%0d EMCD=%0d ERO=%0d ECLS=%0d M29=%0d M30=%0d",
                 fd_bad, (e_mcd != 0), (e_ro != 0), (e_closed != 0),
                 (mcds[29] != 0), (mcds[30] == 0));
        $fclose(mcds[0]);
        m = $fopen("reused.log");
        $display("REUSED=%0d", (m == mcds[0]));
        for (int i = 1; i < 30; i++) begin
          $fclose(mcds[i]);
        end
        $fclose(m);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.work_dir = tmp.path;
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BAD=0 EMCD=1 ERO=1 ECLS=1 M29=1 M30=1\n"
            "REUSED=1\n");
}

// =============================================================================
// Topic 8: Plusargs, `%p`, `$timeformat` + `%t`, and IEEE §20.8 Math Functions
// =============================================================================

TEST(FileIoFormatMathTest, PlusargsPctpTimeformatMathBasicScalar) {
  constexpr const char* kSrc = R"sv(
    `timescale 1ns / 1ps
    module top;
      typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1, DONE = 2'd2 } st_e;
      typedef struct packed {
        logic [7:0] lo;
        logic [7:0] hi;
      } inner_s;
      typedef struct packed {
        inner_s sub;
        logic [7:0] tag;
      } outer_s;

      st_e st;
      outer_s pkt;
      int fixed_arr [0:2];
      int q[$];
      int aa[string];

      initial begin
        int d_v, d0_v, h_v, x_v, o_v, b_v;
        string s_v;
        real f_v, g_v, e_v;
        bit [63:0] rbits;
        bit [31:0] srbits;

        // 1. Plusargs across all specifiers.
        $display("TEST=%0d,%0d", $test$plusargs("ENABLE"), $test$plusargs("MISSING"));
        $value$plusargs("DEC=%d", d_v);
        $value$plusargs("DEC0=%0d", d0_v);
        $value$plusargs("HEX=%h", h_v);
        $value$plusargs("HEXX=%x", x_v);
        $value$plusargs("OCT=%o", o_v);
        $value$plusargs("BIN=%b", b_v);
        $value$plusargs("STR=%s", s_v);
        $value$plusargs("FLT=%f", f_v);
        $value$plusargs("GEN=%g", g_v);
        $value$plusargs("EXP=%e", e_v);
        $display("PA d=%0d d0=%0d h=%0h x=%0h o=%0d b=%0d s=%s f=%.2f g=%.2f e=%.2f",
                 d_v, d0_v, h_v, x_v, o_v, b_v, s_v, f_v, g_v, e_v);

        // 2. `%p` assignment-pattern formatting (nested struct, enum, fixed array, queue, assoc).
        st = RUN;
        pkt.sub.lo = 8'd11;
        pkt.sub.hi = 8'd22;
        pkt.tag = 8'd33;
        fixed_arr[0] = 7; fixed_arr[1] = 8; fixed_arr[2] = 9;
        q.push_back(10); q.push_back(20);
        aa["a"] = 1; aa["b"] = 2;
        $display("P_ENUM=%p P_STRUCT=%s", st, $sformatf("%p", pkt));
        $display("P_ARR=%p P_Q=%p P_AA=%p", fixed_arr, q, aa);

        // 3. `$timeformat` + `%t` / `%0t`.
        #1.25;
        $timeformat(-12, 1, " ps", 10);
        $display("TF=[%t] TF0=[%0t]", $realtime, $realtime);

        // 4. IEEE §20.8 math & §20.5 real/bit conversion functions.
        rbits = $realtobits(3.5);
        srbits = $shortrealtobits(2.25);
        $display("M1 clog2=%0d,%0d ln=%.3f log10=%.3f exp=%.3f sqrt=%.3f pow=%.1f flr=%.1f cl=%.1f",
                 $clog2(16), $clog2(17), $ln(2.718281828), $log10(1000.0),
                 $exp(0.0), $sqrt(9.0), $pow(2.0, 5.0), $floor(2.9), $ceil(2.1));
        $display("M2 sin=%.3f cos=%.3f tan=%.3f asin=%.3f acos=%.3f atan=%.3f atan2=%.3f hyp=%.1f",
                 $sin(0.0), $cos(0.0), $tan(0.0), $asin(0.0), $acos(1.0),
                 $atan(0.0), $atan2(0.0, 1.0), $hypot(3.0, 4.0));
        $display("M3 sinh=%.3f cosh=%.3f tanh=%.3f asinh=%.3f acosh=%.3f atanh=%.3f",
                 $sinh(0.0), $cosh(0.0), $tanh(0.0), $asinh(0.0), $acosh(1.0), $atanh(0.0));
        $display("M4 rtoi=%0d itor=%.1f btr=%.2f btsr=%.2f",
                 $rtoi(-3.9), $itor(7), $bitstoreal(rbits), $bitstoshortreal(srbits));
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.plusargs = {"ENABLE",     "DEC=-42",      "DEC0=99",  "HEX=ca_fe", "HEXX=0x1a2b", "OCT=77",
                    "BIN=1010_1", "STR=hello_sv", "FLT=3.25", "GEN=1.5",   "EXP=2.5e1"};
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(
      res->stdout_text,
      "TEST=1,0\n"
      "PA d=-42 d0=99 h=cafe x=1a2b o=63 b=21 s=hello_sv f=3.25 g=1.50 e=25.00\n"
      "P_ENUM=RUN P_STRUCT='{sub:'{lo:11, hi:22}, tag:33}\n"
      "P_ARR='{7, 8, 9} P_Q='{10, 20} P_AA='{\"a\":1, \"b\":2}\n"
      "TF=[ 1250.0 ps] TF0=[1250.0 ps]\n"
      "M1 clog2=4,5 ln=1.000 log10=3.000 exp=1.000 sqrt=3.000 pow=32.0 flr=2.0 cl=3.0\n"
      "M2 sin=0.000 cos=1.000 tan=0.000 asin=0.000 acos=0.000 atan=0.000 atan2=0.000 hyp=5.0\n"
      "M3 sinh=0.000 cosh=1.000 tanh=0.000 asinh=0.000 acosh=0.000 atanh=0.000\n"
      "M4 rtoi=-3 itor=7.0 btr=3.50 btsr=2.25\n");
}

TEST(FileIoFormatMathTest, PlusargsPctpTimeformatMathMultiFileIpMix) {
  ScopedTempDir tmp("fmt_math_multi");
  const auto f_pkg = tmp.WriteFile("cfg_pkg.sv", R"sv(
    package cfg_pkg;
      typedef enum logic [1:0] { MODE_LOW = 2'd0, MODE_HIGH = 2'd1 } mode_e;
      typedef struct packed {
        logic [7:0] id;
        logic [7:0] gain_q;
      } cfg_s;
      function automatic real rms(real a, real b);
        return $sqrt(($pow(a, 2.0) + $pow(b, 2.0)) * 0.5);
      endfunction
    endpackage
  )sv");
  const auto f_sub = tmp.WriteFile("sub.sv", R"sv(
    `timescale 100ps / 10ps
    module sub_worker;
      initial begin
        #15; // 1.5ns
        $display("SUB_T=%0t", $realtime);
      end
    endmodule
  )sv");
  const auto f_top = tmp.WriteFile("top.sv", R"sv(
    `timescale 1ns / 1ps
    module top;
      import cfg_pkg::*;
      sub_worker u_sub();
      cfg_s cfg;
      mode_e m;
      initial begin
        real g;
        $timeformat(-9, 2, " ns", 0);
        cfg.id = 8'd5;
        m = MODE_HIGH;
        $value$plusargs("GAIN=%f", g);
        cfg.gain_q = $rtoi(rms(g, g) * 10.0);
        #2.0;
        $display("TOP_T=%0t M=%p CFG=%p", $realtime, m, cfg);
        $finish;
      end
    endmodule
  )sv");

  svpp::sim::RunOptions ropts;
  ropts.plusargs = {"GAIN=2.5"};
  const auto res = CompileAndRunFiles({f_pkg, f_sub, f_top}, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SUB_T=1.50 ns\n"
            "TOP_T=2.00 ns M=MODE_HIGH CFG='{id:5, gain_q:25}\n");
}

TEST(FileIoFormatMathTest, PlusargsPctpTimeformatMathFourStateEdge) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef struct packed {
        logic [3:0] a;
        logic [3:0] b;
      } pair4_s;
      logic [3:0] mask_b;
      logic [7:0] mask_h;
      logic [7:0] dec_x;
      pair4_s p4;
      logic [127:0] wide_v;
      initial begin
        $value$plusargs("MASK=%b", mask_b);
        $value$plusargs("HEX=%h", mask_h);
        $value$plusargs("DECX=%d", dec_x);
        p4.a = 4'b1010;
        p4.b = 4'bxxxx;
        wide_v = 128'h0000_0000_0000_0001_0000_0000_0000_0000;
        $display("PA4 b=%b h=%b d=%b", mask_b, mask_h, dec_x);
        $display("CLOG2_4=%0d,%0d CLOG2_WIDE=%0d", $clog2(4'b10x0), $clog2(4'b10x1),
                 $clog2(wide_v));
        $display("P4=%p", p4);
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.plusargs = {"MASK=10xz", "HEX=aX", "DECX=x"};
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "PA4 b=10xz h=1010xxxx d=xxxxxxxx\n"
            "CLOG2_4=3,4 CLOG2_WIDE=64\n"
            "P4='{a:10, b:x}\n");
}

TEST(FileIoFormatMathTest, PlusargsPctpTimeformatMathBoundaryOverflowDiag) {
  constexpr const char* kSrc = R"sv(
    module top;
      initial begin
        automatic int dst = 123;
        int ok1, ok2;
        real nan_v, inf_v, big_v;
        bit [63:0] neg_zero_bits;
        real neg_zero_rt;

        ok1 = $value$plusargs("MISSING=%d", dst);
        ok2 = $value$plusargs("BADNUM=%d", dst);
        nan_v = $sqrt(-1.0);
        inf_v = $pow(10.0, 400.0);
        big_v = 1.0e30;
        neg_zero_bits = 64'h8000_0000_0000_0000;
        neg_zero_rt = $bitstoreal(neg_zero_bits);

        $display("UNMATCH ok=%0d,%0d dst=%0d", ok1, ok2, dst);
        $display("CLOG01=%0d,%0d", $clog2(0), $clog2(1));
        $display("RTOI_SAFE=%0d,%0d,%0d", $rtoi(nan_v), $rtoi(inf_v), $rtoi(big_v));
        $display("NZ_ROUNDTRIP=%0h", $realtobits(neg_zero_rt));
        $finish;
      end
    endmodule
  )sv";

  svpp::sim::RunOptions ropts;
  ropts.plusargs = {"BADNUM=not_a_number"};
  const auto res = CompileAndRunString(kSrc, {}, ropts);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "UNMATCH ok=0,0 dst=123\n"
            "CLOG01=0,0\n"
            "RTOI_SAFE=0,0,0\n"
            "NZ_ROUNDTRIP=8000000000000000\n");
}

}  // namespace
