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
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir_cache_internal.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

using namespace ir_cache_detail;

constexpr std::array<uint8_t, 8> kIrCacheMagic = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};

template <typename Vec, typename Fn>
Status ReadResultVec(BinReader& r, Vec& out, const char* err, Fn&& fn) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, kMaxCacheElements, err));
  out.reserve(n);
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto item, fn(r));
    out.push_back(std::move(item));
  }
  return OkStatus();
}

class Sha256State {
 public:
  void Init() noexcept {
    h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
          0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    total_bytes_ = 0u;
    buf_len_ = 0u;
  }

  void Update(std::span<const uint8_t> data) noexcept {
    if (data.empty()) {
      return;
    }
    total_bytes_ += static_cast<uint64_t>(data.size());
    size_t off = 0u;
    if (buf_len_ > 0u) {
      const size_t take = std::min(64u - buf_len_, data.size());
      std::memcpy(buf_.data() + buf_len_, data.data(), take);
      buf_len_ += take;
      off += take;
      if (buf_len_ == 64u) {
        Compress(buf_.data());
        buf_len_ = 0u;
      }
    }
    while (data.size() - off >= 64u) {
      Compress(data.data() + off);
      off += 64u;
    }
    if (const size_t rem = data.size() - off; rem > 0u) {
      std::memcpy(buf_.data(), data.data() + off, rem);
      buf_len_ = rem;
    }
  }

  std::array<uint8_t, 32> Final() noexcept {
    const uint64_t bit_len = total_bytes_ * 8ULL;
    buf_[buf_len_++] = 0x80u;
    if (buf_len_ > 56u) {
      std::memset(buf_.data() + buf_len_, 0, 64u - buf_len_);
      Compress(buf_.data());
      buf_len_ = 0u;
    }
    std::memset(buf_.data() + buf_len_, 0, 56u - buf_len_);
    for (int i = 0; i < 8; ++i) {
      buf_[56u + static_cast<size_t>(i)] =
          static_cast<uint8_t>((bit_len >> (static_cast<unsigned>(7 - i) * 8u)) & 0xFFu);
    }
    Compress(buf_.data());
    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 8u; ++i) {
      digest[i * 4u] = static_cast<uint8_t>((h_[i] >> 24u) & 0xFFu);
      digest[i * 4u + 1u] = static_cast<uint8_t>((h_[i] >> 16u) & 0xFFu);
      digest[i * 4u + 2u] = static_cast<uint8_t>((h_[i] >> 8u) & 0xFFu);
      digest[i * 4u + 3u] = static_cast<uint8_t>(h_[i] & 0xFFu);
    }
    return digest;
  }

 private:
  void Compress(const uint8_t* blk) noexcept {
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
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16u; ++i) {
      w[i] = (static_cast<uint32_t>(blk[i * 4u]) << 24u) |
             (static_cast<uint32_t>(blk[i * 4u + 1u]) << 16u) |
             (static_cast<uint32_t>(blk[i * 4u + 2u]) << 8u) |
             static_cast<uint32_t>(blk[i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 64u; ++i) {
      const uint32_t s0 = rotr(w[i - 15u], 7u) ^ rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3u);
      const uint32_t s1 = rotr(w[i - 2u], 17u) ^ rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10u);
      w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6],
             hv = h_[7];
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
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += hv;
  }

  std::array<uint32_t, 8> h_{};
  std::array<uint8_t, 64> buf_{};
  uint64_t total_bytes_ = 0u;
  size_t buf_len_ = 0u;
};

std::array<uint8_t, 32> Sha256Raw(std::span<const uint8_t> data) noexcept {
  Sha256State st;
  st.Init();
  st.Update(data);
  return st.Final();
}

std::array<uint8_t, 32> ComputeCacheDigest(uint32_t schema, uint64_t layout_fp,
                                           std::string_view src_fp,
                                           std::span<const uint8_t> payload) noexcept {
  BinWriter prefix;
  prefix.U32(schema);
  prefix.U64(layout_fp);
  prefix.Str(src_fp);
  Sha256State st;
  st.Init();
  st.Update(prefix.buf);
  st.Update(payload);
  return st.Final();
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
    w.Bool(sc.ip_protected);
    w.Bool(sc.ip_rights.allow_waveform);
    w.Bool(sc.ip_rights.allow_vpi);
    w.Bool(sc.ip_rights.allow_debug);
    w.U8(static_cast<uint8_t>(sc.ip_rights.error_handling));
    w.U32(static_cast<uint32_t>(sc.ip_rights.viewport_signals.size()));
    for (const auto& vp : sc.ip_rights.viewport_signals) {
      w.Str(vp);
    }
    w.U32(static_cast<uint32_t>(sc.children.size()));
    for (ScopeId cid : sc.children) {
      w.U32(cid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.signals.size()));
    for (SignalId sid : sc.signals) {
      w.U32(sid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.signal_aliases.size()));
    for (uint32_t aidx : sc.signal_aliases) {
      w.U32(aidx);
    }
    w.U32(static_cast<uint32_t>(sc.arrays.size()));
    for (ArrayId aid : sc.arrays) {
      w.U32(aid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.localparams.size()));
    for (const auto& [lp_name, lp_val] : sc.localparams) {
      w.Str(lp_name);
      w.Logic(lp_val);
    }
    WriteSortedMap(w, sc.subprograms, [&](uint32_t sub_id) { w.U32(sub_id); });
    w.U32(static_cast<uint32_t>(sc.template_sig_table.size()));
    for (SignalId sid : sc.template_sig_table) {
      w.U32(sid.raw);
    }
    w.U32(static_cast<uint32_t>(sc.template_arr_table.size()));
    for (ArrayId aid : sc.template_arr_table) {
      w.U32(aid.raw);
    }
  }
  const auto sig_layout_idx = WriteStructFieldLayouts(w, d.signals);
  w.U32(static_cast<uint32_t>(d.signals.size()));
  for (size_t i = 0; i < d.signals.size(); ++i) {
    WriteSignal(w, d.signals[i], sig_layout_idx[i]);
  }
  std::vector<std::pair<uint32_t, const std::vector<std::pair<int32_t, int32_t>>*>> spd_entries;
  spd_entries.reserve(d.signal_packed_dims.size());
  for (const auto& [sid_raw, dims] : d.signal_packed_dims) {
    spd_entries.emplace_back(sid_raw, &dims);
  }
  std::sort(spd_entries.begin(), spd_entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  w.U32(static_cast<uint32_t>(spd_entries.size()));
  for (const auto& [sid_raw, dims] : spd_entries) {
    w.U32(sid_raw);
    w.U32(static_cast<uint32_t>(dims->size()));
    for (const auto& [msb, lsb] : *dims) {
      w.I32(msb);
      w.I32(lsb);
    }
  }
  std::vector<std::pair<uint32_t, const std::vector<ir::ClassFieldDim>*>> sud_entries;
  sud_entries.reserve(d.signal_unpacked_dims.size());
  for (const auto& [sid_raw, dims] : d.signal_unpacked_dims) {
    sud_entries.emplace_back(sid_raw, &dims);
  }
  std::sort(sud_entries.begin(), sud_entries.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  w.U32(static_cast<uint32_t>(sud_entries.size()));
  for (const auto& [sid_raw, dims] : sud_entries) {
    w.U32(sid_raw);
    WriteClassFieldDims(w, *dims);
  }
  w.U32(static_cast<uint32_t>(d.signal_aliases.size()));
  for (const auto& al : d.signal_aliases) {
    w.U32(al.scope.raw);
    w.Str(al.name);
    w.Str(al.full_path);
    w.U32(al.target.raw);
    w.U8(static_cast<uint8_t>(al.net_kind));
    w.Bool(al.is_port);
    w.Bool(al.is_input_port);
    w.Bool(al.is_inout);
    w.Bool(al.ip_protected);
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
    w.U8(static_cast<uint8_t>(a.net_kind));
    w.Bool(a.elem_is_real);
    w.U8(static_cast<uint8_t>(a.hvl_elem_kind));
    w.U32(static_cast<uint32_t>(a.dims.size()));
    for (const auto& dm : a.dims) {
      w.I32(dm.left);
      w.I32(dm.right);
      w.U32(dm.count);
    }
    w.U32(a.total_elems);
    w.Logic(a.elem_init);
    w.Loc(a.loc);
    w.Bool(a.ip_protected);
    w.U32(static_cast<uint32_t>(a.embedded_handle_offsets.size()));
    for (uint32_t off : a.embedded_handle_offsets) {
      w.U32(off);
    }
  }
  w.U32(static_cast<uint32_t>(d.nets.size()));
  for (const auto& net : d.nets) {
    w.U32(net.id.raw);
    w.U32(net.signal.raw);
    w.U8(static_cast<uint8_t>(net.kind));
    w.U32(net.width);
    w.Bool(net.is_real);
    WriteOptU32(w, net.resolution_fn);
    w.U32(static_cast<uint32_t>(net.drivers.size()));
    for (const auto& drv : net.drivers) {
      w.U32(drv.id.raw);
      w.U32(drv.bit_lsb);
      w.U32(drv.width);
      w.Loc(drv.loc);
    }
  }
  w.U32(static_cast<uint32_t>(d.enums.size()));
  for (const auto& e : d.enums) {
    WriteEnumDef(w, e);
  }
  w.U32(static_cast<uint32_t>(d.classes.size()));
  for (const auto& c : d.classes) {
    WriteClassDef(w, c);
  }
  WriteSortedMap(w, d.class_by_name, [&](ClassId cid) { w.U32(cid.raw); });
  w.U32(static_cast<uint32_t>(d.constraint_classes.size()));
  for (const auto& cc : d.constraint_classes) {
    SVPP_RETURN_IF_ERROR(WriteConstraintClass(w, cc));
  }
  w.U32(static_cast<uint32_t>(d.covergroups.size()));
  for (const auto& cg : d.covergroups) {
    SVPP_RETURN_IF_ERROR(WriteCovergroup(w, cg));
  }
  WriteSortedMap(w, d.covergroup_by_name, [&](uint32_t id) { w.U32(id); });
  w.U32(static_cast<uint32_t>(d.clockings.size()));
  for (const auto& cb : d.clockings) {
    SVPP_RETURN_IF_ERROR(WriteClockingBlock(w, cb));
    WriteSortedMap(w, cb.arrays, [&](ArrayId aid) { w.U32(aid.raw); });
  }
  w.U32(static_cast<uint32_t>(d.subprograms.size()));
  for (const auto& sub : d.subprograms) {
    SVPP_RETURN_IF_ERROR(WriteSubprogram(w, sub));
  }
  w.U32(static_cast<uint32_t>(d.dpi_exports.size()));
  for (const auto& ex : d.dpi_exports) {
    w.Str(ex.c_name);
    w.Str(ex.sv_name);
    w.U32(ex.subprogram_id);
    w.U32(ex.scope.raw);
  }
  w.U32(static_cast<uint32_t>(d.assertions.size()));
  for (const auto& a : d.assertions) {
    SVPP_RETURN_IF_ERROR(WriteConcurrentAssert(w, a));
  }
  w.U32(static_cast<uint32_t>(d.process_templates.size()));
  for (const auto& tmpl : d.process_templates) {
    SVPP_RETURN_IF_ERROR(WriteProcessTemplate(w, tmpl));
  }
  w.U32(static_cast<uint32_t>(d.processes.size()));
  for (const auto& p : d.processes) {
    SVPP_RETURN_IF_ERROR(WriteProcess(w, p));
  }
  SVPP_RETURN_IF_ERROR(WriteGlsTiming(w, d.gls));
  SVPP_RETURN_IF_ERROR(WriteGateSwitch(w, d.gate_switch));
  return OkStatus();
}

Result<ir::SimDesign> DeserializeDesignPayload(BinReader& r) {
  ir::SimDesign d;
  d.timescale.unit_exp = r.I32();
  d.timescale.precision_exp = r.I32();
  SVPP_ASSIGN_OR_RETURN(const uint32_t nf, ReadCount(r, kMaxCacheElements, "invalid files count"));
  d.files.resize(nf);
  for (uint32_t i = 0; i < nf && r.ok; ++i) {
    d.files[i].id = r.U32();
    d.files[i].path = r.Str();
    d.files[i].ip_protected = r.Bool();
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsc,
                        ReadCount(r, kMaxCacheElements, "invalid scopes count"));
  d.scopes.resize(nsc);
  for (uint32_t i = 0; i < nsc && r.ok; ++i) {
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
    sc.ip_protected = r.Bool();
    sc.ip_rights.allow_waveform = r.Bool();
    sc.ip_rights.allow_vpi = r.Bool();
    sc.ip_rights.allow_debug = r.Bool();
    sc.ip_rights.error_handling = ReadEnum<ir::IpErrorHandling, ir::IpErrorHandling::kPlain>(r);
    SVPP_ASSIGN_OR_RETURN(const uint32_t nvp,
                          ReadCount(r, kMaxCacheElements, "invalid viewport count"));
    sc.ip_rights.viewport_signals.reserve(nvp);
    for (uint32_t j = 0; j < nvp && r.ok; ++j) {
      sc.ip_rights.viewport_signals.push_back(r.Str());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nc,
                          ReadCount(r, kMaxCacheElements, "invalid children count"));
    sc.children.reserve(nc);
    for (uint32_t j = 0; j < nc && r.ok; ++j) {
      sc.children.emplace_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                          ReadCount(r, kMaxCacheElements, "invalid scope signals count"));
    sc.signals.reserve(ns);
    for (uint32_t j = 0; j < ns && r.ok; ++j) {
      sc.signals.emplace_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nsa,
                          ReadCount(r, kMaxCacheElements, "invalid scope signal_aliases count"));
    sc.signal_aliases.reserve(nsa);
    for (uint32_t j = 0; j < nsa && r.ok; ++j) {
      sc.signal_aliases.push_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                          ReadCount(r, kMaxCacheElements, "invalid scope arrays count"));
    sc.arrays.reserve(na);
    for (uint32_t j = 0; j < na && r.ok; ++j) {
      sc.arrays.emplace_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nlp,
                          ReadCount(r, kMaxCacheElements, "invalid localparam count"));
    sc.localparams.reserve(nlp);
    for (uint32_t j = 0; j < nlp && r.ok; ++j) {
      std::string lp_name = r.Str();
      sc.localparams.emplace_back(std::move(lp_name), r.Logic());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nsp,
                          ReadCount(r, kMaxCacheElements, "invalid scope subprograms count"));
    sc.subprograms.reserve(nsp);
    for (uint32_t j = 0; j < nsp && r.ok; ++j) {
      std::string k = r.Str();
      sc.subprograms.emplace(std::move(k), r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nts,
                          ReadCount(r, kMaxCacheElements, "invalid template_sig_table count"));
    sc.template_sig_table.reserve(nts);
    for (uint32_t j = 0; j < nts && r.ok; ++j) {
      sc.template_sig_table.emplace_back(r.U32());
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t nta,
                          ReadCount(r, kMaxCacheElements, "invalid template_arr_table count"));
    sc.template_arr_table.reserve(nta);
    for (uint32_t j = 0; j < nta && r.ok; ++j) {
      sc.template_arr_table.emplace_back(r.U32());
    }
  }
  SVPP_ASSIGN_OR_RETURN(const auto struct_layouts, ReadStructFieldLayouts(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsig,
                        ReadCount(r, kMaxCacheElements, "invalid signals count"));
  d.signals.reserve(nsig);
  for (uint32_t i = 0; i < nsig && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto s, ReadSignal(r, struct_layouts));
    d.signals.push_back(std::move(s));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nspd,
                        ReadCount(r, kMaxCacheElements, "invalid signal_packed_dims count"));
  d.signal_packed_dims.reserve(nspd);
  for (uint32_t i = 0; i < nspd && r.ok; ++i) {
    const uint32_t sid_raw = r.U32();
    SVPP_ASSIGN_OR_RETURN(const uint32_t nd,
                          ReadCount(r, 64u, "invalid signal_packed_dims dim count"));
    if (!r.ok || sid_raw >= d.signals.size() || nd < 2u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid signal_packed_dims entry in IR cache"));
    }
    std::vector<std::pair<int32_t, int32_t>> dims;
    dims.reserve(nd);
    for (uint32_t j = 0; j < nd && r.ok; ++j) {
      const int32_t msb = r.I32();
      const int32_t lsb = r.I32();
      dims.emplace_back(msb, lsb);
    }
    if (!r.ok || !d.signal_packed_dims.emplace(sid_raw, std::move(dims)).second) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "corrupt or duplicate signal_packed_dims entry in IR cache"));
    }
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsud,
                        ReadCount(r, kMaxCacheElements, "invalid signal_unpacked_dims count"));
  d.signal_unpacked_dims.reserve(nsud);
  for (uint32_t i = 0; i < nsud && r.ok; ++i) {
    const uint32_t sid_raw = r.U32();
    if (!r.ok || sid_raw >= d.signals.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid signal_unpacked_dims signal ID in IR cache"));
    }
    std::vector<ir::ClassFieldDim> dims;
    SVPP_RETURN_IF_ERROR(
        ReadClassFieldDims(r, dims, 64u, "invalid signal_unpacked_dims dim count"));
    if (!r.ok || !d.signal_unpacked_dims.emplace(sid_raw, std::move(dims)).second) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, "corrupt or duplicate signal_unpacked_dims entry in IR cache"));
    }
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nal,
                        ReadCount(r, kMaxCacheElements, "invalid signal_aliases count"));
  d.signal_aliases.reserve(nal);
  for (uint32_t i = 0; i < nal && r.ok; ++i) {
    ir::SimSignalAlias al;
    al.scope = ScopeId(r.U32());
    al.name = r.Str();
    al.full_path = r.Str();
    al.target = SignalId(r.U32());
    al.net_kind = ReadEnum<NetKind, NetKind::kTrireg>(r);
    al.is_port = r.Bool();
    al.is_input_port = r.Bool();
    al.is_inout = r.Bool();
    al.ip_protected = r.Bool();
    d.signal_aliases.push_back(std::move(al));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t narr,
                        ReadCount(r, kMaxCacheElements, "invalid arrays count"));
  d.arrays.resize(narr);
  for (uint32_t i = 0; i < narr && r.ok; ++i) {
    auto& a = d.arrays[i];
    a.id = ArrayId(r.U32());
    a.scope = ScopeId(r.U32());
    a.name = r.Str();
    a.full_path = r.Str();
    a.elem_width = r.U32();
    a.elem_signed = r.Bool();
    a.elem_four_state = r.Bool();
    a.net_kind = ReadEnum<NetKind, NetKind::kTrireg>(r);
    a.elem_is_real = r.Bool();
    a.hvl_elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
    SVPP_ASSIGN_OR_RETURN(const uint32_t nd, ReadCount(r, 64u, "invalid array dims count"));
    a.dims.reserve(nd);
    for (uint32_t j = 0; j < nd && r.ok; ++j) {
      ir::ArrayDimInfo dm;
      dm.left = r.I32();
      dm.right = r.I32();
      dm.count = r.U32();
      a.dims.push_back(dm);
    }
    a.total_elems = r.U32();
    a.elem_init = r.Logic();
    a.loc = r.Loc();
    a.ip_protected = r.Bool();
    SVPP_ASSIGN_OR_RETURN(
        const uint32_t neho,
        ReadCount(r, kMaxCacheElements, "invalid array embedded_handle_offsets count"));
    a.embedded_handle_offsets.reserve(neho);
    for (uint32_t j = 0; j < neho && r.ok; ++j) {
      a.embedded_handle_offsets.push_back(r.U32());
    }
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nnet, ReadCount(r, kMaxCacheElements, "invalid nets count"));
  d.nets.resize(nnet);
  for (uint32_t i = 0; i < nnet && r.ok; ++i) {
    auto& net = d.nets[i];
    net.id = NetId(r.U32());
    net.signal = SignalId(r.U32());
    net.kind = ReadEnum<NetKind, NetKind::kTrireg>(r);
    net.width = r.U32();
    net.is_real = r.Bool();
    net.resolution_fn = ReadOptU32(r);
    SVPP_ASSIGN_OR_RETURN(const uint32_t nd,
                          ReadCount(r, kMaxCacheElements, "invalid net drivers count"));
    net.drivers.reserve(nd);
    for (uint32_t j = 0; j < nd && r.ok; ++j) {
      ir::NetDriverSlot ds;
      ds.id = DriverId(r.U32());
      ds.bit_lsb = r.U32();
      ds.width = r.U32();
      ds.loc = r.Loc();
      net.drivers.push_back(ds);
    }
  }
  SVPP_RETURN_IF_ERROR(ReadResultVec(r, d.enums, "invalid enums count", ReadEnumDef));
  SVPP_RETURN_IF_ERROR(ReadResultVec(r, d.classes, "invalid classes count", ReadClassDef));
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncbn,
                        ReadCount(r, kMaxCacheElements, "invalid class_by_name count"));
  d.class_by_name.reserve(ncbn);
  for (uint32_t i = 0; i < ncbn && r.ok; ++i) {
    std::string k = r.Str();
    d.class_by_name.emplace(std::move(k), ClassId(r.U32()));
  }
  SVPP_RETURN_IF_ERROR(ReadResultVec(r, d.constraint_classes, "invalid constraint_classes count",
                                     ReadConstraintClass));
  SVPP_RETURN_IF_ERROR(
      ReadResultVec(r, d.covergroups, "invalid covergroups count", ReadCovergroup));
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncgbn,
                        ReadCount(r, kMaxCacheElements, "invalid covergroup_by_name count"));
  d.covergroup_by_name.reserve(ncgbn);
  for (uint32_t i = 0; i < ncgbn && r.ok; ++i) {
    std::string k = r.Str();
    d.covergroup_by_name.emplace(std::move(k), r.U32());
  }
  SVPP_RETURN_IF_ERROR(ReadResultVec(
      r, d.clockings, "invalid clockings count",
      [](BinReader& br) -> Result<ir::SimClockingBlock> {
        SVPP_ASSIGN_OR_RETURN(auto cb, ReadClockingBlock(br));
        SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                              ReadCount(br, kMaxCacheElements, "invalid ClockingBlock arrays"));
        cb.arrays.reserve(na);
        for (uint32_t i = 0; i < na && br.ok; ++i) {
          std::string k = br.Str();
          cb.arrays.emplace(std::move(k), ArrayId(br.U32()));
        }
        if (!br.ok) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "truncated SimClockingBlock arrays in IR cache"));
        }
        return cb;
      }));
  SVPP_RETURN_IF_ERROR(
      ReadResultVec(r, d.subprograms, "invalid subprograms count", ReadSubprogram));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nex,
                        ReadCount(r, kMaxCacheElements, "invalid dpi_exports count"));
  d.dpi_exports.resize(nex);
  for (uint32_t i = 0; i < nex && r.ok; ++i) {
    d.dpi_exports[i].c_name = r.Str();
    d.dpi_exports[i].sv_name = r.Str();
    d.dpi_exports[i].subprogram_id = r.U32();
    d.dpi_exports[i].scope = ScopeId(r.U32());
  }
  SVPP_RETURN_IF_ERROR(
      ReadResultVec(r, d.assertions, "invalid assertions count", ReadConcurrentAssert));
  SVPP_RETURN_IF_ERROR(ReadResultVec(r, d.process_templates, "invalid process_templates count",
                                     ReadProcessTemplate));
  SVPP_RETURN_IF_ERROR(ReadResultVec(r, d.processes, "invalid processes count", ReadProcess));
  SVPP_ASSIGN_OR_RETURN(d.gls, ReadGlsTiming(r));
  SVPP_ASSIGN_OR_RETURN(d.gate_switch, ReadGateSwitch(r));
  if (!r.ok || r.pos != r.data.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "corrupt, truncated, or trailing bytes in IR cache payload"));
  }
  SVPP_RETURN_IF_ERROR(ir_cache_detail::ValidateDeserializedTemplateSlots(d));
  d.RebuildPathIndices();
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
  const auto digest =
      ComputeCacheDigest(kIrCacheSchemaVersion, kIrCacheLayoutFingerprint, src_fp, payload.buf);
  const std::string digest_hex = BytesToHex(digest);

  BinWriter hdr_buf;
  hdr_buf.buf.insert(hdr_buf.buf.end(), kIrCacheMagic.begin(), kIrCacheMagic.end());
  hdr_buf.U32(kIrCacheSchemaVersion);
  hdr_buf.U64(payload.buf.size());
  hdr_buf.buf.insert(hdr_buf.buf.end(), digest.begin(), digest.end());
  hdr_buf.Str(src_fp);

  SVPP_RETURN_IF_ERROR(WriteIrCacheFileAtomic(path, hdr_buf.buf, payload.buf));
  return IrCacheMetadata{
      .schema_version = kIrCacheSchemaVersion,
      .layout_fingerprint = kIrCacheLayoutFingerprint,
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
  if (ComputeCacheDigest(schema, kIrCacheLayoutFingerprint, src_fp, payload_span) !=
      stored_digest) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo,
                    "IR cache SHA-256 integrity or structural layout fingerprint mismatch"));
  }
  BinReader payload_reader{.data = payload_span, .pos = 0u, .ok = true};
  SVPP_ASSIGN_OR_RETURN(ir::SimDesign design, DeserializeDesignPayload(payload_reader));
  if (out_meta != nullptr) {
    *out_meta = IrCacheMetadata{
        .schema_version = schema,
        .layout_fingerprint = kIrCacheLayoutFingerprint,
        .payload_bytes = payload_len,
        .content_sha256 = BytesToHex(stored_digest),
        .source_fingerprint = src_fp,
    };
  }
  return design;
}

Result<std::vector<uint8_t>> SerializeSimDesignToBuffer(const ir::SimDesign& design) {
  BinWriter w;
  w.U32(kIrCacheSchemaVersion);
  w.U64(kIrCacheLayoutFingerprint);
  SVPP_RETURN_IF_ERROR(SerializeDesignPayload(design, w));
  return std::move(w.buf);
}

Result<ir::SimDesign> DeserializeSimDesignFromBuffer(std::span<const uint8_t> payload) {
  if (payload.size() < 12u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "IR buffer is truncated"));
  }
  BinReader r{.data = payload, .pos = 0u, .ok = true};
  if (r.U32() != kIrCacheSchemaVersion || r.U64() != kIrCacheLayoutFingerprint) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "IR buffer schema or structural layout fingerprint mismatch"));
  }
  return DeserializeDesignPayload(r);
}

}  // namespace svpp::sim
