// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"

using namespace slang::ast;

TEST_CASE("VAMS analog blocks bind legacy analog functions") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m;
    parameter real gain = 1.5;
    real x, y;
    integer init;
    analog function multiply;
        input a;
        output b;
        real a, b;
        begin
            b = gain * a;
            multiply = b;
        end
    endfunction
    analog function integer inc;
        input i;
        integer i;
        return i + 1;
    endfunction
    analog initial init = inc(2);
    analog x = multiply(x, y);
endmodule
)"));
    NO_COMPILATION_ERRORS;

    auto& body = compilation.getRoot().find<InstanceSymbol>("m").body;
    auto& function = body.find<SubroutineSymbol>("multiply");
    CHECK(function.getReturnType().isFloating());
    REQUIRE(function.getArguments().size() == 2);
    CHECK(function.getArguments()[1]->direction == ArgumentDirection::Out);
    auto blocks = body.membersOfType<ProceduralBlockSymbol>();
    auto it = blocks.begin();
    REQUIRE(it != blocks.end());
    CHECK(it->procedureKind == ProceduralBlockKind::AnalogInitial);
    REQUIRE(++it != blocks.end());
    CHECK(it->procedureKind == ProceduralBlockKind::Analog);
}

TEST_CASE("VAMS analog function and analog initial restrictions") {
    auto codes = compileCodes(parseVams(R"(
module m;
    real nonlocal, x;
    analog function real f;
        input a;
        real a;
        begin : named
            f = a + nonlocal;
        end
    endfunction
    analog initial @(initial_step) x = 1.0;
    initial x = f(1.0);
endmodule
)"));
    CHECK(std::ranges::count(codes, diag::AnalogConstructInRestrictedContext) == 2);
    CHECK(std::ranges::count(codes, diag::AnalogFunctionNonlocalVariable) == 1);
    CHECK(std::ranges::count(codes, diag::AnalogCallInDigitalContext) == 1);
}

TEST_CASE("VAMS legacy analog function directions are declared once") {
    const Counterexample cases[] = {
        {"4.7.1 a type declaration completes a direction declaration",
         "module m; analog function real f; input x; real x; f = x; endfunction endmodule",
         {}},
        {"4.7.1 a repeated direction is the only error",
         "module m; analog function real f; input x; input x; real x; f = x; endfunction endmodule",
         {diag::DuplicateAnalogArgumentDirection}},
        {"4.7.1 a duplicate in the same list is also a direction error",
         "module m; analog function real f; input x, x; real x; f = x; endfunction endmodule",
         {diag::DuplicateAnalogArgumentDirection}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS analog for loops over genvars are unrolled") {
    // Each iteration sees the genvar as a constant, so V(in[i]) is a valid
    // access of one element of the bus [5.9.3, 4.4].
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; enddiscipline
module dac(out, in);
    output out; input [0:3] in;
    electrical out; electrical [0:3] in;
    genvar i;
    real level;
    analog begin
        level = 0;
        for (i = 0; i < 4; i = i + 1)
            if (V(in[i]) > 0.5) level = level + 1.0 / (1 << i);
        V(out) <+ level;
    end
endmodule
)"));
    NO_COMPILATION_ERRORS;

    std::vector<int32_t> values;
    compilation.getRoot().visit(makeVisitor([&](auto& visitor, const BlockStatement& block) {
        if (block.blockSymbol) {
            if (auto genvar = block.blockSymbol->find("i"))
                values.push_back(*genvar->as<ParameterSymbol>().getValue().integer().as<int32_t>());
        }
        visitor.visitDefault(block);
    }));
    CHECK(values == std::vector<int32_t>{0, 1, 2, 3});
}
