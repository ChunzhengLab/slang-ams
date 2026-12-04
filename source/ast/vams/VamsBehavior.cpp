//------------------------------------------------------------------------------
// VamsBehavior.cpp
// Verilog-AMS behavioral interaction [7.3]
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"
#include <cmath>

#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast::vams {

namespace {

bool isMonitoredEvent(const syntax::ExpressionSyntax& syntax) {
    using namespace syntax;
    using parsing::TokenKind;
    if (auto paren = syntax.as_if<ParenthesizedExpressionSyntax>())
        return isMonitoredEvent(*paren->expression);

    if (auto call = syntax.as_if<AnalogBuiltinCallExpressionSyntax>()) {
        switch (call->name.kind) {
            case TokenKind::CrossKeyword:
            case TokenKind::AboveKeyword:
            case TokenKind::TimerKeyword:
            case TokenKind::AbsDeltaKeyword:
            case TokenKind::InitialStepKeyword:
            case TokenKind::FinalStepKeyword:
                return true;
            default:
                return false;
        }
    }

    // VAMS-2.3 parses absdelta as an ordinary invocation.
    if (auto call = syntax.as_if<InvocationExpressionSyntax>()) {
        auto name = call->left->as_if<IdentifierNameSyntax>();
        return name && name->identifier.valueText() == "absdelta";
    }
    return false;
}

bool isSynopsysDigitalEventSyntax(const syntax::ExpressionSyntax& syntax,
                                  const ASTContext& context) {
    using namespace syntax;
    if (!context.getCompilation().hasSynopsysAmsCompat())
        return false;
    if (auto paren = syntax.as_if<ParenthesizedExpressionSyntax>())
        return isSynopsysDigitalEventSyntax(*paren->expression, context);
    if (auto call = syntax.as_if<InvocationExpressionSyntax>()) {
        if (auto name = call->left->as_if<IdentifierNameSyntax>()) {
            auto text = name->identifier.valueText();
            if ((text == "snps_above"sv || text == "snps_cross"sv || text == "snps_absdelta"sv) &&
                !Lookup::unqualified(*context.scope, text)) {
                return true;
            }
        }
    }
    return false;
}

const NetSymbol* getNet(const Expression& expr) {
    auto symbol = expr.getSymbolReference();
    return symbol ? symbol->as_if<NetSymbol>() : nullptr;
}

bool isDiscreteLogicNet(const Expression& expr) {
    if (auto concat = expr.as_if<ConcatenationExpression>())
        return std::ranges::all_of(concat->operands(),
                                   [](auto op) { return isDiscreteLogicNet(*op); });

    auto net = getNet(expr);
    return net && getNetDomain(*net) == DisciplineDomain::Discrete && expr.type->isIntegral() &&
           expr.type->isFourState();
}

bool isMonitoredEvent(const Expression& expr) {
    auto call = expr.as_if<CallExpression>();
    return expr.type->isEvent() && call && call->isSystemCall() &&
           !call->getSubroutineName().starts_with("snps_"sv);
}

struct DigitalNetChecks
    : ASTVisitor<DigitalNetChecks, VisitFlags::Statements | VisitFlags::Expressions> {
    const Scope& scope;

    explicit DigitalNetChecks(const Scope& scope) : scope(scope) {}

    void handle(const BranchAccessExpression&) {}
    void handle(const NatureAttributeExpression&) {}

    void handle(const CallExpression& call) {
        auto info = std::get_if<CallExpression::SystemCallInfo>(&call.subroutine);
        if (!info) {
            visitDefault(call);
            return;
        }
        size_t index = 0;
        for (auto arg : call.arguments()) {
            if (!info->subroutine->isArgUnevaluated(index) &&
                !isSynopsysNetArg(*info->subroutine, index)) {
                arg->visit(*this);
            }
            index++;
        }
    }

    void handle(const SignalEventControl& event) {
        // The event binder has already checked monitored arguments as analog.
        if (!isMonitoredEvent(event.expr))
            visitDefault(event);
    }

    void handle(const NamedValueExpression& expr) { checkValue(expr); }
    void handle(const HierarchicalValueExpression& expr) { checkValue(expr); }

    void checkValue(const ValueExpressionBase& expr) {
        auto net = expr.symbol.as_if<NetSymbol>();
        if (net && getNetDomain(*net) == DisciplineDomain::Continuous)
            scope.addDiag(diag::DigitalContinuousNetReference, expr.sourceRange) << net->name;
    }
};

bool hasDisciplines(const Scope& scope) {
    auto state = scope.getCompilation().getVamsStateIfPresent();
    return state && state->hasGlobals();
}

class ContinuousChecks
    : public ASTVisitor<ContinuousChecks, VisitFlags::Statements | VisitFlags::Expressions> {
public:
    explicit ContinuousChecks(const Scope& scope) : scope(scope) {}

    // Probe operands and attribute references name a net without reading its logic value.
    void handle(const BranchAccessExpression&) {}
    void handle(const NatureAttributeExpression&) {}

    void handle(const NamedValueExpression& expr) { checkValue(expr); }
    void handle(const HierarchicalValueExpression& expr) { checkValue(expr); }

    void handle(const CallExpression& call) {
        auto info = std::get_if<CallExpression::SystemCallInfo>(&call.subroutine);
        if (!info) {
            visitDefault(call);
            return;
        }
        size_t index = 0;
        for (auto arg : call.arguments()) {
            if (!info->subroutine->isArgUnevaluated(index) &&
                !isSynopsysNetArg(*info->subroutine, index)) {
                arg->visit(*this);
            }
            index++;
        }
    }

    void handle(const IntegerLiteral& expr) { checkBits(expr, expr.getValue()); }
    void handle(const UnbasedUnsizedIntegerLiteral& expr) { checkBits(expr, expr.getValue()); }

    void handle(const BinaryExpression& expr) {
        if (expr.op == BinaryOperator::CaseEquality || expr.op == BinaryOperator::CaseInequality) {
            checkCaseOperand(expr.left(), isDiscreteLogicNet(expr.right()));
            checkCaseOperand(expr.right(), isDiscreteLogicNet(expr.left()));
        }
        else {
            visitDefault(expr);
        }
    }

    void handle(const CaseStatement& stmt) {
        const bool allowCaseBits = isDiscreteLogicNet(stmt.expr);
        stmt.expr.visit(*this);
        for (auto& item : stmt.items) {
            for (auto expr : item.expressions)
                checkCaseOperand(*expr, allowCaseBits);
            item.stmt->visit(*this);
        }
        if (stmt.defaultCase)
            stmt.defaultCase->visit(*this);
    }

    void handle(const ElementSelectExpression& expr) {
        checkSelection(expr, expr.value());
        expr.selector().visit(*this);
    }

    void handle(const RangeSelectExpression& expr) {
        checkSelection(expr, expr.value());
        expr.left().visit(*this);
        expr.right().visit(*this);
    }

    void handle(const SignalEventControl& event) {
        // Digital event operands in an analog process are evaluated as digital [7.3.4].
        // Monitored continuous events keep the continuous rules.
        if (isMonitoredEvent(event.expr))
            visitDefault(event);
        else if (hasDisciplines(scope)) {
            DigitalNetChecks checks(scope);
            event.visit(checks);
        }
    }

    void handle(const ContributionStatement& stmt) {
        visitDefault(stmt);
        ASTContext context(scope, LookupLocation::max);
        auto value = context.tryEval(stmt.value);
        if (value.isReal() && !std::isfinite(value.real()))
            scope.addDiag(diag::AnalogNonFiniteContribution, stmt.value.sourceRange);
    }

private:
    const Scope& scope;
    bool inCaseOperand = false;
    bool inSelection = false;

    void checkCaseOperand(const Expression& operand, bool allowUnknown) {
        auto& expr = operand.unwrapImplicitConversions();
        if (allowUnknown && (expr.kind == ExpressionKind::IntegerLiteral ||
                             expr.kind == ExpressionKind::UnbasedUnsizedIntegerLiteral ||
                             expr.kind == ExpressionKind::NamedValue ||
                             expr.kind == ExpressionKind::HierarchicalValue)) {
            inCaseOperand = true;
            expr.visit(*this);
            inCaseOperand = false;
        }
        else {
            operand.visit(*this);
        }
    }

    void checkSelection(const Expression& expr, const Expression& base) {
        // A selected group can be narrower than its declared net or variable.
        if (!inSelection)
            checkWidth(expr);
        const bool wasInSelection = inSelection;
        inSelection = true;
        base.visit(*this);
        inSelection = wasInSelection;
    }

    void checkValue(const ValueExpressionBase& expr) {
        if (auto net = expr.symbol.as_if<NetSymbol>();
            net && getNetDomain(*net) == DisciplineDomain::Continuous) {
            scope.addDiag(diag::AnalogNetReadDirectly, expr.sourceRange) << net->name;
        }
        else if (auto parameter = expr.symbol.as_if<ParameterSymbol>()) {
            const auto& value = parameter->getValue();
            if (value.isInteger())
                checkBits(expr, value.integer());
        }
        else if (!inSelection) {
            checkWidth(expr);
        }
    }

    void checkWidth(const Expression& expr) {
        auto symbol = expr.getSymbolReference();
        if (!symbol || !symbol->isValue() || symbol->kind == SymbolKind::Parameter)
            return;

        auto& type = expr.type->getCanonicalType();
        if (!type.isIntegral() || type.getBitWidth() <= 31 || type.isPredefinedInteger())
            return;

        auto net = symbol->as_if<NetSymbol>();
        if (!net || getNetDomain(*net) == DisciplineDomain::Discrete) {
            scope.addDiag(diag::AnalogDiscreteVectorWidth, expr.sourceRange)
                << symbol->name << type.getBitWidth();
        }
    }

    void checkBits(const Expression& expr, const SVInt& bits) {
        if (!inCaseOperand && bits.hasUnknown())
            scope.addDiag(diag::AnalogUnknownBits, expr.sourceRange);
    }
};

} // namespace

void diagnose(const ProceduralBlockSymbol& block) {
    auto& scope = *block.getParentScope();
    if (block.isAnalog()) {
        checkContinuousBody(block.getBody(), scope);
        if (block.procedureKind == ProceduralBlockKind::AnalogInitial)
            checkAnalogAliasGuards(block.getBody(), scope);
    }
    else if (hasDisciplines(scope)) {
        checkDigitalBody(block.getBody(), scope);
    }
}

void diagnose(const ContinuousAssignSymbol& assignment) {
    auto& scope = *assignment.getParentScope();
    if (hasDisciplines(scope)) {
        DigitalNetChecks checks(scope);
        assignment.getAssignment().visit(checks);
    }
}

void noteVariableAssignment(const ValueSymbol& symbol, const ASTContext& context,
                            SourceRange range) {
    auto& comp = context.getCompilation();
    auto variable = symbol.as_if<VariableSymbol>();
    if (!variable || !hasVamsSource(comp) || context.scope->isUninstantiated() ||
        !variable->getParentScope()->getContainingInstance()) {
        return;
    }

    auto& domains = comp.getVamsState().variableDomains[variable];
    auto& use = context.flags.has(ASTFlags::Analog) ? domains.analogAssignment
                                                    : domains.digitalAssignment;
    if (!use)
        use.emplace(context.scope, range);
}

void noteHierarchicalVariable(const HierarchicalValueExpression& expr, const ASTContext& context) {
    auto variable = expr.symbol.as_if<VariableSymbol>();
    auto& comp = context.getCompilation();
    if (!variable || !hasVamsSource(comp) || context.scope->isUninstantiated() ||
        !variable->getParentScope()->getContainingInstance()) {
        return;
    }

    // VCS reads a Verilog-A real hierarchically, as in its snps_absdelta example
    // with r1.areal (VCS UG Ch. 33); writing one stays an error [6.7.1].
    if (comp.hasSynopsysAmsCompat() && !context.flags.has(ASTFlags::LValue))
        return;

    comp.getVamsState().variableDomains[variable].hierarchicalUses.push_back(
        {context.scope, expr.sourceRange});
    // A hierarchical access must be checked against assignments in the actual instance.
    if (!expr.ref.isViaIfacePort())
        comp.noteHierarchicalAssignment(expr.ref);
}

void exemptHierarchicalAnalogUse(const Expression& expr, const ASTContext& context) {
    const Expression* cur = &expr;
    while (cur) {
        switch (cur->kind) {
            case ExpressionKind::ElementSelect:
                cur = &cur->as<ElementSelectExpression>().value();
                continue;
            case ExpressionKind::RangeSelect:
                cur = &cur->as<RangeSelectExpression>().value();
                continue;
            case ExpressionKind::MemberAccess:
                cur = &cur->as<MemberAccessExpression>().value();
                continue;
            case ExpressionKind::Conversion:
                cur = &cur->as<ConversionExpression>().operand();
                continue;
            default:
                break;
        }
        break;
    }

    auto hier = cur ? cur->as_if<HierarchicalValueExpression>() : nullptr;
    if (!hier)
        return;
    auto variable = hier->symbol.as_if<VariableSymbol>();
    if (!variable)
        return;
    auto& comp = context.getCompilation();
    if (!comp.getVamsStateIfPresent())
        return;
    auto& state = comp.getVamsState();
    auto it = state.variableDomains.find(variable);
    if (it == state.variableDomains.end())
        return;
    auto& uses = it->second.hierarchicalUses;
    std::erase_if(uses, [&](const CompilationState::VariableUse& use) {
        return use.scope == context.scope && use.range == hier->sourceRange;
    });
}

void checkVariableDomains(Compilation& compilation) {
    auto state = compilation.getVamsStateIfPresent();
    if (!state)
        return;

    for (auto& [variable, domains] : state->variableDomains) {
        if (!domains.analogAssignment || variable->name.empty())
            continue;

        auto& analog = *domains.analogAssignment;
        if (domains.digitalAssignment) {
            auto& digital = *domains.digitalAssignment;
            auto& diagnostic =
                digital.scope->addDiag(diag::VamsMixedVariableAssignment, digital.range)
                << variable->name;
            diagnostic.addNote(diag::NoteAssignedHere, analog.range);
        }

        for (auto& use : domains.hierarchicalUses)
            use.scope->addDiag(diag::VamsHierarchicalAnalogVariable, use.range) << variable->name;
    }
}

void checkDigitalBody(const Statement& body, const Scope& scope) {
    if (hasDisciplines(scope)) {
        DigitalNetChecks checks(scope);
        body.visit(checks);
    }
}

void checkContinuousBody(const Statement& body, const Scope& scope) {
    ContinuousChecks checks(scope);
    body.visit(checks);
}

void checkContinuousExpression(const Expression& expr, const Scope& scope) {
    ContinuousChecks checks(scope);
    expr.visit(checks);
}

ASTContext signalEventContext(const syntax::ExpressionSyntax& syntax, const ASTContext& context) {
    auto eventContext = context;
    if (eventContext.flags.has(ASTFlags::Analog) && !isMonitoredEvent(syntax) &&
        !isSynopsysDigitalEventSyntax(syntax, context)) {
        eventContext.flags &= ~ASTFlags::Analog;
    }
    return eventContext;
}

} // namespace slang::ast::vams
