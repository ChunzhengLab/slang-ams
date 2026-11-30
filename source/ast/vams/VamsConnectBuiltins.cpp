//------------------------------------------------------------------------------
// VamsConnectBuiltins.cpp
// Verilog-AMS driver access and analog node alias system functions
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/util/ScopeGuard.h"

namespace slang::ast::vams {

namespace {

const NetSymbol* getNet(const Expression& expr) {
    auto symbol = expr.getSymbolReference();
    return symbol ? symbol->as_if<NetSymbol>() : nullptr;
}

bool checkDriverContext(std::string_view name, bool allowAnalog, const ASTContext& context,
                        SourceRange range) {
    auto instance = context.scope->getContainingInstance();
    if (!instance || !isConnectModule(instance->getDefinition())) {
        context.addDiag(diag::VamsDriverAccessOutsideConnectModule, range) << name;
        return false;
    }

    if (!allowAnalog && context.flags.has(ASTFlags::Analog)) {
        context.addDiag(diag::VamsDriverAccessRequiresDigital, range) << name;
        return false;
    }

    return true;
}

bool checkDriverSignal(std::string_view name, const Expression& expr, const ASTContext& context) {
    auto net = getNet(expr);
    if (!net || getNetDomain(*net) != DisciplineDomain::Discrete) {
        context.addDiag(diag::VamsDriverAccessSignal, expr.sourceRange) << name;
        return false;
    }
    return true;
}

// Connect rules can supply parameters when a connect module is inserted. During
// checking of its uninstantiated body, keep checks that need these values pending.
bool usesUnboundParameter(const Expression& expr, const ASTContext& context) {
    if (!context.scope->isUninstantiated())
        return false;

    bool found = false;
    auto visitor = makeVisitor([&](auto&, const NamedValueExpression& value) {
        if (auto parameter = value.symbol.as_if<ParameterSymbol>())
            found |= parameter->getValue(value.sourceRange).bad();
    });
    expr.visit(visitor);
    return found;
}

enum class DriverResult { Integer, State, Strength, Delay };

class DriverBuiltin final : public SystemSubroutine {
public:
    DriverBuiltin(std::string_view name, DriverResult result, bool indexed,
                  bool allowAnalog = false) :
        SystemSubroutine(std::string(name), SubroutineKind::Function), result(result),
        indexed(indexed), allowAnalog(allowAnalog) {}

    bool isArgUnevaluated(size_t index) const final { return index == 0; }

    const Type& checkArguments(const ASTContext& context, const Args& args, SourceRange range,
                               const Expression*) const final {
        auto& comp = context.getCompilation();
        size_t arity = indexed ? 2 : 1;
        if (!checkArgCount(context, false, args, range, arity, arity) ||
            !checkDriverContext(name, allowAnalog, context, range) ||
            !checkDriverSignal(name, *args[0], context)) {
            return comp.getErrorType();
        }

        if ((result == DriverResult::State || result == DriverResult::Strength) &&
            (!args[0]->type->isIntegral() || args[0]->type->getBitWidth() != 1)) {
            context.addDiag(diag::VamsDriverAccessBit, args[0]->sourceRange) << name;
            return comp.getErrorType();
        }

        if (indexed) {
            auto& index = *args[1];
            if (!index.type->isIntegral() ||
                (index.isImplicitString() && !usesUnboundParameter(index, context))) {
                return badArg(context, index);
            }

            auto constant = context.tryEval(index);
            if (constant.isInteger()) {
                auto& bits = constant.integer();
                if (bits.hasUnknown() || (bits.isSigned() && bits.isNegative())) {
                    context.addDiag(diag::VamsDriverAccessIndex, index.sourceRange);
                    return comp.getErrorType();
                }
            }
        }

        switch (result) {
            case DriverResult::Integer:
                return comp.getIntegerType();
            case DriverResult::State:
                return comp.getLogicType();
            case DriverResult::Strength:
                return comp.getType(6, IntegralFlags::FourState);
            case DriverResult::Delay:
                return comp.getRealType();
        }
        SLANG_UNREACHABLE;
    }

    ConstantValue eval(EvalContext& context, const Args&, SourceRange range,
                       const CallExpression::SystemCallInfo&) const final {
        notConst(context, range);
        return nullptr;
    }

private:
    DriverResult result;
    bool indexed;
    bool allowAnalog;
};

struct NetReference : ASTVisitor<NetReference, VisitFlags::Expressions> {
    const NetSymbol& net;
    bool found = false;

    explicit NetReference(const NetSymbol& net) : net(net) {}

    void handle(const NamedValueExpression& expr) { found |= &expr.symbol == &net; }
    void handle(const HierarchicalValueExpression& expr) { found |= &expr.symbol == &net; }
};

bool referencesNet(const Expression* expr, const NetSymbol& net) {
    if (!expr)
        return false;
    NetReference visitor(net);
    expr->visit(visitor);
    return visitor.found;
}

bool hasPortUse(const Scope& scope, const NetSymbol& net) {
    for (auto& member : scope.members()) {
        if (auto child = member.as_if<InstanceSymbol>()) {
            for (auto conn : child->getPortConnections()) {
                if (referencesNet(conn->getExpression(), net))
                    return true;
            }
        }
        else if (auto instances = member.as_if<InstanceArraySymbol>()) {
            if (hasPortUse(*instances, net))
                return true;
        }
        else if (auto block = member.as_if<GenerateBlockSymbol>()) {
            if (!block->isUninstantiated && hasPortUse(*block, net))
                return true;
        }
        else if (auto generateArray = member.as_if<GenerateBlockArraySymbol>()) {
            if (hasPortUse(*generateArray, net))
                return true;
        }
    }
    return false;
}

bool isOnPort(const InstanceBodySymbol& instance, const NetSymbol& net) {
    for (auto member : instance.getPortList()) {
        if (auto port = member->as_if<PortSymbol>()) {
            if (port->internalSymbol == &net || referencesNet(port->getInternalExpr(), net))
                return true;
        }
    }
    return hasPortUse(instance, net);
}

class AnalogAliasBuiltin final : public SystemSubroutine {
public:
    explicit AnalogAliasBuiltin(std::string_view name) :
        SystemSubroutine(std::string(name), SubroutineKind::Function) {}

    bool isArgUnevaluated(size_t index) const final { return index == 0; }

    const Expression& bindArgument(size_t index, const ASTContext& context,
                                   const syntax::ExpressionSyntax& syntax,
                                   const Args& args) const final {
        auto& expr = SystemSubroutine::bindArgument(index, context, syntax, args);
        if (index == 0 && expr.kind == ExpressionKind::NamedValue) {
            if (auto net = getNet(expr)) {
                auto& comp = context.getCompilation();
                return *comp.emplace<ArbitrarySymbolExpression>(*context.scope, *net, *expr.type,
                                                                nullptr, expr.sourceRange);
            }
        }
        return expr;
    }

    const Type& checkArguments(const ASTContext& context, const Args& args, SourceRange range,
                               const Expression*) const final {
        auto& comp = context.getCompilation();
        if (!checkArgCount(context, false, args, range, 2, 2))
            return comp.getErrorType();

        if (!context.flags.has(ASTFlags::AnalogInitial)) {
            context.addDiag(diag::VamsAnalogAliasContext, range) << name;
            return comp.getErrorType();
        }

        auto instance = context.scope->getContainingInstance();
        auto net = getNet(*args[0]);
        if (!instance || !net || args[0]->kind != ExpressionKind::ArbitrarySymbol ||
            getNetDomain(*net) != DisciplineDomain::Continuous ||
            net->getParentScope()->getContainingInstance() != instance) {
            context.addDiag(diag::VamsAnalogAliasNode, args[0]->sourceRange) << name;
            return comp.getErrorType();
        }

        if (isOnPort(*instance, *net)) {
            context.addDiag(diag::VamsAnalogAliasPort, args[0]->sourceRange) << net->name;
            return comp.getErrorType();
        }

        auto& path = *args[1];
        auto symbol = path.getSymbolReference();
        // A typed string parameter is constant even in an uninstantiated
        // connect module whose parameters will be supplied by connect rules.
        const bool stringParameter = path.type->isString() && symbol &&
                                     symbol->kind == SymbolKind::Parameter;
        if (!path.isImplicitString() || (!stringParameter && !context.tryEval(path))) {
            context.addDiag(diag::VamsAnalogAliasPath, path.sourceRange);
            return comp.getErrorType();
        }

        return comp.getIntegerType();
    }

    ConstantValue eval(EvalContext& context, const Args&, SourceRange range,
                       const CallExpression::SystemCallInfo&) const final {
        notConst(context, range);
        return nullptr;
    }
};

class AliasGuards
    : public ASTVisitor<AliasGuards, VisitFlags::Statements | VisitFlags::Expressions> {
    ASTContext context;
    SmallVector<const Expression*> guards;

    auto saveGuards() {
        return ScopeGuard([this, size = guards.size()] { guards.resize(size); });
    }

public:
    explicit AliasGuards(const Scope& scope) : context(scope, LookupLocation::max) {}

    void handle(const ConditionalStatement& stmt) {
        stmt.visitExprs(*this);
        auto prev = saveGuards();
        for (auto& cond : stmt.conditions)
            guards.push_back(cond.expr);
        stmt.visitStmts(*this);
    }

    void handle(const ConditionalExpression& expr) {
        for (auto& cond : expr.conditions)
            cond.expr->visit(*this);
        auto prev = saveGuards();
        for (auto& cond : expr.conditions)
            guards.push_back(cond.expr);
        expr.left().visit(*this);
        expr.right().visit(*this);
    }

    void handle(const CaseStatement& stmt) {
        stmt.expr.visit(*this);
        for (auto& item : stmt.items) {
            for (auto expr : item.expressions)
                expr->visit(*this);
        }

        auto prev = saveGuards();
        guards.push_back(&stmt.expr);
        for (auto& item : stmt.items)
            guards.append_range(item.expressions);
        stmt.visitStmts(*this);
    }

    void handle(const CallExpression& call) {
        auto name = call.getSubroutineName();
        if (call.isSystemCall() && (name == "$analog_node_alias" || name == "$analog_port_alias") &&
            std::ranges::any_of(guards, [&](auto expr) {
                return !context.tryEval(*expr) && !usesUnboundParameter(*expr, context);
            })) {
            context.addDiag(diag::VamsAnalogAliasConditional, call.sourceRange);
        }
        visitDefault(call);
    }
};

} // namespace

TimingControl* bindDriverUpdate(parsing::Token edge, const Expression& signal,
                                const Expression* condition, const ASTContext& context,
                                SourceRange range) {
    if (edge.kind != parsing::TokenKind::DriverUpdateKeyword)
        return nullptr;

    auto& comp = context.getCompilation();
    constexpr std::string_view name = "driver_update";
    if (signal.bad() || !checkDriverContext(name, false, context, edge.range()) ||
        !checkDriverSignal(name, signal, context) ||
        (condition && !context.requireBooleanConvertible(*condition))) {
        return comp.emplace<InvalidTimingControl>(nullptr);
    }

    return comp.emplace<SignalEventControl>(EdgeKind::DriverUpdate, signal, condition, range);
}

void checkAnalogAliasGuards(const Statement& body, const Scope& scope) {
    AliasGuards checks(scope);
    body.visit(checks);
}

const SystemSubroutine* findConnectBuiltin(std::string_view name) {
    static const DriverBuiltin drivers[] = {
        {"$driver_count", DriverResult::Integer, false},
        {"$receiver_count", DriverResult::Integer, false, true},
        {"$driver_state", DriverResult::State, true},
        {"$driver_strength", DriverResult::Strength, true},
        {"$driver_delay", DriverResult::Delay, true},
        {"$driver_next_state", DriverResult::State, true},
        {"$driver_next_strength", DriverResult::Integer, true},
        {"$driver_type", DriverResult::Integer, true},
    };
    for (auto& driver : drivers) {
        if (name == driver.name)
            return &driver;
    }

    static const AnalogAliasBuiltin nodeAlias("$analog_node_alias");
    static const AnalogAliasBuiltin portAlias("$analog_port_alias");
    if (name == nodeAlias.name)
        return &nodeAlias;
    if (name == portAlias.name)
        return &portAlias;
    return nullptr;
}

} // namespace slang::ast::vams
