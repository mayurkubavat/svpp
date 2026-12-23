/**
 * @file lower_array.cpp
 * @brief Fixed-size array bounds, aggregate array lowering, and `foreach` loop lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <limits>
#include <ranges>
#include <utility>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"

namespace svpp::frontend::detail {
namespace {

struct ArrayView {
  const ir::SimArray* array = nullptr;
  std::vector<const lang::Expr*> prefix;
  const lang::SliceExpr* slice = nullptr;
  std::vector<uint32_t> shape;
  int64_t first = 0;
  const lang::Expr* base = nullptr;
};

ir::IrExprPtr IndexLiteral(int64_t index, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32, index, true)}, .loc = loc});
}
}  // namespace

ir::IrExprPtr NormalizeFieldIndex(const lang::ResolvedStructField& field, ir::IrExprPtr index,
                                  SourceLoc loc) {
  const int32_t base = FieldIndexBase(field);
  if (base == 0) {
    return index;
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::BinaryIrExpr{
              .op = ir::IrBinaryOp::kSub, .lhs = std::move(index), .rhs = IndexLiteral(base, loc)},
      .loc = loc});
}

// IEEE 1800 §7.6. Match elements left to right in each unpacked dimension.
// A single concatenation snapshots the entire RHS before any destination
// element changes, including when the slices overlap.
std::optional<Result<Lowerer::FixedArrayPair>> Lowerer::TryLowerArrayPair(
    const lang::Expr& lhs, const lang::Expr& rhs, bool writing, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx) {
  if (!sidx) {
    return std::nullopt;
  }
  const auto identify = [&](const lang::Expr& expr, ArrayView& view) {
    view.slice = std::get_if<lang::SliceExpr>(&expr.node);
    const auto* base = view.slice ? view.slice->base.get() : &expr;
    while (const auto* index = std::get_if<lang::IndexExpr>(&base->node)) {
      view.prefix.push_back(index->index.get());
      base = index->base.get();
    }
    const auto* id = std::get_if<lang::IdentExpr>(&base->node);
    if (!id || !id->package_scope.empty() || !id->scope_chain.empty()) {
      return false;
    }
    const auto aid = LookupFrameArray(*sidx, id->name, fb);
    if (!aid) {
      return false;
    }
    view.array = &design_.arrays[aid->Index()];
    std::ranges::reverse(view.prefix);
    return view.prefix.size() < view.array->dims.size();
  };
  ArrayView dst;
  ArrayView src;
  if (!identify(lhs, dst) || !identify(rhs, src)) {
    return std::nullopt;
  }
  if (writing) {
    SVPP_RETURN_IF_ERROR(CheckProceduralArrayTarget(dst.array->id, lhs.loc));
  }
  const auto resolve = [&](ArrayView& view, SourceLoc loc) -> Status {
    const auto& dims = view.array->dims;
    for (size_t d = view.prefix.size(); d < dims.size(); ++d) {
      view.shape.push_back(dims[d].count);
    }
    const auto& dim = dims[view.prefix.size()];
    view.first = dim.left;
    if (!view.slice) {
      return {};
    }
    const auto& slice = *view.slice;
    SVPP_ASSIGN_OR_RETURN(const int64_t span, EvalStaticI64(*slice.rhs, *sidx));
    const bool descending = dim.left > dim.right;
    if (slice.kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(view.first, EvalStaticI64(*slice.lhs, *sidx));
      if (!view.array->NormalizeIndex(view.prefix.size(), view.first) ||
          !view.array->NormalizeIndex(view.prefix.size(), span) ||
          (descending ? view.first < span : view.first > span)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "invalid unpacked array slice range or direction", loc));
      }
      view.shape.front() = static_cast<uint32_t>(std::abs(view.first - span) + 1);
    } else {
      if (span <= 0 || std::cmp_greater(span, dim.count)) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "invalid indexed unpacked array slice width", loc));
      }
      view.shape.front() = static_cast<uint32_t>(span);
      view.base = slice.lhs.get();
      const bool plus = slice.kind == lang::SliceKind::kIndexedPlus;
      view.first = (descending ? span - 1 : 0) - (plus ? 0 : span - 1);
    }
    return {};
  };
  SVPP_RETURN_IF_ERROR(resolve(dst, lhs.loc));
  SVPP_RETURN_IF_ERROR(resolve(src, rhs.loc));
  if (dst.shape != src.shape) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unpacked array shapes do not match", rhs.loc));
  }
  // §§6.22.2(c-d), 7.6. Packed integral elements may be spelled differently
  // (e.g. byte and bit signed [7:0]). A real is never an integral type.
  const auto element_kind = [&](const ir::SimArray& arr) {
    const auto& types = scopes_[arr.scope.Index()].array_elem_types;
    if (const auto it = types.find(arr.name); it != types.end()) {
      const auto& type = it->second;
      if (!type.is_packed || !type.enum_members.empty() || type.kind == lang::BaseTypeKind::kReal ||
          type.kind == lang::BaseTypeKind::kString || type.kind == lang::BaseTypeKind::kChandle ||
          type.kind == lang::BaseTypeKind::kEvent) {
        return type.kind;
      }
    }
    return lang::BaseTypeKind::kLogic;
  };
  if (dst.array->elem_width != src.array->elem_width ||
      dst.array->elem_signed != src.array->elem_signed ||
      dst.array->elem_four_state != src.array->elem_four_state ||
      element_kind(*dst.array) != element_kind(*src.array)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "unpacked array element types are not equivalent", rhs.loc));
  }
  uint32_t width = dst.array->elem_width;
  for (const auto size : dst.shape) {
    if (!size || width > std::numeric_limits<uint32_t>::max() / size) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "unpacked array width overflow", lhs.loc));
    }
    width *= size;
  }
  FixedArrayPair pair;
  const auto expand = [&](const ArrayView& view, bool target, ir::IrExprPtr& result,
                          SourceLoc loc) -> Status {
    const auto& arr = *view.array;
    ir::ConcatIrExpr read;
    ir::ConcatLval write;
    // Concatenation operands and destinations are evaluated in declaration
    // order. Save each procedural index on its first use so calls, increments
    // and reads of the destination are not repeated for every element.
    std::vector<std::optional<uint32_t>> index_slots(view.prefix.size() + 1);
    const auto lower_index = [&](const lang::Expr& index, size_t depth) -> Result<ir::IrExprPtr> {
      auto& slot = index_slots[depth];
      if (slot) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node =
                           ir::LocalReadExpr{
                               .slot = *slot, .width = 64, .is_signed = true, .four_state = true},
                       .loc = index.loc});
      }
      SVPP_ASSIGN_OR_RETURN(auto value, LowerExpr(index, sidx, fb, nullptr, pkg_ctx));
      if (!fb || !fb->slots || width == arr.elem_width ||
          std::holds_alternative<ir::ConstExpr>(value->node)) {
        return value;
      }
      slot = static_cast<uint32_t>(fb->slots->size());
      fb->slots->push_back(ir::LocalSlotMeta{.name = fmt::format("$array_index_{}", *slot),
                                             .width = 64,
                                             .is_signed = true,
                                             .four_state = true,
                                             .init_val = Logic4::AllX(64)});
      auto local = std::make_unique<ir::IrLvalue>(ir::IrLvalue{
          .target =
              ir::LocalLval{.slot = *slot, .width = 64, .is_signed = true, .four_state = true},
          .width = 64,
          .is_signed = true,
          .four_state = true});
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::AssignmentIrExpr{.lhs = std::move(local), .rhs = std::move(value)},
                     .loc = index.loc});
    };
    const auto walk = [&](auto&& self, std::vector<int64_t>& path) -> Status {
      if (path.size() < view.shape.size()) {
        const auto& dim = arr.dims[view.prefix.size() + path.size()];
        const auto count = view.shape[path.size()];
        const int64_t start = path.empty() ? view.first : dim.left;
        for (uint32_t i = 0; i < count; ++i) {
          path.push_back(start + (dim.left > dim.right ? -1LL : 1LL) * i);
          SVPP_RETURN_IF_ERROR(self(self, path));
          path.pop_back();
        }
        return {};
      }
      std::vector<ir::IrExprPtr> indices;
      for (const auto* index : view.prefix) {
        SVPP_ASSIGN_OR_RETURN(auto lowered, lower_index(*index, indices.size()));
        indices.push_back(std::move(lowered));
      }
      for (size_t i = 0; i < path.size(); ++i) {
        auto index = IndexLiteral(path[i], loc);
        if (i == 0 && view.base) {
          SVPP_ASSIGN_OR_RETURN(auto first, lower_index(*view.base, view.prefix.size()));
          index = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::BinaryIrExpr{
                      .op = ir::IrBinaryOp::kAdd, .lhs = std::move(first), .rhs = std::move(index)},
              .loc = loc});
        }
        indices.push_back(std::move(index));
      }
      if (target) {
        write.parts.push_back(ir::IrLvalue{.target = ir::ArrayLval{.array = arr.id,
                                                                   .indices = std::move(indices),
                                                                   .slice = std::nullopt},
                                           .width = arr.elem_width,
                                           .is_signed = arr.elem_signed,
                                           .four_state = arr.elem_four_state});
      } else {
        read.parts.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ArrayReadExpr{.array = arr.id, .indices = std::move(indices)},
                       .loc = loc}));
      }
      return {};
    };
    std::vector<int64_t> path;
    SVPP_RETURN_IF_ERROR(walk(walk, path));
    if (target) {
      pair.target = ir::IrLvalue{.target = std::move(write),
                                 .width = width,
                                 .is_signed = false,
                                 .four_state = arr.elem_four_state};
    } else {
      result = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(read), .loc = loc});
    }
    return {};
  };
  SVPP_RETURN_IF_ERROR(expand(dst, writing, pair.left, lhs.loc));
  SVPP_RETURN_IF_ERROR(expand(src, false, pair.right, rhs.loc));
  return pair;
}

std::optional<ArrayId> Lowerer::LookupFrameArray(size_t sidx, const std::string& name,
                                                 const LocalFrameBuilder* fb) const {
  if (fb) {
    if (fb->slot_by_name.contains(name) || fb->static_signals.contains(name)) {
      return std::nullopt;
    }
    if (const auto it = fb->static_arrays.find(name); it != fb->static_arrays.end()) {
      return it->second;
    }
  }
  return LookupScopeArray(sidx, name);
}

Result<ir::ArrayDimInfo> Lowerer::FixedArrayBounds(const lang::RangeDim& dim, size_t sidx,
                                                   SourceLoc loc) const {
  if (!dim.msb ||
      (dim.kind != lang::RangeDim::Kind::kSize && dim.kind != lang::RangeDim::Kind::kRange)) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "invalid unpacked dimension", loc));
  }
  SVPP_ASSIGN_OR_RETURN(int64_t left, EvalStaticI64(*dim.msb, sidx));
  int64_t right = 0;
  if (dim.lsb) {
    SVPP_ASSIGN_OR_RETURN(right, EvalStaticI64(*dim.lsb, sidx));
  } else {
    if (left <= 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "invalid unpacked array size", loc));
    }
    right = left - 1;
    left = 0;
  }
  if (!std::in_range<int32_t>(left) || !std::in_range<int32_t>(right) ||
      !std::in_range<uint32_t>(std::abs(left - right) + 1)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unpacked array bounds overflow", loc));
  }
  return ir::ArrayDimInfo{.left = static_cast<int32_t>(left),
                          .right = static_cast<int32_t>(right),
                          .count = static_cast<uint32_t>(std::abs(left - right) + 1)};
}

// Package and class-static symbols resolve through SignalId. Allocate fixed slots in
// the same array arena used for automatic variables while preserving declared bounds.
void Lowerer::BindStaticProcessArray(ir::SimSignal& signal, const lang::RangeDim& dim,
                                     size_t sidx) {
  if (signal.hvl_elem_kind != ir::HvlKind::kProcess ||
      (signal.hvl_kind != ir::HvlKind::kProcess && signal.hvl_kind != ir::HvlKind::kNone)) {
    return;
  }
  auto bounds = FixedArrayBounds(dim, sidx, signal.loc);
  if (!bounds) {
    RecordLowerError(bounds.error());
    return;
  }
  signal.fixed_array_size = bounds->count;
  signal.fixed_array_lo = std::min(bounds->left, bounds->right);
  signal.fixed_array_descending = bounds->left > bounds->right;
  signal.hvl_kind = ir::HvlKind::kDynArray;
  signal.width = signal.hvl_elem_width = 64u;
  signal.is_signed = signal.hvl_elem_signed = false;
  signal.four_state = false;
  signal.init_val = Logic4::Zero(64, false);
}

// Static block-local arrays use the same backing store as instance arrays,
// with a lexical binding so their names disappear at block exit.
Result<bool> Lowerer::BindBlockArray(const lang::VarDecl& var, lang::ResolvedType type, size_t sidx,
                                     LocalFrameBuilder& fb, ir::BlockIrStmt& block) {
  lang::ElaboratedSignal signal;
  uint32_t total = 1;
  for (const auto& d : var.unpacked_dims) {
    if (!d.msb ||
        (d.kind != lang::RangeDim::Kind::kSize && d.kind != lang::RangeDim::Kind::kRange)) {
      return false;
    }
    SVPP_ASSIGN_OR_RETURN(const auto bounds, FixedArrayBounds(d, sidx, var.loc));
    if (bounds.count > std::numeric_limits<uint32_t>::max() / total) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "unpacked array bounds overflow", var.loc));
    }
    total *= bounds.count;
    signal.unpacked_dims.push_back(lang::ResolvedUnpackedDim{
        .kind = d.kind, .left = bounds.left, .right = bounds.right, .count = bounds.count});
  }
  // The SDK reports field widths per element. Give each unpacked member
  // its own storage before calculating the enclosing structure offsets.
  if (!type.is_union && !type.is_packed) {
    uint32_t offset = 0;
    for (auto& field : std::views::reverse(type.struct_fields)) {
      field.lsb_offset = offset;
      if (!field.unpacked_dims.empty()) {
        if (field.unpacked_dims.size() != 1 || !field.unpacked_dims.front().count) {
          return false;
        }
        const auto count = field.unpacked_dims.front().count;
        if (field.width > (std::numeric_limits<uint32_t>::max() - offset) / count) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "structure field width overflow", var.loc));
        }
        field.packed_elem_width = field.width;
        field.width *= count;
      }
      if (field.width > std::numeric_limits<uint32_t>::max() - offset) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "structure width overflow", var.loc));
      }
      offset += field.width;
    }
    type.width = offset;
  }
  signal.name = fmt::format("__blk_static_{}_{}", design_.arrays.size(), var.name);
  signal.type = type;
  signal.loc = var.loc;
  AllocateSignalOrArray(sidx, signal, false);
  const auto it = scopes_[sidx].arrays.find(signal.name);
  if (it == scopes_[sidx].arrays.end()) {
    return false;
  }
  const ArrayId id = it->second;
  fb.slot_by_name.erase(var.name);
  fb.type_by_name.erase(var.name);
  fb.static_signals.erase(var.name);
  fb.static_arrays.insert_or_assign(var.name, id);
  fb.static_types.insert_or_assign(var.name, std::move(type));
  if (var.init) {
    const auto* pat = std::get_if<lang::AssignPatternExpr>(&var.init->node);
    if (!pat) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "expected array initializer pattern", var.loc));
    }
    // §6.21. Explicit static initializers run once before user processes,
    // even if their declaring block is entered repeatedly or never entered.
    if (var.is_static) {
      ir::SimProcess init{
          .scope = scopes_[sidx].scope_id, .kind = ir::SimProcessKind::kInitial, .loc = var.loc};
      LocalFrameBuilder frame{.assignment_forbidden = true,
                              .slots = &init.locals,
                              .static_signals = fb.static_signals,
                              .static_arrays = fb.static_arrays,
                              .static_types = fb.static_types};
      SVPP_ASSIGN_OR_RETURN(auto body,
                            LowerFixedArrayPattern(id, *pat, sidx, &frame, "", false, var.loc));
      init.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(body), .loc = var.loc});
      static_stream_inits_.push_back(std::move(init));
    } else {
      SVPP_ASSIGN_OR_RETURN(auto init,
                            LowerFixedArrayPattern(id, *pat, sidx, &fb, "", false, var.loc));
      block.stmts.push_back(
          std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(init), .loc = var.loc}));
    }
  }
  return true;
}

Result<ir::IrExprPtr> Lowerer::LowerArrayField(const lang::AssignPatternExpr& pattern,
                                               const lang::ResolvedStructField& field,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  const auto& dim = field.unpacked_dims.front();
  SVPP_ASSIGN_OR_RETURN(
      auto values,
      BindPositionalPattern(pattern, dim.count, "array member", loc, [&](const lang::Expr& e) {
        return EvalStaticI64(e, sidx.value_or(0));
      }));
  if (dim.left < dim.right) {
    std::ranges::reverse(values);
  }
  ir::ConcatIrExpr cat;
  for (const auto* value : values) {
    SVPP_ASSIGN_OR_RETURN(auto expr, LowerExpr(*value, sidx, fb, nullptr, pkg_ctx));
    cat.parts.push_back(std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::CastIrExpr{.target_width = field.packed_elem_width,
                                          .target_signed = field.is_signed,
                                          .operand = std::move(expr)},
                   .loc = loc}));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

Result<ir::IrStmtPtr> Lowerer::LowerForeachStmt(const lang::ForeachStmt& node,
                                                std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                const std::string& pkg_ctx, SourceLoc loc) {
  if (node.array_expr == nullptr || node.loop_vars.empty() || fb == nullptr) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  SVPP_RETURN_IF_ERROR(ValidateForeachTargetDims(node, sidx, fb, pkg_ctx, loc));
  size_t effective_ndims = node.loop_vars.size();
  while (effective_ndims > 0u && node.loop_vars[effective_ndims - 1u].empty()) {
    --effective_ndims;
  }
  if (effective_ndims == 0u) {
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = loc});
  }
  struct FrameScopeGuard {
    LocalFrameBuilder* fb;
    decltype(fb->slot_by_name) slots;
    decltype(fb->type_by_name) types;
    bool active = true;
    void Restore() {
      if (active) {
        fb->slot_by_name = std::move(slots);
        fb->type_by_name = std::move(types);
        active = false;
      }
    }
    ~FrameScopeGuard() { Restore(); }
  };
  FrameScopeGuard frame_guard{fb, fb->slot_by_name, fb->type_by_name};

  auto mk_lv = [](uint32_t slot) {
    return ir::IrLvalue{.target = ir::LocalLval{.slot = slot, .width = 32, .is_signed = true},
                        .width = 32,
                        .is_signed = true};
  };
  auto mk_rd = [&](uint32_t slot) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::LocalReadExpr{.slot = slot, .width = 32, .is_signed = true}, .loc = loc});
  };
  auto build_fixed_for = [&](uint32_t slot, int64_t left, int64_t right,
                             ir::IrStmtPtr inner_body) -> ir::IrStmtPtr {
    const bool asc = (left <= right);
    ir::ForIrStmt fs;
    fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot), .rhs = IndexLiteral(left, loc)}, .loc = loc}));
    fs.cond = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kLe : ir::IrBinaryOp::kGe,
                                            .lhs = mk_rd(slot),
                                            .rhs = IndexLiteral(right, loc)},
                   .loc = loc});
    fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::BinaryIrExpr{.op = asc ? ir::IrBinaryOp::kAdd
                                                                        : ir::IrBinaryOp::kSub,
                                                              .lhs = mk_rd(slot),
                                                              .rhs = IndexLiteral(1, loc)},
                                     .loc = loc})},
        .loc = loc}));
    fs.body = std::move(inner_body);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
  };
  auto build_index_for = [&](uint32_t slot, ir::IrExprPtr coll_e,
                             ir::IrStmtPtr inner_body) -> ir::IrStmtPtr {
    ir::ForIrStmt fs;
    fs.init.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot), .rhs = IndexLiteral(0, loc)}, .loc = loc}));
    fs.cond = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kLt,
                                 .lhs = mk_rd(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::HvlMethodCallIrExpr{.receiver = std::move(coll_e),
                                                                     .method = "__foreach_size"},
                                     .loc = loc})},
        .loc = loc});
    fs.step.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.lhs = mk_lv(slot),
                                 .rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                     .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                                              .lhs = mk_rd(slot),
                                                              .rhs = IndexLiteral(1, loc)},
                                     .loc = loc})},
        .loc = loc}));
    fs.body = std::move(inner_body);
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = loc});
  };

  lang::ResolvedType int_rt;
  int_rt.kind = lang::BaseTypeKind::kInt;
  int_rt.width = 32;
  int_rt.is_signed = true;

  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr arr_e,
                        LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
  // IEEE 1800-2023 §12.7.3: Fixed-size unpacked arrays (`SimArray`) iterate each dimension from
  // `left` to `right` inclusive (ascending `+1` or descending `-1`), supporting multi-dim
  // `foreach`.
  if (const auto* ar = std::get_if<ir::ArrayReadExpr>(&arr_e->node);
      ar != nullptr && ar->indices.empty() && ar->array.IsValid() &&
      ar->array.Index() < design_.arrays.size()) {
    const ir::SimArray& sim_arr = design_.arrays[ar->array.Index()];
    const size_t ndims = std::min(effective_ndims, sim_arr.dims.size());
    std::vector<std::optional<uint32_t>> dim_slots(ndims, std::nullopt);
    for (size_t d = 0u; d < ndims; ++d) {
      if (!node.loop_vars[d].empty()) {
        dim_slots[d] = fb->AddSlot(node.loop_vars[d], int_rt, Logic4::Zero(32, true));
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
    frame_guard.Restore();
    for (size_t rd = ndims; rd > 0u; --rd) {
      const size_t d = rd - 1u;
      if (dim_slots[d].has_value()) {
        cur_body = build_fixed_for(*dim_slots[d], sim_arr.dims[d].left, sim_arr.dims[d].right,
                                   std::move(cur_body));
      }
    }
    return cur_body;
  }

  // General N-dimensional HVL / class-field / associative-array / packed-element `foreach`.
  struct ForeachDimSpec {
    ir::HvlKind kind = ir::HvlKind::kNone;
    bool has_fixed_bounds = false;
    int64_t left = 0;
    int64_t right = 0;
    bool key_is_string = false;
    ClassId key_class_id = ClassId::Invalid();
    std::optional<uint32_t> key_enum_id;
  };
  auto set_fixed_bounds = [](ForeachDimSpec& ds, uint32_t sz, int64_t lo, bool desc) {
    if (sz > 0u) {
      ds.has_fixed_bounds = true;
      const int64_t hi = lo + static_cast<int64_t>(sz) - 1;
      ds.left = desc ? hi : lo;
      ds.right = desc ? lo : hi;
    }
  };
  std::vector<ForeachDimSpec> dim_specs;
  size_t prefix_depth = 0u;
  const lang::Expr* root_e = node.array_expr.get();
  while (const auto* ix = std::get_if<lang::IndexExpr>(&root_e->node)) {
    ++prefix_depth;
    root_e = ix->base.get();
  }
  const ir::ClassFieldMeta* fm = nullptr;
  if (const auto* id = std::get_if<lang::IdentExpr>(&root_e->node);
      id != nullptr && id->scope_chain.empty() && id->package_scope.empty()) {
    const bool shadowed = fb->slot_by_name.contains(id->name) ||
                          fb->static_signals.contains(id->name) ||
                          fb->static_arrays.contains(id->name);
    if (!shadowed && current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (!cdef.static_fields.contains(id->name)) {
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          fm = &cdef.fields[fit->second];
        }
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&root_e->node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        fm = &cdef->fields[fit->second];
      }
    }
  }
  auto push_hvl_dim = [&](ir::HvlKind hk, uint32_t sz, int64_t lo, bool desc, bool kstr,
                          ClassId kcid, std::optional<uint32_t> keid, ir::HvlKind elem_hk) {
    ForeachDimSpec ds{.kind = hk, .key_is_string = kstr, .key_class_id = kcid, .key_enum_id = keid};
    if (hk == ir::HvlKind::kDynArray) {
      set_fixed_bounds(ds, sz, lo, desc);
    }
    dim_specs.push_back(std::move(ds));
    if (elem_hk != ir::HvlKind::kNone) {
      dim_specs.push_back(ForeachDimSpec{.kind = elem_hk});
    }
  };
  if (fm != nullptr) {
    if (!fm->unpacked_dims.empty()) {
      for (size_t d = prefix_depth; d < fm->unpacked_dims.size(); ++d) {
        const ir::ClassFieldDim& fd = fm->unpacked_dims[d];
        push_hvl_dim(fd.kind, fd.fixed_size, fd.fixed_lo, fd.fixed_descending, fd.key_is_string,
                     fd.key_class_id, fd.key_enum_id, ir::HvlKind::kNone);
      }
    } else if (prefix_depth == 0u &&
               (fm->is_array || fm->hvl_kind == ir::HvlKind::kQueue ||
                fm->hvl_kind == ir::HvlKind::kDynArray ||
                fm->hvl_kind == ir::HvlKind::kAssocArray || fm->hvl_kind == ir::HvlKind::kString)) {
      push_hvl_dim(fm->is_array ? ir::HvlKind::kDynArray : fm->hvl_kind, fm->fixed_array_size,
                   fm->fixed_array_lo, fm->fixed_array_descending, fm->hvl_key_is_string,
                   fm->hvl_key_class_id, fm->hvl_key_enum_id, fm->hvl_elem_kind);
    }
    if (fm->packed_dim_count > 0u) {
      dim_specs.push_back(ForeachDimSpec{.kind = ir::HvlKind::kNone,
                                         .has_fixed_bounds = true,
                                         .left = fm->elem_msb,
                                         .right = fm->elem_lsb});
    }
  } else if (const auto assoc = TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx);
             assoc.has_value()) {
    push_hvl_dim(ir::HvlKind::kAssocArray, 0u, 0, false, assoc->is_string, assoc->key_class_id,
                 assoc->key_enum_id, assoc->elem_kind);
  } else if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arr_e->node);
             sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
    const ir::SimSignal& s = design_.signals[sr->signal.Index()];
    if (s.hvl_kind != ir::HvlKind::kNone) {
      push_hvl_dim(s.hvl_kind, s.fixed_array_size, s.fixed_array_lo, s.fixed_array_descending,
                   s.hvl_key_is_string, s.hvl_key_class_id, s.hvl_key_enum_id, s.hvl_elem_kind);
    } else if (s.width > 1u || s.msb != 0 || s.lsb != 0) {
      dim_specs.push_back(ForeachDimSpec{
          .kind = ir::HvlKind::kNone, .has_fixed_bounds = true, .left = s.msb, .right = s.lsb});
    }
  } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arr_e->node);
             lr != nullptr && lr->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[lr->slot];
    if (lm.hvl_kind != ir::HvlKind::kNone) {
      push_hvl_dim(lm.hvl_kind, lm.fixed_array_size, lm.fixed_array_lo, lm.fixed_array_descending,
                   lm.hvl_key_is_string, lm.hvl_key_class_id, lm.hvl_key_enum_id, lm.hvl_elem_kind);
    }
  }
  while (dim_specs.size() < effective_ndims) {
    dim_specs.push_back(
        ForeachDimSpec{.kind = dim_specs.empty() ? ir::HvlKind::kDynArray : ir::HvlKind::kQueue});
  }

  constexpr std::string_view kOmitDynErr =
      "cannot omit outer foreach loop variable before dynamically-sized inner dimension "
      "(IEEE 1800-2023 §12.7.3)";
  bool saw_omitted = false;
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty()) {
      saw_omitted = true;
    } else if (saw_omitted && !dim_specs[d].has_fixed_bounds) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
    }
  }

  std::vector<std::optional<uint32_t>> dim_slots(effective_ndims, std::nullopt);
  std::vector<uint32_t> slot_widths(effective_ndims, 32u);
  std::vector<bool> slot_signed(effective_ndims, true);
  std::vector<ir::HvlKind> slot_hk(effective_ndims, ir::HvlKind::kNone);
  std::vector<ClassId> slot_cid(effective_ndims, ClassId::Invalid());
  for (size_t d = 0u; d < effective_ndims; ++d) {
    if (node.loop_vars[d].empty()) {
      continue;
    }
    const std::string& vname = node.loop_vars[d];
    const ForeachDimSpec& ds = dim_specs[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      lang::ResolvedType krt;
      ir::HvlKind khk = ir::HvlKind::kNone;
      ClassId kcid = ClassId::Invalid();
      bool ksgn = true;
      if (ds.key_is_string) {
        krt.kind = lang::BaseTypeKind::kString;
        krt.width = 64u;
        krt.is_signed = false;
        khk = ir::HvlKind::kString;
        ksgn = false;
      } else if (ds.key_class_id.IsValid() && ds.key_class_id.Index() < design_.classes.size()) {
        krt.kind = lang::BaseTypeKind::kNamed;
        krt.type_name = design_.classes[ds.key_class_id.Index()].name;
        krt.width = 64u;
        krt.is_signed = false;
        khk = ir::HvlKind::kClassObject;
        kcid = ds.key_class_id;
        ksgn = false;
      } else {
        krt.kind = lang::BaseTypeKind::kInt;
        krt.width = 64u;
        krt.is_signed = true;
      }
      dim_slots[d] = fb->AddSlot(vname, krt, Logic4::Zero(64u, ksgn), khk, kcid, ds.key_enum_id);
      slot_widths[d] = 64u;
      slot_signed[d] = ksgn;
      slot_hk[d] = khk;
      slot_cid[d] = kcid;
    } else {
      dim_slots[d] = fb->AddSlot(vname, int_rt, Logic4::Zero(32u, true));
    }
  }
  SVPP_ASSIGN_OR_RETURN(ir::IrStmtPtr cur_body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
  frame_guard.Restore();

  auto build_coll_at = [&](size_t depth) -> Result<ir::IrExprPtr> {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll,
                          LowerExpr(*node.array_expr, sidx, fb, nullptr, pkg_ctx));
    for (size_t k = 0u; k < depth; ++k) {
      if (!dim_slots[k].has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(kOmitDynErr), loc));
      }
      const ir::HvlKind kk =
          (dim_specs[k].kind != ir::HvlKind::kNone) ? dim_specs[k].kind : ir::HvlKind::kDynArray;
      const ir::HvlKind nk =
          (k + 1u < dim_specs.size()) ? dim_specs[k + 1u].kind : ir::HvlKind::kNone;
      coll = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::HvlIndexReadIrExpr{.handle_expr = std::move(coll),
                                         .kind = kk,
                                         .elem_kind = nk,
                                         .key_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                             .node = ir::LocalReadExpr{.slot = *dim_slots[k],
                                                                       .width = slot_widths[k],
                                                                       .is_signed = slot_signed[k],
                                                                       .four_state = false},
                                             .loc = loc})},
          .loc = loc});
    }
    return coll;
  };

  for (size_t rd = effective_ndims; rd > 0u; --rd) {
    const size_t d = rd - 1u;
    if (!dim_slots[d].has_value()) {
      continue;
    }
    const uint32_t slot = *dim_slots[d];
    const ForeachDimSpec& ds = dim_specs[d];
    if (ds.kind == ir::HvlKind::kAssocArray) {
      auto mk_iter = [&](std::string method) -> Result<ir::IrExprPtr> {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll, build_coll_at(d));
        ir::HvlMethodCallIrExpr mc;
        mc.receiver = std::move(coll);
        mc.method = std::move(method);
        mc.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::LocalReadExpr{.slot = slot,
                                                 .width = slot_widths[d],
                                                 .is_signed = slot_signed[d],
                                                 .four_state = false},
                       .loc = loc}));
        mc.arg_lvals.emplace_back(ir::IrLvalue{.target = ir::LocalLval{.slot = slot,
                                                                       .width = slot_widths[d],
                                                                       .is_signed = slot_signed[d],
                                                                       .four_state = false},
                                               .width = slot_widths[d],
                                               .is_signed = slot_signed[d],
                                               .hvl_kind = slot_hk[d],
                                               .class_id = slot_cid[d]});
        return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
      };
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr first_call, mk_iter("first"));
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr next_call, mk_iter("next"));
      auto loop = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::WhileIrStmt{
                  .is_do_while = true, .cond = std::move(next_call), .body = std::move(cur_body)},
          .loc = loc});
      cur_body = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::IfIrStmt{.cond = std::move(first_call), .then_branch = std::move(loop)},
          .loc = loc});
    } else if (ds.has_fixed_bounds) {
      cur_body = build_fixed_for(slot, ds.left, ds.right, std::move(cur_body));
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr coll, build_coll_at(d));
      cur_body = build_index_for(slot, std::move(coll), std::move(cur_body));
    }
  }
  return cur_body;
}

}  // namespace svpp::frontend::detail
