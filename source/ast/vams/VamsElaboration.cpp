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
#include "slang/ast/ASTSerializer.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Expression.h"
#include "slang/ast/Scope.h"
#include "slang/ast/Statement.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/LookupDiags.h"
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
        case SyntaxKind::HierarchicalBranchReference:
            return "hierarchical branch references";
        default:
            return {};
    }
}

// An analog for loop over a genvar is unrolled at elaboration [5.9.3].
bool isGenvarLoop(const ForLoopStatementSyntax& loop, const ASTContext& context) {
    for (auto init : loop.initializers) {
        auto assign = init->as_if<BinaryExpressionSyntax>();
        if (assign && assign->kind == SyntaxKind::AssignmentExpression &&
            assign->left->kind == SyntaxKind::IdentifierName) {
            auto name = assign->left->as<IdentifierNameSyntax>().identifier.valueText();
            auto symbol = Lookup::unqualified(*context.scope, name);
            if (symbol && symbol->kind == SymbolKind::Genvar)
                return true;
        }
    }
    return false;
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
    switch (syntax.kind) {
        case SyntaxKind::NatureDeclaration:
        case SyntaxKind::DisciplineDeclaration: {
            // Elsewhere the parser has already reported the declaration.
            if (asSymbol().kind != SymbolKind::CompilationUnit)
                return true;

            const Symbol& symbol =
                syntax.kind == SyntaxKind::NatureDeclaration
                    ? static_cast<const Symbol&>(
                          NatureSymbol::fromSyntax(*this, syntax.as<NatureDeclarationSyntax>()))
                    : DisciplineSymbol::fromSyntax(*this, syntax.as<DisciplineDeclarationSyntax>());
            addMember(symbol);
            if (auto previous = compilation.addVamsGlobal(symbol);
                previous && previous->getParentScope() != this) {
                auto& diag = addDiag(diag::Redefinition, symbol.location) << symbol.name;
                diag.addNote(diag::NotePreviousDefinition, previous->location);
            }
            return true;
        }
        case SyntaxKind::ParamSetDeclaration:
            if (asSymbol().kind == SymbolKind::CompilationUnit)
                vams::declareParamset(*this, syntax.as<ParamSetDeclarationSyntax>());
            return true;
        case SyntaxKind::AliasParamDeclaration:
            addDeferredMembers(syntax);
            needsPrepass = true;
            return true;
        case SyntaxKind::AnalogBlock:
            addMember(ProceduralBlockSymbol::fromSyntax(*this, syntax.as<AnalogBlockSyntax>()));
            return true;
        case SyntaxKind::AnalogFunctionDeclaration: {
            auto& decl = syntax.as<AnalogFunctionDeclarationSyntax>();
            auto [function, _] = SubroutineSymbol::fromSyntax(compilation, *decl.function, *this,
                                                              /* outOfBlock */ false);
            if (function) {
                function->setAttributes(*this, decl.attributes);
                addMember(*function);
                if (function->getArguments().empty())
                    addDiag(diag::AnalogFunctionNeedsArgument, function->location);
            }
            return true;
        }
        case SyntaxKind::BranchDeclaration: {
            // Elsewhere the parser has already reported the declaration.
            if (asSymbol().kind != SymbolKind::InstanceBody &&
                asSymbol().kind != SymbolKind::GenerateBlock) {
                return true;
            }

            auto& decl = syntax.as<BranchDeclarationSyntax>();
            for (auto declarator : decl.declarators)
                addMember(BranchSymbol::fromSyntax(*this, decl, *declarator));
            return true;
        }
        default:
            break;
    }

    auto what = describeMember(syntax.kind);
    if (what.empty())
        return false;

    reportNotYetSupported(*this, keywordRange(syntax), what);
    return true;
}

ProceduralBlockSymbol& ProceduralBlockSymbol::fromSyntax(Scope& scope,
                                                         const AnalogBlockSyntax& syntax) {
    return createProceduralBlock(scope,
                                 syntax.initialKeyword ? ProceduralBlockKind::AnalogInitial
                                                       : ProceduralBlockKind::Analog,
                                 syntax.keyword.location(), /* isFromAssertion */ false, syntax,
                                 *syntax.statement);
}

Expression* Expression::createVams(Compilation& compilation, const ExpressionSyntax& syntax,
                                   const ASTContext& context, const Type*) {
    switch (syntax.kind) {
        case SyntaxKind::InfinityLiteralExpression:
            return compilation.emplace<RealLiteral>(compilation.getRealType(),
                                                    std::numeric_limits<double>::infinity(),
                                                    syntax.sourceRange());
        case SyntaxKind::ParamsetOutputReference:
            return &vams::bindParamsetOutput(syntax.as<ParamsetOutputReferenceSyntax>(), context);
        case SyntaxKind::NatureAttributeReference:
            return &vams::bindNatureAttribute(syntax.as<NatureAttributeReferenceSyntax>(), context);
        case SyntaxKind::AnalogBuiltinCallExpression: {
            auto& call = syntax.as<AnalogBuiltinCallExpressionSyntax>();
            auto name = call.name.valueText();
            if (call.name.kind == TokenKind::PotentialKeyword ||
                call.name.kind == TokenKind::FlowKeyword)
                return &vams::bindAccess(name, call.arguments, syntax.sourceRange(), context);
            if (auto builtin = vams::findBuiltin(name, context))
                return &CallExpression::fromVamsBuiltin(*builtin, call.arguments,
                                                        syntax.sourceRange(), context);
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
    if (vams::isLeafStatement(syntax.kind))
        return &vams::bindContribution(syntax, context);
    return nullptr;
}

const Symbol* Compilation::getVamsGlobal(std::string_view name) const {
    auto it = vamsGlobals.find(name);
    return it == vamsGlobals.end() ? nullptr : it->second;
}

const NatureSymbol* Compilation::getVamsAccessNature(std::string_view name) const {
    auto it = vamsAccessNatures.find(name);
    return it == vamsAccessNatures.end() ? nullptr : it->second;
}

const Symbol* Compilation::addVamsGlobal(const Symbol& symbol) {
    if (symbol.name.empty())
        return nullptr;
    auto [it, inserted] = vamsGlobals.emplace(symbol.name, &symbol);
    if (!inserted)
        return it->second;

    if (auto nature = symbol.as_if<NatureSymbol>();
        nature && !symbol.getSyntax()->as<NatureDeclarationSyntax>().parent) {
        auto name = nature->getAccessFunctionName();
        if (!name.empty()) {
            auto [access, unique] = vamsAccessNatures.emplace(name, nature);
            if (!unique) {
                auto& diag =
                    symbol.getParentScope()->addDiag(diag::DuplicateNatureAccess, symbol.location)
                    << name;
                diag.addNote(diag::NotePreviousDefinition, access->second->location);
            }
        }
    }
    return nullptr;
}

namespace vams {

bool isAnalogFunction(const SyntaxNode& function) {
    return function.parent && function.parent->kind == SyntaxKind::AnalogFunctionDeclaration;
}

bool checkAnalogCall(const SubroutineSymbol& function, const ASTContext& context,
                     SourceRange range) {
    auto syntax = function.getSyntax();
    if (!context.flags.has(ASTFlags::Analog) && syntax && isAnalogFunction(*syntax)) {
        context.addDiag(diag::AnalogCallInDigitalContext, range) << function.name;
        return false;
    }
    return true;
}

void reportRestricted(const ASTContext& context, SourceRange range, std::string_view what) {
    std::string_view where = "analog blocks"sv;
    if (!context.flags.has(ASTFlags::Analog))
        where = "digital code"sv;
    else if (context.flags.has(ASTFlags::Function)) {
        where = "analog functions"sv;
        for (const Scope* scope = context.scope; scope;
             scope = scope->asSymbol().getParentScope()) {
            if (scope->asSymbol().kind == SymbolKind::Paramset) {
                where = "paramsets"sv;
                break;
            }
            if (scope->asSymbol().kind == SymbolKind::Subroutine)
                break;
        }
    }
    else if (context.flags.has(ASTFlags::AnalogInitial))
        where = "analog initial blocks"sv;
    context.addDiag(diag::AnalogConstructInRestrictedContext, range) << what << where;
}

bool checkAnalogStatement(const StatementSyntax& syntax, const ASTContext& context) {
    if (!context.flags.has(ASTFlags::Analog))
        return true;

    if (syntax.kind == SyntaxKind::ForLoopStatement &&
        isGenvarLoop(syntax.as<ForLoopStatementSyntax>(), context)) {
        reportNotYetSupported(context, syntax.sourceRange(), "genvar loops in analog code");
        return false;
    }

    auto block = syntax.as_if<BlockStatementSyntax>();
    // The contents of a named block are still checked.
    if (context.flags.has(ASTFlags::Function) && (syntax.label || (block && block->blockName)))
        reportRestricted(context, syntax.sourceRange(), "named blocks"sv);
    return true;
}

bool checkAnalogTiming(const TimingControlSyntax& syntax, const ASTContext& context) {
    if (!context.flags.has(ASTFlags::Analog))
        return true;
    if (context.flags.has(ASTFlags::AnalogInitial | ASTFlags::Function)) {
        reportRestricted(context, syntax.sourceRange(), "event controls"sv);
        return false;
    }
    if (syntax.kind != SyntaxKind::EventControlWithExpression &&
        syntax.kind != SyntaxKind::EventControl) {
        reportRestricted(context, syntax.sourceRange(), "digital timing controls"sv);
        return false;
    }
    return true;
}

bool checkAnalogVariable(const Symbol& symbol, const ASTContext& context, SourceRange range) {
    if (!context.flags.has(ASTFlags::Analog) || !context.flags.has(ASTFlags::Function) ||
        !symbol.isValue() || symbol.kind == SymbolKind::Parameter ||
        symbol.kind == SymbolKind::EnumValue)
        return true;

    auto function = context.scope.get();
    while (function && function->asSymbol().kind != SymbolKind::Subroutine &&
           function->asSymbol().kind != SymbolKind::Paramset)
        function = function->asSymbol().getParentScope();

    for (auto scope = symbol.getParentScope(); scope; scope = scope->asSymbol().getParentScope()) {
        if (scope == function)
            return true;
    }

    context.addDiag(diag::AnalogFunctionNonlocalVariable, range) << symbol.name;
    return false;
}

Expression* bindMissingCall(const NameSyntax& name, const InvocationExpressionSyntax* invocation,
                            const ASTContext& context) {
    if (!invocation || !context.flags.has(ASTFlags::Analog) ||
        name.kind != SyntaxKind::IdentifierName)
        return nullptr;

    auto identifier = name.as<IdentifierNameSyntax>().identifier.valueText();
    if (context.getCompilation().getVamsAccessNature(identifier))
        return &bindAccess(identifier, invocation->arguments, invocation->sourceRange(), context);

    // Under VAMS-2.3 these are identifiers, so ordinary user declarations take precedence.
    if (identifier == "expm1"sv || identifier == "ln1p"sv || identifier == "absdelta"sv ||
        identifier == "noise_table_log"sv) {
        if (auto builtin = findBuiltin(identifier, context)) {
            return &CallExpression::fromVamsBuiltin(*builtin, invocation->arguments,
                                                    invocation->sourceRange(), context);
        }
    }
    return nullptr;
}

void checkNetType(const Scope& scope, Token netType) {
    if (netType.kind == TokenKind::WRealKeyword)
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

bool isLeafStatement(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::ContributionStatement:
        case SyntaxKind::IndirectContributionStatement:
            return true;
        default:
            return false;
    }
}

void diagnose(const SubroutineSymbol& function) {
    auto syntax = function.getSyntax();
    if (!syntax || !isAnalogFunction(*syntax))
        return;

    auto& scope = *function.getParentScope();
    auto& proto = *syntax->as<FunctionDeclarationSyntax>().prototype;
    auto returnKind = proto.returnType->kind;
    if (returnKind != SyntaxKind::ImplicitType && returnKind != SyntaxKind::RealType &&
        returnKind != SyntaxKind::IntegerType && returnKind != SyntaxKind::StringType) {
        scope.addDiag(diag::InvalidAnalogFunctionType, proto.returnType->sourceRange());
    }

    for (auto arg : function.getArguments()) {
        if (!arg->getMergedVariable() && arg->getType().isIntegral() &&
            !arg->getType().isPredefinedInteger()) {
            scope.addDiag(diag::InvalidAnalogFunctionType, arg->location);
        }
    }
}

void diagnose(const NatureSymbol& symbol) {
    symbol.checkAttributes();
}

void diagnose(const DisciplineSymbol& symbol) {
    symbol.checkBindings();
}

void diagnose(const BranchSymbol& symbol) {
    symbol.getTerminals();
}

void diagnose(const ProceduralBlockSymbol& block) {
    if (!block.isAnalog())
        return;

    // Access functions, nature attribute references and port queries name a net
    // without reading it, so their operands are not visited.
    struct DirectNetReads
        : ASTVisitor<DirectNetReads, VisitFlags::Statements | VisitFlags::Expressions> {
        const Scope& scope;

        explicit DirectNetReads(const Scope& scope) : scope(scope) {}

        void handle(const BranchAccessExpression&) {}
        void handle(const NatureAttributeExpression&) {}
        void handle(const NamedValueExpression& expr) { check(expr); }
        void handle(const HierarchicalValueExpression& expr) { check(expr); }

        void check(const ValueExpressionBase& expr) {
            auto net = expr.symbol.as_if<NetSymbol>();
            if (net && getNetDomain(*net) == DisciplineDomain::Continuous) {
                scope.addDiag(diag::AnalogNetReadDirectly, expr.sourceRange) << net->name;
            }
        }
    };

    block.getBody().visit(DirectNetReads(*block.getParentScope()));
}

void diagnose(const NetSymbol& net) {
    if (net.isGround &&
        (!net.discipline || net.discipline->getDomain() != DisciplineDomain::Continuous)) {
        net.getParentScope()->addDiag(diag::GroundWithoutContinuousDiscipline, net.location)
            << net.name;
    }
}

DisciplineType findDiscipline(const Scope& scope, const DataTypeSyntax& syntax) {
    if (syntax.kind != SyntaxKind::NamedType)
        return {};

    auto& name = *syntax.as<NamedTypeSyntax>().name;
    std::string_view identifier;
    if (auto simple = name.as_if<IdentifierNameSyntax>())
        identifier = simple->identifier.valueText();
    else if (auto select = name.as_if<IdentifierSelectNameSyntax>())
        identifier = select->identifier.valueText();

    if (identifier.empty())
        return {};

    // The parent scope need not be elaborated when explicit nets are created.
    auto symbol = scope.getCompilation().getVamsGlobal(identifier);
    return {symbol ? symbol->as_if<DisciplineSymbol>() : nullptr, &syntax};
}

void setDiscipline(NetSymbol& net, DisciplineType type) {
    net.discipline = type.discipline;
    net.setDeclaredType(*type.syntax);
}

bool addDisciplineNets(const Scope& scope, const DataDeclarationSyntax& syntax,
                       const Symbol* symbol, SmallVectorBase<const NetSymbol*>& results) {
    if (symbol && symbol->kind != SymbolKind::Discipline)
        return false;
    auto type = findDiscipline(scope, *syntax.type);
    if (!type)
        return false;

    auto& comp = scope.getCompilation();
    for (auto decl : syntax.declarators) {
        auto net = comp.emplace<NetSymbol>(decl->name.valueText(), decl->name.location(),
                                           comp.getWireNetType());
        net->setFromDeclarator(*decl);
        net->setAttributes(scope, syntax.attributes);
        setDiscipline(*net, type);
        results.push_back(net);
    }
    return true;
}

bool mergeNetDeclaration(const Scope& scope, const Symbol& symbol) {
    auto net = symbol.as_if<NetSymbol>();
    if (!net || net->name.empty())
        return false;

    auto& names = scope.getUnelaboratedNameMap();
    auto it = names.find(net->name);
    if (it == names.end())
        return false;

    auto existing = it->second->as_if<NetSymbol>();
    if (!existing ||
        (!existing->isGround && !net->isGround && !existing->discipline && !net->discipline))
        return false;

    // A ground or discipline declaration may supplement a declaration of the same net.
    if (existing->discipline && net->discipline) {
        auto& diag = scope.addDiag(diag::RedeclaredNetDiscipline, net->location) << net->name;
        diag.addNote(diag::NotePreviousDefinition, existing->location);
        return true;
    }

    if (existing->isGround && net->isGround)
        return false;

    auto& merged = const_cast<NetSymbol&>(*existing);
    merged.isGround |= net->isGround;
    if (net->discipline) {
        setDiscipline(merged, {net->discipline, net->getDeclaredType()->getTypeSyntax()});
        if (auto dimensions = net->getDeclaredType()->getDimensionSyntax())
            merged.getDeclaredType()->setDimensionSyntax(*dimensions);
        if (auto initializer = net->getDeclaredType()->getInitializerSyntax())
            merged.getDeclaredType()->setInitializerSyntax(
                *initializer, net->getDeclaredType()->getInitializerLocation());
    }
    return true;
}

const Type* resolveNetType(const Symbol& symbol, const ASTContext& context,
                           const SyntaxList<VariableDimensionSyntax>* dimensions) {
    auto net = symbol.as_if<NetSymbol>();
    if (!net || !net->discipline)
        return nullptr;

    auto& comp = context.getCompilation();
    bool continuous = net->discipline->getDomain() == DisciplineDomain::Continuous;
    const Type* type = &comp.getType(continuous ? SyntaxKind::RealType : SyntaxKind::LogicType);
    auto& name = *net->getDeclaredType()->getTypeSyntax()->as<NamedTypeSyntax>().name;
    if (auto select = name.as_if<IdentifierSelectNameSyntax>()) {
        for (size_t i = select->selectors.size(); i > 0; i--) {
            auto& syntax = *select->selectors[i - 1];
            auto dim = context.evalPackedDimension(syntax);
            if (!dim.isRange())
                return &comp.getErrorType();
            if (continuous)
                type = &FixedSizeUnpackedArrayType::fromDim(comp, context, *type, dim.range,
                                                            syntax);
            else
                type = &PackedArrayType::fromSyntax(context, *type, dim, syntax);
        }
    }

    if (dimensions)
        type = &comp.getType(*type, *dimensions, context);
    return type;
}

bool isAnalogBus(const Symbol& symbol) {
    auto net = symbol.as_if<NetSymbol>();
    return net && net->discipline && net->discipline->getDomain() == DisciplineDomain::Continuous;
}

void serializeNet(const NetSymbol& net, ASTSerializer& serializer) {
    if (net.discipline)
        serializer.writeLink("discipline", *net.discipline);
    if (net.isGround)
        serializer.write("isGround", true);
}

} // namespace vams

} // namespace slang::ast
