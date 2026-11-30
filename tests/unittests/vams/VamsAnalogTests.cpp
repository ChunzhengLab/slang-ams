// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"
#include <cmath>

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/syntax/SyntaxPrinter.h"

namespace {

// The statements directly inside the first analog block's begin/end.
std::vector<const StatementSyntax*> analogStatements(const SyntaxTree& tree) {
    auto blocks = membersOfKind<AnalogBlockSyntax>(firstModule(tree));
    REQUIRE(!blocks.empty());
    auto& block = blocks[0]->statement->as<BlockStatementSyntax>();
    std::vector<const StatementSyntax*> results;
    for (auto item : block.items) {
        if (StatementSyntax::isKind(item->kind))
            results.push_back(&item->as<StatementSyntax>());
    }
    return results;
}

} // namespace

TEST_CASE("VAMS analog blocks") {
    auto tree = parseVams(R"(
module m(a);
    inout a;
    electrical a;
    real x;
    analog initial x = 0;
    analog begin
        x = x + 1;
    end
    analog V(a) <+ x;
    (* desc = "attributed" *) analog x = 1;
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto blocks = membersOfKind<AnalogBlockSyntax>(firstModule(*tree));
    REQUIRE(blocks.size() == 4);
    CHECK(blocks[0]->initialKeyword.kind == TokenKind::InitialKeyword);
    CHECK(blocks[0]->statement->kind == SyntaxKind::ExpressionStatement);
    CHECK(!blocks[1]->initialKeyword);
    CHECK(blocks[1]->statement->kind == SyntaxKind::SequentialBlockStatement);
    CHECK(blocks[2]->statement->kind == SyntaxKind::ContributionStatement);
    CHECK(blocks[3]->attributes.size() == 1);

    // Analog blocks can also appear in generate blocks.
    tree = parseVams("module m; real x; if (1) begin : g analog x = 1; end endmodule");
    CHECK(report(tree->diagnostics()) == "");
}

TEST_CASE("VAMS analog functions") {
    auto tree = parseVams(R"(
module m;
    analog function real clamp;
        input x, lo, hi;
        real x, lo, hi;
        begin
            clamp = min(max(x, lo), hi);
        end
    endfunction

    analog function integer twice;
        input n;
        output r;
        integer n, r;
        r = 2 * n;
    endfunction
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto funcs = membersOfKind<AnalogFunctionDeclarationSyntax>(firstModule(*tree));
    REQUIRE(funcs.size() == 2);
    CHECK(funcs[0]->analogKeyword.kind == TokenKind::AnalogKeyword);
    CHECK(funcs[0]->function->prototype->name->getLastToken().valueText() == "clamp");
    CHECK(funcs[1]->function->prototype->returnType->getFirstToken().kind ==
          TokenKind::IntegerKeyword);
}

TEST_CASE("VAMS contribution statements") {
    auto tree = parseVams(R"(
module m(a, b);
    inout a, b;
    electrical a, b;
    analog begin
        I(a, b) <+ V(a, b) / 1k;
        I(<a>) <+ 1u;
        V(b) : V(a) == 0;
        I(a) : ddt(V(a)) + 1 == V(b) * 2;
    end
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto stmts = analogStatements(*tree);
    REQUIRE(stmts.size() == 4);

    auto& c0 = stmts[0]->as<ContributionStatementSyntax>();
    CHECK(c0.lvalue->kind == SyntaxKind::InvocationExpression);
    CHECK(c0.operatorToken.kind == TokenKind::LessThanPlus);
    CHECK(c0.expr->kind == SyntaxKind::DivideExpression);

    // Port probe arguments: I(<a>)
    auto& probe =
        stmts[1]->as<ContributionStatementSyntax>().lvalue->as<InvocationExpressionSyntax>();
    REQUIRE(probe.arguments);
    auto& arg = probe.arguments->parameters[0]->as<OrderedArgumentSyntax>();
    auto& argExpr = arg.expr->as<SimplePropertyExprSyntax>()
                        .expr->as<SimpleSequenceExprSyntax>()
                        .expr->as<PortBranchExpressionSyntax>();
    CHECK(argExpr.port->getLastToken().valueText() == "a");

    // The indirect expression stops at '==' even with lower-precedence-looking
    // operators on either side.
    auto& i0 = stmts[2]->as<IndirectContributionStatementSyntax>();
    CHECK(i0.indirectExpr->kind == SyntaxKind::InvocationExpression);
    CHECK(i0.equals.kind == TokenKind::DoubleEquals);

    auto& i1 = stmts[3]->as<IndirectContributionStatementSyntax>();
    CHECK(i1.indirectExpr->kind == SyntaxKind::AddExpression);
    CHECK(i1.expr->kind == SyntaxKind::MultiplyExpression);

    tree = parseVams("module m; analog V(a) : V(b) = 0; endmodule");
    CHECK(!tree->diagnostics().empty());
}

TEST_CASE("VAMS builtin function calls") {
    auto tree = parseVams(R"(
module m;
    real x, y;
    analog begin
        y = ln(x) + ln1p(x) + log(x) + exp(x) + expm1(x) + sqrt(x) + min(x, y) + max(x, y)
            + abs(x) + pow(x, 2) + floor(x) + ceil(x) + sin(x) + cos(x) + tan(x) + asin(x)
            + acos(x) + atan(x) + atan2(x, y) + hypot(x, y) + sinh(x) + cosh(x) + tanh(x)
            + asinh(x) + acosh(x) + atanh(x);
        y = ddt(x) + ddx(x, V(a)) + idt(x, 0) + idtmod(x, 0, 1) + absdelay(x, 1n)
            + transition(x, 0, 1n) + slew(x) + last_crossing(x, 1) + limexp(x)
            + laplace_nd(x, '{1}, '{1, 2}) + laplace_zp(x, , '{1}) + zi_nd(x, '{1}, '{1}, 1n);
        y = ac_stim("ac") + white_noise(1, "w") + flicker_noise(1, 1) + noise_table("t.tbl")
            + noise_table_log('{1, 2});
        if (analysis("ac", "noise")) y = 0;
        y = ddt(sin(x));
    end
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto calls = findAll<AnalogBuiltinCallExpressionSyntax>(*tree);
    CHECK(calls.size() == 46);
    for (auto call : calls) {
        INFO(call->name.valueText());
        CHECK(SyntaxFacts::isAnalogBuiltinFunction(call->name.kind));
        CHECK(call->arguments);
    }

    // laplace_zp has an empty argument in the middle.
    auto it = std::ranges::find_if(calls, [](auto c) {
        return c->name.kind == TokenKind::LaplaceZpKeyword;
    });
    REQUIRE(it != calls.end());
    CHECK((*it)->arguments->parameters[1]->kind == SyntaxKind::EmptyArgument);
}

TEST_CASE("VAMS analog event controls") {
    auto tree = parseVams(R"(
module m;
    real x;
    analog begin
        @(initial_step) x = 0;
        @(initial_step("ac", "dc")) x = 0;
        @(final_step) x = 0;
        @(cross(x - 1, +1)) x = 0;
        @(timer(0, 1n) or above(x) or absdelta(x, 1m)) x = 0;
    end
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto stmts = analogStatements(*tree);
    REQUIRE(stmts.size() == 5);

    auto eventOf = [&](size_t i) -> const EventExpressionSyntax& {
        auto& timed = stmts[i]->as<TimingControlStatementSyntax>();
        return *timed.timingControl->as<EventControlWithExpressionSyntax>().expr;
    };

    auto callOf = [&](const EventExpressionSyntax& e) -> const AnalogBuiltinCallExpressionSyntax& {
        auto& signal =
            e.kind == SyntaxKind::ParenthesizedEventExpression
                ? e.as<ParenthesizedEventExpressionSyntax>().expr->as<SignalEventExpressionSyntax>()
                : e.as<SignalEventExpressionSyntax>();
        return signal.expr->as<AnalogBuiltinCallExpressionSyntax>();
    };

    CHECK(callOf(eventOf(0)).name.kind == TokenKind::InitialStepKeyword);
    CHECK(!callOf(eventOf(0)).arguments);
    CHECK(callOf(eventOf(1)).arguments->parameters.size() == 2);
    CHECK(callOf(eventOf(3)).name.kind == TokenKind::CrossKeyword);

    CHECK(findAll<BinaryEventExpressionSyntax>(*tree).size() == 2);
    CHECK(findAll<AnalogBuiltinCallExpressionSyntax>(*tree).size() == 7);
}

TEST_CASE("VAMS builtin keywords don't change SystemVerilog parsing") {
    // 'cross' is also a covergroup keyword; covergroups must be unaffected.
    auto tree = SyntaxTree::fromFileInMemory(R"(
module m;
    logic clk, x, y;
    covergroup cg @(posedge clk);
        a: coverpoint x;
        b: coverpoint y;
        axb: cross a, b;
    endgroup
    logic sin, ln, inf;
    initial sin = ln < +inf;
endmodule
)",
                                             SyntaxTree::getDefaultSourceManager());
    CHECK(report(tree->diagnostics()) == "");
    CHECK(findAll<AnalogBuiltinCallExpressionSyntax>(*tree).empty());
    CHECK(findAll<InfinityLiteralExpressionSyntax>(*tree).empty());
}

TEST_CASE("VAMS inf literal") {
    auto tree = parseVams(R"(
module m;
    parameter real pinf = inf;
    parameter real ninf = -inf;
    parameter real lim = 1.0 from (-inf:inf);
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");
    CHECK(findAll<InfinityLiteralExpressionSyntax>(*tree).size() == 4);

    Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto& diags = compilation.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::VamsNotYetSupported);

    auto& root = compilation.getRoot();
    auto pinf = root.lookupName<ParameterSymbol>("m.pinf").getValue().real();
    auto ninf = root.lookupName<ParameterSymbol>("m.ninf").getValue().real();
    CHECK(std::isinf(pinf));
    CHECK(pinf > 0);
    CHECK(std::isinf(ninf));
    CHECK(ninf < 0);
}

TEST_CASE("VAMS parameter value ranges") {
    auto tree = parseVams(R"(
module m #(parameter real hdr = 2 from [0:10]);
    parameter real res = 1k from (0:inf);
    parameter real cap = 1p from [0:inf) exclude 0.5p;
    parameter integer mode = 1 from [0:3] exclude (2) exclude 3;
    parameter string kind = "nmos" from '{"nmos", "pmos"};
    parameter lo = 1 from (0:5], hi = 4 from [1:9);
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto ranged = findAll<ParamValueRangeExpressionSyntax>(*tree);
    REQUIRE(ranged.size() == 7);

    auto& cap = *ranged[2];
    REQUIRE(cap.ranges.size() == 2);
    auto& interval = cap.ranges[0]->as<ParamIntervalRangeSyntax>();
    CHECK(interval.keyword.kind == TokenKind::FromKeyword);
    CHECK(interval.openToken.kind == TokenKind::OpenBracket);
    CHECK(interval.right->kind == SyntaxKind::InfinityLiteralExpression);
    CHECK(interval.closeToken.kind == TokenKind::CloseParenthesis);
    CHECK(cap.ranges[1]->as<ParamValueSetRangeSyntax>().keyword.kind == TokenKind::ExcludeKeyword);

    auto& mode = *ranged[3];
    REQUIRE(mode.ranges.size() == 3);
    CHECK(mode.ranges[1]->as<ParamValueSetRangeSyntax>().value->kind ==
          SyntaxKind::ParenthesizedExpression);

    auto& kind = *ranged[4];
    CHECK(kind.ranges[0]->as<ParamValueSetRangeSyntax>().value->kind ==
          SyntaxKind::AssignmentPatternExpression);

    // The ranges aren't checked yet: each one is reported once, and the
    // values must still be usable.
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto& diags = compilation.getAllDiagnostics();
    CHECK(diags.size() == 7);
    for (auto& diag : diags) {
        CHECK(diag.code == diag::VamsNotYetSupported);
        CHECK(std::get<std::string>(diag.args[0]) == "parameter value range checks");
    }

    auto& root = compilation.getRoot();
    CHECK(root.lookupName<ParameterSymbol>("m.hdr").getValue().real() == 2.0);
    CHECK(root.lookupName<ParameterSymbol>("m.res").getValue().real() == 1e3);
    CHECK(root.lookupName<ParameterSymbol>("m.cap").getValue().real() == 1e-12);
    CHECK(root.lookupName<ParameterSymbol>("m.mode").getValue().integer() == 1);
    CHECK(root.lookupName<ParameterSymbol>("m.lo").getValue().integer() == 1);
    CHECK(root.lookupName<ParameterSymbol>("m.hi").getValue().integer() == 4);
}

TEST_CASE("VAMS overridden parameters still report unchecked value ranges") {
    // An overridden default is never bound, so the report must come from the
    // declaration itself. Multiple instances report it once.
    auto tree = parseVams(R"(
module child;
    parameter real r = 1 from (0:inf);
    parameter real g = 2;
endmodule
module top;
    child #(.r(-5)) u1();
    child #(.r(-6), .g(3)) u2();
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto& diags = compilation.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::VamsNotYetSupported);

    auto& root = compilation.getRoot();
    CHECK(root.lookupName<ParameterSymbol>("top.u1.r").getValue().real() == -5.0);
    CHECK(root.lookupName<ParameterSymbol>("top.u2.g").getValue().real() == 3.0);
}

TEST_CASE("VAMS aliasparam and nature attribute references") {
    auto tree = parseVams(R"(
module m(a);
    inout a;
    electrical a;
    parameter real res = 1;
    aliasparam r = res;
    real x;
    analog x = a.potential.abstol + top.inst.n.flow.units;
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto aliases = membersOfKind<AliasParamDeclarationSyntax>(firstModule(*tree));
    REQUIRE(aliases.size() == 1);
    CHECK(aliases[0]->name.valueText() == "r");
    CHECK(aliases[0]->target.valueText() == "res");

    auto refs = findAll<NatureAttributeReferenceSyntax>(*tree);
    REQUIRE(refs.size() == 2);
    CHECK(refs[0]->net->getLastToken().valueText() == "a");
    CHECK(refs[0]->potentialOrFlow.kind == TokenKind::PotentialKeyword);
    CHECK(refs[0]->attribute.kind == TokenKind::AbsTolKeyword);
    CHECK(refs[1]->net->getFirstToken().valueText() == "top");
    CHECK(refs[1]->net->getLastToken().valueText() == "n");
    CHECK(refs[1]->attribute.kind == TokenKind::UnitsKeyword);

    tree = parseVams("module m; aliasparam r; endmodule");
    CHECK(!tree->diagnostics().empty());

    tree = parseVams("aliasparam r = s;");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInCU});
}

TEST_CASE("VAMS scale factors in digital delays") {
    auto tree = parseVams(R"(
module m;
    reg r;
    initial begin
        #5u r = 1;
        #5 r = 0;
        #1.5 r = 1;
        #1ns r = 0;
    end
endmodule
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ScaleFactorInDelay});
}

TEST_CASE("VAMS analog constructs are reported as not yet supported") {
    // Wherever these end up being elaborated they must be flagged, not crash.
    auto tree = parseVams(R"(
module m(a);
    inout a;
    electrical a;
    parameter real p = sin(0.5);
    aliasparam q = p;
    real x;
    analog function real f; input y; real y; f = y; endfunction
    analog x = 1;
    initial begin
        V(a) <+ 1;
        V(a) : V(a) == 0;
        x = a.potential.abstol;
        x = ddt(x);
    end
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    Compilation compilation;
    compilation.addSyntaxTree(tree);

    std::vector<std::string> what;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.code == diag::VamsNotYetSupported)
            what.push_back(std::get<std::string>(diag.args[0]));
    }
    std::ranges::sort(what);

    CHECK(what == std::vector<std::string>{"'ddt' calls", "'sin' calls", "aliasparam declarations",
                                           "analog blocks", "analog functions",
                                           "contribution statements", "contribution statements",
                                           "nature attribute references"});
}

TEST_CASE("VAMS analog modules round trip through the syntax printer") {
    auto text = withKeywords("VAMS-2023", R"(
module m(a, b); inout a, b; electrical a, b;
  parameter real r = 1k from (0:inf) exclude 5 ; aliasparam res=r;
  analog function real f; input x; real x; f = sin( x ); endfunction
  analog begin
    @( cross(V(a)-1, +1) or initial_step ) ;
    I(a,b) <+ V(a,b)/r ; I(<a>)<+0; V(b) : V(a)==0;
    if (analysis("ac")) $strobe("%g", a.potential.abstol + -inf);
  end
endmodule
)");
    auto tree = SyntaxTree::fromFileInMemory(text, SyntaxTree::getDefaultSourceManager());
    CHECK(report(tree->diagnostics()) == "");
    CHECK(SyntaxPrinter::printFile(*tree) == text);
}

TEST_CASE("VAMS all.vams elaborates without crashing") {
    auto path = fs::path(findTestDir()) / "../../regression/all.vams";

    // Map the file to the AMS keyword set the same way the driver does.
    Bag options;
    PreprocessorOptions ppOptions;
    ppOptions.keywordMapping = {{".../*.vams", KeywordVersion::vams_2023}};
    options.set(ppOptions);
    auto tree = SyntaxTree::fromFile(path.string(), SyntaxTree::getDefaultSourceManager(), options);
    REQUIRE(tree);
    CHECK(report((*tree)->diagnostics()) == "");

    Compilation compilation;
    compilation.addSyntaxTree(*tree);

    // Until the semantics exist, the only errors should be the explicit
    // "not supported" reports and the fallout from disciplines being unknown.
    for (auto& diag : compilation.getAllDiagnostics()) {
        // to_string() uses a different source manager than this tree.
        Diagnostics single;
        single.push_back(diag);
        INFO(report(single));
        CHECK((diag.code == diag::VamsNotYetSupported || diag.code == diag::UndeclaredIdentifier ||
               diag.code == diag::InOutPortCannotBeVariable || diag.code == diag::Redefinition));
    }
}

TEST_CASE("VAMS hierarchical branch references") {
    auto tree = parseVams(R"(
module m;
    real x;
    analog x = V(top.inst.branch(a, b[1])) + I(inst.branch(<p>)) + V(inst.branch(n));
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto refs = findAll<HierarchicalBranchReferenceSyntax>(*tree);
    REQUIRE(refs.size() == 3);
    CHECK(refs[0]->instance->getFirstToken().valueText() == "top");
    CHECK(refs[0]->instance->getLastToken().valueText() == "inst");
    CHECK(refs[0]->branchKeyword.kind == TokenKind::BranchKeyword);
    CHECK(refs[0]->terminals.size() == 2);
    REQUIRE(refs[1]->terminals.size() == 1);
    CHECK(refs[1]->terminals[0]->kind == SyntaxKind::PortBranchExpression);
    CHECK(refs[2]->terminals.size() == 1);

    // Wherever they get elaborated, they are reported rather than misbound.
    auto codes = compileCodes(
        parseVams("module m; real x; initial x = inst.branch(a, b); endmodule"));
    CHECK(codes == std::vector<DiagCode>{diag::VamsNotYetSupported});

    // Inside an access function call the unknown access function is reported first.
    codes = compileCodes(
        parseVams("module m; real x; initial x = V(inst.branch(a, b)); endmodule"));
    CHECK(codes == std::vector<DiagCode>{diag::UndeclaredIdentifier});
}
