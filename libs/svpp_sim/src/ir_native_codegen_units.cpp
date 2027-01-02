// =============================================================================
// svpp_sim/src/ir_native_codegen_units.cpp — MAS-Pure Split Multi-TU Native
// C++20 Codegen Emitter (Shared Runtime Header + Per-Template & Driver Units)
// =============================================================================

/// @file ir_native_codegen_units.cpp
/// @brief Emits standalone split multi-translation-unit C++20 native models
///        with per-`ProcessTemplate` `.cpp` files invariant to wrapper edits
///        and signal renumbering. 100% MAS-pure (no external process spawning or dynamic loading).

#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir_native_codegen_internal.hpp"
#include "ir_native_runtime_templates.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim {

namespace {

// Keep small numbers of wrapper/top inline processes directly inside the driver TU so
// wrapper edits only recompile the single driver unit; spill large non-templated designs
// into `<pfx>_part_<bucket>.cpp` buckets for parallel multi-TU compilation.
constexpr size_t kInlineSpillThreshold = 64u;
constexpr size_t kInlineProcsPerBucket = 64u;

struct InlineProcEntry {
  uint32_t proc_idx = 0u;
  native_detail::NativeTmplPhase phase = native_detail::NativeTmplPhase::kComb;
};

[[nodiscard]] Status WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed opening '{}' for write", path.string())));
  }
  ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
  ofs.flush();
  if (!ofs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing '{}'", path.string())));
  }
  return OkStatus();
}

[[nodiscard]] std::string BuildPublicCAbiHeader(std::string_view pfx) {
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
  return hdr.str();
}

// Emits the shared runtime header included by every split translation unit.
// `StateView` is declared at global scope (external linkage) so cross-TU function
// signatures `svpp_eval_tmpl_<tid>(StateView*, const uint32_t*)` link cleanly in C++20.
[[nodiscard]] std::string BuildSharedRuntimeHeader(bool emit_2s) {
  std::ostringstream rt;
  rt << "#pragma once\n"
     << "#ifndef _WIN32\n"
     << "#define SVPP_NATIVE_HIDDEN __attribute__((visibility(\"hidden\")))\n"
     << "#else\n"
     << "#define SVPP_NATIVE_HIDDEN\n"
     << "#endif\n"
     << native_detail::kNativeRuntimeCommon
     << (emit_2s ? native_detail::kNativeRuntime2State : native_detail::kNativeRuntime4State)
     << "\nstruct StateView {\n"
     << "  uint64_t* a;\n"
     << "  uint64_t* b;\n"
     << "  uint64_t* nba_a;\n"
     << "  uint64_t* nba_b;\n"
     << "  uint8_t* nba_dirty;\n"
     << "  const uint8_t* sig_width;\n"
     << "  const uint8_t* sig_flags;\n"
     << "};\n"
     << "namespace {\n"
     << "inline int64_t v_sat_add_i64(int64_t x, int64_t y) noexcept {\n"
     << "  constexpr int64_t kMaxI64 = 9223372036854775807LL;\n"
     << "  constexpr int64_t kMinI64 = -9223372036854775807LL - 1LL;\n"
     << "  if (y > 0 && x > kMaxI64 - y) return kMaxI64;\n"
     << "  if (y < 0 && x < kMinI64 - y) return kMinI64;\n"
     << "  return x + y;\n"
     << "}\n"
     << "}  // namespace\n"
     << (emit_2s ? native_detail::kNativeRuntimeExt2State : native_detail::kNativeRuntimeExt4State);
  return rt.str();
}

[[nodiscard]] std::vector<InlineProcEntry> CollectInlineProcesses(
    const ir::SimDesign& design, const native_detail::NativeTemplateAnalysis& analysis) {
  std::vector<InlineProcEntry> out;
  for (size_t pi = 0u; pi < design.processes.size(); ++pi) {
    const uint32_t proc_idx = static_cast<uint32_t>(pi);
    if (analysis.proc_to_plan.contains(proc_idx) || analysis.wire_copy_procs.contains(proc_idx)) {
      continue;
    }
    const ir::SimProcess& proc = design.processes[pi];
    if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
        proc.kind == ir::SimProcessKind::kAlwaysComb) {
      if (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value()) {
        const NetId net_id = proc.cont_net_target->net;
        if (design.ProcessContRhs(proc) != nullptr &&
            (native_detail::IsSingleDriverNativeNet(design, net_id) ||
             native_detail::IsSingleDriverPullOrSupplyNet(design, net_id))) {
          out.push_back(InlineProcEntry{proc_idx, native_detail::NativeTmplPhase::kComb});
        }
      } else if (design.ProcessBody(proc) != nullptr) {
        out.push_back(InlineProcEntry{proc_idx, native_detail::NativeTmplPhase::kComb});
      }
    } else if (proc.kind == ir::SimProcessKind::kAlwaysFf ||
               proc.kind == ir::SimProcessKind::kAlways) {
      if (const ir::IrStmt* pbody = design.ProcessBody(proc); pbody != nullptr) {
        if (const auto* ew = std::get_if<ir::EventWaitIrStmt>(&pbody->node);
            ew != nullptr && ew->body != nullptr) {
          out.push_back(InlineProcEntry{proc_idx, native_detail::NativeTmplPhase::kFf});
        }
      }
    }
  }
  return out;
}

}  // namespace

Result<NativeSplitExportArtifacts> EmitNativeSplitModel(const ir::SimDesign& design,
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
  const std::filesystem::path rt_path = output_dir / (pfx + "_rt.hpp");
  const std::string rt_include = rt_path.filename().string();

  const native_detail::NativeTemplateAnalysis tmpl_analysis =
      native_detail::AnalyzeProcessTemplates(design);

  SVPP_RETURN_IF_ERROR(WriteTextFile(hdr_path, BuildPublicCAbiHeader(pfx)));
  SVPP_RETURN_IF_ERROR(WriteTextFile(rt_path, BuildSharedRuntimeHeader(emit_2s)));

  std::vector<NativePartitionUnit> units;
  units.reserve(tmpl_analysis.templates.size() + 2u);

  // 1. One independent translation unit per `SharedTemplatePlan`.
  //    Parameterized purely by `(StateView* st, const uint32_t* sig_slots)`, so the emitted
  //    `.cpp` stays byte-identical across wrapper/TB edits and signal renumbering.
  for (const native_detail::SharedTemplatePlan& plan : tmpl_analysis.templates) {
    const uint32_t tid = plan.template_index;
    const std::string unit_id = fmt::format("tmpl_{}", tid);
    const std::filesystem::path unit_path = output_dir / fmt::format("{}_{}.cpp", pfx, unit_id);

    std::ostringstream uos;
    uos << "#include \"" << rt_include << "\"\n\n";
    native_detail::EmitTemplateFunctionDef(
        design, plan, emit_2s, fmt::format("SVPP_NATIVE_HIDDEN void svpp_eval_tmpl_{}", tid), uos);
    SVPP_RETURN_IF_ERROR(WriteTextFile(unit_path, uos.str()));
    units.push_back(NativePartitionUnit{
        .unit_id = unit_id,
        .source_path = unit_path,
        .is_driver = false,
    });
  }

  // 2. Optional partition buckets for large non-templated inline process sets.
  const std::vector<InlineProcEntry> inline_procs = CollectInlineProcesses(design, tmpl_analysis);
  std::unordered_set<uint32_t> external_inline_procs;
  if (inline_procs.size() > kInlineSpillThreshold) {
    external_inline_procs.reserve(inline_procs.size());
    for (const InlineProcEntry& entry : inline_procs) {
      external_inline_procs.insert(entry.proc_idx);
    }
    const size_t num_buckets =
        (inline_procs.size() + kInlineProcsPerBucket - 1u) / kInlineProcsPerBucket;
    for (size_t b = 0u; b < num_buckets; ++b) {
      const size_t begin = b * kInlineProcsPerBucket;
      const size_t end = std::min(inline_procs.size(), begin + kInlineProcsPerBucket);
      const std::string unit_id = fmt::format("part_{}", b);
      const std::filesystem::path unit_path = output_dir / fmt::format("{}_{}.cpp", pfx, unit_id);

      std::ostringstream pos;
      pos << "#include \"" << rt_include << "\"\n\n";
      for (size_t idx = begin; idx < end; ++idx) {
        const InlineProcEntry& e = inline_procs[idx];
        pos << "SVPP_NATIVE_HIDDEN void svpp_eval_inline_" << e.proc_idx
            << "(StateView* st) noexcept {\n"
            << "  (void)st;\n";
        native_detail::EmitInlineProcessBody(design, design.processes[e.proc_idx], e.phase, emit_2s,
                                             pos);
        pos << "}\n\n";
      }
      SVPP_RETURN_IF_ERROR(WriteTextFile(unit_path, pos.str()));
      units.push_back(NativePartitionUnit{
          .unit_id = unit_id,
          .source_path = unit_path,
          .is_driver = false,
      });
    }
  }

  // 3. Top-level C ABI driver translation unit (`<pfx>_driver.cpp`).
  const std::filesystem::path driver_path = output_dir / (pfx + "_driver.cpp");
  std::ostringstream drv;
  drv << "#include \"" << hdr_path.filename().string() << "\"\n"
      << "#include \"" << rt_include << "\"\n\n";

  const size_t nsig = std::max<size_t>(1u, design.signals.size());
  const uint32_t max_eval_iters =
      std::max<uint32_t>(64u, std::min<uint32_t>(4096u, static_cast<uint32_t>(nsig) + 16u));

  drv << "struct " << pfx << "_state {\n"
      << "  uint64_t a[" << nsig << "]{}; uint64_t b[" << nsig << "]{};\n"
      << "  uint64_t prev_a[" << nsig << "]{}; uint64_t prev_b[" << nsig << "]{};\n"
      << "  uint64_t next_a[" << nsig << "]{}; uint64_t next_b[" << nsig << "]{};\n"
      << "  uint8_t dirty[" << nsig << "]{};\n"
      << "};\n\n"
      << "static constexpr uint32_t kSigCount = " << design.signals.size() << "u;\n"
      << "static constexpr uint32_t kMaxEvalIters = " << max_eval_iters << "u;\n"
      << "static constexpr bool kIsTwoState = " << (emit_2s ? "true" : "false") << ";\n";

  std::vector<std::string> exported_names;
  native_detail::EmitCompactSignalNames(design, exported_names, drv);
  native_detail::EmitCompactInitSignals(design, emit_2s, pfx, drv);
  native_detail::EmitSharedTemplateDecls(design, tmpl_analysis, emit_2s, drv,
                                         /*emit_template_bodies=*/false);

  if (!external_inline_procs.empty()) {
    for (const InlineProcEntry& e : inline_procs) {
      drv << "SVPP_NATIVE_HIDDEN void svpp_eval_inline_" << e.proc_idx
          << "(StateView* st) noexcept;\n";
    }
    drv << "\n";
  }

  const char* sw_ptr = tmpl_analysis.need_sig_meta_tables ? "kSigWidth" : "nullptr";
  const char* sf_ptr = tmpl_analysis.need_sig_meta_tables ? "kSigFlags" : "nullptr";
  const auto* ext_ptr = external_inline_procs.empty() ? nullptr : &external_inline_procs;

  drv << "static void eval_comb_pass(" << pfx << "_state* m) noexcept {\n"
      << "  StateView st_val{m->a, m->b, nullptr, nullptr, nullptr, " << sw_ptr << ", " << sf_ptr
      << "};\n"
      << "  StateView* st = &st_val; (void)st;\n";
  native_detail::EmitPhaseDispatch(design, tmpl_analysis, native_detail::NativeTmplPhase::kComb,
                                   emit_2s, drv, "svpp_eval_tmpl_", ext_ptr);
  drv << "}\n\n"
      << "extern \"C\" {\n"
      << pfx << "_t* " << pfx << "_create(void) { auto* m = new " << pfx
      << "_state{}; init_signals(m); " << pfx << "_eval(m); return m; }\n"
      << "void " << pfx << "_reset(" << pfx << "_t* m) { if (!m) return; init_signals(m); " << pfx
      << "_eval(m); }\n"
      << "void " << pfx << "_set_u64(" << pfx
      << "_t* m, uint32_t idx, uint64_t val) { if (m && idx < kSigCount) { m->a[idx] = val; "
         "m->b[idx] = 0ULL; } }\n"
      << "void " << pfx << "_set_4state(" << pfx
      << "_t* m, uint32_t idx, uint64_t aval, uint64_t bval) { if (m && idx < kSigCount) { "
         "m->a[idx] = "
      << (emit_2s ? "(aval & ~bval)" : "aval") << "; m->b[idx] = " << (emit_2s ? "0ULL" : "bval")
      << "; } }\n"
      << "void " << pfx << "_eval(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  for (uint32_t it = 0u; it < kMaxEvalIters; ++it) {\n"
      << "    std::memcpy(m->prev_a, m->a, sizeof(m->prev_a));\n"
      << "    if constexpr (!kIsTwoState) { std::memcpy(m->prev_b, m->b, sizeof(m->prev_b)); }\n"
      << "    eval_comb_pass(m);\n"
      << "    if (std::memcmp(m->prev_a, m->a, sizeof(m->prev_a)) == 0 &&\n"
      << "        (kIsTwoState || std::memcmp(m->prev_b, m->b, sizeof(m->prev_b)) == 0)) break;\n"
      << "  }\n"
      << "}\n"
      << "void " << pfx << "_step(" << pfx << "_t* m) {\n"
      << "  if (!m) return;\n"
      << "  " << pfx << "_eval(m);\n"
      << "  StateView st_val{m->a, m->b, m->next_a, m->next_b, m->dirty, " << sw_ptr << ", "
      << sf_ptr << "};\n"
      << "  StateView* st = &st_val; (void)st;\n";
  native_detail::EmitPhaseDispatch(design, tmpl_analysis, native_detail::NativeTmplPhase::kFf,
                                   emit_2s, drv, "svpp_eval_tmpl_", ext_ptr);
  drv << "  for (uint32_t i = 0u; i < kSigCount; ++i) {\n"
      << "    if (m->dirty[i]) {\n"
      << "      m->a[i] = m->next_a[i];\n";
  if (!emit_2s) {
    drv << "      m->b[i] = m->next_b[i];\n";
  }
  drv << "      m->dirty[i] = 0u;\n"
      << "    }\n"
      << "  }\n"
      << "  " << pfx << "_eval(m);\n"
      << "}\n"
      << "uint64_t " << pfx << "_get_u64(const " << pfx
      << "_t* m, uint32_t idx) { return (m && idx < kSigCount) ? m->a[idx] : 0ULL; }\n"
      << "void " << pfx << "_get_4state(const " << pfx
      << "_t* m, uint32_t idx, uint64_t* aval, uint64_t* bval) {\n"
      << "  if (!m || idx >= kSigCount) return;\n"
      << "  if (aval) *aval = m->a[idx];\n"
      << "  if (bval) *bval = m->b[idx];\n"
      << "}\n"
      << "uint32_t " << pfx << "_signal_count(const " << pfx << "_t*) { return kSigCount; }\n"
      << "const char* " << pfx << "_signal_name(const " << pfx
      << "_t*, uint32_t idx) { return lookup_sig_name(idx); }\n"
      << "int " << pfx << "_is_two_state(const " << pfx << "_t*) { return " << (emit_2s ? 1 : 0)
      << "; }\n"
      << "void " << pfx << "_destroy(" << pfx << "_t* m) { delete m; }\n"
      << "}  // extern \"C\"\n";

  SVPP_RETURN_IF_ERROR(WriteTextFile(driver_path, drv.str()));
  units.push_back(NativePartitionUnit{
      .unit_id = "driver",
      .source_path = driver_path,
      .is_driver = true,
  });

  return NativeSplitExportArtifacts{
      .header_path = hdr_path,
      .runtime_header_path = rt_path,
      .units = std::move(units),
      .mode = opts.mode,
      .proved_two_state = proved_2s,
      .exported_signals = std::move(exported_names),
  };
}

}  // namespace svpp::sim
