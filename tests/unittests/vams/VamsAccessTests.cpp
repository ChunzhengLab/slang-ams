// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTSerializer.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/text/Json.h"

using namespace slang::ast;

namespace {

constexpr std::string_view declarations = R"(
nature Voltage; units = "V"; access = VoltageAt; abstol = 1u; endnature
nature Current; units = "A"; access = CurrentThrough; abstol = 1p; endnature
discipline electrical;
    potential Voltage;
    potential.abstol = 2u;
    flow Current;
enddiscipline
discipline voltage; potential Voltage; enddiscipline
)";

}

TEST_CASE("VAMS missing nature attribute names keep the parser diagnostic") {
    const Counterexample cases[] = {
        {"a missing attribute name is diagnosed during parsing",
         "module m; electrical node; real r; analog r = node.potential.; endmodule",
         {diag::ExpectedIdentifier}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS probes bind from declared natures") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(declarations));
    compilation.addSyntaxTree(parseVams(R"(
module child(p);
    inout p;
    electrical p, n;
    branch (n, p) br;
    analog CurrentThrough(br) <+ VoltageAt(br);
endmodule
module top;
    electrical a, b;
    electrical [5:3] bus;

    branch (bus, a) vectorBranch;
    branch (a, b) br;
    child inst(a);
    branch (<inst.p>) hierarchicalPort;
    real x;
    analog begin
        x = VoltageAt(a) + VoltageAt(br) + VoltageAt(bus[3]) + VoltageAt(vectorBranch[0]);
        x = potential(inst.branch(p, n)) + CurrentThrough(inst.br) + flow(inst.branch(<p>));
        x = CurrentThrough(<inst.p>) + CurrentThrough(hierarchicalPort) + a.potential.abstol;
        CurrentThrough(a, b) <+ x;
        CurrentThrough(bus[3]) <+ VoltageAt(bus[3]);
        potential(b): VoltageAt(a) == 0.0;
    end
endmodule
)"));
    NO_COMPILATION_ERRORS;

    size_t probes = 0, contributions = 0, attributes = 0;
    compilation.getRoot().visit(makeVisitor(
        [&](auto& v, const BranchAccessExpression& expr) {
            CHECK(expr.type->isFloating());
            CHECK(expr.isEquivalentTo(expr));
            probes++;
            v.visitDefault(expr);
        },
        [&](auto& v, const ContributionStatement& statement) {
            contributions++;
            v.visitDefault(statement);
        },
        [&](auto&, const NatureAttributeExpression& expr) {
            CHECK(expr.attribute.getValue().real() == 2e-6);
            attributes++;
        },
        [&](auto& v, const auto& node) { v.visitDefault(node); }));
    CHECK(probes == 16);
    CHECK(contributions == 4);
    CHECK(attributes == 1);
}

TEST_CASE("VAMS diagnoses invalid probes and contribution targets") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(declarations));
    compilation.addSyntaxTree(parseVams(R"(
module m;
    electrical a, b;
    voltage v;
    real x;
    analog begin
        x = CurrentThrough(v);
        x = VoltageAt(a, b, v);
        x = VoltageAt(x);
        x <+ 0.0;
    end
endmodule
)"));
    auto& diags = compilation.getAllDiagnostics();
    CHECK(std::ranges::count(diags, diag::UnknownAnalogAccess, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::BadAnalogAccessArguments, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::InvalidBranchTerminal, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::ExpectedContributionTarget, &Diagnostic::code) == 1);
}
