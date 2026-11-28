#include "svpp/lang/source.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <utility>

namespace svpp::lang {

void SourceManager::AddIncludeDir(std::filesystem::path dir) {
  include_dirs_.push_back(std::move(dir));
}

std::vector<uint32_t> SourceManager::BuildLineOffsets(std::string_view text) {
  std::vector<uint32_t> offsets;
  offsets.push_back(0u);
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n') {
      offsets.push_back(static_cast<uint32_t>(i + 1));
    }
  }
  return offsets;
}

uint32_t SourceManager::AddBuffer(std::string virtual_path, std::string content) {
  const auto id = static_cast<uint32_t>(files_.size() + 1);
  std::vector<uint32_t> offsets = BuildLineOffsets(content);
  files_.push_back(SourceFile{
      .id = id,
      .path = std::move(virtual_path),
      .content = std::move(content),
      .line_offsets = std::move(offsets),
  });
  return id;
}

Result<uint32_t> SourceManager::LoadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open SystemVerilog file '{}'", path.string())));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return AddBuffer(path.string(), ss.str());
}

Result<uint32_t> SourceManager::LoadInclude(std::string_view include_name, uint32_t including_file,
                                            SourceLoc directive_loc) {
  const std::filesystem::path req(include_name);
  if (req.is_absolute() && std::filesystem::exists(req)) {
    return LoadFile(req);
  }

  // 1. Search relative to the directory of the including file first (IEEE 1800 §22.4).
  if (const SourceFile* parent = GetFile(including_file); parent != nullptr) {
    const std::filesystem::path parent_dir = std::filesystem::path(parent->path).parent_path();
    if (!parent_dir.empty()) {
      const std::filesystem::path candidate = parent_dir / req;
      if (std::filesystem::exists(candidate)) {
        return LoadFile(candidate);
      }
    }
  }

  // 2. Search configured `+incdir+` / `-I` directories in order.
  for (const std::filesystem::path& dir : include_dirs_) {
    const std::filesystem::path candidate = dir / req;
    if (std::filesystem::exists(candidate)) {
      return LoadFile(candidate);
    }
  }

  // 3. Fallback: current working directory.
  if (std::filesystem::exists(req)) {
    return LoadFile(req);
  }

  return std::unexpected(Error::Make(ErrorCode::kCompile,
                                     fmt::format("`include file '{}' not found", include_name),
                                     directive_loc));
}

const SourceFile* SourceManager::GetFile(uint32_t file_id) const noexcept {
  if (file_id == 0 || file_id > files_.size()) {
    return nullptr;
  }
  return &files_[file_id - 1];
}

SourceLoc SourceManager::LookupLoc(uint32_t file_id, uint32_t byte_offset, uint32_t expansion_file,
                                   uint32_t expansion_line) const noexcept {
  const SourceFile* f = GetFile(file_id);
  if (f == nullptr || f->line_offsets.empty()) {
    return SourceLoc::Unknown();
  }
  const auto it = std::ranges::upper_bound(f->line_offsets, byte_offset);
  const size_t line_idx = (it == f->line_offsets.begin())
                              ? 0u
                              : static_cast<size_t>((it - f->line_offsets.begin()) - 1);
  const uint32_t line_start = f->line_offsets[line_idx];
  const uint32_t col = (byte_offset >= line_start) ? (byte_offset - line_start + 1u) : 1u;
  return SourceLoc{
      .file = file_id,
      .line = static_cast<uint32_t>(line_idx + 1),
      .column = col,
      .expansion_file = expansion_file,
      .expansion_line = expansion_line,
  };
}

std::string_view SourceManager::LineText(uint32_t file_id, uint32_t line) const noexcept {
  const SourceFile* f = GetFile(file_id);
  if (f == nullptr || line == 0 || line > f->line_offsets.size()) {
    return {};
  }
  const size_t start = f->line_offsets[line - 1];
  size_t end = (line < f->line_offsets.size()) ? f->line_offsets[line] : f->content.size();
  while (end > start && (f->content[end - 1] == '\n' || f->content[end - 1] == '\r')) {
    --end;
  }
  return std::string_view(f->content).substr(start, end - start);
}

std::string SourceManager::FormatLoc(SourceLoc loc) const {
  if (!loc.IsKnown()) {
    return "<unknown>";
  }
  const SourceFile* f = GetFile(loc.file);
  const std::string_view path = (f != nullptr) ? std::string_view(f->path) : "<unknown>";
  std::string out = fmt::format("{}:{}:{}", path, loc.line, loc.column);
  if (loc.HasExpansion()) {
    const SourceFile* ef = GetFile(loc.expansion_file);
    const std::string_view epath = (ef != nullptr) ? std::string_view(ef->path) : "<unknown>";
    out += fmt::format(" (expanded from {}:{})", epath, loc.expansion_line);
  }
  return out;
}

uint32_t SourceManager::AddMacroExpansion(std::string macro_name, SourceLoc call_loc,
                                          SourceLoc def_loc, uint32_t parent_id) {
  uint32_t top_file = call_loc.file;
  uint32_t top_line = call_loc.line;
  if (parent_id > 0 && parent_id <= expansions_.size()) {
    top_file = expansions_[parent_id - 1].top_file;
    top_line = expansions_[parent_id - 1].top_line;
  }
  expansions_.push_back(MacroExpansionRecord{
      .macro_name = std::move(macro_name),
      .call_loc = call_loc,
      .def_loc = def_loc,
      .parent_id = parent_id,
      .top_file = top_file,
      .top_line = top_line,
  });
  return static_cast<uint32_t>(expansions_.size());
}

std::vector<MacroExpansionFrame> SourceManager::GetMacroStack(uint32_t expansion_id) const {
  std::vector<MacroExpansionFrame> frames;
  uint32_t cur = expansion_id;
  uint32_t guard = 0;
  while (cur > 0 && cur <= expansions_.size() && guard++ < 64u) {
    const MacroExpansionRecord& rec = expansions_[cur - 1];
    const auto name_len = static_cast<uint32_t>(std::max<size_t>(1u, rec.macro_name.size() + 1u));
    frames.push_back(MacroExpansionFrame{
        .macro_name = rec.macro_name,
        .call_site = MakeSpan(rec.call_loc, name_len),
        .def_site = MakeSpan(rec.def_loc,
                             static_cast<uint32_t>(std::max<size_t>(1u, rec.macro_name.size()))),
    });
    cur = rec.parent_id;
  }
  return frames;
}

std::vector<MacroExpansionFrame> SourceManager::GetMacroStackForLoc(SourceLoc loc) const {
  if (!loc.HasExpansion()) {
    return {};
  }
  // Prefer an exact match on both top-level expansion site and macro definition file/line.
  for (size_t i = expansions_.size(); i > 0; --i) {
    const MacroExpansionRecord& rec = expansions_[i - 1];
    if (rec.top_file == loc.expansion_file && rec.top_line == loc.expansion_line &&
        rec.def_loc.file == loc.file && rec.def_loc.line == loc.line) {
      return GetMacroStack(static_cast<uint32_t>(i));
    }
  }
  // Fallback: match top-level expansion site.
  for (size_t i = expansions_.size(); i > 0; --i) {
    const MacroExpansionRecord& rec = expansions_[i - 1];
    if (rec.top_file == loc.expansion_file && rec.top_line == loc.expansion_line) {
      return GetMacroStack(static_cast<uint32_t>(i));
    }
  }
  return {MacroExpansionFrame{
      .macro_name = "<macro>",
      .call_site =
          MakeSpan(SourceLoc{.file = loc.expansion_file, .line = loc.expansion_line, .column = 1}),
      .def_site = {},
  }};
}

DiagnosticSpan SourceManager::MakeSpan(SourceLoc loc, uint32_t length, std::string label) const {
  DiagnosticSpan span = DiagnosticSpan::FromSourceLoc(loc, length, std::move(label));
  if (const SourceFile* f = GetFile(loc.file); f != nullptr) {
    span.file_path = f->path;
  }
  return span;
}

void SourceManager::EnrichDiagnostic(Diagnostic& diag, SourceLoc loc, uint32_t expansion_id) const {
  if (loc.IsKnown()) {
    if (!diag.span.IsKnown()) {
      diag.span = MakeSpan(loc, diag.span.length);
    } else if (diag.span.file_path.empty()) {
      if (const SourceFile* f = GetFile(diag.span.file_id); f != nullptr) {
        diag.span.file_path = f->path;
      }
    }
  }
  std::vector<MacroExpansionFrame> frames;
  if (expansion_id != 0) {
    frames = GetMacroStack(expansion_id);
  } else if (loc.HasExpansion()) {
    frames = GetMacroStackForLoc(loc);
  }
  if (!frames.empty()) {
    diag.AttachMacroStack(frames);
  }
}

SourceLookup SourceManager::MakeSourceLookup() const {
  return SourceLookup{
      .file_path = [this](uint32_t fid) -> std::string_view {
        const SourceFile* f = GetFile(fid);
        return (f != nullptr) ? std::string_view(f->path) : std::string_view{};
      },
      .line_text = [this](uint32_t fid, uint32_t line) -> std::string_view {
        return LineText(fid, line);
      },
  };
}

}  // namespace svpp::lang
