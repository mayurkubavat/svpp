// =============================================================================
// svpp_sim/src/ir_cache_serialize.cpp — Binary SimDesign IR Cache + SHA-256
// =============================================================================

/// @file ir_cache_serialize.cpp
/// @brief SHA-256 keyed SimDesign binary IR cache serialization and restoration.

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ir_cache_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

using ir_cache_detail::BinReader;
using ir_cache_detail::BinWriter;
using ir_cache_detail::ReadExpr;
using ir_cache_detail::ReadStmt;
using ir_cache_detail::WriteExpr;
using ir_cache_detail::WriteStmt;

constexpr std::array<uint8_t, 8> kIrCacheMagic = {'S', 'V', 'I', 'R', 0x01, 0x00, 0x00, 0x00};
constexpr uint32_t kIrCacheSchemaVersion = 4u;

std::array<uint8_t, 32> Sha256Raw(std::span<const uint8_t> data) noexcept {
  static constexpr std::array<uint32_t, 64> kK = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
      0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
      0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
      0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
      0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
      0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
      0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
      0xc67178f2u,
  };
  auto rotr = [](uint32_t x, uint32_t n) noexcept -> uint32_t {
    return (x >> n) | (x << (32u - n));
  };
  std::array<uint32_t, 8> h = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8ULL;
  const size_t rem = data.size() % 64u;
  const size_t pad_len = (rem < 56u) ? (56u - rem) : (120u - rem);
  std::vector<uint8_t> msg;
  msg.reserve(data.size() + pad_len + 8u);
  msg.insert(msg.end(), data.begin(), data.end());
  msg.push_back(0x80u);
  msg.insert(msg.end(), pad_len - 1u, 0u);
  for (int i = 7; i >= 0; --i) {
    msg.push_back(static_cast<uint8_t>((bit_len >> (static_cast<unsigned>(i) * 8u)) & 0xFFu));
  }
  for (size_t off = 0; off < msg.size(); off += 64u) {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16u; ++i) {
      w[i] = (static_cast<uint32_t>(msg[off + i * 4u]) << 24u) |
             (static_cast<uint32_t>(msg[off + i * 4u + 1u]) << 16u) |
             (static_cast<uint32_t>(msg[off + i * 4u + 2u]) << 8u) |
             static_cast<uint32_t>(msg[off + i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
      const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
      const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
      w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hv = h[7];
    for (size_t i = 0; i < 64u; ++i) {
      const uint32_t s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hv + s1 + ch + kK[i] + w[i];
      const uint32_t s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hv = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hv;
  }
  std::array<uint8_t, 32> digest{};
  for (size_t i = 0; i < 8u; ++i) {
    digest[i * 4u] = static_cast<uint8_t>((h[i] >> 24u) & 0xFFu);
    digest[i * 4u + 1u] = static_cast<uint8_t>((h[i] >> 16u) & 0xFFu);
    digest[i * 4u + 2u] = static_cast<uint8_t>((h[i] >> 8u) & 0xFFu);
    digest[i * 4u + 3u] = static_cast<uint8_t>(h[i] & 0xFFu);
  }
  return digest;
}

std::string BytesToHex(std::span<const uint8_t> bytes) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2u);
  for (uint8_t b : bytes) {
    out.push_back(kHex[(static_cast<unsigned>(b) >> 4u) & 0xFu]);
    out.push_back(kHex[static_cast<unsigned>(b) & 0xFu]);
  }
  return out;
}

void WriteLocalMeta(BinWriter& w, const ir::LocalSlotMeta& lm) {
  w.Str(lm.name);
  w.U32(lm.width);
  w.Bool(lm.is_signed);
  w.Bool(lm.four_state);
  w.Bool(lm.is_real);
  w.U8(static_cast<uint8_t>(lm.hvl_kind));
  w.Logic(lm.init_val);
  w.Str(lm.init_str);
}

ir::LocalSlotMeta ReadLocalMeta(BinReader& r) {
  ir::LocalSlotMeta lm;
  lm.name = r.Str();
  lm.width = r.U32();
  lm.is_signed = r.Bool();
  lm.four_state = r.Bool();
  lm.is_real = r.Bool();
  lm.hvl_kind = static_cast<ir::HvlKind>(r.U8());
  lm.init_val = r.Logic();
  lm.init_str = r.Str();
  return lm;
}

Status SerializeDesignPayload(const ir::SimDesign& d, BinWriter& w) {
  w.I32(d.timescale.unit_exp);
  w.I32(d.timescale.precision_exp);
  w.U32(static_cast<uint32_t>(d.files.size()));
  for (const auto& f : d.files) {
    w.U32(f.id);
    w.Str(f.path);
    w.Bool(f.ip_protected);
  }
  w.U32(static_cast<uint32_t>(d.scopes.size()));
  for (const auto& sc : d.scopes) {
    w.U32(sc.id.raw);
    w.U32(sc.parent.raw);
    w.Str(sc.name);
    w.Str(sc.full_path);
    w.Str(sc.module_name);
    w.I32(sc.timescale.unit_exp);
    w.I32(sc.timescale.precision_exp);
    w.Bool(sc.has_timescale);
    w.Bool(sc.is_program);
    w.Bool(sc.is_checker);
    w.U32(static_cast<uint32_t>(sc.children.size()));
    for (ScopeId cid : sc.children) {
      w.U32(cid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.signals.size()));
    for (SignalId sid : sc.signals) {
      w.U32(sid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.arrays.size()));
    for (ArrayId aid : sc.arrays) {
      w.U32(aid.raw);
    }
  }
  w.U32(static_cast<uint32_t>(d.signals.size()));
  for (const auto& s : d.signals) {
    w.U32(s.id.raw);
    w.U32(s.scope.raw);
    w.Str(s.name);
    w.Str(s.full_path);
    w.U32(s.width);
    w.I32(s.msb);
    w.I32(s.lsb);
    w.Bool(s.is_signed);
    w.Bool(s.four_state);
    w.U8(static_cast<uint8_t>(s.net_kind));
    w.U8(static_cast<uint8_t>(s.hvl_kind));
    w.Bool(s.is_port);
    w.Bool(s.is_input_port);
    w.Bool(s.is_inout);
    w.Logic(s.init_val);
    w.U32(s.backing_net.raw);
    w.Loc(s.loc);
    w.Bool(s.is_real);
    w.Bool(s.is_shortreal);
    w.Bool(s.is_const);
  }
  w.U32(static_cast<uint32_t>(d.arrays.size()));
  for (const auto& a : d.arrays) {
    w.U32(a.id.raw);
    w.U32(a.scope.raw);
    w.Str(a.name);
    w.Str(a.full_path);
    w.U32(a.elem_width);
    w.Bool(a.elem_signed);
    w.Bool(a.elem_four_state);
    w.U32(static_cast<uint32_t>(a.dims.size()));
    for (const auto& dm : a.dims) {
      w.I32(dm.left);
      w.I32(dm.right);
      w.U32(dm.count);
    }
    w.U32(a.total_elems);
    w.Logic(a.elem_init);
    w.Loc(a.loc);
  }
  w.U32(static_cast<uint32_t>(d.nets.size()));
  for (const auto& net : d.nets) {
    w.U32(net.id.raw);
    w.U32(net.signal.raw);
    w.U8(static_cast<uint8_t>(net.kind));
    w.U32(net.width);
    w.Bool(net.is_real);
    w.U32(static_cast<uint32_t>(net.drivers.size()));
    for (const auto& drv : net.drivers) {
      w.U32(drv.id.raw);
      w.U32(drv.bit_lsb);
      w.U32(drv.width);
      w.Loc(drv.loc);
    }
  }
  w.U32(static_cast<uint32_t>(d.subprograms.size()));
  for (const auto& sub : d.subprograms) {
    w.U32(sub.id);
    w.Str(sub.full_path);
    w.Bool(sub.is_task);
    w.Bool(sub.is_automatic);
    w.Bool(sub.returns_void);
    w.U32(sub.return_slot);
    w.U32(sub.return_width);
    w.Bool(sub.return_signed);
    w.Bool(sub.return_four_state);
    w.Bool(sub.return_is_real);
    w.Bool(sub.is_dpi_import);
    w.Bool(sub.dpi_is_context);
    w.Str(sub.dpi_c_name);
    w.U32(sub.dpi_scope.raw);
    w.U32(sub.owner_scope.raw);
    w.U8(static_cast<uint8_t>(sub.return_dpi_type));
    w.U32(static_cast<uint32_t>(sub.args.size()));
    for (const auto& arg : sub.args) {
      w.Str(arg.name);
      w.U8(static_cast<uint8_t>(arg.dir));
      w.Bool(arg.is_const);
      w.U32(arg.local_slot);
      w.U32(arg.width);
      w.Bool(arg.is_signed);
      w.Bool(arg.four_state);
      w.Bool(arg.is_real);
      w.Bool(arg.is_open_array);
      w.U8(static_cast<uint8_t>(arg.dpi_type));
    }
    w.U32(static_cast<uint32_t>(sub.locals.size()));
    for (const auto& lm : sub.locals) {
      WriteLocalMeta(w, lm);
    }
    w.U32(static_cast<uint32_t>(sub.body.size()));
    for (const auto& st : sub.body) {
      SVPP_RETURN_IF_ERROR(WriteStmt(w, st.get()));
    }
    w.Loc(sub.loc);
  }
  w.U32(static_cast<uint32_t>(d.dpi_exports.size()));
  for (const auto& ex : d.dpi_exports) {
    w.Str(ex.c_name);
    w.Str(ex.sv_name);
    w.U32(ex.subprogram_id);
    w.U32(ex.scope.raw);
  }
  w.U32(static_cast<uint32_t>(d.processes.size()));
  for (const auto& p : d.processes) {
    w.U32(p.id.raw);
    w.U32(p.scope.raw);
    w.U8(static_cast<uint8_t>(p.kind));
    w.Bool(p.is_reactive);
    w.U32(static_cast<uint32_t>(p.sensitivity.size()));
    for (const auto& s : p.sensitivity) {
      w.U32(s.signal.raw);
      w.U8(static_cast<uint8_t>(s.edge));
      SVPP_RETURN_IF_ERROR(WriteExpr(w, s.iff_expr.get()));
    }
    w.U32(static_cast<uint32_t>(p.locals.size()));
    for (const auto& lm : p.locals) {
      WriteLocalMeta(w, lm);
    }
    SVPP_RETURN_IF_ERROR(WriteStmt(w, p.body.get()));
    SVPP_RETURN_IF_ERROR(WriteExpr(w, p.cont_rhs.get()));
    w.Bool(p.cont_net_target.has_value());
    if (const auto& nt = p.cont_net_target; nt.has_value()) {
      w.U32(nt->net.raw);
      w.U32(nt->driver.raw);
      w.U32(nt->slice_lsb);
      w.U32(nt->width);
    }
    w.U32(static_cast<uint32_t>(p.read_signals.size()));
    for (SignalId sid : p.read_signals) {
      w.U32(sid.raw);
    }
    w.U32(static_cast<uint32_t>(p.read_arrays.size()));
    for (ArrayId aid : p.read_arrays) {
      w.U32(aid.raw);
    }
    w.U32(static_cast<uint32_t>(p.write_signals.size()));
    for (SignalId sid : p.write_signals) {
      w.U32(sid.raw);
    }
    w.Loc(p.loc);
  }
  return OkStatus();
}

Result<ir::SimDesign> DeserializeDesignPayload(BinReader& r) {
  ir::SimDesign d;
  d.timescale.unit_exp = r.I32();
  d.timescale.precision_exp = r.I32();
  const uint32_t nf = r.U32();
  d.files.resize(nf);
  for (uint32_t i = 0; i < nf; ++i) {
    d.files[i].id = r.U32();
    d.files[i].path = r.Str();
    d.files[i].ip_protected = r.Bool();
  }
  const uint32_t nsc = r.U32();
  d.scopes.resize(nsc);
  for (uint32_t i = 0; i < nsc; ++i) {
    auto& sc = d.scopes[i];
    sc.id = ScopeId(r.U32());
    sc.parent = ScopeId(r.U32());
    sc.name = r.Str();
    sc.full_path = r.Str();
    sc.module_name = r.Str();
    sc.timescale.unit_exp = r.I32();
    sc.timescale.precision_exp = r.I32();
    sc.has_timescale = r.Bool();
    sc.is_program = r.Bool();
    sc.is_checker = r.Bool();
    for (uint32_t j = 0, nc = r.U32(); j < nc; ++j) {
      sc.children.emplace_back(r.U32());
    }
    for (uint32_t j = 0, ns = r.U32(); j < ns; ++j) {
      sc.signals.emplace_back(r.U32());
    }
    for (uint32_t j = 0, na = r.U32(); j < na; ++j) {
      sc.arrays.emplace_back(r.U32());
    }
    d.scope_by_path[sc.full_path] = sc.id;
  }
  const uint32_t nsig = r.U32();
  d.signals.resize(nsig);
  for (uint32_t i = 0; i < nsig; ++i) {
    auto& s = d.signals[i];
    s.id = SignalId(r.U32());
    s.scope = ScopeId(r.U32());
    s.name = r.Str();
    s.full_path = r.Str();
    s.width = r.U32();
    s.msb = r.I32();
    s.lsb = r.I32();
    s.is_signed = r.Bool();
    s.four_state = r.Bool();
    s.net_kind = static_cast<NetKind>(r.U8());
    s.hvl_kind = static_cast<ir::HvlKind>(r.U8());
    s.is_port = r.Bool();
    s.is_input_port = r.Bool();
    s.is_inout = r.Bool();
    s.init_val = r.Logic();
    s.backing_net = NetId(r.U32());
    s.loc = r.Loc();
    s.is_real = r.Bool();
    s.is_shortreal = r.Bool();
    s.is_const = r.Bool();
    d.signal_by_path[s.full_path] = s.id;
  }
  const uint32_t narr = r.U32();
  d.arrays.resize(narr);
  for (uint32_t i = 0; i < narr; ++i) {
    auto& a = d.arrays[i];
    a.id = ArrayId(r.U32());
    a.scope = ScopeId(r.U32());
    a.name = r.Str();
    a.full_path = r.Str();
    a.elem_width = r.U32();
    a.elem_signed = r.Bool();
    a.elem_four_state = r.Bool();
    for (uint32_t j = 0, nd = r.U32(); j < nd; ++j) {
      ir::ArrayDimInfo dm;
      dm.left = r.I32();
      dm.right = r.I32();
      dm.count = r.U32();
      a.dims.push_back(dm);
    }
    a.total_elems = r.U32();
    a.elem_init = r.Logic();
    a.loc = r.Loc();
    d.array_by_path[a.full_path] = a.id;
  }
  const uint32_t nnet = r.U32();
  d.nets.resize(nnet);
  for (uint32_t i = 0; i < nnet; ++i) {
    auto& net = d.nets[i];
    net.id = NetId(r.U32());
    net.signal = SignalId(r.U32());
    net.kind = static_cast<NetKind>(r.U8());
    net.width = r.U32();
    net.is_real = r.Bool();
    for (uint32_t j = 0, nd = r.U32(); j < nd; ++j) {
      ir::NetDriverSlot ds;
      ds.id = DriverId(r.U32());
      ds.bit_lsb = r.U32();
      ds.width = r.U32();
      ds.loc = r.Loc();
      net.drivers.push_back(ds);
    }
  }
  const uint32_t nsub = r.U32();
  d.subprograms.resize(nsub);
  for (uint32_t i = 0; i < nsub; ++i) {
    auto& sub = d.subprograms[i];
    sub.id = r.U32();
    sub.full_path = r.Str();
    sub.is_task = r.Bool();
    sub.is_automatic = r.Bool();
    sub.returns_void = r.Bool();
    sub.return_slot = r.U32();
    sub.return_width = r.U32();
    sub.return_signed = r.Bool();
    sub.return_four_state = r.Bool();
    sub.return_is_real = r.Bool();
    sub.is_dpi_import = r.Bool();
    sub.dpi_is_context = r.Bool();
    sub.dpi_c_name = r.Str();
    sub.dpi_scope = ScopeId(r.U32());
    sub.owner_scope = ScopeId(r.U32());
    sub.return_dpi_type = static_cast<ir::DpiTypeKind>(r.U8());
    for (uint32_t j = 0, na = r.U32(); j < na; ++j) {
      ir::SubprogramArgMeta arg;
      arg.name = r.Str();
      arg.dir = static_cast<ir::ArgDir>(r.U8());
      arg.is_const = r.Bool();
      arg.local_slot = r.U32();
      arg.width = r.U32();
      arg.is_signed = r.Bool();
      arg.four_state = r.Bool();
      arg.is_real = r.Bool();
      arg.is_open_array = r.Bool();
      arg.dpi_type = static_cast<ir::DpiTypeKind>(r.U8());
      sub.args.push_back(std::move(arg));
    }
    for (uint32_t j = 0, nl = r.U32(); j < nl; ++j) {
      sub.locals.push_back(ReadLocalMeta(r));
    }
    for (uint32_t j = 0, nb = r.U32(); j < nb; ++j) {
      SVPP_ASSIGN_OR_RETURN(auto st, ReadStmt(r));
      sub.body.push_back(std::move(st));
    }
    sub.loc = r.Loc();
  }
  const uint32_t nex = r.U32();
  d.dpi_exports.resize(nex);
  for (uint32_t i = 0; i < nex; ++i) {
    d.dpi_exports[i].c_name = r.Str();
    d.dpi_exports[i].sv_name = r.Str();
    d.dpi_exports[i].subprogram_id = r.U32();
    d.dpi_exports[i].scope = ScopeId(r.U32());
  }
  const uint32_t np = r.U32();
  d.processes.resize(np);
  for (uint32_t i = 0; i < np; ++i) {
    auto& p = d.processes[i];
    p.id = ProcessId(r.U32());
    p.scope = ScopeId(r.U32());
    p.kind = static_cast<ir::SimProcessKind>(r.U8());
    p.is_reactive = r.Bool();
    for (uint32_t j = 0, ns = r.U32(); j < ns; ++j) {
      ir::Sensitivity s;
      s.signal = SignalId(r.U32());
      s.edge = static_cast<ir::IrEdge>(r.U8());
      SVPP_ASSIGN_OR_RETURN(auto iff, ReadExpr(r));
      if (iff != nullptr) {
        s.iff_expr = std::shared_ptr<ir::IrExpr>(std::move(iff));
      }
      p.sensitivity.push_back(std::move(s));
    }
    for (uint32_t j = 0, nl = r.U32(); j < nl; ++j) {
      p.locals.push_back(ReadLocalMeta(r));
    }
    SVPP_ASSIGN_OR_RETURN(p.body, ReadStmt(r));
    SVPP_ASSIGN_OR_RETURN(p.cont_rhs, ReadExpr(r));
    if (r.Bool()) {
      ir::NetDriverTarget nt;
      nt.net = NetId(r.U32());
      nt.driver = DriverId(r.U32());
      nt.slice_lsb = r.U32();
      nt.width = r.U32();
      p.cont_net_target = nt;
    }
    for (uint32_t j = 0, nrs = r.U32(); j < nrs; ++j) {
      p.read_signals.emplace_back(r.U32());
    }
    for (uint32_t j = 0, nra = r.U32(); j < nra; ++j) {
      p.read_arrays.emplace_back(r.U32());
    }
    for (uint32_t j = 0, nws = r.U32(); j < nws; ++j) {
      p.write_signals.emplace_back(r.U32());
    }
    p.loc = r.Loc();
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "corrupt or truncated IR cache payload"));
  }
  ir::PrecomputeExprTypes(d);
  return d;
}

}  // namespace

std::string ComputeSha256Hex(std::span<const uint8_t> data) {
  return BytesToHex(Sha256Raw(data));
}

std::string ComputeSha256Hex(std::string_view text) {
  return ComputeSha256Hex(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

Result<IrCacheMetadata> SaveSimDesignCache(const ir::SimDesign& design,
                                           const std::filesystem::path& path,
                                           std::string_view source_fingerprint) {
  BinWriter payload;
  SVPP_RETURN_IF_ERROR(SerializeDesignPayload(design, payload));
  const std::string src_fp =
      source_fingerprint.empty() ? ComputeSha256Hex(payload.buf) : std::string(source_fingerprint);
  BinWriter hash_input;
  hash_input.U32(kIrCacheSchemaVersion);
  hash_input.Str(src_fp);
  hash_input.buf.insert(hash_input.buf.end(), payload.buf.begin(), payload.buf.end());
  const auto digest = Sha256Raw(hash_input.buf);
  const std::string digest_hex = BytesToHex(digest);

  BinWriter file_buf;
  file_buf.buf.insert(file_buf.buf.end(), kIrCacheMagic.begin(), kIrCacheMagic.end());
  file_buf.U32(kIrCacheSchemaVersion);
  file_buf.U64(payload.buf.size());
  file_buf.buf.insert(file_buf.buf.end(), digest.begin(), digest.end());
  file_buf.Str(src_fp);
  file_buf.buf.insert(file_buf.buf.end(), payload.buf.begin(), payload.buf.end());

  if (path.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open IR cache '{}'", path.string())));
  }
  ofs.write(reinterpret_cast<const char*>(file_buf.buf.data()),
            static_cast<std::streamsize>(file_buf.buf.size()));
  if (!ofs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing IR cache '{}'", path.string())));
  }
  return IrCacheMetadata{
      .schema_version = kIrCacheSchemaVersion,
      .payload_bytes = payload.buf.size(),
      .content_sha256 = digest_hex,
      .source_fingerprint = src_fp,
  };
}

Result<ir::SimDesign> LoadSimDesignCache(const std::filesystem::path& path,
                                         std::string_view expected_source_fingerprint,
                                         IrCacheMetadata* out_meta) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("IR cache '{}' not found", path.string())));
  }
  ifs.seekg(0, std::ios::end);
  const std::streampos end_pos = ifs.tellg();
  std::vector<uint8_t> raw;
  if (end_pos > 0) {
    ifs.seekg(0, std::ios::beg);
    raw.resize(static_cast<size_t>(end_pos));
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    raw.resize(static_cast<size_t>(ifs.gcount()));
  }
  if (raw.size() < 8u + 4u + 8u + 32u + 4u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache file is truncated"));
  }
  if (!std::equal(kIrCacheMagic.begin(), kIrCacheMagic.end(), raw.begin())) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache magic header mismatch"));
  }
  BinReader hdr{.data = raw, .pos = 8u, .ok = true};
  const uint32_t schema = hdr.U32();
  if (schema != kIrCacheSchemaVersion) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("IR cache schema mismatch: {}", schema)));
  }
  const uint64_t payload_len = hdr.U64();
  std::array<uint8_t, 32> stored_digest{};
  if (!hdr.Need(32u)) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated IR cache digest"));
  }
  std::memcpy(stored_digest.data(), raw.data() + hdr.pos, 32u);
  hdr.pos += 32u;
  const std::string src_fp = hdr.Str();
  if (!hdr.ok || raw.size() - hdr.pos != payload_len) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache payload length mismatch"));
  }
  if (!expected_source_fingerprint.empty() && src_fp != expected_source_fingerprint) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache source fingerprint mismatch"));
  }
  const std::span<const uint8_t> payload_span(raw.data() + hdr.pos,
                                              static_cast<size_t>(payload_len));
  BinWriter hash_input;
  hash_input.U32(schema);
  hash_input.Str(src_fp);
  hash_input.buf.insert(hash_input.buf.end(), payload_span.begin(), payload_span.end());
  if (Sha256Raw(hash_input.buf) != stored_digest) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR cache SHA-256 integrity check failed"));
  }
  BinReader payload_reader{.data = payload_span, .pos = 0u, .ok = true};
  SVPP_ASSIGN_OR_RETURN(ir::SimDesign design, DeserializeDesignPayload(payload_reader));
  if (out_meta != nullptr) {
    *out_meta = IrCacheMetadata{
        .schema_version = schema,
        .payload_bytes = payload_len,
        .content_sha256 = BytesToHex(stored_digest),
        .source_fingerprint = src_fp,
    };
  }
  return design;
}

}  // namespace svpp::sim
