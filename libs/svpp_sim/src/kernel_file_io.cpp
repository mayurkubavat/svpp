// =============================================================================
// kernel_file_io.cpp — IEEE 1800-2023 §21.3 MCD/FD I/O & §21.4 ReadMem/WriteMem
// =============================================================================

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr uint32_t kFdFlag = 0x8000'0000u;
constexpr uint32_t kFdStdout = 0x8000'0001u;
constexpr uint32_t kFdStderr = 0x8000'0002u;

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

// =============================================================================
// 1. IEEE 1800-2023 §21.3 32-Bit MCD vs. Bit-31 FD File I/O
// =============================================================================

int32_t Kernel::Impl::ExecFopenMcd(std::string_view path_str) {
  if (!owner_kernel_->options_.allow_sv_file_io) {
    if (!runtime_error) {
      runtime_error = Error::Make(ErrorCode::kIo, "Simulator file I/O disabled for $fopen");
    }
    stop_requested = true;
    return 0;
  }
  uint32_t free_slot = 0u;
  for (uint32_t k = 1u; k <= 30u; ++k) {
    if (mcd_channels[k] == nullptr) {
      free_slot = k;
      break;
    }
  }
  if (free_slot == 0u) {
    return 0;
  }
  std::filesystem::path p(path_str);
  if (p.is_relative() && !active_work_dir.empty()) {
    p = active_work_dir / p;
  }
  auto of = std::make_unique<OpenFile>();
  of->mode = "w";
  of->readable = false;
  of->writable = true;
  of->stream.open(p, std::ios::out | std::ios::trunc);
  if (!of->stream.is_open()) {
    return 0;
  }
  mcd_channels[free_slot] = std::move(of);
  return static_cast<int32_t>(uint32_t{1u} << free_slot);
}

int32_t Kernel::Impl::ExecFopenFd(std::string_view path_str, std::string_view mode_str) {
  if (!owner_kernel_->options_.allow_sv_file_io) {
    if (!runtime_error) {
      runtime_error = Error::Make(ErrorCode::kIo, "Simulator file I/O disabled for $fopen");
    }
    stop_requested = true;
    return 0;
  }
  std::filesystem::path p(path_str);
  if (p.is_relative() && !active_work_dir.empty()) {
    p = active_work_dir / p;
  }
  std::ios::openmode om{};
  if (mode_str == "r" || mode_str == "rb") {
    om = std::ios::in;
  } else if (mode_str == "r+" || mode_str == "r+b" || mode_str == "rb+") {
    om = std::ios::in | std::ios::out;
  } else if (mode_str == "w" || mode_str == "wb") {
    om = std::ios::out | std::ios::trunc;
  } else if (mode_str == "w+" || mode_str == "w+b" || mode_str == "wb+") {
    om = std::ios::in | std::ios::out | std::ios::trunc;
  } else if (mode_str == "a" || mode_str == "ab") {
    om = std::ios::out | std::ios::app;
  } else if (mode_str == "a+" || mode_str == "a+b" || mode_str == "ab+") {
    om = std::ios::in | std::ios::out | std::ios::app;
  } else {
    return 0;
  }
  if (mode_str.find('b') != std::string_view::npos) {
    om |= std::ios::binary;
  }
  auto of = std::make_unique<OpenFile>();
  of->mode = std::string(mode_str);
  of->readable = (om & std::ios::in) != std::ios::openmode{};
  of->writable = (om & std::ios::out) != std::ios::openmode{};
  of->stream.open(p, om);
  if (!of->stream.is_open()) {
    return 0;
  }
  const uint32_t fd = kFdFlag | (next_fd_id++ & 0x7FFF'FFFFu);
  open_files.emplace(fd, std::move(of));
  return static_cast<int32_t>(fd);
}

void Kernel::Impl::ExecFclose(int32_t desc) {
  const auto u = static_cast<uint32_t>(desc);
  if (u == 0u) {
    return;
  }
  if ((u & kFdFlag) != 0u) {
    if (const auto fit = open_files.find(u); fit != open_files.end()) {
      fit->second->stream.close();
      open_files.erase(fit);
    }
    return;
  }
  for (uint32_t k = 1u; k <= 30u; ++k) {
    if ((u & (uint32_t{1u} << k)) != 0u && mcd_channels[k] != nullptr) {
      mcd_channels[k]->stream.close();
      mcd_channels[k].reset();
    }
  }
}

void Kernel::Impl::ExecFileWrite(int32_t desc, std::string_view text, bool newline) {
  const auto u = static_cast<uint32_t>(desc);
  if (u == 0u) {
    return;
  }
  if ((u & kFdFlag) != 0u) {
    if (u == kFdStdout || u == kFdStderr) {
      stdout_buf += text;
      if (newline) {
        stdout_buf.push_back('\n');
      }
      return;
    }
    const auto fit = open_files.find(u);
    if (fit == open_files.end() || !fit->second->stream.is_open()) {
      return;
    }
    if (!fit->second->writable) {
      fit->second->last_error = -1;
      fit->second->last_error_msg = "file descriptor not open for writing";
      return;
    }
    fit->second->stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (newline) {
      fit->second->stream.put('\n');
    }
    fit->second->stream.flush();
    if (fit->second->stream.fail()) {
      fit->second->last_error = -1;
      fit->second->last_error_msg = "write error on file descriptor";
    }
    return;
  }
  if ((u & 1u) != 0u) {
    stdout_buf += text;
    if (newline) {
      stdout_buf.push_back('\n');
    }
  }
  for (uint32_t k = 1u; k <= 30u; ++k) {
    if ((u & (uint32_t{1u} << k)) != 0u && mcd_channels[k] != nullptr &&
        mcd_channels[k]->stream.is_open()) {
      mcd_channels[k]->stream.write(text.data(), static_cast<std::streamsize>(text.size()));
      if (newline) {
        mcd_channels[k]->stream.put('\n');
      }
      mcd_channels[k]->stream.flush();
    }
  }
}

void Kernel::Impl::ExecFileFlush(std::optional<int32_t> desc) {
  if (!desc.has_value()) {
    for (uint32_t k = 1u; k <= 30u; ++k) {
      if (mcd_channels[k] != nullptr && mcd_channels[k]->stream.is_open()) {
        mcd_channels[k]->stream.flush();
      }
    }
    for (auto& [_, f] : open_files) {
      if (f != nullptr && f->stream.is_open()) {
        f->stream.flush();
      }
    }
    return;
  }
  const auto u = static_cast<uint32_t>(*desc);
  if ((u & kFdFlag) != 0u) {
    if (const auto fit = open_files.find(u);
        fit != open_files.end() && fit->second->stream.is_open()) {
      fit->second->stream.flush();
    }
    return;
  }
  for (uint32_t k = 1u; k <= 30u; ++k) {
    if ((u & (uint32_t{1u} << k)) != 0u && mcd_channels[k] != nullptr &&
        mcd_channels[k]->stream.is_open()) {
      mcd_channels[k]->stream.flush();
    }
  }
}

int32_t Kernel::Impl::ExecFgetsImpl(int32_t desc, std::string& line_out) {
  line_out.clear();
  const auto u = static_cast<uint32_t>(desc);
  if ((u & kFdFlag) == 0u) {
    return 0;
  }
  const auto fit = open_files.find(u);
  if (fit == open_files.end() || !fit->second->stream.is_open()) {
    return 0;
  }
  auto& file = *fit->second;
  if (!file.readable) {
    file.last_error = -1;
    file.last_error_msg = "file descriptor not open for reading";
    return 0;
  }
  if (file.pushed.has_value()) {
    const char ch = static_cast<char>(*file.pushed);
    file.pushed.reset();
    line_out.push_back(ch);
    if (ch == '\n') {
      return 1;
    }
  }
  std::string rest;
  if (!std::getline(file.stream, rest)) {
    return static_cast<int32_t>(line_out.size());
  }
  line_out += rest;
  if (!file.stream.eof()) {
    line_out.push_back('\n');
  }
  return static_cast<int32_t>(line_out.size());
}

int32_t Kernel::Impl::ExecFreadImpl(const ir::SimDesign& design, StateBuffer& state, int32_t desc,
                                    ArrayId arr_id, const ir::IrLvalue* dst_lv,
                                    std::optional<int64_t> start_opt,
                                    std::optional<int64_t> count_opt,
                                    std::vector<Logic4>& target_locs, uint64_t now) {
  const auto u = static_cast<uint32_t>(desc);
  if ((u & kFdFlag) == 0u) {
    return 0;
  }
  const auto fit = open_files.find(u);
  if (fit == open_files.end() || !fit->second->stream.is_open()) {
    return 0;
  }
  auto& file = *fit->second;
  if (!file.readable) {
    file.last_error = -1;
    file.last_error_msg = "file descriptor not open for reading";
    return 0;
  }
  auto read_byte = [&]() -> int {
    if (file.pushed.has_value()) {
      const int ch = *file.pushed;
      file.pushed.reset();
      return ch;
    }
    return file.stream.get();
  };
  auto read_word = [&](uint32_t width, bool is_signed, Logic4& out_val) -> uint32_t {
    const uint32_t nbytes = (width + 7u) / 8u;
    std::vector<uint8_t> bytes;
    bytes.reserve(nbytes);
    for (uint32_t b = 0; b < nbytes; ++b) {
      const int ch = read_byte();
      if (ch == std::char_traits<char>::eof()) {
        break;
      }
      bytes.push_back(static_cast<uint8_t>(ch));
    }
    if (bytes.empty()) {
      return 0u;
    }
    std::vector<uint32_t> words(WordCount(width), 0u);
    for (size_t i = 0; i < bytes.size(); ++i) {
      const size_t shift_bytes = (nbytes - 1u) - i;
      const size_t word_idx = shift_bytes / 4u;
      const auto bit_shift = static_cast<uint32_t>((shift_bytes % 4u) * 8u);
      if (word_idx < words.size()) {
        words[word_idx] |= static_cast<uint32_t>(bytes[i]) << bit_shift;
      }
    }
    out_val = Logic4::FromPlanes(width, is_signed, std::move(words),
                                 std::vector<uint32_t>(WordCount(width), 0u));
    return static_cast<uint32_t>(bytes.size());
  };

  if (arr_id.IsValid() && arr_id.Index() < design.arrays.size()) {
    const ir::SimArray& arr = design.arrays[arr_id.Index()];
    if (arr.dims.empty()) {
      return 0;
    }
    const ir::ArrayDimInfo& dim = arr.dims[0];
    const int64_t lo = std::min(dim.left, dim.right);
    const int64_t hi = std::max(dim.left, dim.right);
    const int64_t start = start_opt.value_or(lo);
    const int64_t max_elems =
        count_opt.has_value() ? std::max<int64_t>(0, *count_opt) : (hi - start + 1);
    int32_t total_bytes = 0;
    for (int64_t k = 0; k < max_elems; ++k) {
      const int64_t addr = start + k;
      const auto norm = arr.NormalizeIndex(0, addr);
      if (!norm.has_value()) {
        break;
      }
      Logic4 val = Logic4::Zero(arr.elem_width, arr.elem_signed);
      const uint32_t got = read_word(arr.elem_width, arr.elem_signed, val);
      if (got == 0u) {
        break;
      }
      CommitArrayWrite(state, arr_id, *norm, val, std::nullopt, 0u);
      total_bytes += static_cast<int32_t>(got);
    }
    return total_bytes;
  }

  if (dst_lv != nullptr) {
    Logic4 val = Logic4::Zero(dst_lv->width, dst_lv->is_signed);
    const uint32_t got = read_word(dst_lv->width, dst_lv->is_signed, val);
    if (got > 0u) {
      CommitBlockingLvalue(design, state, *dst_lv, val, target_locs, now, current_proc_);
    }
    return static_cast<int32_t>(got);
  }
  return 0;
}

int32_t Kernel::Impl::ExecFerrorImpl(int32_t desc, std::string& msg_out) {
  const auto u = static_cast<uint32_t>(desc);
  if (u == 0u || (u & kFdFlag) == 0u) {
    msg_out = "invalid or non-FD descriptor";
    return -1;
  }
  const auto fit = open_files.find(u);
  if (fit == open_files.end() || !fit->second->stream.is_open()) {
    msg_out = "closed or invalid file descriptor";
    return -1;
  }
  msg_out = fit->second->last_error_msg;
  return fit->second->last_error;
}

int32_t Kernel::Impl::ExecFilePosition(ir::SysFuncKind kind, int32_t fd, int32_t arg,
                                       int32_t origin) {
  using K = ir::SysFuncKind;
  const auto u = static_cast<uint32_t>(fd);
  if ((u & kFdFlag) == 0u) {
    return -1;
  }
  const auto it = open_files.find(u);
  if (it == open_files.end() || !it->second->stream.is_open()) {
    return -1;
  }
  auto& file = *it->second;
  auto& stream = file.stream;
  if (kind == K::kUngetc) {
    if (!file.readable || arg == -1 || file.pushed) {
      file.last_error = -1;
      file.last_error_msg = "ungetc failed on descriptor";
      return -1;
    }
    file.pushed = static_cast<unsigned char>(arg);
    stream.clear();
    return 0;
  }
  if (kind == K::kFgetc) {
    if (!file.readable) {
      file.last_error = -1;
      file.last_error_msg = "file descriptor not open for reading";
      return -1;
    }
    if (file.pushed) {
      const auto byte = *file.pushed;
      file.pushed.reset();
      return byte;
    }
    return stream.get();
  }
  auto* buf = stream.rdbuf();
  if (kind == K::kFtell) {
    const std::streamoff at = buf->pubseekoff(0, std::ios::cur);
    if (at < 0 || at > INT32_MAX) {
      file.last_error = -1;
      file.last_error_msg = "ftell failed";
      return -1;
    }
    return static_cast<int32_t>(at) - static_cast<int32_t>(file.pushed.has_value());
  }
  if (origin < 0 || origin > 2) {
    file.last_error = -1;
    file.last_error_msg = "invalid fseek origin";
    return -1;
  }
  const auto dir = origin == 0 ? std::ios::beg : origin == 1 ? std::ios::cur : std::ios::end;
  std::streamoff offset = arg;
  if (origin == 1 && file.pushed) {
    --offset;
  }
  if (buf->pubseekoff(offset, dir) == std::streampos(-1)) {
    file.last_error = -1;
    file.last_error_msg = "fseek failed";
    return -1;
  }
  stream.clear();
  file.pushed.reset();
  file.last_error = 0;
  file.last_error_msg.clear();
  return 0;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalFileIoSysFunc(const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      const ir::SysFuncIrExpr& node,
                                                      const std::vector<Logic4>& locals,
                                                      uint64_t now, uint32_t rec_depth) {
  switch (node.kind) {
    case ir::SysFuncKind::kFopen: {
      if (node.args.empty()) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      const EvalVal pv = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1);
      int32_t fd = 0;
      if (node.args.size() >= 2u && node.args[1] != nullptr) {
        const EvalVal mv = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1);
        fd = ExecFopenFd(pv.str, mv.str);
      } else {
        fd = ExecFopenMcd(pv.str);
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, fd, true)};
    }
    case ir::SysFuncKind::kFseek:
    case ir::SysFuncKind::kFtell:
    case ir::SysFuncKind::kRewind:
    case ir::SysFuncKind::kFgetc:
    case ir::SysFuncKind::kUngetc: {
      std::array<int32_t, 3> args{};
      for (size_t i = 0; i < node.args.size() && i < args.size(); ++i) {
        const auto value = EvalExpr(design, state, *node.args[i], locals, now, rec_depth + 1);
        args[i] = static_cast<int32_t>(value.logic.Resize(32, true).ToU64().value_or(0));
      }
      if (node.kind == ir::SysFuncKind::kUngetc) {
        std::swap(args[0], args[1]);
      }
      const int32_t rc = ExecFilePosition(node.kind, args[0], args[1], args[2]);
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, rc, true)};
    }
    case ir::SysFuncKind::kFeof: {
      if (node.args.empty()) {
        return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, 1u, true)};
      }
      const auto fd =
          static_cast<uint32_t>(EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                                    .logic.Resize(32, true)
                                    .ToU64()
                                    .value_or(0));
      const auto fit = ((fd & kFdFlag) != 0u) ? open_files.find(fd) : open_files.end();
      const bool at_eof =
          (fit == open_files.end() || !fit->second->stream.is_open() ||
           (!fit->second->pushed && fit->second->stream.peek() == std::char_traits<char>::eof()));
      return EvalVal{.is_string = false, .logic = Logic4::FromU64(32, at_eof ? 1u : 0u, true)};
    }
    case ir::SysFuncKind::kFgets: {
      if (node.args.size() < 2u || node.arg_lvals.empty() || !node.arg_lvals[0].has_value() ||
          mut_state_for_calls_ == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      const auto fd =
          static_cast<int32_t>(EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                                   .logic.Resize(32, true)
                                   .ToU64()
                                   .value_or(0));
      std::string line;
      const int32_t n = ExecFgetsImpl(fd, line);
      if (n <= 0) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      std::vector<Logic4> fallback_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
      if (const auto& lv0 = node.arg_lvals[0]; lv0.has_value()) {
        CommitBlockingLvalue(design, *mut_state_for_calls_, *lv0, Logic4::Zero(64), target_locs,
                             now, current_proc_, std::string_view(line));
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
    }
    case ir::SysFuncKind::kFread: {
      if (node.args.size() < 2u || node.args[1] == nullptr || mut_state_for_calls_ == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::Zero(32, true)};
      }
      const auto fd =
          static_cast<int32_t>(EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1)
                                   .logic.Resize(32, true)
                                   .ToU64()
                                   .value_or(0));
      std::optional<int64_t> start_opt;
      std::optional<int64_t> count_opt;
      if (node.args.size() >= 3u && node.args[2] != nullptr) {
        const EvalVal sv = EvalExpr(design, state, *node.args[2], locals, now, rec_depth + 1);
        start_opt =
            static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
      }
      if (node.args.size() >= 4u && node.args[3] != nullptr) {
        const EvalVal cv = EvalExpr(design, state, *node.args[3], locals, now, rec_depth + 1);
        count_opt =
            static_cast<int64_t>(cv.logic.Resize(64, cv.logic.IsSigned()).ToU64().value_or(0));
      }
      std::vector<Logic4> fallback_locs = locals;
      std::vector<Logic4>& target_locs =
          (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
      const ir::IrLvalue* dst_lv = nullptr;
      if (!node.arg_lvals.empty()) {
        if (const auto& lv0 = node.arg_lvals[0]; lv0.has_value()) {
          dst_lv = &(*lv0);
        }
      }
      const int32_t n = ExecFreadImpl(design, *mut_state_for_calls_, fd, node.array_target, dst_lv,
                                      start_opt, count_opt, target_locs, now);
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, n, true)};
    }
    case ir::SysFuncKind::kFerror: {
      if (node.args.empty() || node.args[0] == nullptr) {
        return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, -1, true)};
      }
      const auto fd =
          static_cast<int32_t>(EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1)
                                   .logic.Resize(32, true)
                                   .ToU64()
                                   .value_or(0));
      std::string msg;
      const int32_t code = ExecFerrorImpl(fd, msg);
      if (node.arg_lvals.size() >= 2u && mut_state_for_calls_ != nullptr) {
        if (const auto& lv1 = node.arg_lvals[1]; lv1.has_value()) {
          std::vector<Logic4> fallback_locs = locals;
          std::vector<Logic4>& target_locs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv1, Logic4::Zero(64), target_locs,
                               now, current_proc_, std::string_view(msg));
        }
      }
      return EvalVal{.is_string = false, .logic = Logic4::FromI64(32, code, true)};
    }
    default:
      return EvalVal{};
  }
}

void Kernel::Impl::ExecFileIoStmt(const ir::SimDesign& design, StateBuffer& state,
                                  const ir::FileIoIrStmt& node, std::vector<Logic4>& target_locs,
                                  uint64_t now, ProcessId pid) {
  if (node.kind == ir::FileIoIrStmt::Kind::kFflush) {
    if (node.fd_expr == nullptr) {
      ExecFileFlush(std::nullopt);
    } else {
      const auto fd =
          static_cast<int32_t>(EvalExpr(design, state, *node.fd_expr, target_locs, now, 0)
                                   .logic.Resize(32, true)
                                   .ToU64()
                                   .value_or(0));
      ExecFileFlush(fd);
    }
    return;
  }
  const auto fd =
      (node.fd_expr != nullptr)
          ? static_cast<int32_t>(EvalExpr(design, state, *node.fd_expr, target_locs, now, 0)
                                     .logic.Resize(32, true)
                                     .ToU64()
                                     .value_or(0))
          : 0;
  if (node.kind == ir::FileIoIrStmt::Kind::kFclose) {
    ExecFclose(fd);
  } else if (node.kind == ir::FileIoIrStmt::Kind::kFwrite ||
             node.kind == ir::FileIoIrStmt::Kind::kFdisplay) {
    const std::string formatted = FormatDisplayArgs(design, state, node.args, target_locs, now);
    ExecFileWrite(fd, formatted, node.kind == ir::FileIoIrStmt::Kind::kFdisplay);
  } else if (node.kind == ir::FileIoIrStmt::Kind::kFstrobe) {
    std::vector<Logic4> snap = target_locs;
    if (pid.IsValid() && pid.Index() < procs.size()) {
      snap =
          SnapshotEffectiveLocals(procs[pid.Index()].locals, procs[pid.Index()].shared_local_cells);
    }
    file_strobe_queue.push_back(FileStrobeEntry{
        .fd = fd,
        .stmt = &node,
        .locals_snapshot = std::move(snap),
        .owner_scope = ActiveScopeId(design),
    });
  } else if (node.kind == ir::FileIoIrStmt::Kind::kFgets) {
    if (!node.arg_lvals.empty()) {
      if (const auto& lv0 = node.arg_lvals[0]; lv0.has_value()) {
        std::string line;
        if (ExecFgetsImpl(fd, line) > 0) {
          CommitBlockingLvalue(design, state, *lv0, Logic4::Zero(64), target_locs, now, pid,
                               std::string_view(line));
        }
      }
    }
  } else if (node.kind == ir::FileIoIrStmt::Kind::kFscanf && !node.args.empty()) {
    const EvalVal fmt_v = EvalExpr(design, state, *node.args[0], target_locs, now, 0);
    (void)ExecFscanfImpl(design, fd, fmt_v.str, node.arg_lvals, 1u, target_locs, now);
  }
}

// =============================================================================
// 2. IEEE 1800-2023 §21.4 `$readmemh`/`$readmemb` & `$writememh`/`$writememb`
// =============================================================================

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
        const Logic4 v = state.ReadArrayElem(rm.array, lin)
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
        const Logic4 v = state.ReadArrayElem(rm.array, *norm)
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
