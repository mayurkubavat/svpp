// =============================================================================
// svpp_sim/src/ir_native_codegen.cpp — Native Fused C++20 4-State/2-State Tier,
// Standalone C/DPI-C Library Export & InFormal SEC Translation Validation
// =============================================================================

#include <fmt/format.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "ir_native_runtime_templates.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

std::string QuoteShellArg(const std::filesystem::path& p) {
  std::string out = "'";
  for (char c : p.string()) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

uint64_t Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? 0ULL : ((uint64_t{1} << w) - 1ULL));
}

// Converts svpp Logic4 internal (val, xz) to IEEE 1800 (aval, bval) where:
//   0 -> (0,0), 1 -> (1,0), Z -> (0,1), X -> (1,1).
// Note: svpp Logic4 stores (val=0,xz=0)->0, (val=1,xz=0)->1, (val=0,xz=1)->X, (val=1,xz=1)->Z.
// So aval = val ^ xz, bval = xz!
std::pair<uint64_t, uint64_t> Logic4ToAvalBval(const Logic4& v) noexcept {
  uint64_t val = 0;
  uint64_t xz = 0;
  const auto vw = v.ValWords();
  const auto xw = v.XzWords();
  if (!vw.empty()) {
    val |= static_cast<uint64_t>(vw[0]);
    xz |= static_cast<uint64_t>(xw[0]);
  }
  if (vw.size() > 1u) {
    val |= static_cast<uint64_t>(vw[1]) << 32u;
    xz |= static_cast<uint64_t>(xw[1]) << 32u;
  }
  const uint64_t m = Mask64(v.Width());
  return {(val ^ xz) & m, xz & m};
}

// -----------------------------------------------------------------------------
// Fused C++20 Expression & Statement Emitter
// -----------------------------------------------------------------------------

struct CodegenCtx {
  const ir::SimDesign& design;
  bool two_state = false;
  bool in_ff = false;
  const std::vector<ir::LocalSlotMeta>* locals = nullptr;

  std::string EmitExpr(const ir::IrExpr& expr, uint32_t ctx_w = 0u) const {
    return std::visit(
        [&](const auto& n) -> std::string {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::ConstExpr>) {
            const uint32_t w = n.is_unsized_fill ? std::max<uint32_t>(1u, ctx_w) : n.value.Width();
            const uint64_t m = Mask64(w);
            if (two_state) {
              uint64_t v = n.is_unsized_fill ? (n.fill_bit == Bit4::kOne ? m : 0ULL)
                                             : (n.value.ToU64().value_or(0ULL) & m);
              return fmt::format("V2{{{}ULL, {}u, {}}}", v, w,
                                 n.value.IsSigned() ? "true" : "false");
            }
            uint64_t av = 0;
            uint64_t bv = 0;
            if (n.is_unsized_fill) {
              if (n.fill_bit == Bit4::kOne) {
                av = m;
              } else if (n.fill_bit == Bit4::kZ) {
                bv = m;
              } else if (n.fill_bit == Bit4::kX) {
                av = m;
                bv = m;
              }
            } else {
              std::tie(av, bv) = Logic4ToAvalBval(n.value);
            }
            return fmt::format("V4{{{}ULL, {}ULL, {}u, {}}}", av, bv, w,
                               n.value.IsSigned() ? "true" : "false");
          } else if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            const auto idx = n.signal.Index();
            const auto& s = design.signals[idx];
            if (two_state) {
              return fmt::format("V2{{m->a[{}u], {}u, {}}}", idx, s.width,
                                 s.is_signed ? "true" : "false");
            }
            return fmt::format("V4{{m->a[{}u], m->b[{}u], {}u, {}}}", idx, idx, s.width,
                               s.is_signed ? "true" : "false");
          } else if constexpr (std::is_same_v<T, ir::LocalReadExpr>) {
            return fmt::format("loc_{}", n.slot);
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            const std::string op = EmitExpr(*n.operand, ctx_w);
            const char* fn = "v_plus";
            switch (n.op) {
              case ir::IrUnaryOp::kPlus:
                fn = "v_plus";
                break;
              case ir::IrUnaryOp::kMinus:
                fn = "v_neg";
                break;
              case ir::IrUnaryOp::kBitNot:
                fn = "v_not";
                break;
              case ir::IrUnaryOp::kLogNot:
                fn = "v_lnot";
                break;
              case ir::IrUnaryOp::kRedAnd:
                fn = "v_red_and";
                break;
              case ir::IrUnaryOp::kRedNand:
                fn = "v_red_nand";
                break;
              case ir::IrUnaryOp::kRedOr:
                fn = "v_red_or";
                break;
              case ir::IrUnaryOp::kRedNor:
                fn = "v_red_nor";
                break;
              case ir::IrUnaryOp::kRedXor:
                fn = "v_red_xor";
                break;
              case ir::IrUnaryOp::kRedXnor:
                fn = "v_red_xnor";
                break;
              default:
                fn = "v_plus";
                break;
            }
            return fmt::format("{}({})", fn, op);
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            const std::string l = EmitExpr(*n.lhs, ctx_w);
            const std::string r = EmitExpr(*n.rhs, ctx_w);
            const char* fn = "v_add";
            switch (n.op) {
              case ir::IrBinaryOp::kAdd:
                fn = "v_add";
                break;
              case ir::IrBinaryOp::kSub:
                fn = "v_sub";
                break;
              case ir::IrBinaryOp::kMul:
                fn = "v_mul";
                break;
              case ir::IrBinaryOp::kBitAnd:
                fn = "v_and";
                break;
              case ir::IrBinaryOp::kBitOr:
                fn = "v_or";
                break;
              case ir::IrBinaryOp::kBitXor:
                fn = "v_xor";
                break;
              case ir::IrBinaryOp::kBitXnor:
                fn = "v_xnor";
                break;
              case ir::IrBinaryOp::kLogAnd:
                fn = "v_land";
                break;
              case ir::IrBinaryOp::kLogOr:
                fn = "v_lor";
                break;
              case ir::IrBinaryOp::kEq:
                fn = "v_eq";
                break;
              case ir::IrBinaryOp::kNeq:
                fn = "v_neq";
                break;
              case ir::IrBinaryOp::kCaseEq:
                fn = "v_ceq";
                break;
              case ir::IrBinaryOp::kCaseNeq:
                fn = "v_cneq";
                break;
              case ir::IrBinaryOp::kWildEq:
                fn = "v_weq";
                break;
              case ir::IrBinaryOp::kWildNeq:
                fn = "v_wneq";
                break;
              case ir::IrBinaryOp::kLt:
                fn = "v_lt";
                break;
              case ir::IrBinaryOp::kLe:
                fn = "v_le";
                break;
              case ir::IrBinaryOp::kGt:
                fn = "v_gt";
                break;
              case ir::IrBinaryOp::kGe:
                fn = "v_ge";
                break;
              case ir::IrBinaryOp::kShl:
              case ir::IrBinaryOp::kAShl:
                fn = "v_shl";
                break;
              case ir::IrBinaryOp::kShr:
                fn = "v_shr";
                break;
              case ir::IrBinaryOp::kAShr:
                fn = "v_ashr";
                break;
              default:
                fn = "v_add";
                break;
            }
            return fmt::format("{}({}, {}, {}u)", fn, l, r, ctx_w);
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            return fmt::format("v_ternary({}, {}, {}, {}u)", EmitExpr(*n.cond),
                               EmitExpr(*n.then_expr, ctx_w), EmitExpr(*n.else_expr, ctx_w), ctx_w);
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            return fmt::format("v_slice({}, {}, {}u, {}d, {}, {})", EmitExpr(*n.base),
                               EmitExpr(*n.lsb_expr), n.width, n.base_lsb,
                               n.base_descending ? "true" : "false",
                               n.raw_zero_based ? "true" : "false");
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr>) {
            std::string acc = two_state ? "V2{0ULL, 0u, false}" : "V4{0ULL, 0ULL, 0u, false}";
            for (const auto& p : n.parts) {
              acc = fmt::format("v_concat({}, {})", acc, EmitExpr(*p));
            }
            return acc;
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            const std::string inner = EmitExpr(*n.operand, n.target_width);
            const std::string sg_str =
                n.target_signed.has_value() ? (*n.target_signed ? "1" : "0") : "-1";
            return fmt::format("v_cast({}, {}u, {})", inner, n.target_width, sg_str);
          } else {
            return two_state ? "V2{0ULL, 1u, false}" : "V4{0ULL, 0ULL, 1u, false}";
          }
        },
        expr.node);
  }

  void EmitStmt(const ir::IrStmt* stmt, std::ostringstream& os, int indent) const {
    if (stmt == nullptr) {
      return;
    }
    const std::string pad(static_cast<size_t>(indent) * 2u, ' ');
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, ir::NopStmt>) {
            return;
          } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const auto& s : n.stmts) {
              EmitStmt(s.get(), os, indent);
            }
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            os << pad << "if (v_is_true(" << EmitExpr(*n.cond) << ")) {\n";
            EmitStmt(n.then_branch.get(), os, indent + 1);
            if (n.else_branch != nullptr) {
              os << pad << "} else {\n";
              EmitStmt(n.else_branch.get(), os, indent + 1);
            }
            os << pad << "}\n";
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            os << pad << "{\n" << pad << "  const auto sel = " << EmitExpr(*n.selector) << ";\n";
            bool first = true;
            const ir::CaseIrItem* def_item = nullptr;
            for (const auto& it : n.items) {
              if (it.is_default) {
                def_item = &it;
                continue;
              }
              os << pad << (first ? "  if (" : "  } else if (");
              first = false;
              for (size_t i = 0; i < it.patterns.size(); ++i) {
                if (i > 0u) {
                  os << " || ";
                }
                const char* cmp = (n.kind == ir::IrCaseKind::kCasez) ? "v_weq" : "v_ceq";
                os << "v_is_true(" << cmp << "(sel, " << EmitExpr(*it.patterns[i]) << ", 0u))";
              }
              os << ") {\n";
              EmitStmt(it.body.get(), os, indent + 2);
            }
            if (def_item != nullptr) {
              if (!first) {
                os << pad << "  } else {\n";
                EmitStmt(def_item->body.get(), os, indent + 2);
                os << pad << "  }\n";
              } else {
                EmitStmt(def_item->body.get(), os, indent + 1);
              }
            } else if (!first) {
              os << pad << "  }\n";
            }
            os << pad << "}\n";
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            const std::string rhs = EmitExpr(*n.rhs, n.lhs.width);
            if (const auto* sl = std::get_if<ir::SignalLval>(&n.lhs.target); sl != nullptr) {
              const auto idx = sl->signal.Index();
              const auto& s = design.signals[idx];
              const char* arr_a = (in_ff && n.non_blocking) ? "next_a" : "m->a";
              const char* arr_b = (in_ff && n.non_blocking) ? "next_b" : "m->b";
              os << pad << "{\n"
                 << pad << "  const auto _v = v_assign(" << rhs << ", " << s.width << "u, "
                 << (s.is_signed ? "true" : "false") << ", " << (s.four_state ? "true" : "false")
                 << ");\n";
              if (two_state) {
                os << pad << "  " << arr_a << "[" << idx << "u] = _v.a;\n";
              } else {
                os << pad << "  " << arr_a << "[" << idx << "u] = _v.a;\n";
                os << pad << "  " << arr_b << "[" << idx << "u] = _v.b;\n";
              }
              if (in_ff && n.non_blocking) {
                os << pad << "  dirty[" << idx << "u] = 1u;\n";
              }
              os << pad << "}\n";
            } else if (const auto* ll = std::get_if<ir::LocalLval>(&n.lhs.target); ll != nullptr) {
              os << pad << "loc_" << ll->slot << " = v_assign(" << rhs << ", " << ll->width << "u, "
                 << (ll->is_signed ? "true" : "false") << ", "
                 << (ll->four_state ? "true" : "false") << ");\n";
            }
          }
        },
        stmt->node);
  }
};

std::string RunCommandCapture(const std::string& cmd, int& exit_code) {
  std::string out;
#ifdef _WIN32
  FILE* pipe = _popen(cmd.c_str(), "r");
#else
  // NOLINTNEXTLINE(bugprone-command-processor)
  FILE* pipe = popen(cmd.c_str(), "r");
#endif
  if (pipe == nullptr) {
    exit_code = -1;
    return out;
  }
  std::array<char, 512> buf{};
  while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
    out += buf.data();
  }
#ifdef _WIN32
  exit_code = _pclose(pipe);
#else
  const int st = pclose(pipe);
  exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : st;
#endif
  return out;
}

}  // namespace

bool CanSpecializeDesignTwoState(const ir::SimDesign& design) noexcept {
  const ir::PartitionPlan plan = ir::BuildPartitionPlan(design, 1u);
  if (plan.design_has_procedural_force) {
    return false;
  }
  for (const ir::SimSignal& s : design.signals) {
    if (s.hvl_kind != ir::HvlKind::kNone || s.is_real || s.four_state || s.width > 64u) {
      return false;
    }
    if (s.backing_net.IsValid() && s.backing_net.Index() < design.nets.size() &&
        design.nets[s.backing_net.Index()].drivers.size() > 1u) {
      return false;
    }
  }
  return !design.signals.empty();
}

Result<NativeExportArtifacts> EmitNativeFusedModel(const ir::SimDesign& design,
                                                   const std::filesystem::path& output_dir,
                                                   const NativeCodegenOptions& opts) {
  std::error_code ec;
  std::filesystem::create_directories(output_dir, ec);
  if (ec) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed creating dir '{}'", output_dir.string())));
  }

  const bool proved_2s = CanSpecializeDesignTwoState(design);
  const bool emit_2s = (opts.mode == NativeCodegenMode::kFused2State);
  const std::string& pfx = opts.model_prefix;
  const std::filesystem::path hdr_path = output_dir / (pfx + ".h");
  const std::filesystem::path src_path = output_dir / (pfx + ".cpp");

  // 1. Standalone C99 ABI header (zero svpp header dependency).
  std::ostringstream hdr;
  hdr << "#pragma once\n#include <stdint.h>\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
      << "typedef struct " << pfx << "_state " << pfx << "_t;\n"
      << pfx << "_t* " << pfx << "_create(void);\n"
      << "void " << pfx << "_reset(" << pfx << "_t* m);\n"
      << "void " << pfx << "_set_u64(" << pfx << "_t* m, uint32_t idx, uint64_t val);\n"
      << "void " << pfx << "_set_4state(" << pfx
      << "_t* m, uint32_t idx, uint64_t aval, uint64_t bval);\n"
      << "void " << pfx << "_eval(" << pfx << "_t* m);\n"
      << "void " << pfx << "_step(" << pfx << "_t* m);\n"
      << "uint64_t " << pfx << "_get_u64(const " << pfx << "_t* m, uint32_t idx);\n"
      << "void " << pfx << "_get_4state(const " << pfx
      << "_t* m, uint32_t idx, uint64_t* aval, uint64_t* bval);\n"
      << "uint32_t " << pfx << "_signal_count(const " << pfx << "_t* m);\n"
      << "const char* " << pfx << "_signal_name(const " << pfx << "_t* m, uint32_t idx);\n"
      << "int " << pfx << "_is_two_state(const " << pfx << "_t* m);\n"
      << "void " << pfx << "_destroy(" << pfx << "_t* m);\n"
      << "#ifdef __cplusplus\n}\n#endif\n";

  // 2. Standalone fused C++20 implementation.
  std::ostringstream src;
  src << "#include \"" << hdr_path.filename().string() << "\"\n";
  src << native_detail::kNativeRuntimeCommon;
  src << (emit_2s ? native_detail::kNativeRuntime2State : native_detail::kNativeRuntime4State);

  const size_t nsig = std::max<size_t>(1u, design.signals.size());
  src << "\nstruct " << pfx << "_state {\n"
      << "  uint64_t a[" << nsig << "]{};\n"
      << "  uint64_t b[" << nsig << "]{};\n"
      << "};\n\n";

  src << "static constexpr uint32_t kSigCount = " << design.signals.size() << "u;\n";
  src << "static const char* const kSigNames[" << nsig << "] = {\n";
  std::vector<std::string> exported_names;
  exported_names.reserve(design.signals.size());
  for (const auto& s : design.signals) {
    src << "  \"" << s.full_path << "\",\n";
    exported_names.push_back(s.full_path);
  }
  if (design.signals.empty()) {
    src << "  \"\",\n";
  }
  src << "};\n\n";

  src << "static void init_signals(" << pfx << "_state* m) noexcept {\n";
  for (size_t i = 0; i < design.signals.size(); ++i) {
    const auto& s = design.signals[i];
    const auto [av, bv] = Logic4ToAvalBval(s.init_val);
    if (emit_2s) {
      src << "  m->a[" << i << "u] = " << (av & ~bv) << "ULL; m->b[" << i << "u] = 0ULL;\n";
    } else {
      src << "  m->a[" << i << "u] = " << av << "ULL; m->b[" << i << "u] = " << bv << "ULL;\n";
    }
  }
  src << "}\n\n";

  // Fused combinational cone evaluation (`always_comb` + `assign` fixpoint loop).
  CodegenCtx comb_ctx{.design = design, .two_state = emit_2s, .in_ff = false};
  src << "static void eval_comb_pass(" << pfx << "_state* m) noexcept {\n";
  for (const ir::SimProcess& proc : design.processes) {
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kAlwaysComb) {
      src << "  {\n";
      for (size_t li = 0; li < proc.locals.size(); ++li) {
        const auto& lm = proc.locals[li];
        const auto [av, bv] = Logic4ToAvalBval(lm.init_val);
        if (emit_2s) {
          src << "    V2 loc_" << li << "{" << (av & ~bv) << "ULL, " << lm.width << "u, "
              << (lm.is_signed ? "true" : "false") << "};\n";
        } else {
          src << "    V4 loc_" << li << "{" << av << "ULL, " << bv << "ULL, " << lm.width << "u, "
              << (lm.is_signed ? "true" : "false") << "};\n";
        }
      }
      if (proc.body != nullptr) {
        comb_ctx.locals = &proc.locals;
        comb_ctx.EmitStmt(proc.body.get(), src, 2);
      }
      src << "  }\n";
    }
  }
  src << "}\n\n";

  // Sequential `always_ff` step (captures next-state from frozen pre-edge state, then commits).
  CodegenCtx ff_ctx{.design = design, .two_state = emit_2s, .in_ff = true};
  src << "extern \"C\" {\n";
  src << pfx << "_t* " << pfx << "_create(void) { auto* m = new " << pfx
      << "_state{}; init_signals(m); " << pfx << "_eval(m); return m; }\n";
  src << "void " << pfx << "_reset(" << pfx << "_t* m) { if (!m) return; init_signals(m); " << pfx
      << "_eval(m); }\n";
  src << "void " << pfx << "_set_u64(" << pfx
      << "_t* m, uint32_t idx, uint64_t val) { if (m && idx < kSigCount) { m->a[idx] = val; "
         "m->b[idx] = 0ULL; } }\n";
  src << "void " << pfx << "_set_4state(" << pfx
      << "_t* m, uint32_t idx, uint64_t aval, uint64_t bval) { if (m && idx < kSigCount) { "
         "m->a[idx] = "
      << (emit_2s ? "(aval & ~bval)" : "aval") << "; m->b[idx] = " << (emit_2s ? "0ULL" : "bval")
      << "; } }\n";
  src << "void " << pfx << "_eval(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  for (int it = 0; it < 16; ++it) {\n"
      << "    uint64_t pa[" << nsig << "]; uint64_t pb[" << nsig << "];\n"
      << "    std::memcpy(pa, m->a, sizeof(pa)); std::memcpy(pb, m->b, sizeof(pb));\n"
      << "    eval_comb_pass(m);\n"
      << "    if (std::memcmp(pa, m->a, sizeof(pa)) == 0 && std::memcmp(pb, m->b, sizeof(pb)) == "
         "0) "
         "break;\n"
      << "  }\n"
      << "}\n";

  src << "void " << pfx << "_step(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  " << pfx << "_eval(m);\n"
      << "  uint64_t next_a[" << nsig << "]{}; uint64_t next_b[" << nsig << "]{};\n"
      << "  uint8_t dirty[" << nsig << "]{};\n";
  for (const ir::SimProcess& proc : design.processes) {
    if ((proc.kind == ir::SimProcessKind::kAlwaysFf || proc.kind == ir::SimProcessKind::kAlways) &&
        proc.body != nullptr) {
      if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&proc.body->node);
          ew != nullptr && ew->body != nullptr) {
        src << "  {\n";
        for (size_t li = 0; li < proc.locals.size(); ++li) {
          const auto& lm = proc.locals[li];
          if (emit_2s) {
            src << "    V2 loc_" << li << "{0ULL, " << lm.width << "u, "
                << (lm.is_signed ? "true" : "false") << "};\n";
          } else {
            src << "    V4 loc_" << li << "{0ULL, 0ULL, " << lm.width << "u, "
                << (lm.is_signed ? "true" : "false") << "};\n";
          }
        }
        ff_ctx.locals = &proc.locals;
        ff_ctx.EmitStmt(ew->body.get(), src, 2);
        src << "  }\n";
      }
    }
  }
  src << "  for (uint32_t i = 0u; i < kSigCount; ++i) {\n"
      << "    if (dirty[i]) { m->a[i] = next_a[i]; m->b[i] = next_b[i]; }\n"
      << "  }\n"
      << "  " << pfx << "_eval(m);\n"
      << "}\n";

  src << "uint64_t " << pfx << "_get_u64(const " << pfx
      << "_t* m, uint32_t idx) { return (m && idx < kSigCount) ? m->a[idx] : 0ULL; }\n";
  src << "void " << pfx << "_get_4state(const " << pfx
      << "_t* m, uint32_t idx, uint64_t* aval, uint64_t* bval) {\n"
      << "  if (!m || idx >= kSigCount) return;\n"
      << "  if (aval) *aval = m->a[idx];\n"
      << "  if (bval) *bval = m->b[idx];\n"
      << "}\n";
  src << "uint32_t " << pfx << "_signal_count(const " << pfx << "_t*) { return kSigCount; }\n";
  src << "const char* " << pfx << "_signal_name(const " << pfx
      << "_t*, uint32_t idx) { return (idx < kSigCount) ? kSigNames[idx] : \"\"; }\n";
  src << "int " << pfx << "_is_two_state(const " << pfx << "_t*) { return " << (emit_2s ? 1 : 0)
      << "; }\n";
  src << "void " << pfx << "_destroy(" << pfx << "_t* m) { delete m; }\n";
  src << "}  // extern \"C\"\n";

  {
    std::ofstream hfs(hdr_path, std::ios::binary | std::ios::trunc);
    std::ofstream cfs(src_path, std::ios::binary | std::ios::trunc);
    if (!hfs.is_open() || !cfs.is_open()) {
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing native export files"));
    }
    hfs << hdr.str();
    cfs << src.str();
  }
  return NativeExportArtifacts{
      .header_path = hdr_path,
      .source_path = src_path,
      .mode = opts.mode,
      .proved_two_state = proved_2s,
      .exported_signals = std::move(exported_names),
  };
}

Result<std::filesystem::path> CompileNativeEmbedLibrary(const NativeExportArtifacts& artifacts,
                                                        const std::filesystem::path& output_lib) {
  if (output_lib.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(output_lib.parent_path(), ec);
  }
#ifdef __APPLE__
  const std::string shared_flag = "-dynamiclib";
#else
  const std::string shared_flag = "-shared";
#endif
  const std::string cmd =
      fmt::format("c++ -std=c++20 -O2 -ffp-contract=off -fPIC {} -I{} {} -o {} 2>&1", shared_flag,
                  QuoteShellArg(artifacts.header_path.parent_path()),
                  QuoteShellArg(artifacts.source_path), QuoteShellArg(output_lib));
  int rc = 0;
  const std::string log = RunCommandCapture(cmd, rc);
  if (rc != 0 || !std::filesystem::exists(output_lib)) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    fmt::format("native C++20 codegen compile failed (rc={}): {}", rc, log)));
  }
  return output_lib;
}

NativeModelHandle::~NativeModelHandle() {
  Close();
}

NativeModelHandle::NativeModelHandle(NativeModelHandle&& other) noexcept
    : dl_handle_(other.dl_handle_),
      model_ptr_(other.model_ptr_),
      fn_destroy_(other.fn_destroy_),
      fn_reset_(other.fn_reset_),
      fn_set_u64_(other.fn_set_u64_),
      fn_set_4s_(other.fn_set_4s_),
      fn_eval_(other.fn_eval_),
      fn_step_(other.fn_step_),
      fn_get_u64_(other.fn_get_u64_),
      fn_get_4s_(other.fn_get_4s_),
      fn_sig_count_(other.fn_sig_count_),
      fn_sig_name_(other.fn_sig_name_),
      fn_is_2s_(other.fn_is_2s_) {
  other.dl_handle_ = nullptr;
  other.model_ptr_ = nullptr;
}

NativeModelHandle& NativeModelHandle::operator=(NativeModelHandle&& other) noexcept {
  if (this != &other) {
    Close();
    dl_handle_ = other.dl_handle_;
    model_ptr_ = other.model_ptr_;
    fn_destroy_ = other.fn_destroy_;
    fn_reset_ = other.fn_reset_;
    fn_set_u64_ = other.fn_set_u64_;
    fn_set_4s_ = other.fn_set_4s_;
    fn_eval_ = other.fn_eval_;
    fn_step_ = other.fn_step_;
    fn_get_u64_ = other.fn_get_u64_;
    fn_get_4s_ = other.fn_get_4s_;
    fn_sig_count_ = other.fn_sig_count_;
    fn_sig_name_ = other.fn_sig_name_;
    fn_is_2s_ = other.fn_is_2s_;
    other.dl_handle_ = nullptr;
    other.model_ptr_ = nullptr;
  }
  return *this;
}

void NativeModelHandle::Close() noexcept {
  if (model_ptr_ != nullptr && fn_destroy_ != nullptr) {
    fn_destroy_(model_ptr_);
  }
  model_ptr_ = nullptr;
#ifndef _WIN32
  if (dl_handle_ != nullptr) {
    dlclose(dl_handle_);
  }
#endif
  dl_handle_ = nullptr;
}

Result<NativeModelHandle> NativeModelHandle::Load(const std::filesystem::path& lib_path,
                                                  std::string_view model_prefix) {
#ifdef _WIN32
  (void)lib_path;
  (void)model_prefix;
  return std::unexpected(Error::Make(ErrorCode::kUnsupported, "dlopen unavailable on Windows"));
#else
  void* h = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (h == nullptr) {
    const char* err = dlerror();
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("dlopen('{}') failed: {}", lib_path.string(), err ? err : "")));
  }
  auto lookup = [&](std::string_view suffix) -> void* {
    const std::string sym = std::string(model_prefix) + std::string(suffix);
    return dlsym(h, sym.c_str());
  };
  NativeModelHandle mh;
  mh.dl_handle_ = h;
  auto* fn_create = reinterpret_cast<void* (*)()>(lookup("_create"));
  mh.fn_destroy_ = reinterpret_cast<void (*)(void*)>(lookup("_destroy"));
  mh.fn_reset_ = reinterpret_cast<void (*)(void*)>(lookup("_reset"));
  mh.fn_set_u64_ = reinterpret_cast<void (*)(void*, uint32_t, uint64_t)>(lookup("_set_u64"));
  mh.fn_set_4s_ =
      reinterpret_cast<void (*)(void*, uint32_t, uint64_t, uint64_t)>(lookup("_set_4state"));
  mh.fn_eval_ = reinterpret_cast<void (*)(void*)>(lookup("_eval"));
  mh.fn_step_ = reinterpret_cast<void (*)(void*)>(lookup("_step"));
  mh.fn_get_u64_ = reinterpret_cast<uint64_t (*)(const void*, uint32_t)>(lookup("_get_u64"));
  mh.fn_get_4s_ = reinterpret_cast<void (*)(const void*, uint32_t, uint64_t*, uint64_t*)>(
      lookup("_get_4state"));
  mh.fn_sig_count_ = reinterpret_cast<uint32_t (*)(const void*)>(lookup("_signal_count"));
  mh.fn_sig_name_ =
      reinterpret_cast<const char* (*)(const void*, uint32_t)>(lookup("_signal_name"));
  mh.fn_is_2s_ = reinterpret_cast<int (*)(const void*)>(lookup("_is_two_state"));
  if (fn_create == nullptr || mh.fn_destroy_ == nullptr || mh.fn_eval_ == nullptr ||
      mh.fn_step_ == nullptr || mh.fn_get_4s_ == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime,
                                       "missing required exported C ABI symbol in native library"));
  }
  mh.model_ptr_ = fn_create();
  return mh;
#endif
}

void NativeModelHandle::Reset() noexcept {
  if (model_ptr_ != nullptr && fn_reset_ != nullptr) {
    fn_reset_(model_ptr_);
  }
}
void NativeModelHandle::SetU64(uint32_t sig_idx, uint64_t val) noexcept {
  if (model_ptr_ != nullptr && fn_set_u64_ != nullptr) {
    fn_set_u64_(model_ptr_, sig_idx, val);
  }
}
void NativeModelHandle::Set4State(uint32_t sig_idx, uint64_t aval, uint64_t bval) noexcept {
  if (model_ptr_ != nullptr && fn_set_4s_ != nullptr) {
    fn_set_4s_(model_ptr_, sig_idx, aval, bval);
  }
}
void NativeModelHandle::Eval() noexcept {
  if (model_ptr_ != nullptr && fn_eval_ != nullptr) {
    fn_eval_(model_ptr_);
  }
}
void NativeModelHandle::Step() noexcept {
  if (model_ptr_ != nullptr && fn_step_ != nullptr) {
    fn_step_(model_ptr_);
  }
}
uint64_t NativeModelHandle::GetU64(uint32_t sig_idx) const noexcept {
  return (model_ptr_ != nullptr && fn_get_u64_ != nullptr) ? fn_get_u64_(model_ptr_, sig_idx)
                                                           : 0ULL;
}
std::pair<uint64_t, uint64_t> NativeModelHandle::Get4State(uint32_t sig_idx) const noexcept {
  uint64_t a = 0;
  uint64_t b = 0;
  if (model_ptr_ != nullptr && fn_get_4s_ != nullptr) {
    fn_get_4s_(model_ptr_, sig_idx, &a, &b);
  }
  return {a, b};
}
uint32_t NativeModelHandle::SignalCount() const noexcept {
  return (model_ptr_ != nullptr && fn_sig_count_ != nullptr) ? fn_sig_count_(model_ptr_) : 0u;
}
std::string_view NativeModelHandle::SignalName(uint32_t sig_idx) const noexcept {
  if (model_ptr_ == nullptr || fn_sig_name_ == nullptr) {
    return {};
  }
  const char* s = fn_sig_name_(model_ptr_, sig_idx);
  return (s != nullptr) ? std::string_view(s) : std::string_view{};
}
bool NativeModelHandle::IsTwoState() const noexcept {
  return model_ptr_ != nullptr && fn_is_2s_ != nullptr && fn_is_2s_(model_ptr_) != 0;
}
std::optional<uint32_t> NativeModelHandle::FindSignal(std::string_view full_path) const noexcept {
  const uint32_t n = SignalCount();
  for (uint32_t i = 0u; i < n; ++i) {
    if (SignalName(i) == full_path) {
      return i;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::sim
