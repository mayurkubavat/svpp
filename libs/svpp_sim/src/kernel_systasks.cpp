#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ranges>
#include <sstream>
#include <unordered_set>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

int32_t Kernel::Impl::ExecFopen(std::string_view path_str, std::string_view mode_str) {
  if (!owner_kernel_->options_.allow_sv_file_io) {
    // Expression evaluation returns a descriptor. Propagate the error through the scheduler.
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
  std::ios::openmode om = std::ios::out | std::ios::trunc;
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
  of->stream.open(p, om);
  if (!of->stream.is_open()) {
    return 0;
  }
  const int32_t fd = next_fd++;
  open_files.emplace(fd, std::move(of));
  return fd;
}

int32_t Kernel::Impl::ExecFilePosition(ir::SysFuncKind kind, int32_t fd, int32_t arg,
                                       int32_t origin) {
  using K = ir::SysFuncKind;
  const auto it = open_files.find(fd);
  if (it == open_files.end())
    return -1;
  auto& file = *it->second;
  auto& stream = file.stream;
  if (kind == K::kUngetc) {
    if (!file.readable || arg == -1 || file.pushed)
      return -1;
    file.pushed = static_cast<unsigned char>(arg);
    stream.clear();
    return 0;  // IEEE 1800 §21.3.4.1 returns status, independent of the pushed byte.
  }
  if (kind == K::kFgetc) {
    if (!file.readable)
      return -1;
    if (file.pushed) {
      const auto byte = *file.pushed;
      file.pushed.reset();
      return byte;
    }
    return stream.get();
  }
  // Filebuf has one joint read/write position. Access it directly so
  // ftell after EOF and positioning on a write-only descriptor both work.
  auto* buf = stream.rdbuf();
  if (kind == K::kFtell) {
    const std::streamoff at = buf->pubseekoff(0, std::ios::cur);
    if (at < 0 || at > INT32_MAX)
      return -1;
    return static_cast<int32_t>(at) - static_cast<int32_t>(file.pushed.has_value());
  }
  if (origin < 0 || origin > 2)
    return -1;
  const auto dir = origin == 0 ? std::ios::beg : origin == 1 ? std::ios::cur : std::ios::end;
  std::streamoff offset = arg;
  if (origin == 1 && file.pushed)
    --offset;
  if (buf->pubseekoff(offset, dir) == std::streampos(-1))
    return -1;
  stream.clear();
  file.pushed.reset();
  return 0;
}

Kernel::Impl::EvalVal Kernel::Impl::EvalPureOrMutatingFunc(
    const ir::SimDesign& design, const StateBuffer& state, const ir::FuncCallIrExpr& call,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth,
    const std::vector<std::optional<ir::IrLvalue>>* override_arg_lvals) {
  if (runtime_error.has_value() || stop_requested ||
      call.subprogram_id >= design.subprograms.size()) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  const ir::SimSubprogram& sub = design.subprograms[call.subprogram_id];
  if (sub.is_dpi_import) {
    return EvalDpiCall(design, state, sub, call.args, call.arg_lvals, caller_locals, now,
                       rec_depth);
  }
  if (!CheckRecursionDepth(sub.full_path, sub.loc)) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }
  if (sync_call_depth == 0u) {
    sync_loop_iters = 0u;
  }
  struct ScopedSyncCall {
    uint32_t& depth;
    explicit ScopedSyncCall(uint32_t& d) noexcept : depth(d) { ++depth; }
    ~ScopedSyncCall() noexcept { --depth; }
  } call_guard{sync_call_depth};

  std::vector<Logic4> flocs;
  flocs.reserve(sub.locals.size());
  for (const ir::LocalSlotMeta& m : sub.locals) {
    flocs.push_back(AllocInitialLocalValue(m));
  }

  // Bind input & inout/ref argument values.
  for (size_t i = 0; i < sub.args.size() && i < call.args.size(); ++i) {
    if (NeedsArgumentValue(sub.args[i].dir, *call.args[i])) {
      const EvalVal av = EvalExpr(design, state, *call.args[i], caller_locals, now, rec_depth + 1,
                                  sub.args[i].width);
      if (runtime_error.has_value() || stop_requested) {
        return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
      }
      const uint32_t slot = sub.args[i].local_slot;
      if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
        flocs[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
      } else if (sub.args[i].is_real) {
        const double rv = EvalValAsDouble(av);
        flocs[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(rv), false);
      } else if (slot < sub.locals.size() && sub.args[i].dir != ir::ArgDir::kRef &&
                 (sub.locals[slot].hvl_kind == ir::HvlKind::kAssocArray ||
                  sub.locals[slot].hvl_kind == ir::HvlKind::kQueue ||
                  sub.locals[slot].hvl_kind == ir::HvlKind::kDynArray)) {
        flocs[slot] = CloneContainerIfNeeded(sub.locals[slot].hvl_kind,
                                             InferReceiverHvlKind(design, *call.args[i]), av.logic,
                                             sub.locals[slot].queue_capacity);
      } else {
        flocs[slot] = ResizeForAssign(av.logic, sub.args[i].width, sub.args[i].is_signed);
      }
    }
  }

  const auto& effective_lvals =
      (override_arg_lvals != nullptr) ? *override_arg_lvals : call.arg_lvals;
  const auto ref_bindings = BuildRefBindings(sub, effective_lvals, caller_locals_for_calls_,
                                             std::nullopt, design, state, now);

  bool returned = false;
  bool broke = false;
  bool continued = false;
  std::vector<uint32_t> flocs_shared_cells;
  const auto* saved_local_metas = current_local_metas_;
  std::vector<Logic4>* saved_caller_locs = caller_locals_for_calls_;
  const std::vector<Logic4>* saved_locals_base = current_locals_base_;
  std::vector<uint32_t>* saved_shared_cells = current_shared_cells_;
  const std::string_view saved_sub_path = current_subprogram_full_path_;
  const auto* saved_refs = active_ref_bindings_;
  current_local_metas_ = &sub.locals;
  caller_locals_for_calls_ = &flocs;
  current_locals_base_ = &flocs;
  current_shared_cells_ = &flocs_shared_cells;
  current_subprogram_full_path_ = sub.full_path;
  active_ref_bindings_ = ref_bindings.empty() ? nullptr : &ref_bindings;
  for (const ir::IrStmtPtr& st : sub.body) {
    ExecSyncStmt(design, state, *st, sub, flocs, now, rec_depth + 1, returned, broke, continued);
    if (returned || runtime_error.has_value() || stop_requested) {
      break;
    }
  }
  if (!flocs_shared_cells.empty()) {
    flocs = SnapshotEffectiveLocals(flocs, flocs_shared_cells);
  }
  active_ref_bindings_ = saved_refs;
  current_subprogram_full_path_ = saved_sub_path;
  current_shared_cells_ = saved_shared_cells;
  current_locals_base_ = saved_locals_base;
  caller_locals_for_calls_ = saved_caller_locs;
  current_local_metas_ = saved_local_metas;
  if (runtime_error.has_value() || stop_requested) {
    return EvalVal{.is_string = false, .logic = Logic4::AllX(32)};
  }

  // Writeback `output` / `inout` arguments to caller (`ref` mutated caller live!).
  if (mut_state_for_calls_ != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < effective_lvals.size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = effective_lvals[i];
      if ((sub.args[i].dir == ir::ArgDir::kOutput || sub.args[i].dir == ir::ArgDir::kInout) &&
          lv.has_value()) {
        std::vector<Logic4>& clocs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : flocs;
        const uint32_t slot = sub.args[i].local_slot;
        std::optional<std::string> str_opt;
        if (slot < sub.locals.size() && sub.locals[slot].hvl_kind == ir::HvlKind::kString) {
          str_opt = LookupLocalString(flocs[slot].ToU64().value_or(0));
        }
        CommitBlockingLvalue(
            design, *mut_state_for_calls_, *lv, flocs[slot], clocs, now, current_proc_,
            str_opt.has_value() ? std::optional<std::string_view>(*str_opt) : std::nullopt);
      }
    }
  }

  if (sub.returns_void || sub.return_slot >= flocs.size()) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
  }
  if (sub.return_slot < sub.locals.size() &&
      sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString) {
    const uint64_t sid = flocs[sub.return_slot].ToU64().value_or(0);
    return EvalVal{.is_string = true, .logic = Logic4::Zero(1), .str = LookupLocalString(sid)};
  }
  if (sub.return_is_real) {
    const auto rv = std::bit_cast<double>(flocs[sub.return_slot].ToU64().value_or(0));
    return EvalVal{
        .is_string = false, .is_real = true, .real_val = rv, .logic = flocs[sub.return_slot]};
  }
  return EvalVal{.is_string = false,
                 .logic = flocs[sub.return_slot].Resize(sub.return_width, sub.return_signed)};
}

void Kernel::Impl::ExecSyncStmt(const ir::SimDesign& design, const StateBuffer& state,
                                const ir::IrStmt& stmt, const ir::SimSubprogram& sub,
                                std::vector<Logic4>& locals, uint64_t now, uint32_t rec_depth,
                                bool& returned, bool& broke, bool& continued) {
  if (returned || broke || continued || stop_requested || runtime_error.has_value()) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& s : node.stmts) {
            ExecSyncStmt(design, state, *s, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || continued)
              break;
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          if (const auto* slv = std::get_if<ir::StreamLval>(&node.lhs.target);
              slv != nullptr && mut_state_for_calls_ != nullptr) {
            const Logic4 sb =
                EvalStreamSourceBits(design, state, *node.rhs, locals, now, rec_depth);
            CommitStreamLval(design, *mut_state_for_calls_, *slv, sb, locals, now, current_proc_);
          } else if (ResolveLvalHvlKind(design, node.lhs) == ir::HvlKind::kQueue &&
                     std::holds_alternative<ir::ConcatIrExpr>(node.rhs->node)) {
            const auto& cat = std::get<ir::ConcatIrExpr>(node.rhs->node);
            const Logic4 qh = EvalQueueConcatToHandle(design, state, cat, locals, now, rec_depth);
            const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
            const bool is_ref_slot = (lv != nullptr && active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            if (lv != nullptr && !is_ref_slot) {
              const auto capacity =
                  lv->slot < sub.locals.size() ? sub.locals[lv->slot].queue_capacity : 0u;
              WriteLocalLval(
                  *lv,
                  CloneContainerIfNeeded(ir::HvlKind::kQueue, ir::HvlKind::kQueue, qh, capacity),
                  locals, design, state, now, rec_depth);
            } else if (mut_state_for_calls_ != nullptr) {
              CommitBlockingLvalue(design, *mut_state_for_calls_, node.lhs, qh, locals, now,
                                   current_proc_, std::nullopt, ir::HvlKind::kQueue);
            }
          } else {
            EvalVal rhs =
                EvalExpr(design, state, *node.rhs, locals, now, rec_depth, node.lhs.width);
            CoerceAssignRhs(design, node.lhs, rhs);
            const bool is_stream = std::holds_alternative<ir::StreamIrExpr>(node.rhs->node);
            if (is_stream && !rhs.is_string && mut_state_for_calls_ != nullptr &&
                TryAssignStreamToCollection(design, *mut_state_for_calls_, node.lhs, rhs.logic,
                                            locals, now)) {
              return;
            }
            if (is_stream && !rhs.is_string && node.lhs.width > rhs.logic.Width()) {
              rhs.logic =
                  rhs.logic.Resize(node.lhs.width, false).Shl(node.lhs.width - rhs.logic.Width());
            }
            const ir::HvlKind rhs_hk = InferReceiverHvlKind(design, *node.rhs);
            const auto* lv = std::get_if<ir::LocalLval>(&node.lhs.target);
            const bool is_ref_slot = (lv != nullptr && active_ref_bindings_ != nullptr &&
                                      lv->slot < active_ref_bindings_->size() &&
                                      (*active_ref_bindings_)[lv->slot].has_value());
            if (lv != nullptr && !is_ref_slot) {
              if (rhs.is_string && node.lhs.hvl_kind == ir::HvlKind::kString) {
                WriteLocalLval(*lv, Logic4::FromU64(64, InternLocalString(rhs.str), false), locals,
                               design, state, now, rec_depth);
              } else {
                const ir::HvlKind lhk = ResolveLvalHvlKind(design, node.lhs);
                const auto capacity =
                    lv->slot < sub.locals.size() ? sub.locals[lv->slot].queue_capacity : 0u;
                WriteLocalLval(*lv, CloneContainerIfNeeded(lhk, rhs_hk, rhs.logic, capacity),
                               locals, design, state, now, rec_depth);
              }
            } else if (mut_state_for_calls_ != nullptr) {
              CommitBlockingLvalue(
                  design, *mut_state_for_calls_, node.lhs, rhs.logic, locals, now, current_proc_,
                  rhs.is_string ? std::optional<std::string_view>(rhs.str) : std::nullopt, rhs_hk);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
          if (c.logic.IsTrue()) {
            ExecSyncStmt(design, state, *node.then_branch, sub, locals, now, rec_depth, returned,
                         broke, continued);
          } else if (node.else_branch != nullptr) {
            ExecSyncStmt(design, state, *node.else_branch, sub, locals, now, rec_depth, returned,
                         broke, continued);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          const CaseSelectResult cs = EvalCaseSelect(design, state, node, locals, now, rec_depth);
          if (cs.chosen_body != nullptr) {
            ExecSyncStmt(design, state, *cs.chosen_body, sub, locals, now, rec_depth, returned,
                         broke, continued);
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& is : node.init) {
            ExecSyncStmt(design, state, *is, sub, locals, now, rec_depth, returned, broke,
                         continued);
          }
          while (!returned && !stop_requested && !runtime_error.has_value()) {
            if (node.cond != nullptr) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || stop_requested || runtime_error.has_value()) {
              broke = false;
              break;
            }
            continued = false;
            for (const ir::IrStmtPtr& ss : node.step) {
              ExecSyncStmt(design, state, *ss, sub, locals, now, rec_depth, returned, broke,
                           continued);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
          while (!returned && !stop_requested && !runtime_error.has_value()) {
            if (!node.is_do_while) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (returned || broke || stop_requested || runtime_error.has_value()) {
              broke = false;
              break;
            }
            continued = false;
            if (node.is_do_while) {
              const EvalVal c = EvalExpr(design, state, *node.cond, locals, now, rec_depth);
              if (runtime_error.has_value() || !c.logic.IsTrue()) {
                break;
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
          const EvalVal cnt = EvalExpr(design, state, *node.count, locals, now, rec_depth);
          const auto n =
              static_cast<int64_t>(cnt.logic.Resize(64, cnt.logic.IsSigned()).ToU64().value_or(0));
          for (int64_t i = 0; i < n && !returned && !stop_requested && !runtime_error.has_value();
               ++i) {
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (broke || stop_requested || runtime_error.has_value()) {
              broke = false;
              break;
            }
            continued = false;
          }
        } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
          while (!returned && !stop_requested && !runtime_error.has_value()) {
            if (!CheckLoopBudget(sync_loop_iters, stmt.loc)) {
              break;
            }
            ExecSyncStmt(design, state, *node.body, sub, locals, now, rec_depth, returned, broke,
                         continued);
            if (broke || stop_requested || runtime_error.has_value()) {
              broke = false;
              break;
            }
            continued = false;
          }
        } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
          if (node.value != nullptr && !sub.returns_void && sub.return_slot < locals.size()) {
            const EvalVal rv =
                EvalExpr(design, state, *node.value, locals, now, rec_depth, sub.return_width);
            if (sub.return_slot < sub.locals.size() &&
                sub.locals[sub.return_slot].hvl_kind == ir::HvlKind::kString) {
              locals[sub.return_slot] = Logic4::FromU64(64, InternLocalString(rv.str), false);
            } else if (sub.return_is_real) {
              const double dv = EvalValAsDouble(rv);
              locals[sub.return_slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
            } else {
              locals[sub.return_slot] = rv.logic.Resize(sub.return_width, sub.return_signed);
            }
          }
          returned = true;
        } else if constexpr (std::is_same_v<T, ir::BreakIrStmt>) {
          broke = true;
        } else if constexpr (std::is_same_v<T, ir::ContinueIrStmt>) {
          continued = true;
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          // Evaluate nested void-function call inside function.
          if (node.subprogram_id < design.subprograms.size()) {
            const ir::SimSubprogram& nested = design.subprograms[node.subprogram_id];
            if (!CheckRecursionDepth(nested.full_path, stmt.loc)) {
              return;
            }
            struct ScopedNestedCall {
              uint32_t& depth;
              explicit ScopedNestedCall(uint32_t& d) noexcept : depth(d) { ++depth; }
              ~ScopedNestedCall() noexcept { --depth; }
            } nested_guard{sync_call_depth};
            std::vector<Logic4> nlocs;
            nlocs.reserve(nested.locals.size());
            for (const ir::LocalSlotMeta& m : nested.locals) {
              if (m.hvl_kind == ir::HvlKind::kString && !m.init_str.empty()) {
                nlocs.push_back(Logic4::FromU64(64, InternLocalString(m.init_str), false));
              } else {
                nlocs.push_back(m.init_val);
              }
            }
            for (size_t i = 0; i < nested.args.size() && i < node.args.size(); ++i) {
              if (NeedsArgumentValue(nested.args[i].dir, *node.args[i])) {
                const EvalVal av = EvalExpr(design, state, *node.args[i], locals, now,
                                            rec_depth + 1, nested.args[i].width);
                if (runtime_error.has_value() || stop_requested) {
                  return;
                }
                const uint32_t slot = nested.args[i].local_slot;
                if (slot < nested.locals.size() &&
                    nested.locals[slot].hvl_kind == ir::HvlKind::kString) {
                  nlocs[slot] = Logic4::FromU64(64, InternLocalString(av.str), false);
                } else if (slot < nested.locals.size() && nested.args[i].dir != ir::ArgDir::kRef &&
                           nested.locals[slot].hvl_kind == ir::HvlKind::kQueue) {
                  nlocs[slot] = CloneContainerIfNeeded(
                      ir::HvlKind::kQueue, InferReceiverHvlKind(design, *node.args[i]), av.logic,
                      nested.locals[slot].queue_capacity);
                } else if (nested.args[i].is_real) {
                  const double dv = EvalValAsDouble(av);
                  nlocs[slot] = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
                } else {
                  nlocs[slot] = av.logic.Resize(nested.args[i].width, nested.args[i].is_signed);
                }
              }
            }
            const auto nrefs =
                BuildRefBindings(nested, node.arg_lvals, &locals, std::nullopt, design, state, now);
            bool nr = false;
            bool nb = false;
            bool nc = false;
            std::vector<uint32_t> nlocs_shared;
            const auto* saved_nested_metas = current_local_metas_;
            std::vector<Logic4>* saved_nested_caller = caller_locals_for_calls_;
            const std::vector<Logic4>* saved_nested_base = current_locals_base_;
            std::vector<uint32_t>* saved_nested_shared = current_shared_cells_;
            const std::string_view saved_nested_path = current_subprogram_full_path_;
            const auto* saved_nested_refs = active_ref_bindings_;
            current_local_metas_ = &nested.locals;
            caller_locals_for_calls_ = &nlocs;
            current_locals_base_ = &nlocs;
            current_shared_cells_ = &nlocs_shared;
            current_subprogram_full_path_ = nested.full_path;
            active_ref_bindings_ = nrefs.empty() ? nullptr : &nrefs;
            for (const ir::IrStmtPtr& st : nested.body) {
              ExecSyncStmt(design, state, *st, nested, nlocs, now, rec_depth + 1, nr, nb, nc);
              if (nr || runtime_error.has_value() || stop_requested) {
                break;
              }
            }
            if (!nlocs_shared.empty()) {
              nlocs = SnapshotEffectiveLocals(nlocs, nlocs_shared);
            }
            active_ref_bindings_ = saved_nested_refs;
            current_subprogram_full_path_ = saved_nested_path;
            current_shared_cells_ = saved_nested_shared;
            current_locals_base_ = saved_nested_base;
            caller_locals_for_calls_ = saved_nested_caller;
            current_local_metas_ = saved_nested_metas;
            if (!runtime_error.has_value() && mut_state_for_calls_ != nullptr) {
              for (size_t i = 0; i < nested.args.size() && i < node.arg_lvals.size(); ++i) {
                if ((nested.args[i].dir == ir::ArgDir::kOutput ||
                     nested.args[i].dir == ir::ArgDir::kInout) &&
                    node.arg_lvals[i].has_value()) {
                  const uint32_t slot = nested.args[i].local_slot;
                  std::optional<std::string> str_opt;
                  if (slot < nested.locals.size() &&
                      nested.locals[slot].hvl_kind == ir::HvlKind::kString) {
                    str_opt = LookupLocalString(nlocs[slot].ToU64().value_or(0));
                  }
                  CommitBlockingLvalue(design, *mut_state_for_calls_, *node.arg_lvals[i],
                                       nlocs[slot], locals, now, current_proc_,
                                       str_opt.has_value()
                                           ? std::optional<std::string_view>(*str_opt)
                                           : std::nullopt);
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
          stdout_buf += FormatDisplay(design, state, node, locals, now);
          if (node.kind == ir::DisplayKind::kError) {
            ++error_count;
          } else if (node.kind == ir::DisplayKind::kFatal) {
            ++fatal_count;
            stop_requested = true;
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          // IEEE 1800-2023 §13.4.4: `fork..join_none` inside a function spawns background threads.
          std::optional<uint32_t> origin_sub;
          if (!design.subprograms.empty() && &sub >= design.subprograms.data() &&
              &sub < design.subprograms.data() + design.subprograms.size()) {
            origin_sub = static_cast<uint32_t>(&sub - design.subprograms.data());
          }
          const bool parent_reactive =
              (current_proc_.IsValid() && current_proc_.Index() < procs.size())
                  ? procs[current_proc_.Index()].is_reactive
                  : false;
          const ScopeId parent_prog =
              (current_proc_.IsValid() && current_proc_.Index() < procs.size())
                  ? procs[current_proc_.Index()].program_scope
                  : ScopeId::Invalid();
          std::vector<uint32_t> fallback_cells;
          std::vector<uint32_t>& cells =
              (current_shared_cells_ != nullptr) ? *current_shared_cells_ : fallback_cells;
          bool dummy_susp = false;
          SpawnForkChildren(node, current_proc_, locals, cells, origin_sub, current_this_,
                            parent_reactive, parent_prog, dummy_susp);
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          uint32_t h = 0u;
          if (node.event_sig.IsValid()) {
            h = static_cast<uint32_t>(
                state.ReadEffective(node.event_sig).value_or(Logic4::Zero(64)).ToU64().value_or(0));
          } else if (node.local_slot.has_value() && *node.local_slot < locals.size()) {
            h = static_cast<uint32_t>(ReadLocalSlot(*node.local_slot, locals).ToU64().value_or(0));
          } else if (node.event_expr != nullptr) {
            const EvalVal ev_v =
                EvalExpr(design, state, *node.event_expr, locals, now, rec_depth + 1);
            h = static_cast<uint32_t>(ev_v.logic.ToU64().value_or(0));
          }
          if (node.non_blocking) {
            nba_event_triggers.push_back(h);
          } else {
            TriggerEventHandle(h, now);
          }
        } else if constexpr (std::is_same_v<T, ir::FinishIrStmt>) {
          stop_requested = true;
        } else if constexpr (std::is_same_v<T, ir::CastIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            const EvalVal src_v = EvalExpr(design, state, *node.src, locals, now, rec_depth + 1);
            const bool ok = PerformCheckedCast(
                design, *mut_state_for_calls_, node.dest, src_v.logic,
                src_v.is_string ? std::optional<std::string_view>(src_v.str) : std::nullopt, locals,
                now, current_proc_);
            if (!ok) {
              runtime_error =
                  Error::Make(ErrorCode::kRuntime,
                              "$cast failed: incompatible runtime type or enum value", stmt.loc);
              stop_requested = true;
            }
          }
        } else if constexpr (std::is_same_v<T, ir::RandomizeIrStmt>) {
          (void)EvalRandomizeExpr(design, state, node.expr, locals, now, rec_depth + 1);
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrStmt>) {
          ExecCrvModeStmt(design, state, node, locals, now, rec_depth + 1);
        } else if constexpr (std::is_same_v<T, ir::CovDbIrStmt>) {
          ExecCovDbStmt(design, state, node, locals, now, rec_depth + 1);
        } else if constexpr (std::is_same_v<T, ir::AssertControlIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecAssertControlStmt(design, *mut_state_for_calls_, node, locals, now);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlMethodCallIrStmt>) {
          ExecSyncHvlMethodStmt(design, state, node, locals, now, rec_depth);
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            ExecArrayMethodStmt(design, *mut_state_for_calls_, node, locals, now, rec_depth + 1);
          }
        } else if constexpr (std::is_same_v<T, ir::ForceReleaseIrStmt>) {
          if (mut_state_for_calls_ != nullptr) {
            if (node.kind == ir::ForceReleaseIrStmt::Kind::kForce && node.rhs != nullptr) {
              const Status f_st =
                  ApplySvForce(design, *mut_state_for_calls_, node, locals, now, current_proc_);
              (void)f_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kRelease) {
              const Status r_st =
                  ApplySvRelease(design, *mut_state_for_calls_, node, locals, now, current_proc_);
              (void)r_st;
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kAssign && node.rhs != nullptr) {
              ApplyProcAssign(design, *mut_state_for_calls_, node.signal, node.rhs.get(),
                              node.rhs_reads, locals, now, current_proc_);
            } else if (node.kind == ir::ForceReleaseIrStmt::Kind::kDeassign) {
              ApplyProcDeassign(node.signal);
            }
          }
        }
      },
      stmt.node);
}

void Kernel::Impl::WriteLocalLval(const ir::LocalLval& lv, const Logic4& rhs,
                                  std::vector<Logic4>& locals, const ir::SimDesign& design,
                                  const StateBuffer& state, uint64_t now, uint32_t rec_depth) {
  if (lv.slot >= locals.size()) {
    return;
  }
  if (!lv.slice.has_value()) {
    Logic4 v = ResizeForAssign(rhs, lv.width, lv.is_signed);
    if (!lv.four_state) {
      if (!v.IsKnown()) {
        WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, v, now);
      }
      v = v.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      locals[lv.slot] = std::move(v);
      RecordXPropOverlayLocalWrite(lv.slot, lv.width, std::nullopt, 0u);
      return;
    }
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = v;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(v);
    }
  } else {
    int64_t lsb = lv.slice->const_lsb;
    if (lv.slice->lsb_expr != nullptr) {
      const EvalVal iv = EvalExpr(design, state, *lv.slice->lsb_expr, locals, now, rec_depth);
      if (!iv.logic.IsKnown()) {
        if (IsXPropEnabled(current_proc_)) {
          ApplyXPropUnknownLocalSliceWrite(lv, iv.logic, rhs, lv.slice->width, locals);
        }
        return;
      }
      lsb = static_cast<int64_t>(iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
    }
    Logic4 updated = ApplySliceWrite(ReadLocalSlot(lv.slot, locals), rhs, lsb, lv.slice->width);
    if (!lv.four_state) {
      if (!updated.IsKnown()) {
        WarnTwoStateXLoss(design, "local variable", std::nullopt, std::nullopt, updated, now);
      }
      updated = updated.ToTwoState();
    }
    if (xprop_overlay_ != nullptr) {
      locals[lv.slot] = std::move(updated);
      RecordXPropOverlayLocalWrite(lv.slot, lv.width, lsb, lv.slice->width);
      return;
    }
    Logic4& dst = MutLocalSlot(lv.slot, locals);
    dst = updated;
    if (&dst != &locals[lv.slot]) {
      locals[lv.slot] = std::move(updated);
    }
  }
}

Logic4 Kernel::Impl::EvalGateOutput(const ir::SimDesign& design, const StateBuffer& state,
                                    const ir::GateEvalSpec& spec, uint64_t now) {
  const std::vector<Logic4> empty_locals;
  const EvalVal d = EvalExpr(design, state, *spec.data_expr, empty_locals, now, 0);
  const uint32_t w = spec.width;

  if (spec.kind == ir::SimGateKind::kBufif1 || spec.kind == ir::SimGateKind::kBufif0 ||
      spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0) {
    const EvalVal c = EvalExpr(design, state, *spec.ctrl_expr, empty_locals, now, 0);
    const bool inv_d =
        (spec.kind == ir::SimGateKind::kNotif1 || spec.kind == ir::SimGateKind::kNotif0);
    const bool inv_e =
        (spec.kind == ir::SimGateKind::kBufif0 || spec.kind == ir::SimGateKind::kNotif0);
    const bool broadcast_ctrl = (c.logic.Width() == 1u && w > 1u);
    Logic4 out(w, false);
    for (uint32_t b = 0; b < w; ++b) {
      const Bit4 db = (b < d.logic.Width()) ? d.logic.Bit(b) : Bit4::kZero;
      const Bit4 eb =
          broadcast_ctrl ? c.logic.Bit(0) : ((b < c.logic.Width()) ? c.logic.Bit(b) : Bit4::kZero);
      out.SetBit(b, EvalTriBufBit(db, eb, inv_d, inv_e));
    }
    return out;
  }

  if (spec.kind == ir::SimGateKind::kBuf)
    return d.logic.Resize(w, false);
  if (spec.kind == ir::SimGateKind::kNot)
    return d.logic.Resize(w, false).BitNot();

  Logic4 acc = d.logic.Resize(w, false);
  for (const ir::IrExprPtr& ex : spec.extra_inputs) {
    const Logic4 ev = EvalExpr(design, state, *ex, empty_locals, now, 0).logic.Resize(w, false);
    switch (spec.kind) {
      case ir::SimGateKind::kAnd:
      case ir::SimGateKind::kNand:
        acc = acc.BitAnd(ev);
        break;
      case ir::SimGateKind::kOr:
      case ir::SimGateKind::kNor:
        acc = acc.BitOr(ev);
        break;
      case ir::SimGateKind::kXor:
      case ir::SimGateKind::kXnor:
        acc = acc.BitXor(ev);
        break;
      default:
        break;
    }
  }
  if (spec.kind == ir::SimGateKind::kNand || spec.kind == ir::SimGateKind::kNor ||
      spec.kind == ir::SimGateKind::kXnor) {
    acc = acc.BitNot();
  }
  return acc;
}

void Kernel::Impl::EvalCombinationalIntoLog(const ir::SimDesign& design, const StateBuffer& state,
                                            const ir::SimProcess& proc, uint64_t now,
                                            SimWriteLog& log) {
  const std::vector<Logic4> empty_locals;
  if (proc.kind == ir::SimProcessKind::kGatePrimitive && proc.gate_spec.has_value()) {
    const ir::GateEvalSpec& spec = *proc.gate_spec;
    Logic4 val = EvalGateOutput(design, state, spec, now);
    if (spec.net_target.has_value()) {
      log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = spec.net_target->net,
          .driver = spec.net_target->driver,
          .value = std::move(val),
      });
    } else if (spec.direct_target.has_value()) {
      if (const auto* sl = std::get_if<ir::SignalLval>(&spec.direct_target->target);
          sl != nullptr) {
        std::optional<int64_t> slice_lsb;
        uint32_t slice_w = 0;
        if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
          slice_lsb = sl->slice->const_lsb;
          slice_w = sl->slice->width;
        }
        log.direct_writes.push_back(SimWriteLog::DirectWrite{
            .proc = proc.id,
            .sig = sl->signal,
            .slice_lsb = slice_lsb,
            .slice_width = slice_w,
            .value = std::move(val),
        });
      }
    }
    return;
  }

  if (proc.kind == ir::SimProcessKind::kContinuousAssign) {
    if (owner_kernel_ != nullptr && owner_kernel_->code_cov_ != nullptr) {
      owner_kernel_->code_cov_->RecordLineHit(proc.scope, proc.loc);
    }
    if (proc.cont_net_target.has_value() && proc.cont_rhs != nullptr) {
      EvalVal rv = EvalExpr(design, state, *proc.cont_rhs, empty_locals, now, 0,
                            proc.cont_net_target->width);
      const ir::SimNet& target_net = design.nets[proc.cont_net_target->net.Index()];
      if (target_net.is_real && !rv.is_real) {
        const double dv = EvalValAsDouble(rv);
        rv.logic = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
      }
      log.net_writes.push_back(SimWriteLog::NetDriverWrite{
          .proc = proc.id,
          .net = proc.cont_net_target->net,
          .driver = proc.cont_net_target->driver,
          .value = std::move(rv.logic),
      });
    } else if (proc.body != nullptr) {
      if (const auto* asgn = std::get_if<ir::AssignIrStmt>(&proc.body->node); asgn != nullptr) {
        EvalVal rv = EvalExpr(design, state, *asgn->rhs, empty_locals, now, 0, asgn->lhs.width);
        CoerceAssignRhs(design, asgn->lhs, rv);
        if (const auto* sl = std::get_if<ir::SignalLval>(&asgn->lhs.target); sl != nullptr) {
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          if (sl->slice.has_value()) {
            int64_t lsb = sl->slice->const_lsb;
            if (sl->slice->lsb_expr != nullptr) {
              const EvalVal iv =
                  EvalExpr(design, state, *sl->slice->lsb_expr, empty_locals, now, 0);
              if (!iv.logic.IsKnown()) {
                return;
              }
              lsb = static_cast<int64_t>(
                  iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
            }
            slice_lsb = lsb;
            slice_w = sl->slice->width;
          }
          log.direct_writes.push_back(SimWriteLog::DirectWrite{
              .proc = proc.id,
              .sig = sl->signal,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = std::move(rv.logic),
          });
        } else if (const auto* al = std::get_if<ir::ArrayLval>(&asgn->lhs.target); al != nullptr) {
          const ir::SimArray& arr = design.arrays[al->array.Index()];
          const auto lin =
              EvalArrayLinearIndex(design, state, arr, al->indices, empty_locals, now, 0);
          if (lin.has_value()) {
            std::optional<int64_t> slice_lsb;
            uint32_t slice_w = 0;
            if (al->slice.has_value()) {
              int64_t lsb = al->slice->const_lsb;
              if (al->slice->lsb_expr != nullptr) {
                const EvalVal iv =
                    EvalExpr(design, state, *al->slice->lsb_expr, empty_locals, now, 0);
                if (!iv.logic.IsKnown()) {
                  return;
                }
                lsb = static_cast<int64_t>(
                    iv.logic.Resize(64, iv.logic.IsSigned()).ToU64().value_or(0));
              }
              slice_lsb = lsb;
              slice_w = al->slice->width;
            }
            log.array_writes.push_back(SimWriteLog::ArrayWrite{
                .proc = proc.id,
                .arr = al->array,
                .linear_idx = *lin,
                .slice_lsb = slice_lsb,
                .slice_width = slice_w,
                .value = std::move(rv.logic),
            });
          }
        }
      }
    }
  }
}

namespace {

// IEEE 1800-2023 §21.2.1.7. The low byte is the last character. A null byte
// occupies a space, except that an explicit field width strips leading nulls.
std::string FormatPackedString(const Logic4& value, bool trim) {
  const auto words = value.ValWords();
  const auto unknown = value.XzWords();
  const size_t bytes = (static_cast<size_t>(value.Width()) + 7u) / 8u;
  std::string text;
  text.reserve(bytes);
  for (size_t i = bytes; i != 0; --i) {
    const size_t byte = i - 1u;
    const size_t word = byte / 4u;
    const uint32_t known_bits = words[word] & ~unknown[word];
    const auto ch = static_cast<char>((known_bits >> (8u * (byte % 4u))) & 0xffu);
    if (ch == 0 && trim && text.empty()) {
      continue;
    }
    text.push_back(ch == 0 ? ' ' : ch);
  }
  return text;
}

}  // namespace

std::string Kernel::Impl::FormatDisplayArgs(const ir::SimDesign& design, const StateBuffer& state,
                                            const std::vector<ir::IrExprPtr>& args,
                                            const std::vector<Logic4>& locals, uint64_t now) {
  std::string out;
  size_t i = 0;
  while (i < args.size()) {
    const EvalVal v = EvalExpr(design, state, *args[i], locals, now, 0);
    ++i;
    if (!v.is_string) {
      out += FormatDecimal(v.logic, false);
      continue;
    }
    const std::string_view fmt_str = v.str;
    size_t p = 0;
    while (p < fmt_str.size()) {
      if (fmt_str[p] != '%') {
        out.push_back(fmt_str[p++]);
        continue;
      }
      ++p;
      if (p < fmt_str.size() && fmt_str[p] == '%') {
        out.push_back('%');
        ++p;
        continue;
      }
      bool has_width = false;
      bool leading_zero = false;
      uint32_t field_width = 0;
      bool has_prec = false;
      uint32_t prec = 6u;
      if (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
        has_width = true;
        leading_zero = (fmt_str[p] == '0');
        while (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
          const auto d = static_cast<uint32_t>(fmt_str[p] - '0');
          if (field_width < 1024u) {
            field_width = field_width * 10u + d;
          }
          ++p;
        }
      }
      if (p < fmt_str.size() && fmt_str[p] == '.') {
        has_prec = true;
        prec = 0u;
        ++p;
        while (p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0) {
          const auto d = static_cast<uint32_t>(fmt_str[p] - '0');
          if (prec < 64u) {
            prec = prec * 10u + d;
          }
          ++p;
        }
      }
      const bool zero_width = has_width && (field_width == 0u);
      auto apply_pad = [&](std::string s, bool is_decimal) -> std::string {
        if (!has_width || field_width == 0u || s.size() >= field_width) {
          return s;
        }
        const size_t pad_len = field_width - s.size();
        const char pad_ch = leading_zero ? '0' : (is_decimal ? ' ' : '0');
        if (pad_ch == '0' && !s.empty() && s[0] == '-') {
          return "-" + std::string(pad_len, '0') + s.substr(1);
        }
        return std::string(pad_len, pad_ch) + s;
      };
      if (p >= fmt_str.size()) {
        break;
      }
      const auto spec = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt_str[p++])));
      if (spec == 'm') {
        // IEEE 1800-2023 §21.2.1.6: `%m` displays hierarchical scope name without an argument.
        if (!current_subprogram_full_path_.empty()) {
          out += current_subprogram_full_path_;
        } else if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size() &&
                   design.processes[current_proc_.Index()].scope.Index() < design.scopes.size()) {
          out += design.scopes[design.processes[current_proc_.Index()].scope.Index()].full_path;
        } else if (!design.scopes.empty()) {
          out += design.scopes[0].full_path;
        }
        continue;
      }
      if (i >= args.size()) {
        break;
      }
      const auto& source = *args[i++];
      const EvalVal arg = EvalExpr(design, state, source, locals, now, 0);
      switch (spec) {
        case 'd':
          if (arg.is_real) {
            // §6.12.1 rounds ties away from zero. Integer zero has no sign.
            // Format directly to avoid narrowing a large real to a host integer.
            const double rounded = std::round(arg.real_val);
            out += apply_pad(rounded == 0.0 ? "0" : fmt::format("{:.0f}", rounded), true);
          } else {
            out += apply_pad(FormatDecimal(arg.logic, zero_width), true);
          }
          break;
        case 'h':
        case 'x':
          out += apply_pad(FormatHex(arg.logic, has_width), false);
          break;
        case 'b':
          out += apply_pad(FormatBinary(arg.logic, has_width), false);
          break;
        case 't': {
          if (arg.is_real) {
            out += FormatRealDisplay(arg.real_val, 'g', has_width, field_width, has_prec, prec);
          } else {
            const uint64_t tv = arg.logic.ToU64().value_or(now);
            out += fmt::format("{}", tv);
          }
          break;
        }
        case 'f':
        case 'e':
        case 'g':
          out +=
              FormatRealDisplay(EvalValAsDouble(arg), spec, has_width, field_width, has_prec, prec);
          break;
        case 's': {
          const auto text = arg.is_string ? arg.str : FormatPackedString(arg.logic, has_width);
          if (field_width > text.size()) {
            out.append(field_width - text.size(), ' ');
          }
          out += text;
          break;
        }
        case 'p': {
          const auto& layout = source.tagged_print;
          if (!layout) {
            out += FormatDecimal(arg.logic, zero_width);
            break;
          }
          const auto tag =
              ExtractSlice(arg.logic, layout->tag_lsb, layout->tag_width, false).ToU64();
          if (!tag || *tag >= layout->members.size()) {
            out.push_back('x');
            break;
          }
          const auto& field = layout->members[*tag];
          out += "'{" + field.name;
          if (field.width != 0u) {
            const auto payload =
                ExtractSlice(arg.logic, field.lsb_offset, field.width, field.is_signed);
            out.push_back(':');
            out += FormatDecimal(payload, true);
          }
          out.push_back('}');
          break;
        }
        case 'c':
          out.push_back(static_cast<char>(arg.logic.ToU64().value_or(0) & 0xFFu));
          break;
        default:
          out += FormatDecimal(arg.logic, zero_width);
          break;
      }
    }
  }
  return out;
}

std::string Kernel::Impl::FormatDisplay(const ir::SimDesign& design, const StateBuffer& state,
                                        const ir::DisplayIrStmt& ds,
                                        const std::vector<Logic4>& locals, uint64_t now) {
  std::string out = FormatDisplayArgs(design, state, ds.args, locals, now);
  if (ds.kind != ir::DisplayKind::kWrite) {
    out.push_back('\n');
  }
  return out;
}

Status Kernel::Impl::ExecReadMem(const ir::SimDesign& design, StateBuffer& state,
                                 const ir::ReadMemIrStmt& rm, const std::vector<Logic4>& locals,
                                 uint64_t now, const std::filesystem::path& work_dir) {
  if (!owner_kernel_->options_.allow_sv_file_io) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, rm.is_hex ? "Simulator file I/O disabled for $readmemh"
                                              : "Simulator file I/O disabled for $readmemb"));
  }
  const EvalVal fn = EvalExpr(design, state, *rm.filename_expr, locals, now, 0);
  std::filesystem::path fpath(fn.str);
  if (fpath.is_relative()) {
    fpath = work_dir / fpath;
  }
  std::ifstream in(fpath, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("failed to open $readmem file '{}'", fpath.string())));
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string content = ss.str();

  // Tokenize memory file stripping `//` and `/* ... */` comments.
  std::vector<std::string> tokens;
  size_t pos = 0;
  while (pos < content.size()) {
    if (std::isspace(static_cast<unsigned char>(content[pos])) != 0) {
      ++pos;
      continue;
    }
    if (content[pos] == '/' && pos + 1 < content.size() && content[pos + 1] == '/') {
      while (pos < content.size() && content[pos] != '\n')
        ++pos;
      continue;
    }
    if (content[pos] == '/' && pos + 1 < content.size() && content[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < content.size() && (content[pos] != '*' || content[pos + 1] != '/'))
        ++pos;
      pos = (pos + 1 < content.size()) ? (pos + 2) : content.size();
      continue;
    }
    const size_t start = pos;
    while (pos < content.size() && std::isspace(static_cast<unsigned char>(content[pos])) == 0) {
      ++pos;
    }
    tokens.push_back(content.substr(start, pos - start));
  }

  const ir::SimArray& arr = design.arrays[rm.array.Index()];
  if (arr.dims.size() > 1u) {
    // Row-major load across flattened multi-dimensional unpacked array.
    uint32_t lin = 0;
    for (const std::string& tok : tokens) {
      if (tok.empty())
        continue;
      if (tok[0] == '@') {
        lin = static_cast<uint32_t>(std::strtoull(tok.c_str() + 1, nullptr, 16));
        continue;
      }
      if (lin < arr.total_elems) {
        const std::string lit = fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
        if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
          const auto wr = state.WriteArrayElem(rm.array, lin, *lv);
          (void)wr;
        }
        ++lin;
      }
    }
    return OkStatus();
  }

  // 1D unpacked array (IEEE 1800-2023 §21.4): default address sweep goes from
  // min(left, right) to max(left, right) incrementing by +1; only explicit
  // `start_addr > finish_addr` steps downward (-1).
  const ir::ArrayDimInfo& dim = arr.dims[0];
  int64_t start_addr = std::min(dim.left, dim.right);
  int64_t finish_addr = std::max(dim.left, dim.right);
  if (rm.start_expr != nullptr) {
    const EvalVal sv = EvalExpr(design, state, *rm.start_expr, locals, now, 0);
    start_addr = static_cast<int64_t>(sv.logic.Resize(64, sv.logic.IsSigned()).ToU64().value_or(0));
  }
  if (rm.finish_expr != nullptr) {
    const EvalVal fv = EvalExpr(design, state, *rm.finish_expr, locals, now, 0);
    finish_addr =
        static_cast<int64_t>(fv.logic.Resize(64, fv.logic.IsSigned()).ToU64().value_or(0));
  }
  const int64_t step = (start_addr <= finish_addr) ? 1 : -1;
  int64_t cur_addr = start_addr;

  for (const std::string& tok : tokens) {
    if (tok.empty())
      continue;
    if (tok[0] == '@') {
      cur_addr = static_cast<int64_t>(std::strtoull(tok.c_str() + 1, nullptr, 16));
      continue;
    }
    if ((step > 0 && cur_addr > finish_addr) || (step < 0 && cur_addr < finish_addr)) {
      break;
    }
    if (const auto norm = arr.NormalizeIndex(0, cur_addr); norm.has_value()) {
      const std::string lit = fmt::format("{}'{}{}", arr.elem_width, rm.is_hex ? 'h' : 'b', tok);
      if (auto lv = Logic4::ParseSvLiteral(lit); lv.has_value()) {
        const auto wr = state.WriteArrayElem(rm.array, *norm, *lv);
        (void)wr;
      }
    }
    cur_addr += step;
  }
  return OkStatus();
}

}  // namespace svpp::sim
