// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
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

TEST_CASE("VAMS table models and legacy vectors bind with real array operands") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module table_user;
    real sample, result, digital_result;
    real coordinates[0:2];
    real values[0:2];
    real matrix[0:2][0:1];
    parameter string filename = "table.dat";
    initial begin
        digital_result = $table_model(sample, filename, "1CL;2");
        digital_result = $table_model(sample, sample, sample, filename, "C, , 3");
    end
    analog begin
        result = $table_model(sample, coordinates, values);
        result = $table_model(sample, matrix);
        result = $table_model(sample, {1.0, 2.0}, {3, 4});
        result = laplace_nd(sample, {1}, {2.0, 3.0});
        result = zi_nd(sample, {1}, {1, 2}, 1n);
        result = noise_table({1, 2.0, 3, 4.0});
    end
endmodule
)"));
    NO_COMPILATION_ERRORS;

    size_t tables = 0;
    size_t arrays = 0;
    auto visitor = makeVisitor([&](auto& self, const CallExpression& call) {
        if (call.getSubroutineName() == "$table_model")
            tables++;
        for (auto arg : call.arguments()) {
            if (arg->kind != ExpressionKind::Concatenation)
                continue;
            REQUIRE(arg->type->isUnpackedArray());
            CHECK(arg->type->getArrayElementType()->isFloating());
            arrays++;
        }
        self.visitDefault(call);
    });
    compilation.getRoot().find<InstanceSymbol>("table_user").body.visit(visitor);
    CHECK(tables == 5);
    CHECK(arrays == 7);
}

TEST_CASE("VAMS table model argument checks and runtime evaluation") {
    const Counterexample cases[] = {
        {"9.21 table data must follow the numeric lookup inputs",
         "module m; real result; initial result = $table_model(1.0, 2.0); endmodule",
         {diag::VamsTableData}},
        {"9.21 array sources include a dependent column",
         "module m; real result; analog result = $table_model(1.0, {1.0, 2.0}); endmodule",
         {diag::VamsTableData}},
        {"9.21 the control string must follow the interpolation grammar",
         "module m; real result; analog result = $table_model(1.0, \"file.dat\", \"4LL;0\"); "
         "endmodule",
         {diag::VamsTableControl}},
        {"9.21 table model data is a runtime operation",
         "module m; localparam real result = $table_model(1.0, \"file.dat\"); endmodule",
         {diag::SysFuncNotConst}},
    };
    checkCounterexamples("", cases);
}
