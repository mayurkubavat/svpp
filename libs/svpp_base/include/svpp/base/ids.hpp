// =============================================================================
// svpp/base/ids.hpp — Thin Forwarding Shim to Shared `sv::StrongId` (`svlang/c++`)
// =============================================================================

/// @file ids.hpp
/// @brief Re-exports strongly-typed simulation and compiler handle IDs from `svlang/c++`.

#pragma once

#include "sv/base/ids.hpp"

namespace svpp {

using sv::ArrayId;
using sv::ArrayIdTag;
using sv::ClassId;
using sv::ClassIdTag;
using sv::DriverId;
using sv::DriverIdTag;
using sv::FileId;
using sv::FileIdTag;
using sv::NetId;
using sv::NetIdTag;
using sv::ObjectId;
using sv::ObjectIdTag;
using sv::PartitionId;
using sv::PartitionIdTag;
using sv::ProcessId;
using sv::ProcessIdTag;
using sv::ScopeId;
using sv::ScopeIdTag;
using sv::SignalId;
using sv::SignalIdTag;
using sv::StmtId;
using sv::StmtIdTag;
using sv::StrongId;

}  // namespace svpp
