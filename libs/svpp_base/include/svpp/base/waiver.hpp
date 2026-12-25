// =============================================================================
// svpp/base/waiver.hpp — Forwarding Shim to Shared `sv::WaiverSet` & Inline Waivers
// =============================================================================

/// @file waiver.hpp
/// @brief Re-exports `svlang/c++` Layer 2 TOML waiver and Layer 3 inline pragma
///        waiver types and helpers into `namespace svpp`.

#pragma once

#include "sv/base/waiver.hpp"
#include "svpp/base/diagnostic.hpp"

namespace svpp {

using sv::FormatWaiverReportHuman;
using sv::FormatWaiverReportJson;
using sv::GlobMatchPath;
using sv::InlineWaiverEntry;
using sv::InlineWaiverTable;
using sv::LoadWaiverFile;
using sv::ParseWaiverToml;
using sv::ScanInlineWaivers;
using sv::WaiverAction;
using sv::WaiverActionName;
using sv::WaiverRule;
using sv::WaiverSet;

}  // namespace svpp
