//------------------------------------------------------------------------------
// VamsElaboration.cpp
// Elaboration of Verilog-AMS constructs
//
// SPDX-FileCopyrightText: Chunzheng Wang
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
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"

namespace slang::ast {

using namespace parsing;
using namespace syntax;

namespace {

// Names used in diag::VamsNotYetSupported. An empty result means the kind is not
// an AMS construct of that category.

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
            if (symbol.name.empty())
                return true;

            addMember(symbol);
            if (auto previous = compilation.getVamsState().addGlobal(symbol);
                previous && previous->getParentScope() != this &&
                !vams::isSameDeclaration(compilation, *previous, symbol)) {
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
        case SyntaxKind::OutOfContextNetDeclaration:
            // These only affect discipline resolution, which reads them [3.10].
            return true;
        case SyntaxKind::ConnectRulesDeclaration:
            // The parser only allows these at the top level.
            addMember(
                ConnectRulesSymbol::fromSyntax(*this, syntax.as<ConnectRulesDeclarationSyntax>()));
            return true;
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
    return false;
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
    if (syntax.kind == SyntaxKind::ParamSetAssignment)
        return context.getCompilation().emplace<EmptyStatement>(syntax.sourceRange());
    if (vams::isLeafStatement(syntax.kind))
        return &vams::bindContribution(syntax, context);
    return nullptr;
}

namespace vams {

bool isSameDeclaration(const Compilation& compilation, const Symbol& first, const Symbol& second) {
    auto sourceManager = compilation.getSourceManager();
    if (!sourceManager)
        return false;

    // The same place in the same file, which different include paths may name
    // differently, as `disciplines.vams` and `include/../disciplines.vams`.
    auto a = sourceManager->getFullyOriginalLoc(first.location);
    auto b = sourceManager->getFullyOriginalLoc(second.location);
    if (a.offset() != b.offset())
        return false;

    auto entryA = sourceManager->getFileEntryRefForID(a.buffer());
    auto entryB = sourceManager->getFileEntryRefForID(b.buffer());
    if (entryA && entryB && !entryA.isVirtualFile() && !entryB.isVirtualFile())
        return entryA.getFileEntry() == entryB.getFileEntry();

    return sourceManager->getCanonicalPath(a.buffer()) ==
           sourceManager->getCanonicalPath(b.buffer());
}

bool isAnalogFunction(const SyntaxNode& function) {
    return function.parent && function.parent->kind == SyntaxKind::AnalogFunctionDeclaration;
}

bool checkAnalogArgumentDirection(const Scope& scope, Token name,
                                  std::span<const FormalArgumentSymbol* const> preceding) {
    auto syntax = scope.asSymbol().getSyntax();
    if (!syntax || !isAnalogFunction(*syntax) || name.valueText().empty())
        return true;

    SourceLocation previous;
    auto earlier = scope.getUnelaboratedNameMap().find(name.valueText());
    if (earlier != scope.getUnelaboratedNameMap().end() &&
        earlier->second->kind == SymbolKind::FormalArgument) {
        previous = earlier->second->location;
    }
    else {
        auto sameDeclaration = std::ranges::find_if(preceding, [&](const auto* argument) {
            return argument->name == name.valueText();
        });
        if (sameDeclaration != preceding.end())
            previous = (*sameDeclaration)->location;
    }
    if (!previous)
        return true;

    auto& diag = scope.addDiag(diag::DuplicateAnalogArgumentDirection, name.range())
                 << name.valueText();
    diag.addNote(diag::NotePreviousDefinition, previous);
    return false;
}

bool checkAnalogCall(const SubroutineSymbol& function, const ASTContext& context,
                     SourceRange range) {
    auto syntax = function.getSyntax();
    const bool analogFunction = syntax && isAnalogFunction(*syntax);
    if (!context.flags.has(ASTFlags::Analog) && analogFunction) {
        context.addDiag(diag::AnalogCallInDigitalContext, range) << function.name;
        return false;
    }
    if (context.flags.has(ASTFlags::Analog) && !analogFunction &&
        function.subroutineKind == SubroutineKind::Function) {
        context.addDiag(diag::DigitalCallInAnalogContext, range) << function.name;
        return false;
    }
    return true;
}

PortSymbol* createUndirectedPort(const Scope& scope, std::string_view externalName,
                                 SourceLocation externalLoc, const PortReferenceSyntax& syntax) {
    auto name = syntax.name.valueText();
    auto symbol = name.empty() ? nullptr : scope.find(name);
    auto net = symbol ? symbol->as_if<NetSymbol>() : nullptr;
    if (!net || !net->discipline)
        return nullptr;

    scope.addDiag(diag::VamsPortWithoutDirection, externalLoc) << name;

    auto port = scope.getCompilation().emplace<PortSymbol>(externalName, net->location,
                                                           /* isAnsiPort */ false);
    port->setSyntax(syntax);
    port->externalLoc = externalLoc;
    port->direction = ArgumentDirection::InOut;
    port->internalSymbol = net;
    return port;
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

const Statement* bindAnalogStatement(const StatementSyntax& syntax, const ASTContext& context,
                                     Statement::StatementContext& stmtCtx) {
    if (!context.flags.has(ASTFlags::Analog))
        return nullptr;

    if (syntax.kind == SyntaxKind::ForLoopStatement &&
        isGenvarLoop(syntax.as<ForLoopStatementSyntax>(), context)) {
        return &bindGenvarLoop(syntax.as<ForLoopStatementSyntax>(), context, stmtCtx);
    }

    auto block = syntax.as_if<BlockStatementSyntax>();
    // The contents of a named block are still checked.
    if (context.flags.has(ASTFlags::Function) && (syntax.label || (block && block->blockName)))
        reportRestricted(context, syntax.sourceRange(), "named blocks"sv);
    return nullptr;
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
    if (!invocation || name.kind != SyntaxKind::IdentifierName)
        return nullptr;

    auto identifier = name.as<IdentifierNameSyntax>().identifier.valueText();
    auto state = context.getCompilation().getVamsStateIfPresent();
    if (state && state->findAccessNature(identifier))
        return &bindAccess(identifier, invocation->arguments, invocation->sourceRange(), context);

    // Under VAMS-2.3 these are identifiers, so ordinary user declarations take precedence.
    const bool analog = context.flags.has(ASTFlags::Analog);
    if ((analog && (identifier == "expm1"sv || identifier == "ln1p"sv ||
                    identifier == "noise_table_log"sv)) ||
        ((analog || context.flags.has(ASTFlags::EventExpression)) && identifier == "absdelta"sv)) {
        if (auto builtin = findBuiltin(identifier, context)) {
            return &CallExpression::fromVamsBuiltin(*builtin, invocation->arguments,
                                                    invocation->sourceRange(), context);
        }
    }

    // Synopsys VCS digital event functions (snps_above, snps_cross, snps_absdelta)
    // have no '$' prefix; user declarations take precedence because bindMissingCall
    // runs only when ordinary lookup fails.
    if (context.getCompilation().hasSynopsysAmsCompat()) {
        if (auto snps = findSynopsysEventBuiltin(identifier)) {
            return &CallExpression::fromVamsBuiltin(*snps, invocation->arguments,
                                                    invocation->sourceRange(), context);
        }
    }
    return nullptr;
}

const ExpressionSyntax& stripValueRanges(const ExpressionSyntax& expr) {
    if (expr.kind == SyntaxKind::ParamValueRangeExpression)
        return *expr.as<ParamValueRangeExpressionSyntax>().expr;
    return expr;
}

bool isLeafStatement(SyntaxKind kind) {
    switch (kind) {
        case SyntaxKind::ParamSetAssignment:
        case SyntaxKind::ContributionStatement:
        case SyntaxKind::IndirectContributionStatement:
            return true;
        default:
            return false;
    }
}

bool isInVamsSource(const Scope& scope) {
    auto state = scope.getCompilation().getVamsStateIfPresent();
    if (!state || !state->hasVamsSource())
        return false;

    // The syntax tells, also for blocks and functions whose members are made
    // before they join their module. Paramsets and analog functions exist only
    // in Verilog-AMS; a file can mix modules of both languages.
    if (scope.asSymbol().kind == SymbolKind::Paramset)
        return true;
    for (auto syntax = scope.asSymbol().getSyntax(); syntax; syntax = syntax->parent) {
        if (syntax->kind == SyntaxKind::ParamSetDeclaration || isAnalogFunction(*syntax))
            return true;
        if (ModuleDeclarationSyntax::isKind(syntax->kind))
            return state->isVamsElement(syntax->as<ModuleDeclarationSyntax>());
    }

    if (auto body = scope.getContainingInstance()) {
        if (auto syntax = body->getDefinition().getSyntax())
            return state->isVamsElement(syntax->as<ModuleDeclarationSyntax>());
    }
    return false;
}

void checkContinuousAssignment(const Expression& expression, const ASTContext& context) {
    auto assignment = expression.as_if<AssignmentExpression>();
    if (!assignment || !isInVamsSource(*context.scope))
        return;

    auto check = [&](auto& self, const Expression& lhs) -> void {
        if (auto concat = lhs.as_if<ConcatenationExpression>()) {
            for (auto operand : concat->operands())
                self(self, *operand);
            return;
        }
        auto symbol = lhs.getSymbolReference();
        if (symbol && VariableSymbol::isKind(symbol->kind)) {
            context.addDiag(diag::VamsContinuousAssignToVariable, lhs.sourceRange) << symbol->name;
        }
    };
    check(check, assignment->left());
}

namespace {

// The standard mathematical and transcendental functions [4.3.1, 4.3.2], whose
// results are constant when their arguments are, in both the $ style and the
// traditional Verilog-AMS style of Table 4-14, where log is the decimal one.
bool isMathFunction(std::string_view name) {
    static constexpr std::string_view names[] = {
        "ln"sv,   "ln1p"sv, "log10"sv, "log"sv,   "exp"sv,   "expm1"sv, "sqrt"sv,
        "min"sv,  "max"sv,  "abs"sv,   "pow"sv,   "floor"sv, "ceil"sv,  "sin"sv,
        "cos"sv,  "tan"sv,  "asin"sv,  "acos"sv,  "atan"sv,  "atan2"sv, "hypot"sv,
        "sinh"sv, "cosh"sv, "tanh"sv,  "asinh"sv, "acosh"sv, "atanh"sv};
    if (name.starts_with('$'))
        name.remove_prefix(1);
    return std::ranges::find(names, name) != std::end(names);
}

// Whether an expression that doesn't evaluate is still a constant one because
// it reads system parameters such as $mfactor, which are parameters whose
// values come from the instance [6.3.6]. Everything else in it must be
// constant: a mathematical function of constants, or a call that evaluates,
// which rules out $abstime, $temperature, and $simparam; and it may not read
// signals.
bool readsOnlySystemParameters(const Expression& expr, const ASTContext& context) {
    bool systemParameter = false;
    bool other = false;
    expr.visit(makeVisitor(
        [&](auto& visitor, const CallExpression& call) {
            if (call.isSystemCall() &&
                LexerFacts::isVamsSystemParameter(call.getSubroutineName())) {
                systemParameter = true;
            }
            else if (call.isSystemCall() && isMathFunction(call.getSubroutineName())) {
                visitor.visitDefault(call);
            }
            else {
                other |= !context.tryEval(call);
            }
        },
        [&](auto&, const NamedValueExpression& value) {
            auto kind = value.symbol.kind;
            other |= kind != SymbolKind::Parameter && kind != SymbolKind::EnumValue &&
                     kind != SymbolKind::Specparam;
        },
        [&](auto&, const HierarchicalValueExpression&) { other = true; },
        [&](auto&, const ArbitrarySymbolExpression&) { other = true; },
        [&](auto&, const BranchAccessExpression&) { other = true; }));
    return systemParameter && !other;
}

} // namespace

void checkVariableInitializer(const Symbol& symbol, const Expression& initializer,
                              const ASTContext& context) {
    if (symbol.kind != SymbolKind::Variable || initializer.bad() ||
        !isInVamsSource(*context.scope)) {
        return;
    }

    ASTContext constContext = context;
    constContext.flags |= ASTFlags::NonProcedural;
    if (!constContext.tryEval(initializer) &&
        !readsOnlySystemParameters(initializer, constContext)) {
        context.addDiag(diag::VamsNonConstantInitializer, initializer.sourceRange) << symbol.name;
    }
}

void diagnose(const SubroutineSymbol& function) {
    auto syntax = function.getSyntax();
    if (!syntax || !isAnalogFunction(*syntax)) {
        if (hasVamsSource(function.getCompilation()))
            checkDigitalBody(function.getBody(), function);
        return;
    }

    auto& scope = *function.getParentScope();
    auto& proto = *syntax->as<FunctionDeclarationSyntax>().prototype;
    auto returnKind = proto.returnType->kind;
    if (returnKind != SyntaxKind::ImplicitType && returnKind != SyntaxKind::RealType &&
        returnKind != SyntaxKind::IntegerType && returnKind != SyntaxKind::StringType) {
        scope.addDiag(diag::InvalidAnalogFunctionType, proto.returnType->sourceRange());
    }

    checkContinuousBody(function.getBody(), function);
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

void diagnose(const ConnectRulesSymbol& symbol) {
    symbol.getInsertionRules();
}

void diagnose(const BranchSymbol& symbol) {
    symbol.getTerminals();
}

bool isNullPatternElement(const ExpressionSyntax& syntax) {
    return syntax.kind == SyntaxKind::EmptyIdentifierName;
}

ConstantValue checkNodeset(const Scope& scope, const NetSymbol& net,
                           const DisciplineSymbol& discipline, const ExpressionSyntax& nodeset) {
    // Only a continuous net has a nodeset; it is constant, and for a bus it is an
    // array whose null elements leave those bits without one [3.6.3.2].
    if (discipline.getDomain() != DisciplineDomain::Continuous) {
        scope.addDiag(diag::DiscreteNodeset, nodeset.sourceRange()) << net.name << discipline.name;
        return {};
    }

    auto& comp = scope.getCompilation();
    ASTContext context(scope, LookupLocation::max);
    auto check = [&](const Type& type, const ExpressionSyntax& value) -> ConstantValue {
        auto& expr = Expression::bindRValue(type, value, value.sourceRange(), context);
        if (expr.bad())
            return {};
        return context.eval(expr);
    };

    // A scalar takes a real, and a bus an array of them, one per bit; any form
    // of such an array will do, like '{4{1.5}} or an array parameter.
    auto& type = net.getType();
    if (!type.isIntegral() || type.getBitWidth() <= 1)
        return check(comp.getRealType(), nodeset);

    // A simple pattern can leave elements null, which the array type can't, and
    // may give fewer values than bits.
    auto pattern = nodeset.as_if<AssignmentPatternExpressionSyntax>();
    auto elements = pattern ? pattern->pattern->as_if<SimpleAssignmentPatternSyntax>() : nullptr;
    if (!elements) {
        auto width = int32_t(type.getBitWidth());
        auto& array = FixedSizeUnpackedArrayType::fromDim(comp, context, comp.getRealType(),
                                                          {0, width - 1}, nodeset.sourceRange());
        return check(array, nodeset);
    }

    if (elements->items.size() > type.getBitWidth()) {
        scope.addDiag(diag::NodesetTooManyValues, nodeset.sourceRange())
            << net.name << elements->items.size() << type.getBitWidth();
    }

    std::vector<ConstantValue> values;
    for (auto element : elements->items)
        values.push_back(isNullPatternElement(*element) ? ConstantValue()
                                                        : check(comp.getRealType(), *element));
    return values;
}

namespace {

const ModuleDeclarationSyntax* findModuleSyntax(const SyntaxNode* node) {
    while (node && node->kind != SyntaxKind::ModuleDeclaration)
        node = node->parent;
    return node ? &node->as<ModuleDeclarationSyntax>() : nullptr;
}

const ExpressionSyntax* findInitializer(const DataDeclarationSyntax& declaration,
                                        std::string_view name) {
    for (auto declarator : declaration.declarators) {
        if (declarator->name.valueText() == name && declarator->initializer)
            return declarator->initializer->expr;
    }
    return nullptr;
}

} // namespace

const ExpressionSyntax* findNodeset(const NetSymbol& net) {
    // The initializer of a net discipline declaration is the net's nodeset, an
    // initial guess for the analog solver rather than a driver [3.6.3.2].
    if (!net.discipline)
        return nullptr;

    auto typeSyntax = net.getDeclaredType()->getTypeSyntax();
    if (auto declaration = typeSyntax && typeSyntax->parent
                               ? typeSyntax->parent->as_if<DataDeclarationSyntax>()
                               : nullptr) {
        return findInitializer(*declaration, net.name);
    }

    // A port declared with a net type, like `inout wire p;`, takes its
    // discipline from a separate declaration such as `electrical p = 1.5;`.
    if (!net.getFirstPortBackref())
        return nullptr;
    auto module = findModuleSyntax(net.getSyntax());
    if (!module)
        return nullptr;
    for (auto member : module->members) {
        auto data = member->as_if<DataDeclarationSyntax>();
        auto named = data ? data->type->as_if<NamedTypeSyntax>() : nullptr;
        if (named && named->name->getFirstToken().valueText() == net.discipline->name) {
            if (auto initializer = findInitializer(*data, net.name))
                return initializer;
        }
    }
    return nullptr;
}

namespace {

void diagnoseNodeset(const NetSymbol& net) {
    if (auto nodeset = findNodeset(net))
        checkNodeset(*net.getParentScope(), net, *net.discipline, *nodeset);
}

} // namespace

void diagnose(const NetSymbol& net) {
    diagnoseWreal(net);
    diagnoseNodeset(net);
    if (net.isGround && !net.name.empty() &&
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
    auto symbol = scope.getCompilation().getVamsState().findGlobal(identifier);
    return {symbol ? symbol->as_if<DisciplineSymbol>() : nullptr, &syntax};
}

DisciplineType findPortDiscipline(const Scope& scope, const NetPortHeaderSyntax& header) {
    if (!header.discipline)
        return findDiscipline(scope, *header.dataType);

    auto discipline = findDiscipline(scope, *header.discipline);
    auto name = header.discipline->getFirstToken().valueText();
    if (!discipline && !name.empty())
        scope.addDiag(diag::UnknownWrealDiscipline, header.discipline->sourceRange()) << name;
    return {discipline.discipline, header.dataType};
}

void setDiscipline(NetSymbol& net, DisciplineType type) {
    net.discipline = type.discipline;
    if (isWreal(net) && net.getDeclaredType()->getTypeSyntax()) {
        // A separate scalar discipline declaration adds a binding without changing
        // the real net's existing range [3.6.3].
        auto named = type.syntax->as_if<NamedTypeSyntax>();
        if (named && named->name->kind == SyntaxKind::IdentifierName)
            return;
    }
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

        // The initializer is a nodeset, an initial guess for the analog solver,
        // not a driver of the net; see diagnoseNodeset [3.6.3.2].
        net->setSyntax(*decl);
        if (!decl->dimensions.empty())
            net->getDeclaredType()->setDimensionSyntax(decl->dimensions);
        net->setAttributes(scope, syntax.attributes);
        setDiscipline(*net, type);
        results.push_back(net);
    }
    return true;
}

namespace {

// The non-ANSI port declaration of the given name in the given module, if any.
const PortDeclarationSyntax* findPortDeclaration(const ModuleDeclarationSyntax& module,
                                                 std::string_view name) {
    for (auto member : module.members) {
        if (auto port = member->as_if<PortDeclarationSyntax>()) {
            for (auto declarator : port->declarators) {
                if (declarator->name.valueText() == name)
                    return port;
            }
        }
    }
    return nullptr;
}

// Whether a port declaration like `output reg o` or `input wire i` creates the
// port's variable or net itself, rather than naming one declared in the body.
bool declaresPortType(const PortHeaderSyntax& header) {
    if (auto variable = header.as_if<VariablePortHeaderSyntax>())
        return variable->varKeyword || variable->dataType->kind != SyntaxKind::ImplicitType;
    return header.kind == SyntaxKind::NetPortHeader;
}

bool hasPackedDimensions(const PortHeaderSyntax& header) {
    const DataTypeSyntax* type = nullptr;
    if (auto variable = header.as_if<VariablePortHeaderSyntax>())
        type = variable->dataType;
    else if (auto net = header.as_if<NetPortHeaderSyntax>())
        type = net->dataType;

    if (auto integer = type ? type->as_if<IntegerTypeSyntax>() : nullptr)
        return !integer->dimensions.empty();
    if (auto implicit = type ? type->as_if<ImplicitTypeSyntax>() : nullptr)
        return !implicit->dimensions.empty();
    return false;
}

// Whether the given net comes from a discipline declaration, like `ddiscrete o;`,
// of a port whose declaration creates the port's own variable or net, like
// `output reg o;`. The discipline then goes to that symbol; see applyPortDiscipline.
bool isTypedPortDiscipline(const NetSymbol& net) {
    auto declaration = net.getSyntax() ? net.getSyntax()->parent : nullptr;
    if (!net.discipline || !declaration || declaration->kind != SyntaxKind::DataDeclaration)
        return false;

    auto module = findModuleSyntax(declaration);
    auto port = module ? findPortDeclaration(*module, net.name) : nullptr;
    return port && declaresPortType(*port->header);
}

} // namespace

namespace {

// A reference to a signal: a net or variable, a select of one, or a
// concatenation of such references, as converted to the port's type.
bool isSignalReference(const Expression& expr) {
    switch (expr.kind) {
        case ExpressionKind::Conversion: {
            auto& conversion = expr.as<ConversionExpression>();
            return conversion.isImplicit() && isSignalReference(conversion.operand());
        }
        case ExpressionKind::NamedValue:
        case ExpressionKind::HierarchicalValue:
            return true;
        case ExpressionKind::ElementSelect:
            return isSignalReference(expr.as<ElementSelectExpression>().value());
        case ExpressionKind::RangeSelect:
            return isSignalReference(expr.as<RangeSelectExpression>().value());
        case ExpressionKind::MemberAccess:
            return isSignalReference(expr.as<MemberAccessExpression>().value());
        case ExpressionKind::Concatenation:
            return std::ranges::all_of(expr.as<ConcatenationExpression>().operands(),
                                       [](auto operand) { return isSignalReference(*operand); });
        default:
            return false;
    }
}

} // namespace

void checkPortConnection(const PortSymbol* port, const Expression& actual,
                         const ASTContext& context) {
    // An expression can supply the value of an input port only if it is a
    // digital port [6.2.2]; a continuous one connects to signals.
    if (!port || actual.bad() || port->direction != ArgumentDirection::In)
        return;

    auto net = port->internalSymbol ? port->internalSymbol->as_if<NetSymbol>() : nullptr;
    if (net && getNetDomain(*net) == DisciplineDomain::Continuous && !isSignalReference(actual))
        context.addDiag(diag::ContinuousPortExpression, actual.sourceRange) << port->name;
}

void applyPortDiscipline(const Scope& scope, const Symbol& symbol, const PortHeaderSyntax& header) {
    // `output reg o; ddiscrete o;` and `input wire i; electrical i;` declare one
    // port, as the separate declarations `output o; reg o; ddiscrete o;` do [6.5.2.2].
    auto module = declaresPortType(header) ? findModuleSyntax(&header) : nullptr;
    if (!module)
        return;

    auto& state = scope.getCompilation().getVamsState();
    auto net = symbol.as_if<NetSymbol>();
    auto variable = symbol.as_if<VariableSymbol>();
    for (auto member : module->members) {
        auto data = member->as_if<DataDeclarationSyntax>();
        auto discipline = data ? findDiscipline(scope, *data->type).discipline : nullptr;
        if (!discipline)
            continue;

        for (auto declarator : data->declarators) {
            if (declarator->name.valueText() != symbol.name)
                continue;

            auto location = declarator->name.location();
            if (net ? net->discipline != nullptr
                    : variable && state.getDiscipline(*variable) != nullptr) {
                auto& diag = scope.addDiag(diag::RedeclaredNetDiscipline, location) << symbol.name;
                diag.addNote(diag::NotePreviousDefinition, symbol.location);
                continue;
            }

            if (net)
                const_cast<NetSymbol*>(net)->discipline = discipline;
            else if (variable)
                state.setDiscipline(*variable, *discipline);

            auto named = data->type->as_if<NamedTypeSyntax>();
            if (named && named->name->kind != SyntaxKind::IdentifierSelectName &&
                hasPackedDimensions(header)) {
                scope.addDiag(diag::VamsPortRangeOmitted, location) << symbol.name;
            }
        }
    }
}

bool mergeNetDeclaration(const Scope& scope, const Symbol& symbol) {
    auto net = symbol.as_if<NetSymbol>();
    if (!net || net->name.empty())
        return false;

    auto& names = scope.getUnelaboratedNameMap();
    auto it = names.find(net->name);
    if (it == names.end())
        return isTypedPortDiscipline(*net);

    // A discipline declaration on its own, like `ddiscrete r;`, gives a variable
    // declared elsewhere its discipline [3.6]; `wire ddiscrete r;` declares a net.
    if (auto variable = it->second->as_if<VariableSymbol>()) {
        auto declaration = net->getSyntax() ? net->getSyntax()->parent : nullptr;
        if (!net->discipline || !declaration || declaration->kind != SyntaxKind::DataDeclaration)
            return false;

        auto& state = scope.getCompilation().getVamsState();
        if (state.getDiscipline(*variable)) {
            auto& diag = scope.addDiag(diag::RedeclaredNetDiscipline, net->location) << net->name;
            diag.addNote(diag::NotePreviousDefinition, variable->location);
        }
        else {
            state.setDiscipline(*variable, *net->discipline);
        }
        return true;
    }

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

// For a net that a discipline declaration without a range gives its discipline,
// the packed dimensions of the port declaration of the same name, if any.
std::optional<std::span<const VariableDimensionSyntax* const>> findPortDimensions(
    const NetSymbol& net) {
    auto declarator = net.getSyntax();
    auto declaration = declarator ? declarator->parent : nullptr;
    if (!declaration || declaration->kind != SyntaxKind::DataDeclaration)
        return std::nullopt;

    auto module = findModuleSyntax(declaration);
    auto port = module ? findPortDeclaration(*module, net.name) : nullptr;
    auto header = port ? port->header->as_if<VariablePortHeaderSyntax>() : nullptr;
    auto implicit = header ? header->dataType->as_if<ImplicitTypeSyntax>() : nullptr;
    if (!implicit || implicit->dimensions.empty())
        return std::nullopt;
    return std::span<const VariableDimensionSyntax* const>(implicit->dimensions);
}

const Type* resolveNetType(const Symbol& symbol, const ASTContext& context,
                           const SyntaxList<VariableDimensionSyntax>* dimensions) {
    auto net = symbol.as_if<NetSymbol>();
    if (!net)
        return nullptr;
    if (isWreal(*net))
        return &resolveWrealType(*net, context, dimensions);
    if (!net->discipline)
        return nullptr;

    // Code reaches a continuous net only through access functions [3.13.3], and
    // digital code sees any net as discrete, so the data type only gives the net
    // its shape: a logic scalar or vector, whatever the domain.
    // A port declaration like `input wire [3:0] i;` gives the net its type, and a
    // separate `electrical i;` only its discipline.
    auto typeSyntax = net->getDeclaredType()->getTypeSyntax();
    auto named = typeSyntax ? typeSyntax->as_if<NamedTypeSyntax>() : nullptr;
    if (!named)
        return nullptr;

    auto& comp = context.getCompilation();
    const Type* type = &comp.getLogicType();
    auto& name = *named->name;
    if (auto select = name.as_if<IdentifierSelectNameSyntax>()) {
        for (size_t i = select->selectors.size(); i > 0; i--) {
            auto& syntax = *select->selectors[i - 1];
            auto dim = context.evalPackedDimension(syntax);
            if (!dim.isRange())
                return &comp.getErrorType();
            type = &PackedArrayType::fromSyntax(context, *type, dim, syntax);
        }
    }
    else if (auto portDimensions = findPortDimensions(*net)) {
        // `input [3:0] a; electrical a;` gives the discipline to the whole port,
        // as tools do: the port declaration gives the net its shape. The LRM
        // wants the ranges spelled out in both declarations [6.5.2.2].
        context.addDiag(diag::VamsPortRangeOmitted, net->location) << net->name;
        for (size_t i = portDimensions->size(); i > 0; i--) {
            auto& syntax = *(*portDimensions)[i - 1];
            auto dim = context.evalPackedDimension(syntax);
            if (!dim.isRange())
                return &comp.getErrorType();
            type = &PackedArrayType::fromSyntax(context, *type, dim, syntax);
        }
    }

    if (dimensions)
        type = &comp.getType(*type, *dimensions, context);
    return type;
}

void serializeNet(const NetSymbol& net, ASTSerializer& serializer) {
    if (net.discipline)
        serializer.writeLink("discipline", *net.discipline);
    if (net.isGround)
        serializer.write("isGround", true);
}

} // namespace vams

} // namespace slang::ast
