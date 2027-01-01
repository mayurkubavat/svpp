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
  auto make_local_lv = [](uint32_t slot, const ir::LocalSlotMeta& m) {
    return ir::IrLvalue{
        .target = ir::LocalLval{.slot = slot, .width = m.width, .is_signed = m.is_signed,
                                .four_state = m.four_state, .slice = std::nullopt},
        .width = m.width, .is_signed = m.is_signed, .four_state = m.four_state,
        .is_real = m.is_real, .hvl_kind = m.hvl_kind, .class_id = m.class_id,
        .enum_id = m.enum_id};
  };
  auto total_udims = [&](const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>& vdims,
                         const lang::ResolvedType& rt) -> uint32_t {
    size_t td_n = rt.unpacked_dims.size();
    if (td_n == 0u) {
      if (const auto* u = LookupTypedefUnpackedDims(dt, sidx); u != nullptr) td_n = u->size();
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
          const ScopedValue td_ast_guard(block_typedef_asts_);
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
              fb->EraseStaticArray(lv.name);
              const uint32_t lv_udims = total_udims(lv.type, lv.unpacked_dims, lrt);
              if (sidx && lv_udims > 0u && (!lrt.struct_fields.empty() || lv_udims >= 2u) &&
                  !lv.is_automatic && !fb->subprogram) {
                SVPP_ASSIGN_OR_RETURN(bool bound, BindBlockArray(lv, lrt, *sidx, *fb, blk));
                if (bound) {
                  fb->EraseLocalParam(lv.name);
                  continue;
                }
              }
              if (lv.is_static && lv_udims == 0u &&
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
                CollectStructHandleOffsets(&lv.type, lrt, sidx, lv.name, emb_offs);
                if (!emb_offs.empty() && !lrt.struct_fields.empty()) {
                  std::vector<uint32_t> raw_offs;
                  std::vector<ir::HvlKind> raw_kinds;
                  CollectEmbeddedStructHandles(lrt.struct_fields, 0u, raw_offs, raw_kinds);
                  emb_kinds.assign(emb_offs.size(), ir::HvlKind::kNone);
                  for (size_t i = 0u; i < emb_offs.size(); ++i)
                    for (size_t j = 0u; j < raw_offs.size() && j < raw_kinds.size(); ++j)
                      if (raw_offs[j] == emb_offs[i]) {
                        emb_kinds[i] = raw_kinds[j];
                        break;
                      }
                }
                design_.signals.push_back(ir::SimSignal{
                    .id = ssid, .scope = owner_scope, .name = spath, .full_path = spath,
                    .width = lrt.width, .msb = lrt.msb, .lsb = lrt.lsb, .is_signed = lrt.is_signed,
                    .four_state = lrt.four_state, .net_kind = NetKind::kVar,
                    .enum_id = RegisterEnumType(lrt), .is_port = false, .is_inout = false,
                    .has_explicit_init = (lv.init != nullptr), .init_val = std::move(init_val),
                    .backing_net = NetId::Invalid(), .embedded_handle_offsets = std::move(emb_offs),
                    .embedded_handle_kinds = std::move(emb_kinds), .loc = lv.loc,
                    .is_real = (lrt.kind == lang::BaseTypeKind::kReal)});
                if (lrt.packed_dims.size() >= 2u) {
                  design_.signal_packed_dims.emplace(ssid.raw, lrt.packed_dims);
                }
                fb->BindStaticSignal(lv.name, ssid, lrt);
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
                if (lv.init && std::holds_alternative<lang::StreamExpr>(lv.init->node)) {
                  SVPP_RETURN_IF_ERROR(LowerStaticStreamInit(lv, lrt, ssid, sidx, *fb, pkg_ctx));
                }
                continue;
              }
              const uint32_t slot = AddBlockLocalSlot(*fb, lv, lrt, lv_udims, sidx);
              if (lv.is_automatic || (fb->subprogram != nullptr && !lv.is_static)) {
                blk.auto_local_slots.push_back(slot);
              }
              const ir::LocalSlotMeta& lmeta = (*fb->slots)[slot];
              if (lv_udims == 0u && lmeta.hvl_kind == ir::HvlKind::kNone) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
              if (lv.init != nullptr) {
                ir::IrLvalue init_lhs = make_local_lv(slot, lmeta);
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
                    if (auto* clit = ir::GetBoxedIf<ir::CollectionLitIrExpr>(init_e->node); clit) {
                      clit->kind = ir::HvlKind::kQueue;
                    }
                  }
                }
                SVPP_RETURN_IF_ERROR(CheckStreamAssignment(init_lhs, *init_e, fb));
                blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(init_lhs),
                                             .rhs = std::move(init_e)},
                    .loc = lv.loc}));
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
          if (hint == nullptr || std::holds_alternative<lang::IndexExpr>(node.lhs->node)) {
            owned_hint = InferLhsStructTypeOwned(*node.lhs, sidx, fb);
            if (owned_hint.has_value()) hint = &(*owned_hint);
          }
          auto try_lower_cb_or_vif_arr_lval =
              [&](const lang::Expr& lx) -> std::optional<Result<ir::IrLvalue>> {
            std::vector<const lang::Expr*> idxs;
            const lang::Expr* base = &lx;
            while (const auto* ix = std::get_if<lang::IndexExpr>(&base->node)) {
              idxs.push_back(ix->index.get());
              base = ix->base.get();
            }
            std::ranges::reverse(idxs);
            const auto* mem = std::get_if<lang::MemberExpr>(&base->node);
            if (mem == nullptr) return std::nullopt;
            auto strip_p = [](std::string_view n) {
              const size_t p = n.find("#(");
              return (p == std::string_view::npos) ? n : n.substr(0, p);
            };
            auto find_if_arr = [&](std::string_view itype, const std::string& nm) -> std::optional<ArrayId> {
              if (itype.empty()) return std::nullopt;
              for (const ScopeContext& sc : scopes_)
                if (sc.elab && sc.elab->is_interface && strip_p(sc.elab->module_name) == itype)
                  if (auto aid = sc.FindDirectArray(nm)) return aid;
              return std::nullopt;
            };
            auto build_arr_lv = [&](ir::IrExprPtr obj_e, const std::string& fname,
                                    const std::string& cb_nm, uint64_t oskew,
                                    ArrayId aid) -> Result<ir::IrLvalue> {
              if (idxs.empty()) {
                return ir::IrLvalue{
                    .target = std::make_unique<ir::ObjFieldLval>(ir::ObjFieldLval{
                        .obj_expr = std::move(obj_e), .field_name = fname,
                        .clocking_skew = oskew, .clocking_name = cb_nm}),
                    .width = 64u, .is_signed = false, .four_state = false,
                    .hvl_kind = ir::HvlKind::kDynArray};
              }
              const ir::SimArray& arr = design_.arrays[aid.Index()];
              const size_t nd = arr.dims.size();
              const size_t nh = std::min(idxs.size(), nd);
              ir::IrExprPtr cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(obj_e), .field_name = fname,
                                                 .preponed_sample = false, .input_skew = oskew,
                                                 .clocking_name = cb_nm},
                  .loc = lx.loc});
              for (size_t d = 0u; d + 1u < nh; ++d) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
                cur = std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(cur),
                                                   .kind = ir::HvlKind::kFixedArrayRef,
                                                   .key_expr = std::move(ke)},
                    .loc = lx.loc});
              }
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr last_ke,
                                    LowerExpr(*idxs[nh - 1u], sidx, fb, nullptr, pkg_ctx));
              ir::IrLvalue lv{
                  .target = std::make_unique<ir::HvlIndexLval>(ir::HvlIndexLval{
                      .handle_expr = std::move(cur), .kind = ir::HvlKind::kFixedArrayRef,
                      .elem_is_real = arr.elem_is_real, .key_expr = std::move(last_ke)}),
                  .width = arr.elem_width, .is_signed = arr.elem_signed,
                  .four_state = arr.elem_four_state, .is_real = arr.elem_is_real,
                  .hvl_kind = arr.hvl_elem_kind};
              if (idxs.size() > nd) {
                SVPP_RETURN_IF_ERROR(ComposePackedIndexSelectsOntoLval(
                    lv, FindArrayElemType(aid), std::span(idxs).subspan(nd), sidx, fb, pkg_ctx,
                    lx.loc));
              }
              return lv;
            };
            auto try_scope_cb_arr = [&](size_t sc_idx, std::string_view cb_n)
                -> std::optional<Result<ir::IrLvalue>> {
              for (const ir::SimClockingBlock& cb : design_.clockings) {
                if (cb.owner_scope != scopes_[sc_idx].scope_id || cb.name != cb_n ||
                    cb.signals.contains(mem->member))
                  continue;
                const auto cait = cb.arrays.find(mem->member);
                const auto aid = (cait != cb.arrays.end()) ? std::optional<ArrayId>(cait->second)
                                                           : scopes_[sc_idx].FindDirectArray(mem->member);
                if (!aid) continue;
                if (!cb.output_skews.contains(mem->member))
                  return std::unexpected(Error::Make(ErrorCode::kElaboration,
                      fmt::format("cannot drive non-output clocking signal '{}.{}'", cb.name, mem->member), lx.loc));
                return build_arr_lv(std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::ScopeHandleIrExpr{.interface_scope = cb.owner_scope}, .loc = lx.loc}),
                    mem->member, cb.name, cb.output_skews.at(mem->member), *aid);
              }
              return std::nullopt;
            };
            if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node); inner) {
              const auto if_res = ResolveHierarchicalIfaceExpr(*inner->base, sidx, fb, true, true);
              if (if_res && !if_res->oob_error.empty())
                return std::unexpected(Error::Make(ErrorCode::kElaboration, if_res->oob_error, lx.loc));
              const std::optional<size_t> tsidx = (if_res && if_res->scope_idx)
                  ? if_res->scope_idx : ResolveHierarchicalScopeTarget(*inner->base, sidx, fb);
              if (tsidx && *tsidx < scopes_.size()) {
                if (auto r = try_scope_cb_arr(*tsidx, inner->member)) return std::move(*r);
              }
              const std::string vtype = ResolveVifInterfaceType(*inner->base, sidx, fb);
              auto aid = find_if_arr(vtype, mem->member);
              for (const ir::SimClockingBlock& cb : design_.clockings) {
                if (aid.has_value()) break;
                if (cb.name == inner->member) {
                  if (const auto it = cb.arrays.find(mem->member); it != cb.arrays.end()) aid = it->second;
                }
              }
              if (aid.has_value()) {
                if (const auto vcb = LookupVifClocking(*inner->base, inner->member, mem->member,
                                                       ClockingLookupDir::kWrite, sidx, fb)) {
                  if (auto mst = ValidateModportExprAccess(*inner->base, inner->member, true, sidx, fb, lx.loc); !mst)
                    return std::unexpected(std::move(mst).error());
                  if (vcb->direction_mismatch)
                    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                        fmt::format("cannot drive non-output clocking signal '{}.{}'", inner->member, mem->member), lx.loc));
                  auto ve = LowerExpr(*inner->base, sidx, fb, nullptr, pkg_ctx);
                  if (!ve) return std::unexpected(std::move(ve).error());
                  return build_arr_lv(std::move(*ve), mem->member, inner->member, vcb->skew, *aid);
                }
              }
            }
            if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node); bid && sidx) {
              if (auto r = try_scope_cb_arr(*sidx, bid->name)) return std::move(*r);
            }
            const std::string vtype = ResolveVifInterfaceType(*mem->base, sidx, fb);
            if (auto aid = find_if_arr(vtype, mem->member)) {
              const auto sif = ResolveHierarchicalIfaceExpr(*mem->base, sidx, fb, true, false);
              if (!sif || !sif->scope_idx.has_value()) {
                if (auto mst = ValidateModportExprAccess(*mem->base, mem->member, true, sidx, fb, lx.loc); !mst)
                  return std::unexpected(std::move(mst).error());
                auto ve = LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx);
                if (!ve) return std::unexpected(std::move(ve).error());
                return build_arr_lv(std::move(*ve), mem->member, "$vif_arr", 0u, *aid);
              }
            }
            return std::nullopt;
          };
          StructContainerLazyGuard lazy_guard{this};
          SVPP_RETURN_IF_ERROR(PrepareStructContainerLazyInit(*node.lhs, lazy_guard, sidx, fb, pkg_ctx, stmt.loc));
          ir::IrLvalue lhs;
          if (auto special_lv = try_lower_cb_or_vif_arr_lval(*node.lhs); special_lv.has_value()) {
            SVPP_ASSIGN_OR_RETURN(lhs, std::move(*special_lv));
          } else {
            SVPP_ASSIGN_OR_RETURN(lhs, LowerLvalue(*node.lhs, sidx, fb));
          }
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
          if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(lhs.target); arr && !arr->slice) {
            const bool nba = (node.kind == lang::AssignKind::kNonBlocking);
            if (arr->indices.empty()) {
              if (const auto ca = LookupConstArrayParamForExpr(*node.rhs, sidx, fb, pkg_ctx)) {
                SVPP_ASSIGN_OR_RETURN(auto blk,
                                      LowerFixedArrayFromConstParam(arr->array, *ca, nba, node.rhs->loc));
                return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
              }
            }
            if (auto sf_blk = TryLowerArrayFromStructFieldAssign(*arr, *node.rhs, nba, sidx, fb,
                                                                 pkg_ctx, stmt.loc)) {
              SVPP_ASSIGN_OR_RETURN(auto blk, std::move(*sf_blk));
              return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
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
          return WrapStructContainerLazyInit(std::move(lazy_guard.pre_stmts), std::move(asgn),
                                             stmt.loc);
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
              fb->EraseStaticArray(iv.name);
              const uint32_t slot = AddLocalSlot(
                  *fb, iv.name, lrt, ComputeStructDefaultInit(&iv.type, lrt, sidx, iv.name),
                  *EffectiveUnpackedDims(iv.type, &iv.unpacked_dims, sidx), sidx);
              if (const uint32_t udims = total_udims(iv.type, iv.unpacked_dims, lrt); udims > 0u) {
                fb->SetSlotUnpackedDims(slot, udims);
              }
              if (iv.unpacked_dims.empty()) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(iv.type, lrt, iv.init.get(), sidx, fb));
              }
              if (iv.init != nullptr) {
                ir::IrLvalue lhs = make_local_lv(slot, (*fb->slots)[slot]);
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*iv.init, sidx, fb, &lrt, pkg_ctx));
                fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(lhs),
                                             .rhs = std::move(ie)},
                    .loc = iv.loc}));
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
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cond, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::WhileIrStmt{.is_do_while = node.is_do_while, .cond = std::move(cond),
                                      .body = std::move(body)},
              .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cnt, LowerExpr(*node.count, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::RepeatIrStmt{.count = std::move(cnt), .body = std::move(body)},
              .loc = stmt.loc});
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
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr d, LowerExpr(*node.delay, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::DelayIrStmt{.delay = std::move(d), .body = std::move(body), .is_step = is_step},
              .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          // IEEE 1800-2023 §13.4.4: a detached child may execute task-legal statements.
          const bool in_fork = fb != nullptr && fb->inside_fork;
          if (fb != nullptr && fb->subprogram != nullptr && !fb->subprogram->is_task && !in_fork &&
              node.join_kind != lang::ForkJoinKind::kJoinNone) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration, "a function may only spawn fork...join_none", stmt.loc));
          }
          ir::BlockIrStmt pre_blk;
          ScopedBlockFrameGuard fork_guard(fb, node.local_imports, active_local_imports_);
          if (fb != nullptr && !node.locals.empty()) {
            for (const lang::VarDecl& lv : node.locals) {
              lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, sidx);
              NormalizeUnpackedStructLayout(lrt);
              if (TryBindLocalParam(lv, lrt, *fb, sidx.value_or(scopes_.size()))) continue;
              if (lv.type.kind == lang::BaseTypeKind::kEnum) BindLocalEnumLiterals(lrt, fb);
              fb->EraseStaticArray(lv.name);
              const uint32_t lv_udims = total_udims(lv.type, lv.unpacked_dims, lrt);
              const uint32_t slot = AddBlockLocalSlot(*fb, lv, lrt, lv_udims, sidx);
              if (lv_udims == 0u && (*fb->slots)[slot].hvl_kind == ir::HvlKind::kNone) {
                SVPP_RETURN_IF_ERROR(CheckLocalEnum(lv.type, lrt, lv.init.get(), sidx, fb));
              }
              pre_blk.auto_local_slots.push_back(slot);
              if (lv.init != nullptr) {
                ir::IrLvalue lhs = make_local_lv(slot, (*fb->slots)[slot]);
                ir::IrExprPtr rhs;
                if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node); ne != nullptr) {
                  SVPP_ASSIGN_OR_RETURN(
                      rhs, LowerNewExpr(*ne, lhs, *lv.init, sidx, fb, pkg_ctx, lv.loc));
                } else {
                  SVPP_ASSIGN_OR_RETURN(rhs, LowerExpr(*lv.init, sidx, fb, &lrt, pkg_ctx));
                }
                pre_blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(lhs),
                                             .rhs = std::move(rhs)},
                    .loc = lv.loc}));
              }
            }
          }
          ir::ForkIrStmt fk;
          fk.join_kind = (node.join_kind == lang::ForkJoinKind::kJoinAny)  ? ir::IrForkJoinKind::kJoinAny
                       : (node.join_kind == lang::ForkJoinKind::kJoinNone) ? ir::IrForkJoinKind::kJoinNone
                                                                           : ir::IrForkJoinKind::kJoin;
          for (const lang::StmtPtr& br : node.branches) {
            if (fb != nullptr) fb->inside_fork = true;
            auto child = LowerStmt(*br, sidx, fb, pkg_ctx);
            if (fb != nullptr) fb->inside_fork = in_fork;
            if (!child.has_value()) return std::unexpected(std::move(child).error());
            fk.branches.push_back(std::move(*child));
          }
          auto fk_stmt = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fk), .loc = stmt.loc});
          if (pre_blk.stmts.empty()) return fk_stmt;
          pre_blk.stmts.push_back(std::move(fk_stmt));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(pre_blk), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::TriggerStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e, LowerExpr(*node.event_expr, sidx, fb, nullptr, pkg_ctx));
          ir::TriggerEventIrStmt tr;
          tr.non_blocking = node.non_blocking;
          if (node.delay != nullptr) {
            SVPP_ASSIGN_OR_RETURN(tr.delay, LowerExpr(*node.delay, sidx, fb, nullptr, pkg_ctx));
          }
          if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node)) tr.event_sig = sr->signal;
          else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node)) tr.local_slot = lr->slot;
          else tr.event_expr = std::move(ev_e);
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tr), .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::DisableStmt>) {
          if (node.is_disable_fork) {
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::DisableForkIrStmt{}, .loc = stmt.loc});
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::DisableBlockIrStmt{.target_block = node.target_block}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cyc, LowerExpr(*node.cycles, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          const auto cb_id = ResolveCycleDelayClocking(sidx);
          const auto [clk, edge] = ResolveCycleDelayClock(sidx);
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::CycleDelayIrStmt{.cycles = std::move(cyc), .clock_sig = clk,
                                           .clock_edge = edge, .clocking_block_id = cb_id,
                                           .body = std::move(body)},
              .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          if (auto cb_ev = TryLowerClockingEventCtrl(node, sidx, fb, pkg_ctx, stmt.loc); cb_ev) {
            return std::move(*cb_ev);
          }
          ir::EventWaitIrStmt ew;
          SVPP_ASSIGN_OR_RETURN(ew.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
          const ForbidAssignmentExpr restrict_assignment(fb);
          if (!node.control.is_star && node.control.terms.size() == 1 &&
              node.control.terms[0].edge == lang::EdgeKind::kLevel) {
            if (sidx.has_value()) {
              SVPP_ASSIGN_OR_RETURN(ew.sequence_monitor,
                                    LowerSequenceEvent(*node.control.terms[0].expr, *sidx, fb));
              if (ew.sequence_monitor.has_value()) {
                return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ew), .loc = stmt.loc});
              }
            }
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e,
                                  LowerExpr(*node.control.terms[0].expr, sidx, fb, nullptr, pkg_ctx));
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node);
                sr && design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kEvent) {
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node = ir::WaitEventHandleIrStmt{.event_sig = sr->signal, .local_slot = std::nullopt,
                                                    .body = std::move(ew.body)},
                  .loc = stmt.loc});
            }
            if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node);
                lr && fb && lr->slot < fb->slots->size() &&
                (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kEvent) {
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node = ir::WaitEventHandleIrStmt{.event_sig = SignalId::Invalid(),
                                                    .local_slot = lr->slot, .body = std::move(ew.body)},
                  .loc = stmt.loc});
            }
          }
          if (node.control.is_star) {
            std::vector<SignalId> reads;
            std::vector<ArrayId> arr_reads;
            CollectStmtReads(*ew.body, reads, nullptr, &arr_reads);
            std::ranges::sort(reads), reads.erase(std::ranges::unique(reads).begin(), reads.end());
            for (SignalId rsig : reads)
              ew.events.push_back(ir::Sensitivity{.signal = rsig, .edge = ir::IrEdge::kLevel});
            std::ranges::sort(arr_reads);
            arr_reads.erase(std::ranges::unique(arr_reads).begin(), arr_reads.end());
            ew.array_events = std::move(arr_reads);
          } else {
            for (const lang::EventTerm& term : node.control.terms) {
              const ir::IrEdge e = (term.edge == lang::EdgeKind::kPosedge)  ? ir::IrEdge::kPosedge
                                 : (term.edge == lang::EdgeKind::kNegedge)  ? ir::IrEdge::kNegedge
                                 : (term.edge == lang::EdgeKind::kEdge)     ? ir::IrEdge::kEdge
                                                                            : ir::IrEdge::kLevel;
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e, LowerExpr(*term.expr, sidx, fb, nullptr, pkg_ctx));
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
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::WaitForkIrStmt{}, .loc = stmt.loc});
          }
          if (node.cond != nullptr) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr c, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr b, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::WaitCondIrStmt{.cond = std::move(c), .body = std::move(b)}, .loc = stmt.loc});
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
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::BreakIrStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ContinueStmt>) {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::ContinueIrStmt{}, .loc = stmt.loc});
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr cond, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          ir::IrStmtPtr pass_s;
          ir::IrStmtPtr fail_s;
          if (node.pass_stmt) { SVPP_ASSIGN_OR_RETURN(pass_s, LowerStmt(*node.pass_stmt, sidx, fb, pkg_ctx)); }
          if (node.fail_stmt) { SVPP_ASSIGN_OR_RETURN(fail_s, LowerStmt(*node.fail_stmt, sidx, fb, pkg_ctx)); }
          const ir::AssertKind ak =
              (node.kind == lang::ImmediateAssertStmt::Kind::kAssume) ? ir::AssertKind::kAssume
            : (node.kind == lang::ImmediateAssertStmt::Kind::kCover)  ? ir::AssertKind::kCover
                                                                      : ir::AssertKind::kAssert;
          const ir::AssertDeferKind dk =
              (node.defer_kind == lang::ImmediateAssertStmt::DeferKind::kObserved) ? ir::AssertDeferKind::kObserved
            : (node.defer_kind == lang::ImmediateAssertStmt::DeferKind::kFinal)    ? ir::AssertDeferKind::kFinal
                                                                                   : ir::AssertDeferKind::kImmediate;
          std::string label = node.label;
          if (sidx && scopes_[*sidx].parent_ctx_idx) {
            if (label.empty()) {
              const auto prefix = dk == ir::AssertDeferKind::kObserved ? "def0"
                                  : dk == ir::AssertDeferKind::kFinal  ? "final" : "imm";
              label = fmt::format("{}_assert_L{}", prefix, stmt.loc.line);
            }
            label = scopes_[*sidx].elab->full_path + "." + label;
          }
          const ScopeId assert_scope =
              (sidx && *sidx < scopes_.size()) ? scopes_[*sidx].scope_id : ScopeId::Invalid();
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = std::make_unique<ir::AssertIrStmt>(ir::AssertIrStmt{
                  .kind = ak, .defer_kind = dk, .scope = assert_scope, .label = std::move(label),
                  .cond_text = FormatAstExpr(*node.cond), .cond = std::move(cond),
                  .pass_stmt = std::move(pass_s), .fail_stmt = std::move(fail_s)}),
              .loc = stmt.loc});
        } else {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
        }
      },
      stmt.node);
}

}  // namespace svpp::frontend::detail
