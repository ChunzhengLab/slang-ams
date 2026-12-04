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

// A net as seen from some code: the instance a hierarchical name reaches it
// through, or nullptr for every instance of the body that declares it.
using NetRef = std::pair<const InstanceSymbol*, const Symbol*>;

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

// The net that an expression names, possibly through a select, and the
// instance its hierarchical name goes through.
std::optional<NetRef> netRef(const Expression& expr) {
    auto& base = selectBase(expr);
    if (auto named = base.as_if<NamedValueExpression>())
        return NetRef{nullptr, &named->symbol};

    auto throughPath = [](const HierarchicalReference& ref, const Symbol& symbol) {
        for (auto& element : std::views::reverse(ref.path)) {
            if (auto instance = element.symbol->as_if<InstanceSymbol>())
                return NetRef{instance, &symbol};
        }
        return NetRef{nullptr, &symbol};
    };
    if (auto hier = base.as_if<HierarchicalValueExpression>())
        return throughPath(hier->ref, hier->symbol);

    // As in the arguments of $analog_node_alias.
    if (auto arbitrary = base.as_if<ArbitrarySymbolExpression>();
        arbitrary && arbitrary->symbol->kind == SymbolKind::Net) {
        return throughPath(arbitrary->hierRef, *arbitrary->symbol);
    }
    return std::nullopt;
}

// The nets that a branch access reaches: the terminals of a named branch, the
// net inside a port branch, or the nets it names [5.4].
void accessNets(const BranchAccessExpression& access, SmallVectorBase<NetRef>& nets) {
    if (access.operands.empty())
        return;

    if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>()) {
        auto& symbol = *arbitrary->symbol;
        if (auto branch = symbol.as_if<BranchSymbol>()) {
            for (auto terminal : branch->getTerminals()) {
                if (auto ref = netRef(*terminal))
                    nets.push_back(*ref);
            }
        }
        else if (auto port = symbol.as_if<PortSymbol>()) {
            if (port->internalSymbol)
                nets.emplace_back(nullptr, port->internalSymbol);
        }
        return;
    }

    for (auto operand : access.operands) {
        if (auto ref = netRef(*operand))
            nets.push_back(*ref);
    }
}

// A branch terminal reduced to the net and the constant selects of it, so that
// a[0] and a[P] with P = 0 compare equal.
struct TerminalKey {
    NetRef net;
    SmallVector<ConstantValue, 2> selects;

    bool operator==(const TerminalKey&) const = default;
};

std::optional<TerminalKey> terminalKey(const Expression& expr, const Scope& scope,
                                       const InstanceSymbol* current) {
    auto ref = netRef(expr);
    if (!ref)
        return std::nullopt;

    // A hierarchical name through the instance the code is in names its own net.
    if (ref->first == current)
        ref->first = nullptr;

    TerminalKey key{*ref, {}};
    ASTContext context(scope, LookupLocation::max);
    auto evaluate = [&](const Expression& e) {
        auto value = context.tryEval(e);
        key.selects.push_back(value);
        return bool(value);
    };

    for (auto e = &expr.unwrapImplicitConversions();
         e->kind != ExpressionKind::NamedValue && e->kind != ExpressionKind::HierarchicalValue;) {
        if (auto select = e->as_if<ElementSelectExpression>()) {
            if (!evaluate(select->selector()))
                return std::nullopt;
            e = &select->value();
        }
        else if (auto range = e->as_if<RangeSelectExpression>()) {
            key.selects.emplace_back(SVInt(32, uint64_t(range->getSelectionKind()), false));
            if (!evaluate(range->left()) || !evaluate(range->right()))
                return std::nullopt;
            e = &range->value();
        }
        else {
            e = &e->unwrapImplicitConversions();
        }
    }
    return key;
}

// Whether the two terminals of a branch are the same net, or the same part of
// one, so that its potential is always zero.
bool isSelfBranch(std::span<const Expression* const> terminals, const Scope& scope,
                  const InstanceSymbol* current) {
    if (terminals.size() != 2 || !terminals[0]->getSymbolReference())
        return false;
    if (terminals[0]->isEquivalentTo(*terminals[1]))
        return true;

    auto first = terminalKey(*terminals[0], scope, current);
    return first && first == terminalKey(*terminals[1], scope, current);
}

bool hasUnusedAttribute(const Compilation& compilation, const Symbol& symbol) {
    return std::ranges::any_of(compilation.getAttributes(symbol), [](auto attr) {
        return attr->name == "unused"sv || attr->name == "maybe_unused"sv;
    });
}

class LintVisitor
    : public ASTVisitor<LintVisitor,
                        VisitFlags::Statements | VisitFlags::Expressions | VisitFlags::Canonical> {
public:
    // Nets whose potential something determines: a contribution to a branch
    // they terminate, a flow probe of one, a connection to a port of an
    // instance, or an alias of another node. Code in a body determines a net
    // for every instance of it; a hierarchical name, only for the instance it
    // goes through.
    flat_hash_set<NetRef> fed;

    // Pairs of nodes that $analog_node_alias or $analog_port_alias join [9.20].
    std::vector<std::pair<NetRef, NetRef>> aliases;

    // Continuous nets in the analog system, that is, terminals of branches,
    // that are neither ports nor ground, by the body that declares them.
    flat_hash_map<const InstanceBodySymbol*, std::vector<const NetSymbol*>> candidates;

    // Every instance with its body, shared bodies included.
    std::vector<std::pair<const InstanceSymbol*, const InstanceBodySymbol*>> instances;

    std::vector<const BranchSymbol*> branches;
    flat_hash_set<const Symbol*> accessedBranches;

    explicit LintVisitor(const Compilation& compilation) : compilation(compilation) {}

    // The checks of a body's own code are the same for every instance of it,
    // so a shared body is visited once; the instances are all recorded.
    void handle(const InstanceSymbol& instance) {
        noteConnections(instance.getPortConnections(), [](const PortConnection* connection) {
            return connection->getExpression();
        });
        instance.visitExprs(*this);

        auto& body = instance.getCanonicalBody() ? *instance.getCanonicalBody() : instance.body;
        instances.emplace_back(&instance, &body);
        if (!visitedBodies.insert(&body).second)
            return;

        auto savedScope = std::exchange(currentScope, &body);
        auto savedInstance = std::exchange(currentInstance, &instance);
        body.visit(*this);
        currentScope = savedScope;
        currentInstance = savedInstance;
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
        if (!branch.name.empty() && !hasUnusedAttribute(compilation, branch))
            branches.push_back(&branch);

        auto terminals = branch.getTerminals();
        for (auto terminal : terminals) {
            if (auto ref = netRef(*terminal))
                noteCandidate(ref->second);
        }
        if (isSelfBranch(terminals, *branch.getParentScope(), currentInstance)) {
            branch.getParentScope()->addDiag(diag::VamsSelfBranch, branch.location)
                << terminals[0]->getSymbolReference()->name;
        }
        visitDefault(branch);
    }

    // A contribution determines the nets of its target branch, also an
    // indirect one, whose equation only probes the branches in it [5.6.7].
    void handle(const ContributionStatement& contribution) {
        SmallVector<NetRef> nets;
        accessNets(contribution.target, nets);
        fed.insert(nets.begin(), nets.end());

        auto saved = std::exchange(inTarget, &contribution.target);
        contribution.target.visit(*this);
        inTarget = saved;
        if (contribution.equation)
            contribution.equation->visit(*this);
        contribution.value.visit(*this);
    }

    void handle(const BranchAccessExpression& access) {
        SmallVector<NetRef> nets;
        accessNets(access, nets);
        for (auto& [_, symbol] : nets)
            noteCandidate(symbol);

        // A flow probe makes its branch a short, so its potential is zero
        // [5.4.2.1].
        if (&access != inTarget && access.quantity == PotentialOrFlow::Flow)
            fed.insert(nets.begin(), nets.end());

        if (!access.operands.empty()) {
            if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>();
                arbitrary && arbitrary->symbol->kind == SymbolKind::Branch) {
                accessedBranches.insert(arbitrary->symbol);
            }
            else if (currentScope &&
                     isSelfBranch(access.operands, *currentScope, currentInstance)) {
                currentScope->addDiag(diag::VamsSelfBranch, access.sourceRange)
                    << access.operands[0]->getSymbolReference()->name;
            }
        }
        visitDefault(access);
    }

    void handle(const CallExpression& call) {
        if (auto target = findAliasTarget(call); target.net) {
            if (auto source = netRef(*call.arguments()[0]))
                aliases.emplace_back(*source, NetRef{target.instance, target.net});
        }
        visitDefault(call);
    }

private:
    const Compilation& compilation;
    flat_hash_set<const InstanceBodySymbol*> visitedBodies;
    const Scope* currentScope = nullptr;
    const InstanceSymbol* currentInstance = nullptr;
    const BranchAccessExpression* inTarget = nullptr;

    void noteCandidate(const Symbol* symbol) {
        auto net = symbol->as_if<NetSymbol>();
        if (!net || net->name.empty() || net->isImplicit || net->isGround ||
            net->getFirstPortBackref() || getNetDomain(*net) != DisciplineDomain::Continuous ||
            !noted.insert(net).second) {
            return;
        }
        if (auto body = net->getParentScope()->getContainingInstance())
            candidates[body].push_back(net);
    }
    flat_hash_set<const NetSymbol*> noted;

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
        else if (auto ref = netRef(e)) {
            fed.insert(*ref);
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

    // An alias is the node it names, so one side determining the node
    // determines the other [9.20].
    auto isFed = [&](const NetRef& ref) {
        return visitor.fed.contains(ref) || visitor.fed.contains({nullptr, ref.second});
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [source, target] : visitor.aliases) {
            if (isFed(source) != isFed(target)) {
                visitor.fed.insert(source);
                visitor.fed.insert(target);
                changed = true;
            }
        }
    }

    // A continuous net that nothing above reaches has no equation for its
    // potential, which the analog solver cannot determine.
    flat_hash_set<const NetSymbol*> reported;
    for (auto [instance, body] : visitor.instances) {
        auto it = visitor.candidates.find(body);
        if (it == visitor.candidates.end())
            continue;
        for (auto net : it->second) {
            if (!isFed({instance, net}) && errors.isClean(*net) && reported.insert(net).second)
                net->getParentScope()->addDiag(diag::VamsFloatingNode, net->location) << net->name;
        }
    }

    for (auto branch : visitor.branches) {
        if (!visitor.accessedBranches.contains(branch) && errors.isClean(*branch))
            branch->getParentScope()->addDiag(diag::VamsUnusedBranch, branch->location)
                << branch->name;
    }
}

} // namespace slang::ast::vams
