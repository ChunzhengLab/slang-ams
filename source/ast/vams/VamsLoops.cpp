//------------------------------------------------------------------------------
// VamsLoops.cpp
// Unrolling of Verilog-AMS analog for loops over genvars
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Statement.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast::vams {

using namespace syntax;

namespace {

// The values the genvar takes, evaluated the way generate loops are: with a
// scratch local standing in for the genvar while the condition and the
// iteration step run. Returns nothing (after a diagnostic) if they don't
// evaluate or the loop doesn't end.
std::optional<SmallVector<SVInt>> evaluateIterations(const ForLoopStatementSyntax& loop,
                                                     const BinaryExpressionSyntax& init,
                                                     const ASTContext& context) {
    auto& comp = context.getCompilation();
    auto name = init.left->as<IdentifierNameSyntax>().identifier;

    auto& initial = Expression::bindRValue(comp.getIntegerType(), *init.right,
                                           init.operatorToken.range(), context);
    auto initialValue = context.eval(initial);
    if (!initialValue)
        return std::nullopt;

    auto& scratch = *comp.emplace<StatementBlockSymbol>(comp, ""sv, name.location(),
                                                        StatementBlockKind::Sequential,
                                                        VariableLifetime::Automatic);
    auto& local = *comp.emplace<VariableSymbol>(name.valueText(), name.location(),
                                                VariableLifetime::Automatic);
    local.setType(comp.getIntegerType());
    local.flags |= VariableFlags::CompilerGenerated;
    scratch.setTemporaryParent(*context.scope, context.getLocation().getIndex());
    scratch.addMember(local);

    ASTContext scratchContext(scratch, LookupLocation::max);
    auto& stop = Expression::bind(*loop.stopExpr, scratchContext);
    auto& step = Expression::bind(*loop.steps[0], scratchContext, ASTFlags::AssignmentAllowed);
    if (stop.bad() || step.bad() || !context.requireBooleanConvertible(stop))
        return std::nullopt;

    EvalContext evalContext(scratchContext, EvalFlags::RequireConstant);
    evalContext.pushEmptyFrame();
    auto value = evalContext.createLocal(&local, initialValue);

    SmallVector<SVInt> values;
    for (uint64_t steps = 1;; steps++) {
        if (steps > comp.getOptions().maxGenerateSteps) {
            context.addDiag(diag::MaxGenerateStepsExceeded, loop.forKeyword.range());
            return std::nullopt;
        }

        auto keepGoing = stop.eval(evalContext);
        if (keepGoing.bad())
            break;
        if (!keepGoing.isTrue())
            return values;

        values.push_back(value->integer());
        if (!step.eval(evalContext))
            break;
    }

    evalContext.reportAllDiags();
    return std::nullopt;
}

} // namespace

const Statement& bindGenvarLoop(const ForLoopStatementSyntax& loop, const ASTContext& context,
                                Statement::StatementContext& stmtCtx) {
    auto& comp = context.getCompilation();
    auto range = loop.sourceRange();
    auto& bad = *comp.emplace<InvalidStatement>(nullptr);

    // for (genvar_initialization; genvar_expression; genvar_iteration) [5.9.3]
    if (loop.initializers.size() != 1 || !loop.stopExpr || loop.steps.size() != 1) {
        context.addDiag(diag::VamsNotYetSupported, range)
            << "genvar loops other than for (i = first; condition; i = next)"sv;
        return bad;
    }

    auto& init = loop.initializers[0]->as<BinaryExpressionSyntax>();
    auto values = evaluateIterations(loop, init, context);
    if (!values)
        return bad;

    // Each iteration binds the body in a block of its own where the genvar is a
    // localparam with that iteration's value, as in a generate loop, so that
    // the body's accesses like V(in[i]) have constant indices.
    auto name = init.left->as<IdentifierNameSyntax>().identifier;
    SmallVector<const Statement*> iterations;
    for (auto& value : *values) {
        auto& block = *comp.emplace<StatementBlockSymbol>(comp, ""sv, name.location(),
                                                          StatementBlockKind::Sequential,
                                                          VariableLifetime::Automatic);
        auto& genvar = *comp.emplace<ParameterSymbol>(name.valueText(), name.location(),
                                                      /* isLocal */ true, /* isPort */ false);
        genvar.setType(comp.getIntegerType());
        genvar.setValue(comp, ConstantValue(value), /* needsCoercion */ false);
        genvar.setIsFromGenvar(true);
        block.setTemporaryParent(*context.scope, context.getLocation().getIndex());
        block.addMember(genvar);

        ASTContext bodyContext = context;
        bodyContext.scope = &block;
        bodyContext.lookupIndex = LookupLocation::max.getIndex();

        auto& body = Statement::bind(*loop.statement, bodyContext, stmtCtx);
        auto iteration = comp.emplace<BlockStatement>(body, StatementBlockKind::Sequential, range);
        iteration->blockSymbol = &block;
        iterations.push_back(iteration);
    }

    auto& list = *comp.emplace<StatementList>(iterations.copy(comp), range);
    return *comp.emplace<BlockStatement>(list, StatementBlockKind::Sequential, range);
}

} // namespace slang::ast::vams
