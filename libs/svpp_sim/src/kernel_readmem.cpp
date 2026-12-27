// =============================================================================
// kernel_readmem.cpp — IEEE 1800-2023 §21.4 `$readmemh`/`$readmemb`/`$writemem*`
// =============================================================================

/// @file kernel_readmem.cpp
/// @brief Implements IEEE 1800-2023 §21.4 memory file load/save tasks
///        (`$readmemh`, `$readmemb`, `$writememh`, `$writememb`) with `@addr`
///        markers, comment stripping, and 4-state `X`/`Z` token parsing.

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

bool IsValidMemToken(std::string_view tok, bool is_hex) noexcept {
  if (tok.empty()) {
    return false;
  }
  bool has_digit = false;
  for (const char c : tok) {
    if (c == '_') {
      continue;
    }
    if (c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?') {
      has_digit = true;
      continue;
    }
    if (is_hex) {
      if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
        return false;
      }
      has_digit = true;
    } else {
      if (c != '0' && c != '1') {
        return false;
      }
      has_digit = true;
    }
  }
  return has_digit;
}

}  // namespace

Status Kernel::Impl::ExecReadMem(const ir::SimDesign& design, StateBuffer& state,
                                 const ir::ReadMemIrStmt& rm, const std::vector<Logic4>& locals,
                                 uint64_t now, const std::filesystem::path& work_dir) {
  const char* task_name = rm.is_write ? (rm.is_hex ? "$writememh" : "$writememb")
                                      : (rm.is_hex ? "$readmemh" : "$readmemb");
  if (!owner_kernel_->options_.allow_sv_file_io) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("Simulator file I/O disabled for {}", task_name)));
  }
  const EvalVal fn = EvalExpr(design, state, *rm.filename_expr, locals, now, 0);
  std::filesystem::path fpath(fn.str);
  if (fpath.is_relative() && !work_dir.empty()) {
    fpath = work_dir / fpath;
  }

  const ir::SimArray& arr = design.arrays[rm.array.Index()];

  if (rm.is_write) {
    std::ofstream out(fpath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to open {} file '{}'", task_name, fpath.string())));
    }
    auto fmt_elem = [&](const Logic4& elem) -> std::string {
      return rm.is_hex ? FormatHex(elem, /*trim_zeros=*/false)
                       : FormatBinary(elem, /*trim_zeros=*/false);
    };
    if (arr.dims.size() > 1u) {
      for (uint32_t lin = 0; lin < arr.total_elems; ++lin) {
        const Logic4 v = ReadArrayElemWithOverlay(state, rm.array, lin)
                             .value_or(Logic4::AllX(arr.elem_width, arr.elem_signed));
        out << fmt_elem(v) << '\n';
      }
      out.flush();
      return OkStatus();
    }
    const ir::ArrayDimInfo& dim = arr.dims[0];
    const int64_t lo = std::min(dim.left, dim.right);
    const int64_t hi = std::max(dim.left, dim.right);
    int64_t start_addr = lo;
    int64_t finish_addr = hi;
    if (rm.start_expr != nullptr) {
      const EvalVal sv = EvalExpr(design, state, *rm.start_expr, locals, now, 0);
      start_addr =
          static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
    }
    if (rm.finish_expr != nullptr) {
      const EvalVal fv = EvalExpr(design, state, *rm.finish_expr, locals, now, 0);
      finish_addr =
          static_cast<int64_t>(fv.logic.Resize(64, fv.logic.IsSigned()).ToU64().value_or(0));
    }
    if (start_addr < lo || start_addr > hi || finish_addr < lo || finish_addr > hi) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("{} address bounds [{}:{}] out of memory range [{}:{}]",
                                      task_name, start_addr, finish_addr, dim.left, dim.right)));
    }
    const int64_t step = (start_addr <= finish_addr) ? 1 : -1;
    for (int64_t cur = start_addr;; cur += step) {
      if (const auto norm = arr.NormalizeIndex(0, cur); norm.has_value()) {
        const Logic4 v = ReadArrayElemWithOverlay(state, rm.array, *norm)
                             .value_or(Logic4::AllX(arr.elem_width, arr.elem_signed));
        out << fmt_elem(v) << '\n';
      }
      if (cur == finish_addr) {
        break;
      }
    }
    out.flush();
    return OkStatus();
  }

  std::ifstream in(fpath, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open {} file '{}'", task_name, fpath.string())));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string content = ss.str();

  std::vector<std::string> tokens;
  size_t pos = 0;
  while (pos < content.size()) {
    if (std::isspace(static_cast<unsigned char>(content[pos])) != 0) {
      ++pos;
      continue;
    }
    if (content[pos] == '/' && pos + 1u < content.size() && content[pos + 1u] == '/') {
      while (pos < content.size() && content[pos] != '\n') {
        ++pos;
      }
      continue;
    }
    if (content[pos] == '/' && pos + 1u < content.size() && content[pos + 1u] == '*') {
      pos += 2u;
      while (pos + 1u < content.size() && (content[pos] != '*' || content[pos + 1u] != '/')) {
        ++pos;
      }
      pos = (pos + 1u < content.size()) ? (pos + 2u) : content.size();
      continue;
    }
    const size_t start = pos;
    while (pos < content.size() && std::isspace(static_cast<unsigned char>(content[pos])) == 0) {
      ++pos;
    }
    tokens.push_back(content.substr(start, pos - start));
  }

  if (arr.dims.size() > 1u) {
    uint32_t lin = 0;
    for (const std::string& tok : tokens) {
      if (tok.empty()) {
        continue;
      }
      if (tok[0] == '@') {
        lin = static_cast<uint32_t>(std::strtoull(tok.c_str() + 1, nullptr, 16));
        continue;
      }
      if (!IsValidMemToken(tok, rm.is_hex)) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, fmt::format("invalid {} data token '{}'", task_name, tok)));
      }
      if (lin < arr.total_elems) {
        const std::string lit = fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
        if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
          CommitArrayWrite(state, rm.array, lin, *lv, std::nullopt, 0u);
        }
        ++lin;
      }
    }
    return OkStatus();
  }

  const ir::ArrayDimInfo& dim = arr.dims[0];
  const int64_t lo = std::min(dim.left, dim.right);
  const int64_t hi = std::max(dim.left, dim.right);
  int64_t start_addr = lo;
  int64_t finish_addr = hi;
  if (rm.start_expr != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *rm.start_expr, locals, now, 0);
    start_addr = static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
  }
  if (rm.finish_expr != nullptr) {
    const EvalVal fv = EvalExpr(design, state, *rm.finish_expr, locals, now, 0);
    finish_addr =
        static_cast<int64_t>(fv.logic.Resize(64, fv.logic.IsSigned()).ToU64().value_or(0));
  }
  if (start_addr < lo || start_addr > hi || finish_addr < lo || finish_addr > hi) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("{} address bounds [{}:{}] out of memory range [{}:{}]",
                                    task_name, start_addr, finish_addr, dim.left, dim.right)));
  }
  const int64_t step = (start_addr <= finish_addr) ? 1 : -1;
  int64_t cur_addr = start_addr;

  for (const std::string& tok : tokens) {
    if (tok.empty()) {
      continue;
    }
    if (tok[0] == '@') {
      char* end = nullptr;
      const unsigned long long addr = std::strtoull(tok.c_str() + 1, &end, 16);
      if (end == tok.c_str() + 1 || *end != '\0') {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("invalid {} address marker '{}'", task_name, tok)));
      }
      cur_addr = static_cast<int64_t>(addr);
      if (cur_addr < lo || cur_addr > hi) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("{} address marker '{}' out of memory range [{}:{}]",
                                        task_name, tok, dim.left, dim.right)));
      }
      continue;
    }
    if (!IsValidMemToken(tok, rm.is_hex)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("invalid {} data token '{}'", task_name, tok)));
    }
    if ((step > 0 && cur_addr > finish_addr) || (step < 0 && cur_addr < finish_addr)) {
      break;
    }
    if (const auto norm = arr.NormalizeIndex(0, cur_addr); norm.has_value()) {
      const std::string lit = fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
      if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
        CommitArrayWrite(state, rm.array, *norm, *lv, std::nullopt, 0u);
      }
    }
    cur_addr += step;
  }
  return OkStatus();
}

}  // namespace svpp::sim
