// =============================================================================
// svpp_ir/src/relocate_internal.hpp — Internal Deep-Clone Helpers for Relocation
// =============================================================================

/// @file relocate_internal.hpp
/// @brief Private helper declarations for deep-cloning move-only `SimDesign` IR
///        trees shared between `relocate_clone.cpp` and `relocate_link.cpp`.

#pragma once

#include "svpp/ir/design.hpp"

namespace svpp::ir {

/// @brief Deep-clones a complete move-only `SimDesign` including all IR trees.
[[nodiscard]] SimDesign CloneSimDesign(const SimDesign& src);

/// @brief Deep-clones a single `SimProcess` and its owned statement/expression trees.
[[nodiscard]] SimProcess CloneSimProcess(const SimProcess& src);

/// @brief Deep-clones a single `SimSubprogram` and its body statement trees.
[[nodiscard]] SimSubprogram CloneSimSubprogram(const SimSubprogram& src);

/// @brief Deep-clones a single `SimCovergroup` and its runtime expression trees.
[[nodiscard]] SimCovergroup CloneSimCovergroup(const SimCovergroup& src);

}  // namespace svpp::ir
