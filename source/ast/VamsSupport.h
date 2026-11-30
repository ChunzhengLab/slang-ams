//------------------------------------------------------------------------------
//! @file VamsSupport.h
//! @brief Internal helpers for Verilog-AMS constructs during elaboration
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <string>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Scope.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/Token.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast {

/// Reports that a Verilog-AMS construct was parsed but has no semantics yet,
/// so that it doesn't silently elaborate as something else.
inline void reportVamsNotYetSupported(const Scope& scope, SourceRange range,
                                      std::string_view what) {
    scope.addDiag(diag::VamsNotYetSupported, range) << what;
}

inline void reportVamsNotYetSupported(const ASTContext& context, SourceRange range,
                                      std::string_view what) {
    context.addDiag(diag::VamsNotYetSupported, range) << what;
}

/// Net type keywords that only exist in Verilog-AMS resolve to the unknown
/// net type for now; flag them where they are used.
inline void checkVamsNetType(const Scope& scope, parsing::Token netType) {
    switch (netType.kind) {
        case parsing::TokenKind::WRealKeyword:
        case parsing::TokenKind::GroundKeyword:
            reportVamsNotYetSupported(scope, netType.range(),
                                      "'" + std::string(netType.valueText()) + "' nets");
            break;
        default:
            break;
    }
}

/// Verilog-AMS parameter value ranges aren't checked yet. Report them where the
/// parameter is declared, so that an overridden value (whose default is never
/// bound) can't hide the missing check.
inline void checkVamsValueRange(const Scope& scope, const syntax::DeclaratorSyntax& decl) {
    if (!decl.initializer ||
        decl.initializer->expr->kind != syntax::SyntaxKind::ParamValueRangeExpression) {
        return;
    }

    auto& ranges = decl.initializer->expr->as<syntax::ParamValueRangeExpressionSyntax>().ranges;
    reportVamsNotYetSupported(scope, ranges.sourceRange(), "parameter value range checks");
}

} // namespace slang::ast
