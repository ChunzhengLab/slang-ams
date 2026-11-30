// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"

using namespace slang::ast;

TEST_CASE("VAMS math builtins evaluate constant expressions") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m;
    parameter real baseTen = log(1000);
    parameter real natural = ln(exp(2));
    parameter real other = min(8, max(-3, abs(-4))) + hypot(3, 4) + ln1p(expm1(0));
    parameter real fallback = $simparam("gmin", 1.5) from (0:inf);
    parameter real remainder = -5.5 % 2;
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& body = compilation.getRoot().find<InstanceSymbol>("m").body;
    CHECK(body.find<ParameterSymbol>("baseTen").getValue().real() == 3.0);
    CHECK(body.find<ParameterSymbol>("natural").getValue().real() == 2.0);
    CHECK(body.find<ParameterSymbol>("other").getValue().real() == 9.0);
    CHECK(body.find<ParameterSymbol>("fallback").getValue().real() == 1.5);
    CHECK(body.find<ParameterSymbol>("remainder").getValue().real() == -1.5);
}

TEST_CASE("VAMS bind analog operators, kernel functions, and event lists") {
    auto tree = SyntaxTree::fromFileInMemory(withKeywords("VAMS-2.3", R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; enddiscipline
module m(p);
    inout p;
    electrical p;
    parameter real gain = 2.0;
    real x;
    analog function real expm1;
        input yr;
        real yr;
        expm1 = yr + 1.0;
    endfunction
    analog begin
        @(initial_step("dc", "ac") or final_step or cross(V(p), 1) or above(V(p))
            or timer(1n, 1n) or absdelta(V(p), 1m)) x = 0.0;
        x = expm1(V(p)) + ln1p(2);
        x = idt(ddt(x, Voltage), 1.0) + laplace_nd(x, '{1.0}, '{1.0, 1u});
        x = noise_table_log('{1.0, 2.0}) + $limit(V(p), "pnjlim", $vt, 0.7);
        x = $temperature + $abstime + $simparam("gmin", 0.0) + $mfactor;
        if ($param_given(gain) != 0 || $port_connected(p) != 0 || analysis("ac", "dc") != 0)
            $bound_step(1n);
    end
endmodule
)"),
                                             SyntaxTree::getDefaultSourceManager());
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    NO_COMPILATION_ERRORS;
}

TEST_CASE("VAMS builtin calls diagnose wrong argument types and contexts") {
    auto codes = compileCodes(parseVams(R"(
module m;
    real x;
    analog begin
        x = ddt();
        x = laplace_np(x, 1.0, 2.0);
        x = white_noise(x, 3);
        @(initial_step(3)) x = 0.0;
        x = timer(1n);
    end
    analog initial x = ddt(1.0);
endmodule
)"));
    CHECK(std::ranges::count(codes, diag::BadSystemSubroutineArg) == 3);
    CHECK(std::ranges::count(codes, diag::AnalogEventOutsideControl) == 1);
    CHECK(std::ranges::count(codes, diag::AnalogConstructInRestrictedContext) == 1);
}
