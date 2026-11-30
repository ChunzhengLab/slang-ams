//------------------------------------------------------------------------------
// VamsParameters.cpp
// Verilog-AMS parameter range checking and aliases
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"
#include <compare>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Expression.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"

namespace slang::ast::vams {

using namespace parsing;
using namespace syntax;

namespace {

std::partial_ordering compare(const ConstantValue& left, const ConstantValue& right) {
    if (left.isInteger() && right.isInteger()) {
        auto& a = left.integer();
        auto& b = right.integer();
        if (a.hasUnknown() || b.hasUnknown())
            return std::partial_ordering::unordered;
        if (bool(a < b))
            return std::partial_ordering::less;
        if (bool(b < a))
            return std::partial_ordering::greater;
        return std::partial_ordering::equivalent;
    }

    auto a = left.convertToReal();
    auto b = right.convertToReal();
    if (!a || !b)
        return std::partial_ordering::unordered;
    return a.real() <=> b.real();
}

ConstantValue evalBound(const ExpressionSyntax& syntax, bool isString, const ASTContext& context) {
    auto& expression = Expression::bind(syntax, context);
    if (expression.bad())
        return nullptr;

    auto value = context.eval(expression);
    if (!value)
        return nullptr;

    if (isString && (value.isString() || expression.isImplicitString()))
        return value.convertToStr();
    if (!isString && !expression.isImplicitString() &&
        (value.isInteger() || value.isReal() || value.isShortReal())) {
        return value;
    }
    context.addDiag(diag::InvalidVamsParameterRange, syntax.sourceRange());
    return nullptr;
}

std::optional<bool> matches(const ParamValueRangeSyntax& range, const ConstantValue& value,
                            const ASTContext& context) {
    if (auto interval = range.as_if<ParamIntervalRangeSyntax>()) {
        if (value.isString()) {
            context.addDiag(diag::InvalidVamsParameterRange, range.sourceRange());
            return std::nullopt;
        }
        auto left = evalBound(*interval->left, false, context);
        auto right = evalBound(*interval->right, false, context);
        if (!left || !right)
            return std::nullopt;

        auto bounds = compare(left, right);
        const bool includeLeft = interval->openToken.kind == TokenKind::OpenBracket;
        const bool includeRight = interval->closeToken.kind == TokenKind::CloseBracket;
        if (!(bounds < 0 || (bounds == 0 && includeLeft && includeRight))) {
            context.addDiag(diag::InvalidVamsParameterRange, range.sourceRange());
            return std::nullopt;
        }

        auto lower = compare(value, left);
        auto upper = compare(value, right);
        return (lower > 0 || (includeLeft && lower == 0)) &&
               (upper < 0 || (includeRight && upper == 0));
    }

    auto& expression = *range.as<ParamValueSetRangeSyntax>().value;
    if (auto pattern = expression.as_if<AssignmentPatternExpressionSyntax>()) {
        auto items = pattern->pattern->as_if<SimpleAssignmentPatternSyntax>();
        if (!value.isString() || !items || items->items.empty()) {
            context.addDiag(diag::InvalidVamsParameterRange, range.sourceRange());
            return std::nullopt;
        }

        bool found = false;
        bool valid = true;
        for (auto item : items->items) {
            auto bound = evalBound(*item, true, context);
            valid &= bool(bound);
            found |= bound == value;
        }
        return valid ? std::optional(found) : std::nullopt;
    }

    auto bound = evalBound(expression, value.isString(), context);
    if (!bound)
        return std::nullopt;
    return value.isString() ? bound == value : compare(value, bound) == 0;
}

const AliasParamDeclarationSyntax* findAlias(const SyntaxList<MemberSyntax>& members,
                                             std::string_view name) {
    for (auto member : members) {
        if (auto alias = member->as_if<AliasParamDeclarationSyntax>()) {
            if (alias->name.valueText() == name)
                return alias;
        }
        else if (auto region = member->as_if<GenerateRegionSyntax>()) {
            if (auto nested = findAlias(region->members, name))
                return nested;
        }
    }
    return nullptr;
}

} // namespace

void diagnose(const ParameterSymbol& parameter) {
    auto syntax = parameter.getSyntax();
    auto decl = syntax ? syntax->as_if<DeclaratorSyntax>() : nullptr;
    if (!decl || !decl->initializer)
        return;

    auto rangeSyntax = decl->initializer->expr->as_if<ParamValueRangeExpressionSyntax>();
    if (!rangeSyntax)
        return;

    auto value = parameter.getValue();
    if (!value)
        return;
    if (parameter.isImplicitString(rangeSyntax->sourceRange()))
        value = value.convertToStr();

    auto& scope = *parameter.getParentScope();
    ASTContext context(scope, LookupLocation::before(parameter));
    const ParamValueRangeSyntax* firstIncluded = nullptr;
    const ParamValueRangeSyntax* matchingExclusion = nullptr;
    bool included = false;
    bool rangesValid = true;
    for (auto range : rangeSyntax->ranges) {
        auto match = matches(*range, value, context);
        if (range->keyword.kind == TokenKind::FromKeyword) {
            if (!firstIncluded)
                firstIncluded = range;
            included |= match.value_or(false);
        }
        else if (match.value_or(false) && !matchingExclusion) {
            matchingExclusion = range;
        }
        rangesValid &= match.has_value();
    }

    const auto* violation = matchingExclusion;
    if (!violation && rangesValid && firstIncluded && !included)
        violation = firstIncluded;
    if (!violation)
        return;

    auto location = parameter.getDeclaredType()->getInitializerLocation();
    auto& diag = scope.addDiag(diag::VamsParameterOutOfRange,
                               location ? location : parameter.location);
    auto printed =
        SyntaxPrinter().setIncludeComments(false).setSquashNewlines(true).print(*violation).str();
    printed.erase(0, printed.find_first_not_of(" \t"));
    diag << parameter.name << value.toString() << printed;
    diag.addNote(diag::NoteDeclarationHere, violation->sourceRange());
}

bool isParameterAlias(SyntaxKind kind) {
    return kind == SyntaxKind::AliasParamDeclaration;
}

const Symbol* elaborateParameterAlias(const Scope& scope, const SyntaxNode& syntax) {
    auto alias = syntax.as_if<AliasParamDeclarationSyntax>();
    if (!alias)
        return nullptr;

    auto target = scope.find(alias->target.valueText());
    auto parameter = target ? target->as_if<ParameterSymbol>() : nullptr;
    if (!parameter || parameter->isLocalParam() ||
        (scope.asSymbol().kind != SymbolKind::InstanceBody &&
         scope.asSymbol().kind != SymbolKind::Paramset) ||
        parameter->getParentScope() != &scope || parameter->name != alias->target.valueText()) {
        scope.addDiag(diag::InvalidVamsParameterAlias, alias->target.range())
            << alias->target.valueText();
        return nullptr;
    }

    auto symbol = scope.getCompilation().emplace<TransparentMemberSymbol>(*parameter,
                                                                          alias->name.valueText(),
                                                                          alias->name.location());
    symbol->setSyntax(syntax);
    symbol->setAttributes(scope, alias->attributes);
    return symbol;
}

std::string_view canonicalParameterName(const DefinitionSymbol* definition, std::string_view name) {
    if (!definition)
        return name;
    if (std::ranges::find(definition->parameters, name, &DefinitionSymbol::ParameterDecl::name) !=
        definition->parameters.end()) {
        return name;
    }

    auto syntax = definition->getSyntax();
    auto module = syntax ? syntax->as_if<ModuleDeclarationSyntax>() : nullptr;
    if (module) {
        if (auto alias = findAlias(module->members, name))
            return alias->target.valueText();
    }
    return name;
}

} // namespace slang::ast::vams
