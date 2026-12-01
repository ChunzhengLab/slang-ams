// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/Expression.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/vams/VamsParameters.h"

using namespace slang::ast;

TEST_CASE("VAMS parameter aliases apply instance overrides before range checks") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module device;
    aliasparam resistance = r;
    parameter real r = -1.0 from (0:inf) exclude [3.0:4.0];
    parameter real r2 = resistance;
    parameter string mode = "a" from '{"a", "b"} exclude '{"a"};
    aliasparam modeName = mode;
endmodule
module top;
    device #(.resistance(2.0), .modeName("b")) d();
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto& device = top.find<InstanceSymbol>("d").body;
    CHECK(device.find<ParameterSymbol>("r").getValue().real() == 2.0);
    CHECK(device.find<ParameterSymbol>("r2").getValue().real() == 2.0);
    CHECK(device.find<ParameterSymbol>("mode").getValue().str() == "b");
}

TEST_CASE("VAMS parameter ranges report overridden and excluded values") {
    auto codes = compileCodes(parseVams(R"(
module device;
    parameter real lower = -1.0;
    parameter real p = 0.0 from (lower:1.0] from [3.0:inf) exclude 4.0;
    parameter string mode = "a" from '{"a", "b"} exclude '{"forbidden"};
    parameter integer discrete = 4 from [2:4];
    aliasparam pAlias = p;
endmodule
module top;
    device #(.pAlias(4.0), .mode("c")) first();
    device #(.p(1.0), .discrete(2)) second();
    device third();
    defparam third.pAlias = 2.0;
endmodule
)"));
    CHECK(std::ranges::count(codes, diag::VamsParameterOutOfRange) == 3);
    CHECK(std::ranges::count(codes, diag::InvalidVamsParameterAlias) == 0);
}

TEST_CASE("VAMS parameter alias errors diagnose invalid and duplicate assignments") {
    auto codes = compileCodes(parseVams(R"(
module device;
    parameter real p = 0.0;
    real variableName;
    aliasparam a = p;
    aliasparam bad = variableName;
    aliasparam another = p;
    aliasparam another = p;
endmodule
module top;
    device #(.p(1.0), .a(2.0)) d();
endmodule
)"));
    CHECK(std::ranges::count(codes, diag::InvalidVamsParameterAlias) == 1);
    CHECK(std::ranges::count(codes, diag::DuplicateParamAssignment) == 1);
    CHECK(std::ranges::count(codes, diag::Redefinition) == 1);
}

TEST_CASE("VAMS hierarchy system parameter overrides are stored per instance") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module cell_model;
    aliasparam mult = $mfactor;
    aliasparam mirror = $vflip;
    real seen;
    initial seen = $mfactor;
endmodule
module grouped;
    cell_model #(.mult(6)) child();
endmodule
module card_body; aliasparam rotate = $angle; endmodule
paramset rotated card_body;
    aliasparam x = $xposition;
    .rotate = 90.0;
    .$xposition = 2.0;
endparamset
module top;
    localparam real multiplicity = 2.5;
    cell_model #(.$mfactor(multiplicity), .$xposition(-2), .$hflip(-1)) direct_inst();
    cell_model #(.mult(4), .mirror(-1), .$yposition(7)) alias_inst();
    cell_model array_inst[0:1]();
    cell_model untouched();
    grouped first_group();
    grouped second_group();
    defparam array_inst[1].$mfactor = multiplicity + 1, array_inst[1].mirror = -1;
    rotated from_card();
    rotated #(.x(7), .$hflip(-1)) overridden_card();
    defparam overridden_card.$angle = 45;
    rotated defparam_card();
    defparam defparam_card.x = -3;
endmodule
)"));
    NO_COMPILATION_ERRORS;

    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto check = [](const InstanceBodySymbol& body, std::string_view name, double value) {
        auto expr = vams::getSystemParameterOverride(body, name);
        REQUIRE(expr);
        REQUIRE(expr->getConstant());
        CHECK(expr->getConstant()->convertToReal().real() == value);
    };
    auto& direct = top.find<InstanceSymbol>("direct_inst").body;
    auto& aliased = top.find<InstanceSymbol>("alias_inst").body;
    check(direct, "$mfactor", 2.5);
    check(direct, "$xposition", -2.0);
    check(direct, "$hflip", -1.0);
    CHECK(vams::getSystemParameterOverride(direct, "$yposition") == nullptr);
    check(aliased, "$mfactor", 4.0);
    check(aliased, "$vflip", -1.0);
    check(aliased, "$yposition", 7.0);

    auto& array = top.find<InstanceArraySymbol>("array_inst");
    CHECK(vams::getSystemParameterOverride(array.elements[0]->as<InstanceSymbol>().body,
                                           "$mfactor") == nullptr);
    check(array.elements[1]->as<InstanceSymbol>().body, "$mfactor", 3.5);
    check(array.elements[1]->as<InstanceSymbol>().body, "$vflip", -1.0);
    CHECK(vams::getSystemParameterOverride(top.find<InstanceSymbol>("untouched").body,
                                           "$mfactor") == nullptr);
    auto& second = top.find<InstanceSymbol>("second_group");
    REQUIRE(second.getCanonicalBody());
    check(second.body.find<InstanceSymbol>("child").body, "$mfactor", 6.0);
    auto& fromCard = top.find<InstanceSymbol>("from_card").body;
    check(fromCard, "$angle", 90.0);
    check(fromCard, "$xposition", 2.0);
    auto& overridden = top.find<InstanceSymbol>("overridden_card").body;
    check(overridden, "$angle", 45.0);
    check(overridden, "$xposition", 7.0);
    check(overridden, "$hflip", -1.0);
    check(top.find<InstanceSymbol>("defparam_card").body, "$xposition", -3.0);
}

TEST_CASE("VAMS hierarchy system parameter overrides check aliases and values") {
    const auto declarations =
        "module leaf; aliasparam m = $mfactor; aliasparam scale = $mfactor; endmodule";
    const Counterexample cases[] = {
        {"3.4.7 named assignments cannot use the canonical name and an alias",
         "module top; leaf #(.$mfactor(1), .m(2)) a(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"3.4.7 named assignments cannot use two aliases",
         "module top; leaf #(.m(1), .scale(2)) a(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"3.4.7 named assignments and defparam share one canonical identity",
         "module top; leaf #(.m(1)) a(); defparam a.$mfactor = 2; endmodule",
         {diag::DuplicateParamAssignment}},
        {"3.4.7 defparam assignments cannot use two aliases",
         "module top; leaf a(); defparam a.m = 1, a.scale = 2; endmodule",
         {diag::DuplicateParamAssignment}},
        {"3.4.7 paramset assignments cannot use the canonical name and an alias",
         "paramset card leaf; .m = 1; .$mfactor = 2; endparamset "
         "module top; card a(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"9.18 multiplicity must be positive",
         "module top; leaf #(.m(0)) a(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"9.18 horizontal mirror must be 1 or -1",
         "module top; leaf a(); defparam a.$hflip = 1.5; endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"9.18 vertical mirror must be 1 or -1",
         "module top; leaf #(.$vflip(0)) a(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"9.18 angle must be less than 360 even in a paramset",
         "paramset card leaf; .$angle = 360; endparamset module top; card a(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"9.18 angle is nonnegative",
         "module top; leaf #(.$angle(-0.1)) a(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"9.18 position takes a real value",
         "module top; leaf #(.$xposition(\"left\")) a(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS missing system-parameter alias targets keep the parser diagnostic") {
    auto codes = compileCodes(parseVams("module leaf; aliasparam gain = ; endmodule"));
    CHECK(std::ranges::count(codes, diag::ExpectedIdentifier) == 1);
    CHECK(std::ranges::count(codes, diag::InvalidVamsParameterAlias) == 0);
}

TEST_CASE("VAMS parameter array ranges apply to each element") {
    const Counterexample cases[] = {
        {"disjoint ranges accept different elements",
         "module m; parameter real a[0:1] = '{1.0, 6.0} from [0:2] from [4:10]; endmodule",
         {}},
        {"out-of-range element is checked on a parameter override",
         "module sub; parameter real a[0:1] = '{1.0, 2.0} from [0:10]; endmodule "
         "module m; sub #(.a('{1.0, 11.0})) u(); endmodule",
         {diag::VamsParameterOutOfRange}},
        {"an exclusion still takes priority for each element",
         "module m; parameter real a[0:1] = '{1.0, 2.0} from [0:10] exclude 2.0; endmodule",
         {diag::VamsParameterOutOfRange}},
    };
    checkCounterexamples("", cases);
}
