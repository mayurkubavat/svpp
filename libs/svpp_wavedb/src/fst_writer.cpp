#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "fst_internal.hpp"
#include "svpp/wavedb/fst.hpp"

namespace svpp::wavedb {

namespace {

using namespace fst_detail;

size_t CountDots(std::string_view sv) noexcept {
  size_t c = 0;
  for (char ch : sv) {
    if (ch == '.') {
      ++c;
    }
  }
  return c;
}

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

struct HierNode {
  std::string name;
  std::vector<std::unique_ptr<HierNode>> children;
  std::unordered_map<std::string, size_t> child_index;
  struct VarEntry {
    std::string leaf_name;
    uint32_t width = 1;
    bool is_wire = false;
    bool is_real = false;
    uint32_t orig_index = 0;
  };
  std::vector<VarEntry> vars;
};

void InsertSignalIntoTree(HierNode& root, std::string_view full_path, uint32_t width, bool is_wire,
                          uint32_t orig_index, bool is_real = false) {
  HierNode* cur = &root;
  size_t pos = 0;
  while (true) {
    const size_t dot = full_path.find('.', pos);
    if (dot == std::string_view::npos) {
      cur->vars.push_back(HierNode::VarEntry{
          .leaf_name = std::string(full_path.substr(pos)),
          .width = std::max<uint32_t>(1u, is_real ? 64u : width),
          .is_wire = is_wire,
          .is_real = is_real,
          .orig_index = orig_index,
      });
      return;
    }
    const std::string seg(full_path.substr(pos, dot - pos));
    auto it = cur->child_index.find(seg);
    if (it == cur->child_index.end()) {
      const size_t idx = cur->children.size();
      auto node = std::make_unique<HierNode>();
      node->name = seg;
      cur->child_index.emplace(seg, idx);
      cur->children.push_back(std::move(node));
      cur = cur->children.back().get();
    } else {
      cur = cur->children[it->second].get();
    }
    pos = dot + 1u;
  }
}

struct AssignedHandle {
  uint32_t orig_index = 0;
  uint32_t width = 1;
};

void SerializeHierTree(const HierNode& node, bool is_root, std::vector<uint8_t>& hier_buf,
                       std::vector<AssignedHandle>& handles, uint64_t& scope_count) {
  if (!is_root) {
    ++scope_count;
    hier_buf.push_back(kFstStVcdScope);
    hier_buf.push_back(kFstStVcdModule);
    hier_buf.insert(hier_buf.end(), node.name.begin(), node.name.end());
    hier_buf.push_back(0u);
    hier_buf.push_back(0u);  // empty component name
  }
  for (const auto& v : node.vars) {
    hier_buf.push_back(v.is_real ? kFstVtVcdReal : (v.is_wire ? kFstVtVcdWire : kFstVtVcdReg));
    hier_buf.push_back(0u);  // FST_VD_IMPLICIT
    hier_buf.insert(hier_buf.end(), v.leaf_name.begin(), v.leaf_name.end());
    hier_buf.push_back(0u);
    AppendUleb128(hier_buf, v.width);
    AppendUleb128(hier_buf, 0u);  // alias = 0 => assign next sequential handle
    handles.push_back(AssignedHandle{.orig_index = v.orig_index, .width = v.width});
  }
  for (const auto& ch : node.children) {
    SerializeHierTree(*ch, false, hier_buf, handles, scope_count);
  }
  if (!is_root) {
    hier_buf.push_back(kFstStVcdUpscope);
  }
}

std::string EncodeVcdId(uint32_t index) {
  std::string out;
  uint32_t n = index;
  do {
    out.push_back(static_cast<char>(33u + (n % 94u)));
    n /= 94u;
  } while (n > 0u);
  return out;
}

void EmitVcdHier(std::ofstream& out, const HierNode& node, bool is_root,
                 const std::vector<std::string>& vcd_ids) {
  if (!is_root) {
    out << "$scope module " << node.name << " $end\n";
  }
  for (const auto& v : node.vars) {
    const char* vkind = v.is_real ? "real " : (v.is_wire ? "wire " : "reg ");
    out << "$var " << vkind << (v.is_real ? 64u : v.width) << ' ' << vcd_ids[v.orig_index] << ' '
        << v.leaf_name << " $end\n";
  }
  for (const auto& ch : node.children) {
    EmitVcdHier(out, *ch, false, vcd_ids);
  }
  if (!is_root) {
    out << "$upscope $end\n";
  }
}

std::string_view FormatTimescaleVcd(int8_t exp) noexcept {
  switch (exp) {
    case 0:
      return "1s";
    case -3:
      return "1ms";
    case -6:
      return "1us";
    case -9:
      return "1ns";
    case -12:
      return "1ps";
    case -15:
      return "1fs";
    default:
      return "1ns";
  }
}

}  // namespace

bool MatchesSingleDumpScope(std::string_view path, uint32_t depth,
                            std::string_view scope) noexcept {
  const size_t last_dot = path.rfind('.');
  const std::string_view scope_path =
      (last_dot == std::string_view::npos) ? std::string_view{} : path.substr(0, last_dot);

  if (scope.empty()) {
    if (depth == 0u || scope_path.empty()) {
      return true;
    }
    const size_t scope_levels = CountDots(scope_path) + 1u;
    return scope_levels <= depth;
  }

  if (path == scope || scope_path == scope) {
    return true;
  }
  if (scope_path.size() > scope.size() && scope_path.starts_with(scope) &&
      scope_path[scope.size()] == '.') {
    if (depth == 0u) {
      return true;
    }
    const std::string_view suffix = scope_path.substr(scope.size() + 1u);
    const size_t rel_depth = 2u + CountDots(suffix);
    return rel_depth <= depth;
  }
  return false;
}

bool MatchesDumpFilter(std::string_view path, const FstDumpFilter& filter) noexcept {
  if (MatchesSingleDumpScope(path, filter.depth, filter.scope)) {
    return true;
  }
  for (const auto& [d, sc] : filter.extra_scopes) {
    if (MatchesSingleDumpScope(path, d, sc)) {
      return true;
    }
  }
  return false;
}

struct FstWriter::Impl {
  std::ofstream file;
  std::filesystem::path path;
  FstDumpFilter filter;
  bool is_open = false;

  // Mapping from original SignalId / spec index -> 0-based FST handle index (-1 if filtered out).
  std::vector<int32_t> orig_to_handle;
  std::vector<std::vector<uint32_t>> array_elem_to_spec;
  std::vector<uint32_t> handle_widths;
  std::vector<uint8_t> hier_uncompressed;
  uint64_t num_scopes = 0;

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
    AppendBe64(hdr, static_cast<uint64_t>(handle_widths.size()));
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

    // 3. Delta-encoded time table.
    std::vector<uint8_t> tt_u;
    uint64_t prev_t = 0;
    for (uint64_t t : block_times) {
      AppendUleb128(tt_u, t - prev_t);
      prev_t = t;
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

    SVPP_RETURN_IF_ERROR(WriteRawBlock(kFstBlVcdataDynAlias2, payload));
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
  SVPP_RETURN_IF_ERROR(impl_->FlushVcBlock());
  impl_->file.flush();
  return impl_->file.good() ? OkStatus()
                            : std::unexpected(Error::Make(ErrorCode::kIo, "FST flush failed"));
}

Status FstWriter::Open(const std::filesystem::path& path, const ir::SimDesign& design,
                       const FstDumpFilter& filter) {
  std::vector<SignalSpec> specs;
  specs.reserve(design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    // Preserve exact SignalId index mapping; hide IP-protected signals via empty path skip.
    const bool allowed = design.IsSignalWaveformAllowed(s.id);
    specs.push_back(SignalSpec{
        .path = allowed ? s.full_path : std::string{},
        .width = s.width,
        .is_wire = (s.net_kind != NetKind::kVar),
        .is_real = s.is_real,
    });
  }
  std::vector<std::vector<uint32_t>> arr_map(design.arrays.size());
  if (filter.include_arrays) {
    for (size_t ai = 0; ai < design.arrays.size(); ++ai) {
      const ir::SimArray& a = design.arrays[ai];
      if (!design.IsArrayWaveformAllowed(a.id) || a.total_elems == 0u || a.total_elems > 4096u) {
        continue;
      }
      arr_map[ai].reserve(a.total_elems);
      for (uint32_t k = 0; k < a.total_elems; ++k) {
        std::string suffix;
        if (a.dims.empty()) {
          suffix = fmt::format("[{}]", k);
        } else {
          std::vector<int32_t> idxs(a.dims.size(), 0);
          uint32_t rem = k;
          for (size_t d = a.dims.size(); d-- > 0u;) {
            const uint32_t cnt = std::max<uint32_t>(1u, a.dims[d].count);
            const uint32_t off = rem % cnt;
            rem /= cnt;
            idxs[d] = (a.dims[d].left <= a.dims[d].right)
                          ? (a.dims[d].left + static_cast<int32_t>(off))
                          : (a.dims[d].left - static_cast<int32_t>(off));
          }
          for (int32_t idx : idxs) {
            suffix += fmt::format("[{}]", idx);
          }
        }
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
  FstDumpFilter eff = filter;
  if (filter.timescale_exp == -9 && design.timescale.precision_exp != -9) {
    eff.timescale_exp = static_cast<int8_t>(design.timescale.precision_exp);
  }
  SVPP_RETURN_IF_ERROR(OpenSignals(path, specs, eff));
  impl_->array_elem_to_spec = std::move(arr_map);
  return OkStatus();
}

Status FstWriter::OpenSignals(const std::filesystem::path& path,
                              const std::vector<SignalSpec>& signals, const FstDumpFilter& filter) {
  if (impl_->is_open) {
    SVPP_RETURN_IF_ERROR(Close());
  }
  impl_->path = path;
  impl_->filter = filter;
  impl_->file.open(path, std::ios::binary | std::ios::trunc);
  if (!impl_->file.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open FST output '{}'", path.string())));
  }

  // Build deterministic scope hierarchy tree for all signals matching `$dumpvars` filter.
  HierNode root;
  for (size_t i = 0; i < signals.size(); ++i) {
    if (signals[i].path.empty() || !MatchesDumpFilter(signals[i].path, filter)) {
      continue;
    }
    InsertSignalIntoTree(root, signals[i].path, signals[i].width, signals[i].is_wire,
                         static_cast<uint32_t>(i), signals[i].is_real);
  }

  impl_->hier_uncompressed.clear();
  impl_->num_scopes = 0;
  std::vector<AssignedHandle> assigned;
  SerializeHierTree(root, true, impl_->hier_uncompressed, assigned, impl_->num_scopes);

  impl_->orig_to_handle.assign(signals.size(), -1);
  impl_->handle_widths.clear();
  impl_->handle_widths.reserve(assigned.size());
  impl_->frame_values.clear();
  impl_->frame_values.reserve(assigned.size());
  for (size_t h = 0; h < assigned.size(); ++h) {
    impl_->orig_to_handle[assigned[h].orig_index] = static_cast<int32_t>(h);
    impl_->handle_widths.push_back(assigned[h].width);
    impl_->frame_values.emplace_back(assigned[h].width, 'x');
  }
  impl_->cur_values = impl_->frame_values;
  impl_->vc_streams.assign(assigned.size(), {});
  impl_->last_tidx.assign(assigned.size(), 0u);
  impl_->block_times.clear();
  impl_->buffered_vc_bytes = 0;
  impl_->has_any_time = false;
  impl_->dumping_enabled = true;
  impl_->hit_dump_limit = false;
  impl_->dump_limit_bytes = filter.dump_limit_bytes;
  impl_->bytes_written = 0;
  impl_->global_start_time = 0;
  impl_->global_end_time = 0;
  impl_->num_vc_blocks = 0;
  impl_->array_elem_to_spec.clear();

  // Write placeholder header block at offset 0 (back-patched on Close).
  const std::vector<uint8_t> placeholder_hdr = impl_->BuildHeaderPayload();
  SVPP_RETURN_IF_ERROR(impl_->WriteRawBlock(kFstBlHdr, placeholder_hdr));
  impl_->is_open = true;
  return OkStatus();
}

void FstWriter::WriteInitial(uint64_t time, const std::vector<Logic4>& values) {
  if (!impl_->is_open || impl_->handle_widths.empty()) {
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
  if (!impl_->is_open || !impl_->dumping_enabled || impl_->hit_dump_limit) {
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
  if (!impl_->is_open || !impl_->dumping_enabled || impl_->hit_dump_limit || !id.IsValid() ||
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

  if (!impl_->has_any_time) {
    impl_->has_any_time = true;
    impl_->global_start_time = time;
  }
  impl_->global_end_time = std::max(impl_->global_end_time, time);

  if (impl_->block_times.empty() || impl_->block_times.back() != time) {
    if (!impl_->block_times.empty() &&
        impl_->buffered_vc_bytes >= impl_->filter.vc_block_max_bytes) {
      const Status st = impl_->FlushVcBlock();
      (void)st;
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

  // 1. Flush final VCDATA block.
  SVPP_RETURN_IF_ERROR(impl_->FlushVcBlock());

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
  impl_->file.close();
  return OkStatus();
}

FstRecorder::FstRecorder(FstWriter& writer, const ir::SimDesign& design, sim::PhaseHook* chained)
    : writer_(writer), design_(design), chained_(chained) {}

void FstRecorder::CaptureInitial(const StateBuffer& state) {
  std::vector<Logic4> init_vals;
  init_vals.reserve(design_.signals.size());
  for (const ir::SimSignal& s : design_.signals) {
    init_vals.push_back(state.ReadEffective(s.id).value_or(Logic4::AllX(s.width, s.is_signed)));
  }
  writer_.WriteInitial(0, init_vals);
  writer_.WriteInitialArrays(0, design_, state);
}

void FstRecorder::OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4& value,
                                ProcessId driver) {
  writer_.RecordChange(time, sig, value);
  if (chained_ != nullptr) {
    chained_->OnValueChange(time, delta, sig, value, driver);
  }
}

void FstRecorder::OnArrayValueChange(uint64_t time, uint32_t delta, ArrayId arr,
                                     uint32_t linear_idx, const Logic4& value, ProcessId driver) {
  writer_.RecordArrayChange(time, arr, linear_idx, value);
  if (chained_ != nullptr) {
    chained_->OnArrayValueChange(time, delta, arr, linear_idx, value, driver);
  }
}

void FstRecorder::OnDumpControl(const sim::DumpControlEvent& event) {
  switch (event.kind) {
    case sim::DumpControlEvent::Kind::kDumpOff:
      writer_.SetDumpingEnabled(false);
      break;
    case sim::DumpControlEvent::Kind::kDumpOn:
      writer_.SetDumpingEnabled(true);
      break;
    case sim::DumpControlEvent::Kind::kDumpLimit:
      writer_.SetDumpLimitBytes(event.limit_bytes);
      break;
    case sim::DumpControlEvent::Kind::kDumpFlush: {
      const Status st = writer_.Flush();
      (void)st;
      break;
    }
    default:
      break;
  }
  if (chained_ != nullptr) {
    chained_->OnDumpControl(event);
  }
}

void FstRecorder::OnTransactionEvent(const sim::TransactionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnTransactionEvent(event);
  }
}

void FstRecorder::OnBranchDecision(const sim::BranchDecision& decision) {
  if (chained_ != nullptr) {
    chained_->OnBranchDecision(decision);
  }
}

void FstRecorder::OnAssertionEvent(const sim::AssertionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnAssertionEvent(event);
  }
}

void FstRecorder::OnIllegalBinHit(const sim::IllegalBinHit& hit) {
  if (chained_ != nullptr) {
    chained_->OnIllegalBinHit(hit);
  }
}

void FstRecorder::OnPowerDomainEvent(const sim::PowerDomainEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPowerDomainEvent(event);
  }
}

void FstRecorder::OnPstTransitionEvent(const sim::PstTransitionEvent& event) {
  if (chained_ != nullptr) {
    chained_->OnPstTransitionEvent(event);
  }
}

void FstRecorder::OnPostponed(uint64_t time, const StateBuffer& state) {
  if (chained_ != nullptr) {
    chained_->OnPostponed(time, state);
  }
}

Status WaveDb::WriteFst(const std::filesystem::path& path, const FstDumpFilter& filter) const {
  FstDumpFilter eff = filter;
  if (filter.timescale_exp == -9 && timescale_exp_ != -9) {
    eff.timescale_exp = timescale_exp_;
  }
  std::vector<FstWriter::SignalSpec> specs;
  specs.reserve(signals_.size());
  for (const WaveSignalRecord& rec : signals_) {
    specs.push_back(FstWriter::SignalSpec{
        .path = rec.ip_protected_hidden ? std::string{} : rec.path,
        .width = rec.width,
        .is_wire = false,
        .is_real = rec.is_real,
    });
  }

  FstWriter writer;
  SVPP_RETURN_IF_ERROR(writer.OpenSignals(path, specs, eff));

  // Collect all transitions across included signals in deterministic (time, delta, signal_idx)
  // order.
  struct TimedEvent {
    uint64_t time = 0;
    uint32_t delta = 0;
    uint32_t sig_idx = 0;
    size_t tx_idx = 0;
  };
  std::vector<TimedEvent> events;
  for (size_t i = 0; i < signals_.size(); ++i) {
    if (signals_[i].ip_protected_hidden || !MatchesDumpFilter(signals_[i].path, eff)) {
      continue;
    }
    for (size_t k = 0; k < signals_[i].transitions.size(); ++k) {
      events.push_back(TimedEvent{
          .time = signals_[i].transitions[k].time,
          .delta = signals_[i].transitions[k].delta,
          .sig_idx = static_cast<uint32_t>(i),
          .tx_idx = k,
      });
    }
  }
  std::ranges::sort(events, [](const TimedEvent& a, const TimedEvent& b) {
    if (a.time != b.time) {
      return a.time < b.time;
    }
    if (a.delta != b.delta) {
      return a.delta < b.delta;
    }
    if (a.sig_idx != b.sig_idx) {
      return a.sig_idx < b.sig_idx;
    }
    return a.tx_idx < b.tx_idx;
  });

  if (!events.empty()) {
    // Seed initial frame values at the earliest timestamp if signals have t == start_time entries.
    const uint64_t t0 = events.front().time;
    std::vector<Logic4> init_vals;
    init_vals.reserve(signals_.size());
    bool any_init = false;
    for (const WaveSignalRecord& s : signals_) {
      if (!s.transitions.empty() && s.transitions.front().time == t0) {
        init_vals.push_back(s.transitions.front().value);
        any_init = true;
      } else {
        init_vals.push_back(Logic4::AllX(s.width, s.is_signed));
      }
    }
    if (any_init) {
      writer.WriteInitial(t0, init_vals);
    }
    for (const TimedEvent& ev : events) {
      const WaveTransition& tr = signals_[ev.sig_idx].transitions[ev.tx_idx];
      if (any_init && ev.tx_idx == 0u && tr.time == t0) {
        continue;  // already emitted via WriteInitial
      }
      writer.RecordChange(tr.time, SignalId(ev.sig_idx), tr.value);
    }
  }

  return writer.Close();
}

Status WaveDb::WriteVcd(const std::filesystem::path& path, const FstDumpFilter& filter) const {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open VCD output '{}'", path.string())));
  }

  const int8_t ts =
      (filter.timescale_exp == -9 && timescale_exp_ != -9) ? timescale_exp_ : filter.timescale_exp;
  out << "$version sv++ C++23 simulator $end\n";
  out << "$timescale " << FormatTimescaleVcd(ts) << " $end\n";

  HierNode root;
  std::vector<std::string> vcd_ids(signals_.size());
  uint32_t next_id = 0;
  for (size_t i = 0; i < signals_.size(); ++i) {
    if (signals_[i].ip_protected_hidden || !MatchesDumpFilter(signals_[i].path, filter)) {
      continue;
    }
    vcd_ids[i] = EncodeVcdId(next_id++);
    InsertSignalIntoTree(root, signals_[i].path, signals_[i].width, false, static_cast<uint32_t>(i),
                         signals_[i].is_real);
  }
  EmitVcdHier(out, root, true, vcd_ids);
  out << "$enddefinitions $end\n";

  struct TimedEvent {
    uint64_t time = 0;
    uint32_t delta = 0;
    uint32_t sig_idx = 0;
    size_t tx_idx = 0;
  };
  std::vector<TimedEvent> events;
  for (size_t i = 0; i < signals_.size(); ++i) {
    if (vcd_ids[i].empty()) {
      continue;
    }
    for (size_t k = 0; k < signals_[i].transitions.size(); ++k) {
      events.push_back(TimedEvent{
          .time = signals_[i].transitions[k].time,
          .delta = signals_[i].transitions[k].delta,
          .sig_idx = static_cast<uint32_t>(i),
          .tx_idx = k,
      });
    }
  }
  std::ranges::sort(events, [](const TimedEvent& a, const TimedEvent& b) {
    if (a.time != b.time) {
      return a.time < b.time;
    }
    if (a.delta != b.delta) {
      return a.delta < b.delta;
    }
    if (a.sig_idx != b.sig_idx) {
      return a.sig_idx < b.sig_idx;
    }
    return a.tx_idx < b.tx_idx;
  });

  std::optional<uint64_t> last_t;
  for (const TimedEvent& ev : events) {
    const WaveSignalRecord& s = signals_[ev.sig_idx];
    const WaveTransition& tr = s.transitions[ev.tx_idx];
    if (!last_t.has_value() || *last_t != tr.time) {
      out << '#' << tr.time << '\n';
      last_t = tr.time;
    }
    if (s.is_real) {
      const auto rv = std::bit_cast<double>(tr.value.Resize(64, false).ToU64().value_or(0));
      out << 'r' << fmt::format("{:.16g}", rv) << ' ' << vcd_ids[ev.sig_idx] << '\n';
    } else if (s.width == 1u) {
      out << Bit4ToChar(tr.value.Bit(0)) << vcd_ids[ev.sig_idx] << '\n';
    } else {
      out << 'b' << tr.value.ToVcdBits() << ' ' << vcd_ids[ev.sig_idx] << '\n';
    }
  }
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing VCD '{}'", path.string())));
  }
  return OkStatus();
}

}  // namespace svpp::wavedb
