//------------------------------------------------------------------------------
// VamsWreal.cpp
// Verilog-AMS real nets [3.7, 6.5.3]
//
// SPDX-FileCopyrightText: Chunzheng Wang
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
#include "slang/ast/EvalContext.h"
#include "slang/ast/ValuePath.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/symbols/MemberSymbols.h"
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

// Looks up a key that is known to be in the map. at() would need exceptions.
template<typename TMap, typename TKey>
const auto& lookupExisting(const TMap& map, const TKey& key) {
    auto it = map.find(key);
    SLANG_ASSERT(it != map.end());
    return it->second;
}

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

using DriverBounds = WrealConnections::Bounds;

DriverBounds realNetDriverBounds(const NetSymbol& net, DriverBounds bounds);

std::optional<DriverBounds> getAliasBounds(const NetSymbol& net, const Expression* expr,
                                           const Scope& scope) {
    auto& type = net.getType();
    auto width = type.getSelectableWidth();
    if (type.isError() || width == 0)
        return std::nullopt;
    if (!expr)
        return realNetDriverBounds(net, {0, width - 1});

    EvalContext evalContext(ASTContext(scope, LookupLocation::max));
    ValuePath path(*expr, evalContext);
    if (!path.lsp || !path.isFullyStatic() || path.rootSymbol() != &net)
        return std::nullopt;
    return realNetDriverBounds(net, path.lspBounds);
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
        // Syntax 6-7 permits signed on a wreal port; its data type is still real.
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
    if ((vams::isWreal(net) || vams::isSynopsysWrealVariant(net.netType)) && !net.name.empty() &&
        getNetDomain(net) == DisciplineDomain::Continuous) {
        net.getParentScope()->addDiag(diag::WrealContinuousDiscipline, net.location) << net.name;
    }
}

const Type& checkWrealPort(const PortSymbol* port, const Type& expected, const Expression& actual,
                           const ASTContext& context) {
    if (!port || actual.bad() || expected.isError())
        return expected;

    // A continuous port's type only gives its shape: a real signal meets it
    // through a connect module or the simulator's interface element, not by
    // converting to that shape [3.7].
    auto internal = getPortNet(*port);
    auto actualNet = getNet(actual.unwrapImplicitConversions().getSymbolReference());
    if (internal && getNetDomain(*internal) == DisciplineDomain::Continuous &&
        (actual.type->isFloating() ||
         (actualNet && actualNet->netType.netKind == NetType::UserDefined))) {
        return *actual.type;
    }

    auto external = getNet(actual.getSymbolReference());
    const bool internalWreal = isWreal(internal);
    const bool externalWreal = isWreal(external);
    if (!internalWreal && !externalWreal) {
        if (auto conv = checkSynopsysConverterPort(port, expected, actual, context))
            return *conv;
        return expected;
    }

    auto& realType = internalWreal ? expected : *actual.type;
    auto& otherType = internalWreal ? *actual.type : expected;
    auto otherNet = internalWreal ? external : internal;
    const bool wireOrTri = otherNet && isWireOrTri(*otherNet);
    const bool synopsysWrealVariant = context.getCompilation().hasSynopsysAmsCompat() && otherNet &&
                                      isSynopsysWrealVariant(otherNet->netType);

    if (otherNet ? !(isWreal(otherNet) || wireOrTri || synopsysWrealVariant)
                 : !isRealValue(otherType)) {
        auto& diag = context.addDiag(diag::WrealConnectionType, actual.sourceRange);
        if (otherNet)
            diag << otherNet->netType.name;
        else
            diag << otherType;
    }
    else if (!haveSameShape(realType, otherType)) {
        context.addDiag(diag::WrealConnectionShape, actual.sourceRange) << expected << *actual.type;
    }
    else if (internal && external && !synopsysWrealVariant &&
             (wireOrTri || port->direction != ArgumentDirection::In) &&
             (!getAliasBounds(*external, &actual, *context.scope) ||
              !getAliasBounds(*internal, port->getInternalExpr(), *port->getParentScope()))) {
        context.addDiag(diag::WrealConnectionStaticSelection, actual.sourceRange);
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
    struct Boundary {
        const NetSymbol* internal;
        const NetSymbol* external;
        const PortSymbol* port;
        const Scope* connectionScope;
        const Expression* expression;
        DriverBounds internalBounds;
        DriverBounds externalBounds;
        bool incompatibleType;
    };

    decltype(WrealConnections::adjacent) adjacent;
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
            auto external = getNet(expr->getSymbolReference());
            if (!internal || !external || getNetDomain(*internal) != DisciplineDomain::Discrete ||
                getNetDomain(*external) != DisciplineDomain::Discrete) {
                continue;
            }

            // Under --compat synopsys-ams, wreal/wire <-> wreal* connects via a predefined
            // converter module rather than collapsing into a single-driver real net.
            if (instance.body.getCompilation().hasSynopsysAmsCompat() &&
                ((canCollapse(*internal) && isSynopsysWrealVariant(external->netType)) ||
                 (canCollapse(*external) && isSynopsysWrealVariant(internal->netType)))) {
                continue;
            }

            const bool incompatibleType = !canCollapse(*internal) || !canCollapse(*external);
            auto& intType = port->getType();
            auto& extType = *expr->type;
            const bool sameShape = isWreal(internal)   ? haveSameShape(intType, extType)
                                   : isWreal(external) ? haveSameShape(extType, intType)
                                                       : intType.isEquivalent(extType);
            auto intBounds = getAliasBounds(*internal, internalExpr, instance.body);
            auto extBounds = getAliasBounds(*external, expr, *instance.getParentScope());
            if (!intBounds || !extBounds)
                continue;

            if (!incompatibleType && sameShape &&
                intBounds->second - intBounds->first == extBounds->second - extBounds->first) {
                adjacent[internal].push_back({port, external, *intBounds, *extBounds});
                adjacent[external].push_back({port, internal, *extBounds, *intBounds});
            }
            else {
                boundaries.push_back({internal, external, port, instance.getParentScope(), expr,
                                      *intBounds, *extBounds, incompatibleType});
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

using Segment = std::pair<const NetSymbol*, DriverBounds>;

bool overlaps(DriverBounds a, DriverBounds b) {
    return a.first <= b.second && b.first <= a.second;
}

bool overlapsRealRange(const WrealConnections& connections, const NetSymbol& net,
                       DriverBounds bounds) {
    auto ranges = connections.realRanges.find(&net);
    return ranges != connections.realRanges.end() &&
           std::ranges::any_of(ranges->second, [&](auto range) { return overlaps(range, bounds); });
}

// Translates just the overlapping part of each selection across the port.
void visitSegments(const WrealConnections& connections, SmallVector<Segment>& pending,
                   function_ref<bool(const Segment&)> visit) {
    flat_hash_set<Segment> visited(pending.begin(), pending.end());
    for (size_t i = 0; i < pending.size(); i++) {
        auto [segment, bounds] = pending[i];
        if (!visit(pending[i]))
            return;

        for (auto& alias : lookupExisting(connections.adjacent, segment)) {
            auto lower = std::max(bounds.first, alias.source.first);
            auto upper = std::min(bounds.second, alias.source.second);
            if (lower > upper)
                continue;
            Segment next{alias.other,
                         {lower - alias.source.first + alias.destination.first,
                          upper - alias.source.first + alias.destination.first}};
            if (visited.insert(next).second)
                pending.push_back(next);
        }
    }
}

} // namespace

WrealConnections::WrealConnections(const RootSymbol& root) {
    PortAliases aliases;
    for (auto instance : root.topInstances)
        instance->visit(aliases);

    adjacent = std::move(aliases.adjacent);
    flat_hash_set<const NetSymbol*> grouped;
    for (auto seed : aliases.realNets) {
        if (!adjacent.contains(seed) || !grouped.emplace(seed).second)
            continue;

        auto& group = groups.emplace_back();
        group.push_back(seed);
        for (size_t i = 0; i < group.size(); i++) {
            for (auto& alias : lookupExisting(adjacent, group[i])) {
                if (grouped.emplace(alias.other).second)
                    group.push_back(alias.other);
            }
        }
    }

    SmallVector<Segment> work;
    for (auto seed : aliases.realNets) {
        if (adjacent.contains(seed)) {
            auto bounds = getAliasBounds(*seed, nullptr, *seed->getParentScope());
            if (bounds)
                work.emplace_back(seed, *bounds);
        }
    }
    visitSegments(*this, work, [&](const auto& segment) {
        realRanges[segment.first].push_back(segment.second);
        return true;
    });

    // Each affected body and its ancestors must be analyzed at the actual site.
    auto markPath = [&](const Symbol& segment) {
        for (auto scope = segment.getParentScope(); scope;) {
            auto body = scope->getContainingInstance();
            if (!body || !uniqueBodies.emplace(body).second || !body->parentInstance)
                break;
            scope = body->parentInstance->getParentScope();
        }
    };
    for (auto& [net, ranges] : realRanges) {
        markPath(*net);
        for (auto& alias : lookupExisting(adjacent, net)) {
            if (std::ranges::any_of(ranges,
                                    [&](auto range) { return overlaps(range, alias.source); }) &&
                ports.emplace(alias.port).second) {
                markPath(*alias.port);
            }
        }
    }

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
        const bool internalReal = overlapsRealRange(*this, *boundary.internal,
                                                    boundary.internalBounds);
        if (!internalReal && !overlapsRealRange(*this, *boundary.external, boundary.externalBounds))
            continue;

        if (boundary.incompatibleType) {
            auto other = internalReal ? boundary.external : boundary.internal;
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

bool isUndrivenWrealPort(const PortSymbol& port) {
    if (port.direction != ArgumentDirection::In && port.direction != ArgumentDirection::InOut)
        return false;

    auto net = getPortNet(port);
    if (!net || (!isWreal(net) && !getCollapsedWrealType(*net)))
        return false;

    auto scope = port.getParentScope();
    auto instance = scope->asSymbol().as<InstanceBodySymbol>().parentInstance;
    auto connection = instance ? instance->getPortConnection(port) : nullptr;
    auto expr = connection ? connection->getExpression() : nullptr;
    return !expr || expr->bad();
}

const NetType* getCollapsedWrealType(const NetSymbol& net) {
    auto connections = getWrealConnections(net);
    if (connections && connections->realRanges.contains(&net))
        return &net.getParentScope()->getCompilation().getNetType(parsing::TokenKind::WRealKeyword);
    return nullptr;
}

bool isCollapsedWrealDriver(const NetSymbol& net, DriverBounds bounds) {
    auto connections = getWrealConnections(net);
    return connections && overlapsRealRange(*connections, net, realNetDriverBounds(net, bounds));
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
        DriverBounds bounds;
    };

    for (auto& group : connections->groups) {
        flat_hash_map<const NetSymbol*, SmallVector<DriverSite, 2>> drivers;
        for (auto net : group) {
            auto& sites = drivers[net];
            auto& type = net->getType();
            auto width = type.getSelectableWidth();
            if (type.isError() || width == 0)
                continue;

            auto tracked = tracker.getDrivers(*net);
            auto addDriver = [&](DriverBounds bounds, SourceRange range, bool digital) {
                if (!overlapsRealRange(*connections, *net, bounds))
                    return;
                if (!isWreal(net) && digital) {
                    context.addDiag(*net, diag::WrealDigitalDriver, range) << net->name;
                    return;
                }
                sites.push_back({net, range, bounds});
            };

            for (auto driver : tracked) {
                if (driver->kind != analysis::DriverKind::Continuous)
                    continue;
                auto& owner = *driver->containingSymbol;
                bool digital = owner.kind == SymbolKind::PrimitiveInstance ||
                               driver->flags.has(analysis::DriverFlags::OutputPort);
                if (digital && driver->flags.has(analysis::DriverFlags::OutputPort) &&
                    compilation.hasSynopsysAmsCompat()) {
                    if (auto inst = owner.as_if<InstanceSymbol>()) {
                        for (auto conn : inst->getPortConnections()) {
                            auto port = conn->port.as_if<PortSymbol>();
                            auto expr = conn->getExpression();
                            if (!port || !expr || port->direction != ArgumentDirection::Out)
                                continue;
                            auto lhs = expr->kind == ExpressionKind::Assignment
                                           ? &expr->as<AssignmentExpression>().left()
                                           : expr;
                            if (lhs->sourceRange == driver->getSourceRange()) {
                                auto pNet = getPortNet(*port);
                                if (pNet && isSynopsysWrealVariant(pNet->netType))
                                    digital = false;
                                break;
                            }
                        }
                    }
                }
                if (auto continuous = owner.as_if<ContinuousAssignSymbol>()) {
                    auto assignment = continuous->getAssignment().as_if<AssignmentExpression>();
                    digital = assignment &&
                              !isRealValue(*assignment->right().unwrapImplicitConversions().type);
                }
                else if (driver->flags.has(analysis::DriverFlags::Initializer)) {
                    if (auto init = net->getInitializer())
                        digital = !isRealValue(*init->unwrapImplicitConversions().type);
                }
                addDriver(realNetDriverBounds(*net, driver->getBounds()), driver->getSourceRange(),
                          digital);
            }

            // The tracker records a declaration initializer when another driver appears.
            if (tracked.empty()) {
                if (auto init = net->getInitializer()) {
                    auto bounds = realNetDriverBounds(*net, {0, width - 1});
                    addDriver(bounds, init->sourceRange,
                              !isRealValue(*init->unwrapImplicitConversions().type));
                }
            }
        }

        // A wreal with a resolution function, as VCS's -wreal option gives it,
        // may have several drivers.
        if (compilation.getNetType(parsing::TokenKind::WRealKeyword).getResolutionFunction())
            continue;

        bool reported = false;
        for (auto net : group) {
            for (auto& driver : lookupExisting(drivers, net)) {
                SmallVector<Segment> pending{{net, driver.bounds}};
                visitSegments(*connections, pending, [&](const Segment& current) {
                    auto [segment, bounds] = current;
                    for (auto& other : lookupExisting(drivers, segment)) {
                        // The tracker checks directly overlapping drivers on the same segment.
                        if (&other == &driver || !overlaps(bounds, other.bounds) ||
                            (segment == net && overlaps(driver.bounds, other.bounds))) {
                            continue;
                        }

                        auto common = DriverBounds{std::max(bounds.first, other.bounds.first),
                                                   std::min(bounds.second, other.bounds.second)};
                        if (!overlapsRealRange(*connections, *segment, common))
                            continue;

                        auto& first = *group.front();
                        auto& diag = context.addDiag(first, diag::MultipleUDNTDrivers, other.range);
                        diag << first.name << first.netType.name;
                        noteWrealResolution(diag, first.netType, compilation);
                        if (other.range == driver.range) {
                            diag.addNote(diag::NoteFromHere2, SourceLocation::NoLocation)
                                << other.net->getHierarchicalPath()
                                << driver.net->getHierarchicalPath();
                        }
                        else {
                            diag.addNote(diag::NoteAssignedHere, driver.range);
                        }
                        reported = true;
                        return false;
                    }
                    return true;
                });
                if (reported)
                    break;
            }
            if (reported)
                break;
        }
    }
}

} // namespace slang::ast::vams
