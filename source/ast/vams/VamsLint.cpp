//------------------------------------------------------------------------------
// VamsLint.cpp
// Lint checks of a Verilog-AMS design that need the whole elaborated hierarchy
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/AssertionExpr.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/util/FlatMap.h"

namespace slang::ast::vams {

namespace {

// The nets that a branch access reaches: the terminals of a named branch, the
// net inside a port branch, or the nets it names [5.4].
void accessNets(const BranchAccessExpression& access, SmallVectorBase<const Symbol*>& nets) {
    if (access.operands.empty())
        return;

    if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>()) {
        auto& symbol = *arbitrary->symbol;
        if (auto branch = symbol.as_if<BranchSymbol>()) {
            for (auto terminal : branch->getTerminals()) {
                if (auto net = terminal->getSymbolReference())
                    nets.push_back(net);
            }
        }
        else if (auto port = symbol.as_if<PortSymbol>()) {
            if (port->internalSymbol)
                nets.push_back(port->internalSymbol);
        }
        else {
            nets.push_back(&symbol);
        }
        return;
    }

    for (auto operand : access.operands) {
        if (auto net = operand->getSymbolReference())
            nets.push_back(net);
    }
}

// Whether the two terminals of a branch are the same net, or the same part of
// one, so that its potential is always zero.
bool isSelfBranch(std::span<const Expression* const> terminals) {
    return terminals.size() == 2 && terminals[0]->getSymbolReference() &&
           terminals[0]->isEquivalentTo(*terminals[1]);
}

class LintVisitor
    : public ASTVisitor<LintVisitor,
                        VisitFlags::Statements | VisitFlags::Expressions | VisitFlags::Canonical> {
public:
    // Nets whose potential something determines: a contribution to a branch
    // they terminate, an indirect contribution's equation, a connection to a
    // port of an instance, or an alias of another node.
    flat_hash_set<const Symbol*> fed;

    // Continuous nets that are neither ports nor ground and that code refers to.
    std::vector<const NetSymbol*> candidates;

    std::vector<const BranchSymbol*> branches;
    flat_hash_set<const Symbol*> accessedBranches;

    explicit LintVisitor(const Compilation& compilation) : compilation(compilation) {}

    // The checks depend only on a body's own code, so a body shared by
    // several instances is visited once.
    void handle(const InstanceSymbol& instance) {
        noteConnections(instance);
        auto& body = instance.getCanonicalBody() ? *instance.getCanonicalBody() : instance.body;
        if (visitedBodies.insert(&body).second)
            body.visit(*this);
    }

    void handle(const PrimitiveInstanceSymbol& instance) { noteConnections(instance); }
    void handle(const UninstantiatedDefSymbol& instance) {
        // An instance of an unknown module, such as a SPICE subcircuit.
        auto saved = std::exchange(inConnection, true);
        for (auto connection : instance.getPortConnections()) {
            if (auto simple = connection->as_if<SimpleAssertionExpr>())
                simple->expr.visit(*this);
        }
        inConnection = saved;
    }

    void handle(const GenerateBlockSymbol& block) {
        if (!block.isUninstantiated)
            visitDefault(block);
    }

    void handle(const NetSymbol& net) {
        auto [rvalue, lvalue] = net.getSyntax() ? compilation.isReferenced(*net.getSyntax())
                                                : std::pair{false, false};
        if (!net.name.empty() && !net.isImplicit && !net.isGround && !net.getFirstPortBackref() &&
            (rvalue || lvalue) && getNetDomain(net) == DisciplineDomain::Continuous) {
            candidates.push_back(&net);
        }
        visitDefault(net);
    }

    void handle(const BranchSymbol& branch) {
        if (!branch.name.empty())
            branches.push_back(&branch);
        if (isSelfBranch(branch.getTerminals())) {
            branch.getParentScope()->addDiag(diag::VamsSelfBranch, branch.location)
                << branch.getTerminals()[0]->getSymbolReference()->name;
        }
        visitDefault(branch);
    }

    // An indirect contribution such as `V(out) : V(in) == 0` solves for the
    // nets of its equation too [5.6.2].
    void handle(const ContributionStatement& contribution) {
        SmallVector<const Symbol*> nets;
        accessNets(contribution.target, nets);
        fed.insert(nets.begin(), nets.end());

        contribution.target.visit(*this);
        auto saved = std::exchange(inEquation, contribution.equation != nullptr);
        if (contribution.equation)
            contribution.equation->visit(*this);
        contribution.value.visit(*this);
        inEquation = saved;
    }

    void handle(const BranchAccessExpression& access) {
        if (inEquation) {
            SmallVector<const Symbol*> nets;
            accessNets(access, nets);
            fed.insert(nets.begin(), nets.end());
        }

        if (!access.operands.empty()) {
            if (auto arbitrary = access.operands[0]->as_if<ArbitrarySymbolExpression>();
                arbitrary && arbitrary->symbol->kind == SymbolKind::Branch) {
                accessedBranches.insert(arbitrary->symbol);
            }
            else if (currentScope && isSelfBranch(access.operands)) {
                currentScope->addDiag(diag::VamsSelfBranch, access.sourceRange)
                    << access.operands[0]->getSymbolReference()->name;
            }
        }
        visitDefault(access);
    }

    void handle(const ProceduralBlockSymbol& block) {
        auto saved = std::exchange(currentScope, block.getParentScope());
        visitDefault(block);
        currentScope = saved;
    }

    // A net that $analog_node_alias or $analog_port_alias makes an alias of
    // another node is that node [9.20].
    void handle(const CallExpression& call) {
        auto name = call.getSubroutineName();
        if (call.isSystemCall() && !call.arguments().empty() &&
            (name == "$analog_node_alias" || name == "$analog_port_alias")) {
            if (auto net = call.arguments()[0]->getSymbolReference())
                fed.insert(net);
        }
        visitDefault(call);
    }

    void handle(const NamedValueExpression& expr) { noteConnected(expr.symbol); }
    void handle(const HierarchicalValueExpression& expr) { noteConnected(expr.symbol); }

private:
    const Compilation& compilation;
    flat_hash_set<const InstanceBodySymbol*> visitedBodies;
    const Scope* currentScope = nullptr;
    bool inConnection = false;
    bool inEquation = false;

    void noteConnected(const Symbol& symbol) {
        if (inConnection)
            fed.insert(&symbol);
    }

    template<typename T>
    void noteConnections(const T& instance) {
        auto saved = std::exchange(inConnection, true);
        instance.visitExprs(*this);
        inConnection = saved;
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

    // A continuous net that nothing above reaches has no equation for its
    // potential, which the analog solver cannot determine.
    for (auto net : visitor.candidates) {
        if (!visitor.fed.contains(net) && errors.isClean(*net))
            net->getParentScope()->addDiag(diag::VamsFloatingNode, net->location) << net->name;
    }

    for (auto branch : visitor.branches) {
        if (!visitor.accessedBranches.contains(branch) && errors.isClean(*branch))
            branch->getParentScope()->addDiag(diag::VamsUnusedBranch, branch->location)
                << branch->name;
    }
}

} // namespace slang::ast::vams
