//------------------------------------------------------------------------------
// VamsParamsets.cpp
// Paramset declarations, selection and instance bindings
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "../symbols/ParameterBuilder.h"
#include "VamsElaboration.h"

#include "slang/ast/ASTSerializer.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/statements/ConditionalStatements.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/vams/ParamsetSymbol.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"
#include "slang/text/SourceManager.h"
#include "slang/util/ScopeGuard.h"

namespace slang::ast {

using namespace parsing;
using namespace syntax;

ParamsetSymbol::ParamsetSymbol(Compilation& comp, std::string_view name, SourceLocation loc,
                               const ParamsetSymbol* declaration) :
    Symbol(SymbolKind::Paramset, name, loc), Scope(comp, this), declaration(declaration) {
}

void ParamsetSymbol::serializeTo(ASTSerializer& serializer) const {
    serializer.write("target", getSyntax()->as<ParamSetDeclarationSyntax>().moduleName.valueText());
    if (declaration)
        serializer.writeLink("declaration", *declaration);
    if (module)
        serializer.writeLink("module", *module);
    if (associatedParamset)
        serializer.write("associatedParamset", *associatedParamset);
    if (body)
        serializer.write("body", *body);
    if (!systemParameters.empty()) {
        serializer.writeProperty("systemParameters");
        serializer.startObject();
        for (auto [paramName, expr] : systemParameters)
            serializer.write(paramName, *expr);
        serializer.endObject();
    }
    if (!outputs.empty()) {
        serializer.startArray("outputs");
        for (auto& [variable, expr] : outputs) {
            serializer.startObject();
            serializer.writeLink("variable", *variable);
            if (expr)
                serializer.write("assignment", *expr);
            serializer.endObject();
        }
        serializer.endArray();
    }
}

void Compilation::noteParamsetModules() {
    if (!vamsState || !vamsState->hasParamsets())
        return;

    SmallVector<std::string_view> work;
    for (auto name : globalInstantiations)
        work.push_back(name);

    // A module reached by a paramset instance is not an implicit top [6.4].
    for (size_t i = 0; i < work.size(); i++) {
        for (auto paramset : vamsState->getParamsets(work[i])) {
            auto target = paramset->getSyntax()->as<ParamSetDeclarationSyntax>().moduleName;
            if (globalInstantiations.emplace(target.valueText()).second)
                work.push_back(target.valueText());
        }
    }
}

namespace vams {
namespace {

using Assignments = flat_hash_map<std::string_view, const ExpressionSyntax*>;
using CandidateScore = std::tuple<size_t, std::make_signed_t<size_t>, size_t>;

struct Candidate {
    ParamsetSymbol* scope = nullptr;
    const DefinitionSymbol* module = nullptr;
    CandidateScore score = {};
    Assignments assignments;
    const ASTContext* assignmentContext = nullptr;
    std::optional<std::pair<DiagCode, std::string_view>> failure;
    bool invalidTarget = false;
    Diagnostics assignmentDiags;
};

const ParamSetDeclarationSyntax& getDeclaration(const ParamsetSymbol& symbol) {
    return symbol.getSyntax()->as<ParamSetDeclarationSyntax>();
}

// Unknown leaves can be ignored without evaluating their parameter defaults.
bool hasAvailableTarget(const ParamsetSymbol& declaration,
                        SmallSet<const ParamsetSymbol*, 8>& active) {
    auto name = getDeclaration(declaration).moduleName.valueText();
    auto& comp = declaration.getCompilation();
    if (comp.tryGetDefinition(name, *declaration.getParentScope()).definition)
        return true;

    // Leave cycles to the overload resolver so they are still diagnosed.
    if (!active.insert(&declaration).second)
        return true;
    auto guard = ScopeGuard([&] { active.erase(&declaration); });
    return std::ranges::any_of(comp.getVamsState().getParamsets(name),
                               [&](auto target) { return hasAvailableTarget(*target, active); });
}

bool isOutput(const Symbol& symbol) {
    auto variable = symbol.as_if<VariableSymbol>();
    return variable && (variable->getType().isIntegral() || variable->getType().isFloating()) &&
           std::ranges::any_of(symbol.getParentScope()->getCompilation().getAttributes(symbol),
                               [](auto attr) {
                                   return attr->name == "desc"sv || attr->name == "units"sv;
                               });
}

std::optional<size_t> countUnconnected(const DefinitionSymbol& module,
                                       const HierarchicalInstanceSyntax& instance,
                                       const ASTContext& context) {
    SmallVector<std::string_view> ports;
    if (module.portList) {
        if (auto ansi = module.portList->as_if<AnsiPortListSyntax>()) {
            for (auto port : ansi->ports) {
                if (auto implicit = port->as_if<ImplicitAnsiPortSyntax>())
                    ports.push_back(implicit->declarator->name.valueText());
                else
                    ports.push_back(port->as<ExplicitAnsiPortSyntax>().name.valueText());
            }
        }
        else if (auto nonAnsi = module.portList->as_if<NonAnsiPortListSyntax>()) {
            for (auto port : nonAnsi->ports) {
                if (auto explicitPort = port->as_if<ExplicitNonAnsiPortSyntax>())
                    ports.push_back(explicitPort->name.valueText());
                else if (auto implicit = port->as_if<ImplicitNonAnsiPortSyntax>()) {
                    const auto& expr = *implicit->expr;
                    const auto* reference = expr.as_if<PortReferenceSyntax>();
                    ports.push_back(reference && !reference->select ? reference->name.valueText()
                                                                    : ""sv);
                }
                else {
                    ports.push_back(""sv);
                }
            }
        }
    }

    SmallSet<size_t, 8> connected;
    size_t orderedIndex = 0;
    for (auto connection : instance.connections) {
        if (auto ordered = connection->as_if<OrderedPortConnectionSyntax>()) {
            if (orderedIndex >= ports.size())
                return std::nullopt;
            if (ordered->expr)
                connected.insert(orderedIndex);
            orderedIndex++;
        }
        else if (auto named = connection->as_if<NamedPortConnectionSyntax>()) {
            auto it = std::ranges::find(ports, named->name.valueText());
            if (it == ports.end())
                return std::nullopt;
            if (!named->openParen || named->expr)
                connected.insert(size_t(it - ports.begin()));
        }
        else if (connection->kind == SyntaxKind::WildcardPortConnection) {
            for (size_t i = 0; i < ports.size(); i++) {
                if (!ports[i].empty() && Lookup::unqualified(*context.scope, ports[i]))
                    connected.insert(i);
            }
        }
        else if (connection->kind == SyntaxKind::EmptyPortConnection) {
            // A blank ordered connection still occupies its position.
            if (orderedIndex++ >= ports.size())
                return std::nullopt;
        }
    }
    return ports.size() - connected.size();
}

std::string_view canonicalParamsetParameterName(const ParamSetDeclarationSyntax& syntax,
                                                std::string_view name) {
    for (auto item : syntax.items) {
        if (auto alias = item->as_if<AliasParamDeclarationSyntax>();
            alias && alias->name.valueText() == name && !alias->target.isMissing()) {
            return alias->target.valueText();
        }
    }
    return name;
}

std::string_view canonicalAssignmentName(const ParamsetSymbol& scope, std::string_view name) {
    auto targetName = getDeclaration(scope).moduleName.valueText();
    auto& lexicalScope = *scope.getParentScope();
    auto& comp = scope.getCompilation();
    auto symbol = comp.tryGetDefinition(targetName, lexicalScope).definition;
    if (auto target = symbol ? symbol->as_if<DefinitionSymbol>() : nullptr)
        return canonicalParameterName(target, name);

    auto candidates = comp.getVamsState().getParamsets(targetName);
    if (candidates.empty())
        return name;
    auto canonical = canonicalParamsetParameterName(getDeclaration(*candidates.front()), name);
    if (std::ranges::all_of(candidates, [&](auto candidate) {
            return canonicalParamsetParameterName(getDeclaration(*candidate), name) == canonical;
        })) {
        return canonical;
    }
    return name;
}

struct ConflictingAssignments {
    std::string_view canonical;
    Token first;
    Token second;
};

Token overrideSpelling(const ExpressionSyntax* expression) {
    if (!expression || !expression->parent)
        return {};
    if (auto dot = expression->parent->as_if<ParamSetAssignmentSyntax>())
        return dot->name;
    if (auto instance = expression->parent->as_if<NamedParamAssignmentSyntax>())
        return instance->name;
    return {};
}

/// Resolve names and positional overrides before evaluating a candidate [6.4.2].
std::optional<Assignments> matchOverrides(std::span<const ParameterBuilder::Decl> declarations,
                                          const Assignments& named,
                                          std::span<const ExpressionSyntax* const> ordered,
                                          const ParamSetDeclarationSyntax& syntax,
                                          std::optional<ConflictingAssignments>& conflict) {
    Assignments result;
    for (auto [name, expr] : named) {
        auto target = canonicalParamsetParameterName(syntax, name);
        // Every candidate has the same implicit system parameters.
        if (LexerFacts::isVamsSystemParameter(target))
            continue;
        auto it = std::ranges::find(declarations, target, &ParameterBuilder::Decl::name);
        if (it == declarations.end() || it->isLocalParam)
            return std::nullopt;

        auto [existing, inserted] = result.emplace(target, expr);
        if (!inserted) {
            auto first = overrideSpelling(existing->second);
            auto second = overrideSpelling(expr);
            if (first && second)
                conflict.emplace(target, first, second);
            return std::nullopt;
        }
    }

    size_t index = 0;
    for (auto& decl : declarations) {
        if (index == ordered.size())
            break;
        if (!decl.isLocalParam)
            result.emplace(decl.name, ordered[index++]);
    }
    if (index != ordered.size())
        return std::nullopt;
    return result;
}

bool isValueParameter(const ParameterDeclarationStatementSyntax& statement) {
    auto declaration = statement.parameter->as_if<ParameterDeclarationSyntax>();
    if (!declaration)
        return false;

    switch (declaration->type->kind) {
        case SyntaxKind::ImplicitType:
        case SyntaxKind::IntegerType:
        case SyntaxKind::RealType:
        case SyntaxKind::StringType:
            return true;
        default:
            return false;
    }
}

void getParameterDeclarations(const ParamSetDeclarationSyntax& syntax, const Scope& lexicalScope,
                              SmallVectorBase<ParameterBuilder::Decl>& declarations) {
    for (auto item : syntax.items) {
        if (auto param = item->as_if<ParameterDeclarationStatementSyntax>();
            param && isValueParameter(*param)) {
            ParameterBuilder::createDecls(lexicalScope, *param->parameter,
                                          param->parameter->keyword.kind ==
                                              TokenKind::LocalParamKeyword,
                                          /* isPort */ true, param->attributes, declarations);
        }
    }
}

bool containsParamsetAssignment(const SyntaxNode& node) {
    struct Finder : SyntaxVisitor<Finder> {
        bool found = false;
        void handle(const ParamSetAssignmentSyntax&) { found = true; }
    } finder;
    node.visit(finder);
    return finder.found;
}

const SyntaxNode* selectParamsetCaseBranch(const CaseStatementSyntax& syntax,
                                           const ASTContext& context) {
    if (syntax.matchesOrInside.kind == TokenKind::MatchesKeyword) {
        context.addDiag(diag::VamsNotYetSupported, syntax.sourceRange())
            << "paramset assignments in pattern case statements"sv;
        return nullptr;
    }

    SmallVector<const ExpressionSyntax*> expressions;
    const SyntaxNode* fallback = nullptr;
    for (auto item : syntax.items) {
        if (auto arm = item->as_if<StandardCaseItemSyntax>()) {
            for (auto expr : arm->expressions)
                expressions.push_back(expr);
        }
        else if (auto defaultArm = item->as_if<DefaultCaseItemSyntax>(); defaultArm && !fallback) {
            fallback = defaultArm->clause;
        }
    }

    auto keyword = syntax.caseKeyword.kind;
    bool inside = syntax.matchesOrInside.kind == TokenKind::InsideKeyword;
    bool wildcard = keyword != TokenKind::CaseKeyword && !inside;
    SmallVector<const Expression*> bound;
    if (!Expression::bindMembershipExpressions(context, keyword, wildcard, inside,
                                               !inside && !wildcard, !wildcard, *syntax.expr,
                                               expressions, bound)) {
        return nullptr;
    }

    auto condition = inside                               ? CaseStatementCondition::Inside
                     : keyword == TokenKind::CaseXKeyword ? CaseStatementCondition::WildcardXOrZ
                     : keyword == TokenKind::CaseZKeyword ? CaseStatementCondition::WildcardJustZ
                                                          : CaseStatementCondition::Normal;
    SmallVector<CaseStatement::ItemGroup> groups;
    SmallVector<const SyntaxNode*> branches;
    auto& comp = context.getCompilation();
    auto remaining = std::span<const Expression* const>(bound).subspan(1);
    for (auto item : syntax.items) {
        if (auto arm = item->as_if<StandardCaseItemSyntax>()) {
            size_t count = arm->expressions.size();
            auto marker = comp.emplace<EmptyStatement>(arm->clause->sourceRange());
            groups.push_back({remaining.first(count), marker});
            branches.push_back(arm->clause);
            remaining = remaining.subspan(count);
        }
    }
    EmptyStatement defaultMarker(syntax.sourceRange());
    CaseStatement selector(condition, UniquePriorityCheck::None, *bound.front(), groups,
                           fallback ? &defaultMarker : nullptr, syntax.sourceRange());
    EvalContext eval(context, EvalFlags::RequireConstant);
    auto [selected, success] = selector.getKnownBranch(eval);
    eval.reportAllDiags();
    if (!success || !selected)
        return nullptr;
    if (selected == &defaultMarker)
        return fallback;
    auto index = std::ranges::find_if(groups,
                                      [&](const auto& group) { return group.stmt == selected; });
    return branches[size_t(index - groups.begin())];
}

// With a context, select assignments for elaboration. Without one, diagnose
// possible repeat assignments in the declaration, keeping alternatives separate.
class ParamsetAssignmentWalker {
public:
    ParamsetAssignmentWalker(const ParamsetSymbol& scope, const ASTContext* context) :
        scope(scope), context(context) {}

    void walkItems(const SyntaxList<SyntaxNode>& items) {
        History history;
        for (auto item : items)
            walk(*item, history);
    }

    SmallVector<const ParamSetAssignmentSyntax*> selected;

private:
    struct Spellings {
        Token first;
        Token alternative;

        void add(Token token) {
            if (!first)
                first = token;
            else if (first.valueText() != token.valueText() && !alternative)
                alternative = token;
        }
    };
    using History = flat_hash_map<std::string_view, Spellings>;
    const ParamsetSymbol& scope;
    const ASTContext* context;

    void walkAlternatives(std::span<const SyntaxNode* const> alternatives, History& history) {
        History merged = history;
        for (auto branch : alternatives) {
            if (!branch)
                continue;
            auto path = history;
            walk(*branch, path);
            for (auto& [name, spellings] : path) {
                auto& combined = merged[name];
                combined.add(spellings.first);
                if (spellings.alternative)
                    combined.add(spellings.alternative);
            }
        }
        history = std::move(merged);
    }

    void walk(const SyntaxNode& node, History& history) {
        if (auto assignment = node.as_if<ParamSetAssignmentSyntax>()) {
            auto name = assignment->name.valueText();
            if (name.empty())
                return;
            if (context) {
                selected.push_back(assignment);
            }
            else {
                auto canonical = canonicalAssignmentName(scope, name);
                auto& spellings = history[canonical];
                auto earlier = spellings.first;
                if (earlier && earlier.valueText() == name && spellings.alternative)
                    earlier = spellings.alternative;
                if (earlier &&
                    !checkParameterOverrideAliases(scope, canonical, earlier, assignment->name)) {
                    auto& diag =
                        scope.addDiag(diag::VamsParamsetReassignment, assignment->name.range())
                        << canonical;
                    diag.addNote(diag::NotePreviousUsage, earlier.range());
                }
                spellings.add(assignment->name);
            }
        }
        else if (auto block = node.as_if<BlockStatementSyntax>();
                 block && node.kind == SyntaxKind::SequentialBlockStatement) {
            for (auto item : block->items)
                walk(*item, history);
        }
        else if (auto conditional = node.as_if<ConditionalStatementSyntax>()) {
            const SyntaxNode* fallback = conditional->elseClause
                                             ? conditional->elseClause->clause.get()
                                             : nullptr;
            if (!context) {
                const SyntaxNode* branches[] = {conditional->statement, fallback};
                walkAlternatives(branches, history);
            }
            else if (containsParamsetAssignment(node)) {
                bool meets = true;
                for (auto pred : conditional->predicate->conditions) {
                    if (pred->matchesClause) {
                        context->addDiag(diag::VamsNotYetSupported, pred->sourceRange())
                            << "pattern matching in paramset assignment conditions"sv;
                        return;
                    }
                    auto& expr = Expression::bind(*pred->expr, *context);
                    if (expr.bad() || !context->requireBooleanConvertible(expr))
                        return;
                    auto value = context->eval(expr);
                    if (!value)
                        return;
                    if (!value.isTrue()) {
                        meets = false;
                        break;
                    }
                }
                if (auto branch = meets ? conditional->statement : fallback)
                    walk(*branch, history);
            }
        }
        else if (auto caseStmt = node.as_if<CaseStatementSyntax>()) {
            if (!context) {
                SmallVector<const SyntaxNode*> branches;
                for (auto arm : caseStmt->items) {
                    if (auto item = arm->as_if<StandardCaseItemSyntax>())
                        branches.push_back(item->clause);
                    else if (auto fallback = arm->as_if<DefaultCaseItemSyntax>())
                        branches.push_back(fallback->clause);
                }
                walkAlternatives(branches, history);
            }
            else if (containsParamsetAssignment(node)) {
                if (auto branch = selectParamsetCaseBranch(*caseStmt, *context))
                    walk(*branch, history);
            }
        }
        else if (!context && StatementSyntax::isKind(node.kind) &&
                 containsParamsetAssignment(node)) {
            // Annex A allows analog function loops but their bodies cannot contain
            // the special paramset assignments.
            scope.addDiag(diag::InvalidParamsetAssignmentStatement, node.sourceRange());
        }
    }
};

Assignments collectAssignments(const ParamsetSymbol& scope) {
    Assignments result;
    for (auto assignment : scope.selectedAssignments) {
        auto name = canonicalAssignmentName(scope, assignment->name.valueText());
        result.insert_or_assign(name, assignment->expr);
    }
    return result;
}

void addLocalMembers(ParamsetSymbol& scope) {
    for (auto item : getDeclaration(scope).items) {
        if (item->kind == SyntaxKind::DataDeclaration || isParameterAlias(item->kind))
            scope.addMembers(*item);
    }
}

class Selection {
public:
    Selection(const ASTContext& instanceContext, const HierarchicalInstanceSyntax& instance) :
        comp(instanceContext.getCompilation()), instanceContext(instanceContext),
        instance(instance) {}

    Candidate choose(std::string_view name, const Assignments& named,
                     std::span<const ExpressionSyntax* const> ordered,
                     const ASTContext& overrideContext,
                     const HierarchyOverrideNode* overrides = nullptr, bool provisional = false) {
        auto declarations = comp.getVamsState().getParamsets(name);
        Candidate best;
        Candidate failure;
        bool ambiguous = false;
        bool available = false;
        for (auto declaration : declarations) {
            if (comp.hasFlag(CompilationFlags::IgnoreUnknownModules)) {
                SmallSet<const ParamsetSymbol*, 8> targets;
                if (!hasAvailableTarget(*declaration, targets))
                    continue;
            }
            available = true;
            if (std::ranges::find(active, declaration) != active.end()) {
                failure.failure.emplace(diag::RecursiveParamset, declaration->name);
                continue;
            }

            auto candidate = bind(*declaration, named, ordered, overrideContext, overrides,
                                  provisional);
            if (!candidate.scope) {
                if (!failure.failure)
                    failure.failure = candidate.failure;
                if (failure.assignmentDiags.empty())
                    failure.assignmentDiags = std::move(candidate.assignmentDiags);
                failure.invalidTarget |= candidate.invalidTarget;
                continue;
            }
            if (!best.scope || candidate.score < best.score) {
                best = std::move(candidate);
                ambiguous = false;
            }
            else if (candidate.score == best.score) {
                ambiguous = true;
            }
        }

        if (ambiguous && !provisional) {
            Candidate result;
            result.failure.emplace(diag::AmbiguousParamset, name);
            return result;
        }
        failure.invalidTarget |= !available;
        return best.scope ? std::move(best) : std::move(failure);
    }

private:
    Compilation& comp;
    const ASTContext& instanceContext;
    const HierarchicalInstanceSyntax& instance;
    SmallVector<const ParamsetSymbol*> active;

    Candidate bind(const ParamsetSymbol& declaration, const Assignments& named,
                   std::span<const ExpressionSyntax* const> ordered,
                   const ASTContext& overrideContext,
                   const HierarchyOverrideNode* hierarchyOverrides, bool provisional) {
        auto& syntax = getDeclaration(declaration);
        auto& lexicalScope = *declaration.getParentScope();
        SmallVector<ParameterBuilder::Decl> declarations;
        getParameterDeclarations(syntax, lexicalScope, declarations);

        std::optional<ConflictingAssignments> conflict;
        auto overrides = matchOverrides(declarations, named, ordered, syntax, conflict);
        if (!overrides) {
            Candidate failure;
            if (conflict) {
                Compilation::DiagnosticCapture capture(comp);
                auto [canonical, first, second] = *conflict;
                if (auto sm = comp.getSourceManager();
                    sm && sm->isBeforeInCompilationUnit(second.location(), first.location())
                              .value_or(false)) {
                    std::swap(first, second);
                }
                checkParameterOverrideAliases(lexicalScope, canonical, first, second);
                failure.assignmentDiags = capture.finish();
            }
            return failure;
        }

        HierarchyOverrideNode paramsetOverrides;
        if (hierarchyOverrides) {
            for (auto& [name, value] : hierarchyOverrides->paramsetParamOverrides) {
                auto canonical = canonicalParamsetParameterName(syntax, name);
                auto target = std::ranges::find(declarations, canonical,
                                                &ParameterBuilder::Decl::name);
                if (target == declarations.end() || target->isLocalParam)
                    return {};
                paramsetOverrides.paramOverrides.emplace(target->valueDecl, value);
            }
        }

        auto scope = comp.emplace<ParamsetSymbol>(comp, declaration.name, declaration.location,
                                                  &declaration);
        scope->setParent(lexicalScope);
        scope->setSyntax(syntax);
        Compilation::DiagnosticCapture capture(comp);
        ParameterBuilder builder(lexicalScope, declaration.name, declarations);
        builder.setInstanceContext(overrideContext);
        builder.setOverrides(&paramsetOverrides);
        for (auto [paramName, expression] : *overrides) {
            if (expression)
                builder.addAssignment(paramName, *expression);
        }

        for (auto& parameter : declarations)
            builder.createParam(parameter, *scope, declaration.location);

        addLocalMembers(*scope);
        size_t defaults = 0;
        size_t rangedLocals = 0;
        bool valid = true;
        for (auto& parameter : scope->membersOfType<ParameterSymbol>()) {
            if (!parameter.getValue()) {
                valid = false;
                continue;
            }
            if (!provisional)
                diagnose(parameter);
            if (!parameter.isLocalParam())
                defaults += !parameter.isOverridden() &&
                            !paramsetOverrides.paramOverrides.contains(parameter.getSyntax());
            else if (auto initializer = parameter.getSyntax()->as<DeclaratorSyntax>().initializer)
                rangedLocals += initializer->expr->kind == SyntaxKind::ParamValueRangeExpression;
        }

        auto diags = capture.finish();
        if (!valid || std::ranges::any_of(diags, &Diagnostic::isError))
            return {};

        auto targetName = syntax.moduleName.valueText();
        auto target = comp.tryGetDefinition(targetName, lexicalScope).definition;
        auto context = comp.emplace<ASTContext>(
            *scope, LookupLocation::max, ASTFlags::NonProcedural | ASTFlags::ElaborationConstant);
        Compilation::DiagnosticCapture assignmentCapture(comp);
        ParamsetAssignmentWalker walker(*scope, context);
        walker.walkItems(syntax.items);
        scope->selectedAssignments = walker.selected.copy(comp);
        auto assignmentDiags = assignmentCapture.finish();
        auto assignments = collectAssignments(*scope);
        const DefinitionSymbol* module;
        const ASTContext* assignmentContext = context;
        if (target && target->kind == SymbolKind::Definition &&
            target->as<DefinitionSymbol>().definitionKind == DefinitionKind::Module) {
            module = &target->as<DefinitionSymbol>();
        }
        else if (!comp.getVamsState().getParamsets(targetName).empty()) {
            active.push_back(&declaration);
            auto guard = ScopeGuard([&] { active.pop_back(); });
            Assignments innerOverrides;
            for (auto [paramName, expr] : assignments) {
                if (!LexerFacts::isVamsSystemParameter(paramName))
                    innerOverrides.emplace(paramName, expr);
            }

            auto next = choose(targetName, innerOverrides, {}, *context, nullptr, provisional);
            assignmentDiags.append_range(next.assignmentDiags);
            if (!next.scope) {
                next.assignmentDiags = std::move(assignmentDiags);
                return next;
            }
            module = next.module;
            scope->associatedParamset = next.scope;
            assignments = std::move(next.assignments);
            assignmentContext = next.assignmentContext;
        }
        else {
            // Declaration validation diagnoses the missing or invalid target.
            Candidate invalid;
            invalid.invalidTarget = true;
            return invalid;
        }

        auto unconnected = countUnconnected(*module, instance, instanceContext);
        if (!unconnected)
            return {};
        return {scope,
                module,
                {defaults, -std::make_signed_t<size_t>(rangedLocals), *unconnected},
                std::move(assignments),
                assignmentContext,
                {},
                false,
                std::move(assignmentDiags)};
    }
};

const ParamsetSymbol* parentParamset(const Scope& scope) {
    for (const Scope* curr = &scope; curr; curr = curr->asSymbol().getParentScope()) {
        if (auto paramset = curr->asSymbol().as_if<ParamsetSymbol>())
            return paramset;
    }
    return nullptr;
}

const Expression& bindAssignment(const ExpressionSyntax& expr, const ASTContext& context) {
    auto& bound = Expression::bind(expr, context);
    if (!bound.bad())
        context.eval(bound);
    return bound;
}

} // namespace

void declareParamset(Scope& scope, const ParamSetDeclarationSyntax& syntax) {
    if (syntax.name.valueText().empty())
        return;

    auto& comp = scope.getCompilation();
    auto symbol = comp.emplace<ParamsetSymbol>(comp, syntax.name.valueText(),
                                               syntax.name.location(), nullptr);
    symbol->setSyntax(syntax);
    symbol->setAttributes(scope, syntax.attributes);
    scope.addMember(*symbol);
    comp.getVamsState().addParamset(*symbol);
}

namespace {

// Checks the paramset's own parameters and variables once with their defaults,
// as for an instance that overrides nothing, so that a paramset no instance
// selects is checked too. Parameters without a default are reported by
// diagnose and left out.
void checkDefaults(const ParamsetSymbol& symbol) {
    // Like the instances, which skip a paramset of a module that
    // --ignore-unknown-modules leaves out.
    auto& comp = symbol.getCompilation();
    if (comp.hasFlag(CompilationFlags::IgnoreUnknownModules)) {
        SmallSet<const ParamsetSymbol*, 8> targets;
        if (!hasAvailableTarget(symbol, targets))
            return;
    }

    auto& syntax = getDeclaration(symbol);
    auto& lexicalScope = *symbol.getParentScope();
    SmallVector<ParameterBuilder::Decl> declarations;
    getParameterDeclarations(syntax, lexicalScope, declarations);
    SmallVector<ParameterBuilder::Decl> withDefaults;
    for (auto& decl : declarations) {
        if (decl.hasSyntax && decl.valueDecl && decl.valueDecl->initializer)
            withDefaults.push_back(decl);
    }

    auto scope = comp.emplace<ParamsetSymbol>(comp, symbol.name, symbol.location, &symbol);
    scope->setParent(lexicalScope);
    scope->setSyntax(syntax);
    ParameterBuilder builder(lexicalScope, symbol.name, withDefaults);
    for (auto& parameter : withDefaults)
        builder.createParam(parameter, *scope, symbol.location);
    addLocalMembers(*scope);

    for (auto& parameter : scope->membersOfType<ParameterSymbol>())
        parameter.getValue();
    for (auto& variable : scope->membersOfType<VariableSymbol>())
        variable.getInitializer();
}

} // namespace

void diagnose(const ParamsetSymbol& symbol) {
    if (symbol.declaration)
        return;

    // A paramset has at least one declaration and at least one statement, in
    // that order. It declares parameters, which have defaults, aliasparams, and
    // integer and real variables [A.1.9 paramset_declaration].
    bool hasDeclaration = false, hasStatement = false;
    for (auto item : getDeclaration(symbol).items) {
        if (StatementSyntax::isKind(item->kind)) {
            hasStatement |= item->kind != SyntaxKind::EmptyStatement;
            continue;
        }

        hasDeclaration = true;
        if (hasStatement)
            symbol.addDiag(diag::ParamsetDeclarationAfterStatement, item->sourceRange());

        if (auto param = item->as_if<ParameterDeclarationStatementSyntax>()) {
            if (!isValueParameter(*param)) {
                symbol.addDiag(diag::InvalidParamsetDeclaration, param->sourceRange());
            }
            else if (auto& decl = param->parameter->as<ParameterDeclarationSyntax>();
                     decl.keyword.kind == TokenKind::ParameterKeyword) {
                for (auto declarator : decl.declarators) {
                    if (!declarator->initializer)
                        symbol.addDiag(diag::VamsParameterNoDefault, declarator->name.range());
                }
            }
        }
        else if (auto data = item->as_if<DataDeclarationSyntax>()) {
            if (data->type->kind != SyntaxKind::IntegerType &&
                data->type->kind != SyntaxKind::RealType) {
                symbol.addDiag(diag::InvalidParamsetDeclaration, data->type->sourceRange());
            }
        }
        else if (!isParameterAlias(item->kind)) {
            symbol.addDiag(diag::InvalidParamsetDeclaration, item->sourceRange());
        }
    }
    // Real code writes a paramset without declarations, even an empty one that
    // only renames its module; declarations without statements do nothing.
    if (!hasDeclaration)
        symbol.addDiag(diag::VamsParamsetWithoutDeclaration, symbol.location) << symbol.name;
    else if (!hasStatement)
        symbol.addDiag(diag::ParamsetWithoutStatement, symbol.location) << symbol.name;
    ParamsetAssignmentWalker(symbol, nullptr).walkItems(getDeclaration(symbol).items);
    checkDefaults(symbol);

    auto name = getDeclaration(symbol).moduleName;
    if (name.valueText().empty())
        return;
    auto& comp = symbol.getCompilation();
    if (!comp.getVamsState().getParamsets(name.valueText()).empty())
        return;
    auto target = comp.tryGetDefinition(name.valueText(), *symbol.getParentScope()).definition;
    if (!target && comp.hasFlag(CompilationFlags::IgnoreUnknownModules))
        return;
    if (!target || target->kind != SymbolKind::Definition ||
        target->as<DefinitionSymbol>().definitionKind != DefinitionKind::Module) {
        symbol.addDiag(diag::InvalidParamsetTarget, name.range()) << name.valueText();
    }
}

ParamsetBinding selectParamset(const HierarchyInstantiationSyntax& syntax,
                               const HierarchicalInstanceSyntax& instance,
                               const ASTContext& context, const HierarchyOverrideNode* overrides) {
    auto name = syntax.type.valueText();
    Assignments named;
    SmallVector<const ExpressionSyntax*> ordered;
    if (syntax.parameters) {
        for (auto param : syntax.parameters->parameters) {
            if (auto positional = param->as_if<OrderedParamAssignmentSyntax>()) {
                ordered.push_back(positional->expr);
            }
            else {
                auto& arg = param->as<NamedParamAssignmentSyntax>();
                if (arg.name.valueText().empty())
                    return {};
                if (!named.emplace(arg.name.valueText(), arg.expr).second) {
                    context.addDiag(diag::DuplicateParamAssignment, arg.name.range())
                        << arg.name.valueText();
                    return {};
                }
            }
        }
    }

    if (!named.empty() && !ordered.empty()) {
        context.addDiag(diag::MixingOrderedAndNamedParams, syntax.parameters->sourceRange());
        return {};
    }

    Selection selector(context, instance);
    auto result = selector.choose(name, named, ordered, context, overrides);
    if (!result.scope && context.getCompilation().isResolvingDefparams()) {
        // A defparam can disambiguate overloads or replace a value outside every range.
        // Keep a provisional body so the next defparam pass has a target to look up.
        auto provisional = selector.choose(name, named, ordered, context, overrides, true);
        if (provisional.scope)
            result = std::move(provisional);
    }
    context.getCompilation().addDiagnostics(result.assignmentDiags);
    if (!result.scope) {
        if (result.failure) {
            auto [code, targetName] = *result.failure;
            context.addDiag(code, instance.sourceRange()) << targetName;
        }
        else if (!result.invalidTarget &&
                 std::ranges::none_of(result.assignmentDiags, &Diagnostic::isError)) {
            context.addDiag(diag::NoMatchingParamset, instance.sourceRange()) << name;
        }
        return {};
    }

    ParamsetBinding binding;
    binding.module = result.module;
    binding.scope = result.scope;
    binding.context = result.assignmentContext;
    if (syntax.parameters) {
        SmallMap<std::string_view, Token, 8> systemParameters;
        for (auto param : syntax.parameters->parameters) {
            auto arg = param->as_if<NamedParamAssignmentSyntax>();
            if (!arg)
                continue;
            auto canonical = canonicalParamsetParameterName(getDeclaration(*result.scope),
                                                            arg->name.valueText());
            if (!LexerFacts::isVamsSystemParameter(canonical)) {
                if (overrides) {
                    auto override = overrides->paramsetParamOverrides.find(canonical);
                    if (override != overrides->paramsetParamOverrides.end() &&
                        override->second.defparam) {
                        auto& assignment =
                            override->second.defparam->as<DefParamAssignmentSyntax>();
                        checkParameterOverrideAliases(*context.scope, canonical, arg->name,
                                                      assignment.name->getLastToken());
                    }
                }
                continue;
            }
            auto [it, added] = systemParameters.emplace(canonical, arg->name);
            if (added) {
                binding.systemParameterAssignments.emplace_back(canonical, arg);
            }
            else {
                auto& diag = context.addDiag(diag::DuplicateParamAssignment, arg->name.range())
                             << canonical;
                diag.addNote(diag::NotePreviousUsage, it->second.range());
            }
        }
    }
    for (auto [target, expr] : result.assignments) {
        auto canonical = canonicalParameterName(result.module, target);
        const auto& params = result.module->parameters;
        auto decl = std::ranges::find(params, canonical, &ParameterBuilder::Decl::name);
        if (decl != params.end() && !decl->isLocalParam && !decl->isTypeParam)
            binding.assignments.emplace_back(canonical, expr);
    }
    return binding;
}

bool isParamsetInstantiation(const HierarchyInstantiationSyntax& syntax,
                             const ASTContext& context) {
    auto& comp = context.getCompilation();
    auto name = syntax.type.valueText();
    auto state = comp.getVamsStateIfPresent();
    return state && !state->getParamsets(name).empty() &&
           !comp.tryGetDefinition(name, *context.scope).definition;
}

void applyParamsetBinding(ParameterBuilder& builder, const ParamsetBinding& binding) {
    builder.setParamset(*binding.scope);
    builder.setInstanceContext(*binding.context);
    for (auto [name, syntax] : binding.assignments)
        builder.addAssignment(name, *syntax);
    for (auto [name, syntax] : binding.systemParameterAssignments)
        builder.addSystemParameterAssignment(name, *syntax);
}

bool canLookupInScope(SymbolKind kind) {
    return kind != SymbolKind::Paramset;
}

ParamsetSymbol* cloneParamset(const ParamsetSymbol* selected) {
    if (!selected)
        return nullptr;

    auto& comp = selected->getCompilation();
    auto copy = comp.emplace<ParamsetSymbol>(comp, selected->name, selected->location,
                                             selected->declaration);
    copy->setParent(*selected->getParentScope());
    copy->setSyntax(*selected->getSyntax());
    for (auto& parameter : selected->membersOfType<ParameterSymbol>()) {
        auto param = comp.emplace<ParameterSymbol>(parameter.name, parameter.location,
                                                   parameter.isLocalParam(),
                                                   parameter.isPortParam());
        if (parameter.isOverridden())
            param->getDeclaredType()->addFlags(DeclaredTypeFlags::InitializerOverridden);
        if (auto typeSyntax = parameter.getDeclaredType()->getTypeSyntax())
            param->setDeclaredType(*typeSyntax);
        param->setType(parameter.getType());
        param->setSyntax(*parameter.getSyntax());
        param->setValue(comp, ConstantValue(parameter.getValue()), /* needsCoercion */ false);
        copy->addMember(*param);
    }
    addLocalMembers(*copy);
    copy->selectedAssignments = selected->selectedAssignments;
    copy->associatedParamset = cloneParamset(selected->associatedParamset);
    return copy;
}

void finalizeParamset(const InstanceBodySymbol& module) {
    if (!module.paramset || module.paramset->module)
        return;

    auto& comp = module.getCompilation();
    SmallVector<ParamsetSymbol*> chain;
    for (auto scope = module.paramset; scope; scope = scope->associatedParamset)
        chain.push_back(scope);

    SmallMap<std::string_view, ParamsetSymbol::Output, 8> outputs;
    for (auto& member : module.members()) {
        if (isOutput(member))
            outputs.emplace(member.name, ParamsetSymbol::Output{&member.as<ValueSymbol>()});
    }

    for (auto scope : std::views::reverse(chain)) {
        if (scope->module)
            continue;
        scope->module = &module;
        // Make the associated module's outputs visible to dot references.
        SmallVector<ParamsetSymbol::Output> baseOutputs;
        for (auto& pair : outputs)
            baseOutputs.push_back(pair.second);
        scope->outputs = baseOutputs.copy(comp);

        auto& syntax = getDeclaration(*scope);
        SmallVector<SyntaxNode*> statements;
        ASTContext constantContext(*scope, LookupLocation::max,
                                   ASTFlags::NonProcedural | ASTFlags::ElaborationConstant);
        SmallVector<std::pair<std::string_view, const Expression*>> systemParameters;
        SmallMap<std::string_view, Token, 8> assignedSystemParameters;
        for (auto assignment : scope->selectedAssignments) {
            auto name = assignment->name.valueText();
            auto canonical = scope->associatedParamset
                                 ? canonicalParamsetParameterName(
                                       getDeclaration(*scope->associatedParamset), name)
                                 : canonicalParameterName(&module.getDefinition(), name);
            if (LexerFacts::isVamsSystemParameter(canonical)) {
                auto [it, added] = assignedSystemParameters.emplace(canonical, assignment->name);
                if (!added && it->second.valueText() != name) {
                    auto& diag =
                        scope->addDiag(diag::DuplicateParamAssignment, assignment->name.range())
                        << canonical;
                    diag.addNote(diag::NotePreviousUsage, it->second.range());
                    continue;
                }
                auto& expr = bindSystemParameterOverride(canonical, *assignment->expr,
                                                         constantContext);
                if (expr.bad() || !expr.getConstant() || !*expr.getConstant())
                    continue;
                auto old = std::ranges::find_if(systemParameters, [canonical](const auto& entry) {
                    return entry.first == canonical;
                });
                if (old == systemParameters.end())
                    systemParameters.emplace_back(canonical, &expr);
                else
                    old->second = &expr;
            }
            else if (!scope->associatedParamset) {
                auto target = module.find(canonical);
                if (auto parameter = target ? target->as_if<ParameterSymbol>() : nullptr;
                    parameter && !parameter->isLocalParam()) {
                    // Already assigned by ParameterBuilder.
                }
                else if (auto output = outputs.find(name); output != outputs.end()) {
                    output->second.assignment = &bindAssignment(*assignment->expr, constantContext);
                }
                else {
                    scope->addDiag(diag::UnknownParamsetAssignment, assignment->name.range())
                        << name;
                }
            }
        }
        for (auto item : syntax.items) {
            if (item->kind != SyntaxKind::ParamSetAssignment && StatementSyntax::isKind(item->kind))
                statements.push_back(item);
        }

        SyntaxList<SyntaxNode> items(comp, statements);
        auto blocks = Statement::createAndAddBlockItems(*scope, items);
        ASTContext bodyContext(*scope, LookupLocation::max, ASTFlags::Analog | ASTFlags::Function);
        Statement::StatementContext stmtContext(bodyContext);
        stmtContext.blocks = blocks;
        scope->body = &Statement::bindItems(items, bodyContext, stmtContext);
        if (scope->body->bad())
            stmtContext.blocks = {};
        scope->systemParameters = systemParameters.copy(comp);

        for (auto& variable : scope->membersOfType<VariableSymbol>()) {
            // Nothing else binds the initializer, which must be constant like
            // that of a module's variable [A.2.1.3].
            variable.getInitializer();
            if (isOutput(variable))
                outputs.insert_or_assign(variable.name, ParamsetSymbol::Output{&variable});
            else
                outputs.erase(variable.name);
        }
        SmallVector<ParamsetSymbol::Output> effective;
        for (auto& pair : outputs)
            effective.push_back(pair.second);
        scope->outputs = effective.copy(comp);
    }
}

bool isParamsetLocalConstant(const Symbol& symbol, const ASTContext& context) {
    auto parameter = symbol.as_if<ParameterSymbol>();
    return parameter && parameter->isLocalParam() && context.flags.has(ASTFlags::NonProcedural) &&
           parentParamset(*context.scope);
}

bool checkParamsetDefparam(const ASTContext& context, SourceRange range) {
    for (const Scope* scope = context.scope; scope;
         scope = scope->asSymbol().getHierarchicalParent()) {
        if (auto body = scope->asSymbol().as_if<InstanceBodySymbol>(); body && body->paramset) {
            context.addDiag(diag::DefparamUnderParamset, range);
            return false;
        }
    }

    return true;
}

const InstanceSymbol* lookupParamsetDefparam(const NameSyntax& name, const ASTContext& context,
                                             LookupResult& result) {
    auto state = context.getCompilation().getVamsStateIfPresent();
    auto path = name.as_if<ScopedNameSyntax>();
    if (!state || !state->hasParamsets() || !path || path->separator.kind != TokenKind::Dot)
        return nullptr;

    auto id = path->right->as_if<IdentifierNameSyntax>();
    if (!id)
        return nullptr;

    LookupResult parent;
    Lookup::name(*path->left, context, LookupFlags::NoSelectors, parent);
    auto instance = parent.found ? parent.found->as_if<InstanceSymbol>() : nullptr;
    if (!instance || !instance->body.paramset)
        return nullptr;

    result = std::move(parent);
    auto spelling = id->identifier.valueText();
    auto paramset = instance->body.paramset;
    result.found = paramset->find(spelling);
    if (!result.found && context.getCompilation().isResolvingDefparams()) {
        // The override may name a parameter present only in another overload.
        auto& comp = context.getCompilation();
        for (auto declaration : state->getParamsets(paramset->name)) {
            auto& syntax = getDeclaration(*declaration);
            auto canonical = canonicalParamsetParameterName(syntax, spelling);
            auto& lexicalScope = *declaration->getParentScope();
            SmallVector<ParameterBuilder::Decl> declarations;
            getParameterDeclarations(syntax, lexicalScope, declarations);
            auto target = std::ranges::find(declarations, canonical, &ParameterBuilder::Decl::name);
            if (target == declarations.end() || target->isLocalParam)
                continue;

            auto scope = comp.emplace<ParamsetSymbol>(comp, declaration->name,
                                                      declaration->location, declaration);
            scope->setParent(lexicalScope);
            scope->setSyntax(syntax);
            ParameterBuilder builder(lexicalScope, declaration->name, declarations);
            for (auto& param : declarations) {
                auto& symbol = builder.createParam(param, *scope, declaration->location);
                if (&param == &*target) {
                    result.found = &symbol.symbol;
                    break;
                }
            }
            break;
        }
    }
    if (!result.found) {
        result.addDiag(*context.scope, diag::ParameterDoesNotExist, id->identifier.location())
            << spelling << paramset->name;
    }
    return instance;
}

bool allowsParamsetStatistics(const ASTContext& context, bool hasMonteCarloQualifier) {
    auto state = context.getCompilation().getVamsStateIfPresent();
    // The example in 6.4.1 uses qualified local parameters in a companion module.
    bool companionInitializer = hasMonteCarloQualifier && state && state->hasParamsets() &&
                                context.flags.has(ASTFlags::StaticInitializer) &&
                                !context.flags.has(ASTFlags::NonProceduralInitializer) &&
                                !context.scope->isProceduralContext();
    return companionInitializer || parentParamset(*context.scope);
}

void serializeParamset(const InstanceBodySymbol& module, ASTSerializer& serializer) {
    if (module.paramset)
        serializer.write("paramset", *module.paramset);
}

Expression& bindParamsetOutput(const ParamsetOutputReferenceSyntax& syntax,
                               const ASTContext& context) {
    auto& comp = context.getCompilation();
    if (auto scope = parentParamset(*context.scope)) {
        for (auto& output : scope->outputs) {
            if (output.variable->name == syntax.name.valueText())
                return *comp.emplace<NamedValueExpression>(*output.variable, syntax.sourceRange());
        }
    }
    if (!syntax.name.valueText().empty())
        context.addDiag(diag::UnknownParamsetOutput, syntax.name.range())
            << syntax.name.valueText();
    return *comp.emplace<InvalidExpression>(nullptr, comp.getErrorType());
}

} // namespace vams
} // namespace slang::ast
