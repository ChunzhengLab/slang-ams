//------------------------------------------------------------------------------
// VamsLint.cpp
// Lint checks of a Verilog-AMS design that need the whole elaborated hierarchy
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/AssertionExpr.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/expressions/SelectExpressions.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/util/FlatMap.h"

namespace slang::ast::vams {

namespace {

// The base of a select of a net.
const Expression& selectBase(const Expression& expr) {
    auto e = &expr.unwrapImplicitConversions();
    while (true) {
        if (auto select = e->as_if<ElementSelectExpression>())
            e = &select->value();
        else if (auto range = e->as_if<RangeSelectExpression>())
            e = &range->value();
        else
            return *e;
    }
}

// The net that an expression names, possibly through a select or a
// hierarchical name.
const Symbol* netOf(const Expression& expr) {
    auto& base = selectBase(expr);
    if (auto named = base.as_if<NamedValueExpression>())
        return &named->symbol;
    if (auto hier = base.as_if<HierarchicalValueExpression>())
        return &hier->symbol;

    // As in the arguments of $analog_node_alias.
    if (auto arbitrary = base.as_if<ArbitrarySymbolExpression>();
        arbitrary && arbitrary->symbol->kind == SymbolKind::Net) {
        return arbitrary->symbol;
    }
    return nullptr;
}

// The nets that a branch access reaches: the terminals of a named branch, the
// net inside a port branch, or the nets it names [5.4]. A branch reached by a
// hierarchical name has the terminals of the instance it names.
void accessNets(const BranchAccessExpression& access, SmallVectorBase<const Symbol*>& nets) {
    if (access.operands.empty())
        return;

    if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>()) {
        auto& symbol = *arbitrary->symbol;
        if (auto branch = symbol.as_if<BranchSymbol>()) {
            for (auto terminal : branch->getTerminals()) {
                if (auto net = netOf(*terminal))
                    nets.push_back(net);
            }
        }
        else if (auto port = symbol.as_if<PortSymbol>()) {
            if (port->internalSymbol)
                nets.push_back(port->internalSymbol);
        }
        else if (symbol.kind == SymbolKind::Net) {
            // A port branch through an alias of a port, like I(<pa[0]>).
            nets.push_back(&symbol);
        }
        return;
    }

    for (auto operand : access.operands) {
        if (auto net = netOf(*operand))
            nets.push_back(net);
    }
}

// A branch terminal reduced to the net and the constant selects of it, so that
// a[0] and a[P] with P = 0 compare equal.
struct TerminalKey {
    const Symbol* net;
    SmallVector<ConstantValue, 2> selects;

    bool operator==(const TerminalKey&) const = default;
};

std::optional<TerminalKey> terminalKey(const Expression& expr, const Scope& scope) {
    auto net = netOf(expr);
    if (!net)
        return std::nullopt;

    TerminalKey key{net, {}};
    ASTContext context(scope, LookupLocation::max);
    auto evaluate = [&](const Expression& e) {
        auto value = context.tryEval(e);
        key.selects.push_back(value);
        return bool(value);
    };

    for (auto e = &expr.unwrapImplicitConversions(); &selectBase(*e) != e;) {
        if (auto select = e->as_if<ElementSelectExpression>()) {
            if (!evaluate(select->selector()))
                return std::nullopt;
            e = &select->value().unwrapImplicitConversions();
        }
        else if (auto range = e->as_if<RangeSelectExpression>()) {
            key.selects.emplace_back(SVInt(32, uint64_t(range->getSelectionKind()), false));
            if (!evaluate(range->left()) || !evaluate(range->right()))
                return std::nullopt;
            e = &range->value().unwrapImplicitConversions();
        }
        else {
            return std::nullopt;
        }
    }
    return key;
}

// Whether the two terminals of a branch are the same net, or the same part of
// one, so that its potential is always zero. A hierarchical name that reaches
// a net of the same instance is the same net: slang doesn't share the body of
// an instance whose code has upward names.
bool isSelfBranch(std::span<const Expression* const> terminals, const Scope& scope) {
    if (terminals.size() != 2 || !netOf(*terminals[0]))
        return false;
    if (terminals[0]->isEquivalentTo(*terminals[1]))
        return true;

    auto first = terminalKey(*terminals[0], scope);
    return first && first == terminalKey(*terminals[1], scope);
}

bool hasUnusedAttribute(const Compilation& compilation, const Symbol& symbol) {
    return std::ranges::any_of(compilation.getAttributes(symbol), [](auto attr) {
        return attr->name == "unused"sv || attr->name == "maybe_unused"sv;
    });
}

// A net or branch as the code of one body names it: by its path below the
// instance of the body, so that it stands for the same net in every instance
// that shares the body, or by its full path if it lies outside that instance.
struct PathRef {
    std::string path;
    bool relative;
};

// What the code of one instance body says about nets and branches. Instances
// that slang deduplicates share a body, so the facts are expanded for each
// place in the hierarchy where the body appears.
struct BodyFacts {
    // The path of the instance whose body this is, which the paths of its
    // members start with.
    std::string ownerPath;

    // Nets whose potential the code determines: a contribution to a branch they
    // terminate, a flow probe of one, or a connection to a port of an instance.
    std::vector<PathRef> fed;

    // Pairs of nodes that $analog_node_alias or $analog_port_alias join [9.20].
    std::vector<std::pair<PathRef, PathRef>> aliases;

    // Named branches that the code accesses.
    std::vector<PathRef> accessed;

    // Continuous nets in the analog system, that is, terminals of branches the
    // code declares or accesses, that are neither ports nor ground. A net that
    // the code reaches by a hierarchical name is one only in that instance.
    std::vector<std::pair<PathRef, const NetSymbol*>> candidates;
    flat_hash_set<const NetSymbol*> notedCandidates;

    // The named branches of this body, and the instances in it.
    std::vector<const BranchSymbol*> branches;
    std::vector<const InstanceSymbol*> children;
};

class LintVisitor
    : public ASTVisitor<LintVisitor,
                        VisitFlags::Statements | VisitFlags::Expressions | VisitFlags::Canonical> {
public:
    flat_hash_map<const InstanceBodySymbol*, std::unique_ptr<BodyFacts>> bodies;
    std::vector<const InstanceSymbol*> tops;

    explicit LintVisitor(const Compilation& compilation) : compilation(compilation) {}

    BodyFacts& factsOf(const InstanceBodySymbol& body) {
        auto& facts = bodies[&body];
        if (!facts) {
            facts = std::make_unique<BodyFacts>();
            if (body.parentInstance)
                facts->ownerPath = body.parentInstance->getHierarchicalPath();
        }
        return *facts;
    }

    // The code of a body is the same for every instance that shares it, so a
    // shared body is visited once.
    void handle(const InstanceSymbol& instance) {
        if (current)
            current->children.push_back(&instance);
        else
            tops.push_back(&instance);

        noteConnections(instance.getPortConnections(), [](const PortConnection* connection) {
            return connection->getExpression();
        });
        instance.visitExprs(*this);

        auto& body = instance.getCanonicalBody() ? *instance.getCanonicalBody() : instance.body;
        if (!visitedBodies.insert(&body).second)
            return;

        auto savedFacts = std::exchange(current, &factsOf(body));
        auto savedScope = std::exchange(currentScope, &body);
        body.visit(*this);
        current = savedFacts;
        currentScope = savedScope;
    }

    void handle(const PrimitiveInstanceSymbol& instance) {
        noteConnections(instance.getPortConnections(), [](const Expression* e) { return e; });
        instance.visitExprs(*this);
    }

    // An instance of an unknown module, such as a SPICE subcircuit.
    void handle(const UninstantiatedDefSymbol& instance) {
        auto expression = [](const AssertionExpr* connection) -> const Expression* {
            auto simple = connection ? connection->as_if<SimpleAssertionExpr>() : nullptr;
            return simple ? &simple->expr : nullptr;
        };
        noteConnections(instance.getPortConnections(), expression);
        for (auto connection : instance.getPortConnections()) {
            if (auto e = expression(connection))
                e->visit(*this);
        }
    }

    void handle(const GenerateBlockSymbol& block) {
        if (block.isUninstantiated)
            return;
        auto saved = std::exchange(currentScope, &block);
        visitDefault(block);
        currentScope = saved;
    }

    void handle(const SubroutineSymbol& subroutine) {
        auto saved = std::exchange(currentScope, &subroutine);
        visitDefault(subroutine);
        currentScope = saved;
    }

    void handle(const BranchSymbol& branch) {
        if (current && !branch.name.empty() && !hasUnusedAttribute(compilation, branch))
            current->branches.push_back(&branch);

        auto terminals = branch.getTerminals();
        for (auto terminal : terminals) {
            if (auto net = netOf(*terminal))
                noteCandidate(*net);
        }
        if (isSelfBranch(terminals, *branch.getParentScope())) {
            branch.getParentScope()->addDiag(diag::VamsSelfBranch, branch.location)
                << terminals[0]->getSymbolReference()->name;
        }
        visitDefault(branch);
    }

    // A contribution determines the nets of its target branch, also an
    // indirect one, whose equation only probes the branches in it [5.6.7].
    void handle(const ContributionStatement& contribution) {
        SmallVector<const Symbol*> nets;
        accessNets(contribution.target, nets);
        for (auto net : nets)
            noteFed(*net);

        auto saved = std::exchange(inTarget, &contribution.target);
        contribution.target.visit(*this);
        inTarget = saved;
        if (contribution.equation)
            contribution.equation->visit(*this);
        contribution.value.visit(*this);
    }

    void handle(const BranchAccessExpression& access) {
        SmallVector<const Symbol*> nets;
        accessNets(access, nets);
        for (auto net : nets)
            noteCandidate(*net);

        // A flow probe makes its branch a short, so its potential is zero
        // [5.4.2.1].
        if (&access != inTarget && access.quantity == PotentialOrFlow::Flow) {
            for (auto net : nets)
                noteFed(*net);
        }

        if (!access.operands.empty()) {
            // A named branch, a port branch, or a port branch through an alias.
            if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>()) {
                if (arbitrary->symbol->kind == SymbolKind::Branch && current)
                    current->accessed.push_back(pathRef(*arbitrary->symbol));
            }
            else if (currentScope && isSelfBranch(access.operands, *currentScope)) {
                currentScope->addDiag(diag::VamsSelfBranch, access.sourceRange)
                    << access.operands[0]->getSymbolReference()->name;
            }
        }
        visitDefault(access);
    }

    void handle(const CallExpression& call) {
        if (auto target = findAliasTarget(call); target.net && current) {
            if (auto source = netOf(*call.arguments()[0]))
                current->aliases.emplace_back(pathRef(*source), pathRef(*target.net));
        }
        visitDefault(call);
    }

private:
    const Compilation& compilation;
    flat_hash_set<const InstanceBodySymbol*> visitedBodies;
    BodyFacts* current = nullptr;
    const Scope* currentScope = nullptr;
    const BranchAccessExpression* inTarget = nullptr;

    PathRef pathRef(const Symbol& symbol) const {
        auto path = symbol.getHierarchicalPath();
        auto& owner = current->ownerPath;
        if (path.size() > owner.size() && path.starts_with(owner) && path[owner.size()] == '.')
            return {path.substr(owner.size()), true};
        return {std::move(path), false};
    }

    void noteFed(const Symbol& net) {
        if (current)
            current->fed.push_back(pathRef(net));
    }

    void noteCandidate(const Symbol& symbol) {
        auto net = symbol.as_if<NetSymbol>();
        if (!current || !net || net->name.empty() || net->isImplicit || net->isGround ||
            net->getFirstPortBackref() || getNetDomain(*net) != DisciplineDomain::Continuous ||
            !current->notedCandidates.insert(net).second) {
            return;
        }
        current->candidates.emplace_back(pathRef(*net), net);
    }

    // The nets a port connection joins to the port: a net, a select of one,
    // each operand of a concatenation, or the target of an output port, but not
    // the nets of an expression that only reads them.
    void noteConnected(const Expression& expr) {
        auto& e = expr.unwrapImplicitConversions();
        if (auto assign = e.as_if<AssignmentExpression>(); assign && assign->isLValueArg()) {
            noteConnected(assign->left());
        }
        else if (auto concat = e.as_if<ConcatenationExpression>()) {
            for (auto operand : concat->operands())
                noteConnected(*operand);
        }
        else if (auto net = netOf(e)) {
            noteFed(*net);
        }
    }

    template<typename TConnections, typename TExpr>
    void noteConnections(const TConnections& connections, TExpr&& getExpr) {
        for (auto connection : connections) {
            if (auto e = getExpr(connection))
                noteConnected(*e);
        }
    }
};

// Every place in the hierarchy where a body appears, by the path of its
// instance: a shared body appears once for each instance that shares it, and
// so do the bodies below it.
void expandHierarchy(LintVisitor& visitor, const InstanceSymbol& instance, std::string path,
                     std::vector<std::pair<std::string, const BodyFacts*>>& places) {
    auto& body = instance.getCanonicalBody() ? *instance.getCanonicalBody() : instance.body;
    auto it = visitor.bodies.find(&body);
    if (it == visitor.bodies.end())
        return;

    auto& facts = *it->second;
    for (auto child : facts.children) {
        auto childPath = child->getHierarchicalPath();
        if (childPath.starts_with(facts.ownerPath))
            expandHierarchy(visitor, *child, path + childPath.substr(facts.ownerPath.size()),
                            places);
    }
    places.emplace_back(std::move(path), &facts);
}

// The module definitions whose code has errors so far: semantic errors in
// their instance bodies, or parse errors in the files that declare them.
struct ErrorScopes {
    flat_hash_set<const DefinitionSymbol*> definitions;
    flat_hash_set<const syntax::SyntaxTree*> trees;

    // An error outside any module, as in a discipline or connect rules, which
    // may affect every module.
    bool unattributed = false;

    explicit ErrorScopes(const Compilation& compilation) {
        compilation.getIssuedDiagnostics().visit([&](const Diagnostic& diag) {
            if (!diag.isError())
                return;

            auto scope = diag.symbol->isScope() ? &diag.symbol->as<Scope>()
                                                : diag.symbol->getParentScope();
            auto body = scope ? scope->getContainingInstance() : nullptr;
            if (body)
                definitions.insert(&body->getDefinition());
            else
                unattributed = true;
        });

        for (auto& tree : compilation.getSyntaxTrees()) {
            if (std::ranges::any_of(tree->diagnostics(),
                                    [](const Diagnostic& d) { return d.isError(); })) {
                trees.insert(tree.get());
            }
        }
    }

    bool isClean(const Symbol& symbol) const {
        auto body = symbol.getParentScope()->getContainingInstance();
        if (!body)
            return false;
        auto& definition = body->getDefinition();
        return !definitions.contains(&definition) && !trees.contains(definition.syntaxTree);
    }
};

} // namespace

void lintDesign(Compilation& compilation) {
    if (!hasVamsSource(compilation))
        return;

    LintVisitor visitor(compilation);
    for (auto instance : compilation.getRoot().topInstances)
        instance->visit(visitor);

    // The remaining checks need every use of a net or a branch, which code with
    // errors may have lost, so they skip the modules with errors.
    ErrorScopes errors(compilation);
    if (errors.unattributed)
        return;

    std::vector<std::pair<std::string, const BodyFacts*>> places;
    for (auto top : visitor.tops)
        expandHierarchy(visitor, *top, top->getHierarchicalPath(), places);

    // The facts of each body at each of its places, by full path.
    flat_hash_set<std::string> fed, accessed;
    std::vector<std::pair<std::string, std::string>> aliases;
    for (auto& [path, facts] : places) {
        auto full = [&](const PathRef& ref) { return ref.relative ? path + ref.path : ref.path; };
        for (auto& ref : facts->fed)
            fed.insert(full(ref));
        for (auto& ref : facts->accessed)
            accessed.insert(full(ref));
        for (auto& [source, target] : facts->aliases)
            aliases.emplace_back(full(source), full(target));
    }

    // An alias is the node it names, so one side determining the node
    // determines the other [9.20].
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [source, target] : aliases) {
            if (fed.contains(source) != fed.contains(target)) {
                fed.insert(source);
                fed.insert(target);
                changed = true;
            }
        }
    }

    // A continuous net that nothing above reaches has no equation for its
    // potential, which the analog solver cannot determine. A named branch that
    // no place accesses is unused.
    flat_hash_set<const Symbol*> reported, used;
    for (auto& [path, facts] : places) {
        auto below = [&](const Symbol& symbol) {
            return path + symbol.getHierarchicalPath().substr(facts->ownerPath.size());
        };
        for (auto& [ref, net] : facts->candidates) {
            auto full = ref.relative ? path + ref.path : ref.path;
            if (!fed.contains(full) && errors.isClean(*net) && reported.insert(net).second)
                net->getParentScope()->addDiag(diag::VamsFloatingNode, net->location) << net->name;
        }
        for (auto branch : facts->branches) {
            if (accessed.contains(below(*branch)))
                used.insert(branch);
        }
    }

    for (auto& [_, facts] : visitor.bodies) {
        for (auto branch : facts->branches) {
            if (!used.contains(branch) && errors.isClean(*branch))
                branch->getParentScope()->addDiag(diag::VamsUnusedBranch, branch->location)
                    << branch->name;
        }
    }
}

} // namespace slang::ast::vams
