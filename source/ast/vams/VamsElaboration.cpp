//------------------------------------------------------------------------------
// VamsElaboration.cpp
// Elaboration of Verilog-AMS constructs
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include <fmt/format.h>
#include <limits>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Expression.h"
#include "slang/ast/Scope.h"
#include "slang/ast/Statement.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast {

using namespace parsing;
using namespace syntax;

namespace {

// Names used in diag::VamsNotYetSupported. An empty result means the kind is not
// an AMS construct of that category.

std::string_view describeMember(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::NatureDeclaration:
            return "nature declarations";
        case SyntaxKind::DisciplineDeclaration:
            return "discipline declarations";
        case SyntaxKind::BranchDeclaration:
            return "branch declarations";
        case SyntaxKind::AnalogBlock:
            return "analog blocks";
        case SyntaxKind::AnalogFunctionDeclaration:
            return "analog functions";
        case SyntaxKind::AliasParamDeclaration:
            return "aliasparam declarations";
        case SyntaxKind::ParamSetDeclaration:
            return "paramset declarations";
        case SyntaxKind::ConnectRulesDeclaration:
            return "connectrules declarations";
        default:
            return {};
    }
}

std::string_view describeExpression(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::PortBranchExpression:
            return "port branches";
        case SyntaxKind::NatureAttributeReference:
            return "nature attribute references";
        case SyntaxKind::HierarchicalBranchReference:
            return "hierarchical branch references";
        default:
            return {};
    }
}

std::string_view describeStatement(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::ContributionStatement:
        case SyntaxKind::IndirectContributionStatement:
            return "contribution statements";
        default:
            return {};
    }
}

// Declarations are reported at their keyword rather than across their whole
// body or at leading attributes; the keyword is the first direct token child.
SourceRange keywordRange(const SyntaxNode& syntax) {
    for (size_t i = 0; i < syntax.getChildCount(); i++) {
        if (auto token = syntax.childToken(i))
            return token.range();
    }
    return syntax.sourceRange();
}

template<typename TDiagTarget>
void reportNotYetSupported(const TDiagTarget& target, SourceRange range, std::string_view what) {
    target.addDiag(diag::VamsNotYetSupported, range) << what;
}

} // namespace

bool Scope::addVamsMembers(const SyntaxNode& syntax) {
    auto what = describeMember(syntax.kind);
    if (what.empty())
        return false;

    reportNotYetSupported(*this, keywordRange(syntax), what);
    return true;
}

Expression* Expression::createVams(Compilation& compilation, const ExpressionSyntax& syntax,
                                   const ASTContext& context, const Type*) {
    switch (syntax.kind) {
        case SyntaxKind::InfinityLiteralExpression:
            return compilation.emplace<RealLiteral>(compilation.getRealType(),
                                                    std::numeric_limits<double>::infinity(),
                                                    syntax.sourceRange());
        case SyntaxKind::AnalogBuiltinCallExpression: {
            auto name = syntax.as<AnalogBuiltinCallExpressionSyntax>().name.valueText();
            reportNotYetSupported(context, syntax.sourceRange(), fmt::format("'{}' calls", name));
            return &badExpr(compilation, nullptr);
        }
        default:
            break;
    }

    auto what = describeExpression(syntax.kind);
    if (what.empty())
        return nullptr;

    reportNotYetSupported(context, syntax.sourceRange(), what);
    return &badExpr(compilation, nullptr);
}

Statement* Statement::bindVams(const StatementSyntax& syntax, const ASTContext& context,
                               StatementContext&) {
    auto what = describeStatement(syntax.kind);
    if (what.empty())
        return nullptr;

    reportNotYetSupported(context, syntax.sourceRange(), what);
    return &badStmt(context.getCompilation(), nullptr);
}

namespace vams {

void checkNetType(const Scope& scope, Token netType) {
    if (netType.kind == TokenKind::WRealKeyword || netType.kind == TokenKind::GroundKeyword)
        reportNotYetSupported(scope, netType.range(),
                              fmt::format("'{}' nets", netType.valueText()));
}

void checkEventEdge(const ASTContext& context, Token edge) {
    if (edge.kind == TokenKind::DriverUpdateKeyword)
        reportNotYetSupported(context, edge.range(), "driver_update events");
}

const ExpressionSyntax& stripValueRanges(const ExpressionSyntax& expr) {
    if (expr.kind == SyntaxKind::ParamValueRangeExpression)
        return *expr.as<ParamValueRangeExpressionSyntax>().expr;
    return expr;
}

void checkValueRanges(const Scope& scope, const DeclaratorSyntax& decl) {
    if (!decl.initializer || decl.initializer->expr->kind != SyntaxKind::ParamValueRangeExpression)
        return;

    auto& ranges = decl.initializer->expr->as<ParamValueRangeExpressionSyntax>().ranges;
    reportNotYetSupported(scope, ranges.sourceRange(), "parameter value range checks");
}

bool isLeafStatement(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::ContributionStatement:
        case SyntaxKind::IndirectContributionStatement:
            return true;
        default:
            return false;
    }
}

} // namespace vams

} // namespace slang::ast
