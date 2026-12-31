// =============================================================================
// libs/svpp_vpi/src/vpi_uvm_hdl.cpp — IEEE 1800.2-2020 §21 UVM HDL Backdoor VPI
// =============================================================================
//
// @file vpi_uvm_hdl.cpp
// @brief Implements native VPI-backed UVM RAL backdoor routines (`uvm_hdl_*`).
//
// Invariants:
//   - Reuses `NormalizeSignalBitIndex()` from `vpi_internal.hpp`.
//   - Releases non-leaf transient handles before falling through so transient
//     handle counts never leak on invalid/non-leaf paths.
// =============================================================================

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vpi_internal.hpp"

namespace svpp::vpi {

namespace {

constexpr uint32_t kDefaultUvmHdlWidth = 1024u;
constexpr uint32_t kMaxUvmHdlWidth = 65536u;
constexpr size_t kStackVecValWords = 32u;  // 1024-bit stack fast path

uint32_t ClampUvmHdlWidth(uint64_t raw) noexcept {
  return static_cast<uint32_t>(std::clamp<uint64_t>(raw, 1u, kMaxUvmHdlWidth));
}

std::optional<uint32_t> PositiveLogic4ToWidth(const Logic4& lv) noexcept {
  if (lv.IsSigned() && lv.Width() > 0u && lv.Bit(lv.Width() - 1u) == Bit4::kOne) {
    return std::nullopt;
  }
  const auto v = lv.ToU64();
  if (!v.has_value() || *v == 0u) {
    return std::nullopt;
  }
  return ClampUvmHdlWidth(*v);
}

uint32_t ResolveUvmHdlMaxWidth(VpiSession::Impl& impl) {
  if (const auto sid = impl.design.FindSignal("uvm_pkg::UVM_HDL_MAX_WIDTH"); sid.has_value()) {
    const auto cur = impl.kernel.State().ReadEffective(*sid);
    const Logic4& lv = cur.has_value() ? *cur : impl.design.signals[sid->Index()].init_val;
    if (const auto w = PositiveLogic4ToWidth(lv); w.has_value()) {
      return *w;
    }
  }
  for (const ir::SimScope& sc : impl.design.scopes) {
    if (sc.full_path == "uvm_pkg" || sc.name == "uvm_pkg") {
      for (const auto& [pname, pval] : sc.localparams) {
        if (pname == "UVM_HDL_MAX_WIDTH") {
          if (const auto w = PositiveLogic4ToWidth(pval); w.has_value()) {
            return *w;
          }
        }
      }
    }
  }
  uint32_t min_dpi_w = 0u;
  for (const ir::SimSubprogram& sub : impl.design.subprograms) {
    const bool is_uvm_pkg_sub = sub.full_path.starts_with("uvm_pkg::");
    if (!sub.is_dpi_import && !is_uvm_pkg_sub) {
      continue;
    }
    const std::string_view fn = !sub.dpi_c_name.empty() ? std::string_view(sub.dpi_c_name)
                                                        : std::string_view(sub.full_path);
    const bool is_uvm_hdl_val_fn =
        fn == "uvm_hdl_read" || fn == "uvm_hdl_deposit" || fn == "uvm_hdl_force" ||
        fn == "uvm_hdl_release_and_read" || fn == "uvm_pkg::uvm_hdl_read" ||
        fn == "uvm_pkg::uvm_hdl_deposit" || fn == "uvm_pkg::uvm_hdl_force" ||
        fn == "uvm_pkg::uvm_hdl_release_and_read";
    if (is_uvm_hdl_val_fn && sub.args.size() >= 2u && sub.args[1].width > 0u) {
      min_dpi_w = (min_dpi_w == 0u) ? sub.args[1].width : std::min(min_dpi_w, sub.args[1].width);
    }
  }
  if (min_dpi_w > 0u) {
    return ClampUvmHdlWidth(min_dpi_w);
  }
  return kDefaultUvmHdlWidth;
}

struct ParsedPartSelect {
  std::string base_path;
  int32_t left = 0;
  int32_t right = 0;
  bool has_part_select = false;
  std::vector<int32_t> trailing_indices;
};

std::string NormalizeHdlPath(std::string_view raw) {
  while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
    raw.remove_prefix(1u);
  }
  while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
    raw.remove_suffix(1u);
  }
  while (!raw.empty() && (raw.front() == '.' || raw.front() == '/')) {
    raw.remove_prefix(1u);
  }
  std::string out(raw);
  for (char& ch : out) {
    if (ch == '/') {
      ch = '.';
    }
  }
  return out;
}

bool ParseInt32(std::string_view sv, int32_t& out) noexcept {
  if (sv.empty()) {
    return false;
  }
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && ptr == sv.data() + sv.size();
}

ParsedPartSelect ParseHdlSuffixes(std::string_view norm_path) {
  ParsedPartSelect parsed;
  std::string_view cur = norm_path;

  // Check for trailing `[msb:lsb]` part-select first.
  if (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    if (lb != std::string_view::npos) {
      const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
      const size_t colon = inside.find(':');
      if (colon != std::string_view::npos) {
        int32_t lhs = 0;
        int32_t rhs = 0;
        if (ParseInt32(inside.substr(0u, colon), lhs) &&
            ParseInt32(inside.substr(colon + 1u), rhs)) {
          parsed.has_part_select = true;
          parsed.left = lhs;
          parsed.right = rhs;
          cur = cur.substr(0u, lb);
        }
      }
    }
  }

  // Peel any trailing `[idx]` suffixes (e.g. `mem[3]` or `mem[1][2]` or `reg0[5]`).
  std::vector<int32_t> rev_indices;
  while (!cur.empty() && cur.back() == ']') {
    const size_t lb = cur.rfind('[');
    if (lb == std::string_view::npos) {
      break;
    }
    const std::string_view inside = cur.substr(lb + 1u, cur.size() - lb - 2u);
    int32_t idx = 0;
    if (!ParseInt32(inside, idx)) {
      break;
    }
    rev_indices.push_back(idx);
    cur = cur.substr(0u, lb);
  }
  parsed.base_path = std::string(cur);
  parsed.trailing_indices.assign(rev_indices.rbegin(), rev_indices.rend());
  return parsed;
}

struct ResolvedVpiTarget {
  vpiHandle handle = nullptr;
  bool is_part_select = false;
  uint32_t part_lsb_offset = 0;
  uint32_t part_width = 0;
  bool owns_transient = false;
};

void ReleaseTarget(ResolvedVpiTarget& tgt) {
  if (tgt.owns_transient && tgt.handle != nullptr) {
    (void)vpi_release_handle(tgt.handle);
    tgt.handle = nullptr;
    tgt.owns_transient = false;
  }
}

std::optional<ResolvedVpiTarget> ResolveVpiPath(VpiSession::Impl& ctx, std::string_view raw_path) {
  const std::string norm = NormalizeHdlPath(raw_path);
  if (norm.empty()) {
    return std::nullopt;
  }

  // Fast path: direct VPI lookup (handles plain signals, generate scopes, struct members).
  if (vpiHandle direct = vpi_handle_by_name(norm.c_str(), nullptr); direct != nullptr) {
    const HandleObj* obj = ctx.ResolveHandle(direct);
    if (obj != nullptr &&
        (obj->kind == HandleKind::kSignal || obj->kind == HandleKind::kSignalAlias ||
         obj->kind == HandleKind::kArrayWord || obj->kind == HandleKind::kBitSelect ||
         obj->kind == HandleKind::kStructMember || obj->kind == HandleKind::kParameter)) {
      return ResolvedVpiTarget{
          .handle = direct,
          .is_part_select = false,
          .owns_transient = !obj->is_static,
      };
    }
    if (obj != nullptr && !obj->is_static) {
      (void)vpi_release_handle(direct);
    }
  }

  const ParsedPartSelect ps = ParseHdlSuffixes(norm);
  if (ps.base_path.empty()) {
    return std::nullopt;
  }

  vpiHandle cur = vpi_handle_by_name(ps.base_path.c_str(), nullptr);
  if (cur == nullptr) {
    return std::nullopt;
  }
  const HandleObj* cur_obj = ctx.ResolveHandle(cur);
  if (cur_obj == nullptr) {
    return std::nullopt;
  }
  bool cur_transient = !cur_obj->is_static;

  for (int32_t idx : ps.trailing_indices) {
    vpiHandle next = vpi_handle_by_index(cur, idx);
    if (cur_transient) {
      (void)vpi_release_handle(cur);
    }
    if (next == nullptr) {
      return std::nullopt;
    }
    cur = next;
    cur_obj = ctx.ResolveHandle(cur);
    if (cur_obj == nullptr) {
      return std::nullopt;
    }
    cur_transient = !cur_obj->is_static;
  }

  if (ps.has_part_select) {
    const HandleObj* obj = ctx.ResolveHandle(cur);
    std::optional<uint32_t> sig_idx;
    if (obj != nullptr && obj->kind == HandleKind::kSignal &&
        obj->index < ctx.design.signals.size()) {
      sig_idx = obj->index;
    } else if (obj != nullptr && obj->kind == HandleKind::kSignalAlias &&
               obj->index < ctx.design.signal_aliases.size()) {
      const SignalId tid = ctx.design.signal_aliases[obj->index].target;
      if (tid.IsValid() && tid.Index() < ctx.design.signals.size()) {
        sig_idx = static_cast<uint32_t>(tid.Index());
      }
    }
    if (!sig_idx.has_value()) {
      if (cur_transient) {
        (void)vpi_release_handle(cur);
      }
      return std::nullopt;
    }
    const ir::SimSignal& sig = ctx.design.signals[*sig_idx];
    const auto lo_off = NormalizeSignalBitIndex(sig, ps.right);
    const auto hi_off = NormalizeSignalBitIndex(sig, ps.left);
    if (!lo_off.has_value() || !hi_off.has_value()) {
      if (cur_transient) {
        (void)vpi_release_handle(cur);
      }
      return std::nullopt;
    }
    const uint32_t lsb = std::min(*lo_off, *hi_off);
    const uint32_t msb = std::max(*lo_off, *hi_off);
    return ResolvedVpiTarget{
        .handle = cur,
        .is_part_select = true,
        .part_lsb_offset = lsb,
        .part_width = (msb - lsb) + 1u,
        .owns_transient = cur_transient,
    };
  }

  const HandleObj* obj = ctx.ResolveHandle(cur);
  if (obj == nullptr ||
      (obj->kind != HandleKind::kSignal && obj->kind != HandleKind::kSignalAlias &&
       obj->kind != HandleKind::kArrayWord && obj->kind != HandleKind::kBitSelect &&
       obj->kind != HandleKind::kStructMember && obj->kind != HandleKind::kParameter)) {
    if (cur_transient) {
      (void)vpi_release_handle(cur);
    }
    return std::nullopt;
  }
  return ResolvedVpiTarget{
      .handle = cur,
      .is_part_select = false,
      .owns_transient = cur_transient,
  };
}

Logic4 ReadHandleAsLogic4(VpiSession::Impl& ctx, vpiHandle h, uint32_t width) {
  ctx.last_vec_word_count = 0u;
  s_vpi_value vv{};
  vv.format = vpiVectorVal;
  vpi_get_value(h, &vv);
  const uint32_t w = std::max<uint32_t>(1u, width);
  const size_t nwords = (static_cast<size_t>(w) + 31u) / 32u;
  std::vector<uint32_t> val(nwords, 0u);
  std::vector<uint32_t> xz(nwords, 0u);
  if (vv.value.vector != nullptr) {
    const size_t avail = std::min(nwords, ctx.last_vec_word_count);
    for (size_t i = 0; i < avail; ++i) {
      xz[i] = vv.value.vector[i].bval;
      val[i] = vv.value.vector[i].aval ^ vv.value.vector[i].bval;
    }
  }
  return Logic4::FromPlanes(w, false, std::move(val), std::move(xz));
}

bool WriteHandleFromLogic4(vpiHandle h, const Logic4& lv, PLI_INT32 put_flag) {
  const auto vw = lv.ValWords();
  const auto xz = lv.XzWords();
  const size_t nwords = std::max<size_t>(1u, vw.size());
  std::array<s_vpi_vecval_vpi, kStackVecValWords> stack_vec{};
  std::vector<s_vpi_vecval_vpi> heap_vec;
  s_vpi_vecval_vpi* vec = stack_vec.data();
  if (nwords > kStackVecValWords) {
    heap_vec.resize(nwords);
    vec = heap_vec.data();
  }
  for (size_t i = 0; i < vw.size(); ++i) {
    vec[i].aval = vw[i] ^ xz[i];
    vec[i].bval = xz[i];
  }
  s_vpi_value vv{};
  vv.format = vpiVectorVal;
  vv.value.vector = vec;
  return vpi_put_value(h, &vv, nullptr, put_flag) != nullptr;
}

uint32_t HandleWidth(vpiHandle h) {
  const PLI_INT32 sz = vpi_get(vpiSize, h);
  return (sz > 0) ? static_cast<uint32_t>(sz) : 1u;
}

void WriteLogic4ToVecVal(const Logic4& lv, p_vpi_vecval_vpi out_vec, uint32_t max_width) {
  if (out_vec == nullptr) {
    return;
  }
  const uint32_t total_bits = std::max<uint32_t>(lv.Width(), max_width);
  const size_t total_words = (static_cast<size_t>(total_bits) + 31u) / 32u;
  const auto vw = lv.ValWords();
  const auto xz = lv.XzWords();
  for (size_t i = 0; i < total_words; ++i) {
    if (i < vw.size()) {
      out_vec[i].aval = vw[i] ^ xz[i];
      out_vec[i].bval = xz[i];
    } else {
      out_vec[i].aval = 0u;
      out_vec[i].bval = 0u;
    }
  }
}

Logic4 ReadVecValToLogic4(const s_vpi_vecval_vpi* vec, uint32_t width) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  const size_t nwords = (static_cast<size_t>(w) + 31u) / 32u;
  std::vector<uint32_t> val(nwords, 0u);
  std::vector<uint32_t> xz(nwords, 0u);
  if (vec != nullptr) {
    for (size_t i = 0; i < nwords; ++i) {
      xz[i] = vec[i].bval;
      val[i] = vec[i].aval ^ vec[i].bval;
    }
  }
  return Logic4::FromPlanes(w, false, std::move(val), std::move(xz));
}

std::optional<uint32_t> TargetBitWidth(VpiSession::Impl& impl, std::string_view path) {
  auto tgt = ResolveVpiPath(impl, path);
  if (!tgt.has_value()) {
    return std::nullopt;
  }
  const uint32_t w = tgt->is_part_select ? tgt->part_width : HandleWidth(tgt->handle);
  ReleaseTarget(*tgt);
  const uint32_t max_w = ResolveUvmHdlMaxWidth(impl);
  if (w == 0u || w > max_w) {
    impl.RecordError(vpiError, "UVM_HDL_WIDTH_EXCEEDED",
                     "uvm_hdl target width exceeds UVM_HDL_MAX_WIDTH");
    return std::nullopt;
  }
  return w;
}

}  // namespace

bool VpiSession::Impl::CheckPath(std::string_view path) {
  auto tgt = ResolveVpiPath(*this, path);
  if (!tgt.has_value()) {
    return false;
  }
  const HandleObj* obj = ResolveHandle(tgt->handle);
  const bool allowed = (obj != nullptr) && IsHandleVpiAllowed(*this, *obj);
  ReleaseTarget(*tgt);
  return allowed;
}

std::optional<Logic4> VpiSession::Impl::Read(std::string_view path, uint32_t out_width) {
  auto tgt = ResolveVpiPath(*this, path);
  if (!tgt.has_value()) {
    return std::nullopt;
  }
  const HandleObj* obj = ResolveHandle(tgt->handle);
  if (obj == nullptr || !IsHandleVpiAllowed(*this, *obj)) {
    ReleaseTarget(*tgt);
    return std::nullopt;
  }
  const uint32_t full_w = HandleWidth(tgt->handle);
  Logic4 val = ReadHandleAsLogic4(*this, tgt->handle, full_w);
  if (tgt->is_part_select) {
    val = ExtractBitSlice(val, tgt->part_lsb_offset, tgt->part_width, false);
  }
  ReleaseTarget(*tgt);
  return val.Resize(std::max<uint32_t>(1u, out_width), false);
}

bool VpiSession::Impl::Deposit(std::string_view path, const Logic4& value) {
  auto tgt = ResolveVpiPath(*this, path);
  if (!tgt.has_value()) {
    return false;
  }
  const uint32_t full_w = HandleWidth(tgt->handle);
  bool ok = false;
  if (tgt->is_part_select) {
    const HandleObj* obj = ResolveHandle(tgt->handle);
    SignalId sid = SignalId::Invalid();
    if (obj != nullptr && IsHandleVpiAllowed(*this, *obj)) {
      if (obj->kind == HandleKind::kSignal && obj->index < design.signals.size()) {
        sid = SignalId(obj->index);
      } else if (obj->kind == HandleKind::kSignalAlias &&
                 obj->index < design.signal_aliases.size()) {
        if (design.signal_aliases[obj->index].is_input_port) {
          RecordError(vpiError, "VPI_COLLAPSED_PORT",
                      "cannot deposit slice of collapsed input port alias; recompile with "
                      "preserve_port_signals enabled");
        } else {
          sid = design.signal_aliases[obj->index].target;
        }
      }
    }
    if (sid.IsValid() && sid.Index() < design.signals.size()) {
      Logic4 cur = kernel.State().ReadDriven(sid).value_or(Logic4::Zero(full_w, false));
      const Logic4 sized_val = value.Resize(tgt->part_width, false);
      for (uint32_t b = 0; b < tgt->part_width && (tgt->part_lsb_offset + b) < full_w; ++b) {
        cur.SetBit(tgt->part_lsb_offset + b, sized_val.Bit(b));
      }
      ok = kernel.ExternalDeposit(sid, cur).has_value();
    }
  } else {
    ok = WriteHandleFromLogic4(tgt->handle, value.Resize(full_w, false), vpiNoDelay);
  }
  ReleaseTarget(*tgt);
  return ok;
}

bool VpiSession::Impl::Force(std::string_view path, const Logic4& value) {
  auto tgt = ResolveVpiPath(*this, path);
  if (!tgt.has_value()) {
    return false;
  }
  const uint32_t full_w = HandleWidth(tgt->handle);
  bool ok = false;
  if (tgt->is_part_select) {
    const HandleObj* obj = ResolveHandle(tgt->handle);
    SignalId sid = SignalId::Invalid();
    if (obj != nullptr && IsHandleVpiAllowed(*this, *obj)) {
      if (obj->kind == HandleKind::kSignal && obj->index < design.signals.size()) {
        sid = SignalId(obj->index);
      } else if (obj->kind == HandleKind::kSignalAlias &&
                 obj->index < design.signal_aliases.size()) {
        if (design.signal_aliases[obj->index].is_input_port) {
          RecordError(vpiError, "VPI_COLLAPSED_PORT",
                      "cannot force/release slice of collapsed input port alias; recompile with "
                      "preserve_port_signals enabled");
        } else {
          sid = design.signal_aliases[obj->index].target;
        }
      }
    }
    if (sid.IsValid() && sid.Index() < design.signals.size()) {
      inertial_gen[sid.raw] += 1u;
      ok = kernel.ExternalForceSlice(sid, tgt->part_lsb_offset, tgt->part_width, value).has_value();
    }
  } else {
    ok = WriteHandleFromLogic4(tgt->handle, value.Resize(full_w, false), vpiForceFlag);
  }
  ReleaseTarget(*tgt);
  return ok;
}

bool VpiSession::Impl::Release(std::string_view path) {
  auto tgt = ResolveVpiPath(*this, path);
  if (!tgt.has_value()) {
    return false;
  }
  bool ok = false;
  if (tgt->is_part_select) {
    const HandleObj* obj = ResolveHandle(tgt->handle);
    SignalId sid = SignalId::Invalid();
    if (obj != nullptr && IsHandleVpiAllowed(*this, *obj)) {
      if (obj->kind == HandleKind::kSignal && obj->index < design.signals.size()) {
        sid = SignalId(obj->index);
      } else if (obj->kind == HandleKind::kSignalAlias &&
                 obj->index < design.signal_aliases.size()) {
        if (design.signal_aliases[obj->index].is_input_port) {
          RecordError(vpiError, "VPI_COLLAPSED_PORT",
                      "cannot force/release slice of collapsed input port alias; recompile with "
                      "preserve_port_signals enabled");
        } else {
          sid = design.signal_aliases[obj->index].target;
        }
      }
    }
    if (sid.IsValid() && sid.Index() < design.signals.size()) {
      inertial_gen[sid.raw] += 1u;
      ok = kernel.ExternalReleaseSlice(sid, tgt->part_lsb_offset, tgt->part_width).has_value();
    }
  } else {
    ok = vpi_put_value(tgt->handle, nullptr, nullptr, vpiReleaseFlag) != nullptr;
  }
  ReleaseTarget(*tgt);
  return ok;
}

std::optional<Logic4> VpiSession::Impl::ReleaseAndRead(std::string_view path, uint32_t out_width) {
  if (!Release(path)) {
    return std::nullopt;
  }
  return Read(path, out_width);
}

void RetainUvmHdlSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_check_path);
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_read);
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_deposit);
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_force);
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_release);
  anchor ^= reinterpret_cast<uintptr_t>(&uvm_hdl_release_and_read);
}

}  // namespace svpp::vpi

extern "C" {

int uvm_hdl_check_path(const char* path) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr) {
    return 0;
  }
  return ctx->CheckPath(path) ? 1 : 0;
}

int uvm_hdl_read(const char* path, p_vpi_vecval_vpi value) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr || value == nullptr) {
    return 0;
  }
  const auto width = svpp::vpi::TargetBitWidth(*ctx, path);
  if (!width.has_value()) {
    return 0;
  }
  auto res = ctx->Read(path, *width);
  if (!res.has_value()) {
    return 0;
  }
  svpp::vpi::WriteLogic4ToVecVal(*res, value, *width);
  return 1;
}

int uvm_hdl_deposit(const char* path, const s_vpi_vecval_vpi* value) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr || value == nullptr) {
    return 0;
  }
  const auto width = svpp::vpi::TargetBitWidth(*ctx, path);
  if (!width.has_value()) {
    return 0;
  }
  const svpp::Logic4 lv = svpp::vpi::ReadVecValToLogic4(value, *width);
  return ctx->Deposit(path, lv) ? 1 : 0;
}

int uvm_hdl_force(const char* path, const s_vpi_vecval_vpi* value) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr || value == nullptr) {
    return 0;
  }
  const auto width = svpp::vpi::TargetBitWidth(*ctx, path);
  if (!width.has_value()) {
    return 0;
  }
  const svpp::Logic4 lv = svpp::vpi::ReadVecValToLogic4(value, *width);
  return ctx->Force(path, lv) ? 1 : 0;
}

int uvm_hdl_release(const char* path) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr) {
    return 0;
  }
  return ctx->Release(path) ? 1 : 0;
}

int uvm_hdl_release_and_read(const char* path, p_vpi_vecval_vpi value) {
  auto* ctx = svpp::vpi::ActiveVpiImpl();
  if (ctx == nullptr || path == nullptr || value == nullptr) {
    return 0;
  }
  const auto width = svpp::vpi::TargetBitWidth(*ctx, path);
  if (!width.has_value()) {
    return 0;
  }
  auto res = ctx->ReleaseAndRead(path, *width);
  if (!res.has_value()) {
    return 0;
  }
  svpp::vpi::WriteLogic4ToVecVal(*res, value, *width);
  return 1;
}

}  // extern "C"
