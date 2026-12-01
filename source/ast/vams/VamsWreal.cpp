//------------------------------------------------------------------------------
// VamsWreal.cpp
// Verilog-AMS real nets [3.7, 6.5.3]
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"
#include "WrealConnections.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/analysis/DriverTracker.h"
#include "slang/analysis/ValueDriver.h"
#include "slang/ast/ASTContext.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast::vams {

using namespace syntax;

namespace {

const NetSymbol* getNet(const Symbol* symbol) {
    return symbol ? symbol->as_if<NetSymbol>() : nullptr;
}

bool isWreal(const NetSymbol* net) {
    return net && vams::isWreal(*net);
}

const NetSymbol* getPortNet(const PortSymbol& port) {
    if (port.internalSymbol)
        return getNet(port.internalSymbol);
    if (auto expr = port.getInternalExpr())
        return getNet(expr->getSymbolReference());
    return nullptr;
}

bool isWholeNetReference(const Expression& expr) {
    return ValueExpressionBase::isKind(expr.kind);
}

bool isWireOrTri(const NetSymbol& net) {
    return !isGround(net) &&
           (net.netType.netKind == NetType::Wire || net.netType.netKind == NetType::Tri);
}

bool isRealValue(const Type& type) {
    auto element = &type;
    while (element->getCanonicalType().kind == SymbolKind::FixedSizeUnpackedArrayType)
        element = element->getArrayElementType();
    return element->isFloating();
}

bool haveSameShape(const Type& realType, const Type& otherType) {
    if (realType.getCanonicalType().kind != SymbolKind::FixedSizeUnpackedArrayType)
        return otherType.isScalar() || otherType.isFloating();

    if (!otherType.isArray() || !otherType.hasFixedRange() ||
        realType.getFixedRange().width() != otherType.getFixedRange().width()) {
        return false;
    }
    return haveSameShape(*realType.getArrayElementType(), *otherType.getArrayElementType());
}

} // namespace

bool isWrealPortNet(const Symbol& symbol) {
    return isWreal(getNet(&symbol));
}

const Type& resolveWrealType(const NetSymbol& net, const ASTContext& context,
                             const SyntaxList<VariableDimensionSyntax>* dimensions) {
    auto& comp = context.getCompilation();
    const Type* type = &net.netType.getDataType();
    const auto* syntax = net.getDeclaredType()->getTypeSyntax();
    auto applyRange = [&](const auto& range) {
        auto dim = context.evalPackedDimension(range);
        type = dim.isRange()
                   ? &FixedSizeUnpackedArrayType::fromDim(comp, context, *type, dim.range, range)
                   : &comp.getErrorType();
    };

    if (auto implicit = syntax->as_if<ImplicitTypeSyntax>()) {
        const bool signedPort = implicit->signing.kind == parsing::TokenKind::SignedKeyword &&
                                implicit->parent &&
                                implicit->parent->kind == SyntaxKind::NetPortHeader;
        if (implicit->signing && !signedPort) {
            context.addDiag(diag::WrealDeclarationType, implicit->signing.range());
            return comp.getErrorType();
        }
        for (auto dim : std::views::reverse(implicit->dimensions))
            applyRange(*dim);
    }
    else if (auto named = syntax->as_if<NamedTypeSyntax>()) {
        if (!net.discipline) {
            auto name = named->getFirstToken().valueText();
            if (!name.empty())
                context.addDiag(diag::UnknownWrealDiscipline, named->sourceRange()) << name;
            return comp.getErrorType();
        }

        if (auto selected = named->name->as_if<IdentifierSelectNameSyntax>()) {
            for (auto dim : std::views::reverse(selected->selectors))
                applyRange(*dim);
        }
    }
    else {
        context.addDiag(diag::WrealDeclarationType, syntax->sourceRange());
        return comp.getErrorType();
    }

    if (dimensions)
        type = &comp.getType(*type, *dimensions, context);
    if (!type->isError() && !isRealValue(*type)) {
        context.addDiag(diag::WrealDeclarationType, net.location);
        return comp.getErrorType();
    }
    return *type;
}

void diagnoseWreal(const NetSymbol& net) {
    if (vams::isWreal(net) && !net.name.empty() &&
        getNetDomain(net) == DisciplineDomain::Continuous) {
        net.getParentScope()->addDiag(diag::WrealContinuousDiscipline, net.location) << net.name;
    }
}

const Type& checkWrealPort(const PortSymbol* port, const Type& expected, const Expression& actual,
                           const ASTContext& context) {
    if (!port || actual.bad() || expected.isError())
        return expected;

    auto internal = getPortNet(*port);
    auto external = getNet(actual.getSymbolReference());
    const bool internalWreal = isWreal(internal);
    const bool externalWreal = isWreal(external);
    if (!internalWreal && !externalWreal)
        return expected;

    auto& realType = internalWreal ? expected : *actual.type;
    auto& otherType = internalWreal ? *actual.type : expected;
    auto otherNet = internalWreal ? external : internal;
    const bool wireOrTri = otherNet && isWireOrTri(*otherNet);

    if (otherNet ? !(isWreal(otherNet) || wireOrTri) : !isRealValue(otherType)) {
        auto& diag = context.addDiag(diag::WrealConnectionType, actual.sourceRange);
        if (otherNet)
            diag << otherNet->netType.name;
        else
            diag << otherType;
    }
    else if (!haveSameShape(realType, otherType)) {
        context.addDiag(diag::WrealConnectionShape, actual.sourceRange) << expected << *actual.type;
    }
    else if (internal && external && (wireOrTri || port->direction != ArgumentDirection::In) &&
             (!isWholeNetReference(actual) ||
              (port->getInternalExpr() && !isWholeNetReference(*port->getInternalExpr())))) {
        context.addDiag(diag::VamsNotYetSupported, actual.sourceRange)
            << "collapsed wreal ports with net selections"sv;
    }
    else {
        // A compatible wire or tri at a port is part of the real net [3.7].
        // Let its reference reach the resolver without a digital numeric conversion.
        return internal && external ? *actual.type : expected;
    }
    return context.getCompilation().getErrorType();
}

bool isWrealConnection(const PortSymbol& port, const Expression& actual) {
    return isWreal(getPortNet(port)) || isWreal(getNet(actual.getSymbolReference()));
}

void checkWrealAssignment(const Expression& expression, const ASTContext& context) {
    auto assignment = expression.as_if<AssignmentExpression>();
    if (!assignment)
        return;

    auto& lhs = assignment->left();
    auto& rhs = assignment->right().unwrapImplicitConversions();
    auto leftNet = getNet(lhs.getSymbolReference());
    auto rightNet = getNet(rhs.getSymbolReference());
    if (isWreal(leftNet) && !isRealValue(*rhs.type)) {
        context.addDiag(diag::WrealConnectionType, rhs.sourceRange) << *rhs.type;
    }
    else if (isWreal(rightNet) && !isRealValue(*lhs.type)) {
        SmallVector<PortSymbol::NetTypeRange, 4> destinations;
        PortSymbol::getNetRanges(lhs, destinations);
        if (!destinations.empty())
            context.addDiag(diag::WrealConnectionType, lhs.sourceRange) << *lhs.type;
    }
}

void checkWrealInitializer(const Symbol& symbol, const Expression& initializer,
                           const ASTContext& context) {
    if (!initializer.bad() && isWreal(getNet(&symbol))) {
        auto& value = initializer.unwrapImplicitConversions();
        if (!isRealValue(*value.type))
            context.addDiag(diag::WrealConnectionType, value.sourceRange) << *value.type;
    }
}

namespace {

bool canCollapse(const NetSymbol& net) {
    return isWreal(&net) || isWireOrTri(net);
}

struct PortAliases : ASTVisitor<PortAliases, VisitFlags::Symbols> {
    struct Alias {
        const PortSymbol* port;
        const NetSymbol* other;
    };

    struct Boundary {
        const NetSymbol* internal;
        const NetSymbol* external;
        const PortSymbol* port;
        const Scope* connectionScope;
        const Expression* expression;
        bool incompatibleType;
    };

    flat_hash_map<const NetSymbol*, SmallVector<Alias, 2>> adjacent;
    std::vector<const NetSymbol*> realNets;
    std::vector<Boundary> boundaries;
    std::vector<const PortSymbol*> drivenRealInputs;
    std::vector<const InstanceSymbol*> instances;

    void handle(const InstanceSymbol& instance) {
        if (instance.body.isUninstantiated())
            return;

        instances.push_back(&instance);
        for (auto connection : instance.getPortConnections()) {
            auto port = connection->port.as_if<PortSymbol>();
            auto expr = connection->getExpression();
            if (!port || !expr || expr->bad() || port->direction == ArgumentDirection::Ref) {
                continue;
            }

            auto internal = getPortNet(*port);
            if (port->direction == ArgumentDirection::In && isWreal(internal))
                drivenRealInputs.push_back(port);

            if (auto assignment = expr->as_if<AssignmentExpression>())
                expr = &assignment->left();
            expr = &expr->unwrapImplicitConversions();
            auto internalExpr = port->getInternalExpr();
            if (!isWholeNetReference(*expr) ||
                (internalExpr && !isWholeNetReference(*internalExpr)))
                continue;

            auto external = getNet(expr->getSymbolReference());
            if (!internal || !external || getNetDomain(*internal) != DisciplineDomain::Discrete ||
                getNetDomain(*external) != DisciplineDomain::Discrete) {
                continue;
            }

            const bool incompatibleType = !canCollapse(*internal) || !canCollapse(*external);
            auto& intType = port->getType();
            auto& extType = *expr->type;
            const bool sameShape = isWreal(internal)   ? haveSameShape(intType, extType)
                                   : isWreal(external) ? haveSameShape(extType, intType)
                                                       : intType.isEquivalent(extType);
            if (!incompatibleType && sameShape) {
                adjacent[internal].push_back({port, external});
                adjacent[external].push_back({port, internal});
            }
            else {
                boundaries.push_back(
                    {internal, external, port, instance.getParentScope(), expr, incompatibleType});
            }
        }
        visitDefault(instance);
    }

    void handle(const NetSymbol& net) {
        if (isWreal(&net))
            realNets.push_back(&net);
    }
};

const WrealConnections* getWrealConnections(const Compilation& compilation) {
    auto state = compilation.getVamsStateIfPresent();
    return state ? state->getWrealConnections() : nullptr;
}

const WrealConnections* getWrealConnections(const Symbol& symbol) {
    auto scope = symbol.getParentScope();
    return scope ? getWrealConnections(scope->getCompilation()) : nullptr;
}

using DriverBounds = std::pair<uint64_t, uint64_t>;

DriverBounds realNetDriverBounds(const NetSymbol& net, DriverBounds bounds) {
    const Type* leaf = &net.getType();
    while (leaf->isUnpackedArray())
        leaf = leaf->getArrayElementType();

    if (leaf->isFloating()) {
        const auto width = leaf->getSelectableWidth();
        return {bounds.first / width, bounds.second / width};
    }

    // Unpacked ranges are checked in declaration order. Packed bits are
    // stored starting at the right end, so report their declaration offsets.
    const auto width = leaf->getBitWidth();
    if (width > 1 && bounds.first / width == bounds.second / width) {
        const auto start = (bounds.first / width) * width;
        const auto end = start + width - 1;
        return {end - (bounds.second - start), end - (bounds.first - start)};
    }
    return bounds;
}

} // namespace

WrealConnections::WrealConnections(const RootSymbol& root) {
    PortAliases aliases;
    for (auto instance : root.topInstances)
        instance->visit(aliases);

    for (auto seed : aliases.realNets) {
        if (!aliases.adjacent.contains(seed) || !nets.emplace(seed).second)
            continue;

        auto& group = groups.emplace_back();
        group.push_back(seed);
        for (size_t i = 0; i < group.size(); i++) {
            for (auto& alias : aliases.adjacent.at(group[i])) {
                ports.emplace(alias.port);
                if (nets.emplace(alias.other).second)
                    group.push_back(alias.other);
            }
        }
    }

    // Each affected body and its ancestors must be analyzed at the actual site.
    auto markPath = [&](const Symbol& segment) {
        for (auto scope = segment.getParentScope(); scope;) {
            auto body = scope->getContainingInstance();
            if (!body || !uniqueBodies.emplace(body).second || !body->parentInstance)
                break;
            scope = body->parentInstance->getParentScope();
        }
    };
    for (auto net : nets)
        markPath(*net);
    for (auto port : ports)
        markPath(*port);

    // Input drivers also depend on the instance when a real expression, rather
    // than another net segment, is attached to a wreal input.
    for (auto port : aliases.drivenRealInputs)
        markPath(*port);

    for (auto instance : aliases.instances) {
        if (auto canonical = instance->getCanonicalBody();
            canonical &&
            (uniqueBodies.contains(&instance->body) || uniqueBodies.contains(canonical))) {
            cachedInstances.push_back(instance);
        }
    }

    for (auto& boundary : aliases.boundaries) {
        if (!nets.contains(boundary.internal) && !nets.contains(boundary.external))
            continue;

        if (boundary.incompatibleType) {
            auto other = nets.contains(boundary.internal) ? boundary.external : boundary.internal;
            boundary.connectionScope->addDiag(diag::WrealConnectionType,
                                              boundary.expression->sourceRange)
                << other->netType.name;
        }
        else {
            boundary.connectionScope->addDiag(diag::WrealConnectionShape,
                                              boundary.expression->sourceRange)
                << boundary.port->getType() << *boundary.expression->type;
        }
    }
}

bool hasWrealNets(const Compilation& compilation) {
    auto state = compilation.getVamsStateIfPresent();
    return state && state->hasWrealNets();
}

void revisitWrealInstances(Compilation& compilation,
                           function_ref<bool(const InstanceBodySymbol&)> wasVisited,
                           function_ref<void(const InstanceSymbol&)> visit) {
    auto cached = compilation.getVamsState().resolveWrealConnections(
        compilation.getRootNoFinalize());

    // Invalidate all mismatched entries before replay so a later instance
    // cannot temporarily reuse a body that is about to be detached.
    for (auto instance : cached) {
        if (!wasVisited(instance->body))
            instance->getCanonicalBody()->undoCachedReuse();
        instance->setCanonicalBody(nullptr);
    }
    for (auto instance : cached)
        visit(*instance);
}

bool requiresUniqueWrealBody(const InstanceBodySymbol& body) {
    auto connections = getWrealConnections(body.getCompilation());
    return connections && connections->uniqueBodies.contains(&body);
}

bool isCollapsedWrealPort(const PortSymbol& port) {
    auto connections = getWrealConnections(port);
    return connections && connections->ports.contains(&port);
}

bool isUndrivenWrealInput(const PortSymbol& port) {
    if (port.direction != ArgumentDirection::In || !isWreal(getPortNet(port)))
        return false;

    auto scope = port.getParentScope();
    auto instance = scope->asSymbol().as<InstanceBodySymbol>().parentInstance;
    auto connection = instance ? instance->getPortConnection(port) : nullptr;
    return !connection || !connection->getExpression();
}

const NetType* getCollapsedWrealType(const NetSymbol& net) {
    auto connections = getWrealConnections(net);
    if (connections && connections->nets.contains(&net))
        return &net.getParentScope()->getCompilation().getNetType(parsing::TokenKind::WRealKeyword);
    return nullptr;
}

void checkCollapsedWrealDrivers(const Compilation& compilation,
                                const analysis::DriverTracker& tracker,
                                analysis::AnalysisContext& context) {
    auto connections = getWrealConnections(compilation);
    if (!connections)
        return;

    struct DriverSite {
        const NetSymbol* net;
        SourceRange range;
    };
    using DriverMap = IntervalMap<uint64_t, DriverSite, 4>;
    BumpAllocator storage;
    DriverMap::allocator_type allocator(storage);

    for (auto& group : connections->groups) {
        DriverMap seen;
        auto addDriver = [&](const NetSymbol& net, DriverBounds bounds, SourceRange range) {
            for (auto it = seen.find(bounds); it != seen.end(); ++it) {
                auto& previous = *it;
                // Ordinary UDN overlap checking already handled drivers on this segment.
                if (previous.net == &net)
                    continue;

                auto& first = *group.front();
                auto& diag = context.addDiag(first, diag::MultipleUDNTDrivers, range);
                diag << first.name << first.netType.name;
                if (previous.range == range) {
                    diag.addNote(diag::NoteFromHere2, SourceLocation::NoLocation)
                        << net.getHierarchicalPath() << previous.net->getHierarchicalPath();
                }
                else {
                    diag.addNote(diag::NoteAssignedHere, previous.range);
                }
                return false;
            }

            seen.insert(bounds, DriverSite{&net, range}, allocator);
            return true;
        };

        bool ok = true;
        for (auto net : group) {
            auto drivers = tracker.getDrivers(*net);
            for (auto driver : drivers) {
                if (driver->kind == analysis::DriverKind::Continuous) {
                    ok = addDriver(*net, realNetDriverBounds(*net, driver->getBounds()),
                                   driver->getSourceRange());
                    if (!ok)
                        break;
                }
            }

            // The normal driver map adds declaration assignments when a
            // second driver appears. Account for a lone assignment here.
            if (drivers.empty() && net->getInitializer()) {
                ok = addDriver(
                    *net, realNetDriverBounds(*net, {0, net->getType().getSelectableWidth() - 1}),
                    net->getInitializer()->sourceRange);
            }
            if (!ok)
                break;
        }
        seen.clear(allocator);
    }
}

} // namespace slang::ast::vams
