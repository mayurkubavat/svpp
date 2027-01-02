// =============================================================================
// svpp_sim/src/kernel_derived_exec_cache.cpp — Derived Execution Artifact Cache
// =============================================================================

/// @file kernel_derived_exec_cache.cpp
/// @brief Content-addressed caching, FlatBuffers serialization, and strict
///        fail-closed hydration for `PartitionPlan`, `TemplateBytecodeRuntime`,
///        and certified `SvaFastMeta[]` tables (with O(1) AST pointer rebinding).

#include "kernel_derived_exec_cache.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_fastpath_4s.hpp"
#include "kernel_internal.hpp"
#include "kernel_sva_fastpath_expr.hpp"
#include "kernel_sva_internal.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/ir/codec.hpp"

namespace svpp::sim {

using namespace detail;

namespace {

constexpr uint8_t kSvaFlagDisableFast = 1u << 0;
constexpr uint8_t kSvaFlagDisableSvaFast = 1u << 1;
constexpr uint8_t kSvaFlagPassMutates = 1u << 2;
constexpr uint8_t kSvaFlagFailMutates = 1u << 3;
constexpr uint8_t kSvaFlagUsesExtExpr = 1u << 4;
constexpr uint8_t kSvaFlagUsesHistory = 1u << 5;

[[nodiscard]] uint64_t ElapsedUs(std::chrono::steady_clock::time_point t0) noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count());
}

[[nodiscard]] constexpr uint8_t ExpectedSigFlags(const SignalLayout& lay) noexcept {
  return static_cast<uint8_t>((lay.is_signed ? BcSigBinding::kFlagSigned : 0u) |
                              (lay.four_state ? BcSigBinding::kFlagFourState : 0u) |
                              (lay.word_count == 2u ? BcSigBinding::kFlagTwoWords : 0u));
}

[[nodiscard]] constexpr uint8_t ExpectedArrFlags(const ir::SimArray& arr) noexcept {
  return static_cast<uint8_t>((arr.elem_signed ? BcArrayBinding::kFlagSigned : 0u) |
                              (arr.elem_four_state ? BcArrayBinding::kFlagFourState : 0u));
}

void HashStringVec(cache::Blake3Stream& h, const std::vector<std::string>& v) noexcept {
  h.UpdateU64(static_cast<uint64_t>(v.size()));
  for (const std::string& s : v) h.UpdateLenPrefixed(s);
}

template <class ImplT>
[[nodiscard]] cache::Blake3Digest ComputeRuntimePlanFlagsHash(const ImplT& impl,
                                                              const ir::SimDesign& design,
                                                              const RunOptions& options,
                                                              uint32_t parts) noexcept {
  cache::Blake3Stream h;
  h.UpdateLenPrefixed("svpp.derived_runtime_flags/1");
  h.UpdateU32(parts);
  h.UpdateU8(static_cast<uint8_t>(options.backend));

  // X-propagation options.
  h.UpdateU8(static_cast<uint8_t>(options.xprop.mode));
  h.UpdateU8(options.xprop.clock_edges ? 1u : 0u);
  h.UpdateU8(options.xprop.warn_two_state ? 1u : 0u);
  HashStringVec(h, options.xprop.scopes);
  HashStringVec(h, options.xprop.modules);
  HashStringVec(h, options.xprop.exclude);

  // GLS timing options.
  h.UpdateU8(static_cast<uint8_t>(options.gls.corner));
  h.UpdateU8(static_cast<uint8_t>(options.gls.delay_mode));
  h.UpdateU8(options.gls.disable_specify ? 1u : 0u);
  h.UpdateU8(options.gls.disable_timing_checks ? 1u : 0u);
  h.UpdateU8(options.gls.transport_path_delays ? 1u : 0u);
  h.UpdateU8(options.gls.pulse_r_percent.has_value() ? 1u : 0u);
  if (options.gls.pulse_r_percent.has_value()) {
    h.UpdateU64(std::bit_cast<uint64_t>(*options.gls.pulse_r_percent));
  }
  h.UpdateU8(options.gls.pulse_e_percent.has_value() ? 1u : 0u);
  if (options.gls.pulse_e_percent.has_value()) {
    h.UpdateU64(std::bit_cast<uint64_t>(*options.gls.pulse_e_percent));
  }
  h.UpdateU8(options.gls.pulse_style_override.has_value() ? 1u : 0u);
  if (options.gls.pulse_style_override.has_value()) {
    h.UpdateU8(static_cast<uint8_t>(*options.gls.pulse_style_override));
  }
  h.UpdateU64(static_cast<uint64_t>(options.gls.tfile_paths.size()));
  for (const auto& p : options.gls.tfile_paths) h.UpdateLenPrefixed(p.string());
  HashStringVec(h, options.gls.inline_tfiles);
  h.UpdateU8(options.gls.log_timing_violations ? 1u : 0u);

  // Preponed & SVA sampled-history environment computed before `BuildSvaFastMeta`.
  const bool sel_sigs =
      impl.UseSelectivePreponedSignals(design.signals.size(), design.arrays.size());
  h.UpdateU8(impl.needs_preponed_signals ? 1u : 0u);
  h.UpdateU8(impl.preponed_all_signals_ ? 1u : 0u);
  h.UpdateU8(sel_sigs ? 1u : 0u);
  h.UpdateU8(impl.needs_preponed_arrays ? 1u : 0u);
  h.UpdateU8(impl.preponed_all_arrays_ ? 1u : 0u);
  h.UpdateU8(impl.sva_history_needs_full_signals_ ? 1u : 0u);
  h.UpdateU8(impl.sva_history_needs_full_arrays_ ? 1u : 0u);
  h.UpdateU64(static_cast<uint64_t>(impl.preponed_needed_signals_.size()));
  for (SignalId s : impl.preponed_needed_signals_) h.UpdateU32(s.raw);
  h.UpdateU64(static_cast<uint64_t>(impl.preponed_needed_arrays_.size()));
  for (ArrayId a : impl.preponed_needed_arrays_) h.UpdateU32(a.raw);
  h.UpdateU64(static_cast<uint64_t>(impl.sva_history_signals_.size()));
  for (SignalId s : impl.sva_history_signals_) h.UpdateU32(s.raw);
  h.UpdateU64(static_cast<uint64_t>(impl.sva_history_arrays_.size()));
  for (ArrayId a : impl.sva_history_arrays_) h.UpdateU32(a.raw);
  return h.Finalize();
}

[[nodiscard]] std::optional<cache::Blake3Digest> ComputeDesignDigest(const ir::SimDesign& design,
                                                                     const RunOptions& options) {
  if (options.derived_design_digest_hex.has_value()) {
    if (auto parsed = cache::Blake3Digest::FromHex(*options.derived_design_digest_hex);
        parsed.has_value()) {
      return *parsed;
    }
  }
  auto payload = ir::SerializeDesignPayload(design);
  if (!payload.has_value()) return std::nullopt;
  return cache::Blake3Stream::HashBytes(std::span<const uint8_t>(*payload));
}

[[nodiscard]] cache::Blake3Digest ComputeDerivedExecCacheKey(
    const cache::Blake3Digest& design_digest, const DesignLayoutCertificate& cert,
    const ir::SimDesign& design, const cache::Blake3Digest& runtime_flags) noexcept {
  cache::Blake3Stream ks;
  ks.UpdateLenPrefixed(kDerivedExecSchemaTag);
  ks.Update(design_digest.bytes);
  ks.UpdateU64(kDerivedExecAbiVersion);
  ks.UpdateU32(cert.signal_count);
  ks.UpdateU32(cert.array_count);
  ks.UpdateU64(cert.total_signal_words);
  ks.UpdateU64(cert.total_array_words);
  ks.UpdateU8(cert.valid ? 1u : 0u);
  ks.UpdateU32(static_cast<uint32_t>(design.processes.size()));
  ks.UpdateU32(static_cast<uint32_t>(design.process_templates.size()));
  ks.UpdateU32(static_cast<uint32_t>(design.subprograms.size()));
  ks.UpdateU32(static_cast<uint32_t>(design.assertions.size()));
  ks.Update(runtime_flags.bytes);
  return ks.Finalize();
}

[[nodiscard]] std::vector<uint8_t> SerializeDerivedExecArtifact(
    const ir::SimDesign& design, const DesignLayoutCertificate& cert,
    const std::string& design_digest_hex, const std::string& runtime_flags_hex,
    const ir::PartitionPlan& plan, const TemplateBytecodeRuntime& bc,
    const std::vector<SvaFastMeta>& sva_meta) {
  flatbuffers::FlatBufferBuilder fbb(4096u);
  auto pb = [&](const std::vector<bool>& b) { return fbb.CreateVector(PackBoolBits(b)); };
  const auto pp_fb = cache::CreatePartitionPlanFb(
      fbb, plan.num_partitions, fbb.CreateVector(plan.process_partition), pb(plan.parallel_eligible),
      pb(plan.parallel_comb_eligible), pb(plan.parallel_block_split), pb(plan.parallel_level_comb),
      pb(plan.parallel_ff_eligible), pb(plan.pure_subprogram_eligible),
      pb(plan.two_state_cone_eligible), pb(plan.four_state_narrow_cone_eligible),
      pb(plan.four_state_wide256_cone_eligible), pb(plan.signal_is_forced_target),
      pb(plan.signal_disjoint_commit_safe), plan.design_has_procedural_force,
      fbb.CreateVector(plan.process_cost), fbb.CreateVector(plan.comb_level), plan.max_comb_level,
      plan.has_disjoint_parallel_commit);

  std::vector<flatbuffers::Offset<cache::BcProgramFb>> prog_offs;
  prog_offs.reserve(bc.Programs().size());
  for (const BcProgram& p : bc.Programs()) prog_offs.push_back(SerializeBcProgramFb(fbb, p));

  auto u32v = [&](std::span<const uint32_t> sp) { return fbb.CreateVector(sp.data(), sp.size()); };
  const auto all_b =
      PackFbStructs<cache::BcSigBindingFb>(fbb, bc.AllBindings(), [](const auto& b) {
        return cache::BcSigBindingFb(b.sig.raw, b.word_offset, b.width_mask, b.width, b.flags);
      });
  const auto all_wb =
      PackFbStructs<cache::BcWideSigBindingFb>(fbb, bc.AllWideBindings(), [](const auto& b) {
        return cache::BcWideSigBindingFb(b.sig.raw, b.width, b.word_offset);
      });
  const auto all_ab =
      PackFbStructs<cache::BcArrayBindingFb>(fbb, bc.AllArrBindings(), [](const auto& b) {
        return cache::BcArrayBindingFb(b.array.raw, b.elem_count, b.width_mask, b.elem_width,
                                       b.flags);
      });
  const auto tb_fb = cache::CreateTemplateBytecodeFb(
      fbb, fbb.CreateVector(prog_offs), u32v(bc.TemplateToProgram()), u32v(bc.ProcToProgram()),
      u32v(bc.ProcBindingOffset()), u32v(bc.ProcBindingCount()), all_b,
      u32v(bc.ProcWideBindingOffset()), u32v(bc.ProcWideBindingCount()), all_wb,
      u32v(bc.ProcArrBindingOffset()), u32v(bc.ProcArrBindingCount()), all_ab,
      bc.CompiledTemplateProgramCount(), bc.CompiledStandaloneFallbackCount(),
      bc.CompiledProcessCount());

  std::vector<cache::SvaFastMetaFb> sva_fb;
  sva_fb.reserve(sva_meta.size());
  for (const SvaFastMeta& m : sva_meta) {
    const auto sf = static_cast<uint8_t>(
        (m.disable_fast ? kSvaFlagDisableFast : 0u) |
        (m.disable_sva_fast ? kSvaFlagDisableSvaFast : 0u) |
        (m.pass_action_mutates ? kSvaFlagPassMutates : 0u) |
        (m.fail_action_mutates ? kSvaFlagFailMutates : 0u) |
        (m.uses_sva_ext_expr ? kSvaFlagUsesExtExpr : 0u) |
        (m.uses_history ? kSvaFlagUsesHistory : 0u));
    sva_fb.emplace_back(static_cast<uint8_t>(m.kind), sf, m.disable_pred_kind, uint8_t{0u},
                        m.disable_sig.raw, m.clock_key);
  }
  const auto root = cache::CreateDerivedExecArtifactDirect(
      fbb, kDerivedExecSchemaTag.data(), kDerivedExecAbiVersion, design_digest_hex.c_str(),
      runtime_flags_hex.c_str(), cert.signal_count, cert.array_count,
      static_cast<uint32_t>(design.processes.size()),
      static_cast<uint32_t>(design.process_templates.size()),
      static_cast<uint32_t>(design.subprograms.size()),
      static_cast<uint32_t>(design.assertions.size()), cert.total_signal_words,
      cert.total_array_words, pp_fb, tb_fb, &sva_fb);
  cache::FinishDerivedExecArtifactBuffer(fbb, root);
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

[[nodiscard]] bool ValidateAndHydratePartitionPlan(const cache::PartitionPlanFb* pp,
                                                   const ir::SimDesign& design,
                                                   uint32_t expected_parts,
                                                   ir::PartitionPlan& out) {
  if (pp == nullptr || pp->num_partitions() != expected_parts || expected_parts == 0u) return false;
  const size_t nprocs = design.processes.size();
  const size_t nsigs = design.signals.size();
  const size_t nsubs = design.subprograms.size();
  if (pp->process_partition() == nullptr || pp->process_partition()->size() != nprocs ||
      pp->process_cost() == nullptr || pp->process_cost()->size() != nprocs ||
      pp->comb_level() == nullptr || pp->comb_level()->size() != nprocs) {
    return false;
  }
  ir::PartitionPlan p;
  p.num_partitions = expected_parts;
  p.process_partition.assign(pp->process_partition()->begin(), pp->process_partition()->end());
  p.process_cost.assign(pp->process_cost()->begin(), pp->process_cost()->end());
  p.comb_level.assign(pp->comb_level()->begin(), pp->comb_level()->end());
  p.max_comb_level = pp->max_comb_level();
  if (nprocs == 0u ? (p.max_comb_level != 0u) : (p.max_comb_level >= nprocs)) return false;
  for (uint32_t lvl : p.comb_level) {
    if (lvl != std::numeric_limits<uint32_t>::max() && lvl > p.max_comb_level) return false;
  }
  p.design_has_procedural_force = pp->design_has_procedural_force();
  p.has_disjoint_parallel_commit = pp->has_disjoint_parallel_commit();

  if (!UnpackBoolBits(pp->parallel_eligible_bits(), nprocs, p.parallel_eligible) ||
      !UnpackBoolBits(pp->parallel_comb_eligible_bits(), nprocs, p.parallel_comb_eligible) ||
      !UnpackBoolBits(pp->parallel_block_split_bits(), nprocs, p.parallel_block_split) ||
      !UnpackBoolBits(pp->parallel_level_comb_bits(), nprocs, p.parallel_level_comb) ||
      !UnpackBoolBits(pp->parallel_ff_eligible_bits(), nprocs, p.parallel_ff_eligible) ||
      !UnpackBoolBits(pp->pure_subprogram_eligible_bits(), nsubs, p.pure_subprogram_eligible) ||
      !UnpackBoolBits(pp->two_state_cone_eligible_bits(), nprocs, p.two_state_cone_eligible) ||
      !UnpackBoolBits(pp->four_state_narrow_cone_eligible_bits(), nprocs,
                      p.four_state_narrow_cone_eligible) ||
      !UnpackBoolBits(pp->four_state_wide256_cone_eligible_bits(), nprocs,
                      p.four_state_wide256_cone_eligible) ||
      !UnpackBoolBits(pp->signal_is_forced_target_bits(), nsigs, p.signal_is_forced_target) ||
      !UnpackBoolBits(pp->signal_disjoint_commit_safe_bits(), nsigs,
                      p.signal_disjoint_commit_safe)) {
    return false;
  }
  p.buckets.assign(expected_parts, {});
  for (size_t i = 0u; i < nprocs; ++i) {
    const uint32_t b = p.process_partition[i];
    if (b >= expected_parts) return false;
    p.buckets[b].push_back(design.processes[i].id);
  }
  for (auto& bucket : p.buckets) {
    std::ranges::sort(bucket, [](ProcessId a, ProcessId b) { return a.raw < b.raw; });
  }
  out = std::move(p);
  return true;
}

[[nodiscard]] bool ValidateAndHydrateTemplateBytecode(const cache::TemplateBytecodeFb* tb,
                                                      const ir::SimDesign& design,
                                                      const StateBuffer& state,
                                                      TemplateBytecodeRuntime& out) {
  const size_t nprocs = design.processes.size();
  const size_t ntemps = design.process_templates.size();
  if (tb == nullptr || tb->programs() == nullptr || tb->template_to_program() == nullptr ||
      tb->template_to_program()->size() != ntemps || tb->proc_to_program() == nullptr ||
      tb->proc_to_program()->size() != nprocs || tb->proc_binding_offset() == nullptr ||
      tb->proc_binding_offset()->size() != nprocs || tb->proc_binding_count() == nullptr ||
      tb->proc_binding_count()->size() != nprocs || tb->proc_wide_binding_offset() == nullptr ||
      tb->proc_wide_binding_offset()->size() != nprocs ||
      tb->proc_wide_binding_count() == nullptr ||
      tb->proc_wide_binding_count()->size() != nprocs || tb->proc_arr_binding_offset() == nullptr ||
      tb->proc_arr_binding_offset()->size() != nprocs || tb->proc_arr_binding_count() == nullptr ||
      tb->proc_arr_binding_count()->size() != nprocs) {
    return false;
  }

  const flatbuffers::uoffset_t nprogs = tb->programs()->size();
  std::vector<BcProgram> programs;
  programs.reserve(nprogs);
  for (flatbuffers::uoffset_t i = 0u; i < nprogs; ++i) {
    BcProgram p;
    if (!HydrateBcProgramFb(tb->programs()->Get(i), p)) return false;
    programs.push_back(std::move(p));
  }

  std::vector<uint32_t> t2p(tb->template_to_program()->begin(), tb->template_to_program()->end());
  for (uint32_t pid : t2p) {
    if (pid != TemplateBytecodeRuntime::kInvalidProgram && pid >= nprogs) return false;
  }

  std::vector<BcSigBinding> all_b;
  if (tb->all_bindings() != nullptr) {
    all_b.reserve(tb->all_bindings()->size());
    for (const cache::BcSigBindingFb* b : *tb->all_bindings()) {
      const SignalId sig(b->sig_raw());
      if (!sig.IsValid() || sig.Index() >= state.SignalCount()) return false;
      const SignalLayout& lay = state.LayoutUnchecked(sig);
      if (!ValidBcWidth64(lay.width) || b->width() != lay.width ||
          b->word_offset() != lay.word_offset || b->flags() != ExpectedSigFlags(lay) ||
          b->width_mask() != Fast4Mask64(lay.width)) {
        return false;
      }
      all_b.push_back({sig, b->word_offset(), b->width_mask(), b->width(), b->flags(), uint16_t{0u}});
    }
  }
  std::vector<BcWideSigBinding> all_wb;
  if (tb->all_wide_bindings() != nullptr) {
    all_wb.reserve(tb->all_wide_bindings()->size());
    for (const cache::BcWideSigBindingFb* b : *tb->all_wide_bindings()) {
      const SignalId sig(b->sig_raw());
      if (!sig.IsValid() || sig.Index() >= design.signals.size() ||
          sig.Index() >= state.SignalCount()) {
        return false;
      }
      const ir::SimSignal& meta = design.signals[sig.Index()];
      const SignalLayout& lay = state.LayoutUnchecked(sig);
      if (meta.hvl_kind != ir::HvlKind::kNone || !meta.embedded_handle_offsets.empty() ||
          meta.is_real || b->width() == 0u || b->width() != lay.width ||
          b->word_offset() != lay.word_offset ||
          lay.word_offset + lay.word_count > state.ValWords().size()) {
        return false;
      }
      all_wb.push_back({sig, b->width(), b->word_offset()});
    }
  }
  std::vector<BcArrayBinding> all_ab;
  if (tb->all_arr_bindings() != nullptr) {
    all_ab.reserve(tb->all_arr_bindings()->size());
    for (const cache::BcArrayBindingFb* b : *tb->all_arr_bindings()) {
      const ArrayId aid(b->array_raw());
      if (!aid.IsValid() || aid.Index() >= state.ArrayCount() ||
          aid.Index() >= design.arrays.size()) {
        return false;
      }
      const ir::SimArray& arr = design.arrays[aid.Index()];
      if (arr.hvl_elem_kind != ir::HvlKind::kNone || !arr.embedded_handle_offsets.empty() ||
          arr.elem_is_real || !ValidBcWidth64(arr.elem_width) || b->elem_width() != arr.elem_width ||
          b->elem_count() != arr.total_elems || b->flags() != ExpectedArrFlags(arr) ||
          b->width_mask() != Fast4Mask64(arr.elem_width)) {
        return false;
      }
      all_ab.push_back(
          {aid, b->elem_count(), b->width_mask(), b->elem_width(), b->flags(), uint16_t{0u}});
    }
  }

  std::vector<uint32_t> p2p(tb->proc_to_program()->begin(), tb->proc_to_program()->end());
  std::vector<uint32_t> boff(tb->proc_binding_offset()->begin(), tb->proc_binding_offset()->end());
  std::vector<uint32_t> bcnt(tb->proc_binding_count()->begin(), tb->proc_binding_count()->end());
  std::vector<uint32_t> woff(tb->proc_wide_binding_offset()->begin(),
                             tb->proc_wide_binding_offset()->end());
  std::vector<uint32_t> wcnt(tb->proc_wide_binding_count()->begin(),
                             tb->proc_wide_binding_count()->end());
  std::vector<uint32_t> aoff(tb->proc_arr_binding_offset()->begin(),
                             tb->proc_arr_binding_offset()->end());
  std::vector<uint32_t> acnt(tb->proc_arr_binding_count()->begin(),
                             tb->proc_arr_binding_count()->end());
  uint32_t compiled_procs = 0u;
  for (size_t i = 0u; i < nprocs; ++i) {
    const uint32_t pid = p2p[i];
    if (pid == TemplateBytecodeRuntime::kInvalidProgram) {
      if (bcnt[i] != 0u || wcnt[i] != 0u || acnt[i] != 0u) return false;
      continue;
    }
    if (pid >= nprogs) return false;
    const BcProgram& prog = programs[pid];
    const ir::SimProcess& proc = design.processes[i];
    const bool is_cont_net =
        (proc.kind == ir::SimProcessKind::kContinuousAssign && proc.cont_net_target.has_value());
    if (prog.is_cont_net != is_cont_net ||
        (is_cont_net && proc.cont_net_target->width != prog.code.back().width)) {
      return false;
    }
    const auto& proc_locals = design.ProcessLocals(proc);
    if (proc_locals.size() < prog.num_locals) return false;
    for (uint16_t k = 0u; k < prog.num_locals; ++k) {
      const auto lfl = static_cast<uint8_t>(
          (proc_locals[k].is_signed ? BcSigBinding::kFlagSigned : 0u) |
          (proc_locals[k].four_state ? BcSigBinding::kFlagFourState : 0u));
      if (proc_locals[k].width != prog.local_metas[k].width || lfl != prog.local_metas[k].flags) {
        return false;
      }
    }
    if (bcnt[i] != prog.template_sig_refs.size() || boff[i] > all_b.size() ||
        bcnt[i] > all_b.size() - boff[i] || wcnt[i] != prog.template_wide_sig_refs.size() ||
        woff[i] > all_wb.size() || wcnt[i] > all_wb.size() - woff[i] ||
        acnt[i] != prog.template_arr_refs.size() || aoff[i] > all_ab.size() ||
        acnt[i] > all_ab.size() - aoff[i]) {
      return false;
    }
    for (uint32_t slot = 0u; slot < bcnt[i]; ++slot) {
      const BcSigBinding& b = all_b[boff[i] + slot];
      const BcSigMeta& expected = prog.sig_metas[slot];
      if (b.width != expected.width || b.flags != expected.flags) return false;
    }
    for (uint32_t slot = 0u; slot < wcnt[i]; ++slot) {
      if (all_wb[woff[i] + slot].width != prog.wide_sig_metas[slot].width) return false;
    }
    for (uint32_t slot = 0u; slot < acnt[i]; ++slot) {
      const BcArrayBinding& ab = all_ab[aoff[i] + slot];
      const BcArrayMeta& expected = prog.arr_metas[slot];
      const ir::SimArray& arr = design.arrays[ab.array.Index()];
      if (ab.elem_width != expected.elem_width || ab.flags != expected.flags ||
          arr.dims.size() != expected.num_dims) {
        return false;
      }
      for (uint8_t d = 0u; d < expected.num_dims; ++d) {
        const BcArrayDim& ed = prog.array_dims[expected.dim_offset + d];
        if (arr.dims[d].left != ed.left || arr.dims[d].right != ed.right ||
            arr.dims[d].count != ed.count) {
          return false;
        }
      }
    }
    ++compiled_procs;
  }
  if (compiled_procs != tb->compiled_process_count()) return false;

  out.LoadHydrated(std::move(programs), std::move(t2p), std::move(p2p), std::move(boff),
                   std::move(bcnt), std::move(all_b), std::move(woff), std::move(wcnt),
                   std::move(all_wb), std::move(aoff), std::move(acnt), std::move(all_ab),
                   tb->compiled_template_programs(), tb->compiled_standalone_fallbacks(),
                   compiled_procs);
  return true;
}

[[nodiscard]] bool ValidateAndHydrateSvaFastMeta(
    const flatbuffers::Vector<const cache::SvaFastMetaFb*>* vec, const ir::SimDesign& design,
    const StateBuffer& state, std::vector<SvaFastMeta>& out) {
  const size_t nasserts = design.assertions.size();
  if (nasserts == 0u) {
    if (vec != nullptr && vec->size() != 0u) return false;
    out.clear();
    return true;
  }
  if (vec == nullptr || vec->size() != nasserts) return false;
  std::vector<SvaFastMeta> res(nasserts);
  for (size_t aid = 0u; aid < nasserts; ++aid) {
    const cache::SvaFastMetaFb* fb = vec->Get(static_cast<flatbuffers::uoffset_t>(aid));
    const ir::SimConcurrentAssert& a = design.assertions[aid];
    if (fb->kind() > static_cast<uint8_t>(SvaFastKind::kNonOverlapBoolImpl) ||
        fb->disable_pred_kind() > static_cast<uint8_t>(DisablePredKind::kBitNot)) {
      return false;
    }
    SvaFastMeta& m = res[aid];
    m.kind = static_cast<SvaFastKind>(fb->kind());
    const uint8_t sf = fb->flags();
    if ((sf & ~0x3Fu) != 0u) return false;
    m.disable_fast = (sf & kSvaFlagDisableFast) != 0u;
    m.disable_sva_fast = (sf & kSvaFlagDisableSvaFast) != 0u;
    m.pass_action_mutates = (sf & kSvaFlagPassMutates) != 0u;
    m.fail_action_mutates = (sf & kSvaFlagFailMutates) != 0u;
    m.uses_sva_ext_expr = (sf & kSvaFlagUsesExtExpr) != 0u;
    m.uses_history = (sf & kSvaFlagUsesHistory) != 0u;
    m.disable_pred_kind = fb->disable_pred_kind();
    m.disable_sig = SignalId(fb->disable_sig_raw());
    m.clock_key = fb->clock_key();

    if (m.clock_key != MakeSampleClockKey(a.clock_sig, a.clock_edge) ||
        (m.disable_fast && !m.disable_sva_fast)) {
      return false;
    }
    if (m.disable_sig.IsValid() && (m.disable_sig.Index() >= state.SignalCount() ||
                                    state.LayoutUnchecked(m.disable_sig).width > 64u)) {
      return false;
    }
    if (m.disable_pred_kind != 0u && (!m.disable_fast || !m.disable_sig.IsValid())) return false;
    if (m.disable_pred_kind == 0u && m.disable_sig.IsValid()) return false;

    // O(1) AST pointer rebinding from `design.assertions[aid]` (never serialize raw pointers).
    if (m.disable_sva_fast) {
      if (a.disable_iff == nullptr) return false;
      m.disable_expr = a.disable_iff.get();
    }
    if (m.kind == SvaFastKind::kNone) continue;

    if (!a.local_vars.empty() || a.is_expect || a.kind == ir::AssertKind::kExpect ||
        !a.extra_clocks.empty() || a.event_sequence != nullptr || a.root_prop == nullptr ||
        (a.disable_iff != nullptr && !m.disable_sva_fast)) {
      return false;
    }
    const ir::SvaPropNode* root = UnwrapSingleClockProp(a.root_prop.get(), a);
    if (root == nullptr) return false;
    if (m.kind == SvaFastKind::kBoolProp) {
      if (root->kind != ir::SvaPropNode::Kind::kSequence) return false;
      const ir::SvaSeqNode* seq = UnwrapSingleClockSeq(root->seq.get(), a);
      if (seq == nullptr || seq->kind != ir::SvaSeqNode::Kind::kBool || seq->expr == nullptr ||
          !seq->match_items.empty()) {
        return false;
      }
      m.ante_expr = seq->expr.get();
    } else {
      const auto exp_root = (m.kind == SvaFastKind::kOverlapBoolImpl)
                                ? ir::SvaPropNode::Kind::kOverlapImpl
                                : ir::SvaPropNode::Kind::kNonOverlapImpl;
      const ir::SvaSeqNode* ante = UnwrapSingleClockSeq(root->seq.get(), a);
      const ir::SvaPropNode* rhs = UnwrapSingleClockProp(root->rhs.get(), a);
      if (root->kind != exp_root || ante == nullptr || ante->kind != ir::SvaSeqNode::Kind::kBool ||
          ante->expr == nullptr || !ante->match_items.empty() || rhs == nullptr ||
          rhs->kind != ir::SvaPropNode::Kind::kSequence ||
          (m.kind == SvaFastKind::kNonOverlapBoolImpl && rhs->is_strong)) {
        return false;
      }
      const ir::SvaSeqNode* conseq = UnwrapSingleClockSeq(rhs->seq.get(), a);
      if (conseq == nullptr || conseq->kind != ir::SvaSeqNode::Kind::kBool ||
          conseq->expr == nullptr || !conseq->match_items.empty()) {
        return false;
      }
      m.ante_expr = ante->expr.get();
      m.conseq_expr = conseq->expr.get();
    }
  }
  out = std::move(res);
  return true;
}

[[nodiscard]] bool HydrateDerivedExecArtifact(const cache::DerivedExecArtifact* root,
                                              const ir::SimDesign& design, const StateBuffer& state,
                                              const DesignLayoutCertificate& cert,
                                              const std::string& design_digest_hex,
                                              const std::string& runtime_flags_hex,
                                              uint32_t expected_parts, ir::PartitionPlan& out_plan,
                                              TemplateBytecodeRuntime& out_bc,
                                              std::vector<SvaFastMeta>& out_sva) {
  if (root == nullptr || root->schema_tag() == nullptr || root->design_digest_hex() == nullptr ||
      root->runtime_flags_hash() == nullptr ||
      root->schema_tag()->string_view() != kDerivedExecSchemaTag ||
      root->derived_abi_version() != kDerivedExecAbiVersion ||
      root->design_digest_hex()->string_view() != design_digest_hex ||
      root->runtime_flags_hash()->string_view() != runtime_flags_hex ||
      root->signal_count() != design.signals.size() ||
      root->signal_count() != state.SignalCount() || root->signal_count() != cert.signal_count ||
      root->array_count() != design.arrays.size() || root->array_count() != state.ArrayCount() ||
      root->array_count() != cert.array_count ||
      root->process_count() != design.processes.size() ||
      root->template_count() != design.process_templates.size() ||
      root->subprogram_count() != design.subprograms.size() ||
      root->assertion_count() != design.assertions.size() ||
      root->total_signal_words() != cert.total_signal_words ||
      root->total_array_words() != cert.total_array_words) {
    return false;
  }
  ir::PartitionPlan staged_plan;
  TemplateBytecodeRuntime staged_bc;
  std::vector<SvaFastMeta> staged_sva;
  if (!ValidateAndHydratePartitionPlan(root->partition_plan(), design, expected_parts,
                                       staged_plan) ||
      !ValidateAndHydrateTemplateBytecode(root->template_bytecode(), design, state, staged_bc) ||
      !ValidateAndHydrateSvaFastMeta(root->sva_fast_meta(), design, state, staged_sva)) {
    return false;
  }
  out_plan = std::move(staged_plan);
  out_bc = std::move(staged_bc);
  out_sva = std::move(staged_sva);
  return true;
}

}  // namespace

DerivedExecCacheStats Kernel::DerivedCacheStats() const noexcept {
  return (impl_ != nullptr) ? impl_->derived_cache_stats_ : DerivedExecCacheStats{};
}

void Kernel::Impl::InitOrHydrateDerivedExec(const ir::SimDesign& design, const StateBuffer& state,
                                            const RunOptions& options) {
  const uint32_t parts = (options.backend == BackendKind::kCpuParallel)
                             ? std::max<uint32_t>(1u, options.threads)
                             : 1u;
  parallel_logs.resize(parts);
  parallel_narrow_logs.resize(parts);
  parallel_per_part.resize(parts);
  derived_cache_stats_ = {};

  auto cold_build = [&]() {
    plan = ir::BuildPartitionPlan(design, parts);
    template_bc.Build(design, state, layout_cert, plan);
    BuildSvaFastMeta(design);
  };

  std::optional<cache::CasStore> owned_store;
  const cache::CasStore* store = options.derived_cache_store;
  if (store == nullptr && options.derived_cache_dir.has_value() &&
      !options.derived_cache_dir->empty()) {
    owned_store.emplace(*options.derived_cache_dir);
    store = &*owned_store;
  }
  if (store == nullptr) {
    cold_build();
    return;
  }

  derived_cache_stats_.enabled = true;
  const auto t_lookup0 = std::chrono::steady_clock::now();
  const auto design_digest = ComputeDesignDigest(design, options);
  if (!design_digest.has_value()) {
    derived_cache_stats_.lookup_us = ElapsedUs(t_lookup0);
    const auto t_b0 = std::chrono::steady_clock::now();
    cold_build();
    derived_cache_stats_.build_or_hydrate_us = ElapsedUs(t_b0);
    return;
  }

  const cache::Blake3Digest runtime_flags =
      ComputeRuntimePlanFlagsHash(*this, design, options, parts);
  const cache::Blake3Digest cache_key =
      ComputeDerivedExecCacheKey(*design_digest, layout_cert, design, runtime_flags);
  const std::string design_digest_hex = design_digest->ToHex();
  const std::string runtime_flags_hex = runtime_flags.ToHex();

  auto loaded = store->LoadDerivedExecArtifact(cache_key);
  derived_cache_stats_.lookup_us = ElapsedUs(t_lookup0);

  if (loaded.has_value() && loaded->has_value() && (*loaded)->Root() != nullptr) {
    const auto t_h0 = std::chrono::steady_clock::now();
    if (HydrateDerivedExecArtifact((*loaded)->Root(), design, state, layout_cert, design_digest_hex,
                                   runtime_flags_hex, parts, plan, template_bc, sva_fast_meta_)) {
      derived_cache_stats_.hit = true;
      derived_cache_stats_.build_or_hydrate_us = ElapsedUs(t_h0);
      return;
    }
  }

  const auto t_b0 = std::chrono::steady_clock::now();
  cold_build();
  const std::vector<uint8_t> fb_bytes = SerializeDerivedExecArtifact(
      design, layout_cert, design_digest_hex, runtime_flags_hex, plan, template_bc, sva_fast_meta_);
  if (store->PutDerivedExecArtifact(cache_key, fb_bytes).has_value()) {
    derived_cache_stats_.saved = true;
  }
  derived_cache_stats_.build_or_hydrate_us = ElapsedUs(t_b0);
}

}  // namespace svpp::sim
