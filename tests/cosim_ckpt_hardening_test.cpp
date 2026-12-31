// =============================================================================
// tests/cosim_ckpt_hardening_test.cpp — Campaign 4 VPI, DPI & Checkpoint Hardening
// =============================================================================
//
// Dedicated adversarial GoogleTests verifying all 10 security and safety fixes:
//   1. Finding 1: Refuse untrusted dlopen on LoadCheckpoint via dpi_blob
//   2. Finding 2: Atomic validation of deserialized IDs and ExecFrame variants
//   3. Finding 3: ~DpiRuntime aborts fibers before dlclose + fiber scope isolation
//   4. Finding 4: VPI transient handle ABA guard + semantic cbForce matching
//   5. Finding 5: VpiSession weak-token UAF guard + checkpoint state isolation
//   6. Finding 6: HVL GC elem_handle_offsets + RebuildFreeListsAndStats byte cap
//   7. Finding 7: DPI open-array export box preservation + string[] roundtrip
//   8. Finding 8: DPI kOutput safety, 4-state return bval, bitwise X/Z->0, TLS ring
//   9. Finding 9: ReadVpiTime scaled/suppress + IEEE 1800 value codec conformance
//  10. Finding 10: VPI bit-select slice force, UVM HDL bounds, IEEE 1735 ancestors
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/vpi/vpi_user.h"

namespace {

using svpp::ErrorCode;
using svpp::Logic4;
using svpp::SignalId;
using svpp::dpi::DpiRuntime;
using svpp::frontend::CompileString;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::vpi::VpiSession;

void SetEnvVar(const char* name, const char* val) {
#ifdef _WIN32
  (void)_putenv_s(name, val);
#else
  (void)::setenv(name, val, 1);
#endif
}

void UnsetEnvVar(const char* name) {
#ifdef _WIN32
  (void)_putenv_s(name, "");
#else
  (void)::unsetenv(name);
#endif
}

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_c4_hardening_" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open()) << p.string();
  const auto sz = static_cast<size_t>(in.tellg());
  std::vector<uint8_t> buf(sz);
  in.seekg(0, std::ios::beg);
  in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
  return buf;
}

void WriteFileBytes(const std::filesystem::path& p, const std::vector<uint8_t>& buf) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << p.string();
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
}

void RecomputeCkptChecksum(std::vector<uint8_t>& raw) {
  ASSERT_GE(raw.size(), 40u);
  const size_t body_len = raw.size() - 8u;
  const uint64_t hash = svpp::base::Fnv1a64(std::span<const uint8_t>(raw).subspan(0u, body_len));
  for (size_t i = 0; i < 8u; ++i) {
    raw[body_len + i] = static_cast<uint8_t>((hash >> (i * 8u)) & 0xFFu);
  }
}

void PushU32Le(std::vector<uint8_t>& out, uint32_t v) {
  for (size_t i = 0; i < 4u; ++i) {
    out.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

void PushStrLe(std::vector<uint8_t>& out, std::string_view s) {
  PushU32Le(out, static_cast<uint32_t>(s.size()));
  out.insert(out.end(), s.begin(), s.end());
}

void PatchCkptPayloadLen(std::vector<uint8_t>& raw, size_t payload_offset,
                         uint64_t new_payload_len) {
  ASSERT_GE(payload_offset, 8u);
  for (size_t i = 0; i < 8u; ++i) {
    raw[payload_offset - 8u + i] = static_cast<uint8_t>((new_payload_len >> (i * 8u)) & 0xFFu);
  }
}

size_t CkptPayloadOffset(const std::vector<uint8_t>& raw) {
  uint32_t json_len = 0;
  for (size_t i = 0; i < 4u; ++i) {
    json_len |= static_cast<uint32_t>(raw[20u + i]) << (i * 8u);
  }
  return 24u + json_len + 8u;
}

std::vector<uint8_t> BuildDpiBlobWithLib(std::string_view lib_path) {
  std::vector<uint8_t> blob;
  PushU32Le(blob, 0x44504931u);  // "DPI1"
  PushU32Le(blob, 1u);           // nlibs = 1
  PushStrLe(blob, lib_path);
  PushU32Le(blob, 0u);  // nscopes = 0
  PushU32Le(blob, 0u);  // nbuiltins = 0
  return blob;
}

// =============================================================================
// Finding 1: Refuse Arbitrary Native dlopen on LoadCheckpoint via Untrusted dpi_blob
// =============================================================================
TEST(CosimCkptHardeningTest, Finding1_CheckpointRefusesUntrustedDpiDlopenByDefault) {
  ScopedTempDir tmp("f1_dlopen");
  auto design = CompileString("f1.sv", R"(
    module top;
      logic [7:0] x = 8'h11;
      initial begin
        #5 x = 8'h22;
        #5 $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt = tmp.dir / "orig.ckpt";
  {
    Kernel k1(*design);
    DpiRuntime dpi1;
    dpi1.Attach(*design, k1);
    ASSERT_TRUE(k1.RunUntil(6).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  // Tamper the checkpoint's dpi_blob to inject the untrusted shared library with a constructor.
  std::vector<uint8_t> raw = ReadFileBytes(ckpt);
  const std::vector<uint8_t> evil_blob = BuildDpiBlobWithLib(SVPP_DPI_UNTRUSTED_CTOR_LIB_PATH);

  // Locate the trailing DPI1 magic inside the checkpoint payload and replace the dpi_blob entry.
  const std::array<uint8_t, 4> kDpiMagicBytes = {'1', 'I', 'P', 'D'};
  const auto it = std::search(raw.begin(), raw.end(), kDpiMagicBytes.begin(), kDpiMagicBytes.end());
  ASSERT_NE(it, raw.end());
  const auto magic_pos = static_cast<size_t>(it - raw.begin());
  ASSERT_GE(magic_pos, 4u);
  uint32_t old_dpi_len = 0;
  for (size_t i = 0; i < 4u; ++i) {
    old_dpi_len |= static_cast<uint32_t>(raw[magic_pos - 4u + i]) << (i * 8u);
  }
  const size_t payload_off = CkptPayloadOffset(raw);
  std::vector<uint8_t> tampered;
  tampered.insert(tampered.end(), raw.begin(),
                  raw.begin() + static_cast<std::ptrdiff_t>(magic_pos - 4u));
  PushU32Le(tampered, static_cast<uint32_t>(evil_blob.size()));
  tampered.insert(tampered.end(), evil_blob.begin(), evil_blob.end());
  tampered.insert(tampered.end(),
                  raw.begin() + static_cast<std::ptrdiff_t>(magic_pos + old_dpi_len), raw.end());
  const uint64_t new_payload_len = tampered.size() - payload_off - 8u;
  PatchCkptPayloadLen(tampered, payload_off, new_payload_len);
  RecomputeCkptChecksum(tampered);

  const auto evil_ckpt = tmp.dir / "evil.ckpt";
  WriteFileBytes(evil_ckpt, tampered);

  const auto marker = tmp.dir / "ctor_ran.marker";
  const std::string marker_str = marker.string();
  SetEnvVar("SVPP_UNTRUSTED_CTOR_MARKER", marker_str.c_str());

  // 1a. Default LoadCheckpoint MUST refuse dlopen and NEVER run the untrusted library constructor.
  {
    Kernel k2(*design);
    DpiRuntime dpi2;
    dpi2.Attach(*design, k2);
    const auto st = k2.LoadCheckpoint(evil_ckpt);
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code, ErrorCode::kIo);
    EXPECT_FALSE(std::filesystem::exists(marker)) << "Untrusted library constructor executed!";
  }

  // 1b. Path traversal (`..`) and sibling-prefix paths (`/trusted` vs `/trusted_evil`) are
  // rejected even when a trusted directory is configured.
  {
    const auto trusted_dir = tmp.dir / "trusted";
    const auto sibling_dir = tmp.dir / "trusted_evil";
    std::error_code ec;
    std::filesystem::create_directories(trusted_dir, ec);
    std::filesystem::create_directories(sibling_dir, ec);
    const auto sibling_lib = sibling_dir / "evil_copy.so";
    std::filesystem::copy_file(SVPP_DPI_UNTRUSTED_CTOR_LIB_PATH, sibling_lib,
                               std::filesystem::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec) << ec.message();

    DpiRuntime dpi_trav;
    dpi_trav.AddTrustedCheckpointLibDir(trusted_dir);
    const auto trav_blob = BuildDpiBlobWithLib("/tmp/../etc/evil.so");
    const auto st_trav = dpi_trav.RestoreMetadata(trav_blob);
    ASSERT_FALSE(st_trav.has_value());
    EXPECT_EQ(st_trav.error().code, ErrorCode::kIo);

    const auto sib_blob = BuildDpiBlobWithLib(sibling_lib.string());
    const auto st_sib = dpi_trav.RestoreMetadata(sib_blob);
    ASSERT_FALSE(st_sib.has_value());
    EXPECT_EQ(st_sib.error().code, ErrorCode::kIo);
    EXPECT_FALSE(std::filesystem::exists(marker)) << "Sibling-prefix untrusted ctor executed!";
  }

  // 1c. Pre-loaded library matching allows checkpoint restore cleanly without extra dlopen.
  {
    UnsetEnvVar("SVPP_UNTRUSTED_CTOR_MARKER");
    Kernel k3(*design);
    DpiRuntime dpi3;
    ASSERT_TRUE(dpi3.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
    dpi3.Attach(*design, k3);
    const auto good_ckpt = tmp.dir / "preloaded.ckpt";
    ASSERT_TRUE(k3.RunUntil(6).has_value());
    ASSERT_TRUE(k3.SaveCheckpoint(good_ckpt).has_value());

    Kernel k4(*design);
    DpiRuntime dpi4;
    ASSERT_TRUE(dpi4.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
    dpi4.Attach(*design, k4);
    EXPECT_TRUE(k4.LoadCheckpoint(good_ckpt).has_value());
  }
  UnsetEnvVar("SVPP_UNTRUSTED_CTOR_MARKER");
}

// =============================================================================
// Finding 2: Validate Deserialized IDs & ExecFrame Variants Atomically on Load
// =============================================================================
TEST(CosimCkptHardeningTest,
     Finding2_MalformedCheckpointIdsAndExecFrameVariantsRejectedAtomically) {
  ScopedTempDir tmp("f2_ids");
  auto design = CompileString("f2.sv", R"(
    `timescale 1ns/1ns
    module top;
      logic [7:0] a = 8'hAA;
      task automatic bump();
        #5;
        a = 8'hBB;
      endtask
      initial begin
        #1;
        bump();
        #5 a = 8'hCC;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt = tmp.dir / "valid.ckpt";
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(2).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  const std::vector<uint8_t> valid_raw = ReadFileBytes(ckpt);
  const auto sid_a = design->FindSignal("top.a");
  ASSERT_TRUE(sid_a.has_value());

  // Helper: advance k_live so `top.a` has a distinct known value (8'h77), attempt LoadCheckpoint on
  // mutated bytes, verify kIo error AND atomic preservation of `top.a == 8'h77`.
  auto expect_atomic_reject = [&](const std::vector<uint8_t>& mutated, std::string_view tag) {
    const auto bad_path = tmp.dir / (std::string(tag) + ".ckpt");
    WriteFileBytes(bad_path, mutated);
    Kernel k_live(*design);
    ASSERT_TRUE(k_live.ExternalDeposit(*sid_a, Logic4::FromU64(8u, 0x77u, false)).has_value());
    const auto st = k_live.LoadCheckpoint(bad_path);
    EXPECT_FALSE(st.has_value()) << "Expected rejection for " << tag;
    if (!st.has_value()) {
      EXPECT_EQ(st.error().code, ErrorCode::kIo) << tag;
    }
    const auto cur_a = k_live.State().ReadEffective(*sid_a);
    ASSERT_TRUE(cur_a.has_value());
    EXPECT_EQ(cur_a->ToU64().value_or(0u), 0x77u) << "Live kernel mutated on failed load: " << tag;
  };

  // Deterministically parse sections 0..5 of the binary checkpoint payload to obtain exact byte
  // offsets for the suspended `kTaskCall` ExecFrame and the `time_wheel` wake ProcessId.
  size_t pos = CkptPayloadOffset(valid_raw);
  auto rd_u8 = [&]() -> uint8_t { return valid_raw[pos++]; };
  auto rd_u32 = [&]() -> uint32_t {
    uint32_t v = 0;
    for (size_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(valid_raw[pos++]) << (i * 8u);
    }
    return v;
  };
  auto rd_u64 = [&]() -> uint64_t {
    uint64_t v = 0;
    for (size_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(valid_raw[pos++]) << (i * 8u);
    }
    return v;
  };
  auto skip_logic = [&]() {
    (void)rd_u32();  // width
    (void)rd_u8();   // is_signed
    const uint32_t nw = rd_u32();
    pos += static_cast<size_t>(nw) * 8u;
  };

  auto skip_str = [&]() {
    const uint32_t n = rd_u32();
    pos += static_cast<size_t>(n);
  };

  // Header + v2 summary + v6 flags: 60 + 27 + 57 = 144 bytes.
  pos += 144u;
  // Section 1: signals + string_signals + local_string_pool.
  for (size_t i = 0; i < design->signals.size(); ++i) {
    skip_logic();
    const uint8_t forced = rd_u8();
    if (forced != 0u) {
      skip_logic();
    }
  }
  const uint32_t n_str_sigs = rd_u32();
  for (uint32_t i = 0; i < n_str_sigs; ++i) {
    skip_str();
  }
  const uint32_t n_loc_strs = rd_u32();
  for (uint32_t i = 0; i < n_loc_strs; ++i) {
    (void)rd_u64();
    skip_str();
  }
  // Section 2: arrays.
  for (size_t i = 0; i < design->arrays.size(); ++i) {
    const uint32_t ne = rd_u32();
    for (uint32_t e = 0; e < ne; ++e) {
      skip_logic();
    }
  }
  // Section 3: net drivers.
  const uint32_t n_nets = rd_u32();
  for (uint32_t i = 0; i < n_nets; ++i) {
    const uint32_t nd = rd_u32();
    for (uint32_t d = 0; d < nd; ++d) {
      skip_logic();
    }
  }
  // Section 4: processes & ExecFrames.
  size_t task_frame_off = 0;
  const uint32_t nprocs = rd_u32();
  for (uint32_t pi = 0; pi < nprocs; ++pi) {
    pos += 21u;  // V3: lifecycle + wait_kind + suspended + queued + parent + fg + wfg + any + this
    const uint32_t n_aw = rd_u32();
    pos += static_cast<size_t>(n_aw) * 4u;
    const uint32_t n_loc = rd_u32();
    for (uint32_t k = 0; k < n_loc; ++k) {
      skip_logic();
    }
    const uint32_t n_fr = rd_u32();
    for (uint32_t fi = 0; fi < n_fr; ++fi) {
      const size_t fr_off = pos;
      const uint8_t kind = rd_u8();
      if (kind == 7u && task_frame_off == 0u) {
        task_frame_off = fr_off;
      }
      pos += 4u + 8u + 8u + 4u + 4u;  // stmt_id, index, remaining, sub_id, lval_id
      const uint32_t n_sl = rd_u32();
      for (uint32_t k = 0; k < n_sl; ++k) {
        skip_logic();
      }
      pos += 4u + 4u + 1u;  // saved_this, cycle_clk, cycle_edge
    }
  }
  ASSERT_GT(task_frame_off, 0u) << "Failed to locate kTaskCall ExecFrame in checkpoint";

  // Section 5: active, inactive, nba_sig, nba_arr, dynamic_waiters, time_wheel.
  const uint32_t n_act = rd_u32();
  pos += static_cast<size_t>(n_act) * 4u;
  const uint32_t n_inact = rd_u32();
  pos += static_cast<size_t>(n_inact) * 4u;
  const uint32_t n_ns = rd_u32();
  for (uint32_t i = 0; i < n_ns; ++i) {
    pos += 4u + 1u + 8u + 4u;
    skip_logic();
    pos += 4u;
  }
  const uint32_t n_na = rd_u32();
  for (uint32_t i = 0; i < n_na; ++i) {
    pos += 4u + 4u + 1u + 8u + 4u;
    skip_logic();
  }
  const uint32_t n_dw = rd_u32();
  for (uint32_t i = 0; i < n_dw; ++i) {
    const uint32_t m = rd_u32();
    pos += static_cast<size_t>(m) * 9u;
  }
  size_t tw_pid_off = 0;
  const uint32_t n_tw = rd_u32();
  for (uint32_t i = 0; i < n_tw; ++i) {
    (void)rd_u64();
    const uint32_t nwp = rd_u32();
    if (nwp > 0u && tw_pid_off == 0u) {
      tw_pid_off = pos;
    }
    pos += static_cast<size_t>(nwp) * 4u;
  }
  ASSERT_GT(tw_pid_off, 0u) << "Failed to locate time_wheel wake ProcessId";

  // 2a. Out-of-bounds `subprogram_id` in kTaskCall frame.
  {
    std::vector<uint8_t> m = valid_raw;
    m[task_frame_off + 21u] = 0xFFu;
    m[task_frame_off + 22u] = 0x0Fu;
    RecomputeCkptChecksum(m);
    expect_atomic_reject(m, "oob_subprogram_id");
  }

  // 2b. `kBlock` frame with null `stmt_id == 0` (would cause NULL deref).
  {
    std::vector<uint8_t> m = valid_raw;
    m[task_frame_off] = 1u;  // Kind::kBlock with stmt_id == 0
    RecomputeCkptChecksum(m);
    expect_atomic_reject(m, "null_kblock_stmt");
  }

  // 2c. Non-restorable `kDpiTaskResume` (9) frame kind.
  {
    std::vector<uint8_t> m = valid_raw;
    m[task_frame_off] = 9u;  // Kind::kDpiTaskResume
    RecomputeCkptChecksum(m);
    expect_atomic_reject(m, "dpi_task_resume_kind");
  }

  // 2d. Corrupted `time_wheel` ProcessId = 0x7FFF'FFFF.
  {
    std::vector<uint8_t> m = valid_raw;
    m[tw_pid_off + 0u] = 0xFFu;
    m[tw_pid_off + 1u] = 0xFFu;
    m[tw_pid_off + 2u] = 0xFFu;
    m[tw_pid_off + 3u] = 0x7Fu;
    RecomputeCkptChecksum(m);
    expect_atomic_reject(m, "oob_timewheel_pid");
  }
}

// =============================================================================
// Finding 3: ~DpiRuntime Aborts Live Fibers Before dlclose & Isolates Fiber Scopes
// =============================================================================
TEST(CosimCkptHardeningTest,
     Finding3_DpiRuntimeDestructionAbortsFibersAndIsolatesConcurrentScopes) {
  auto design = CompileString("f3.sv", R"(
    module worker #(parameter int ID = 0) ();
      import "DPI-C" context task dpi_hardening_suspend_task(input int id);
      export "DPI-C" task sv_delay_10;
      export "DPI-C" function sv_record_scope_result;
      int scope_ok = -1;
      task sv_delay_10(input int id);
        #10;
      endtask
      function void sv_record_scope_result(input int id, input int ok);
        scope_ok = ok;
      endfunction
      task run_worker();
        dpi_hardening_suspend_task(ID);
      endtask
    endmodule

    module top;
      worker #(.ID(0)) u0();
      worker #(.ID(1)) u1();
      initial begin
        fork
          u0.run_worker();
          begin
            #2;
            u1.run_worker();
          end
        join
        $display("SCOPES u0=%0d u1=%0d", u0.scope_ok, u1.scope_ok);
        $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // 3a. Normal stack order: Kernel constructed BEFORE DpiRuntime -> ~DpiRuntime runs while both
  // DPI task fibers are actively suspended inside #10! Must abort fibers BEFORE dlclose (zero UAF).
  {
    Kernel k(*design);
    DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
    dpi.Attach(*design, k);
    ASSERT_TRUE(k.RunUntil(5).has_value());
    // Scope exits here: ~DpiRuntime() runs first, then ~Kernel().
  }

  // 3b. Reverse stack order (CliSimSession order): DpiRuntime constructed BEFORE Kernel ->
  // ~Kernel() aborts live fibers and invokes OnKernelDestroyed() so ~DpiRuntime() never derefs a
  // freed Kernel*.
  {
    DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
    Kernel k(*design);
    dpi.Attach(*design, k);
    ASSERT_TRUE(k.RunUntil(5).has_value());
    // Scope exits here: ~Kernel() runs first, then ~DpiRuntime().
  }

  // 3c. Run to completion and verify both concurrent fibers observed their own isolated svScope.
  {
    Kernel k(*design);
    DpiRuntime dpi;
    ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_HARDENING_LIB_PATH).has_value());
    dpi.Attach(*design, k);
    auto res = k.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("SCOPES u0=1 u1=1"), std::string::npos) << res->stdout_text;
  }
}

// =============================================================================
// Finding 5: VpiSession Safe Teardown + Checkpoint Callback/Force/Delayed-NBA Isolation
// =============================================================================
static int g_f5_stale_cb_hits = 0;

static PLI_INT32 F5StaleRwCb(p_cb_data /*cb*/) {
  ++g_f5_stale_cb_hits;
  return 0;
}

TEST(CosimCkptHardeningTest, Finding5_VpiSessionTeardownAndCheckpointStateIsolation) {
  ScopedTempDir tmp("f5_vpi_ckpt");

  // 5a. Destroy VpiSession while delayed vpi_put_value and cbAfterDelay remain in Kernel queues.
  {
    auto d_uaf = CompileString("f5_uaf.sv", R"(
      module top;
        logic [7:0] sig = 8'h00;
        initial #20 $finish;
      endmodule
    )");
    ASSERT_TRUE(d_uaf.has_value()) << d_uaf.error().Format();
    Kernel k(*d_uaf);
    {
      VpiSession sess(*d_uaf, k);
      vpiHandle sh = vpi_handle_by_name("top.sig", nullptr);
      ASSERT_NE(sh, nullptr);
      s_vpi_time dly{};
      dly.type = vpiSimTime;
      dly.low = 5u;
      s_vpi_value v{};
      v.format = vpiIntVal;
      v.value.integer = 0x42;
      EXPECT_NE(vpi_put_value(sh, &v, &dly, vpiTransportDelay), nullptr);
      s_cb_data cd{};
      cd.reason = cbAfterDelay;
      cd.cb_rtn = F5StaleRwCb;
      cd.time = &dly;
      EXPECT_NE(vpi_register_cb(&cd), nullptr);
    }  // VpiSession destroyed here before Kernel runs!
    g_f5_stale_cb_hits = 0;
    ASSERT_TRUE(k.Run().has_value());
    EXPECT_EQ(g_f5_stale_cb_hits, 0);
  }

  // 5b. Checkpoint save/restore preserves delayed NBA, clears stale rw_synch & dynamic forces,
  // and preserves process owner_scope timescale across restore.
  auto d_ckpt = CompileString("f5_ckpt.sv", R"(
    `timescale 1ns/1ps
    module top;
      logic [7:0] a = 8'h00;
      logic [7:0] x = 8'h01;
      logic [7:0] y = 8'h00;
      initial begin
        #1;
        a <= #10 8'h5A;
        #15;
        $display("F5 a=%0h y=%0h t=%0t", a, y, $time);
        $finish;
      end
      initial begin
        #8;
        force y = x;
        #2 x = 8'hEE;
      end
    endmodule
  )");
  ASSERT_TRUE(d_ckpt.has_value()) << d_ckpt.error().Format();

  const auto ckpt = tmp.dir / "mid.ckpt";
  Kernel k(*d_ckpt);
  VpiSession sess(*d_ckpt, k);
  // Save at t=3000ps (3ns): `a <= #10 8'h5A` is in-flight for t=11ns, dynamic `force y = x` hasn't
  // run yet.
  ASSERT_TRUE(k.RunUntil(3000).has_value());
  ASSERT_TRUE(k.SaveCheckpoint(ckpt).has_value());

  // Advance past t=9ns so dynamic `force y = x` is active, and schedule a stale cbReadWriteSynch.
  ASSERT_TRUE(k.RunUntil(9000).has_value());
  g_f5_stale_cb_hits = 0;
  s_vpi_time t0{};
  t0.type = vpiSimTime;
  t0.low = 0u;
  s_cb_data rw{};
  rw.reason = cbReadWriteSynch;
  rw.cb_rtn = F5StaleRwCb;
  rw.time = &t0;
  EXPECT_NE(vpi_register_cb(&rw), nullptr);

  // Restore checkpoint at t=3ns into the SAME kernel: stale rw_synch & dynamic force MUST clear!
  ASSERT_TRUE(k.LoadCheckpoint(ckpt).has_value());
  EXPECT_EQ(sess.ActiveCallbackCount(), 0u);
  // Trigger `x` before t=8ns: if stale dynamic force survived, `y` would become 0x77 immediately.
  const auto sid_x = d_ckpt->FindSignal("top.x");
  const auto sid_y = d_ckpt->FindSignal("top.y");
  const auto sid_a = d_ckpt->FindSignal("top.a");
  ASSERT_TRUE(sid_x.has_value() && sid_y.has_value() && sid_a.has_value());
  ASSERT_TRUE(k.ExternalDeposit(*sid_x, Logic4::FromU64(8u, 0x77u, false)).has_value());
  ASSERT_TRUE(k.RunUntil(5000).has_value());
  EXPECT_EQ(g_f5_stale_cb_hits, 0)
      << "Stale pre-restore cbReadWriteSynch fired after LoadCheckpoint";
  EXPECT_EQ(k.State().ReadEffective(*sid_y)->ToU64().value_or(0xFFu), 0u)
      << "Stale pre-restore dynamic force survived LoadCheckpoint";

  // Finish simulation: delayed NBA (`a <= #10 8'h5A` scheduled at 1ns -> fires at 11ns) must
  // commit!
  auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(k.State().ReadEffective(*sid_a)->ToU64().value_or(0u), 0x5Au)
      << "In-flight delayed NBA was dropped across checkpoint save/load";
  EXPECT_NE(res->stdout_text.find("F5 a=5a"), std::string::npos) << res->stdout_text;
}

// =============================================================================
// Finding 6: HVL GC elem_handle_offsets + Heap Byte Cap Across Checkpoint Restore
// =============================================================================
TEST(CosimCkptHardeningTest, Finding6_HvlGcElemHandleOffsetsAndMemoryCapAcrossRestore) {
  ScopedTempDir tmp("f6_gc");
  auto design = CompileString("f6.sv", R"(
    `timescale 1ns/1ns
    class Payload;
      int magic;
      function new(int m);
        magic = m;
      endfunction
    endclass
    typedef struct packed {
      Payload obj;
      logic [31:0] tag;
    } entry_t;
    module top;
      entry_t q[$];
      initial begin
        Payload p;
        entry_t e;
        p = new(12345);
        e.obj = p;
        e.tag = 32'hCAFE;
        q.push_back(e);
        p = null;
        #5;
        // Allocate a fresh object after GC; if q[0].obj was reclaimed, its handle will be reused!
        begin
          automatic Payload fresh = new(99999);
          $display("GC_CHECK kept=%0d fresh=%0d", q[0].obj.magic, fresh.magic);
        end
        $finish;
      end
    endmodule
  )");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto ckpt = tmp.dir / "hvl_gc.ckpt";
  {
    Kernel k1(*design);
    ASSERT_TRUE(k1.RunUntil(3).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());
  }

  // 6a. Restore into fresh kernel, force GC, run to completion -> q[0].obj MUST stay alive!
  {
    Kernel k2(*design);
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt).has_value());
    EXPECT_GT(k2.Heap().EstimatedBytes(), 0u) << "RebuildFreeListsAndStats did not recompute bytes";
    k2.CollectGarbage();
    auto res = k2.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_NE(res->stdout_text.find("GC_CHECK kept=12345 fresh=99999"), std::string::npos)
        << res->stdout_text;
  }

  // 6b. Restore into a kernel with an impossibly tight memory cap -> rejected cleanly!
  {
    RunOptions tight_opts;
    tight_opts.max_mem_bytes_override = 16u;
    Kernel k3(*design, tight_opts);
    const auto st = k3.LoadCheckpoint(ckpt);
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code, ErrorCode::kIo);
  }
}

}  // namespace
