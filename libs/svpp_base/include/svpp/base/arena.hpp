// =============================================================================
// svpp/base/arena.hpp — Thin Forwarding Shim to Shared `sv::Arena` (`svlang/c++`)
// =============================================================================

/// @file arena.hpp
/// @brief Re-exports the `svlang/c++` bump-pointer arena allocator into `svpp`.

#pragma once

#include "sv/base/arena.hpp"

namespace svpp {

using sv::Arena;

}  // namespace svpp
