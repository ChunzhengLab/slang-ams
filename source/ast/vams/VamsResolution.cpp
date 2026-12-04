//------------------------------------------------------------------------------
// VamsResolution.cpp
// Verilog-AMS discipline resolution across the elaborated hierarchy
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/ast/vams/VamsResolution.h"

#include "VamsElaboration.h"
#include <cmath>
#include <fmt/format.h>
#include <numeric>
#include <ranges>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/Json.h"
#include "slang/text/SourceManager.h"

namespace slang::ast {

using namespace syntax;

namespace vams {

namespace {

// A discipline is known by its name, which has global scope [3.13.1], also when a
// header declares it again in another compilation unit.
bool isSameDiscipline(const DisciplineSymbol& a, const DisciplineSymbol& b) {
    return a.name == b.name;
}

// The `default_discipline directives in force, by qualifier; the empty qualifier
// applies to every discrete signal [10.2]. An empty discipline name means none.
using DefaultDisciplines = flat_hash_map<std::string_view, std::string_view>;

// The `default_discipline directives in force from a place in a module onward.
struct DefaultsFrom {
    SourceLocation location;
    DefaultDisciplines inForce;
};

// Records which `default_discipline directives are in force where each module
// begins, and wherever a directive inside the module changes them: a directive
// applies to the signals that follow it in the text [10.2]. The directives follow
// the text stream, across source files, so the trees are scanned in the order
// they were added.
class DefaultDisciplineScanner : public SyntaxVisitor<DefaultDisciplineScanner> {
public:
    flat_hash_map<const SyntaxNode*, std::vector<DefaultsFrom>> atModule;

    void handle(const ModuleDeclarationSyntax& syntax) {
        // A directive just before the module is trivia of the module's first token.
        auto first = syntax.getFirstToken();
        apply(first);
        auto& changes = atModule[&syntax];
        changes.push_back({first.location(), current});

        auto outer = std::exchange(module, &changes);
        auto outerApplied = std::exchange(appliedLocation, first.location());
        visitDefault(syntax);
        module = outer;
        appliedLocation = outerApplied;
    }

    void visitToken(parsing::Token token) {
        if (token.location() != appliedLocation && apply(token) && module)
            module->push_back({token.location(), current});
    }

private:
    DefaultDisciplines current;
    SourceLocation appliedLocation;
    std::vector<DefaultsFrom>* module = nullptr;

    // Returns whether the token carries a directive that changes the defaults.
    bool apply(parsing::Token token) {
        bool changed = false;
        for (auto& trivia : token.trivia()) {
            auto directive = trivia.syntax();
            if (!directive)
                continue;

            if (directive->kind == SyntaxKind::ResetAllDirective) {
                current.clear();
                changed = true;
            }
            else if (directive->kind == SyntaxKind::DefaultDisciplineDirective) {
                // Without a discipline name, no default applies from here on,
                // whatever the qualifier of an earlier one [10.2].
                auto& dd = directive->as<DefaultDisciplineDirectiveSyntax>();
                if (dd.discipline.valueText().empty())
                    current.clear();
                current[dd.qualifier.valueText()] = dd.discipline.valueText();
                changed = true;
            }
        }
        return changed;
    }
};

// The qualifier of `default_discipline that selects a signal [10.2].
std::string_view qualifierOf(const ValueSymbol& symbol) {
    if (auto net = symbol.as_if<NetSymbol>())
        return net->netType.name;

    auto& type = symbol.getType();
    if (type.isFloating())
        return "real"sv;
    if (type.isPredefinedInteger())
        return "integer"sv;
    return "reg"sv;
}

// Nets that digital behavioral code in a module refers to, which makes them
// discrete [F.2.1 4a]. Child instances, branches, and analog blocks don't count.
class DigitalUses
    : public ASTVisitor<DigitalUses, VisitFlags::Statements | VisitFlags::Expressions> {
public:
    flat_hash_set<const NetSymbol*> nets;

    void handle(const InstanceSymbol&) {}
    void handle(const InstanceArraySymbol&) {}
    void handle(const BranchSymbol&) {}

    void handle(const ProceduralBlockSymbol& block) {
        if (!block.isAnalog())
            visitDefault(block);
    }

    void handle(const NamedValueExpression& expr) {
        if (auto net = expr.symbol.as_if<NetSymbol>())
            nets.insert(net);
    }
};

// The name of an instance within its parent, with indices for array elements.
std::string instanceName(const InstanceSymbol& instance) {
    if (instance.arrayPath.empty())
        return std::string(instance.name);

    SmallVector<ConstantRange, 8> dimensions;
    instance.getArrayDimensions(dimensions);

    std::string name(instance.getArrayName());
    for (size_t i = 0; i < dimensions.size(); i++)
        name += fmt::format("[{}]", int32_t(instance.arrayPath[i]) + dimensions[i].lower());
    return name;
}

// Expands the elaborated hierarchy into segments and resolves the signals that
// reach the continuous domain. Segments are lightweight until then: only those
// signals get paths and results, so large digital designs cost little.
class Resolver {
public:
    Resolver(Compilation& compilation, ResolutionMode mode) :
        compilation(compilation), mode(mode) {}

    void run(std::vector<NetSegment>& segments, std::vector<ConnectInsertion>& insertions) {
        for (auto& tree : compilation.getSyntaxTrees())
            defaults.visit(tree->root());

        for (auto unit : compilation.getRoot().compilationUnits) {
            // The rules live in their symbols, which outlive the resolution.
            for (auto& rules : unit->membersOfType<ConnectRulesSymbol>()) {
                for (auto& rule : rules.getInsertionRules())
                    insertionRules.push_back(&rule);
                for (auto& rule : rules.getResolutionRules())
                    resolutionRules.push_back(&rule);
            }
        }

        findGlobalDefault();
        for (auto top : compilation.getRoot().topInstances) {
            prefixes.emplace_back(top->name);
            levels.push_back(1);
            expand(*top, prefixes.size() - 1);
        }
        applyOutOfContextDeclarations();

        reaches.assign(nodes.size(), Reach::Unknown);
        for (size_t i = 0; i < nodes.size(); i++) {
            if (!nodes[i].hasParent && reachesDeclaredDiscipline(i))
                resolve(i);
        }
        if (mode == ResolutionMode::Detailed)
            resolveDown();
        checkNodesetRaces();

        // Only resolved segments are reported, renumbered in order, each with
        // whether its signal reaches the continuous domain.
        std::vector<size_t> signal(nodes.size());
        std::iota(signal.begin(), signal.end(), size_t(0));
        auto find = [&](size_t i) {
            while (signal[i] != i)
                i = signal[i] = signal[signal[i]];
            return i;
        };
        for (auto& port : ports)
            signal[find(port.upper)] = find(port.lower);

        flat_hash_set<size_t> mixed;
        for (size_t i = 0; i < nodes.size(); i++) {
            if (nodes[i].resolved && nodes[i].domain == DisciplineDomain::Continuous)
                mixed.insert(find(i));
        }

        std::vector<size_t> renumbered(nodes.size(), SIZE_MAX);
        for (size_t i = 0; i < nodes.size(); i++) {
            auto& node = nodes[i];
            if (!node.resolved)
                continue;

            renumbered[i] = segments.size();
            auto& segment = segments.emplace_back(
                fmt::format("{}.{}", prefixes[node.prefix], node.symbol->name), node.symbol,
                node.discipline, node.domain, node.source);
            segment.continuousSignal = mixed.contains(find(i));
            if (node.nodeset) {
                segment.nodeset = std::move(node.nodeset);
                segment.nodesetFrom = prefixes[node.nodesetPrefix];
                segment.hierarchicalNodeset = node.hierarchicalNodeset;
            }
        }

        for (auto& port : ports) {
            if (check(port, segments, renumbered)) {
                auto& insertion = insertions.emplace_back(prefixes[port.instancePrefix], port.port,
                                                          renumbered[port.upper],
                                                          renumbered[port.lower]);
                auto& upper = segments[insertion.upper];
                auto& lower = segments[insertion.lower];
                if (isBridgedBySimulator(upper, lower))
                    insertion.simulatorDefault = true;
                else
                    insertion.rule = selectConnectModule(port, upper, lower);
            }
        }
    }

private:
    // A segment while it is being resolved.
    struct Node {
        Node(const ValueSymbol& symbol, const InstanceBodySymbol& body, size_t prefix) :
            symbol(&symbol), body(&body), prefix(prefix) {}

        not_null<const ValueSymbol*> symbol;
        not_null<const InstanceBodySymbol*> body;
        size_t prefix;                // the path of the scope that declares it
        std::vector<size_t> children; // indices into ports
        const DisciplineSymbol* discipline = nullptr;
        DisciplineDomain domain = DisciplineDomain::Discrete;
        DisciplineSource source = DisciplineSource::Unknown;
        bool hasParent = false;
        bool resolved = false;
        bool outOfContext = false;

        // The nodeset, the instance whose declaration gives it, and where [3.6.3.2].
        ConstantValue nodeset;
        size_t nodesetPrefix = 0;
        bool hierarchicalNodeset = false;
        const Scope* nodesetScope = nullptr;
        SourceRange nodesetRange;
    };

    // An out-of-context declaration such as `electrical top.m.sig;` [3.10], made
    // by one instance of a module.
    struct OutOfContext {
        not_null<const OutOfContextNetDeclaratorSyntax*> syntax;
        not_null<const DisciplineSymbol*> discipline;
        not_null<const Scope*> scope;
        size_t instancePrefix;
    };

    // A port of an instance, connecting a segment outside it to one inside it.
    struct Port {
        size_t upper;
        size_t lower;
        not_null<const PortSymbol*> port;
        not_null<const Expression*> connection;
        not_null<const Scope*> scope;
        size_t instancePrefix;

        // Whether the port connects the whole upper net, not a select of it or
        // one operand of a concatenation.
        bool wholeNet;
    };

    using Segments = flat_hash_map<const Symbol*, size_t>;
    using Children = std::vector<std::pair<const InstanceSymbol*, size_t>>;

    Compilation& compilation;
    ResolutionMode mode;
    std::vector<Node> nodes;
    std::vector<Port> ports;
    std::vector<OutOfContext> outOfContext;
    std::vector<std::string> prefixes;

    enum class Reach : uint8_t { Unknown, Yes, No };
    std::vector<Reach> reaches;

    // The level of each prefix in the module hierarchy, counting instances but
    // not generate blocks; a top-level module is at level 1 [3.6.3.2].
    std::vector<size_t> levels;
    DefaultDisciplineScanner defaults;
    flat_hash_map<const InstanceBodySymbol*, DigitalUses> digitalUses;
    std::vector<const ConnectInsertionRule*> insertionRules;
    std::vector<const ConnectResolutionRule*> resolutionRules;
    const DisciplineSymbol* globalDefault = nullptr;

    // The discipline that --ams-discipline names, which must be a discrete one.
    void findGlobalDefault() {
        auto& name = compilation.getOptions().amsDefaultDiscipline;
        if (name.empty())
            return;

        auto found = compilation.getVamsState().findGlobal(name);
        globalDefault = found ? found->as_if<DisciplineSymbol>() : nullptr;
        if (!globalDefault || globalDefault->getDomain() == DisciplineDomain::Continuous) {
            compilation.getRoot().addDiag(diag::InvalidAmsDiscipline, SourceLocation::NoLocation)
                << name;
            globalDefault = nullptr;
        }
    }

    // A net of a user-defined nettype, such as wreal or voltage_r, or a real
    // variable: VCS bridges one to a continuous net with an interface element of
    // its own (e2r, r2e, e2n, n2e) in the Verilog-AMS flow, where -realport is
    // the default (VCS UG Ch. 33, Use Model; PrimeSim AMS UG Ch. 2).
    static bool isNettypeOrRealSignal(const ValueSymbol& symbol) {
        if (auto net = symbol.as_if<NetSymbol>())
            return net->netType.netKind == NetType::UserDefined;
        return symbol.getType().isFloating();
    }

    // Under --compat synopsys-ams, whether VCS bridges a mixed port itself: with
    // its default connect rules when the design has none (PrimeSim AMS UG Ch. 6),
    // or with an interface element for a nettype or real signal that has no
    // discipline. Otherwise the port follows the LRM [3.11, 7.8].
    bool isBridgedBySimulator(const NetSegment& upper, const NetSegment& lower) const {
        if (!compilation.hasSynopsysAmsCompat())
            return false;
        auto& discrete = upper.domain == DisciplineDomain::Continuous ? lower : upper;
        return insertionRules.empty() ||
               (!discrete.discipline && isNettypeOrRealSignal(*discrete.symbol));
    }

    size_t addNode(const ValueSymbol& symbol, const InstanceSymbol& instance, size_t prefix) {
        Node node(symbol, instance.body, prefix);
        if (auto discipline = getDiscipline(symbol)) {
            node.discipline = discipline;
            node.domain = discipline->getDomain().value_or(DisciplineDomain::Discrete);
            node.source = DisciplineSource::Declared;
        }
        if (auto net = symbol.as_if<NetSymbol>(); net && net->discipline) {
            if (auto nodeset = findNodeset(*net)) {
                node.nodeset = checkNodeset(*net->getParentScope(), *net, *net->discipline,
                                            *nodeset);
                node.nodesetPrefix = prefix;
                node.nodesetScope = net->getParentScope();
                node.nodesetRange = nodeset->sourceRange();
            }
        }
        nodes.push_back(std::move(node));
        return nodes.size() - 1;
    }

    size_t addPrefix(size_t parent, std::string_view name, bool isInstance) {
        prefixes.push_back(fmt::format("{}.{}", prefixes[parent], name));
        levels.push_back(levels[parent] + (isInstance ? 1 : 0));
        return prefixes.size() - 1;
    }

    // Creates the segments of an instance and its descendants, and records the
    // ports that connect them. Returns the instance's segments by symbol.
    Segments expand(const InstanceSymbol& instance, size_t prefix) {
        Segments local;
        Children children;
        collect(instance.body, instance, prefix, local, children);
        collectOutOfContext(instance, prefix);

        for (auto& [child, childPrefix] : children) {
            auto childSegments = expand(*child, childPrefix);
            for (auto connection : child->getPortConnections()) {
                auto port = connection->port.as_if<PortSymbol>();
                auto expr = connection->getExpression();
                if (!port || !port->internalSymbol || !expr)
                    continue;

                auto lowerSymbol = port->internalSymbol->as_if<ValueSymbol>();
                if (!lowerSymbol)
                    continue;

                // A net, a select of one, or each net of a concatenation: a
                // discipline belongs to a whole net [3.6], so a select joins the
                // net's segment. An output or inout port binds its connection as
                // the target of an assignment.
                SmallVector<std::pair<size_t, const Expression*>> uppers;
                auto findUppers = [&](auto& self, const Expression& e) -> void {
                    auto& unwrapped = e.unwrapImplicitConversions();
                    if (auto assign = unwrapped.as_if<AssignmentExpression>();
                        assign && assign->isLValueArg()) {
                        self(self, assign->left());
                        return;
                    }
                    if (auto concat = unwrapped.as_if<ConcatenationExpression>()) {
                        for (auto operand : concat->operands())
                            self(self, *operand);
                        return;
                    }
                    auto symbol = unwrapped.getSymbolReference();
                    auto it = symbol ? local.find(symbol) : local.end();
                    if (it != local.end() &&
                        std::ranges::find(uppers, it->second,
                                          &std::pair<size_t, const Expression*>::first) ==
                            uppers.end()) {
                        uppers.emplace_back(it->second, &e);
                    }
                };
                findUppers(findUppers, *expr);
                if (uppers.empty())
                    continue;

                // A variable on the inside of a port is a segment as well.
                auto [lower, inserted] = childSegments.try_emplace(lowerSymbol, 0);
                if (inserted)
                    lower->second = addNode(*lowerSymbol, *child, childPrefix);

                for (auto [upper, part] : uppers) {
                    auto& direct = part->unwrapImplicitConversions();
                    const bool wholeNet = uppers.size() == 1 &&
                                          (direct.kind == ExpressionKind::NamedValue ||
                                           direct.kind == ExpressionKind::HierarchicalValue);
                    nodes[upper].children.push_back(ports.size());
                    nodes[lower->second].hasParent = true;
                    ports.push_back({upper, lower->second, port, part, child->getParentScope(),
                                     childPrefix, wholeNet});
                }
            }
        }
        return local;
    }

    // Finds the nets and child instances of a scope, looking into generate blocks.
    void collect(const Scope& scope, const InstanceSymbol& instance, size_t prefix, Segments& local,
                 Children& children) {
        for (auto& member : scope.members()) {
            switch (member.kind) {
                case SymbolKind::Net:
                    local[&member] = addNode(member.as<NetSymbol>(), instance, prefix);
                    break;
                case SymbolKind::Variable:
                    // A variable connected to a port is a segment of the signal
                    // too, such as a reg driving an input [3.6, F.2].
                    local[&member] = addNode(member.as<VariableSymbol>(), instance, prefix);
                    break;
                case SymbolKind::Instance: {
                    auto& child = member.as<InstanceSymbol>();
                    children.emplace_back(&child, addPrefix(prefix, instanceName(child), true));
                    break;
                }
                case SymbolKind::InstanceArray:
                    collect(member.as<InstanceArraySymbol>(), instance, prefix, local, children);
                    break;
                case SymbolKind::GenerateBlock:
                    collectBlock(member.as<GenerateBlockSymbol>(), instance, prefix, local,
                                 children);
                    break;
                case SymbolKind::GenerateBlockArray:
                    for (auto entry : member.as<GenerateBlockArraySymbol>().entries)
                        collectBlock(*entry, instance, prefix, local, children);
                    break;
                default:
                    break;
            }
        }
    }

    void collectBlock(const GenerateBlockSymbol& block, const InstanceSymbol& instance,
                      size_t prefix, Segments& local, Children& children) {
        if (!block.isUninstantiated) {
            collect(block, instance, addPrefix(prefix, block.getExternalName(), false), local,
                    children);
        }
    }

    void collectOutOfContext(const InstanceSymbol& instance, size_t prefix) {
        auto& module = instance.getDefinition().getSyntax()->as<ModuleDeclarationSyntax>();
        for (auto member : module.members) {
            auto declaration = member->as_if<OutOfContextNetDeclarationSyntax>();
            if (!declaration)
                continue;

            auto name = declaration->discipline;
            if (name.valueText().empty())
                continue;
            auto found = Lookup::unqualifiedAt(instance.body, name.valueText(), LookupLocation::max,
                                               name.range());
            auto discipline = found ? found->as_if<DisciplineSymbol>() : nullptr;
            if (found && !discipline)
                instance.body.addDiag(diag::NotADiscipline, name.range()) << name.valueText();
            if (!discipline)
                continue;

            for (auto declarator : declaration->declarators)
                outOfContext.push_back({declarator, discipline, &instance.body, prefix});
        }
    }

    // Applies out-of-context declarations, which take precedence over a net's own
    // declaration [3.10, F.2.1 step 3]. The name is tried downward from the
    // declaring instance, then from the top.
    void applyOutOfContextDeclarations() {
        if (outOfContext.empty())
            return;

        flat_hash_map<std::string, size_t> byPath;
        for (size_t i = 0; i < nodes.size(); i++)
            byPath.emplace(pathOf(nodes[i]), i);

        for (auto& declaration : outOfContext) {
            auto& nameSyntax = *declaration.syntax->name;
            if (nameSyntax.getLastToken().isMissing())
                continue;
            auto name = SyntaxPrinter().setIncludeTrivia(false).print(nameSyntax).str();
            if (name.empty())
                continue;
            auto it = byPath.find(fmt::format("{}.{}", prefixes[declaration.instancePrefix], name));
            if (it == byPath.end())
                it = byPath.find(name);
            if (it == byPath.end()) {
                declaration.scope->addDiag(diag::OutOfContextNetNotFound, nameSyntax.sourceRange())
                    << name;
                continue;
            }

            auto& node = nodes[it->second];
            auto& discipline = *declaration.discipline;

            // A real net has a discrete discipline [3.7], however it gets one.
            auto target = node.symbol->as_if<NetSymbol>();
            if (target && discipline.getDomain() == DisciplineDomain::Continuous &&
                (isWreal(*target) || isSynopsysWrealVariant(target->netType))) {
                declaration.scope->addDiag(diag::WrealContinuousDiscipline,
                                           nameSyntax.sourceRange())
                    << name;
                continue;
            }

            if (node.outOfContext) {
                declaration.scope->addDiag(diag::RedeclaredNetDiscipline, nameSyntax.sourceRange())
                    << name;
                continue;
            }
            if (node.discipline && !node.discipline->isCompatibleWith(discipline)) {
                declaration.scope->addDiag(diag::IncompatibleOutOfContextDiscipline,
                                           nameSyntax.sourceRange())
                    << name << node.discipline->name << discipline.name;
                continue;
            }

            node.discipline = &discipline;
            node.domain = discipline.getDomain().value_or(DisciplineDomain::Discrete);
            node.source = DisciplineSource::Declared;
            node.outOfContext = true;

            // A hierarchical nodeset wins over the net's own [3.6.3.2]. A net has
            // at most one, since a second declaration is an error above.
            auto net = node.symbol->as_if<NetSymbol>();
            if (auto initializer = declaration.syntax->initializer; initializer && net) {
                if (auto value = checkNodeset(*declaration.scope, *net, discipline,
                                              *initializer->expr)) {
                    node.nodeset = std::move(value);
                    node.nodesetPrefix = declaration.instancePrefix;
                    node.hierarchicalNodeset = true;
                    node.nodesetScope = declaration.scope;
                    node.nodesetRange = initializer->expr->sourceRange();
                }
            }
        }
    }

    // Whether the signal below a segment has a segment with a declared discipline,
    // continuous or discrete: discrete disciplines meeting on a signal are resolved
    // too, by resolveto statements [7.7.2]. Signals of SystemVerilog code, which
    // declare no disciplines, are not resolved.
    // Memoized: concatenations let several ports share a segment below them.
    bool reachesDeclaredDiscipline(size_t index) {
        if (reaches[index] == Reach::Unknown) {
            auto& node = nodes[index];
            reaches[index] = node.source == DisciplineSource::Declared ||
                                     std::ranges::any_of(node.children,
                                                         [&](size_t port) {
                                                             return reachesDeclaredDiscipline(
                                                                 ports[port].lower);
                                                         })
                                 ? Reach::Yes
                                 : Reach::No;
        }
        return reaches[index] == Reach::Yes;
    }

    // Only a net can be continuous: a variable is digital [3.6], and so is a
    // real net [3.7].
    static bool canBeContinuous(const Node& node) {
        auto net = node.symbol->as_if<NetSymbol>();
        return net && !isWreal(*net) && !getCollapsedWrealType(*net);
    }

    bool isUsedDigitally(const Node& node) {
        auto net = node.symbol->as_if<NetSymbol>();
        if (!net)
            return false;

        auto [uses, inserted] = digitalUses.try_emplace(node.body);
        if (inserted)
            node.body->visit(uses->second);
        return uses->second.nets.contains(net);
    }

    // Post-order traversal of a signal [F.2.1 step 4].
    void resolve(size_t index) {
        if (nodes[index].resolved)
            return;
        nodes[index].resolved = true;

        bool anyContinuousChild = false;
        for (auto port : nodes[index].children) {
            resolve(ports[port].lower);
            anyContinuousChild |= nodes[ports[port].lower].domain == DisciplineDomain::Continuous;
        }

        auto& node = nodes[index];
        if (node.source == DisciplineSource::Declared)
            return;

        // A net used by digital behavioral code is discrete, and so is one whose
        // children are all discrete; any other is continuous [F.2.1 4a].
        node.domain = anyContinuousChild && canBeContinuous(node) && !isUsedDigitally(node)
                          ? DisciplineDomain::Continuous
                          : DisciplineDomain::Discrete;

        SmallVector<const DisciplineSymbol*> candidates;
        for (auto port : node.children) {
            auto& child = nodes[ports[port].lower];
            if (child.discipline && child.domain == node.domain &&
                std::ranges::none_of(candidates, [&](auto d) {
                    return isSameDiscipline(*d, *child.discipline);
                })) {
                candidates.push_back(child.discipline);
            }
        }

        // Several candidates need a resolveto connect statement [7.4.1]. Without
        // one, continuous candidates must at least be compatible [7.4.3].
        if (candidates.size() > 1) {
            if (auto rule = findResolution(node, candidates)) {
                if (rule->result) {
                    node.discipline = rule->result;
                    node.source = DisciplineSource::Resolved;
                }
                else {
                    node.symbol->getParentScope()->addDiag(diag::ExcludedDisciplines,
                                                           node.symbol->location)
                        << pathOf(node) << candidates[0]->name << candidates[1]->name;
                }
                return;
            }
        }

        if (candidates.size() > 1 && node.domain == DisciplineDomain::Continuous) {
            for (auto other : std::span(candidates).subspan(1)) {
                if (!candidates[0]->isCompatibleWith(*other)) {
                    auto& symbol = *node.symbol;
                    symbol.getParentScope()->addDiag(diag::IncompatibleSignalDisciplines,
                                                     symbol.location)
                        << pathOf(node) << candidates[0]->name << other->name;
                    break;
                }
            }
        }

        if (candidates.size() == 1) {
            node.discipline = candidates[0];
            node.source = DisciplineSource::Resolved;
        }
        else if (candidates.empty()) {
            applyDefault(node);
        }
    }

    // The resolveto statement for a set of disciplines meeting on one segment:
    // one that lists exactly them, else one that lists them all [7.7.2.1]. If
    // several fit equally well, the first applies, with a warning.
    const ConnectResolutionRule* findResolution(const Node& node,
                                                std::span<const DisciplineSymbol* const> set) {
        auto covers = [&](const ConnectResolutionRule& rule) {
            return std::ranges::all_of(set, [&](auto d) {
                return std::ranges::any_of(rule.disciplines,
                                           [&](auto r) { return isSameDiscipline(*r, *d); });
            });
        };

        for (bool exact : {true, false}) {
            const ConnectResolutionRule* found = nullptr;
            for (auto rule : resolutionRules) {
                if (!covers(*rule) || (exact && rule->disciplines.size() != set.size()))
                    continue;
                if (found) {
                    node.symbol->getParentScope()->addDiag(diag::AmbiguousResolveTo,
                                                           node.symbol->location)
                        << pathOf(node);
                    break;
                }
                found = rule;
            }
            if (found)
                return found;
        }
        return nullptr;
    }

    // The connect statement whose connect module bridges a mixed port [7.8.1].
    // Data flows into the instance through an input port and out through an
    // output port; an inout port needs a bidirectional module, which can also
    // bridge a port of either other direction [7.6 Example 3] when no module of
    // that direction matches.
    const ConnectInsertionRule* selectConnectModule(const Port& port, const NetSegment& upper,
                                                    const NetSegment& lower) {
        using enum ArgumentDirection;
        auto direction = port.port->direction;
        auto& continuous = upper.domain == DisciplineDomain::Continuous ? upper : lower;
        auto& discrete = upper.domain == DisciplineDomain::Continuous ? lower : upper;
        if (!continuous.discipline || !discrete.discipline)
            return nullptr;

        // The direction the connect module's continuous port needs.
        ArgumentDirection wanted = InOut;
        if (direction == In)
            wanted = &continuous == &upper ? In : Out;
        else if (direction == Out)
            wanted = &continuous == &lower ? In : Out;

        // A connect statement matches when its port disciplines are those of the
        // two segments [7.6], as when one connect module bridges ddiscrete_1v2 and
        // another statement of it ddiscrete_1v8 [7.8.6]; failing that, compatible
        // ones. The port shall match one and only one statement [7.8.4].
        SmallVector<ArgumentDirection, 2> directions{wanted};
        if (wanted != InOut)
            directions.push_back(InOut);
        for (auto moduleDirection : directions) {
            for (bool exact : {true, false}) {
                auto matches = [exact](const DisciplineSymbol& rule, const DisciplineSymbol& net) {
                    return exact ? isSameDiscipline(rule, net) : rule.isCompatibleWith(net);
                };

                SmallVector<const ConnectInsertionRule*> candidates;
                for (auto rule : insertionRules) {
                    if (rule->module && rule->continuousPort->direction == moduleDirection &&
                        matches(*rule->continuousPort->discipline, *continuous.discipline) &&
                        matches(*rule->discretePort->discipline, *discrete.discipline)) {
                        candidates.push_back(rule);
                    }
                }

                // VCS also matches the wreal type of the port against the signal's,
                // besides the discipline (VCS UG Ch. 33).
                if (compilation.hasSynopsysAmsCompat() && candidates.size() > 1) {
                    auto net = discrete.symbol->as_if<NetSymbol>();
                    const bool wreal = net && isWreal(*net);
                    SmallVector<const ConnectInsertionRule*> sameType;
                    for (auto rule : candidates) {
                        if (rule->discretePort->wreal == wreal)
                            sameType.push_back(rule);
                    }
                    if (!sameType.empty())
                        candidates = std::move(sameType);
                }

                const ConnectInsertionRule* selected = nullptr;
                for (auto rule : candidates) {
                    if (!selected) {
                        selected = rule;
                        continue;
                    }

                    port.scope->addDiag(diag::AmbiguousConnectModule, port.connection->sourceRange)
                        << port.port->name << selected->module->name << rule->module->name;
                    break;
                }

                if (selected)
                    return selected;
            }
        }

        // It is an error to connect different domains without a connect statement
        // between their disciplines [3.11], also in a design with no connect rules
        // at all, which may rely on rules its tools provide; hence the warning
        // option, which is an error by default.
        port.scope->addDiag(diag::NoConnectModule, port.connection->sourceRange)
            << port.port->name << continuous.discipline->name << discrete.discipline->name;
        return nullptr;
    }

    // The top-down pass of the detailed algorithm [F.2.2 step 5]. Segments go in
    // an order where each comes after all its parents, which a concatenation can
    // make several. Below a continuous parent, a segment that no declaration made
    // discrete and that digital code doesn't use is continuous too (5a). A
    // segment still without a discipline takes the disciplines of its parents of
    // its domain, resolved like those of children (5b), or else the default.
    void resolveDown() {
        std::vector<SmallVector<size_t, 2>> parents(nodes.size());
        std::vector<size_t> pending(nodes.size(), 0);
        for (auto& port : ports) {
            if (nodes[port.upper].resolved && nodes[port.lower].resolved) {
                parents[port.lower].push_back(port.upper);
                pending[port.lower]++;
            }
        }

        std::vector<size_t> order;
        for (size_t i = 0; i < nodes.size(); i++) {
            if (nodes[i].resolved && pending[i] == 0)
                order.push_back(i);
        }
        for (size_t next = 0; next < order.size(); next++) {
            for (auto port : nodes[order[next]].children) {
                auto lower = ports[port].lower;
                if (nodes[lower].resolved && --pending[lower] == 0)
                    order.push_back(lower);
            }
        }

        for (auto index : order) {
            if (parents[index].empty())
                continue;

            auto& node = nodes[index];
            const bool undecided = node.source != DisciplineSource::Declared &&
                                   (!node.discipline || node.domain == DisciplineDomain::Discrete);
            if (!undecided)
                continue;

            const bool continuousParent = std::ranges::any_of(parents[index], [&](size_t p) {
                return nodes[p].domain == DisciplineDomain::Continuous;
            });
            if (continuousParent && canBeContinuous(node) && !isUsedDigitally(node)) {
                node.domain = DisciplineDomain::Continuous;
                node.discipline = nullptr;
            }
            if (node.discipline)
                continue;

            SmallVector<const DisciplineSymbol*> candidates;
            for (auto p : parents[index]) {
                auto& parent = nodes[p];
                if (parent.discipline && parent.domain == node.domain &&
                    std::ranges::none_of(candidates, [&](auto d) {
                        return isSameDiscipline(*d, *parent.discipline);
                    })) {
                    candidates.push_back(parent.discipline);
                }
            }

            // Several disciplines resolve only through a resolveto statement;
            // otherwise the discipline is unknown [F.2.2 step 5b].
            if (candidates.size() > 1) {
                node.source = DisciplineSource::Unknown;
                if (auto rule = findResolution(node, candidates)) {
                    if (rule->result) {
                        node.discipline = rule->result;
                        node.source = DisciplineSource::Resolved;
                    }
                    else {
                        node.symbol->getParentScope()->addDiag(diag::ExcludedDisciplines,
                                                               node.symbol->location)
                            << pathOf(node) << candidates[0]->name << candidates[1]->name;
                    }
                }
            }
            else if (candidates.size() == 1) {
                node.discipline = candidates[0];
                node.source = DisciplineSource::Resolved;
            }
            else if (node.domain == DisciplineDomain::Continuous) {
                node.source = DisciplineSource::Unknown;
            }
            else {
                applyDefault(node);
            }
        }
    }

    // Applies `default_discipline to a segment whose children give it none [10.2],
    // or else the discrete discipline of --ams-discipline [3.8].
    void applyDefault(Node& node) {
        const DisciplineSymbol* discipline = nullptr;
        if (auto it = defaults.atModule.find(node.body->getDefinition().getSyntax());
            it != defaults.atModule.end()) {
            auto& inForce = defaultsAt(it->second, node.symbol->location);
            auto name = inForce.find(qualifierOf(*node.symbol));
            if (name == inForce.end())
                name = inForce.find(""sv);
            if (name != inForce.end() && !name->second.empty()) {
                auto found = compilation.getVamsState().findGlobal(name->second);
                discipline = found ? found->as_if<DisciplineSymbol>() : nullptr;
            }
        }
        if (!discipline && node.domain == DisciplineDomain::Discrete)
            discipline = globalDefault;

        if (discipline &&
            discipline->getDomain().value_or(DisciplineDomain::Discrete) == node.domain) {
            node.discipline = discipline;
            node.source = DisciplineSource::Default;
        }
    }

    // The defaults in force at a declaration: those of the last change before it.
    const DefaultDisciplines& defaultsAt(const std::vector<DefaultsFrom>& changes,
                                         SourceLocation location) const {
        auto sm = compilation.getSourceManager();
        const DefaultDisciplines* result = &changes.front().inForce;
        for (auto& change : changes | std::views::drop(1)) {
            bool before;
            if (change.location.buffer() == location.buffer())
                before = change.location.offset() <= location.offset();
            else
                before = sm &&
                         sm->isBeforeInCompilationUnit(change.location, location).value_or(false);
            if (!before)
                break;
            result = &change.inForce;
        }
        return *result;
    }

    // The number of instances in a prefix's path.
    size_t findNode(std::vector<size_t>& parents, size_t i) const {
        while (parents[i] != i)
            i = parents[i] = parents[parents[i]];
        return i;
    }

    // The nets that ports join in the continuous domain form one node, whose
    // nodeset comes from a hierarchical declaration before a net's own, and
    // from the highest such declaration. Conflicting values that remain are a
    // race [3.6.3.2]. Only ports that connect a whole net join nodes here, since
    // a select or a concatenation joins parts of nets; and since buses are joined
    // bit by bit, only scalar nodesets are compared.
    void checkNodesetRaces() {
        auto isContinuous = [&](size_t i) {
            return nodes[i].resolved && nodes[i].domain == DisciplineDomain::Continuous;
        };

        std::vector<size_t> parents(nodes.size());
        std::iota(parents.begin(), parents.end(), size_t(0));
        for (auto& port : ports) {
            if (port.wholeNet && isContinuous(port.upper) && isContinuous(port.lower))
                parents[findNode(parents, port.lower)] = findNode(parents, port.upper);
        }

        flat_hash_map<size_t, std::vector<size_t>> byNode;
        for (size_t i = 0; i < nodes.size(); i++) {
            if (isContinuous(i) && nodes[i].nodeset.isReal())
                byNode[findNode(parents, i)].push_back(i);
        }

        for (auto& [root, members] : byNode) {
            if (members.size() < 2)
                continue;

            auto rank = [&](size_t i) {
                auto& node = nodes[i];
                if (node.hierarchicalNodeset)
                    return std::pair{0, levels[node.nodesetPrefix]};
                return std::pair{1, size_t(0)};
            };
            auto best = rank(*std::ranges::min_element(members, {}, rank));

            const Node* first = nullptr;
            for (auto i : members) {
                if (rank(i) != best)
                    continue;
                auto& node = nodes[i];
                if (!first) {
                    first = &node;
                }
                else if (node.nodeset.real() != first->nodeset.real()) {
                    auto& diag = node.nodesetScope->addDiag(diag::VamsNodesetRace,
                                                            node.nodesetRange);
                    diag << node.nodeset.real() << pathOf(node) << first->nodeset.real()
                         << pathOf(*first);
                    diag.addNote(diag::NoteDeclarationHere, first->nodesetRange);
                    break;
                }
            }
        }
    }

    std::string pathOf(const Node& node) const {
        return fmt::format("{}.{}", prefixes[node.prefix], node.symbol->name);
    }

    // Checks a port of a resolved signal; returns whether it crosses domains.
    bool check(const Port& port, std::span<const NetSegment> segments,
               std::span<const size_t> renumbered) const {
        if (renumbered[port.upper] == SIZE_MAX)
            return false;

        auto& upper = segments[renumbered[port.upper]];
        auto& lower = segments[renumbered[port.lower]];
        auto range = port.connection->sourceRange;
        if (upper.domain != lower.domain) {
            if (isBridgedBySimulator(upper, lower))
                return true;

            // An unknown discipline is legal only away from mixed ports [F.2.1 4b].
            for (auto segment : {&upper, &lower}) {
                if (!segment->discipline) {
                    port.scope->addDiag(diag::UnresolvedMixedSignal, range)
                        << (segment->domain == DisciplineDomain::Continuous ? "continuous"sv
                                                                            : "discrete"sv)
                        << segment->path;
                }
            }
            return true;
        }

        // Continuous ports connect compatible disciplines [7.4.3]; discrete ones
        // follow the 1364 rules, on which disciplines have no bearing.
        if (upper.domain == DisciplineDomain::Continuous && upper.discipline && lower.discipline &&
            !upper.discipline->isCompatibleWith(*lower.discipline)) {
            port.scope->addDiag(diag::IncompatiblePortDisciplines, range)
                << port.port->name << upper.discipline->name << lower.discipline->name;
        }
        return false;
    }
};

} // namespace

DisciplineResolution::DisciplineResolution(Compilation& compilation, ResolutionMode mode) :
    mode(mode) {
    Resolver(compilation, mode).run(segments, insertions);

    // Built last: the views point into the segments' own path strings.
    for (size_t i = 0; i < segments.size(); i++) {
        pathIndex.emplace(segments[i].path, i);
        if (segments[i].domain == DisciplineDomain::Continuous)
            continuousSymbols.insert(segments[i].symbol);
    }
}

const NetSegment* DisciplineResolution::findSegment(std::string_view path) const {
    auto it = pathIndex.find(path);
    return it == pathIndex.end() ? nullptr : &segments[it->second];
}

namespace {

// JSON has no infinity or NaN, so those are written as strings.
void writeNodeset(JsonWriter& writer, const ConstantValue& value) {
    if (value.isReal()) {
        auto number = double(value.real());
        if (std::isnan(number))
            writer.writeValue("nan"sv);
        else if (std::isinf(number))
            writer.writeValue(number > 0 ? "inf"sv : "-inf"sv);
        else
            writer.writeValue(number);
    }
    else if (value.isInteger())
        writer.writeValue(value.integer().as<int64_t>().value_or(0));
    else
        writer.writeNull();
}

// The connectrules declaration that holds a connect statement.
std::string_view rulesName(const ConnectInsertionRule& rule) {
    for (auto node = rule.syntax->parent; node; node = node->parent) {
        if (auto rules = node->as_if<ConnectRulesDeclarationSyntax>())
            return rules->name.valueText();
    }
    return {};
}

} // namespace

void serializeResolution(Compilation& compilation, JsonWriter& writer) {
    auto& resolution = compilation.getVamsState().getResolution(compilation);
    auto segments = resolution.getSegments();

    writer.startObject();
    writer.writeProperty("resolution");
    writer.writeValue(toString(resolution.getMode()));

    // A purely discrete signal needs no connect module, and a large digital
    // design has many, so only mixed signals are written.
    writer.writeProperty("segments");
    writer.startArray();
    for (auto& segment : segments) {
        if (!segment.continuousSignal)
            continue;

        writer.startObject();
        writer.writeProperty("path");
        writer.writeValue(segment.path);
        writer.writeProperty("discipline");
        if (segment.discipline)
            writer.writeValue(segment.discipline->name);
        else
            writer.writeNull();
        writer.writeProperty("domain");
        writer.writeValue(toString(segment.domain));
        writer.writeProperty("source");
        writer.writeValue(toString(segment.source));

        if (segment.nodeset) {
            writer.writeProperty("nodeset");
            if (segment.nodeset.isUnpacked()) {
                writer.startArray();
                for (auto& element : segment.nodeset.elements())
                    writeNodeset(writer, element);
                writer.endArray();
            }
            else {
                writeNodeset(writer, segment.nodeset);
            }
            writer.writeProperty("nodesetFrom");
            writer.writeValue(segment.nodesetFrom);
            writer.writeProperty("hierarchicalNodeset");
            writer.writeValue(segment.hierarchicalNodeset);
        }
        writer.endObject();
    }
    writer.endArray();

    writer.writeProperty("connectModules");
    writer.startArray();
    for (auto& insertion : resolution.getInsertions()) {
        writer.startObject();
        writer.writeProperty("instance");
        writer.writeValue(insertion.instancePath);
        writer.writeProperty("port");
        writer.writeValue(insertion.port->name);
        writer.writeProperty("upper");
        writer.writeValue(segments[insertion.upper].path);
        writer.writeProperty("lower");
        writer.writeValue(segments[insertion.lower].path);

        writer.writeProperty("module");
        auto rule = insertion.rule;
        if (rule && rule->module)
            writer.writeValue(rule->module->name);
        else
            writer.writeNull();
        if (rule) {
            writer.writeProperty("connectRules");
            writer.writeValue(rulesName(*rule));
            auto mode = rule->syntax->mode.valueText();
            writer.writeProperty("mode");
            writer.writeValue(mode.empty() ? "merged"sv : mode);
        }
        writer.writeProperty("simulatorDefault");
        writer.writeValue(insertion.simulatorDefault);
        writer.endObject();
    }
    writer.endArray();
    writer.endObject();
}

} // namespace vams

} // namespace slang::ast
