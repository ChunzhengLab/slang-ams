// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"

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
