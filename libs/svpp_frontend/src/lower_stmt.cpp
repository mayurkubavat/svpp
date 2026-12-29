/**
 * @file lower_stmt.cpp
 * @brief Procedural statement AST-to-IR lowering (`Lowerer::LowerStmt`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void* PushBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                          const std::vector<lang::ImportDecl>*& active_imps,
                          std::unordered_map<std::string, lang::ResolvedType>* block_tds);
void PopBlockFrameGuard(void* state) noexcept;

namespace {

struct ScopedBlockFrameGuard {
  void* state = nullptr;
  ScopedBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                        const std::vector<lang::ImportDecl>*& active_imps,
                        std::unordered_map<std::string, lang::ResolvedType>* block_tds = nullptr)
      : state(PushBlockFrameGuard(fb, imps, active_imps, block_tds)) {}
  ~ScopedBlockFrameGuard() { PopBlockFrameGuard(state); }
  ScopedBlockFrameGuard(const ScopedBlockFrameGuard&) = delete;
  ScopedBlockFrameGuard& operator=(const ScopedBlockFrameGuard&) = delete;
};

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
  auto total_udims = [&](const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>& vdims,
                         const lang::ResolvedType& rt) -> uint32_t {
    size_t td_n = rt.unpacked_dims.size();
    if (td_n == 0u) {
      if (const auto* u = LookupTypedefUnpackedDims(dt, sidx); u != nullptr) {
        td_n = u->size();
      }
    }
    return static_cast<uint32_t>(vdims.size() + td_n);
  };
  return std::visit(
      [&](const auto& node) -> Result<ir::IrStmtPtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::EmptyStmt>) {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          ir::BlockIrStmt blk;
          blk.label = node.label;
          ScopedBlockFrameGuard block_guard(fb, node.local_imports, active_local_imports_,
                                            &block_typedefs_);
          SVPP_RETURN_IF_ERROR(BindBlockLocalTypedefs(node.local_typedefs, sidx, fb, true));
          if (fb != nullptr) {
            for (const lang::VarDecl& lv : node.local_vars) {
              lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, sidx);
              NormalizeUnpackedStructLayout(lrt);
              if (TryBindLocalParam(lv, lrt, *fb, sidx.value_or(scopes_.size()))) {
                SVPP_RETURN_IF_ERROR(BindBlockLocalTypedefs(node.local_typedefs, sidx, fb, false));
                continue;
              }
              if (lv.type.kind == lang::BaseTypeKind::kEnum) {
                BindLocalEnumLiterals(lrt, fb);
              }
              fb->static_arrays.erase(lv.name);
              if (sidx && !lv.unpacked_dims.empty() &&
                  (!lrt.struct_fields.empty() || lv.unpacked_dims.size() >= 2u) &&
                  !lv.is_automatic && !fb->subprogram) {
                SVPP_ASSIGN_OR_RETURN(bool bound, BindBlockArray(lv, lrt, *sidx, *fb, blk));
                if (bound) {
                  fb->EraseLocalParam(lv.name);
                  continue;
                }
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
                  } else if (auto cv = EvalStaticLogic(*lv.init, sidx.value_or(scopes_.size()), fb);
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
                std::vector<uint32_t> emb_offs;
                std::vector<ir::HvlKind> emb_kinds;
                if (!lrt.struct_fields.empty()) {
                  CollectEmbeddedStructHandles(lrt.struct_fields, 0u, emb_offs, emb_kinds);
                }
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
                    .embedded_handle_offsets = std::move(emb_offs),
                    .embedded_handle_kinds = std::move(emb_kinds),
                    .loc = lv.loc,
                    .is_real = (lrt.kind == lang::BaseTypeKind::kReal),
                });
                fb->EraseLocalParam(lv.name);
                fb->slot_by_name.erase(lv.name);
                fb->type_by_name.erase(lv.name);
                fb->static_signals.insert_or_assign(lv.name, ssid);
                fb->static_types.insert_or_assign(lv.name, lrt);
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
                if (lv.init && std::holds_alternative<lang::StreamExpr>(lv.init->node)) {
                  SVPP_RETURN_IF_ERROR(LowerStaticStreamInit(lv, lrt, ssid, sidx, *fb, pkg_ctx));
                }
                continue;
              }
              const uint32_t slot = AddLocalSlot(
                  *fb, lv.name, lrt, ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name),
                  *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, sidx), sidx);
              fb->slot_unpacked_dims[slot] = total_udims(lv.type, lv.unpacked_dims, lrt);
              (*fb->slots)[slot].hvl_elem_kind =
                  LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, sidx);
              (*fb->slots)[slot].elem_queue_capacity =
                  InnerQueueCapacity(lv.type, lv.unpacked_dims, sidx);
              if (lv.is_automatic || (fb->subprogram != nullptr && !lv.is_static)) {
                blk.auto_local_slots.push_back(slot);
              }
              const ir::LocalSlotMeta& lmeta = (*fb->slots)[slot];
              if (lv.unpacked_dims.empty() && lmeta.hvl_kind == ir::HvlKind::kNone) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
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
                  if (init_lhs.hvl_kind == ir::HvlKind::kQueue && init_e != nullptr) {
                    if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>(init_e->node);
                        clit != nullptr) {
                      clit->kind = ir::HvlKind::kQueue;
                    }
                  }
                }
                SVPP_RETURN_IF_ERROR(CheckStreamAssignment(init_lhs, *init_e, fb));
                blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::AssignIrStmt{.non_blocking = false,
                                             .lhs = std::move(init_lhs),
                                             .rhs = std::move(init_e)},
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
              ir::AssignIrStmt asgn{.non_blocking = node.kind == lang::AssignKind::kNonBlocking,
                                    .lhs = std::move(arrays.target),
                                    .rhs = std::move(arrays.right)};
              if (delay != nullptr) {
                asgn.EnsureIntra().delay = std::move(delay);
              }
              return std::make_unique<ir::IrStmt>(
                  ir::IrStmt{.node = std::move(asgn), .loc = stmt.loc});
            }
          }
          const lang::ResolvedType* hint = InferLhsStructType(*node.lhs, sidx, fb);
          std::optional<lang::ResolvedType> owned_hint;
          if (hint == nullptr || (!hint->packed_dims.empty() && !hint->struct_fields.empty() &&
                                  std::holds_alternative<lang::IndexExpr>(node.lhs->node))) {
            owned_hint = InferLhsStructTypeOwned(*node.lhs, sidx, fb);
            hint = owned_hint.has_value() ? &(*owned_hint) : nullptr;
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
          SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lhs, node.lhs->loc));
          // Resolve the target before handling whole-array patterns so a local
          // variable shadowing a module-level array keeps its own type and scope.
          if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&node.rhs->node);
              pat != nullptr && sidx.has_value()) {
            if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(lhs.target);
                arr && arr->indices.empty() && !arr->slice) {
              SVPP_ASSIGN_OR_RETURN(
                  auto blk, LowerFixedArrayPattern(arr->array, *pat, *sidx, fb, pkg_ctx,
                                                   node.kind == lang::AssignKind::kNonBlocking,
                                                   node.rhs->loc));
              return std::make_unique<ir::IrStmt>(
                  ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
            }
          }
          if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(lhs.target);
              arr && arr->indices.empty() && !arr->slice) {
            if (const auto ca = LookupConstArrayParamForExpr(*node.rhs, sidx, fb, pkg_ctx);
                ca.has_value()) {
              SVPP_ASSIGN_OR_RETURN(
                  auto blk,
                  LowerFixedArrayFromConstParam(
                      arr->array, *ca, node.kind == lang::AssignKind::kNonBlocking, node.rhs->loc));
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
            SVPP_ASSIGN_OR_RETURN(rhs, LowerCollectionLiteral(*node.rhs, lhs, sidx, fb, pkg_ctx,
                                                              node.rhs->loc, node.lhs.get()));
          } else {
            SVPP_ASSIGN_OR_RETURN(
                rhs, LowerAssignRhsExpr(*node.lhs, lhs, *node.rhs, hint, sidx, fb, pkg_ctx));
            if (lhs.hvl_kind == ir::HvlKind::kQueue && rhs != nullptr) {
              if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>(rhs->node);
                  clit != nullptr) {
                clit->kind = ir::HvlKind::kQueue;
              }
            }
          }
          SVPP_RETURN_IF_ERROR(CheckStreamAssignment(lhs, *rhs, fb));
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
            if (const auto drv_clk = ResolveClockingDriveClock(*node.lhs, sidx, fb);
                drv_clk.has_value()) {
              intra_clk = drv_clk->first;
              intra_edge = drv_clk->second;
            } else {
              std::tie(intra_clk, intra_edge) = ResolveCycleDelayClock(sidx);
            }
          }
          ir::AssignIrStmt asgn{.non_blocking = (node.kind == lang::AssignKind::kNonBlocking),
                                .lhs = std::move(lhs),
                                .rhs = std::move(rhs)};
          if (intra_d != nullptr || intra_cyc != nullptr) {
            asgn.intra = std::make_unique<ir::AssignIntraDelay>(ir::AssignIntraDelay{
                .delay = std::move(intra_d),
                .cycle_delay = std::move(intra_cyc),
                .cycle_clk = intra_clk,
                .cycle_edge = intra_edge,
            });
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = std::move(asgn),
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
          const lang::CompactVector<lang::ImportDecl> empty_imports;
          ScopedBlockFrameGuard for_guard(fb, empty_imports, active_local_imports_);
          if (fb != nullptr) {
            for (const lang::VarDecl& iv : node.init_vars) {
              const lang::ResolvedType lrt = ResolveDataTypeFull(iv.type, sidx);
              fb->static_arrays.erase(iv.name);
              const uint32_t slot = AddLocalSlot(
                  *fb, iv.name, lrt, ComputeStructDefaultInit(&iv.type, lrt, sidx, iv.name),
                  *EffectiveUnpackedDims(iv.type, &iv.unpacked_dims, sidx), sidx);
              if (const uint32_t udims = total_udims(iv.type, iv.unpacked_dims, lrt); udims > 0u) {
                fb->slot_unpacked_dims[slot] = udims;
              }
              if (iv.unpacked_dims.empty()) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(iv.type, lrt, iv.init.get(), sidx, fb));
              }
              if (iv.init != nullptr) {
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
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                      LowerExpr(*iv.init, sidx, fb, &lrt, pkg_ctx));
                fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node =
                        ir::AssignIrStmt{
                            .non_blocking = false,
                            .lhs = std::move(lhs),
                            .rhs = std::move(ie),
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
          ScopedBlockFrameGuard fork_guard(fb, node.local_imports, active_local_imports_);
          if (fb != nullptr && !node.locals.empty()) {
            for (const lang::VarDecl& lv : node.locals) {
              const lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, sidx);
              if (TryBindLocalParam(lv, lrt, *fb, sidx.value_or(scopes_.size()))) {
                continue;
              }
              if (lv.type.kind == lang::BaseTypeKind::kEnum) {
                BindLocalEnumLiterals(lrt, fb);
              }
              fb->static_arrays.erase(lv.name);
              const uint32_t slot = AddLocalSlot(
                  *fb, lv.name, lrt, ComputeStructDefaultInit(&lv.type, lrt, sidx, lv.name),
                  *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, sidx), sidx);
              fb->slot_unpacked_dims[slot] = total_udims(lv.type, lv.unpacked_dims, lrt);
              if (lv.unpacked_dims.empty()) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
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
          const auto cb_id = ResolveCycleDelayClocking(sidx);
          const auto [clk, edge] = ResolveCycleDelayClock(sidx);
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::CycleDelayIrStmt{.cycles = std::move(cyc),
                                           .clock_sig = clk,
                                           .clock_edge = edge,
                                           .clocking_block_id = cb_id,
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
            // Extract deduplicated signals read inside `ew.body` (excluding wholly killed writes).
            std::vector<SignalId> reads;
            CollectStmtReads(*ew.body, reads);
            std::ranges::sort(reads);
            reads.erase(std::ranges::unique(reads).begin(), reads.end());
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
              .node = std::make_unique<ir::AssertIrStmt>(
                  ir::AssertIrStmt{.kind = ak,
                                   .defer_kind = dk,
                                   .scope = assert_scope,
                                   .label = std::move(label),
                                   .cond_text = FormatAstExpr(*node.cond),
                                   .cond = std::move(cond),
                                   .pass_stmt = std::move(pass_s),
                                   .fail_stmt = std::move(fail_s)}),
              .loc = stmt.loc,
          });
        } else {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        }
      },
      stmt.node);
}

}  // namespace svpp::frontend::detail
