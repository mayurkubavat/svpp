// =============================================================================
// svpp/base/error.hpp — Thin Forwarding Shim to Shared `sv::Error`/`Result<T>` (`svlang/c++`)
// =============================================================================

/// @file error.hpp
/// @brief Re-exports `svlang/c++` error, status, and `Result<T>` types and
///        provides `SVPP_*` error-propagation convenience macros.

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

/// @def SVPP_ASSIGN_OR_RETURN(lhs, expr)
/// @brief Evaluates `Result<T>` expression @p expr, returning early on error or
///        moving the unwrapped value into @p lhs.
/// @param lhs Target declaration or variable name to receive the unwrapped value.
/// @param expr Expression yielding `svpp::Result<T>`.
#define SVPP_ASSIGN_OR_RETURN(lhs, expr) SV_ASSIGN_OR_RETURN(lhs, expr)

/// @def SVPP_RETURN_IF_ERROR(expr)
/// @brief Evaluates a `Status` or `Result<T>` expression @p expr and returns
///        `std::unexpected(err)` immediately if it holds an error.
/// @param expr Expression yielding `svpp::Status` or `svpp::Result<T>`.
#define SVPP_RETURN_IF_ERROR(expr) SV_RETURN_IF_ERROR(expr)

/// @def SVPP_CHECK(cond, msg)
/// @brief Returns an internal `svpp::Error` with message @p msg if @p cond is false.
/// @param cond Boolean invariant expression to verify.
/// @param msg Diagnostic error message string.
#define SVPP_CHECK(cond, msg) SV_CHECK(cond, msg)
