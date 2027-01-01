// =============================================================================
// libs/svpp_sim/src/kernel_dump_tr.cpp — $dump* Control & Transaction Streams
// =============================================================================

/// @file kernel_dump_tr.cpp
/// @brief IEEE 1800-2023 §21.7 `$dump*` waveform control and structured transaction stream APIs.

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim {

uint64_t Kernel::Impl::BeginTransactionImpl(
    uint64_t now, std::string stream, std::string label, uint64_t parent_id,
    std::vector<std::pair<std::string, std::string>> attrs) {
  const uint64_t id = next_tr_id++;
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnTransactionEvent(TransactionEvent{
        .id = id,
        .is_begin = true,
        .time = now,
        .stream = std::move(stream),
        .label = std::move(label),
        .status = "active",
        .parent_id = parent_id,
        .attributes = std::move(attrs),
    });
  }
  return id;
}

void Kernel::Impl::EndTransactionImpl(uint64_t now, uint64_t tr_id, std::string status) {
  if (owner_kernel_ != nullptr && owner_kernel_->hook_ != nullptr) {
    owner_kernel_->hook_->OnTransactionEvent(TransactionEvent{
        .id = tr_id,
        .is_begin = false,
        .time = now,
        .status = std::move(status),
    });
  }
}

uint64_t Kernel::BeginTransaction(std::string stream, std::string label, uint64_t parent_id,
                                  std::vector<std::pair<std::string, std::string>> attributes) {
  return impl_->BeginTransactionImpl(now_, std::move(stream), std::move(label), parent_id,
                                     std::move(attributes));
}

void Kernel::EndTransaction(uint64_t tr_id, std::string status) {
  impl_->EndTransactionImpl(now_, tr_id, std::move(status));
}

bool Kernel::DumpHitLimit() const noexcept {
  return impl_->vcd.HitDumpLimit();
}

uint64_t Kernel::DumpBytesWritten() const noexcept {
  return impl_->vcd.BytesWritten();
}

void Kernel::Impl::ExecDumpControlStmt(const ir::SimDesign& design, const StateBuffer& state,
                                       const ir::DumpControlIrStmt& stmt,
                                       const std::vector<Logic4>& locals, uint64_t now) {
  if (owner_kernel_ == nullptr) {
    return;
  }
  DumpControlEvent ev;
  ev.time = now;
  switch (stmt.kind) {
    case ir::DumpControlIrStmt::Kind::kDumpFile: {
      ev.kind = DumpControlEvent::Kind::kDumpFile;
      if (stmt.path_or_stream_expr != nullptr) {
        const EvalVal pv = EvalExpr(design, state, *stmt.path_or_stream_expr, locals, now, 0);
        std::filesystem::path p(pv.str);
        if (p.is_relative() && !active_work_dir.empty() && !p.empty()) {
          p = active_work_dir / p;
        }
        // Convert proprietary waveform container extension fallback cleanly to standard VCD.
        if (p.extension() == ".fsdb" || p.extension() == ".FSDB") {
          p.replace_extension(".vcd");
        }
        pending_dumpfile_path = p;
        ev.path = p.string();
      }
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    }
    case ir::DumpControlIrStmt::Kind::kDumpVars: {
      ev.kind = DumpControlEvent::Kind::kDumpVars;
      uint32_t level = 0;
      if (stmt.level_or_limit_or_id_expr != nullptr) {
        const EvalVal lv = EvalExpr(design, state, *stmt.level_or_limit_or_id_expr, locals, now, 0);
        level = static_cast<uint32_t>(lv.logic.ToU64().value_or(0));
      }
      ev.level = level;
      ev.targets = stmt.target_paths;
      if (stmt.target_paths.empty()) {
        dump_rules.push_back(VcdDumpRule{.depth = level, .target = {}});
      } else {
        for (const std::string& t : stmt.target_paths) {
          dump_rules.push_back(VcdDumpRule{.depth = level, .target = t});
        }
      }
      dump_rules_configured = true;
      if (!pending_dumpfile_path.empty() && (!vcd.IsOpen() || now == 0u) &&
          owner_kernel_->options_.allow_sv_file_io && pending_dumpfile_path.extension() != ".fst") {
        if (const Status st = vcd.Open(pending_dumpfile_path, design, dump_rules,
                                       owner_kernel_->options_.wave_max_array_elems);
            st.has_value()) {
          if (pending_dump_limit_bytes > 0u) {
            vcd.SetDumpLimitBytes(pending_dump_limit_bytes);
          }
          std::vector<Logic4> init_vals;
          init_vals.reserve(design.signals.size());
          for (size_t i = 0; i < design.signals.size(); ++i) {
            init_vals.push_back(
                state.ReadEffective(SignalId(static_cast<uint32_t>(i))).value_or(Logic4::AllX(1)));
          }
          vcd.WriteInitial(now, init_vals);
          vcd.WriteInitialArrays(design, state);
        }
      }
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    }
    case ir::DumpControlIrStmt::Kind::kDumpOff:
      ev.kind = DumpControlEvent::Kind::kDumpOff;
      vcd.SetDumpEnabled(false, now, &state);
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    case ir::DumpControlIrStmt::Kind::kDumpOn:
      ev.kind = DumpControlEvent::Kind::kDumpOn;
      vcd.SetDumpEnabled(true, now, &state);
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    case ir::DumpControlIrStmt::Kind::kDumpLimit: {
      ev.kind = DumpControlEvent::Kind::kDumpLimit;
      uint64_t limit = 0;
      if (stmt.level_or_limit_or_id_expr != nullptr) {
        const EvalVal lv = EvalExpr(design, state, *stmt.level_or_limit_or_id_expr, locals, now, 0);
        limit = lv.logic.ToU64().value_or(0);
      }
      pending_dump_limit_bytes = limit;
      vcd.SetDumpLimitBytes(limit);
      ev.limit_bytes = limit;
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    }
    case ir::DumpControlIrStmt::Kind::kDumpFlush:
      ev.kind = DumpControlEvent::Kind::kDumpFlush;
      vcd.Flush();
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    case ir::DumpControlIrStmt::Kind::kDumpAll:
      ev.kind = DumpControlEvent::Kind::kDumpAll;
      vcd.DumpAll(now, state);
      if (owner_kernel_->hook_ != nullptr) {
        owner_kernel_->hook_->OnDumpControl(ev);
      }
      return;
    case ir::DumpControlIrStmt::Kind::kTrBegin: {
      std::string stream = "default";
      std::string label = "tx";
      if (stmt.path_or_stream_expr != nullptr) {
        stream = EvalExpr(design, state, *stmt.path_or_stream_expr, locals, now, 0).str;
      }
      if (stmt.label_or_status_expr != nullptr) {
        label = EvalExpr(design, state, *stmt.label_or_status_expr, locals, now, 0).str;
      }
      (void)BeginTransactionImpl(now, std::move(stream), std::move(label), 0, {});
      return;
    }
    case ir::DumpControlIrStmt::Kind::kTrEnd: {
      uint64_t tr_id = 0;
      std::string status = "ok";
      if (stmt.level_or_limit_or_id_expr != nullptr) {
        tr_id = EvalExpr(design, state, *stmt.level_or_limit_or_id_expr, locals, now, 0)
                    .logic.ToU64()
                    .value_or(0);
      }
      if (stmt.label_or_status_expr != nullptr) {
        status = EvalExpr(design, state, *stmt.label_or_status_expr, locals, now, 0).str;
      }
      EndTransactionImpl(now, tr_id, std::move(status));
      return;
    }
  }
}

Kernel::Impl::EvalVal Kernel::Impl::EvalTrBeginSysFunc(const ir::SimDesign& design,
                                                       const StateBuffer& state,
                                                       const ir::SysFuncIrExpr& node,
                                                       const std::vector<Logic4>& locals,
                                                       uint64_t now, uint32_t rec_depth) {
  std::string stream = "default";
  std::string label = "tx";
  uint64_t parent_id = 0;
  if (!node.args.empty() && node.args[0] != nullptr) {
    stream = EvalExpr(design, state, *node.args[0], locals, now, rec_depth + 1).str;
  }
  if (node.args.size() >= 2u && node.args[1] != nullptr) {
    label = EvalExpr(design, state, *node.args[1], locals, now, rec_depth + 1).str;
  }
  if (node.args.size() >= 3u && node.args[2] != nullptr) {
    parent_id = EvalExpr(design, state, *node.args[2], locals, now, rec_depth + 1)
                    .logic.ToU64()
                    .value_or(0);
  }
  const uint64_t id = BeginTransactionImpl(now, std::move(stream), std::move(label), parent_id, {});
  return EvalVal{.is_string = false, .logic = Logic4::FromU64(64, id, false)};
}

}  // namespace svpp::sim
