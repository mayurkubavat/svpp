// =============================================================================
// svpp/base/error.hpp — Thin Forwarding Shim to Shared `sv::Error`/`Result<T>` (`svlang/c++`)
// =============================================================================

#pragma once

#include "sv/base/error.hpp"

namespace svpp {

using sv::DidYouMean;
using sv::Error;
using sv::ErrorCode;
using sv::ErrorCodeName;
using sv::ErrorCodeToExitCode;
using sv::ExitCode;
using sv::OkStatus;
using sv::Result;
using sv::SourceLoc;
using sv::Status;

}  // namespace svpp

#define SVPP_ASSIGN_OR_RETURN(lhs, expr) SV_ASSIGN_OR_RETURN(lhs, expr)
#define SVPP_RETURN_IF_ERROR(expr) SV_RETURN_IF_ERROR(expr)
#define SVPP_CHECK(cond, msg) SV_CHECK(cond, msg)
