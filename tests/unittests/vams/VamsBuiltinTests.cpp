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

TEST_CASE("VAMS statistical functions bind in analog and digital processes") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module analog_user;
    integer seed, random_word;
    parameter integer initial_seed = 7;
    real sample, bound;
    analog begin
        random_word = $arandom(seed);
        sample = $rdist_normal(seed, 0, 1.0);
        sample = $rdist_uniform(seed, -bound, bound);
        sample = $rdist_exponential(initial_seed, 2.5);
        sample = $rdist_poisson(-4, 3.0);
    end
endmodule
module digital_user;
    integer seed, sample;
    real result, degrees;
    initial begin
        sample = $arandom;
        sample = $arandom(seed);
        sample = $arandom(19);
        result = $rdist_chi_square(seed, degrees);
        result = $rdist_t(seed, 3.0);
        result = $rdist_erlang(seed, 2, 4.0);
    end
endmodule
)"));
    NO_COMPILATION_ERRORS;

    size_t arandomCalls = 0;
    size_t distributionCalls = 0;
    size_t inoutSeeds = 0;
    auto visitor = makeVisitor([&](auto& self, const CallExpression& call) {
        REQUIRE(call.isSystemCall());
        if (call.getSubroutineName() == "$arandom") {
            CHECK(call.type->isMatching(compilation.getIntType()));
            CHECK(call.type->isSigned());
            CHECK(call.type->getBitWidth() == 32);
            arandomCalls++;
        }
        else {
            CHECK(call.type->isMatching(compilation.getRealType()));
            distributionCalls++;
        }

        if (call.hasOutputArgs()) {
            REQUIRE(call.arguments().size() >= 1);
            auto seed = call.arguments().front()->getSymbolReference();
            REQUIRE(seed);
            CHECK(seed->name == "seed");
            inoutSeeds++;
        }
        self.visitDefault(call);
    });
    compilation.getRoot().find<InstanceSymbol>("analog_user").body.visit(visitor);
    compilation.getRoot().find<InstanceSymbol>("digital_user").body.visit(visitor);
    CHECK(arandomCalls == 4);
    CHECK(distributionCalls == 7);
    CHECK(inoutSeeds == 7);

    // Pure SystemVerilog should still report these Verilog-AMS names as unknown.
    auto codes = compileCodes(SyntaxTree::fromText(
        "module sv; initial $display($arandom(), $rdist_normal(1, 0, 1)); endmodule"));
    CHECK(std::ranges::count(codes, diag::UnknownSystemName) == 2);
}

TEST_CASE("VAMS statistical function argument checks and runtime evaluation") {
    const Counterexample cases[] = {
        {"9.13.1 $arandom accepts at most one runtime argument",
         "module m; integer n; initial n = $arandom(1, 2); endmodule",
         {diag::TooManyArguments}},
        {"9.13.2 a distribution requires all of its inputs",
         "module m; real n; analog n = $rdist_normal(1, 0.0); endmodule",
         {diag::TooFewArguments}},
        {"9.13.2 the seed must have an integral type",
         "module m; real n; initial n = $rdist_t(1.5, 2.0); endmodule",
         {diag::VamsDistributionSeed}},
        {"9.13.1 a computed nonconstant value cannot be a seed",
         "module m; integer n, seed; initial n = $arandom(seed + 1); endmodule",
         {diag::VamsDistributionSeed}},
        {"9.13.2 a net is not a seed variable",
         "module m; real n; wire seed; initial n = $rdist_t(seed, 2); endmodule",
         {diag::VamsDistributionSeed}},
        {"9.13.2 a seed variable must be writable",
         "`begin_keywords \"1800-2017\"\n"
         "package seeds; const integer seed = 1; endpackage\n"
         "`end_keywords\n"
         "module m; real n; initial n = $rdist_t(seeds::seed, 2); endmodule",
         {diag::AssignmentToConstVar}},
        {"9.13.1 a Monte Carlo qualifier cannot be used as a seed",
         "module m; integer n; initial n = $arandom(\"global\"); endmodule",
         {diag::VamsDistributionSeed}},
        {"9.13.2 distribution inputs other than the seed are numeric",
         "module m; real n; analog n = $rdist_poisson(1, \"mean\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"9.13.2 the lower uniform bound must be strictly smaller than the upper bound",
         "module m; real n; analog n = $rdist_uniform(1, 4.0, 4); endmodule",
         {diag::VamsDistributionBounds}},
        {"9.13.2 the mean for the exponential distribution must be positive",
         "module m; real n; initial n = $rdist_exponential(1, -0.25); endmodule",
         {diag::ValueMustBePositive}},
        {"9.13.2 both Erlang shape arguments must be positive",
         "module m; real n; initial n = $rdist_erlang(1, 2, 0); endmodule",
         {diag::ValueMustBePositive}},
        {"9.13.2 a Monte Carlo qualifier is outside the runtime signature",
         "module m; real n; initial n = $rdist_normal(1, 0, 1, \"instance\"); endmodule "
         "paramset p m; endparamset",
         {diag::TooManyArguments}},
        {"9.13 runtime samples require a simulator",
         "module m; localparam real n = $rdist_normal(1, 0, 1); endmodule",
         {diag::SysFuncNotConst}},
    };
    checkCounterexamples("", cases);
}
