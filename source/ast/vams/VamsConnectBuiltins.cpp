//------------------------------------------------------------------------------
// VamsConnectBuiltins.cpp
// Verilog-AMS driver access and analog node alias system functions
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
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
#include "slang/syntax/AllSyntax.h"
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

const syntax::NameSyntax* aliasPath(const CallExpression& call, const ASTContext& context) {
    auto value = context.tryEval(*call.arguments()[1]).convertToStr();
    if (!value || value.str().empty())
        return nullptr;

    Diagnostics diags;
    auto& name = context.getCompilation().tryParseName(value.str(), diags);
    auto range = name.sourceRange();
    auto text = std::string_view(value.str());
    auto last = text.find_last_not_of(" \t\n\r");
    if (!diags.empty() || !range.start() || last == std::string_view::npos ||
        range.end().offset() != last + 1) {
        return nullptr;
    }
    return &name;
}

// The port net that $analog_port_alias names, and the instance it belongs to
// when the path names one.
const NetSymbol* portAliasTarget(const CallExpression& call, const NetSymbol& source,
                                 const ASTContext& context,
                                 const InstanceSymbol** targetInstance = nullptr) {
    using namespace syntax;
    auto name = aliasPath(call, context);
    auto body = context.scope->getContainingInstance();
    if (!name || !body)
        return nullptr;

    const InstanceSymbol* instance = nullptr;
    if (auto scoped = name->as_if<ScopedNameSyntax>()) {
        LookupResult lookup;
        Lookup::name(*scoped->left, context, LookupFlags::ForceHierarchical, lookup);
        instance = lookup.found ? lookup.found->as_if<InstanceSymbol>() : nullptr;
        if (!instance || lookup.hasError() || !lookup.selectors.empty())
            return nullptr;
        body = &instance->body;
        name = scoped->right;
    }
    if (targetInstance)
        *targetInstance = instance;

    auto identifier = name->getFirstToken().valueText();
    auto symbol = body->findPort(identifier);
    auto port = symbol ? symbol->as_if<PortSymbol>() : nullptr;
    auto target = port && port->internalSymbol ? port->internalSymbol->as_if<NetSymbol>() : nullptr;
    if (!target || getNetDomain(*target) != DisciplineDomain::Continuous ||
        !source.discipline->isCompatibleWith(*target->discipline)) {
        return nullptr;
    }

    auto& type = port->getType();
    if (auto select = name->as_if<IdentifierSelectNameSyntax>()) {
        if (select->selectors.size() != 1 || !type.hasFixedRange())
            return nullptr;
        auto bit = select->selectors[0]->selector->as_if<BitSelectSyntax>();
        if (!bit)
            return nullptr;
        Compilation::DiagnosticCapture capture(context.getCompilation());
        auto& index = Expression::bind(*bit->expr, context);
        auto value = context.tryEval(index);
        if (!value.isInteger())
            return nullptr;
        auto integer = value.integer().as<int32_t>();
        if (!integer || !type.getFixedRange().containsPoint(*integer))
            return nullptr;
    }
    else if (name->kind != SyntaxKind::IdentifierName || !type.isScalar()) {
        return nullptr;
    }
    return target;
}

struct AliasSourceFinder
    : ASTVisitor<AliasSourceFinder,
                 VisitFlags::Symbols | VisitFlags::Statements | VisitFlags::Expressions> {
    const NetSymbol& net;
    const CallExpression* excluded;
    bool requireValidPort;
    bool found = false;

    AliasSourceFinder(const NetSymbol& net, bool requireValidPort,
                      const CallExpression* excluded = nullptr) :
        net(net), excluded(excluded), requireValidPort(requireValidPort) {}

    void handle(const InstanceSymbol&) {}
    void handle(const ProceduralBlockSymbol& block) {
        if (!found && block.procedureKind == ProceduralBlockKind::AnalogInitial)
            block.getBody().visit(*this);
    }

    void handle(const CallExpression& call) {
        auto system = std::get_if<CallExpression::SystemCallInfo>(&call.subroutine);
        auto name = call.getSubroutineName();
        if (system && &call != excluded && call.arguments().size() == 2 &&
            (name == "$analog_port_alias" || (!requireValidPort && name == "$analog_node_alias")) &&
            getNet(*call.arguments()[0]) == &net) {
            ASTContext context(*system->scope, LookupLocation::max);
            found |= !requireValidPort || portAliasTarget(call, net, context) != nullptr;
        }
        if (!found)
            visitDefault(call);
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
        auto system = std::get_if<CallExpression::SystemCallInfo>(&call.subroutine);
        auto name = call.getSubroutineName();
        if (system && call.arguments().size() == 2 &&
            (name == "$analog_node_alias" || name == "$analog_port_alias")) {
            if (std::ranges::any_of(guards, [&](auto expr) {
                    return !context.tryEval(*expr) && !usesUnboundParameter(*expr, context);
                })) {
                context.addDiag(diag::VamsAnalogAliasConditional, call.sourceRange);
            }
            auto target = findAliasTarget(call).net;
            auto body = target ? target->getParentScope()->getContainingInstance() : nullptr;
            if (body) {
                AliasSourceFinder finder(*target, false, &call);
                body->visit(finder);
                if (finder.found) {
                    context.addDiag(diag::VamsAnalogAliasChained, call.arguments()[1]->sourceRange)
                        << target->name;
                }
            }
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

AliasTarget findAliasTarget(const CallExpression& call) {
    auto system = std::get_if<CallExpression::SystemCallInfo>(&call.subroutine);
    auto name = call.getSubroutineName();
    if (!system || call.arguments().size() != 2 ||
        (name != "$analog_node_alias" && name != "$analog_port_alias")) {
        return {};
    }

    auto source = getNet(*call.arguments()[0]);
    if (!source)
        return {};

    ASTContext context(*system->scope, LookupLocation::max);
    AliasTarget result;
    if (name == "$analog_port_alias") {
        result.net = portAliasTarget(call, *source, context, &result.instance);
    }
    else if (auto path = aliasPath(call, context)) {
        LookupResult lookup;
        Lookup::name(*path, context, LookupFlags::None, lookup);
        if (lookup.found && !lookup.hasError()) {
            result.net = lookup.found->as_if<NetSymbol>();
            for (auto& element : std::views::reverse(lookup.path)) {
                if (auto instance = element.symbol->as_if<InstanceSymbol>()) {
                    result.instance = instance;
                    break;
                }
            }
        }
    }
    return result;
}

const NetSymbol* findAnalogPortAlias(const InstanceBodySymbol& body, std::string_view name) {
    auto symbol = body.find(name);
    auto net = symbol ? symbol->as_if<NetSymbol>() : nullptr;
    if (!net || getNetDomain(*net) != DisciplineDomain::Continuous)
        return nullptr;

    AliasSourceFinder finder(*net, true);
    body.visit(finder);
    return finder.found ? net : nullptr;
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
