// =============================================================================
// svpp/base/logic4.hpp — Thin Forwarding Shim to Shared `sv::Logic4` (`svlang/c++`)
// =============================================================================

/// @file logic4.hpp
/// @brief Re-exports IEEE 1800 4-state `Bit4`/`Logic4` value types from `svlang/c++`.

#pragma once

#include "sv/base/logic4.hpp"

namespace svpp {

using sv::Bit4;
using sv::Bit4FromChar;
using sv::Bit4ToChar;
using sv::Logic4;
using sv::NetKind;
using sv::TopWordMask;
using sv::WordCount;

}  // namespace svpp
