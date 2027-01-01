// =============================================================================
// libs/svpp_wavedb/src/fst_writer.cpp — Streaming Binary FST Waveform Writer
// =============================================================================
//
// @file fst_writer.cpp
// @brief Implements `MatchesDumpFilter()` and `FstWriter` zlib-compressed
//        VCDATA/GEOM/HIER/HDR block streaming.
//
// Invariants:
//   - Non-monotonic timestamps passed to `RecordChange()` are clamped to
//     `global_end_time` so delta time tables never suffer unsigned underflow.
//   - Any I/O or compression error during automatic `FlushVcBlock()` inside
//     `RecordChange()` is latched into `sticky_error` and propagated on `Flush()`
//     and `Close()`.
//   - Shares `detail::FormatArrayElementSuffix()` and `detail::HierNode` with
//     `wavedb.cpp` and `wavedb_vcd.cpp`.
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fst_internal.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/wavedb/fst.hpp"
#include "wavedb_internal.hpp"

namespace svpp::wavedb {

namespace {

using namespace fst_detail;

// Default FST unpacked-array expansion guards when `max_array_elems` is left at its 64K default.
constexpr uint64_t kMaxFstArrayTotalBits = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxFstTotalArrayElems = 262144u;

std::string Logic4ToAsciiMsb(const Logic4& v, uint32_t width) {
  std::string out(width, 'x');
  for (uint32_t i = 0; i < width; ++i) {
    const uint32_t bit_idx = width - 1u - i;
    out[i] = Bit4ToChar(v.Bit(bit_idx));
  }
  return out;
}

void EncodeVcEvent(std::vector<uint8_t>& stream, uint32_t width, uint64_t tdelta,
                   const Logic4& val) {
  if (width == 1u) {
    const Bit4 b = val.Bit(0);
    if (b == Bit4::kZero || b == Bit4::kOne) {
      const uint64_t code = (tdelta << 2u) | (b == Bit4::kOne ? 2ULL : 0ULL);
      AppendUleb128(stream, code);
    } else {
      const uint64_t ext = (b == Bit4::kZ) ? 1ULL : 0ULL;  // 0='x', 1='z'
      const uint64_t code = (tdelta << 4u) | (ext << 1u) | 1ULL;
      AppendUleb128(stream, code);
    }
    return;
  }

  if (val.IsKnown()) {
    AppendUleb128(stream, (tdelta << 1u) | 0ULL);
    const size_t nbytes = (static_cast<size_t>(width) + 7u) / 8u;
    const size_t base = stream.size();
    stream.resize(base + nbytes, 0u);
    for (uint32_t i = 0; i < width; ++i) {
      const uint32_t bit_idx = width - 1u - i;
      if (val.Bit(bit_idx) == Bit4::kOne) {
        stream[base + (i / 8u)] = static_cast<uint8_t>(stream[base + (i / 8u)] |
                                                       static_cast<uint8_t>(1u << (7u - (i % 8u))));
      }
    }
  } else {
    AppendUleb128(stream, (tdelta << 1u) | 1ULL);
    for (uint32_t i = 0; i < width; ++i) {
      const uint32_t bit_idx = width - 1u - i;
      stream.push_back(static_cast<uint8_t>(Bit4ToChar(val.Bit(bit_idx))));
    }
  }
}

struct AssignedHandle {
  uint32_t orig_index = 0;
  uint32_t width = 1;
};

struct AliasSignalSpec {
  std::string path;
  uint32_t target_orig_index = 0;
  uint32_t width = 1;
  bool is_wire = false;
  bool is_real = false;
};

void SerializeHierTree(const detail::HierNode& node, bool is_root, std::vector<uint8_t>& hier_buf,
                       std::vector<AssignedHandle>& handles, std::vector<int32_t>& orig_to_handle,
                       uint64_t& scope_count, uint64_t& var_count) {
  if (!is_root) {
    ++scope_count;
    hier_buf.push_back(kFstStVcdScope);
    hier_buf.push_back(kFstStVcdModule);
    hier_buf.insert(hier_buf.end(), node.name.begin(), node.name.end());
    hier_buf.push_back(0u);
    hier_buf.push_back(0u);  // empty component name
  }
  for (const auto& v : node.vars) {
    ++var_count;
    const bool has_struct = !v.packed_struct_fields.empty();
    if (has_struct) {
      AppendFstAttrBegin(hier_buf, kFstAtPack, kFstPtPacked,
                         FormatPackedStructAttr(v.packed_struct_fields),
                         static_cast<uint64_t>(v.packed_struct_fields.size()));
    }
    if (v.enum_handle.has_value()) {
      AppendFstAttrBegin(hier_buf, kFstAtMisc, kFstMtEnumTable, "", *v.enum_handle);
    }
    const uint8_t vtype = v.is_real ? kFstVtVcdReal
                                    : (v.enum_handle.has_value()
                                           ? kFstVtSvEnum
                                           : (v.is_wire ? kFstVtVcdWire : kFstVtVcdReg));
    hier_buf.push_back(vtype);
    hier_buf.push_back(0u);  // FST_VD_IMPLICIT
    hier_buf.insert(hier_buf.end(), v.leaf_name.begin(), v.leaf_name.end());
    hier_buf.push_back(0u);
    AppendUleb128(hier_buf, v.width);
    if (v.orig_index < orig_to_handle.size() && orig_to_handle[v.orig_index] >= 0) {
      AppendUleb128(hier_buf, static_cast<uint64_t>(orig_to_handle[v.orig_index]) + 1u);
    } else {
      const auto new_handle = static_cast<int32_t>(handles.size());
      if (v.orig_index < orig_to_handle.size()) {
        orig_to_handle[v.orig_index] = new_handle;
      }
      AppendUleb128(hier_buf, 0u);  // alias = 0 => assign next sequential handle
      handles.push_back(AssignedHandle{.orig_index = v.orig_index, .width = v.width});
    }
    if (has_struct) {
      AppendFstAttrEnd(hier_buf);
    }
  }
  for (const auto& ch : node.children) {
    SerializeHierTree(*ch, false, hier_buf, handles, orig_to_handle, scope_count, var_count);
  }
  if (!is_root) {
    hier_buf.push_back(kFstStVcdUpscope);
  }
}

}  // namespace

struct FstWriter::Impl {
  std::ofstream file;
  std::filesystem::path path;
  FstDumpFilter filter;
  bool is_open = false;
  std::optional<Error> sticky_error;

  // Mapping from original SignalId / spec index -> 0-based FST handle index (-1 if filtered out).
  std::vector<int32_t> orig_to_handle;
  std::vector<std::vector<uint32_t>> array_elem_to_spec;
  std::vector<uint32_t> handle_widths;
  std::vector<uint8_t> hier_uncompressed;
  uint64_t num_scopes = 0;
  uint64_t num_vars = 0;

  // Current VCDATA block accumulator.
  std::vector<std::string> frame_values;
  std::vector<std::string> cur_values;
  std::vector<uint64_t> block_times;
  std::vector<std::vector<uint8_t>> vc_streams;
  std::vector<uint64_t> last_tidx;
  uint64_t buffered_vc_bytes = 0;

  // Global file stats for header back-patch & `$dumpoff`/`$dumpon`/`$dumplimit`.
  bool has_any_time = false;
  bool dumping_enabled = true;
  bool hit_dump_limit = false;
  uint64_t dump_limit_bytes = 0;
  uint64_t bytes_written = 0;
  uint64_t global_start_time = 0;
  uint64_t global_end_time = 0;
  uint64_t num_vc_blocks = 0;

  Status WriteRawBlock(uint8_t btype, std::span<const uint8_t> payload, bool track_bytes = true) {
    std::vector<uint8_t> prefix;
    prefix.reserve(9);
    prefix.push_back(btype);
    AppendBe64(prefix, static_cast<uint64_t>(payload.size()) + 8u);
    file.write(reinterpret_cast<const char*>(prefix.data()),
               static_cast<std::streamsize>(prefix.size()));
    if (!payload.empty()) {
      file.write(reinterpret_cast<const char*>(payload.data()),
                 static_cast<std::streamsize>(payload.size()));
    }
    if (track_bytes) {
      bytes_written += prefix.size() + payload.size();
    }
    if (!file.good()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed writing FST '{}'", path.string())));
    }
    return OkStatus();
  }

  std::vector<uint8_t> BuildHeaderPayload() const {
    std::vector<uint8_t> hdr;
    hdr.reserve(kFstHdrSectionLen - 8u);
    AppendBe64(hdr, has_any_time ? global_start_time : 0u);
    AppendBe64(hdr, has_any_time ? global_end_time : 0u);
    const double magic = kFstRealEndiannessMagic;
    std::array<uint8_t, 8> magic_bytes{};
    std::memcpy(magic_bytes.data(), &magic, sizeof(magic));
    hdr.insert(hdr.end(), magic_bytes.begin(), magic_bytes.end());
    AppendBe64(hdr, 0u);  // writer_memory_use
    AppendBe64(hdr, num_scopes);
    AppendBe64(hdr, num_vars);
    AppendBe64(hdr, static_cast<uint64_t>(handle_widths.size()));
    AppendBe64(hdr, num_vc_blocks);
    hdr.push_back(static_cast<uint8_t>(filter.timescale_exp));

    constexpr std::string_view kWriter = "sv++ C++23 FST writer";
    for (size_t i = 0; i < 128u; ++i) {
      hdr.push_back(i < kWriter.size() ? static_cast<uint8_t>(kWriter[i]) : 0u);
    }
    constexpr std::string_view kDate = "sv++ deterministic trace\n";
    for (size_t i = 0; i < 26u; ++i) {
      hdr.push_back(i < kDate.size() ? static_cast<uint8_t>(kDate[i]) : 0u);
    }
    hdr.insert(hdr.end(), 93u, 0u);  // reserved
    hdr.push_back(0u);               // filetype = Verilog
    AppendBeI64(hdr, 0);             // timezero
    return hdr;
  }

  Status FlushVcBlock() {
    if (sticky_error.has_value()) {
      return std::unexpected(*sticky_error);
    }
    if (block_times.empty() || handle_widths.empty()) {
      return OkStatus();
    }
    const size_t nh = handle_widths.size();

    // 1. Frame bits section.
    std::vector<uint8_t> bits_u;
    for (size_t h = 0; h < nh; ++h) {
      bits_u.insert(bits_u.end(), frame_values[h].begin(), frame_values[h].end());
    }
    SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> bits_c, ZlibCompress(bits_u));
    if (bits_c.size() >= bits_u.size()) {
      bits_c = bits_u;
    }

    // 2. Waves & signed-LEB128 position table (with zero-run compression).
    std::vector<uint8_t> wave_buf;
    std::vector<uint8_t> pos_table;
    int64_t prev_pos = 0;
    uint64_t zero_run = 0;
    auto flush_zeros = [&]() {
      if (zero_run > 0u) {
        AppendSleb128(pos_table, static_cast<int64_t>(zero_run << 1u));
        zero_run = 0u;
      }
    };

    for (size_t h = 0; h < nh; ++h) {
      const auto& raw_vc = vc_streams[h];
      if (raw_vc.empty()) {
        ++zero_run;
        continue;
      }
      flush_zeros();
      const auto cur_pos = static_cast<uint64_t>(wave_buf.size()) + 1u;  // 1-based offset
      const uint64_t delta = cur_pos - static_cast<uint64_t>(prev_pos);
      prev_pos = static_cast<int64_t>(cur_pos);
      AppendSleb128(pos_table, static_cast<int64_t>((delta << 1u) | 1ULL));

      if (raw_vc.size() >= 32u) {
        SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> comp_vc, ZlibCompress(raw_vc));
        if (comp_vc.size() < raw_vc.size()) {
          AppendUleb128(wave_buf, static_cast<uint64_t>(raw_vc.size()));
          wave_buf.insert(wave_buf.end(), comp_vc.begin(), comp_vc.end());
        } else {
          AppendUleb128(wave_buf, 0u);
          wave_buf.insert(wave_buf.end(), raw_vc.begin(), raw_vc.end());
        }
      } else {
        AppendUleb128(wave_buf, 0u);
        wave_buf.insert(wave_buf.end(), raw_vc.begin(), raw_vc.end());
      }
    }
    flush_zeros();

    // 3. Delta-encoded time table (guaranteed non-decreasing).
    std::vector<uint8_t> tt_u;
    uint64_t prev_t = 0;
    for (uint64_t t : block_times) {
      const uint64_t safe_t = (t >= prev_t) ? t : prev_t;
      AppendUleb128(tt_u, safe_t - prev_t);
      prev_t = safe_t;
    }
    SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> tt_c, ZlibCompress(tt_u));
    if (tt_c.size() >= tt_u.size()) {
      tt_c = tt_u;
    }

    // 4. Assemble FST_BL_VCDATA_DYN_ALIAS2 block payload.
    std::vector<uint8_t> payload;
    payload.reserve(64u + bits_c.size() + wave_buf.size() + pos_table.size() + tt_c.size());
    AppendBe64(payload, block_times.front());
    AppendBe64(payload, block_times.back());
    AppendBe64(payload, static_cast<uint64_t>(bits_u.size()));
    AppendUleb128(payload, static_cast<uint64_t>(bits_u.size()));
    AppendUleb128(payload, static_cast<uint64_t>(bits_c.size()));
    AppendUleb128(payload, static_cast<uint64_t>(nh));
    payload.insert(payload.end(), bits_c.begin(), bits_c.end());
    AppendUleb128(payload, static_cast<uint64_t>(nh));
    payload.push_back(static_cast<uint8_t>('Z'));  // zlib packtype
    payload.insert(payload.end(), wave_buf.begin(), wave_buf.end());
    payload.insert(payload.end(), pos_table.begin(), pos_table.end());
    AppendBe64(payload, static_cast<uint64_t>(pos_table.size()));
    payload.insert(payload.end(), tt_c.begin(), tt_c.end());
    AppendBe64(payload, static_cast<uint64_t>(tt_u.size()));
    AppendBe64(payload, static_cast<uint64_t>(tt_c.size()));
    AppendBe64(payload, static_cast<uint64_t>(block_times.size()));

    if (dump_limit_bytes > 0u && (bytes_written + payload.size() + 9u) > dump_limit_bytes) {
      hit_dump_limit = true;
      block_times.clear();
      for (auto& s : vc_streams) {
        s.clear();
      }
      std::ranges::fill(last_tidx, 0u);
      buffered_vc_bytes = 0;
      return OkStatus();
    }

    if (Status st = WriteRawBlock(kFstBlVcdataDynAlias2, payload); !st.has_value()) {
      sticky_error = st.error();
      return st;
    }
    ++num_vc_blocks;

    // Carry current state into next block's frame & reset accumulators.
    frame_values = cur_values;
    block_times.clear();
    for (auto& s : vc_streams) {
      s.clear();
    }
    std::ranges::fill(last_tidx, 0u);
    buffered_vc_bytes = 0;
    return OkStatus();
  }

  Status OpenWithAliases(const std::filesystem::path& out_path,
                         const std::vector<SignalSpec>& signals,
                         const std::vector<AliasSignalSpec>& aliases, const FstDumpFilter& flt,
                         const std::vector<WaveEnumTable>* enum_tables = nullptr) {
    sticky_error.reset();
    path = out_path;
    filter = flt;
    SVPP_RETURN_IF_ERROR(base::EnsureParentDir(out_path));
    file.open(out_path, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to open FST output '{}'", out_path.string())));
    }

    hier_uncompressed.clear();
    std::vector<uint32_t> enum_idx_to_handle;
    if (enum_tables != nullptr && !enum_tables->empty()) {
      enum_idx_to_handle.assign(enum_tables->size(), 0u);
      uint32_t next_enum_handle = 1u;
      for (const SignalSpec& sp : signals) {
        if (sp.path.empty() || !sp.enum_table_idx.has_value() ||
            *sp.enum_table_idx >= enum_tables->size() || !MatchesDumpFilter(sp.path, flt)) {
          continue;
        }
        const uint32_t eidx = *sp.enum_table_idx;
        if (enum_idx_to_handle[eidx] == 0u && !(*enum_tables)[eidx].members.empty()) {
          enum_idx_to_handle[eidx] = next_enum_handle++;
          AppendFstAttrBegin(hier_uncompressed, kFstAtMisc, kFstMtEnumTable,
                             FormatEnumTableAttr((*enum_tables)[eidx]), enum_idx_to_handle[eidx]);
        }
      }
    }

    detail::HierNode root;
    for (size_t i = 0; i < signals.size(); ++i) {
      if (signals[i].path.empty() || !MatchesDumpFilter(signals[i].path, flt)) {
        continue;
      }
      std::optional<uint32_t> ehandle;
      if (signals[i].enum_table_idx.has_value() &&
          *signals[i].enum_table_idx < enum_idx_to_handle.size() &&
          enum_idx_to_handle[*signals[i].enum_table_idx] > 0u) {
        ehandle = enum_idx_to_handle[*signals[i].enum_table_idx];
      }
      detail::InsertSignalIntoTree(root, signals[i].path, signals[i].width, signals[i].is_wire,
                                   static_cast<uint32_t>(i), signals[i].is_real, ehandle,
                                   signals[i].packed_struct_fields);
    }
    for (const AliasSignalSpec& al : aliases) {
      if (al.path.empty() || al.target_orig_index >= signals.size() ||
          !MatchesDumpFilter(al.path, flt)) {
        continue;
      }
      detail::InsertSignalIntoTree(root, al.path, al.width, al.is_wire, al.target_orig_index,
                                   al.is_real);
    }

    num_scopes = 0;
    num_vars = 0;
    orig_to_handle.assign(signals.size(), -1);
    std::vector<AssignedHandle> assigned;
    SerializeHierTree(root, true, hier_uncompressed, assigned, orig_to_handle, num_scopes,
                      num_vars);

    handle_widths.clear();
    handle_widths.reserve(assigned.size());
    frame_values.clear();
    frame_values.reserve(assigned.size());
    for (const AssignedHandle& ah : assigned) {
      handle_widths.push_back(ah.width);
      frame_values.emplace_back(ah.width, 'x');
    }
    cur_values = frame_values;
    vc_streams.assign(assigned.size(), {});
    last_tidx.assign(assigned.size(), 0u);
    block_times.clear();
    buffered_vc_bytes = 0;
    has_any_time = false;
    dumping_enabled = true;
    hit_dump_limit = false;
    dump_limit_bytes = flt.dump_limit_bytes;
    bytes_written = 0;
    global_start_time = 0;
    global_end_time = 0;
    num_vc_blocks = 0;
    array_elem_to_spec.clear();

    // Write placeholder header block at offset 0 (back-patched on Close).
    const std::vector<uint8_t> placeholder_hdr = BuildHeaderPayload();
    SVPP_RETURN_IF_ERROR(WriteRawBlock(kFstBlHdr, placeholder_hdr));
    is_open = true;
    return OkStatus();
  }
};

FstWriter::FstWriter() : impl_(std::make_unique<Impl>()) {}

FstWriter::~FstWriter() {
  if (impl_ != nullptr && impl_->is_open) {
    const Status st = Close();
    (void)st;
  }
}

bool FstWriter::IsOpen() const noexcept {
  return impl_ != nullptr && impl_->is_open;
}

bool FstWriter::IsDumpingEnabled() const noexcept {
  return impl_ != nullptr && impl_->dumping_enabled;
}

bool FstWriter::HitDumpLimit() const noexcept {
  return impl_ != nullptr && impl_->hit_dump_limit;
}

uint64_t FstWriter::BytesWritten() const noexcept {
  return impl_ != nullptr ? impl_->bytes_written : 0u;
}

uint64_t FstWriter::FlushedBlockCount() const noexcept {
  return impl_ != nullptr ? impl_->num_vc_blocks : 0u;
}

uint64_t FstWriter::IncludedSignalCount() const noexcept {
  return impl_ != nullptr ? static_cast<uint64_t>(impl_->handle_widths.size()) : 0u;
}

void FstWriter::SetDumpingEnabled(bool enabled) noexcept {
  if (impl_ != nullptr) {
    impl_->dumping_enabled = enabled;
  }
}

void FstWriter::SetDumpLimitBytes(uint64_t limit_bytes) noexcept {
  if (impl_ != nullptr) {
    impl_->dump_limit_bytes = limit_bytes;
  }
}

Status FstWriter::Flush() {
  if (impl_ == nullptr || !impl_->is_open) {
    return OkStatus();
  }
  if (impl_->sticky_error.has_value()) {
    return std::unexpected(*impl_->sticky_error);
  }
  SVPP_RETURN_IF_ERROR(impl_->FlushVcBlock());
  impl_->file.flush();
  if (!impl_->file.good()) {
    impl_->sticky_error = Error::Make(ErrorCode::kIo, "FST flush failed");
    return std::unexpected(*impl_->sticky_error);
  }
  return OkStatus();
}

Status FstWriter::Open(const std::filesystem::path& path, const ir::SimDesign& design,
                       const FstDumpFilter& filter) {
  const std::vector<WaveEnumTable> enum_tables = detail::BuildWaveEnumTablesFromDesign(design);
  std::vector<SignalSpec> specs;
  specs.reserve(design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    const bool allowed = design.IsSignalWaveformAllowed(s.id);
    const std::optional<uint32_t> etbl =
        (s.enum_id.has_value() && *s.enum_id < enum_tables.size()) ? s.enum_id : std::nullopt;
    specs.push_back(SignalSpec{
        .path = allowed ? s.full_path : std::string{},
        .width = s.width,
        .is_wire = (s.net_kind != NetKind::kVar),
        .is_real = s.is_real,
        .enum_table_idx = etbl,
        .packed_struct_fields = detail::BuildWaveStructFields(s),
    });
  }
  std::vector<std::vector<uint32_t>> arr_map(design.arrays.size());
  if (filter.include_arrays) {
    uint64_t total_expanded_elems = 0u;
    const uint32_t max_arr = filter.max_array_elems;
    const bool apply_default_guards = (max_arr == kDefaultWaveMaxArrayElems);
    for (size_t ai = 0; ai < design.arrays.size(); ++ai) {
      const ir::SimArray& a = design.arrays[ai];
      const uint64_t total_bits =
          static_cast<uint64_t>(a.total_elems) * static_cast<uint64_t>(a.elem_width);
      if (!design.IsArrayWaveformAllowed(a.id) || a.total_elems == 0u ||
          (max_arr > 0u && a.total_elems > max_arr) ||
          (apply_default_guards &&
           (total_bits > kMaxFstArrayTotalBits ||
            total_expanded_elems + a.total_elems > kMaxFstTotalArrayElems))) {
        continue;
      }
      total_expanded_elems += a.total_elems;
      arr_map[ai].reserve(a.total_elems);
      for (uint32_t k = 0; k < a.total_elems; ++k) {
        const std::string suffix = detail::FormatArrayElementSuffix(a, k);
        arr_map[ai].push_back(static_cast<uint32_t>(specs.size()));
        specs.push_back(SignalSpec{
            .path = a.full_path + suffix,
            .width = a.elem_width,
            .is_wire = false,
            .is_real = false,
        });
      }
    }
  }
  std::vector<AliasSignalSpec> aliases;
  aliases.reserve(design.signal_aliases.size());
  for (const ir::SimSignalAlias& al : design.signal_aliases) {
    if (al.ip_protected || !al.target.IsValid() || al.target.Index() >= design.signals.size() ||
        !design.IsSignalWaveformAllowed(al.target)) {
      continue;
    }
    const ir::SimSignal& target = design.signals[al.target.Index()];
    aliases.push_back(AliasSignalSpec{
        .path = al.full_path,
        .target_orig_index = static_cast<uint32_t>(al.target.Index()),
        .width = target.width,
        .is_wire = (al.net_kind != NetKind::kVar),
        .is_real = target.is_real,
    });
  }
  FstDumpFilter eff = filter;
  if (filter.timescale_exp == -9 && design.timescale.precision_exp != -9) {
    eff.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
  }
  if (impl_->is_open) {
    SVPP_RETURN_IF_ERROR(Close());
  }
  SVPP_RETURN_IF_ERROR(impl_->OpenWithAliases(path, specs, aliases, eff, &enum_tables));
  impl_->array_elem_to_spec = std::move(arr_map);
  return OkStatus();
}

Status FstWriter::OpenSignals(const std::filesystem::path& path,
                              const std::vector<SignalSpec>& signals, const FstDumpFilter& filter,
                              const std::vector<WaveEnumTable>* enum_tables) {
  if (impl_->is_open) {
    SVPP_RETURN_IF_ERROR(Close());
  }
  return impl_->OpenWithAliases(path, signals, {}, filter, enum_tables);
}

void FstWriter::WriteInitial(uint64_t time, const std::vector<Logic4>& values) {
  if (!impl_->is_open || impl_->handle_widths.empty() || impl_->sticky_error.has_value()) {
    return;
  }
  for (size_t i = 0; i < values.size() && i < impl_->orig_to_handle.size(); ++i) {
    const int32_t h = impl_->orig_to_handle[i];
    if (h < 0) {
      continue;
    }
    const auto hu = static_cast<size_t>(h);
    const std::string ascii = Logic4ToAsciiMsb(values[i], impl_->handle_widths[hu]);
    impl_->frame_values[hu] = ascii;
    impl_->cur_values[hu] = ascii;
    RecordChange(time, SignalId(static_cast<uint32_t>(i)), values[i]);
  }
}

void FstWriter::WriteInitialArrays(uint64_t time, const ir::SimDesign& design,
                                   const StateBuffer& state) {
  if (!impl_->is_open || !impl_->dumping_enabled || impl_->hit_dump_limit ||
      impl_->sticky_error.has_value()) {
    return;
  }
  for (size_t ai = 0; ai < design.arrays.size() && ai < impl_->array_elem_to_spec.size(); ++ai) {
    const auto& spec_ids = impl_->array_elem_to_spec[ai];
    const ArrayId aid(static_cast<uint32_t>(ai));
    for (uint32_t k = 0; k < spec_ids.size(); ++k) {
      const uint32_t sid = spec_ids[k];
      if (sid >= impl_->orig_to_handle.size() || impl_->orig_to_handle[sid] < 0) {
        continue;
      }
      if (const auto v = state.ReadArrayElem(aid, k); v.has_value()) {
        const auto hu = static_cast<size_t>(impl_->orig_to_handle[sid]);
        const std::string ascii = Logic4ToAsciiMsb(*v, impl_->handle_widths[hu]);
        impl_->frame_values[hu] = ascii;
        impl_->cur_values[hu] = ascii;
        RecordChange(time, SignalId(sid), *v);
      }
    }
  }
}

void FstWriter::RecordArrayChange(uint64_t time, ArrayId arr, uint32_t linear_idx,
                                  const Logic4& value) {
  if (!impl_->is_open || !arr.IsValid() || arr.Index() >= impl_->array_elem_to_spec.size() ||
      linear_idx >= impl_->array_elem_to_spec[arr.Index()].size()) {
    return;
  }
  RecordChange(time, SignalId(impl_->array_elem_to_spec[arr.Index()][linear_idx]), value);
}

void FstWriter::RecordChange(uint64_t time, SignalId id, const Logic4& value) {
  if (!impl_->is_open || !impl_->dumping_enabled || impl_->hit_dump_limit ||
      impl_->sticky_error.has_value() || !id.IsValid() ||
      id.Index() >= impl_->orig_to_handle.size()) {
    return;
  }
  const int32_t h = impl_->orig_to_handle[id.Index()];
  if (h < 0) {
    return;
  }
  if (impl_->dump_limit_bytes > 0u &&
      (impl_->bytes_written + impl_->buffered_vc_bytes) >= impl_->dump_limit_bytes) {
    impl_->hit_dump_limit = true;
    return;
  }
  const auto hu = static_cast<size_t>(h);

  // Enforce non-decreasing timestamps so delta time encoding never underflows.
  if (!impl_->has_any_time) {
    impl_->has_any_time = true;
    impl_->global_start_time = time;
    impl_->global_end_time = time;
  } else if (time < impl_->global_end_time) {
    time = impl_->global_end_time;
  } else {
    impl_->global_end_time = time;
  }

  if (impl_->block_times.empty() || impl_->block_times.back() != time) {
    if (!impl_->block_times.empty() &&
        impl_->buffered_vc_bytes >= impl_->filter.vc_block_max_bytes) {
      if (Status st = impl_->FlushVcBlock(); !st.has_value()) {
        impl_->sticky_error = std::move(st).error();
        return;
      }
    }
    impl_->block_times.push_back(time);
  }

  const auto tidx = static_cast<uint64_t>(impl_->block_times.size() - 1u);
  const uint64_t tdelta = tidx - impl_->last_tidx[hu];
  impl_->last_tidx[hu] = tidx;

  const size_t before = impl_->vc_streams[hu].size();
  EncodeVcEvent(impl_->vc_streams[hu], impl_->handle_widths[hu], tdelta, value);
  impl_->buffered_vc_bytes += static_cast<uint64_t>(impl_->vc_streams[hu].size() - before);
  impl_->cur_values[hu] = Logic4ToAsciiMsb(value, impl_->handle_widths[hu]);
}

Status FstWriter::Close() {
  if (!impl_->is_open) {
    return OkStatus();
  }
  impl_->is_open = false;

  if (impl_->sticky_error.has_value()) {
    Error err = *impl_->sticky_error;
    impl_->file.close();
    return std::unexpected(std::move(err));
  }

  // 1. Flush final VCDATA block.
  if (Status st = impl_->FlushVcBlock(); !st.has_value()) {
    impl_->file.close();
    return st;
  }

  // 2. Write FST_BL_GEOM block.
  std::vector<uint8_t> geom_u;
  for (uint32_t w : impl_->handle_widths) {
    AppendUleb128(geom_u, w);
  }
  SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> geom_c, ZlibCompress(geom_u));
  if (geom_c.size() >= geom_u.size()) {
    geom_c = geom_u;
  }
  std::vector<uint8_t> geom_payload;
  geom_payload.reserve(16u + geom_c.size());
  AppendBe64(geom_payload, static_cast<uint64_t>(geom_u.size()));
  AppendBe64(geom_payload, static_cast<uint64_t>(impl_->handle_widths.size()));
  geom_payload.insert(geom_payload.end(), geom_c.begin(), geom_c.end());
  SVPP_RETURN_IF_ERROR(impl_->WriteRawBlock(kFstBlGeom, geom_payload));

  // 3. Write FST_BL_HIER block (gzip-compressed).
  SVPP_ASSIGN_OR_RETURN(std::vector<uint8_t> hier_c, GzipCompress(impl_->hier_uncompressed));
  std::vector<uint8_t> hier_payload;
  hier_payload.reserve(8u + hier_c.size());
  AppendBe64(hier_payload, static_cast<uint64_t>(impl_->hier_uncompressed.size()));
  hier_payload.insert(hier_payload.end(), hier_c.begin(), hier_c.end());
  SVPP_RETURN_IF_ERROR(impl_->WriteRawBlock(kFstBlHier, hier_payload));

  // 4. Back-patch FST_BL_HDR at offset 0.
  impl_->file.seekp(0, std::ios::beg);
  const std::vector<uint8_t> final_hdr = impl_->BuildHeaderPayload();
  SVPP_RETURN_IF_ERROR(impl_->WriteRawBlock(kFstBlHdr, final_hdr, false));
  impl_->file.flush();
  const bool ok = impl_->file.good();
  impl_->file.close();
  if (!ok) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed finalizing FST '{}'", impl_->path.string())));
  }
  return OkStatus();
}

}  // namespace svpp::wavedb
