//------------------------------------------------------------------------------
// VamsParameters.cpp
// Verilog-AMS parameter range checking and aliases
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/ast/vams/VamsParameters.h"

#include "../symbols/ParameterBuilder.h"
#include "VamsElaboration.h"
#include <cmath>
#include <compare>

#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTSerializer.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Expression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/ParamsetSymbol.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/syntax/SyntaxTree.h"

namespace slang::ast::vams {

using namespace parsing;
using namespace syntax;

struct SystemParameterAssignments {
    struct Assignment {
        std::string_view name;
        const ExpressionSyntax& expr;
        Token spelling;
        const Scope* configScope;
    };

    std::span<const Assignment> specified;
    std::span<const std::pair<std::string_view, const Expression*>> resolved;
    bool started = false;
};

namespace {

const ParameterSymbol& makeSystemParameterTarget(const Scope& scope, std::string_view name) {
    auto& comp = scope.getCompilation();
    auto param = comp.emplace<ParameterSymbol>(name, scope.asSymbol().location, false, false);
    param->setType(comp.getRealType());
    param->setParent(scope);
    return *param;
}

const SystemParameterAssignments* findSystemParameterAssignments(const InstanceBodySymbol& body) {
    auto state = body.getCompilation().getVamsStateIfPresent();
    return state ? state->findSystemParameterAssignments(body) : nullptr;
}

Token defparamSpelling(const SyntaxNode& node) {
    return node.as<DefParamAssignmentSyntax>().name->getLastToken();
}

bool diagnoseDifferentSpellings(const Scope& scope, std::string_view name, Token first,
                                Token second) {
    if (first.valueText() == second.valueText())
        return false;
    auto& diag = scope.addDiag(diag::DuplicateParamAssignment, second.range()) << name;
    diag.addNote(diag::NotePreviousUsage, first.range());
    return true;
}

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

struct ValueRange {
    const ParamValueRangeSyntax& syntax;
    SmallVector<ConstantValue, 2> bounds;

    bool matches(const ConstantValue& value) const {
        if (auto interval = syntax.as_if<ParamIntervalRangeSyntax>()) {
            auto lower = compare(value, bounds[0]);
            auto upper = compare(value, bounds[1]);
            return (lower > 0 ||
                    (lower == 0 && interval->openToken.kind == TokenKind::OpenBracket)) &&
                   (upper < 0 ||
                    (upper == 0 && interval->closeToken.kind == TokenKind::CloseBracket));
        }
        return std::ranges::any_of(bounds, [&](const auto& bound) {
            return value.isString() ? bound == value : compare(value, bound) == 0;
        });
    }

    bool isInclusion() const { return syntax.keyword.kind == TokenKind::FromKeyword; }
};

std::optional<ValueRange> bindRange(const ParamValueRangeSyntax& range, bool isString,
                                    const ASTContext& context) {
    auto invalid = [&] {
        context.addDiag(diag::InvalidVamsParameterRange, range.sourceRange());
        return std::nullopt;
    };

    ValueRange result{range, {}};
    if (auto interval = range.as_if<ParamIntervalRangeSyntax>()) {
        if (isString)
            return invalid();
        auto left = evalBound(*interval->left, false, context);
        auto right = evalBound(*interval->right, false, context);
        if (!left || !right)
            return std::nullopt;

        if (!(compare(left, right) < 0))
            return invalid();

        result.bounds.push_back(std::move(left));
        result.bounds.push_back(std::move(right));
    }
    else {
        auto& expression = *range.as<ParamValueSetRangeSyntax>().value;
        if (auto pattern = expression.as_if<AssignmentPatternExpressionSyntax>()) {
            auto items = pattern->pattern->as_if<SimpleAssignmentPatternSyntax>();
            if (!isString || !items || items->items.empty())
                return invalid();
            for (auto item : items->items) {
                if (auto bound = evalBound(*item, true, context))
                    result.bounds.push_back(std::move(bound));
            }
            if (result.bounds.size() != items->items.size())
                return std::nullopt;
        }
        else {
            if (result.isInclusion())
                return invalid();
            auto bound = evalBound(expression, isString, context);
            if (!bound)
                return std::nullopt;
            result.bounds.push_back(std::move(bound));
        }
    }
    return result;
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
    if (parameter.name.empty())
        return;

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
    const auto* elementType = &parameter.getType();
    while (elementType->isUnpackedArray())
        elementType = elementType->getArrayElementType();

    SmallVector<ValueRange> ranges;
    const ParamValueRangeSyntax* firstIncluded = nullptr;
    bool rangesValid = true;
    for (auto range : rangeSyntax->ranges) {
        if (range->keyword.kind == TokenKind::FromKeyword && !firstIncluded)
            firstIncluded = range;
        if (auto bound = bindRange(*range, value.isString() || elementType->isString(), context))
            ranges.push_back(std::move(*bound));
        else
            rangesValid = false;
    }

    auto findViolation = [&](auto&& self, const ConstantValue& item)
        -> std::pair<const ConstantValue*, const ParamValueRangeSyntax*> {
        if (item.isUnpacked()) {
            for (auto& element : item.elements()) {
                if (auto violation = self(self, element); violation.first)
                    return violation;
            }
            return {};
        }

        bool included = false;
        for (auto& range : ranges) {
            if (range.matches(item)) {
                if (!range.isInclusion())
                    return {&item, &range.syntax};
                included = true;
            }
        }
        if (rangesValid && firstIncluded && !included)
            return {&item, firstIncluded};
        return {};
    };
    auto [invalidValue, violation] = findViolation(findViolation, value);
    if (!violation)
        return;

    auto location = parameter.getDeclaredType()->getInitializerLocation();
    auto& diag = scope.addDiag(diag::VamsParameterOutOfRange,
                               location ? location : parameter.location);
    std::string descriptions;
    auto describe = [&](const ParamValueRangeSyntax& range) {
        auto text =
            SyntaxPrinter().setIncludeComments(false).setSquashNewlines(true).print(range).str();
        text.erase(0, text.find_first_not_of(" \t"));
        if (!descriptions.empty())
            descriptions += " or ";
        descriptions += text;
        diag.addNote(diag::NoteDeclarationHere, range.sourceRange());
    };

    if (violation == firstIncluded) {
        for (auto range : rangeSyntax->ranges) {
            if (range->keyword.kind == TokenKind::FromKeyword)
                describe(*range);
        }
    }
    else {
        describe(*violation);
    }
    diag << parameter.name << invalidValue->toString() << descriptions;
}

bool checkParameterStringConversion(const Symbol& symbol, const Expression& initializer,
                                    const Type& type, const ASTContext& context, bool isOverride) {
    if (symbol.kind != SymbolKind::Parameter || initializer.bad() || type.isError())
        return true;

    auto& scope = *symbol.getParentScope();
    auto body = scope.getContainingInstance();
    if (body) {
        auto tree = body->getDefinition().syntaxTree;
        if (!tree || !tree->getMetadata().hasVamsSource)
            return true;
    }
    else if (scope.asSymbol().kind != SymbolKind::Paramset) {
        return true;
    }

    auto& original = initializer.unwrapImplicitConversions();
    // An unresolved parameter may report itself as an implicit string to suppress
    // cascading errors. A floating-point expression has already ruled out a string.
    const bool fromString = original.type->isString() ||
                            (original.type->isIntegral() && original.isImplicitString() &&
                             bool(context.tryEval(original)));
    const Type* element = &type;
    while (element->isUnpackedArray())
        element = element->getArrayElementType();

    bool floating = element->isFloating();
    if (isOverride && fromString && !floating && symbol.getSyntax()) {
        auto decl = symbol.getSyntax()->as_if<DeclaratorSyntax>();
        auto syntax = symbol.getDeclaredType()->getTypeSyntax();
        if (decl && decl->initializer && syntax && syntax->kind == SyntaxKind::ImplicitType) {
            // A string override must also respect a real type inferred from the default.
            ASTContext defaultContext(scope, LookupLocation::before(symbol),
                                      ASTFlags::ElaborationConstant | ASTFlags::NonProcedural);
            Compilation::DiagnosticCapture capture(context.getCompilation());
            auto& expr = Expression::bind(*decl->initializer->expr, defaultContext);
            floating = expr.type->isFloating();
        }
    }

    if ((floating && fromString) ||
        (element->isString() && !fromString && original.type->isNumeric())) {
        context.addDiag(diag::VamsParameterStringConversion, original.sourceRange) << symbol.name;
        return false;
    }
    return true;
}

bool checkParameterAliasReference(const Symbol& symbol, const SyntaxNode* reference,
                                  const Scope& scope, LookupResult& result) {
    if (!reference || !symbol.getSyntax() || !isParameterAlias(symbol.getSyntax()->kind))
        return true;

    auto name = reference;
    while (name->parent && NameSyntax::isKind(name->parent->kind))
        name = name->parent;
    if (name->parent) {
        auto assignment = name->parent->as_if<DefParamAssignmentSyntax>();
        if (assignment && assignment->name == name)
            return true;
    }

    auto& alias = symbol.getSyntax()->as<AliasParamDeclarationSyntax>();
    result.addDiag(scope, diag::VamsParameterAliasReference, reference->sourceRange())
        << alias.name.valueText() << alias.target.valueText();
    return false;
}

bool checkParameterOverrideAliases(const Scope& scope, std::string_view name, Token first,
                                   Token second) {
    return diagnoseDifferentSpellings(scope, name, first, second);
}

bool isParameterAlias(SyntaxKind kind) {
    return kind == SyntaxKind::AliasParamDeclaration;
}

const Symbol* elaborateParameterAlias(const Scope& scope, const SyntaxNode& syntax) {
    auto alias = syntax.as_if<AliasParamDeclarationSyntax>();
    if (!alias || alias->name.valueText().empty() || alias->target.valueText().empty())
        return nullptr;

    auto name = alias->target.valueText();
    auto body = scope.asSymbol().as_if<InstanceBodySymbol>();
    bool paramset = scope.asSymbol().kind == SymbolKind::Paramset;
    const Symbol* target;
    if (LexerFacts::isVamsSystemParameter(name) &&
        (paramset || (body && acceptsSystemParameter(&body->getDefinition(), name)))) {
        target = &makeSystemParameterTarget(scope, name);
    }
    else {
        target = scope.find(name);
    }
    auto parameter = target ? target->as_if<ParameterSymbol>() : nullptr;
    if (!parameter || parameter->isLocalParam() || (!body && !paramset) ||
        parameter->getParentScope() != &scope || parameter->name != name) {
        scope.addDiag(diag::InvalidVamsParameterAlias, alias->target.range()) << name;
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
        if (auto alias = findAlias(module->members, name); alias && !alias->target.isMissing())
            return alias->target.valueText();
    }
    return name;
}

bool acceptsSystemParameter(const DefinitionSymbol* definition, std::string_view name) {
    return definition && definition->definitionKind == DefinitionKind::Module &&
           LexerFacts::isVamsSystemParameter(name);
}

std::string_view implicitSystemParameterName(const Symbol& target) {
    if (target.kind == SymbolKind::Parameter && !target.getSyntax() &&
        LexerFacts::isVamsSystemParameter(target.name)) {
        return target.name;
    }
    return {};
}

bool lookupSystemParameterDefparam(const NameSyntax& name, const ASTContext& context,
                                   LookupResult& result) {
    auto path = name.as_if<ScopedNameSyntax>();
    if (!path || path->separator.kind != TokenKind::Dot)
        return false;

    auto id = path->right->as_if<IdentifierNameSyntax>();
    if (!id || id->identifier.valueText().empty())
        return false;

    auto spelling = id->identifier.valueText();
    const bool direct = id->identifier.kind == TokenKind::SystemIdentifier &&
                        LexerFacts::isVamsSystemParameter(spelling);
    auto state = context.getCompilation().getVamsStateIfPresent();
    if (!direct && !(state && state->hasParamsets()))
        return false;

    LookupResult parent;
    Lookup::name(*path->left, context, LookupFlags::NoSelectors, parent);
    auto instance = parent.found ? parent.found->as_if<InstanceSymbol>() : nullptr;
    auto canonical = direct ? spelling : std::string_view{};
    if (!direct && instance && instance->body.paramset) {
        if (auto alias = instance->body.paramset->find(spelling))
            canonical = implicitSystemParameterName(*alias);
    }
    if (canonical.empty())
        return false; // Ordinary aliases are handled by the usual name lookup.

    result = std::move(parent);
    if (instance && acceptsSystemParameter(&instance->getDefinition(), canonical)) {
        result.found = &makeSystemParameterTarget(instance->body, canonical);
    }
    else if (result.found) {
        result.addDiag(*context.scope, diag::DefParamTarget, name.sourceRange());
        result.found = nullptr;
    }
    return true;
}

const Expression& bindSystemParameterOverride(std::string_view name, const ExpressionSyntax& expr,
                                              const ASTContext& context) {
    auto& bound = Expression::bind(expr, context);
    if (bound.bad())
        return bound;

    auto report = [&](std::string_view requirement) -> const Expression& {
        context.addDiag(diag::InvalidVamsSystemParameterValue, bound.sourceRange)
            << name << requirement;
        auto& comp = context.getCompilation();
        return *comp.emplace<InvalidExpression>(&bound, comp.getErrorType());
    };

    if (!bound.type->isNumeric() || bound.isImplicitString())
        return report("a real number"sv);

    auto value = context.eval(bound);
    if (!value)
        return bound;
    if (value.isInteger() && value.integer().hasUnknown())
        return report("a real number"sv);

    auto number = value.convertToReal().real();
    if (!std::isfinite(number))
        return report("a finite real number"sv);
    if (name == "$mfactor"sv && !(number > 0))
        return report("greater than zero"sv);
    if (name == "$angle"sv && !(number >= 0 && number < 360))
        return report("in the range [0, 360)"sv);
    if ((name == "$hflip"sv || name == "$vflip"sv) && number != 1 && number != -1)
        return report("1 or -1"sv);
    return bound;
}

bool checkParameterDefparamAliases(const Scope& scope, std::string_view name,
                                   const SyntaxNode& earlier, const SyntaxNode& later) {
    return diagnoseDifferentSpellings(scope, name, defparamSpelling(earlier),
                                      defparamSpelling(later));
}

void finalizeSystemParameterOverrides(const InstanceBodySymbol& body) {
    auto& comp = body.getCompilation();
    auto state = comp.getVamsStateIfPresent();
    auto pending = state ? state->findSystemParameterAssignments(body) : nullptr;
    if (!pending || pending->started)
        return;
    pending->started = true;

    SmallMap<std::string_view, const Expression*, 8> resolved;
    for (auto& assignment : pending->specified) {
        const auto& inst = *body.parentInstance;
        ASTContext context = assignment.configScope
                                 ? ASTContext(*assignment.configScope, LookupLocation::max,
                                              ASTFlags::ConfigParam)
                                 : ASTContext(*inst.getParentScope(), LookupLocation::before(inst));
        if (body.flags.has(InstanceFlags::FromBind))
            context.flags |= ASTFlags::BindInstantiation;
        resolved.emplace(assignment.name,
                         &bindSystemParameterOverride(assignment.name, assignment.expr, context));
    }

    if (auto node = body.hierarchyOverrideNode) {
        ASTContext context(body, LookupLocation::max);
        for (auto& [name, override] : node->namedParamOverrides) {
            if (auto named = std::ranges::find(pending->specified, name,
                                               &SystemParameterAssignments::Assignment::name);
                named != pending->specified.end()) {
                if (override.defparam) {
                    diagnoseDifferentSpellings(body, name, named->spelling,
                                               defparamSpelling(*override.defparam));
                }
                if (named->configScope)
                    continue;
            }
            auto value = override.cv.convertToReal();
            if (!value)
                continue;

            auto range = override.defparam ? override.defparam->sourceRange()
                                           : SourceRange{body.parentInstance->location,
                                                         body.parentInstance->location};
            auto& expr = *comp.emplace<RealLiteral>(comp.getRealType(), value.real(), range);
            context.eval(expr);
            resolved.insert_or_assign(name, &expr);
        }
    }

    SmallVector<std::pair<std::string_view, const Expression*>> values;
    for (auto [name, expr] : resolved) {
        if (!expr->bad() && expr->getConstant() && *expr->getConstant())
            values.emplace_back(name, expr);
    }
    std::ranges::sort(values, {}, [](const auto& entry) { return entry.first; });
    pending->resolved = values.copy(comp);
}

const Expression* getSystemParameterOverride(const InstanceBodySymbol& body,
                                             std::string_view name) {
    auto find = [name](auto values) -> const Expression* {
        auto it = std::ranges::find_if(values, [name](auto& entry) { return entry.first == name; });
        return it == values.end() ? nullptr : it->second;
    };

    const bool canElaborate = !body.getCompilation().isFrozen();
    if (auto assignments = findSystemParameterAssignments(body)) {
        // A parent with an equivalent canonical body may have skipped this child.
        if (canElaborate && !assignments->started)
            finalizeSystemParameterOverrides(body);
        if (auto expr = find(assignments->resolved))
            return expr;
    }
    if (canElaborate && body.paramset && !body.paramset->module)
        finalizeParamset(body);
    for (auto scope = body.paramset; scope; scope = scope->associatedParamset) {
        if (auto expr = find(scope->systemParameters))
            return expr;
    }
    return nullptr;
}

void serializeSystemParameterOverrides(const InstanceBodySymbol& body, ASTSerializer& serializer) {
    auto assignments = findSystemParameterAssignments(body);
    if (!assignments || assignments->resolved.empty())
        return;

    serializer.writeProperty("systemParameters");
    serializer.startObject();
    for (auto [name, expr] : assignments->resolved)
        serializer.write(name, *expr);
    serializer.endObject();
}

} // namespace slang::ast::vams

namespace slang::ast {

void ParameterBuilder::prepareSystemParameterOverrides(const InstanceBodySymbol& body) const {
    if (systemParameterAssignments.empty() &&
        (!overrideNode || overrideNode->namedParamOverrides.empty())) {
        return;
    }

    auto& comp = body.getCompilation();
    SmallVector<vams::SystemParameterAssignments::Assignment> specified;
    for (auto& [name, spec] : systemParameterAssignments) {
        auto [arg, fromConfig] = spec;
        if (arg->expr)
            specified.emplace_back(name, *arg->expr, arg->name, fromConfig ? configScope : nullptr);
    }
    if (specified.empty() && (!overrideNode || overrideNode->namedParamOverrides.empty()))
        return;

    auto pending = comp.emplace<vams::SystemParameterAssignments>();
    pending->specified = specified.copy(comp);
    comp.getVamsState().addSystemParameterAssignments(body, *pending);
}

} // namespace slang::ast
