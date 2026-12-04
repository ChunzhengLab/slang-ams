// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/vams/ParamsetSymbol.h"
#include "slang/ast/vams/VamsCompilation.h"

using namespace slang::ast;

TEST_CASE("VAMS paramset chains supply module parameters and effective outputs") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module core(inout wire terminal);
    parameter real gain = 1.0 from (0:inf);
    (* units = "V" *) real sample;
    (* desc = "base" *) real hidden, replace;
endmodule
paramset inner core;
    parameter real size = 2.0;
    (* units = "V" *) real amplified;
    real hidden;
    (* desc = "replacement" *) real replace;
    .gain = size * 2.0;
    .sample = size;
    amplified = .sample * 2.0;
    replace = .replace + 1.0;
endparamset
paramset outer inner;
    parameter real width = 3.0;
    aliasparam w = width;
    .size = width + 1.0;
    .$mfactor = 2.0;
endparamset
module top;
    wire x;
    outer #(.w(4.0)) chosen(.terminal(x));
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& root = compilation.getRoot();
    REQUIRE(root.topInstances.size() == 1);
    auto& inst = root.topInstances[0]->body.find<InstanceSymbol>("chosen");
    CHECK(inst.getDefinition().name == "core");
    CHECK(inst.body.find<ParameterSymbol>("gain").getValue().real() == 10.0);
    REQUIRE(inst.body.paramset);
    auto& card = *inst.body.paramset;
    CHECK(card.find<ParameterSymbol>("width").getValue().real() == 4.0);
    CHECK(card.declaration == compilation.getVamsState().getParamsets("outer").front());
    REQUIRE(card.associatedParamset);
    CHECK(card.associatedParamset->find<ParameterSymbol>("size").getValue().real() == 5.0);
    REQUIRE(card.outputs.size() == 3);
    CHECK(std::ranges::any_of(card.outputs, [](const auto& output) {
        return output.variable->name == "amplified";
    }));
    CHECK(std::ranges::none_of(card.outputs, [](const auto& output) {
        return output.variable->name == "hidden";
    }));
    CHECK(std::ranges::any_of(card.outputs, [&](const auto& output) {
        return output.variable == card.associatedParamset->find("replace");
    }));
    CHECK(std::ranges::any_of(card.outputs, [](const auto& output) {
        return output.variable->name == "sample" && output.assignment;
    }));
    REQUIRE(card.systemParameters.size() == 1);
    CHECK(card.systemParameters.front().first == "$mfactor");
}

TEST_CASE("VAMS paramset selection uses range, override count, and port names") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module smallDevice(input wire x); parameter integer id = 0; endmodule
module largeDevice(input wire x, input wire y); parameter integer id = 0; endmodule
paramset card smallDevice; parameter integer n = 1 from [0:3]; .id = 1; endparamset
paramset card largeDevice; parameter integer n = 4 from [4:9]; .id = 2; endparamset
paramset card largeDevice; parameter integer n = 1 from [0:3], extra = 0; .id = 3; endparamset
module top;
    wire x, y;
    card #(.n(2)) first(.x(x));
    card #(6) second(x, y);
    card #(2) third(.x(x), .y(y));
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().topInstances[0]->body;
    auto value = [&](std::string_view name) {
        return top.find<InstanceSymbol>(name).body.find<ParameterSymbol>("id").getValue().integer();
    };
    CHECK(value("first") == 1);
    CHECK(value("second") == 2);
    CHECK(value("third") == 3);
}

TEST_CASE("VAMS paramset counterexamples") {
    const Counterexample cases[] = {
        {"missing associated module [6.4]",
         "paramset card missing; parameter real p = 1.0; .p = p; endparamset",
         {diag::InvalidParamsetTarget}},
        {"cycle [6.4]",
         "paramset a b; parameter real k = 1; .k = k; endparamset "
         "paramset b a; parameter real k = 1; .k = k; endparamset module top; a inst(); endmodule",
         {diag::RecursiveParamset}},
        {"ambiguity [6.4.2]",
         "paramset a core; parameter real unused = 0; .p = 1.0; endparamset paramset a core; "
         "parameter real unused = 0; .p = 2.0; endparamset "
         "module top; a inst(); endmodule",
         {diag::AmbiguousParamset}},
        {"out-of-range instance parameter [6.4.2]",
         "paramset a core; parameter real p = 1.0 from (0:inf); .p = p; endparamset "
         "module top; a #(.p(0.0)) inst(); endmodule",
         {diag::NoMatchingParamset}},
        {"unknown override [6.4.2]",
         "paramset a core; parameter real unused = 0; .p = 1.0; endparamset "
         "module top; a #(.missing(1.0)) inst(); endmodule",
         {diag::NoMatchingParamset}},
        {"type parameter [6.4]",
         "paramset a core; parameter reg p = 0; .p = p; endparamset",
         {diag::InvalidParamsetDeclaration}},
        {"defparam under the selected module [6.3.1]",
         "module wrapper; parameter real g = 1; core dut(); defparam dut.p = 2.0; endmodule "
         "paramset a wrapper; parameter real k = 1; .g = k; endparamset "
         "module top; a inst(); endmodule",
         {diag::DefparamUnderParamset}},
        {"local paramset parameter cannot be overridden",
         "paramset a core; localparam real scale = 1.0; .p = scale; endparamset "
         "module top; a inst(); defparam inst.scale = 2.0; endmodule",
         {diag::DefParamLocal}},
        {"paramset variable used as a parameter value [6.4.1]",
         "paramset a core; real signalValue = 2.0; .p = signalValue; endparamset "
         "module top; a inst(); endmodule",
         {diag::ConstEvalNonConstVariable}},
        {"paramset selects by its own ranges before checking module ranges [6.4.2]",
         "paramset a core; parameter real q = 1.0 from (0:inf); .p = -q; endparamset "
         "module top; a inst(); endmodule",
         {diag::VamsParameterOutOfRange}},
        {"named block in paramset statement [6.4.1]",
         "paramset a core; real v; .p = 1.0; begin : label v = 2.0; end endparamset "
         "module top; a inst(); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"event control in paramset statement [6.4.1]",
         "paramset a core; real v; .p = 1.0; @(initial_step) v = 2.0; endparamset "
         "module top; a inst(); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"paramset local variable assignments can be looped",
         "paramset a core; integer n; .p = 1.0; repeat (2) n = 1; endparamset "
         "module top; a inst(); endmodule",
         {}},
        {"paramset parameter assignments cannot be looped",
         "paramset a core; parameter real unused = 0; repeat (2) .p = 1.0; endparamset",
         {diag::InvalidParamsetAssignmentStatement}},
        {"unknown assignment [6.4.1]",
         "paramset a core; parameter real unused = 0; .missing = 1.0; endparamset module top; a "
         "inst(); endmodule",
         {diag::UnknownParamsetAssignment}},
        {"unknown output [6.4.3]",
         "paramset a core; real out; out = .missing; endparamset "
         "module top; a inst(); endmodule",
         {diag::UnknownParamsetOutput}},
    };
    checkCounterexamples("module core; parameter real p = 1.0 from (0:inf); endmodule", cases);
}

TEST_CASE("VAMS paramset parameter assignments keep the last assignment on the selected path") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module leaf;
    parameter real gain = 0.0;
endmodule
paramset card leaf;
    parameter integer mode = 0;
    if ($param_given(mode)) begin
        .gain = 1.0;
        .gain = 2.0;
    end
    else
        .gain = 3.0;
endparamset
paramset by_case leaf;
    parameter integer mode = 0;
    case (mode)
        2, 3: .gain = 4.0;
        default: .gain = 5.0;
    endcase
endparamset
module top;
    card defaults();
    card #(.mode(0)) selected();
    by_case #(.mode(2)) match();
    by_case fallback();
endmodule
)"));
    auto& diagnostics = compilation.getAllDiagnostics();
    CHECK(std::ranges::none_of(diagnostics, &Diagnostic::isError));
    CHECK(std::ranges::count(diagnostics, diag::VamsParamsetReassignment, &Diagnostic::code) == 1);
    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto gain = [&](std::string_view name) {
        return top.find<InstanceSymbol>(name).body.find<ParameterSymbol>("gain").getValue().real();
    };
    CHECK(gain("defaults") == 3.0);
    CHECK(gain("selected") == 2.0);
    CHECK(gain("match") == 4.0);
    CHECK(gain("fallback") == 5.0);
}

TEST_CASE("VAMS paramset assignment warning follows possible paths") {
    const Counterexample cases[] = {
        {"6.4.1 sequential reassignment warns even for an uninstantiated paramset",
         "paramset card leaf; parameter real unused = 0; .gain = 1.0; .gain = 2.0; endparamset",
         {diag::VamsParamsetReassignment}},
        {"6.4.1 alternatives do not assign twice",
         "paramset card leaf; parameter integer s = 0; "
         "if (s) .gain = 1.0; else .gain = 2.0; endparamset "
         "module top; card u(); endmodule",
         {}},
        {"6.4.1 a subsequent assignment can repeat one made in a conditional",
         "paramset card leaf; parameter integer s = 0; if (s) .gain = 1.0; "
         ".gain = 2.0; endparamset",
         {diag::VamsParamsetReassignment}},
        {"6.4.1 a condition selecting a parameter assignment is evaluated at elaboration",
         "paramset card leaf; integer variable = 1; if (variable) .gain = 1.0; "
         "endparamset module top; card u(); endmodule",
         {diag::ConstEvalNonConstVariable}},
    };
    checkCounterexamples("module leaf; parameter real gain = 0.0; endmodule", cases,
                         [](std::string_view source) {
                             Compilation compilation;
                             compilation.addSyntaxTree(parseVams(source));
                             std::vector<DiagCode> codes;
                             for (auto& diag : compilation.getAllDiagnostics()) {
                                 if (diag.isError() || diag.code == diag::VamsParamsetReassignment)
                                     codes.push_back(diag.code);
                             }
                             return codes;
                         });
}

TEST_CASE("VAMS paramset selection ranks ranged locals before unused ports") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module one(output wire x); parameter integer id = 0; endmodule
module two(output wire x, output wire y); parameter integer id = 0; endmodule
paramset chooseRange one;
    parameter integer n = 1;
    .id = 1;
endparamset
paramset chooseRange two;
    parameter integer n = 1;
    localparam integer active = n from [1:3];
    .id = 2;
endparamset
paramset choosePort one; parameter real unused = 0; .id = 3; endparamset
paramset choosePort two; parameter real unused = 0; .id = 4; endparamset
module top;
    wire a, b, c;
    chooseRange #(1) ranged(.x(a));
    chooseRange #(4) fallback(.x(b));
    choosePort fewest(.x(c));
endmodule
)"));
    auto& diags = compilation.getAllDiagnostics();
    CHECK(std::ranges::none_of(diags, &Diagnostic::isError));
    auto& top = compilation.getRoot().topInstances[0]->body;
    auto value = [&](std::string_view name) {
        return top.find<InstanceSymbol>(name).body.find<ParameterSymbol>("id").getValue().integer();
    };
    CHECK(value("ranged") == 2);
    CHECK(value("fallback") == 1);
    CHECK(value("fewest") == 3);
}

TEST_CASE("VAMS paramset constants can reference another module's local parameter") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module settings;
    localparam real scale = 4.0;
endmodule
module implementation;
    parameter real gain = 1.0;
endmodule
paramset scaled implementation;
    parameter real nominal = 2.0;
    .gain = settings.scale * nominal;
endparamset
module top;
    scaled inst();
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& body = compilation.getRoot().find<InstanceSymbol>("top").body;
    CHECK(body.find<InstanceSymbol>("inst").body.find<ParameterSymbol>("gain").getValue().real() ==
          8.0);
}

TEST_CASE("VAMS unknown paramset targets follow the unknown instance policy") {
    Bag options;
    CompilationOptions compileOptions;
    compileOptions.flags |= CompilationFlags::IgnoreUnknownModules;
    options.set(compileOptions);
    Compilation compilation(options);
    compilation.addSyntaxTree(parseVams(R"(
module leaf;
    parameter integer width = 0;
endmodule
paramset missing absent_module;
    parameter integer ignored = undefined_default;
    .width = ignored;
endparamset
paramset outer missing;
    parameter integer k = 2;
    .ignored = k;
endparamset
paramset overloaded unavailable;
    parameter integer width = undefined_default;
    .width = width;
endparamset
paramset overloaded leaf;
    parameter integer width = 5;
    .width = width;
endparamset
module top;
    outer a();
    overloaded b();
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto unresolved = top.find("a");
    REQUIRE(unresolved);
    CHECK(unresolved->kind == SymbolKind::UninstantiatedDef);
    auto& known = top.find<InstanceSymbol>("b").body;
    CHECK(known.find<ParameterSymbol>("width").getValue().integer() == 5);

    Compilation invalid(options);
    invalid.addSyntaxTree(SyntaxTree::fromFileInMemory("interface ifc; endinterface",
                                                       SyntaxTree::getDefaultSourceManager()));
    invalid.addSyntaxTree(parseVams(R"(
paramset bad ifc; parameter integer w = 1; .width = w; endparamset
module m; bad b(); endmodule
)"));
    std::vector<DiagCode> errors;
    for (auto& diag : invalid.getAllDiagnostics()) {
        if (diag.isError())
            errors.push_back(diag.code);
    }
    CHECK(errors == std::vector<DiagCode>{diag::InvalidParamsetTarget});
}

TEST_CASE("VAMS paramset defparam overrides select an overload for each instance") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module low; parameter real result = 0.0; endmodule
module high; parameter real result = 0.0; endmodule
paramset card low;
    parameter real setting = 1.0 from [0:3];
    aliasparam s = setting;
    .result = setting;
endparamset
paramset card high;
    parameter real setting = 5.0 from (3:10];
    aliasparam s = setting;
    .result = setting * 2.0;
endparamset
module top;
    card #(.setting(2.0)) u[0:1]();
    defparam u[1].setting = 5.0;
    card #(.setting(-1.0)) rescued();
    defparam rescued.setting = 5.0;
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& elements = compilation.getRoot().topInstances[0]->body.find<InstanceArraySymbol>("u");
    REQUIRE(elements.elements.size() == 2);
    auto& first = elements.elements[0]->as<InstanceSymbol>();
    auto& second = elements.elements[1]->as<InstanceSymbol>();
    CHECK(first.getDefinition().name == "low");
    CHECK(first.body.find<ParameterSymbol>("result").getValue().real() == 2.0);
    CHECK(second.getDefinition().name == "high");
    CHECK(second.body.find<ParameterSymbol>("result").getValue().real() == 10.0);
    auto& rescued = compilation.getRoot().topInstances[0]->body.find<InstanceSymbol>("rescued");
    CHECK(rescued.getDefinition().name == "high");
    CHECK(rescued.body.find<ParameterSymbol>("result").getValue().real() == 10.0);
}

TEST_CASE("VAMS paramset statistical expressions use deterministic nominal values") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module companion;
    localparam real shift = $rdist_normal(1, 2.0, 0.1, "instance");
endmodule
module core;
    parameter real p = 0.0;
    parameter integer sample = 42;
endmodule
paramset card core;
    parameter integer seed = 13;
    localparam real nominal = $rdist_uniform(seed, 1.0, 3.0, "global");
    .p = companion.shift + nominal + $rdist_erlang(seed, 2, 3.0);
    .sample = $arandom(seed);
endparamset
module top; card u(); endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& body =
        compilation.getRoot().find<InstanceSymbol>("top").body.find<InstanceSymbol>("u").body;
    CHECK(body.find<ParameterSymbol>("p").getValue().real() == 7.0);
    CHECK(body.find<ParameterSymbol>("sample").getValue().integer() == 0);

    const Counterexample cases[] = {
        {"6.4.1 statistical inputs in a parameter assignment must be constant",
         "module leaf; parameter real p = 0.0; endmodule "
         "paramset p leaf; real mean; .p = $rdist_normal(1, mean, 1.0); endparamset "
         "module m; p u(); endmodule",
         {diag::ConstEvalNonConstVariable}},
    };
    checkCounterexamples("", cases);
}
