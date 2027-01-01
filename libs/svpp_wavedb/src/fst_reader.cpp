// =============================================================================
// libs/svpp_wavedb/src/fst_reader.cpp — Binary FST Waveform Loader & Auto-Sniff
// =============================================================================
//
// @file fst_reader.cpp
// @brief Implements `WaveDb::LoadFst()` and `WaveDb::LoadAuto()` with bounds
//        checks against truncated or malformed binary FST streams.
//
// Invariants:
//   - File size is checked against `kMaxFstFileBytes` before allocating.
//   - Dynamic position-table aliases are resolved iteratively to fixpoint with
//     cycle detection.
//   - Scope stacks remain balanced beyond `kMaxFstScopeDepth`, and `w == 0`
//     real handles advance 8-byte IEEE-754 double frames cleanly.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fst_internal.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::wavedb {

namespace {

using namespace fst_detail;

bool ReadCString(std::span<const uint8_t> buf, size_t& pos, std::string& out) {
  out.clear();
  const size_t start = pos;
  while (pos < buf.size() && buf[pos] != 0u) {
    ++pos;
  }
  if (pos >= buf.size()) {
    return false;
  }
  out.assign(reinterpret_cast<const char*>(buf.data() + start), pos - start);
  ++pos;  // consume NUL
  return true;
}

std::string StripTrailingBitRange(std::string_view name) {
  // Some FST var names include a trailing " [msb:lsb]" range; strip it.
  const size_t sp = name.find(' ');
  if (sp != std::string_view::npos) {
    return std::string(name.substr(0, sp));
  }
  return std::string(name);
}

Bit4 DecodeExt1Bit(uint64_t code) noexcept {
  // Standard FST 1-bit extended alphabet: "xzhuwl-?"
  switch (code & 7u) {
    case 0u:
      return Bit4::kX;
    case 1u:
      return Bit4::kZ;
    case 2u:
      return Bit4::kOne;  // 'h'
    case 5u:
      return Bit4::kZero;  // 'l'
    default:
      return Bit4::kX;
  }
}

Logic4 ParseAsciiBitsMsb(std::span<const uint8_t> bytes, uint32_t width) {
  Logic4 out(width, false);
  for (uint32_t i = 0; i < width && i < bytes.size(); ++i) {
    const Bit4 b = Bit4FromChar(static_cast<char>(bytes[i])).value_or(Bit4::kX);
    out.SetBit(width - 1u - i, b);
  }
  return out;
}

Logic4 UnpackTwoStateMsb(std::span<const uint8_t> bytes, uint32_t width) {
  Logic4 out = Logic4::Zero(width, false);
  for (uint32_t i = 0; i < width; ++i) {
    const size_t byte_idx = i / 8u;
    if (byte_idx >= bytes.size()) {
      break;
    }
    const auto bit =
        static_cast<uint8_t>((static_cast<unsigned>(bytes[byte_idx]) >> (7u - (i % 8u))) & 1u);
    if (bit != 0u) {
      out.SetBit(width - 1u - i, Bit4::kOne);
    }
  }
  return out;
}

struct VcSlice {
  size_t offset = 0;
  size_t length = 0;
  bool valid = false;
};

Result<std::vector<VcSlice>> DecodePositionTable(uint8_t block_type,
                                                 std::span<const uint8_t> pt_bytes,
                                                 size_t wave_buf_size, size_t maxhandle) {
  std::vector<uint64_t> pos_offsets(maxhandle, 0u);
  std::vector<uint64_t> alias_targets(maxhandle, 0u);
  const uint64_t max_1based_pos = static_cast<uint64_t>(wave_buf_size) + 1u;
  uint64_t prev_pos = 0u;
  size_t pos = 0;
  size_t h = 0;

  auto record_positive_delta = [&](uint64_t delta, size_t handle_idx) -> Status {
    if (delta > max_1based_pos - prev_pos) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "FST position table offset overflows wave buffer size"));
    }
    prev_pos += delta;
    pos_offsets[handle_idx] = prev_pos;
    return OkStatus();
  };

  auto record_negative_alias = [&](int64_t neg_val, size_t handle_idx) -> Status {
    // Unsigned two's-complement negation avoids signed overflow UB on INT64_MIN.
    const uint64_t target_1based = (~static_cast<uint64_t>(neg_val)) + 1ULL;
    if (target_1based == 0u || target_1based > static_cast<uint64_t>(maxhandle)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "out-of-range dynamic alias in FST position table"));
    }
    alias_targets[handle_idx] = target_1based;
    return OkStatus();
  };

  if (block_type == kFstBlVcdataDynAlias2) {
    while (pos < pt_bytes.size() && h < maxhandle) {
      int64_t v = 0;
      if (!ReadSleb128(pt_bytes, pos, v)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "truncated SLEB128 in FST DYN_ALIAS2 position table"));
      }
      const auto uv = static_cast<uint64_t>(v);
      if ((uv & 1ULL) == 0ULL) {
        if (v < 0) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "negative zero-run length in FST position table"));
        }
        const uint64_t run = (uv == 0ULL) ? 1ULL : (uv >> 1u);
        if (run > static_cast<uint64_t>(maxhandle - h)) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "invalid zero-run length in FST position table"));
        }
        h += static_cast<size_t>(run);
      } else {
        // Arithmetic shift right by 1 without signed bitwise UB/warning:
        const int64_t signed_val = (v >= 0) ? static_cast<int64_t>(uv >> 1u)
                                            : static_cast<int64_t>((uv >> 1u) | (1ULL << 63u));
        if (signed_val > 0) {
          SVPP_RETURN_IF_ERROR(record_positive_delta(static_cast<uint64_t>(signed_val), h));
        } else if (signed_val < 0) {
          SVPP_RETURN_IF_ERROR(record_negative_alias(signed_val, h));
        }
        ++h;
      }
    }
  } else {
    // FST_BL_VCDATA (1) or FST_BL_VCDATA_DYN_ALIAS (5): direct SLEB128 delta offsets.
    while (pos < pt_bytes.size() && h < maxhandle) {
      int64_t v = 0;
      if (!ReadSleb128(pt_bytes, pos, v)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "truncated SLEB128 in FST position table"));
      }
      if (v > 0) {
        SVPP_RETURN_IF_ERROR(record_positive_delta(static_cast<uint64_t>(v), h));
      } else if (v < 0) {
        SVPP_RETURN_IF_ERROR(record_negative_alias(v, h));
      }
      ++h;
    }
  }

  // Convert 1-based positive offsets into [offset, length) slices.
  std::vector<VcSlice> slices(maxhandle);
  std::vector<size_t> active_handles;
  active_handles.reserve(maxhandle);
  for (size_t i = 0; i < maxhandle; ++i) {
    if (pos_offsets[i] > 0u) {
      const auto off0 = static_cast<size_t>(pos_offsets[i] - 1u);
      if (off0 > wave_buf_size) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "FST position table offset exceeds wave buffer size"));
      }
      slices[i].offset = off0;
      slices[i].valid = true;
      active_handles.push_back(i);
    }
  }
  for (size_t k = 0; k < active_handles.size(); ++k) {
    const size_t cur_h = active_handles[k];
    const size_t next_off =
        (k + 1u < active_handles.size()) ? slices[active_handles[k + 1u]].offset : wave_buf_size;
    if (next_off < slices[cur_h].offset) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "non-monotonic offsets in FST position table"));
    }
    slices[cur_h].length = next_off - slices[cur_h].offset;
  }
  // Resolve validated dynamic aliases iteratively to fixpoint (with cycle guard).
  constexpr size_t kMaxAliasHops = 64u;
  for (size_t i = 0; i < maxhandle; ++i) {
    if (alias_targets[i] == 0u) {
      continue;
    }
    auto cur = static_cast<size_t>(alias_targets[i] - 1u);
    size_t hops = 0u;
    while (alias_targets[cur] > 0u) {
      if (++hops > kMaxAliasHops || cur == i) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "cyclic or excessive dynamic alias chain in FST"));
      }
      cur = static_cast<size_t>(alias_targets[cur] - 1u);
    }
    slices[i] = slices[cur];
  }
  return slices;
}

Status DecodeHandleVcStream(std::span<const uint8_t> vc_bytes, uint32_t width,
                            const std::vector<uint64_t>& times, const std::vector<SignalId>& sigs,
                            WaveDb& db) {
  size_t pos = 0;
  uint64_t tidx = 0;
  while (pos < vc_bytes.size()) {
    uint64_t v = 0;
    if (!ReadUleb128(vc_bytes, pos, v)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ULEB128 in FST VC stream"));
    }
    if (width == 1u) {
      uint64_t tdelta = 0;
      Bit4 bit = Bit4::kX;
      if ((v & 1ULL) == 0ULL) {
        bit = ((v & 2ULL) != 0ULL) ? Bit4::kOne : Bit4::kZero;
        tdelta = v >> 2u;
      } else {
        bit = DecodeExt1Bit(v >> 1u);
        tdelta = v >> 4u;
      }
      if (tdelta > times.size() || tidx + tdelta >= times.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "FST 1-bit VC time index out of bounds"));
      }
      tidx += tdelta;
      Logic4 lv(1, false);
      lv.SetBit(0, bit);
      for (SignalId sid : sigs) {
        db.RecordTransition(sid, times[static_cast<size_t>(tidx)], 0, lv);
      }
    } else {
      const bool is_four_state = (v & 1ULL) != 0ULL;
      const uint64_t tdelta = v >> 1u;
      if (tdelta > times.size() || tidx + tdelta >= times.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "FST vector VC time index out of bounds"));
      }
      tidx += tdelta;
      Logic4 lv(width, false);
      if (is_four_state) {
        if (pos + width > vc_bytes.size()) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "truncated 4-state vector payload in FST VC stream"));
        }
        lv = ParseAsciiBitsMsb(vc_bytes.subspan(pos, width), width);
        pos += width;
      } else {
        const size_t nbytes = (static_cast<size_t>(width) + 7u) / 8u;
        if (pos + nbytes > vc_bytes.size()) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "truncated 2-state vector payload in FST VC stream"));
        }
        lv = UnpackTwoStateMsb(vc_bytes.subspan(pos, nbytes), width);
        pos += nbytes;
      }
      for (SignalId sid : sigs) {
        db.RecordTransition(sid, times[static_cast<size_t>(tidx)], 0, lv);
      }
    }
  }
  return OkStatus();
}

}  // namespace

Result<WaveDb> WaveDb::LoadFst(const std::filesystem::path& path, uint64_t max_wave_bytes) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open FST file '{}'", path.string())));
  }
  const std::streamoff end_pos = in.tellg();
  if (std::cmp_less(end_pos, 1u + kFstHdrSectionLen)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("FST file '{}' is truncated", path.string())));
  }
  if (std::cmp_greater(end_pos, kMaxFstFileBytes)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("FST file '{}' exceeds maximum allowed size ({} bytes)",
                                    path.string(), kMaxFstFileBytes)));
  }
  const auto file_size = static_cast<size_t>(end_pos);
  std::vector<uint8_t> data(file_size);
  in.seekg(0, std::ios::beg);
  in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(file_size));
  if (!in.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed reading FST file '{}'", path.string())));
  }

  // Validate header block at offset 0.
  if (data[0] != kFstBlHdr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid FST header block type in '{}'", path.string())));
  }
  const uint64_t hdr_slen = ReadBe64(data.data() + 1u);
  if (hdr_slen != kFstHdrSectionLen || 1u + hdr_slen > data.size()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid FST header section length in '{}'", path.string())));
  }

  const uint8_t* hdr = data.data() + 9u;
  const uint64_t hdr_maxhandle = ReadBe64(hdr + 48u);
  const auto hdr_timescale = static_cast<int8_t>(hdr[64]);
  if (hdr_maxhandle > kMaxFstHandles) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "FST header handle count exceeds safety limit"));
  }

  // First pass: index all blocks.
  struct BlockSpan {
    uint8_t type = 0;
    size_t payload_offset = 0;
    size_t payload_size = 0;
  };
  std::optional<BlockSpan> geom_block;
  std::optional<BlockSpan> hier_block;
  bool saw_lz4_hier = false;
  std::vector<BlockSpan> vc_blocks;

  auto pos = static_cast<size_t>(1u + hdr_slen);
  while (pos < data.size()) {
    if (pos + 9u > data.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "truncated FST block header (corrupted file)"));
    }
    const uint8_t btype = data[pos];
    const uint64_t slen = ReadBe64(data.data() + pos + 1u);
    if (slen < 8u || slen > static_cast<uint64_t>(data.size() - pos - 1u)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "FST block length exceeds file bounds (truncated file)"));
    }
    const BlockSpan span{
        .type = btype,
        .payload_offset = pos + 9u,
        .payload_size = static_cast<size_t>(slen - 8u),
    };
    if (btype == kFstBlGeom) {
      geom_block = span;
    } else if (btype == kFstBlHier) {
      hier_block = span;
    } else if (btype == kFstBlHierLz4 || btype == kFstBlHierLz4Duo) {
      saw_lz4_hier = true;
    } else if (btype == kFstBlVcdata || btype == kFstBlVcdataDynAlias ||
               btype == kFstBlVcdataDynAlias2) {
      vc_blocks.push_back(span);
    }
    pos += static_cast<size_t>(1u + slen);
  }

  if (!geom_block.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST file is missing required GEOM block"));
  }
  if (!hier_block.has_value()) {
    if (saw_lz4_hier) {
      return std::unexpected(Error::Make(
          ErrorCode::kUnsupportedConstruct,
          "FST file uses LZ4-compressed hierarchy (re-export with zlib-compressed FST)"));
    }
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST file is missing required HIER block"));
  }

  // Decode GEOM block.
  if (geom_block->payload_size < 16u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST GEOM block is truncated"));
  }
  const std::span<const uint8_t> geom_raw(data.data() + geom_block->payload_offset,
                                          geom_block->payload_size);
  const uint64_t geom_ulen = ReadBe64(geom_raw.data());
  const uint64_t geom_cnt = ReadBe64(geom_raw.data() + 8u);
  if (geom_cnt > kMaxFstHandles) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST GEOM handle count exceeds limit"));
  }
  const std::span<const uint8_t> geom_body = geom_raw.subspan(16u);
  std::vector<uint8_t> geom_bytes;
  if (geom_body.size() == geom_ulen) {
    geom_bytes.assign(geom_body.begin(), geom_body.end());
  } else {
    SVPP_ASSIGN_OR_RETURN(geom_bytes, ZlibOrGzipDecompress(geom_body, geom_ulen));
  }

  std::vector<uint32_t> handle_widths;
  handle_widths.reserve(static_cast<size_t>(geom_cnt));
  size_t gpos = 0;
  for (uint64_t i = 0; i < geom_cnt; ++i) {
    uint64_t w = 0;
    if (!ReadUleb128(geom_bytes, gpos, w)) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ULEB128 in FST GEOM block"));
    }
    if (w > kMaxFstSignalWidth && w != 0xFFFF'FFFFu) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "FST signal width exceeds safety limit"));
    }
    handle_widths.push_back(static_cast<uint32_t>(w));
  }

  // Decode HIER block (gzip or zlib).
  if (hier_block->payload_size < 8u) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "FST HIER block is truncated"));
  }
  const std::span<const uint8_t> hier_raw(data.data() + hier_block->payload_offset,
                                          hier_block->payload_size);
  const uint64_t hier_ulen = ReadBe64(hier_raw.data());
  const std::span<const uint8_t> hier_body = hier_raw.subspan(8u);
  std::vector<uint8_t> hier_bytes;
  if (hier_body.size() == hier_ulen && hier_ulen > 0u &&
      (hier_body.size() < 2u || hier_body[0] != 0x1Fu || hier_body[1] != 0x8Bu)) {
    hier_bytes.assign(hier_body.begin(), hier_body.end());
  } else {
    SVPP_ASSIGN_OR_RETURN(hier_bytes, ZlibOrGzipDecompress(hier_body, hier_ulen));
  }

  WaveDb db;
  db.SetTimescaleExp(hdr_timescale);
  db.SetTimeunitExp(hdr_timescale);
  if (max_wave_bytes > 0u) {
    db.SetMemoryCapBytes(max_wave_bytes);
  }

  std::vector<std::string> scope_stack;
  size_t overflow_scope_depth = 0u;
  std::vector<std::vector<SignalId>> handle_to_sigs(handle_widths.size());
  std::unordered_map<uint64_t, uint32_t> enum_handle_to_idx;
  std::optional<uint32_t> pending_enum_table_idx;
  std::vector<WaveStructField> pending_struct_fields;
  uint64_t next_handle = 0;
  size_t hpos = 0;
  while (hpos < hier_bytes.size()) {
    const uint8_t tag = hier_bytes[hpos++];
    if (tag == kFstStVcdScope) {
      pending_enum_table_idx.reset();
      pending_struct_fields.clear();
      if (hpos >= hier_bytes.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST scope tag"));
      }
      (void)hier_bytes[hpos++];  // scope_type
      std::string sname;
      std::string comp_name;
      if (!ReadCString(hier_bytes, hpos, sname) || !ReadCString(hier_bytes, hpos, comp_name)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST scope name"));
      }
      if (scope_stack.size() < kMaxFstScopeDepth) {
        scope_stack.push_back(std::move(sname));
      } else {
        ++overflow_scope_depth;
      }
    } else if (tag == kFstStVcdUpscope) {
      pending_enum_table_idx.reset();
      pending_struct_fields.clear();
      if (overflow_scope_depth > 0u) {
        --overflow_scope_depth;
      } else if (!scope_stack.empty()) {
        scope_stack.pop_back();
      }
    } else if (tag == kFstHtAttrBegin) {
      if (hpos + 2u > hier_bytes.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST attribute begin"));
      }
      const uint8_t attr_type = hier_bytes[hpos++];
      const uint8_t subtype = hier_bytes[hpos++];
      std::string aname;
      uint64_t aval = 0;
      if (!ReadCString(hier_bytes, hpos, aname) || !ReadUleb128(hier_bytes, hpos, aval)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST attribute body"));
      }
      if (attr_type == kFstAtMisc && subtype == kFstMtEnumTable) {
        if (!aname.empty()) {
          WaveEnumTable tbl;
          if (ParseEnumTableAttr(aname, tbl)) {
            enum_handle_to_idx[aval] = db.AddEnumTable(std::move(tbl));
          }
        } else if (const auto it = enum_handle_to_idx.find(aval); it != enum_handle_to_idx.end()) {
          pending_enum_table_idx = it->second;
        } else {
          pending_enum_table_idx.reset();
        }
      } else if (attr_type == kFstAtPack && subtype == kFstPtPacked) {
        std::vector<WaveStructField> fields;
        if (ParsePackedStructAttr(aname, fields)) {
          pending_struct_fields = std::move(fields);
        }
      }
    } else if (tag == kFstHtAttrEnd) {
      pending_struct_fields.clear();
    } else {
      // Variable entry: var_type = tag
      if (hpos >= hier_bytes.size()) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST var direction"));
      }
      (void)hier_bytes[hpos++];  // var_dir
      std::string raw_name;
      uint64_t var_len = 0;
      uint64_t alias = 0;
      if (!ReadCString(hier_bytes, hpos, raw_name) || !ReadUleb128(hier_bytes, hpos, var_len) ||
          !ReadUleb128(hier_bytes, hpos, alias)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST var declaration"));
      }
      uint64_t h_idx = 0;
      if (alias == 0u) {
        h_idx = next_handle++;
      } else {
        h_idx = alias - 1u;
      }
      if (h_idx >= handle_widths.size()) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "FST var handle index exceeds GEOM handle count"));
      }
      std::string full_path;
      for (const std::string& sc : scope_stack) {
        if (!full_path.empty()) {
          full_path.push_back('.');
        }
        full_path += sc;
      }
      if (!full_path.empty()) {
        full_path.push_back('.');
      }
      full_path += StripTrailingBitRange(raw_name);
      uint32_t width = 1u;
      if (handle_widths[static_cast<size_t>(h_idx)] > 0u &&
          handle_widths[static_cast<size_t>(h_idx)] != 0xFFFF'FFFFu) {
        width = handle_widths[static_cast<size_t>(h_idx)];
      } else {
        if (var_len > kMaxFstSignalWidth) {
          return std::unexpected(
              Error::Make(ErrorCode::kIo, "FST hierarchy var_len exceeds safety limit"));
        }
        width = static_cast<uint32_t>(std::max<uint64_t>(1u, var_len));
      }
      const bool is_real_var = (tag == kFstVtVcdReal || tag == kFstVtVcdRealtime);
      const SignalId sid =
          db.AddSignal(std::move(full_path), is_real_var ? 64u : width, false, is_real_var);
      if (pending_enum_table_idx.has_value()) {
        db.SetSignalEnumTable(sid, *pending_enum_table_idx);
        pending_enum_table_idx.reset();
      }
      if (!pending_struct_fields.empty()) {
        db.SetSignalPackedStructFields(sid, pending_struct_fields);
        pending_struct_fields.clear();
      }
      handle_to_sigs[static_cast<size_t>(h_idx)].push_back(sid);
    }
  }

  // Second pass: decode all VCDATA blocks in order.
  for (size_t bidx = 0; bidx < vc_blocks.size(); ++bidx) {
    const BlockSpan& blk = vc_blocks[bidx];
    if (blk.payload_size < 24u + 24u + 8u) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "FST VCDATA block is truncated"));
    }
    const std::span<const uint8_t> p(data.data() + blk.payload_offset, blk.payload_size);
    const uint64_t blk_start_time = ReadBe64(p.data());
    size_t cur = 24u;  // skip start_time, end_time, mem_required

    // Bits (frame) section.
    uint64_t bits_ulen = 0;
    uint64_t bits_clen = 0;
    uint64_t bits_cnt = 0;
    if (!ReadUleb128(p, cur, bits_ulen) || !ReadUleb128(p, cur, bits_clen) ||
        !ReadUleb128(p, cur, bits_cnt) || bits_clen > p.size() - cur) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST VCDATA bits header"));
    }
    const std::span<const uint8_t> bits_raw = p.subspan(cur, static_cast<size_t>(bits_clen));
    cur += static_cast<size_t>(bits_clen);

    std::vector<uint8_t> bits_u;
    if (bits_clen == bits_ulen) {
      bits_u.assign(bits_raw.begin(), bits_raw.end());
    } else {
      SVPP_ASSIGN_OR_RETURN(bits_u, ZlibOrGzipDecompress(bits_raw, bits_ulen));
    }

    // Seed initial values from frame on block 0 (overwritten if a t=start_time VC event exists).
    if (bidx == 0u && !bits_u.empty()) {
      size_t bpos = 0;
      for (size_t h = 0; h < handle_widths.size() && h < bits_cnt; ++h) {
        const uint32_t w = handle_widths[h];
        if (w == 0xFFFF'FFFFu) {
          continue;
        }
        if (w == 0u) {
          // Standard FST stores `real` handles (`geom == 0`) as 8-byte IEEE-754 double frames.
          if (bpos + 8u > bits_u.size()) {
            break;
          }
          uint64_t raw_bits = 0u;
          std::memcpy(&raw_bits, bits_u.data() + bpos, sizeof(uint64_t));
          bpos += 8u;
          const Logic4 fv = Logic4::FromU64(64u, raw_bits, false);
          for (SignalId sid : handle_to_sigs[h]) {
            db.RecordTransition(sid, blk_start_time, 0, fv);
          }
          continue;
        }
        if (bpos + w > bits_u.size()) {
          break;
        }
        const Logic4 fv = ParseAsciiBitsMsb(std::span<const uint8_t>(bits_u).subspan(bpos, w), w);
        bpos += w;
        for (SignalId sid : handle_to_sigs[h]) {
          db.RecordTransition(sid, blk_start_time, 0, fv);
        }
      }
    }

    // Waves count & packtype.
    uint64_t waves_cnt = 0;
    if (!ReadUleb128(p, cur, waves_cnt) || cur >= p.size()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FST VCDATA waves header"));
    }
    const uint8_t packtype = p[cur++];
    const size_t waves_start = cur;

    // Parse footer from end of VCDATA payload: time table + position table.
    const size_t footer_off = p.size() - 24u;
    const uint64_t tt_ulen = ReadBe64(p.data() + footer_off);
    const uint64_t tt_clen = ReadBe64(p.data() + footer_off + 8u);
    const uint64_t tt_cnt = ReadBe64(p.data() + footer_off + 16u);
    if (tt_clen > footer_off - waves_start) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "FST VCDATA time table exceeds block bounds"));
    }
    const size_t tt_start = footer_off - static_cast<size_t>(tt_clen);
    if (tt_start < waves_start + 8u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "FST VCDATA position table length out of bounds"));
    }
    const uint64_t pt_len = ReadBe64(p.data() + tt_start - 8u);
    if (pt_len > tt_start - 8u - waves_start) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "FST VCDATA position table exceeds block bounds"));
    }
    const size_t pt_start = tt_start - 8u - static_cast<size_t>(pt_len);
    const std::span<const uint8_t> wave_buf = p.subspan(waves_start, pt_start - waves_start);
    const std::span<const uint8_t> pt_bytes = p.subspan(pt_start, static_cast<size_t>(pt_len));
    const std::span<const uint8_t> tt_raw = p.subspan(tt_start, static_cast<size_t>(tt_clen));

    std::vector<uint8_t> tt_u;
    if (tt_clen == tt_ulen) {
      tt_u.assign(tt_raw.begin(), tt_raw.end());
    } else {
      SVPP_ASSIGN_OR_RETURN(tt_u, ZlibOrGzipDecompress(tt_raw, tt_ulen));
    }

    if (tt_cnt > kMaxFstUncompressedBytes) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "FST time table count exceeds limit"));
    }
    std::vector<uint64_t> times;
    times.reserve(static_cast<size_t>(tt_cnt));
    size_t tpos = 0;
    uint64_t cur_t = 0;
    for (uint64_t i = 0; i < tt_cnt; ++i) {
      uint64_t dt = 0;
      if (!ReadUleb128(tt_u, tpos, dt)) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ULEB128 in FST time table"));
      }
      cur_t += dt;
      times.push_back(cur_t);
    }

    const size_t eff_handles =
        std::min<size_t>(handle_widths.size(), static_cast<size_t>(waves_cnt));
    SVPP_ASSIGN_OR_RETURN(const std::vector<VcSlice> slices,
                          DecodePositionTable(blk.type, pt_bytes, wave_buf.size(), eff_handles));

    for (size_t h = 0; h < eff_handles; ++h) {
      if (!slices[h].valid || slices[h].length == 0u || handle_to_sigs[h].empty()) {
        continue;
      }
      const uint32_t w = handle_widths[h];
      if (w == 0u || w == 0xFFFF'FFFFu) {
        continue;
      }
      const std::span<const uint8_t> raw_slice =
          wave_buf.subspan(slices[h].offset, slices[h].length);
      size_t spos = 0;
      uint64_t ulen = 0;
      if (!ReadUleb128(raw_slice, spos, ulen)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "truncated handle wave length in FST VCDATA"));
      }
      const std::span<const uint8_t> body = raw_slice.subspan(spos);
      if (ulen == 0u) {
        SVPP_RETURN_IF_ERROR(DecodeHandleVcStream(body, w, times, handle_to_sigs[h], db));
      } else if (packtype == static_cast<uint8_t>('Z')) {
        SVPP_ASSIGN_OR_RETURN(const std::vector<uint8_t> dec, ZlibOrGzipDecompress(body, ulen));
        SVPP_RETURN_IF_ERROR(DecodeHandleVcStream(dec, w, times, handle_to_sigs[h], db));
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kUnsupportedConstruct,
            fmt::format("unsupported FST wave packtype '{}' (only zlib 'Z' and raw supported)",
                        static_cast<char>(packtype))));
      }
    }
  }

  return db;
}

Result<WaveDb> WaveDb::LoadAuto(const std::filesystem::path& path, uint64_t max_wave_bytes) {
  const std::string ext = base::ToLowerAscii(path.extension().string());
  if (ext == ".fst") {
    return LoadFst(path, max_wave_bytes);
  }
  if (ext == ".vcd") {
    return LoadVcd(path, max_wave_bytes);
  }
  // Sniff magic header: FST starts with block_type=0 followed by big-endian section_length=329.
  std::ifstream probe(path, std::ios::binary);
  if (probe.is_open()) {
    std::array<uint8_t, 9> hdr{};
    probe.read(reinterpret_cast<char*>(hdr.data()), 9);
    if (probe.gcount() == 9 && hdr[0] == kFstBlHdr &&
        ReadBe64(hdr.data() + 1u) == kFstHdrSectionLen) {
      return LoadFst(path, max_wave_bytes);
    }
  }
  return LoadVcd(path, max_wave_bytes);
}

}  // namespace svpp::wavedb
