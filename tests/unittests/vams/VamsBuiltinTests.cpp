// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"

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

TEST_CASE("VAMS system math preserves integer and real results") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m;
    localparam magnitude = $abs(-9);
    localparam lower = $min(-4, 2);
    localparam upper = $max(64'sd9007199254740993, 64'sd9007199254740992);
    localparam mixed = $max(2.5, 2);
    localparam absolute_real = $abs(-2.5);
    localparam round_trip = $ln1p($expm1(0.125));
    real digital_value, analog_value;
    initial digital_value = $expm1($ln1p(2.5));
    analog analog_value = $max($abs(-2.0), $ln1p(1.0));
endmodule
)"));
    NO_COMPILATION_ERRORS;

    auto& body = compilation.getRoot().find<InstanceSymbol>("m").body;
    auto value = [&](std::string_view name) -> const ConstantValue& {
        return body.find<ParameterSymbol>(name).getValue();
    };
    CHECK(value("magnitude").integer() == 9);
    CHECK(value("lower").integer() == -4);
    CHECK(value("upper").integer().as<int64_t>() == 9'007'199'254'740'993LL);
    CHECK(value("mixed").real() == 2.5);
    CHECK(value("absolute_real").real() == 2.5);
    CHECK(withinUlp(value("round_trip").real(), 0.125));
}

TEST_CASE("VAMS system math rejects nonnumeric operands") {
    const Counterexample cases[] = {
        {"4.3.1 absolute value requires a numeric operand",
         "module m; localparam bad = $abs(\"text\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"4.3.1 both minimum operands are numeric",
         "module m; localparam bad = $min(1, \"text\"); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"4.3.1 exponential requires one operand",
         "module m; localparam bad = $expm1(); endmodule",
         {diag::TooFewArguments}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS constant binding queries distinguish otherwise identical instances") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module probe(input wire p, input integer fallback = 5);
    parameter real gain = 2.0;
    localparam given = $param_given(gain);
    localparam integer connected = $port_connected(p);
    localparam integer default_connected = $port_connected(fallback);
    generate
        if ($param_given(gain)) begin : explicit_gain
            localparam integer chosen = 1;
        end
        if ($port_connected(p)) begin : wired
            localparam integer chosen = 1;
        end
        case ($param_given(gain))
            1: begin : selected_case
                localparam integer chosen = 1;
            end
            default: begin : default_case
                localparam integer chosen = 0;
            end
        endcase
    endgenerate
endmodule
module top;
    wire node;
    probe untouched(.p());
    probe #(.gain(2.0)) wired_override(.p(node));
    probe patched(.p());
    defparam patched.gain = 2.0;
endmodule
)"));
    auto& diags = compilation.getAllDiagnostics();
    INFO(report(diags));
    REQUIRE(std::ranges::none_of(diags, &Diagnostic::isError));

    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto check = [&](std::string_view name, bool given, bool connected) {
        auto& instance = top.find<InstanceSymbol>(name);
        auto& body = instance.body;
        CHECK(body.find<ParameterSymbol>("given").getValue().integer() == int(given));
        CHECK(body.find<ParameterSymbol>("connected").getValue().integer() == int(connected));
        CHECK(body.find<ParameterSymbol>("default_connected").getValue().integer() == 0);
        CHECK(body.find<GenerateBlockSymbol>("explicit_gain").isUninstantiated == !given);
        CHECK(body.find<GenerateBlockSymbol>("wired").isUninstantiated == !connected);
        CHECK(body.find<GenerateBlockSymbol>("selected_case").isUninstantiated == !given);
        CHECK(instance.getCanonicalBody() == nullptr);
    };
    check("untouched", false, false);
    check("wired_override", true, true);
    check("patched", true, false);
}

TEST_CASE("VAMS binding queries reject digital behavior and invalid arguments") {
    const Counterexample cases[] = {
        {"Table 9-16 binding queries are unavailable in digital procedural code",
         "module m; parameter integer p = 1; integer r; initial r = $param_given(p); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"Table 9-16 port queries are unavailable in digital continuous assignments",
         "module m(input wire p); wire r; assign r = $port_connected(p); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"9.19 the argument must name a parameter of the current scope",
         "module m; localparam val = $param_given(1); endmodule",
         {diag::BadSystemSubroutineArg}},
        {"9.19 an internal net is not a port",
         "module m; wire n; localparam val = $port_connected(n); endmodule",
         {diag::BadSystemSubroutineArg}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS port queries can determine the type of the queried port") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module leaf #(parameter integer connected = $port_connected(p))
            (input wire [connected:0] p);
endmodule
module top;
    wire [1:0] data;
    leaf has_port(.p(data));
    leaf no_port(.p());
endmodule
)"));
    auto& diags = compilation.getAllDiagnostics();
    INFO(report(diags));
    REQUIRE(std::ranges::none_of(diags, &Diagnostic::isError));

    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto width = [&](std::string_view name) {
        auto port = top.find<InstanceSymbol>(name).body.findPort("p");
        REQUIRE(port);
        return port->as<PortSymbol>().getType().getBitWidth();
    };
    CHECK(width("has_port") == 2);
    CHECK(width("no_port") == 1);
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
         "module c; parameter real k = 1; endmodule "
         "paramset p c; parameter real g = 1; .k = g; endparamset",
         {diag::TooManyArguments}},
        {"9.13 runtime samples require a simulator",
         "module m; localparam real n = $rdist_normal(1, 0, 1); endmodule",
         {diag::SysFuncNotConst}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS file debug uses file display argument rules") {
    const Counterexample cases[] = {
        {"file debug accepts a descriptor and formatted arguments",
         "module m; integer fd; analog $fdebug(fd, \"x=%g\", 1.0); endmodule",
         {}},
        {"file debug requires an integral descriptor",
         "module m; real fd; analog $fdebug(fd, \"x\"); endmodule",
         {diag::BadSystemSubroutineArg}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS analog task and operator restrictions") {
    const Counterexample cases[] = {
        {"stop cannot be called from analog initial",
         "module m; analog initial $stop; endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"stop can be called from a regular analog process",
         "module m; analog $stop; endmodule",
         {}},
        {"bound_step rejects a negative constant",
         "module m; analog $bound_step(-1.0); endmodule",
         {diag::VamsBoundStepNegative}},
        {"bound_step permits zero and a runtime real argument",
         "module m; real step; analog begin $bound_step(0.0); $bound_step(step); end endmodule",
         {}},
        {"custom limiting functions cannot write to their arguments",
         "module m(p); inout p; electrical p; real v; "
         "analog function real limiting; input x; output y; real x, y; "
         "begin y = x; limiting = x; end endfunction "
         "analog v = $limit(V(p), limiting); endmodule",
         {diag::VamsLimitOutputArgument}},
        {"a custom limiting function can take an input argument",
         "module m(p); inout p; electrical p; real v; "
         "analog function real limiting; input x; real x; limiting = x; endfunction "
         "analog v = $limit(V(p), limiting); endmodule",
         {}},
    };
    checkCounterexamples(R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; domain continuous; enddiscipline
)",
                         cases);
}
