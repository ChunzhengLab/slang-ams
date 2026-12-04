//------------------------------------------------------------------------------
// VamsAccess.cpp
// Verilog-AMS branch probes and contributions
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/ast/vams/VamsAccess.h"

#include "VamsElaboration.h"

#include "slang/ast/ASTSerializer.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast {

using namespace parsing;
using namespace syntax;

ConstantValue BranchAccessExpression::evalImpl(EvalContext& context) const {
    context.addDiag(diag::AnalogAccessNotConstant, sourceRange);
    return nullptr;
}

bool BranchAccessExpression::isEquivalentImpl(const BranchAccessExpression& rhs) const {
    return &nature == &rhs.nature && quantity == rhs.quantity &&
           std::ranges::equal(operands, rhs.operands, [](const auto* lhs, const auto* rhs) {
               return lhs->isEquivalentTo(*rhs);
           });
}

void BranchAccessExpression::serializeTo(ASTSerializer& serializer) const {
    serializer.writeLink("nature", nature);
    serializer.write("quantity", toString(quantity));
    serializer.startArray("operands");
    for (auto operand : operands)
        serializer.serialize(*operand);
    serializer.endArray();
}

bool NatureAttributeExpression::isEquivalentImpl(const NatureAttributeExpression& rhs) const {
    return &attribute == &rhs.attribute && net.isEquivalentTo(rhs.net);
}

void NatureAttributeExpression::serializeTo(ASTSerializer& serializer) const {
    serializer.write("net", net);
    serializer.write("attribute", attribute.name);
    serializer.write("value", attribute.getValue());
}

Statement::EvalResult ContributionStatement::evalImpl(EvalContext& context) const {
    context.addDiag(diag::AnalogAccessNotConstant, sourceRange);
    return EvalResult::Fail;
}

void ContributionStatement::serializeTo(ASTSerializer& serializer) const {
    serializer.write("target", target);
    if (equation)
        serializer.write("equation", *equation);
    serializer.write("value", value);
}

namespace vams {

namespace {

const Expression* selectVector(std::span<const ElementSelectSyntax* const> selectors,
                               std::optional<ConstantRange> range, SourceRange sourceRange,
                               const ASTContext& context) {
    if (selectors.size() == 1 && range) {
        auto selector = selectors.front()->selector;
        if (auto bit = selector ? selector->as_if<BitSelectSyntax>() : nullptr) {
            auto& index = Expression::bind(*bit->expr, context);
            if (index.bad())
                return nullptr;
            if (auto value = context.evalInteger(index); value && range->containsPoint(*value))
                return &index;
            context.addDiag(diag::InvalidAnalogAccessIndex, bit->sourceRange());
            return nullptr;
        }
    }

    context.addDiag(diag::InvalidAnalogAccessIndex, sourceRange);
    return nullptr;
}

const InstanceBodySymbol* findInstance(const ExpressionSyntax& syntax, const ASTContext& context) {
    auto name = syntax.as_if<NameSyntax>();
    if (!name) {
        context.addDiag(diag::InvalidBranchInstance, syntax.sourceRange());
        return nullptr;
    }

    LookupResult lookup;
    Lookup::name(*name, context, LookupFlags::ForceHierarchical, lookup);
    lookup.reportDiags(context);
    if (!lookup.found)
        return nullptr;

    if (auto instance = lookup.found->as_if<InstanceSymbol>(); instance && lookup.selectors.empty())
        return &instance->body;
    context.addDiag(diag::InvalidBranchInstance, syntax.sourceRange());
    return nullptr;
}

struct AccessTarget {
    const BranchSymbol* branch = nullptr;
    const PortSymbol* port = nullptr;
    const NetSymbol* portAlias = nullptr;
    std::array<const DisciplineSymbol*, 2> disciplines = {};
    size_t netCount = 0;
    SmallVector<const Expression*, 3> operands;

    bool addPort(const PortBranchExpressionSyntax& syntax, const ASTContext& context) {
        SmallVector<const ElementSelectSyntax*, 2> selectors;
        port = resolvePortBranch(*syntax.port, context, selectors, &portAlias);
        if (!port && !portAlias)
            return false;

        auto net = portAlias;
        if (port && port->internalSymbol)
            net = port->internalSymbol->as_if<NetSymbol>();
        if (!net) {
            context.addDiag(diag::InvalidBranchTerminal, syntax.sourceRange());
            return false;
        }

        if (!net->discipline) {
            context.addDiag(diag::BranchTerminalWithoutDiscipline, syntax.sourceRange())
                << net->name;
            return false;
        }

        disciplines[0] = net->discipline;
        auto& comp = context.getCompilation();
        comp.noteReference(*net);
        const Symbol& operand = port ? static_cast<const Symbol&>(*port) : *portAlias;
        operands.push_back(comp.emplace<ArbitrarySymbolExpression>(
            *context.scope, operand, comp.getVoidType(), nullptr, syntax.sourceRange()));

        auto& type = port ? port->getType() : portAlias->getType();
        const bool isBus = type.isPackedArray() || type.isUnpackedArray();
        if (isBus || !selectors.empty()) {
            auto range = isBus ? std::optional(type.getFixedRange()) : std::nullopt;
            if (auto index = selectVector(selectors, range, syntax.sourceRange(), context))
                operands.push_back(index);
            else
                return false;
        }
        return true;
    }

    bool addTerminal(const ExpressionSyntax& syntax, const ASTContext& context, bool onlyArgument) {
        if (auto portSyntax = syntax.as_if<PortBranchExpressionSyntax>()) {
            if (onlyArgument)
                return addPort(*portSyntax, context);
            context.addDiag(diag::BadAnalogAccessArguments, syntax.sourceRange());
            return false;
        }

        if (onlyArgument) {
            if (auto name = syntax.as_if<NameSyntax>()) {
                LookupResult lookup;
                Lookup::name(*name, context, LookupFlags::None, lookup);
                branch = lookup.found ? lookup.found->as_if<BranchSymbol>() : nullptr;
                if (branch) {
                    lookup.reportDiags(context);
                    if (lookup.hasError())
                        return false;

                    auto& comp = context.getCompilation();
                    auto hierRef = HierarchicalReference::fromLookup(comp, lookup);
                    operands.push_back(comp.emplace<ArbitrarySymbolExpression>(
                        *context.scope, *branch, comp.getVoidType(), &hierRef,
                        syntax.sourceRange()));

                    auto range = branch->getRange();
                    if (range || !lookup.selectors.empty()) {
                        SmallVector<const ElementSelectSyntax*, 2> selectors;
                        for (auto& selector : lookup.selectors) {
                            if (auto elem = std::get_if<const ElementSelectSyntax*>(&selector))
                                selectors.push_back(*elem);
                            else
                                return false;
                        }
                        if (auto index = selectVector(selectors, range, syntax.sourceRange(),
                                                      context))
                            operands.push_back(index);
                        else
                            return false;
                    }
                    return true;
                }
            }
        }

        auto& expr = Expression::bind(syntax, context);
        if (expr.bad())
            return false;
        auto symbol = expr.getSymbolReference();
        auto net = symbol ? symbol->as_if<NetSymbol>() : nullptr;
        if (!net) {
            context.addDiag(diag::InvalidBranchTerminal, expr.sourceRange);
            return false;
        }
        if (!net->discipline) {
            context.addDiag(diag::BranchTerminalWithoutDiscipline, expr.sourceRange) << net->name;
            return false;
        }
        if (auto select = expr.as_if<ElementSelectExpression>()) {
            if (!context.evalInteger(select->selector()))
                return false;
        }
        if (expr.type->isUnpackedArray() ||
            (expr.type->isIntegral() && expr.type->getBitWidth() > 1)) {
            context.addDiag(diag::InvalidAnalogAccessIndex, expr.sourceRange);
            return false;
        }
        disciplines[netCount++] = net->discipline;
        operands.push_back(&expr);
        return true;
    }

    const NatureSymbol* getNature(PotentialOrFlow quantity) const {
        if (port || portAlias || (branch && branch->getPort())) {
            if (quantity != PotentialOrFlow::Flow)
                return nullptr;
        }
        if (branch)
            return branch->getNature(quantity);
        return getBranchNature(*disciplines[0], disciplines[1], quantity);
    }
};

} // namespace

const PortSymbol* resolvePortBranch(const NameSyntax& syntax, const ASTContext& context,
                                    SmallVectorBase<const ElementSelectSyntax*>& selectors,
                                    const NetSymbol** portAlias) {
    const auto* instance = context.scope->getContainingInstance();
    const auto* name = &syntax;
    if (auto scoped = name->as_if<ScopedNameSyntax>()) {
        instance = findInstance(*scoped->left, context);
        if (!instance)
            return nullptr;
        name = scoped->right;
    }

    std::string_view identifier;
    if (auto simple = name->as_if<IdentifierNameSyntax>())
        identifier = simple->identifier.valueText();
    else if (auto select = name->as_if<IdentifierSelectNameSyntax>()) {
        identifier = select->identifier.valueText();
        selectors.append_range(select->selectors);
    }

    auto symbol = instance ? instance->findPort(identifier) : nullptr;
    auto port = symbol ? symbol->as_if<PortSymbol>() : nullptr;
    if (!port) {
        if (portAlias && instance)
            *portAlias = findAnalogPortAlias(*instance, identifier);
        if (!portAlias || !*portAlias)
            context.addDiag(diag::PortBranchNotAPort, name->sourceRange()) << identifier;
    }
    return port;
}

Expression& bindAccess(std::string_view name, const ArgumentListSyntax* arguments,
                       SourceRange range, const ASTContext& context) {
    auto& comp = context.getCompilation();
    auto bad = [&]() -> Expression& {
        return *comp.emplace<InvalidExpression>(nullptr, comp.getErrorType());
    };
    if (context.flags.has(ASTFlags::Analog) &&
        context.flags.has(ASTFlags::Function | ASTFlags::AnalogInitial)) {
        reportRestricted(context, range, "access functions"sv);
        return bad();
    }

    SmallVector<const ExpressionSyntax*, 2> terminals;
    if (arguments) {
        for (auto arg : arguments->parameters) {
            auto ordered = arg->as_if<OrderedArgumentSyntax>();
            auto expr = ordered ? context.requireSimpleExpr(*ordered->expr) : nullptr;
            if (!expr) {
                context.addDiag(diag::BadAnalogAccessArguments, arg->sourceRange());
                return bad();
            }
            terminals.push_back(expr);
        }
    }
    if (terminals.empty() || terminals.size() > 2) {
        context.addDiag(diag::BadAnalogAccessArguments, range);
        return bad();
    }

    AccessTarget target;
    ASTContext branchContext = context;
    if (auto hierarchical = terminals.front()->as_if<HierarchicalBranchReferenceSyntax>()) {
        if (terminals.size() != 1 || hierarchical->terminals.empty() ||
            hierarchical->terminals.size() > 2) {
            context.addDiag(diag::BadAnalogAccessArguments, range);
            return bad();
        }
        auto instance = findInstance(*hierarchical->instance, context);
        if (!instance)
            return bad();
        branchContext = ASTContext(*instance, LookupLocation::max, context.flags);
        terminals.clear();
        for (auto terminal : hierarchical->terminals)
            terminals.push_back(terminal);
    }

    for (auto terminal : terminals) {
        if (!target.addTerminal(*terminal, branchContext, terminals.size() == 1))
            return bad();
    }

    auto [first, second] = target.disciplines;
    bool generic = name == "potential"sv || name == "flow"sv;
    if (first && second && (!first->isCompatibleWith(*second) || (generic && first != second))) {
        context.addDiag(diag::IncompatibleBranchTerminals, range) << first->name << second->name;
        return bad();
    }

    for (auto quantity : {PotentialOrFlow::Potential, PotentialOrFlow::Flow}) {
        auto nature = target.getNature(quantity);
        if (nature && (name == nature->getAccessFunctionName() ||
                       (quantity == PotentialOrFlow::Potential && name == "potential"sv) ||
                       (quantity == PotentialOrFlow::Flow && name == "flow"sv))) {
            return *comp.emplace<BranchAccessExpression>(comp.getRealType(), *nature, quantity,
                                                         target.operands.copy(comp), range);
        }
    }

    context.addDiag(diag::UnknownAnalogAccess, range) << name;
    return bad();
}

Expression& bindNatureAttribute(const NatureAttributeReferenceSyntax& syntax,
                                const ASTContext& context) {
    auto& comp = context.getCompilation();
    auto name = syntax.attribute.valueText();
    if (name.empty())
        return *comp.emplace<InvalidExpression>(nullptr, comp.getErrorType());

    auto& expr = Expression::bind(*syntax.net, context);
    if (!expr.bad()) {
        auto symbol = expr.getSymbolReference();
        auto net = symbol ? symbol->as_if<NetSymbol>() : nullptr;
        auto quantity = syntax.potentialOrFlow.kind == TokenKind::PotentialKeyword
                            ? PotentialOrFlow::Potential
                            : PotentialOrFlow::Flow;
        auto attribute = net && net->discipline ? net->discipline->findAttribute(quantity, name)
                                                : nullptr;
        if (attribute) {
            if (auto type = attribute->getValueType(); type && attribute->getValue())
                return *comp.emplace<NatureAttributeExpression>(*type, expr, *attribute,
                                                                syntax.sourceRange());
        }
        else {
            context.addDiag(diag::AnalogAttributeNotFound, syntax.attribute.range()) << name;
        }
    }
    return *comp.emplace<InvalidExpression>(nullptr, comp.getErrorType());
}

Statement& bindContribution(const StatementSyntax& syntax, const ASTContext& context) {
    auto& comp = context.getCompilation();
    auto bad = [&]() -> Statement& { return *comp.emplace<InvalidStatement>(nullptr); };
    if (!context.flags.has(ASTFlags::Analog) ||
        context.flags.has(ASTFlags::AnalogInitial | ASTFlags::Function)) {
        reportRestricted(context, syntax.sourceRange(), "contribution statements"sv);
        return bad();
    }

    const ExpressionSyntax* targetSyntax;
    const ExpressionSyntax* valueSyntax;
    const ExpressionSyntax* equationSyntax = nullptr;
    if (auto direct = syntax.as_if<ContributionStatementSyntax>()) {
        targetSyntax = direct->lvalue;
        valueSyntax = direct->expr;
    }
    else {
        auto& indirect = syntax.as<IndirectContributionStatementSyntax>();
        targetSyntax = indirect.lvalue;
        valueSyntax = indirect.expr;
        equationSyntax = indirect.indirectExpr;
    }

    auto& target = Expression::bind(*targetSyntax, context);
    if (target.bad())
        return bad();
    auto access = target.as_if<BranchAccessExpression>();
    if (!access) {
        context.addDiag(diag::ExpectedContributionTarget, target.sourceRange);
        return bad();
    }

    auto& value = Expression::bindRValue(comp.getRealType(), *valueSyntax, {}, context);
    const Expression* equation = nullptr;
    if (equationSyntax) {
        equation = &Expression::bind(*equationSyntax, context);
        if (equation->bad())
            return bad();
        bool valid = equation->kind == ExpressionKind::BranchAccess;
        if (auto call = equation->as_if<CallExpression>()) {
            auto name = call->getSubroutineName();
            valid = (name == "ddt"sv || name == "idt"sv || name == "idtmod"sv) &&
                    !call->arguments().empty() &&
                    call->arguments().front()->kind == ExpressionKind::BranchAccess;
        }
        if (!valid) {
            context.addDiag(diag::ExpectedIndirectContributionAccess, equation->sourceRange);
            return bad();
        }
    }
    if (value.bad())
        return bad();
    return *comp.emplace<ContributionStatement>(*access, value, equation, syntax.sourceRange());
}

} // namespace vams
} // namespace slang::ast
