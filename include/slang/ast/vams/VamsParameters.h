//------------------------------------------------------------------------------
//! @file VamsParameters.h
//! @brief Verilog-AMS hierarchical system parameter overrides
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <string_view>

#include "slang/slang_export.h"

namespace slang::ast {

class Expression;
class InstanceBodySymbol;

namespace vams {

/// After semantic elaboration, returns the override for an instance and a canonical system
/// parameter name (such as "$mfactor"), or nullptr if it has none [6.3.6].
/// The expression is the value specified at this level. Inheritance and
/// composition of the values across levels are defined separately in [9.18].
SLANG_EXPORT const Expression* getSystemParameterOverride(const InstanceBodySymbol& body,
                                                          std::string_view name);

} // namespace vams
} // namespace slang::ast
