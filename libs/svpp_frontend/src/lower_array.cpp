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
    const ClassConstArrayParam* ca = nullptr;
    if (!pat) {
      if (const auto* rid = std::get_if<lang::IdentExpr>(&var.init->node); rid != nullptr) {
        ca = LookupClassConstArrayParam(*rid, sidx, &fb);
      }
    }
    if (!pat && !ca) {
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
                            pat ? LowerFixedArrayPattern(id, *pat, sidx, &frame, "", false, var.loc)
                                : LowerFixedArrayFromConstParam(id, *ca, false, var.loc));
      init.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(body), .loc = var.loc});
      static_stream_inits_.push_back(std::move(init));
    } else {
      SVPP_ASSIGN_OR_RETURN(auto init,
                            pat ? LowerFixedArrayPattern(id, *pat, sidx, &fb, "", false, var.loc)
                                : LowerFixedArrayFromConstParam(id, *ca, false, var.loc));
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

}  // namespace svpp::frontend::detail
