/// @file dev_mcp_session.cpp
/// @brief Session lifecycle, stale-file mtime/FNV-1a reload detection, compilation cache,
///        and source-manager loading helpers (`libs/svpp_dev_mcp`).

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "dev_mcp_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::dev_mcp {

namespace {

enum class LineReadStatus : uint8_t {
  kOk,
  kEof,
  kTooLong,
};

LineReadStatus ReadBoundedLine(std::istream& in, std::string& line, size_t max_bytes) {
  line.clear();
  char ch = '\0';
  bool got_any = false;
  while (in.get(ch)) {
    got_any = true;
    if (ch == '\n') {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      return LineReadStatus::kOk;
    }
    if (line.size() < max_bytes) {
      line.push_back(ch);
    } else {
      while (in.get(ch)) {
        if (ch == '\n') {
          break;
        }
      }
      line.clear();
      return LineReadStatus::kTooLong;
    }
  }
  if (!got_any) {
    return LineReadStatus::kEof;
  }
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  return LineReadStatus::kOk;
}

bool SplitHeaderLine(std::string_view line, std::string& key_lower, std::string_view& value) {
  const size_t colon = line.find(':');
  if (colon == std::string_view::npos) {
    return false;
  }
  const std::string_view raw_key = base::TrimAscii(line.substr(0u, colon));
  if (raw_key.empty()) {
    return false;
  }
  key_lower = base::ToLowerAscii(raw_key);
  value = base::TrimAscii(line.substr(colon + 1u));
  return true;
}

enum class LengthParseStatus : uint8_t {
  kOk,
  kInvalid,
  kOversized,
};

LengthParseStatus ParseContentLengthValue(std::string_view val, size_t& out) noexcept {
  if (val.empty()) {
    return LengthParseStatus::kInvalid;
  }
  uint64_t acc = 0u;
  for (const char ch : val) {
    if (ch < '0' || ch > '9') {
      return LengthParseStatus::kInvalid;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (acc > (kMaxStdioMessageBytes - digit) / 10u) {
      return LengthParseStatus::kOversized;
    }
    acc = acc * 10u + digit;
  }
  out = static_cast<size_t>(acc);
  return LengthParseStatus::kOk;
}

}  // namespace

std::string_view Utf8SafePrefix(std::string_view text, size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return text;
  }
  if (max_bytes == 0u) {
    return {};
  }
  size_t i = max_bytes;
  while (i > 0u && (static_cast<unsigned char>(text[i - 1u]) & 0xC0u) == 0x80u) {
    --i;
  }
  if (i == 0u) {
    return {};
  }
  const unsigned char lead = static_cast<unsigned char>(text[i - 1u]);
  size_t expected = 1u;
  if ((lead & 0x80u) == 0x00u) {
    expected = 1u;
  } else if ((lead & 0xE0u) == 0xC0u) {
    expected = 2u;
  } else if ((lead & 0xF0u) == 0xE0u) {
    expected = 3u;
  } else if ((lead & 0xF8u) == 0xF0u) {
    expected = 4u;
  } else {
    return text.substr(0u, i - 1u);
  }
  const size_t kept = max_bytes - (i - 1u);
  if (kept < expected) {
    return text.substr(0u, i - 1u);
  }
  if (kept > expected) {
    return text.substr(0u, (i - 1u) + expected);
  }
  return text.substr(0u, max_bytes);
}

std::string_view Utf8SafeSuffix(std::string_view text, size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return text;
  }
  size_t start = text.size() - max_bytes;
  while (start < text.size() && (static_cast<unsigned char>(text[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  return text.substr(start);
}

std::string_view NetKindName(NetKind k) noexcept {
  switch (k) {
    case NetKind::kVar: return "var";
    case NetKind::kWire: return "wire";
    case NetKind::kTri0: return "tri0";
    case NetKind::kTri1: return "tri1";
    case NetKind::kWand: return "wand";
    case NetKind::kWor: return "wor";
    case NetKind::kTriand: return "triand";
    case NetKind::kTrior: return "trior";
    case NetKind::kSupply0: return "supply0";
    case NetKind::kSupply1: return "supply1";
    case NetKind::kTrireg: return "trireg";
  }
  return "var";
}

std::string_view HvlKindName(ir::HvlKind k) noexcept {
  switch (k) {
    case ir::HvlKind::kNone: return "none";
    case ir::HvlKind::kEvent: return "event";
    case ir::HvlKind::kSemaphore: return "semaphore";
    case ir::HvlKind::kMailbox: return "mailbox";
    case ir::HvlKind::kQueue: return "queue";
    case ir::HvlKind::kDynArray: return "dyn_array";
    case ir::HvlKind::kAssocArray: return "assoc_array";
    case ir::HvlKind::kString: return "string";
    case ir::HvlKind::kClassObject: return "class_object";
    case ir::HvlKind::kVirtualInterface: return "virtual_interface";
    case ir::HvlKind::kProcess: return "process";
    case ir::HvlKind::kCovergroup: return "covergroup";
    case ir::HvlKind::kFixedArrayRef: return "fixed_array_ref";
  }
  return "none";
}

std::string_view SimProcKindName(ir::SimProcessKind kind) noexcept {
  switch (kind) {
    case ir::SimProcessKind::kInitial: return "initial";
    case ir::SimProcessKind::kFinal: return "final";
    case ir::SimProcessKind::kAlways: return "always";
    case ir::SimProcessKind::kAlwaysComb: return "always_comb";
    case ir::SimProcessKind::kAlwaysFf: return "always_ff";
    case ir::SimProcessKind::kAlwaysLatch: return "always_latch";
    case ir::SimProcessKind::kContinuousAssign: return "assign";
    case ir::SimProcessKind::kGatePrimitive: return "gate";
  }
  return "unknown";
}

Result<uint32_t> ResolveThreads(yyjson_val* args, uint32_t default_threads) {
  uint64_t raw = default_threads;
  if (args != nullptr && yyjson_is_obj(args)) {
    if (yyjson_val* v = yyjson_obj_get(args, "threads"); v != nullptr && !yyjson_is_null(v)) {
      if (yyjson_is_uint(v)) {
        raw = yyjson_get_uint(v);
      } else if (yyjson_is_sint(v)) {
        const int64_t sv = yyjson_get_sint(v);
        if (sv < 1 || static_cast<uint64_t>(sv) > kMaxThreads) {
          return std::unexpected(Error::Make(
              ErrorCode::kInvalidOption,
              fmt::format("threads must be between 1 and {} (got {})", kMaxThreads, sv)));
        }
        raw = static_cast<uint64_t>(sv);
      } else {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidOption,
            fmt::format("threads must be an integer between 1 and {}", kMaxThreads)));
      }
    }
  }
  if (raw < 1u || raw > kMaxThreads) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("threads must be between 1 and {} (got {})", kMaxThreads, raw)));
  }
  return static_cast<uint32_t>(raw);
}

StdioFrame ReadNextStdioFrame(std::istream& in) {
  std::string line;
  while (true) {
    const LineReadStatus st = ReadBoundedLine(in, line, kMaxStdioMessageBytes);
    if (st == LineReadStatus::kEof) {
      return StdioFrame{.status = StdioReadStatus::kEof};
    }
    if (st == LineReadStatus::kTooLong) {
      return StdioFrame{
          .status = StdioReadStatus::kLineTooLong,
          .content_length_framed = false,
          .error_message =
              fmt::format("stdio message exceeds limit of {} bytes", kMaxStdioMessageBytes),
      };
    }
    if (!line.empty()) {
      break;
    }
  }

  const std::string_view trimmed = base::TrimAscii(line);
  std::string hdr_key;
  std::string_view hdr_val;
  const bool starts_header = !trimmed.empty() && trimmed.front() != '{' && trimmed.front() != '[' &&
                             SplitHeaderLine(line, hdr_key, hdr_val) &&
                             (hdr_key == "content-length" || hdr_key == "content-type");
  if (!starts_header) {
    return StdioFrame{
        .status = StdioReadStatus::kMessage,
        .content_length_framed = false,
        .payload = std::move(line),
    };
  }

  bool saw_content_length = false;
  bool invalid_length = false;
  bool oversized_length = false;
  size_t content_length = 0u;
  size_t header_count = 0u;

  auto process_header = [&](std::string_view hline) {
    std::string k;
    std::string_view v;
    if (!SplitHeaderLine(hline, k, v)) {
      return;
    }
    if (k == "content-length") {
      size_t parsed = 0u;
      const LengthParseStatus ps = ParseContentLengthValue(v, parsed);
      if (ps == LengthParseStatus::kInvalid) {
        invalid_length = true;
      } else if (ps == LengthParseStatus::kOversized) {
        oversized_length = true;
      } else if (saw_content_length && parsed != content_length) {
        invalid_length = true;
      } else {
        content_length = parsed;
      }
      saw_content_length = true;
    }
  };

  if (line.size() > kMaxStdioHeaderLineBytes) {
    return StdioFrame{
        .status = StdioReadStatus::kOversizedFrame,
        .content_length_framed = true,
        .error_message =
            fmt::format("stdio header exceeds limit of {} bytes", kMaxStdioHeaderLineBytes),
    };
  }
  process_header(line);
  ++header_count;

  while (true) {
    const LineReadStatus st = ReadBoundedLine(in, line, kMaxStdioHeaderLineBytes);
    if (st == LineReadStatus::kTooLong) {
      return StdioFrame{
          .status = StdioReadStatus::kOversizedFrame,
          .content_length_framed = true,
          .error_message =
              fmt::format("stdio header exceeds limit of {} bytes", kMaxStdioHeaderLineBytes),
      };
    }
    if (st == LineReadStatus::kEof) {
      if (invalid_length) {
        return StdioFrame{
            .status = StdioReadStatus::kInvalidFrame,
            .content_length_framed = true,
            .error_message = "invalid Content-Length header",
        };
      }
      if (oversized_length) {
        return StdioFrame{
            .status = StdioReadStatus::kOversizedFrame,
            .content_length_framed = true,
            .error_message =
                fmt::format("Content-Length exceeds limit of {} bytes", kMaxStdioMessageBytes),
        };
      }
      return StdioFrame{.status = StdioReadStatus::kEof, .content_length_framed = true};
    }
    if (line.empty()) {
      break;
    }
    if (header_count >= kMaxStdioHeaders) {
      return StdioFrame{
          .status = StdioReadStatus::kInvalidFrame,
          .content_length_framed = true,
          .error_message = fmt::format("stdio header count exceeds limit of {}", kMaxStdioHeaders),
      };
    }
    process_header(line);
    ++header_count;
  }

  if (!saw_content_length || invalid_length) {
    return StdioFrame{
        .status = StdioReadStatus::kInvalidFrame,
        .content_length_framed = true,
        .error_message = "invalid Content-Length header",
    };
  }
  if (oversized_length || content_length > kMaxStdioMessageBytes) {
    return StdioFrame{
        .status = StdioReadStatus::kOversizedFrame,
        .content_length_framed = true,
        .error_message =
            fmt::format("Content-Length exceeds limit of {} bytes", kMaxStdioMessageBytes),
    };
  }

  std::string body;
  std::array<char, 65536> buf{};
  size_t remaining = content_length;
  while (remaining > 0u) {
    const size_t want = std::min(remaining, buf.size());
    in.read(buf.data(), static_cast<std::streamsize>(want));
    const auto got = static_cast<size_t>(in.gcount());
    if (got == 0u) {
      return StdioFrame{.status = StdioReadStatus::kEof, .content_length_framed = true};
    }
    body.append(buf.data(), got);
    remaining -= got;
  }
  return StdioFrame{
      .status = StdioReadStatus::kMessage,
      .content_length_framed = true,
      .payload = std::move(body),
  };
}

void WriteStdioFrame(std::ostream& out, std::string_view payload, bool content_length_framed) {
  if (content_length_framed) {
    out << "Content-Length: " << payload.size() << "\r\n\r\n" << payload;
  } else {
    out << payload << '\n';
  }
  out.flush();
}

Result<std::string> ReadFileBytes(const std::filesystem::path& path) {
  std::error_code ec;
  const auto st = std::filesystem::status(path, ec);
  if (ec || !std::filesystem::exists(st)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("cannot stat '{}': {}", path.string(),
                                    ec ? ec.message() : "no such file")));
  }
  if (!std::filesystem::is_regular_file(st)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("refusing to read non-regular file '{}'", path.string())));
  }
  const uintmax_t fsize = std::filesystem::file_size(path, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("cannot determine size of '{}': {}", path.string(), ec.message())));
  }
  if (fsize > kMaxReadFileBytes) {
    return std::unexpected(Error::Make(
        ErrorCode::kResourceLimit,
        fmt::format("file '{}' size {} exceeds limit of {} bytes", path.string(), fsize,
                    kMaxReadFileBytes)));
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", path.string())));
  }
  std::string out;
  out.reserve(static_cast<size_t>(fsize));
  std::array<char, 65536> buf{};
  while (ifs) {
    ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    const auto got = static_cast<size_t>(ifs.gcount());
    if (got == 0u) {
      break;
    }
    if (out.size() + got > kMaxReadFileBytes) {
      return std::unexpected(Error::Make(
          ErrorCode::kResourceLimit,
          fmt::format("file '{}' grew beyond limit of {} bytes while reading", path.string(),
                      kMaxReadFileBytes)));
    }
    out.append(buf.data(), got);
  }
  if (ifs.bad()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to read '{}'", path.string())));
  }
  return out;
}

Result<SourceFileStamp> ComputeFileStamp(const std::filesystem::path& path) {
  std::error_code ec;
  const auto mtime = std::filesystem::last_write_time(path, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("cannot stat '{}': {}", path.string(), ec.message())));
  }
  SVPP_ASSIGN_OR_RETURN(const std::string data, ReadFileBytes(path));
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(mtime.time_since_epoch()).count();
  return SourceFileStamp{
      .path = path,
      .mtime_ns = static_cast<int64_t>(ns),
      .fnv1a_hash = base::Fnv1a64(data),
      .byte_size = data.size(),
  };
}

frontend::CompileOptions DevSession::BuildCompileOptions() const {
  frontend::CompileOptions opts;
  opts.include_dirs = includes;
  opts.defines = defines;
  if (top.has_value() && !top->empty()) {
    opts.top_module = *top;
    opts.top_modules.push_back(*top);
  }
  opts.features.enable_crv = true;
  opts.features.enable_coverage = true;
  return opts;
}

Result<bool> DevSession::RefreshIfStale() {
  if (is_inline || files.empty()) {
    return false;
  }
  bool changed = (file_stamps.size() != files.size());
  std::vector<SourceFileStamp> updated;
  updated.reserve(files.size());
  for (size_t i = 0; i < files.size(); ++i) {
    SVPP_ASSIGN_OR_RETURN(SourceFileStamp st, ComputeFileStamp(files[i]));
    if (!changed && (st.mtime_ns != file_stamps[i].mtime_ns ||
                     st.fnv1a_hash != file_stamps[i].fnv1a_hash ||
                     st.byte_size != file_stamps[i].byte_size)) {
      changed = true;
    }
    updated.push_back(std::move(st));
  }
  if (changed) {
    file_stamps = std::move(updated);
    ++reload_count;
    compiled_valid = false;
    kernel.reset();
    snapshots.clear();
    has_run = false;
    design.reset();
    compile_result = {};
  }
  return changed;
}

Status DevSession::EnsureCompiled(bool& reloaded_out) {
  SVPP_ASSIGN_OR_RETURN(const bool reloaded, RefreshIfStale());
  reloaded_out = reloaded;
  if (compiled_valid && design.has_value()) {
    return OkStatus();
  }
  kernel.reset();
  snapshots.clear();
  has_run = false;
  design.reset();
  const frontend::CompileOptions copts = BuildCompileOptions();
  if (is_inline) {
    compile_result = frontend::CompileStringWithDiagnostics(virtual_path, inline_source, copts);
  } else {
    compile_result = frontend::CompileFilesWithDiagnostics(files, copts);
  }
  if (!compile_result.Ok()) {
    compiled_valid = false;
    std::string detail = "compilation failed";
    for (const Diagnostic& d : compile_result.diagnostics.Diagnostics()) {
      if (d.severity == DiagnosticSeverity::kError) {
        detail = fmt::format("{}: {}", DiagnosticCodeId(d.code), d.message);
        break;
      }
    }
    return std::unexpected(Error::Make(ErrorCode::kCompile, std::move(detail)));
  }
  design = std::move(*compile_result.design);
  compile_result.design.reset();
  compiled_valid = true;
  return OkStatus();
}

Status DevSession::EnsureKernel(const sim::RunOptions& opts, bool force_reset) {
  bool reloaded = false;
  SVPP_RETURN_IF_ERROR(EnsureCompiled(reloaded));
  if (reloaded || force_reset || kernel == nullptr) {
    kernel.reset();
    kernel_opts = opts;
    kernel = std::make_unique<sim::Kernel>(*design, kernel_opts);
    has_run = false;
    last_run = {};
  }
  return OkStatus();
}

Result<std::string> DevSession::ReadCombinedSource() const {
  if (is_inline) {
    return inline_source;
  }
  std::string combined;
  for (const auto& p : files) {
    SVPP_ASSIGN_OR_RETURN(const std::string data, ReadFileBytes(p));
    combined += data;
    if (!combined.empty() && combined.back() != '\n') {
      combined.push_back('\n');
    }
  }
  return combined;
}

Status DevSession::LoadIntoSourceManager(sv::syntax::SourceManager& sm,
                                         std::vector<uint32_t>& file_ids) const {
  for (const auto& inc : includes) {
    sm.AddIncludeDir(inc);
  }
  file_ids.clear();
  if (is_inline) {
    file_ids.push_back(sm.AddBuffer(virtual_path, inline_source));
    return OkStatus();
  }
  for (const auto& f : files) {
    SVPP_ASSIGN_OR_RETURN(const uint32_t fid, sm.LoadFile(f));
    file_ids.push_back(fid);
  }
  return OkStatus();
}

Result<DevSession*> ResolveSession(DevMcpState& state, yyjson_val* args) {
  const std::string sid = GetOptStr(args, "session_id").value_or(state.active_session_id);
  if (sid.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        "no active session; call 'svdev_open' with 'source' or 'files' first"));
  }
  const auto it = state.sessions.find(sid);
  if (it == state.sessions.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown session_id '{}'", sid)));
  }
  return it->second.get();
}

}  // namespace svpp::dev_mcp
