#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {
namespace {

// §11.3.6 excludes assignments in all nested expressions of an event control
// or procedural continuous assignment, including indices in the target.
struct ForbidAssignmentExpr {
  LocalFrameBuilder* frame;
  bool previous;

  explicit ForbidAssignmentExpr(LocalFrameBuilder* fb)
      : frame(fb), previous(fb && std::exchange(fb->assignment_forbidden, true)) {}
  ~ForbidAssignmentExpr() {
    if (frame) {
      frame->assignment_forbidden = previous;
    }
  }
};

}  // namespace

Result<ir::IrStmtPtr> Lowerer::LowerStmt(const lang::Stmt& stmt, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb, const std::string& pkg_ctx) {
  return std::visit(
      [&](const auto& node) -> Result<ir::IrStmtPtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::EmptyStmt>) {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          ir::BlockIrStmt blk;
          blk.label = node.label;
          // Save/restore local scope name shadows & block-local typedefs on block exit.
          auto saved_slots =
              (fb != nullptr) ? fb->slot_by_name : std::unordered_map<std::string, uint32_t>{};
          auto saved_types = (fb != nullptr)
                                 ? fb->type_by_name
                                 : std::unordered_map<std::string, lang::ResolvedType>{};
          auto saved_statics =
              (fb != nullptr) ? fb->static_signals : std::unordered_map<std::string, SignalId>{};
          auto saved_static_types = (fb != nullptr)
                                        ? fb->static_types
                                        : std::unordered_map<std::string, lang::ResolvedType>{};
          auto saved_arrays = fb ? fb->static_arrays : std::unordered_map<std::string, ArrayId>{};
          auto saved_typedefs = block_typedefs_;
          for (const auto& td : node.local_typedefs) {
            if (td != nullptr && !td->name.empty()) {
              auto type = ResolveDataTypeFull(td->type, sidx);
              SVPP_RETURN_IF_ERROR(CheckLocalEnum(td->type, type, nullptr, sidx, fb));
              block_typedefs_.insert_or_assign(td->name, std::move(type));
            }
          }
          if (fb != nullptr) {
            for (const lang::VarDecl& lv : node.local_vars) {
              const lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, sidx);
              fb->static_arrays.erase(lv.name);
              if (sidx && !lv.unpacked_dims.empty() && !lrt.struct_fields.empty() &&
                  !lv.is_automatic && !fb->subprogram) {
                SVPP_ASSIGN_OR_RETURN(bool bound, BindBlockArray(lv, lrt, *sidx, *fb, blk));
                if (bound) {
                  continue;
                }
              }
              if (lv.unpacked_dims.empty()) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
              if (lv.is_static && lv.unpacked_dims.empty() &&
                  ClassifyHvlKind(lrt, {}, sidx) == ir::HvlKind::kNone) {
                const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
                Logic4 init_val = ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name);
                if (lv.init != nullptr) {
                  if (lrt.kind == lang::BaseTypeKind::kReal) {
                    if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&lv.init->node);
                        rl != nullptr) {
                      init_val = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
                    }
                  } else if (auto cv = EvalStaticLogic(*lv.init, sidx.value_or(0));
                             cv.has_value()) {
                    init_val = cv->Resize(lrt.width, lrt.is_signed);
                    if (!lrt.four_state) {
                      init_val = init_val.ToTwoState();
                    }
                  }
                }
                const ScopeId owner_scope = sidx.has_value() ? scopes_[*sidx].scope_id : ScopeId(0);
                const std::string spath =
                    fmt::format("__blk_static_{}_{}", design_.signals.size(), lv.name);
                design_.signals.push_back(ir::SimSignal{
                    .id = ssid,
                    .scope = owner_scope,
                    .name = spath,
                    .full_path = spath,
                    .width = lrt.width,
                    .msb = lrt.msb,
                    .lsb = lrt.lsb,
                    .is_signed = lrt.is_signed,
                    .four_state = lrt.four_state,
                    .net_kind = NetKind::kVar,
                    .enum_id = RegisterEnumType(lrt),
                    .is_port = false,
                    .is_inout = false,
                    .init_val = std::move(init_val),
                    .backing_net = NetId::Invalid(),
                    .loc = lv.loc,
                    .is_real = (lrt.kind == lang::BaseTypeKind::kReal),
                });
                fb->slot_by_name.erase(lv.name);
                fb->type_by_name.erase(lv.name);
                fb->static_signals.insert_or_assign(lv.name, ssid);
                fb->static_types.insert_or_assign(lv.name, lrt);
                if (lv.init && std::holds_alternative<lang::StreamExpr>(lv.init->node)) {
                  SVPP_RETURN_IF_ERROR(LowerStaticStreamInit(lv, lrt, ssid, sidx, *fb, pkg_ctx));
                }
                continue;
              }
              const uint32_t slot = AddLocalSlot(
                  *fb, lv.name, lrt, ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name),
                  *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, sidx), sidx);
              (*fb->slots)[slot].hvl_elem_kind =
                  LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx);
              (*fb->slots)[slot].elem_queue_capacity =
                  InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx);
              if (lv.is_automatic || (fb->subprogram != nullptr && !lv.is_static)) {
                blk.auto_local_slots.push_back(slot);
              }
              const ir::LocalSlotMeta& lmeta = (*fb->slots)[slot];
              if (lv.init != nullptr) {
                ir::IrLvalue init_lhs{
                    .target = ir::LocalLval{.slot = slot,
                                            .width = lmeta.width,
                                            .is_signed = lmeta.is_signed,
                                            .four_state = lmeta.four_state,
                                            .slice = std::nullopt},
                    .width = lmeta.width,
                    .is_signed = lmeta.is_signed,
                    .four_state = lmeta.four_state,
                    .is_real = lmeta.is_real,
                    .hvl_kind = lmeta.hvl_kind,
                    .class_id = lmeta.class_id,
                    .enum_id = lmeta.enum_id,
                };
                ir::IrExprPtr init_e;
                if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node); ne != nullptr) {
                  SVPP_ASSIGN_OR_RETURN(
                      init_e, LowerNewExpr(*ne, init_lhs, *lv.init, sidx, fb, pkg_ctx, lv.loc));
                } else if (IsCollectionLiteral(*lv.init, init_lhs.hvl_kind)) {
                  SVPP_ASSIGN_OR_RETURN(init_e, LowerCollectionLiteral(*lv.init, init_lhs, sidx, fb,
                                                                       pkg_ctx, lv.loc));
                } else {
                  SVPP_ASSIGN_OR_RETURN(init_e, LowerExpr(*lv.init, sidx, fb, &lrt, pkg_ctx));
                }
                SVPP_RETURN_IF_ERROR(CheckStreamAssignment(init_lhs, *init_e));
                blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::AssignIrStmt{.non_blocking = false,
                                             .lhs = std::move(init_lhs),
                                             .rhs = std::move(init_e),
                                             .intra_delay = nullptr},
                    .loc = lv.loc,
                }));
              }
            }
          }
          for (const lang::StmtPtr& s : node.stmts) {
            auto ir_s = LowerStmt(*s, sidx, fb, pkg_ctx);
            if (!ir_s.has_value()) {
              if (!Recovering()) {
                return std::unexpected(std::move(ir_s).error());
              }
              RecordLowerError(ir_s.error());
              continue;
            }
            blk.stmts.push_back(std::move(*ir_s));
          }
          if (fb != nullptr) {
            fb->slot_by_name = std::move(saved_slots);
            fb->type_by_name = std::move(saved_types);
            fb->static_signals = std::move(saved_statics);
            fb->static_types = std::move(saved_static_types);
            fb->static_arrays = std::move(saved_arrays);
          }
          block_typedefs_ = std::move(saved_typedefs);
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          SVPP_RETURN_IF_ERROR(ValidateVifAssignment(*node.lhs, *node.rhs, sidx, fb, stmt.loc));
          if (!node.compound_op && !node.intra_cycle_delay) {
            if (auto pair = TryLowerArrayPair(*node.lhs, *node.rhs, true, sidx, fb, pkg_ctx)) {
              SVPP_ASSIGN_OR_RETURN(auto arrays, std::move(*pair));
              ir::IrExprPtr delay;
              if (node.intra_delay) {
                SVPP_ASSIGN_OR_RETURN(delay,
                                      LowerExpr(*node.intra_delay, sidx, fb, nullptr, pkg_ctx));
              }
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node =
                      ir::AssignIrStmt{.non_blocking = node.kind == lang::AssignKind::kNonBlocking,
                                       .lhs = std::move(arrays.target),
                                       .rhs = std::move(arrays.right),
                                       .intra_delay = std::move(delay)},
                  .loc = stmt.loc});
            }
          }
          const lang::ResolvedType* hint = InferLhsStructType(*node.lhs, sidx, fb);
          SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
          SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lhs, node.lhs->loc));
          // Resolve the target before handling whole-array patterns so a local
          // variable shadowing a module-level array keeps its own type and scope.
          if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&node.rhs->node);
              pat != nullptr && sidx.has_value()) {
            if (const auto* arr = std::get_if<ir::ArrayLval>(&lhs.target);
                arr && arr->indices.empty() && !arr->slice) {
              SVPP_ASSIGN_OR_RETURN(
                  auto blk, LowerFixedArrayPattern(arr->array, *pat, *sidx, fb, pkg_ctx,
                                                   node.kind == lang::AssignKind::kNonBlocking,
                                                   node.rhs->loc));
              return std::make_unique<ir::IrStmt>(
                  ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
            }
          }
          SVPP_RETURN_IF_ERROR(
              CheckEnumAssignment(lhs, *node.rhs, node.compound_op.has_value(), sidx, fb));
          // Special case: `lhs = new(...)`, `lhs = new[n]`, or `q = '{1, 2, 3}`!
          ir::IrExprPtr rhs;
          if (const auto* ne = std::get_if<lang::NewExpr>(&node.rhs->node); ne != nullptr) {
            SVPP_ASSIGN_OR_RETURN(
                rhs, LowerNewExpr(*ne, lhs, *node.lhs, sidx, fb, pkg_ctx, node.rhs->loc));
          } else if (IsCollectionLiteral(*node.rhs, lhs.hvl_kind)) {
            SVPP_ASSIGN_OR_RETURN(
                rhs, LowerCollectionLiteral(*node.rhs, lhs, sidx, fb, pkg_ctx, node.rhs->loc));
          } else {
            SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*node.rhs, sidx, fb, hint, pkg_ctx));
          }
          SVPP_RETURN_IF_ERROR(CheckStreamAssignment(lhs, *rhs));
          if (node.compound_op.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lhs_read,
                                  LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
            rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::BinaryIrExpr{.op = ConvertBinaryOp(*node.compound_op),
                                         .lhs = std::move(lhs_read),
                                         .rhs = std::move(rhs)},
                .loc = stmt.loc,
            });
          }
          ir::IrExprPtr intra_d;
          if (node.intra_delay != nullptr) {
            SVPP_ASSIGN_OR_RETURN(intra_d,
                                  LowerExpr(*node.intra_delay, sidx, fb, nullptr, pkg_ctx));
          }
          ir::IrExprPtr intra_cyc;
          SignalId intra_clk = SignalId::Invalid();
          ir::IrEdge intra_edge = ir::IrEdge::kPosedge;
          if (node.intra_cycle_delay != nullptr) {
            SVPP_ASSIGN_OR_RETURN(intra_cyc,
                                  LowerExpr(*node.intra_cycle_delay, sidx, fb, nullptr, pkg_ctx));
            if (const auto drv_clk = ResolveClockingDriveClock(*node.lhs, sidx);
                drv_clk.has_value()) {
              intra_clk = drv_clk->first;
              intra_edge = drv_clk->second;
            } else {
              std::tie(intra_clk, intra_edge) = ResolveCycleDelayClock(sidx);
            }
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node =
                  ir::AssignIrStmt{.non_blocking = (node.kind == lang::AssignKind::kNonBlocking),
                                   .lhs = std::move(lhs),
                                   .rhs = std::move(rhs),
                                   .intra_delay = std::move(intra_d),
                                   .intra_cycle_delay = std::move(intra_cyc),
                                   .intra_cycle_clk = intra_clk,
                                   .intra_cycle_edge = intra_edge},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
          return LowerForceReleaseStmt(node, stmt.loc, sidx, fb, pkg_ctx);
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          return LowerExprAsStmt(*node.expr, sidx, fb, pkg_ctx);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          if (auto exp = TryLowerExpectStmt(node, sidx, fb, pkg_ctx, stmt.loc); exp.has_value()) {
            return std::move(*exp);
          }
          return LowerMatchesIfStmt(node, sidx, fb, pkg_ctx, stmt.loc);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          if (node.kind == lang::CaseKind::kCaseMatches) {
            return LowerMatchesCaseStmt(node, sidx, fb, pkg_ctx, stmt.loc);
          }
          ir::CaseIrStmt cs;
          if (node.kind == lang::CaseKind::kCasex)
            cs.kind = ir::IrCaseKind::kCasex;
          else if (node.kind == lang::CaseKind::kCasez)
            cs.kind = ir::IrCaseKind::kCasez;
          else if (node.kind == lang::CaseKind::kCaseInside)
            cs.kind = ir::IrCaseKind::kCaseInside;
          else
            cs.kind = ir::IrCaseKind::kCase;
          if (node.qualifier == lang::CaseQualifier::kUnique)
            cs.qualifier = ir::IrBranchQualifier::kUnique;
          else if (node.qualifier == lang::CaseQualifier::kUnique0)
            cs.qualifier = ir::IrBranchQualifier::kUnique0;
          else if (node.qualifier == lang::CaseQualifier::kPriority)
            cs.qualifier = ir::IrBranchQualifier::kPriority;
          cs.selector_text = FormatAstExpr(*node.selector);
          SVPP_ASSIGN_OR_RETURN(cs.selector, LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
          for (const lang::CaseItem& ci : node.items) {
            ir::CaseIrItem ici;
            ici.is_default = ci.is_default;
            for (const lang::ExprPtr& pat : ci.patterns) {
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ip, LowerExpr(*pat, sidx, fb, nullptr, pkg_ctx));
              ici.patterns.push_back(std::move(ip));
            }
            SVPP_ASSIGN_OR_RETURN(ici.body, LowerStmt(*ci.body, sidx, fb, pkg_ctx));
            cs.items.push_back(std::move(ici));
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(cs), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          ir::ForIrStmt fs;
          auto saved_slots =
              (fb != nullptr) ? fb->slot_by_name : std::unordered_map<std::string, uint32_t>{};
          auto saved_types = (fb != nullptr)
                                 ? fb->type_by_name
                                 : std::unordered_map<std::string, lang::ResolvedType>{};
          if (fb != nullptr) {
            for (const lang::VarDecl& iv : node.init_vars) {
              const lang::ResolvedType lrt = ResolveAstTypeQuick(iv.type, sidx);
              const uint32_t slot = fb->AddSlot(iv.name, lrt, DefaultInitForType(lrt));
              if (iv.init != nullptr) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                      LowerExpr(*iv.init, sidx, fb, &lrt, pkg_ctx));
                fs.init.push_back(
                    std::make_unique<ir::IrStmt>(
                        ir::IrStmt{
                            .node =
                                ir::AssignIrStmt{
                                    .non_blocking = false,
                                    .lhs =
                                        ir::IrLvalue{
                                            .target = ir::LocalLval{.slot = slot,
                                                                    .width = lrt.width,
                                                                    .is_signed = lrt.is_signed,
                                                                    .four_state = lrt.four_state,
                                                                    .slice = std::nullopt},
                                            .width = lrt.width,
                                            .is_signed = lrt.is_signed,
                                            .four_state = lrt.four_state,
                                        },
                                    .rhs = std::move(ie),
                                    .intra_delay = nullptr,
                                },
                            .loc = iv.loc,
                        }));
              }
            }
          }
          for (const lang::StmtPtr& is : node.init_stmts) {
            SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_is, LowerStmt(*is, sidx, fb, pkg_ctx));
            fs.init.push_back(std::move(ir_is));
          }
          if (node.cond != nullptr) {
            SVPP_ASSIGN_OR_RETURN(fs.cond, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          }
          for (const lang::StmtPtr& ss : node.step_stmts) {
            SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_ss, LowerStmt(*ss, sidx, fb, pkg_ctx));
            fs.step.push_back(std::move(ir_ss));
          }
          SVPP_ASSIGN_OR_RETURN(fs.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          if (fb != nullptr) {
            fb->slot_by_name = std::move(saved_slots);
            fb->type_by_name = std::move(saved_types);
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ForeachStmt>) {
          return LowerForeachStmt(node, sidx, fb, pkg_ctx, stmt.loc);
        } else if constexpr (std::is_same_v<T, lang::WhileStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cond,
                                LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::WhileIrStmt{.is_do_while = node.is_do_while,
                                      .cond = std::move(cond),
                                      .body = std::move(body)},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cnt,
                                LowerExpr(*node.count, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::RepeatIrStmt{.count = std::move(cnt), .body = std::move(body)},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ForeverStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = ir::ForeverIrStmt{.body = std::move(body)}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          bool is_step = false;
          if (const auto* tl = std::get_if<lang::TimeLiteralExpr>(&node.delay->node);
              tl != nullptr && EvalTimeLiteral(tl->raw).is_step) {
            is_step = true;
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr d,
                                LowerExpr(*node.delay, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node =
                  ir::DelayIrStmt{
                      .delay = std::move(d), .body = std::move(body), .is_step = is_step},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          // IEEE 1800-2023 §13.4.4: a detached child may execute task-legal statements.
          const bool in_fork = fb != nullptr && fb->inside_fork;
          if (fb != nullptr && fb->subprogram != nullptr && !fb->subprogram->is_task && !in_fork &&
              node.join_kind != lang::ForkJoinKind::kJoinNone) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration, "a function may only spawn fork...join_none", stmt.loc));
          }
          // IEEE 1800-2023 §9.3.2: `fork automatic T v = init; ... join*` initializes
          // fork-scoped variables in the enclosing frame before spawning child branches.
          ir::BlockIrStmt pre_blk;
          std::vector<std::pair<std::string, std::optional<uint32_t>>> saved_slots;
          std::vector<std::pair<std::string, std::optional<lang::ResolvedType>>> saved_types;
          if (fb != nullptr && !node.locals.empty()) {
            for (const lang::VarDecl& lv : node.locals) {
              if (const auto pit = fb->slot_by_name.find(lv.name); pit != fb->slot_by_name.end()) {
                saved_slots.emplace_back(lv.name, pit->second);
              } else {
                saved_slots.emplace_back(lv.name, std::nullopt);
              }
              if (const auto tit = fb->type_by_name.find(lv.name); tit != fb->type_by_name.end()) {
                saved_types.emplace_back(lv.name, tit->second);
              } else {
                saved_types.emplace_back(lv.name, std::nullopt);
              }
              const lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, sidx);
              if (lv.unpacked_dims.empty()) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
              const uint32_t slot = AddLocalSlot(
                  *fb, lv.name, lrt, ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name),
                  *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, sidx), sidx);
              (*fb->slots)[slot].hvl_elem_kind =
                  LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx);
              (*fb->slots)[slot].elem_queue_capacity =
                  InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx);
              pre_blk.auto_local_slots.push_back(slot);
              if (lv.init != nullptr) {
                const ir::LocalSlotMeta& lmeta = (*fb->slots)[slot];
                ir::IrLvalue lhs{
                    .target = ir::LocalLval{.slot = slot,
                                            .width = lmeta.width,
                                            .is_signed = lmeta.is_signed,
                                            .four_state = lmeta.four_state,
                                            .slice = std::nullopt},
                    .width = lmeta.width,
                    .is_signed = lmeta.is_signed,
                    .four_state = lmeta.four_state,
                    .is_real = lmeta.is_real,
                    .hvl_kind = lmeta.hvl_kind,
                    .class_id = lmeta.class_id,
                    .enum_id = lmeta.enum_id,
                };
                ir::IrExprPtr rhs;
                if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node); ne != nullptr) {
                  SVPP_ASSIGN_OR_RETURN(
                      rhs, LowerNewExpr(*ne, lhs, *lv.init, sidx, fb, pkg_ctx, lv.loc));
                } else {
                  SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*lv.init, sidx, fb, &lrt, pkg_ctx));
                }
                pre_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node =
                        ir::AssignIrStmt{
                            .non_blocking = false, .lhs = std::move(lhs), .rhs = std::move(rhs)},
                    .loc = lv.loc,
                }));
              }
            }
          }
          ir::ForkIrStmt fk;
          if (node.join_kind == lang::ForkJoinKind::kJoinAny) {
            fk.join_kind = ir::IrForkJoinKind::kJoinAny;
          } else if (node.join_kind == lang::ForkJoinKind::kJoinNone) {
            fk.join_kind = ir::IrForkJoinKind::kJoinNone;
          } else {
            fk.join_kind = ir::IrForkJoinKind::kJoin;
          }
          for (const lang::StmtPtr& br : node.branches) {
            if (fb != nullptr) {
              fb->inside_fork = true;
            }
            auto child = LowerStmt(*br, sidx, fb, pkg_ctx);
            if (fb != nullptr) {
              fb->inside_fork = in_fork;
            }
            if (!child.has_value()) {
              return std::unexpected(std::move(child).error());
            }
            fk.branches.push_back(std::move(*child));
          }
          if (fb != nullptr && !saved_slots.empty()) {
            for (const auto& [name, prev] : saved_slots) {
              if (prev.has_value()) {
                fb->slot_by_name.insert_or_assign(name, *prev);
              } else {
                fb->slot_by_name.erase(name);
              }
            }
            for (const auto& [name, prev] : saved_types) {
              if (prev.has_value()) {
                fb->type_by_name.insert_or_assign(name, *prev);
              } else {
                fb->type_by_name.erase(name);
              }
            }
          }
          auto fk_stmt =
              std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fk), .loc = stmt.loc});
          if (pre_blk.stmts.empty()) {
            return fk_stmt;
          }
          pre_blk.stmts.push_back(std::move(fk_stmt));
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = std::move(pre_blk), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::TriggerStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e,
                                LowerExpr(*node.event_expr, sidx, fb, nullptr, pkg_ctx));
          ir::TriggerEventIrStmt tr;
          tr.non_blocking = node.non_blocking;
          if (node.delay != nullptr) {
            SVPP_ASSIGN_OR_RETURN(tr.delay, LowerExpr(*node.delay, sidx, fb, nullptr, pkg_ctx));
          }
          if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node); sr != nullptr) {
            tr.event_sig = sr->signal;
          } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node); lr != nullptr) {
            tr.local_slot = lr->slot;
          } else {
            tr.event_expr = std::move(ev_e);
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tr), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::DisableStmt>) {
          if (node.is_disable_fork) {
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::DisableForkIrStmt{}, .loc = stmt.loc});
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::DisableBlockIrStmt{.target_block = node.target_block},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cyc,
                                LowerExpr(*node.cycles, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          const auto [clk, edge] = ResolveCycleDelayClock(sidx);
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::CycleDelayIrStmt{.cycles = std::move(cyc),
                                           .clock_sig = clk,
                                           .clock_edge = edge,
                                           .body = std::move(body)},
              .loc = stmt.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          if (auto cb_ev = TryLowerClockingEventCtrl(node, sidx, fb, pkg_ctx, stmt.loc);
              cb_ev.has_value()) {
            return std::move(*cb_ev);
          }
          ir::EventWaitIrStmt ew;
          SVPP_ASSIGN_OR_RETURN(ew.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          const ForbidAssignmentExpr restrict_assignment(fb);
          // Check for `@(ev)` where `ev` is a named `event` handle!
          if (!node.control.is_star && node.control.terms.size() == 1 &&
              node.control.terms[0].edge == lang::EdgeKind::kLevel) {
            if (sidx.has_value()) {
              SVPP_ASSIGN_OR_RETURN(ew.sequence_monitor,
                                    LowerSequenceEvent(*node.control.terms[0].expr, *sidx, fb));
              if (ew.sequence_monitor.has_value()) {
                return std::make_unique<ir::IrStmt>(
                    ir::IrStmt{.node = std::move(ew), .loc = stmt.loc});
              }
            }
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e, LowerExpr(*node.control.terms[0].expr, sidx,
                                                                fb, nullptr, pkg_ctx));
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node);
                sr != nullptr &&
                design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kEvent) {
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node = ir::WaitEventHandleIrStmt{.event_sig = sr->signal,
                                                    .local_slot = std::nullopt,
                                                    .body = std::move(ew.body)},
                  .loc = stmt.loc,
              });
            }
            if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node);
                lr != nullptr && fb != nullptr && lr->slot < fb->slots->size() &&
                (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kEvent) {
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node = ir::WaitEventHandleIrStmt{.event_sig = SignalId::Invalid(),
                                                    .local_slot = lr->slot,
                                                    .body = std::move(ew.body)},
                  .loc = stmt.loc,
              });
            }
          }
          if (node.control.is_star) {
            // Extract all signals read inside `ew.body`.
            std::vector<SignalId> reads;
            CollectStmtReads(*ew.body, reads);
            for (SignalId rsig : reads) {
              ew.events.push_back(ir::Sensitivity{.signal = rsig, .edge = ir::IrEdge::kLevel});
            }
          } else {
            for (const lang::EventTerm& term : node.control.terms) {
              ir::IrEdge e = ir::IrEdge::kLevel;
              if (term.edge == lang::EdgeKind::kPosedge)
                e = ir::IrEdge::kPosedge;
              else if (term.edge == lang::EdgeKind::kNegedge)
                e = ir::IrEdge::kNegedge;
              else if (term.edge == lang::EdgeKind::kEdge)
                e = ir::IrEdge::kEdge;
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e,
                                    LowerExpr(*term.expr, sidx, fb, nullptr, pkg_ctx));
              if (e != ir::IrEdge::kLevel && IsRealOperand(*ev_e, fb)) {
                return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                   "edge event control on a real is illegal",
                                                   term.expr->loc));
              }
              std::shared_ptr<ir::IrExpr> term_iff;
              if (term.iff_expr != nullptr) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                      LowerExpr(*term.iff_expr, sidx, fb, nullptr, pkg_ctx));
                term_iff = std::shared_ptr<ir::IrExpr>(std::move(ie));
              }
              if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node); sr != nullptr) {
                ew.events.push_back(ir::Sensitivity{
                    .signal = sr->signal, .edge = e, .iff_expr = std::move(term_iff)});
              } else {
                ew.dynamic_events.push_back(ir::DynamicSensitivity{
                    .target_expr = std::move(ev_e), .edge = e, .iff_expr = std::move(term_iff)});
              }
            }
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ew), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::WaitStmt>) {
          if (node.is_wait_fork) {
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::WaitForkIrStmt{}, .loc = stmt.loc});
          }
          if (node.cond != nullptr) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr c,
                                  LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr b, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::WaitCondIrStmt{.cond = std::move(c), .body = std::move(b)},
                .loc = stmt.loc,
            });
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt>) {
          return LowerWaitOrderStmt(node, stmt.loc, sidx, fb, pkg_ctx);
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          if (fb != nullptr && fb->inside_fork) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration, "cannot return from a fork branch", stmt.loc));
          }
          if (node.value != nullptr && fb != nullptr && fb->subprogram != nullptr &&
              (fb->subprogram->is_task ||
               fb->subprogram->return_type.kind == lang::BaseTypeKind::kVoid)) {
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               "a task or void function cannot return a value",
                                               stmt.loc));
          }
          ir::IrExprPtr val;
          if (node.value != nullptr) {
            const lang::ResolvedType* ret_hint =
                current_return_type_.has_value() ? &(*current_return_type_) : nullptr;
            SVPP_ASSIGN_OR_RETURN(val, LowerExpr(*node.value, sidx, fb, ret_hint, pkg_ctx));
          }
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = ir::ReturnIrStmt{.value = std::move(val)}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::BreakStmt>) {
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = ir::BreakIrStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ContinueStmt>) {
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = ir::ContinueIrStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cond,
                                LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          ir::IrStmtPtr pass_s;
          ir::IrStmtPtr fail_s;
          if (node.pass_stmt != nullptr) {
            SVPP_ASSIGN_OR_RETURN(pass_s, LowerStmt(*node.pass_stmt, sidx, fb, pkg_ctx));
          }
          if (node.fail_stmt != nullptr) {
            SVPP_ASSIGN_OR_RETURN(fail_s, LowerStmt(*node.fail_stmt, sidx, fb, pkg_ctx));
          }
          ir::AssertKind ak = ir::AssertKind::kAssert;
          if (node.kind == lang::ImmediateAssertStmt::Kind::kAssume) {
            ak = ir::AssertKind::kAssume;
          } else if (node.kind == lang::ImmediateAssertStmt::Kind::kCover) {
            ak = ir::AssertKind::kCover;
          }
          ir::AssertDeferKind dk = ir::AssertDeferKind::kImmediate;
          if (node.defer_kind == lang::ImmediateAssertStmt::DeferKind::kObserved) {
            dk = ir::AssertDeferKind::kObserved;
          } else if (node.defer_kind == lang::ImmediateAssertStmt::DeferKind::kFinal) {
            dk = ir::AssertDeferKind::kFinal;
          }
          // Repeated instances share a source location. Qualify their action
          // labels at elaboration, keeping top-level labels backward compatible.
          std::string label = node.label;
          if (sidx && scopes_[*sidx].parent_ctx_idx) {
            if (label.empty()) {
              const auto prefix = dk == ir::AssertDeferKind::kObserved ? "def0"
                                  : dk == ir::AssertDeferKind::kFinal  ? "final"
                                                                       : "imm";
              label = fmt::format("{}_assert_L{}", prefix, stmt.loc.line);
            }
            label = scopes_[*sidx].elab->full_path + "." + label;
          }
          const ScopeId assert_scope = (sidx.has_value() && *sidx < scopes_.size())
                                           ? scopes_[*sidx].scope_id
                                           : ScopeId::Invalid();
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::AssertIrStmt{.kind = ak,
                                       .defer_kind = dk,
                                       .scope = assert_scope,
                                       .label = std::move(label),
                                       .cond_text = FormatAstExpr(*node.cond),
                                       .cond = std::move(cond),
                                       .pass_stmt = std::move(pass_s),
                                       .fail_stmt = std::move(fail_s)},
              .loc = stmt.loc,
          });
        } else {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        }
      },
      stmt.node);
}

namespace {

std::optional<ir::DisplayKind> SeverityTaskKind(std::string_view name) {
  if (name == "$fatal")
    return ir::DisplayKind::kFatal;
  if (name == "$error")
    return ir::DisplayKind::kError;
  if (name == "$warning")
    return ir::DisplayKind::kWarning;
  if (name == "$info")
    return ir::DisplayKind::kInfo;
  return std::nullopt;
}

}  // namespace

Result<ir::IrStmtPtr> Lowerer::LowerExprAsStmt(const lang::Expr& expr, std::optional<size_t> sidx,
                                               LocalFrameBuilder* fb, const std::string& pkg_ctx) {
  // 0. `void'(expr);` — unwrap void cast statement (e.g. `void'(obj.randomize());`).
  // IEEE 1800-2023 §6.24.2: `void'($cast(dst, src))` invokes the function form of `$cast` and
  // discards its boolean return value without raising a runtime error on type/enum mismatch.
  if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node);
      cast != nullptr && cast->target_type == "void" && cast->operand != nullptr) {
    if (const auto* inner_call = std::get_if<lang::CallExpr>(&cast->operand->node);
        inner_call != nullptr && inner_call->args.size() >= 2 && inner_call->args[0] != nullptr &&
        inner_call->args[1] != nullptr) {
      if (const auto* cid = std::get_if<lang::IdentExpr>(&inner_call->callee->node);
          cid != nullptr && cid->name == "$cast") {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*inner_call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                              LowerExpr(*inner_call->args[1], sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node =
                ir::CastIrStmt{
                    .dest = std::move(dst), .src = std::move(src), .silent_on_fail = true},
            .loc = expr.loc,
        });
      }
    }
    return LowerExprAsStmt(*cast->operand, sidx, fb, pkg_ctx);
  }

  // 0b. §7.12 in-place array ordering statement (`sort`, `rsort`, `reverse`, `shuffle`).
  if (auto am_stmt = TryLowerArrayMethodStmt(expr, sidx, fb, pkg_ctx, expr.loc);
      am_stmt.has_value()) {
    return std::move(*am_stmt);
  }

  // 1. `i++` / `i--` / `++i` / `--i` desugared into `i = i +/- 1`.
  if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node);
      u != nullptr && (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc ||
                       u->op == lang::UnaryOp::kPostDec || u->op == lang::UnaryOp::kPreDec)) {
    const bool is_inc = (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc);
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*u->operand, sidx, fb));
    SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lhs, u->operand->loc));
    SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lhs, expr, true, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(*u->operand, sidx, fb, nullptr, pkg_ctx));
    auto one = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32, 1, true)},
        .loc = expr.loc,
    });
    auto rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub,
                                 .lhs = std::move(cur),
                                 .rhs = std::move(one)},
        .loc = expr.loc,
    });
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = std::move(lhs),
                                 .rhs = std::move(rhs),
                                 .intra_delay = nullptr},
        .loc = expr.loc,
    });
  }

  // IEEE 1800-2023 §20.10. An omitted argument list has the same severity
  // and control flow as an empty one. Emit the call site when no message
  // was supplied. Keep the path separate from the display format string.
  const auto* call = std::get_if<lang::CallExpr>(&expr.node);
  if (call == nullptr || call->args.empty()) {
    const auto& callee = call == nullptr ? expr : *call->callee;
    if (const auto* id = std::get_if<lang::IdentExpr>(&callee.node); id != nullptr) {
      if (const auto severity = SeverityTaskKind(id->name)) {
        ir::DisplayIrStmt ds{.kind = *severity};
        ds.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::StringConstExpr{.value = "%s: " + id->name}, .loc = expr.loc}));
        ds.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::StringConstExpr{.value = sources_.FormatLoc(expr.loc)}, .loc = expr.loc}));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
      }
    }
  }

  // 1b. IEEE 1800-2023 §20.11 Runtime Assertion Control tasks (`$asserton`, `$assertoff`,
  // `$assertkill`, `$assertpasson/off`, `$assertfailon/off`, `$assertnonvacuouson`,
  // `$assertvacuousoff`, `$assertcontrol`) — both parenthesized and paren-less forms.
  if (auto ac_stmt = TryLowerAssertControlStmt(expr, sidx, fb, pkg_ctx); ac_stmt.has_value()) {
    return std::move(*ac_stmt);
  }

  // 2. Paren-less system tasks, class/module task calls, and member calls (`p.kill;`, `m_hb;`).
  if (auto parenless = TryLowerParenlessExprAsStmt(expr, sidx, fb, pkg_ctx);
      parenless.has_value()) {
    return std::move(*parenless);
  }

  // 3. Call expression (`$display(...)`, `$readmemh(...)`, `s1.latch_write()`,
  // `split_nibbles(...)`).
  if (call != nullptr) {
    // System tasks.
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && !cid->name.empty() && cid->name[0] == '$') {
      if (cid->name == "$finish" || cid->name == "$stop" || cid->name == "$exit") {
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::FinishIrStmt{.is_stop = (cid->name == "$stop"),
                                     .is_exit = (cid->name == "$exit")},
            .loc = expr.loc,
        });
      }
      const auto severity = SeverityTaskKind(cid->name);
      if (cid->name == "$display" || cid->name == "$write" || cid->name == "$strobe" ||
          cid->name == "$monitor" || cid->name == "$monitoron" || cid->name == "$monitoroff" ||
          severity.has_value()) {
        ir::DisplayIrStmt ds;
        if (cid->name == "$write")
          ds.kind = ir::DisplayKind::kWrite;
        else if (cid->name == "$strobe")
          ds.kind = ir::DisplayKind::kStrobe;
        else if (cid->name == "$monitor")
          ds.kind = ir::DisplayKind::kMonitor;
        else if (cid->name == "$monitoron")
          ds.kind = ir::DisplayKind::kMonitorOn;
        else if (cid->name == "$monitoroff")
          ds.kind = ir::DisplayKind::kMonitorOff;
        else if (severity)
          ds.kind = *severity;
        for (const lang::ExprPtr& a : call->args) {
          if (a == nullptr) {
            // IEEE 1800 §21.2.1: a null argument in $display/$write/$strobe/$monitor displays a
            // single space character.
            ds.args.push_back(std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
            continue;
          }
          ir::IrExprPtr ia;
          if (auto arr_fmt = TryLowerFormatArgExpr(*a, sidx, fb, pkg_ctx); arr_fmt.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
          } else {
            SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
            AttachFormatPrintInfo(*ia, *a, sidx, fb);
          }
          ds.args.push_back(std::move(ia));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
      }
      if ((cid->name == "$swrite" || cid->name == "$sformat") && call->args.size() >= 2 &&
          call->args[0] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst_lv, LowerLvalue(*call->args[0], sidx, fb));
        ir::SysFuncIrExpr sf;
        sf.kind = ir::SysFuncKind::kSformatf;
        for (size_t ai = 1; ai < call->args.size(); ++ai) {
          if (call->args[ai] == nullptr) {
            sf.args.push_back(std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
            continue;
          }
          ir::IrExprPtr ia;
          if (auto arr_fmt = TryLowerFormatArgExpr(*call->args[ai], sidx, fb, pkg_ctx);
              arr_fmt.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
          } else {
            SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*call->args[ai], sidx, fb, nullptr, pkg_ctx));
            AttachFormatPrintInfo(*ia, *call->args[ai], sidx, fb);
          }
          sf.args.push_back(std::move(ia));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node =
                ir::AssignIrStmt{
                    .non_blocking = false,
                    .lhs = std::move(dst_lv),
                    .rhs = std::make_unique<ir::IrExpr>(
                        ir::IrExpr{.node = std::move(sf), .loc = expr.loc}),
                    .intra_delay = nullptr,
                },
            .loc = expr.loc,
        });
      }
      if (cid->name == "$readmemh" || cid->name == "$readmemb") {
        if (call->args.size() < 2 || call->args[0] == nullptr || call->args[1] == nullptr) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          fmt::format("{} requires at least 2 arguments", cid->name), expr.loc));
        }
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr fname,
                              LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        const auto* aid_expr = std::get_if<lang::IdentExpr>(&call->args[1]->node);
        if (aid_expr == nullptr || !sidx.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "$readmem target must be an unpacked array", expr.loc));
        }
        const auto ait = scopes_[*sidx].arrays.find(aid_expr->name);
        if (ait == scopes_[*sidx].arrays.end()) {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("unknown unpacked array '{}' in {}", aid_expr->name, cid->name),
              expr.loc));
        }
        ir::ReadMemIrStmt rm;
        rm.is_hex = (cid->name == "$readmemh");
        rm.filename_expr = std::move(fname);
        rm.array = ait->second;
        if (call->args.size() >= 3 && call->args[2] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.start_expr,
                                LowerExpr(*call->args[2], sidx, fb, nullptr, pkg_ctx));
        }
        if (call->args.size() >= 4 && call->args[3] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(rm.finish_expr,
                                LowerExpr(*call->args[3], sidx, fb, nullptr, pkg_ctx));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(rm), .loc = expr.loc});
      }
      if (cid->name == "$cast" && call->args.size() >= 2 && call->args[0] != nullptr &&
          call->args[1] != nullptr) {
        SVPP_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                              LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::CastIrStmt{.dest = std::move(dst), .src = std::move(src)},
            .loc = expr.loc,
        });
      }
      if (cid->name == "$fclose" || cid->name == "$fwrite" || cid->name == "$fdisplay" ||
          cid->name == "$fscanf" || cid->name == "$fgets") {
        ir::FileIoIrStmt fio;
        if (cid->name == "$fclose") {
          fio.kind = ir::FileIoIrStmt::Kind::kFclose;
        } else if (cid->name == "$fwrite") {
          fio.kind = ir::FileIoIrStmt::Kind::kFwrite;
        } else if (cid->name == "$fdisplay") {
          fio.kind = ir::FileIoIrStmt::Kind::kFdisplay;
        } else if (cid->name == "$fscanf") {
          fio.kind = ir::FileIoIrStmt::Kind::kFscanf;
        } else {
          fio.kind = ir::FileIoIrStmt::Kind::kFgets;
        }
        if (fio.kind == ir::FileIoIrStmt::Kind::kFgets) {
          if (call->args.size() >= 2 && call->args[0] != nullptr && call->args[1] != nullptr) {
            SVPP_ASSIGN_OR_RETURN(fio.fd_expr,
                                  LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr str_e,
                                  LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
            fio.args.push_back(std::move(str_e));
            if (auto lv = LowerLvalue(*call->args[0], sidx, fb); lv.has_value()) {
              fio.arg_lvals.emplace_back(std::move(*lv));
            } else {
              fio.arg_lvals.emplace_back(std::nullopt);
            }
          }
        } else if (!call->args.empty() && call->args[0] != nullptr) {
          SVPP_ASSIGN_OR_RETURN(fio.fd_expr, LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
          for (size_t i = 1; i < call->args.size(); ++i) {
            if (call->args[i] == nullptr) {
              fio.args.push_back(std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = expr.loc}));
              fio.arg_lvals.emplace_back(std::nullopt);
              continue;
            }
            ir::IrExprPtr ia;
            if ((cid->name == "$fwrite" || cid->name == "$fdisplay") &&
                TryLookupUnpackedArrayArg(*call->args[i], sidx, fb).has_value()) {
              if (auto arr_fmt = TryLowerFormatArgExpr(*call->args[i], sidx, fb, pkg_ctx);
                  arr_fmt.has_value()) {
                SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
              }
            }
            if (ia == nullptr) {
              SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
              if (cid->name == "$fwrite" || cid->name == "$fdisplay") {
                AttachFormatPrintInfo(*ia, *call->args[i], sidx, fb);
              }
            }
            fio.args.push_back(std::move(ia));
            if (fio.kind == ir::FileIoIrStmt::Kind::kFscanf && i >= 2) {
              if (auto lv = LowerLvalue(*call->args[i], sidx, fb); lv.has_value()) {
                fio.arg_lvals.emplace_back(std::move(*lv));
              } else {
                fio.arg_lvals.emplace_back(std::nullopt);
              }
            } else {
              fio.arg_lvals.emplace_back(std::nullopt);
            }
          }
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fio), .loc = expr.loc});
      }
      if (cid->name == "$set_coverage_db_name" || cid->name == "$load_coverage_db") {
        ir::CovDbIrStmt cdb;
        cdb.is_load = (cid->name == "$load_coverage_db");
        if (!call->args.empty()) {
          SVPP_ASSIGN_OR_RETURN(cdb.path_expr,
                                LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(cdb), .loc = expr.loc});
      }
      if (cid->name == "$value$plusargs" || cid->name == "$sscanf" || cid->name == "$fseek" ||
          cid->name == "$rewind" || cid->name == "$ungetc" || cid->name == "$fgetc") {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr pe, LowerExpr(expr, sidx, fb, nullptr, pkg_ctx));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::IfIrStmt{.cond = std::move(pe),
                                 .cond_text = {},
                                 .then_branch = std::make_unique<ir::IrStmt>(ir::IrStmt{
                                     .node = ir::NopStmt{}, .loc = SourceLoc::Unknown()}),
                                 .else_branch = nullptr},
            .loc = SourceLoc::Unknown(),
        });
      }
      if (auto io_time = TryLowerIoAndTimeStmt(*call, cid->name, sidx, fb, pkg_ctx, expr.loc);
          io_time.has_value()) {
        return std::move(*io_time);
      }
      // Other system tasks (`$dumpfile`, `$dumpvars`, etc.) -> Nop for now.
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
    }

    // `super.new(...)` and `super.method(...)` base-class dispatch!
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
        mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
      if (!current_class_.IsValid()) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "'super' used outside of class", expr.loc));
      }
      const ClassId base_cid = design_.classes[current_class_.Index()].base_class;
      if (!base_cid.IsValid()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "'super' used in class with no base class", expr.loc));
      }
      const ir::SimClassDef& base_def = design_.classes[base_cid.Index()];
      std::optional<uint32_t> target_sub;
      if (mem->member == "new") {
        target_sub = base_def.constructor_id;
      } else if (const auto mit = base_def.vtable.find(mem->member); mit != base_def.vtable.end()) {
        target_sub = mit->second;
      }
      if (!target_sub.has_value()) {
        // Base class has implicit default constructor -> no-op.
        if (mem->member == "new") {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
        }
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
            expr.loc));
      }
      if (mem->member != "new") {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(base_def, mem->member, expr.loc));
      }
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = *target_sub;
      tc.preserve_this = true;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*target_sub, call->args, call->arg_names, sidx, fb,
                                                pkg_ctx, expr.loc, tc.args, tc.arg_lvals));
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    // `rand_mode(v)` / `constraint_mode(v)` setter statement (object-, field-, or class-local).
    if (auto mode_stmt = TryLowerCrvModeStmt(*call, sidx, fb, pkg_ctx, expr.loc);
        mode_stmt.has_value()) {
      return std::move(*mode_stmt);
    }

    // `std::randomize(...) [with { ... }]` or bare class `randomize()` statement
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && cid->name == "randomize") {
      SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
      return std::make_unique<ir::IrStmt>(
          ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
    }

    // HVL method call statement (`sem.get()`, `mb.put()`, `q.push_back()`, `obj.method()`).
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
      if (mem->member == "randomize") {
        SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
        return std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
      }
      // Distinguish hierarchical module task call (`u_b0.do_write(...)`,
      // `parent_mod.uvm_ms_info(...)`) from HVL method call!
      const bool is_hier_scope_call =
          ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value();
      if (!is_hier_scope_call) {
        if (mem->member == "push_back" || mem->member == "push_front" ||
            mem->member == "pop_back" || mem->member == "pop_front" || mem->member == "insert" ||
            mem->member == "delete" || mem->member == "itoa" || mem->member == "hextoa" ||
            mem->member == "octtoa" || mem->member == "bintoa" || mem->member == "realtoa" ||
            mem->member == "putc") {
          SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*mem->base, fb, expr.loc));
        }
        SVPP_ASSIGN_OR_RETURN(auto static_stmt, TryLowerStaticHandleMethodStmt(
                                                    *call, *mem, sidx, fb, pkg_ctx, expr.loc));
        if (static_stmt.has_value())
          return std::move(*static_stmt);
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                              LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
        ir::HvlMethodCallIrStmt mc;
        mc.receiver = std::move(recv);
        if (auto rlv = LowerLvalue(*mem->base, sidx, fb); rlv.has_value()) {
          mc.receiver_lval = std::move(*rlv);
        }
        mc.method = mem->member;
        std::optional<uint32_t> method_sub_id;
        if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
            cdef != nullptr) {
          if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end()) {
            method_sub_id = mit->second;
          }
        }
        const lang::ResolvedType* q_elem_hint =
            (!method_sub_id.has_value() &&
             (mem->member == "push_back" || mem->member == "push_front" || mem->member == "insert"))
                ? InferBaseStructType(*mem->base, sidx, fb)
                : nullptr;
        SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(call->args, sidx, fb, pkg_ctx, q_elem_hint,
                                              mem->member == "insert", expr.loc, mc.args,
                                              mc.arg_lvals, method_sub_id));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
    }

    // Bare class method statement inside a class (`build_phase(phase);`, `write(tx);`).
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
        current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto smit = cdef.static_methods.find(cid->name);
          smit != cdef.static_methods.end()) {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
        const ir::SimSubprogram& callee_sub = design_.subprograms[smit->second];
        ir::TaskCallIrStmt tc;
        tc.subprogram_id = smit->second;
        for (size_t i = 0; i < call->args.size(); ++i) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
          tc.args.push_back(std::move(ae));
          if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
            SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call->args[i], sidx, fb));
            tc.arg_lvals.emplace_back(std::move(lv));
          } else {
            tc.arg_lvals.emplace_back(std::nullopt);
          }
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
      }
      if (const auto vit = cdef.vtable.find(cid->name); vit != cdef.vtable.end()) {
        SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
        ir::HvlMethodCallIrStmt mc;
        mc.receiver =
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        mc.method = cid->name;
        SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(call->args, sidx, fb, pkg_ctx, nullptr, false,
                                              expr.loc, mc.args, mc.arg_lvals, vit->second));
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
      }
    }

    // User task / void-function call (local, package-scoped, or hierarchical
    // `u_b0.do_write(...)`).
    SVPP_ASSIGN_OR_RETURN(const uint32_t sub_id, ResolveCallee(*call->callee, sidx, pkg_ctx));
    ir::TaskCallIrStmt tc;
    tc.subprogram_id = sub_id;
    SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(sub_id, call->args, call->arg_names, sidx, fb,
                                              pkg_ctx, expr.loc, tc.args, tc.arg_lvals));
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
  }

  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
}

}  // namespace svpp::frontend::detail
