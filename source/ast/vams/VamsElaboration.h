//------------------------------------------------------------------------------
//! @file VamsElaboration.h
//! @brief Internal hooks that connect elaboration to Verilog-AMS semantics
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "slang/parsing/Token.h"
#include "slang/syntax/SyntaxKind.h"

namespace slang::syntax {
struct DeclaratorSyntax;
struct ExpressionSyntax;
} // namespace slang::syntax

namespace slang::ast {
class ASTContext;
class Scope;
} // namespace slang::ast

/// Elaboration reaches Verilog-AMS semantics through exactly two kinds of seams,
/// both implemented in VamsElaboration.cpp:
///
/// - One member per core class, called from the default branch of that class's
///   syntax dispatch: Scope::addVamsMembers, Expression::createVams, and
///   Statement::bindVams.
/// - The point checks declared below, called where an AMS construct can appear
///   inside otherwise ordinary syntax.
///
/// Constructs without semantics yet are reported with diag::VamsNotYetSupported
/// instead of being silently accepted or elaborated as something else.
namespace slang::ast::vams {

/// Checks a net type keyword that only exists in Verilog-AMS (wreal, ground).
void checkNetType(const Scope& scope, parsing::Token netType);

/// Checks the edge keyword of a signal event for AMS-only events (driver_update).
void checkEventEdge(const ASTContext& context, parsing::Token edge);

/// Parameter value ranges (from / exclude) belong to the parameter declaration
/// rather than to its value. Returns the value expression without them.
const syntax::ExpressionSyntax& stripValueRanges(const syntax::ExpressionSyntax& expr);

/// Checks the value ranges of a parameter declarator. This is called where
/// parameters are created rather than where their defaults are bound, so that an
/// overridden parameter (whose default is never bound) is still covered.
void checkValueRanges(const Scope& scope, const syntax::DeclaratorSyntax& decl);

/// Returns true for AMS statements that have no child statements.
bool isLeafStatement(syntax::SyntaxKind kind);

} // namespace slang::ast::vams
