/**
 * @file lower_array.cpp
 * @brief Fixed-size array bounds, aggregate array lowering, and `foreach` loop lowering.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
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

constexpr uint64_t kMaxUnpackedStructBits = 1'048'576u;
// Non-union struct fields never use `tag_index` (reserved exclusively for `union tagged`).
// Tag scaled fixed unpacked-array fields explicitly so `NormalizeUnpackedStructLayout` is
// strictly idempotent without width/dimension heuristics (e.g. `int [3:0] arr[4]`).
constexpr uint32_t kUnpackedArrayNormalizedTag = 0x554E504Bu;

bool NormalizeUnpackedStructFields(std::vector<lang::ResolvedStructField>& fields,
                                   uint32_t& out_width) noexcept {
  for (lang::ResolvedStructField& sf : fields) {
    uint32_t nested_sub_w = 0u;
    const bool normalized_nested = !sf.sub_fields.empty() && !sf.is_packed && !sf.is_union &&
                                   NormalizeUnpackedStructFields(sf.sub_fields, nested_sub_w);
    if (normalized_nested && sf.unpacked_dims.empty()) {
      sf.width = nested_sub_w;
    }
    if (sf.unpacked_dims.empty()) {
      continue;
    }
    bool all_fixed = true;
    uint64_t total_elems = 1u;
    for (const lang::ResolvedUnpackedDim& d : sf.unpacked_dims) {
      if ((d.kind != lang::RangeDim::Kind::kRange && d.kind != lang::RangeDim::Kind::kSize) ||
          d.count == 0u) {
        all_fixed = false;
        break;
      }
      if (total_elems > kMaxUnpackedStructBits / d.count) {
        all_fixed = false;
        break;
      }
      total_elems *= d.count;
    }
    if (!all_fixed) {
      const auto dk = sf.unpacked_dims[0].kind;
      if (dk == lang::RangeDim::Kind::kQueue || dk == lang::RangeDim::Kind::kDynamic ||
          dk == lang::RangeDim::Kind::kAssociative) {
        uint32_t elem_w = sf.width;
        if (normalized_nested) {
          elem_w = nested_sub_w;
        } else if (sf.tag_index == kUnpackedArrayNormalizedTag && sf.packed_elem_width > 0u) {
          elem_w = sf.packed_elem_width;
        }
        sf.packed_elem_width = elem_w;
        sf.width = 64u;
        sf.tag_index = kUnpackedArrayNormalizedTag;
      }
      continue;
    }
    uint32_t elem_w = sf.width;
    if (normalized_nested) {
      elem_w = nested_sub_w;
    } else if (sf.tag_index == kUnpackedArrayNormalizedTag && sf.packed_elem_width > 0u) {
      elem_w = sf.packed_elem_width;
    }
    if (elem_w == 0u || static_cast<uint64_t>(elem_w) > kMaxUnpackedStructBits / total_elems) {
      continue;
    }
    sf.packed_elem_width = elem_w;
    sf.width = static_cast<uint32_t>(static_cast<uint64_t>(elem_w) * total_elems);
    sf.tag_index = kUnpackedArrayNormalizedTag;
  }

  uint64_t total_offset = 0u;
  for (lang::ResolvedStructField& sf : std::views::reverse(fields)) {
    if (total_offset > kMaxUnpackedStructBits || sf.width > kMaxUnpackedStructBits - total_offset) {
      return false;
    }
    sf.lsb_offset = static_cast<uint32_t>(total_offset);
    total_offset += sf.width;
  }
  out_width = static_cast<uint32_t>(total_offset);
  return true;
}

bool ItemIsNestedPattern(const lang::PatternItem& item) noexcept {
  if (item.value == nullptr) {
    return false;
  }
  if (std::holds_alternative<lang::AssignPatternExpr>(item.value->node)) {
    return true;
  }
  if (item.is_replication) {
    if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
        rep != nullptr && !rep->elements.empty()) {
      return std::ranges::all_of(rep->elements, [](const lang::ExprPtr& e) {
        return e != nullptr && std::holds_alternative<lang::AssignPatternExpr>(e->node);
      });
    }
  }
  return false;
}

bool PatternHasStructFieldKey(const lang::AssignPatternExpr& pat,
                              const std::vector<lang::ResolvedStructField>& sub_fields) {
  if (sub_fields.empty() || pat.items.empty()) {
    return false;
  }
  for (const lang::PatternItem& item : pat.items) {
    if (!item.key.has_value() || *item.key == "default") {
      continue;
    }
    for (const lang::ResolvedStructField& sf : sub_fields) {
      if (sf.name == *item.key) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

void NormalizeUnpackedStructLayout(lang::ResolvedType& rt) noexcept {
  if (rt.is_packed || rt.is_union || rt.struct_fields.empty()) {
    return;
  }
  uint32_t total_w = 0u;
  if (!NormalizeUnpackedStructFields(rt.struct_fields, total_w)) {
    return;
  }
  rt.width = (total_w > 0u) ? total_w : 1u;
  rt.msb = (rt.width > 0u) ? static_cast<int32_t>(rt.width - 1u) : 0;
  rt.lsb = 0;
}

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
    if (const auto* type = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
        type != nullptr) {
      if (!type->is_packed || !type->enum_members.empty() ||
          type->kind == lang::BaseTypeKind::kReal || type->kind == lang::BaseTypeKind::kString ||
          type->kind == lang::BaseTypeKind::kChandle || type->kind == lang::BaseTypeKind::kEvent) {
        return type->kind;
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
        write.parts.push_back(ir::IrLvalue{
            .target = std::make_unique<ir::ArrayLval>(ir::ArrayLval{
                .array = arr.id, .indices = std::move(indices), .slice = std::nullopt}),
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
      MarkNonLocalRef();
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
  const auto* td_udims =
      type.unpacked_dims.empty() ? EffectiveUnpackedDims(var.type, nullptr, sidx) : nullptr;
  for (const auto* dims : {&var.unpacked_dims, td_udims}) {
    if (dims == nullptr) {
      continue;
    }
    for (const auto& d : *dims) {
      if (!d.msb ||
          (d.kind != lang::RangeDim::Kind::kSize && d.kind != lang::RangeDim::Kind::kRange)) {
        return false;
      }
      SVPP_ASSIGN_OR_RETURN(const auto b, FixedArrayBounds(d, sidx, var.loc));
      signal.unpacked_dims.push_back(lang::ResolvedUnpackedDim{
          .kind = d.kind, .left = b.left, .right = b.right, .count = b.count});
    }
  }
  signal.unpacked_dims.insert(signal.unpacked_dims.end(), type.unpacked_dims.begin(),
                              type.unpacked_dims.end());
  type.unpacked_dims.clear();
  uint32_t total = 1;
  for (const auto& d : signal.unpacked_dims) {
    if ((d.kind != lang::RangeDim::Kind::kSize && d.kind != lang::RangeDim::Kind::kRange) ||
        d.count == 0u) {
      return false;
    }
    if (d.count > std::numeric_limits<uint32_t>::max() / total) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "unpacked array bounds overflow", var.loc));
    }
    total *= d.count;
  }
  if (signal.unpacked_dims.empty()) {
    return false;
  }
  // The SDK reports field widths per element. Give each unpacked member
  // its own storage before calculating the enclosing structure offsets.
  if (!type.is_union && !type.is_packed) {
    for (const auto& field : type.struct_fields) {
      for (const auto& ud : field.unpacked_dims) {
        if ((ud.kind != lang::RangeDim::Kind::kRange && ud.kind != lang::RangeDim::Kind::kSize) ||
            ud.count == 0u) {
          return false;
        }
      }
    }
    NormalizeUnpackedStructLayout(type);
  }
  signal.name = fmt::format("__blk_static_{}_{}", design_.arrays.size(), var.name);
  signal.type = type;
  signal.loc = var.loc;
  AllocateSignalOrArray(sidx, signal, /*is_port=*/false, /*esig_is_borrowed=*/false);
  const auto aid = scopes_[sidx].FindDirectArray(signal.name);
  if (!aid.has_value()) {
    return false;
  }
  const ArrayId id = *aid;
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
  return LowerArrayFieldDim(pattern, field, 0u, sidx, fb, pkg_ctx, loc);
}

Result<ir::IrExprPtr> Lowerer::LowerArrayFieldDim(const lang::AssignPatternExpr& pattern,
                                                  const lang::ResolvedStructField& field,
                                                  size_t dim_idx, std::optional<size_t> sidx,
                                                  LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                                  SourceLoc loc) {
  const auto& dim = field.unpacked_dims[dim_idx];
  const uint32_t count = dim.count;
  const size_t nd = field.unpacked_dims.size();
  const bool is_leaf_dim = (dim_idx + 1u == nd);

  uint64_t sub_elems64 = 1u;
  for (size_t m = dim_idx + 1u; m < nd; ++m) {
    const uint64_t cnt = std::max<uint32_t>(1u, field.unpacked_dims[m].count);
    if (sub_elems64 > kMaxUnpackedStructBits / cnt) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "array member width overflow", loc));
    }
    sub_elems64 *= cnt;
  }
  if (field.packed_elem_width > 0u &&
      sub_elems64 > kMaxUnpackedStructBits / field.packed_elem_width) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "array member width overflow", loc));
  }
  const auto sub_elems = static_cast<uint32_t>(sub_elems64);
  const auto sub_width = static_cast<uint32_t>(sub_elems64 * field.packed_elem_width);

  std::vector<const lang::Expr*> values(count, nullptr);
  const lang::Expr* default_expr = nullptr;
  const bool is_keyed = !pattern.items.empty() && pattern.items[0].key.has_value();
  if (is_keyed) {
    for (const lang::PatternItem& item : pattern.items) {
      if (!item.key.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
      }
      if (*item.key == "default") {
        default_expr = item.value.get();
      } else {
        int64_t key_idx = 0;
        const char* kb = item.key->data();
        const char* ke = kb + item.key->size();
        const auto [ptr, ec] = std::from_chars(kb, ke, key_idx);
        if (ec == std::errc() && ptr == ke) {
          const int64_t norm = (dim.left > dim.right) ? (dim.left - key_idx) : (key_idx - dim.left);
          if (norm >= 0 && static_cast<uint64_t>(norm) < count) {
            values[static_cast<size_t>(norm)] = item.value.get();
          }
        }
      }
    }
  } else {
    SVPP_ASSIGN_OR_RETURN(
        values,
        BindPositionalPattern(pattern, count, "array member", loc, [&](const lang::Expr& e) {
          return EvalStaticI64(e, sidx.value_or(0), fb);
        }));
  }

  auto lower_scalar_to_field = [&](const lang::Expr& vexpr, uint32_t target_w, bool target_signed,
                                   bool is_real, bool is_string) -> Result<ir::IrExprPtr> {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(vexpr, sidx, fb, nullptr, pkg_ctx));
    if (is_real) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::CastIrExpr{.to_real = true, .operand = std::move(lowered)}, .loc = loc});
    }
    if (is_string) {
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node =
              ir::CastIrExpr{
                  .target_width = 64u, .to_string_id = true, .operand = std::move(lowered)},
          .loc = loc,
      });
    }
    if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered->node);
        ce != nullptr && ce->is_unsized_fill && target_w > 0u) {
      Logic4 filled = Logic4::Zero(target_w, target_signed);
      if (ce->fill_bit == Bit4::kOne) {
        filled = filled.BitNot();
      } else if (ce->fill_bit == Bit4::kX) {
        filled = Logic4::AllX(target_w, target_signed);
      } else if (ce->fill_bit == Bit4::kZ) {
        filled = Logic4::AllZ(target_w, target_signed);
      }
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = std::move(filled)}, .loc = loc});
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::CastIrExpr{.target_width = target_w,
                               .target_signed = target_signed,
                               .operand = std::move(lowered)},
        .loc = loc,
    });
  };

  auto resolve_expr_struct =
      [&](const lang::Expr& vexpr,
          std::optional<lang::ResolvedType>& storage) -> const lang::ResolvedType* {
    if (const lang::ResolvedType* rt = InferBaseStructType(vexpr, sidx, fb);
        rt != nullptr && !rt->struct_fields.empty()) {
      return rt;
    }
    storage = InferLhsStructTypeOwned(vexpr, sidx, fb);
    return (storage.has_value() && !storage->struct_fields.empty()) ? &*storage : nullptr;
  };

  auto fill_struct_scalar =
      [&](auto&& self, const lang::Expr& vexpr, const lang::ResolvedType* vrt,
          const std::vector<lang::ResolvedStructField>& sfields) -> Result<ir::IrExprPtr> {
    ir::ConcatIrExpr scat;
    for (const lang::ResolvedStructField& sf : sfields) {
      const bool match_v = vrt != nullptr && !sf.sub_fields.empty() &&
                           vrt->is_packed == sf.is_packed && vrt->is_union == sf.is_union &&
                           StructFieldsMatch(vrt->struct_fields, sf.sub_fields);
      const bool can_recurse = !sf.sub_fields.empty() && !sf.is_packed && !sf.is_union && !match_v;
      if (!sf.unpacked_dims.empty() && sf.packed_elem_width > 0u) {
        uint64_t n = 1u;
        for (const auto& ud : sf.unpacked_dims) {
          n *= std::max<uint32_t>(1u, ud.count);
        }
        SVPP_ASSIGN_OR_RETURN(
            auto one, can_recurse ? self(self, vexpr, vrt, sf.sub_fields)
                                  : lower_scalar_to_field(vexpr, sf.packed_elem_width, sf.is_signed,
                                                          sf.is_real, sf.is_string));
        ir::ReplicateIrExpr rep;
        rep.count = static_cast<uint32_t>(std::min<uint64_t>(n, kMaxUnpackedStructBits));
        rep.parts.push_back(std::move(one));
        scat.parts.push_back(
            std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(rep), .loc = loc}));
      } else if (can_recurse) {
        SVPP_ASSIGN_OR_RETURN(auto sub, self(self, vexpr, vrt, sf.sub_fields));
        scat.parts.push_back(std::move(sub));
      } else {
        SVPP_ASSIGN_OR_RETURN(auto leaf, lower_scalar_to_field(vexpr, sf.width, sf.is_signed,
                                                               sf.is_real, sf.is_string));
        scat.parts.push_back(std::move(leaf));
      }
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(scat), .loc = loc});
  };

  auto lower_leaf_elem = [&](const lang::Expr& vexpr, bool from_default) -> Result<ir::IrExprPtr> {
    if (!field.sub_fields.empty() || (field.is_packed && !field.packed_dims.empty())) {
      lang::ResolvedType elem_rt;
      elem_rt.kind = field.is_union ? lang::BaseTypeKind::kUnionPacked
                                    : (!field.sub_fields.empty() ? lang::BaseTypeKind::kStructPacked
                                                                 : lang::BaseTypeKind::kLogic);
      elem_rt.width = field.packed_elem_width;
      elem_rt.is_signed = field.is_signed;
      elem_rt.is_packed = field.is_packed;
      elem_rt.four_state = field.four_state;
      elem_rt.is_union = field.is_union;
      elem_rt.packed_elem_width = field.packed_elem_width;
      elem_rt.packed_dims = field.packed_dims;
      elem_rt.struct_fields = field.sub_fields;
      if (const auto* sub_pat = std::get_if<lang::AssignPatternExpr>(&vexpr.node)) {
        return LowerStructAssignPattern(*sub_pat, elem_rt, sidx, fb, pkg_ctx, loc);
      }
      if (from_default && !field.sub_fields.empty() && !field.is_packed && !field.is_union) {
        std::optional<lang::ResolvedType> vrt_own;
        const lang::ResolvedType* vrt = resolve_expr_struct(vexpr, vrt_own);
        const bool same_struct = vrt != nullptr && vrt->is_packed == field.is_packed &&
                                 vrt->is_union == field.is_union &&
                                 StructFieldsMatch(vrt->struct_fields, field.sub_fields);
        if (!same_struct) {
          return fill_struct_scalar(fill_struct_scalar, vexpr, vrt, field.sub_fields);
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lowered, LowerExpr(vexpr, sidx, fb, &elem_rt, pkg_ctx));
      if (const auto* ce = std::get_if<ir::ConstExpr>(&lowered->node);
          ce != nullptr && ce->is_unsized_fill && field.packed_elem_width > 0u) {
        Logic4 filled = Logic4::Zero(field.packed_elem_width, false);
        if (ce->fill_bit == Bit4::kOne) {
          filled = filled.BitNot();
        } else if (ce->fill_bit == Bit4::kX) {
          filled = Logic4::AllX(field.packed_elem_width, false);
        } else if (ce->fill_bit == Bit4::kZ) {
          filled = Logic4::AllZ(field.packed_elem_width, false);
        }
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = std::move(filled)}, .loc = loc});
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::CastIrExpr{.target_width = field.packed_elem_width,
                                 .target_signed = field.is_signed,
                                 .operand = std::move(lowered)},
          .loc = loc,
      });
    }
    return lower_scalar_to_field(vexpr, field.packed_elem_width, field.is_signed, field.is_real,
                                 field.is_string);
  };

  auto is_leaf_struct_default_pat = [&](const lang::AssignPatternExpr& sub_pat) -> bool {
    if (field.sub_fields.empty()) {
      return false;
    }
    if (!sub_pat.target_type.empty()) {
      return true;
    }
    const bool sub_keyed = !sub_pat.items.empty() && sub_pat.items[0].key.has_value();
    if (sub_keyed) {
      return PatternHasStructFieldKey(sub_pat, field.sub_fields);
    }
    if (sub_pat.items.empty()) {
      return false;
    }
    for (const lang::PatternItem& it : sub_pat.items) {
      if (it.value != nullptr) {
        std::optional<lang::ResolvedType> irt_own;
        if (const lang::ResolvedType* irt = resolve_expr_struct(*it.value, irt_own);
            irt != nullptr && irt->is_packed == field.is_packed &&
            irt->is_union == field.is_union &&
            StructFieldsMatch(irt->struct_fields, field.sub_fields)) {
          return false;
        }
      }
    }
    const bool all_fields_agg =
        std::ranges::all_of(field.sub_fields, [](const lang::ResolvedStructField& sf) {
          return !sf.sub_fields.empty() || !sf.unpacked_dims.empty();
        });
    if (!all_fields_agg) {
      return !std::ranges::all_of(sub_pat.items, ItemIsNestedPattern);
    }
    const uint32_t next_cnt = field.unpacked_dims[dim_idx + 1u].count;
    return sub_pat.items.size() != next_cnt && sub_pat.items.size() == field.sub_fields.size();
  };

  // Place `values[0]` (norm 0, index `dim.left`) at bit offset 0 (LSB = last concat part) and
  // `values[count - 1]` (norm count-1, index `dim.right`) at MSB (first concat part).
  ir::ConcatIrExpr cat;
  for (size_t i = count; i-- > 0u;) {
    const bool from_default = (values[i] == nullptr);
    const lang::Expr* vexpr = from_default ? default_expr : values[i];
    if (vexpr == nullptr) {
      cat.parts.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(std::max<uint32_t>(1u, sub_width), false)},
          .loc = loc,
      }));
      continue;
    }
    if (!is_leaf_dim) {
      if (const auto* sub_pat = std::get_if<lang::AssignPatternExpr>(&vexpr->node);
          sub_pat != nullptr && !(from_default && is_leaf_struct_default_pat(*sub_pat))) {
        SVPP_ASSIGN_OR_RETURN(
            auto sub_e, LowerArrayFieldDim(*sub_pat, field, dim_idx + 1u, sidx, fb, pkg_ctx, loc));
        cat.parts.push_back(std::move(sub_e));
        continue;
      }
      SVPP_ASSIGN_OR_RETURN(auto elem_e, lower_leaf_elem(*vexpr, from_default));
      ir::ReplicateIrExpr rep;
      rep.count = sub_elems;
      rep.parts.push_back(std::move(elem_e));
      cat.parts.push_back(
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(rep), .loc = loc}));
      continue;
    }
    SVPP_ASSIGN_OR_RETURN(auto elem_e, lower_leaf_elem(*vexpr, from_default));
    cat.parts.push_back(std::move(elem_e));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

}  // namespace svpp::frontend::detail
