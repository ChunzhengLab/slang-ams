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
    parameter real r2 = r;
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
         "paramset card leaf; parameter real unused = 0; .m = 1; .$mfactor = 2; endparamset "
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
         "paramset card leaf; parameter real unused = 0; .$angle = 360; endparamset module top; "
         "card a(); endmodule",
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

TEST_CASE("VAMS parameter type and range restrictions") {
    const Counterexample cases[] = {
        {"explicit real rejects a string",
         R"(module m; parameter real r = "abc"; endmodule)",
         {diag::VamsParameterStringConversion}},
        {"an inferred real also rejects a quoted override",
         R"(module child; parameter base = 1.0, r = base; endmodule
            module m; child #(.r("abc")) u(); endmodule)",
         {diag::VamsParameterStringConversion}},
        {"an inferred real also rejects a defparam string override",
         R"(module child; parameter r = 1.0; endmodule
            module m; child u(); defparam u.r = "abc"; endmodule)",
         {diag::VamsParameterStringConversion}},
        {"numeric and string overrides keep their original categories",
         R"(module child; parameter r = 1.0; parameter string mode = "a"; endmodule
            module m; child #(.r(2), .mode("b")) u(); endmodule)",
         {}},
        {"unbound numeric connect-module parameters are not string literals",
         "connectmodule child; parameter real base = 2.0, derived = base / 2; "
         "parameter integer count = 4; parameter real scaled = count + 1; endmodule",
         {}},
        {"intervals require a smaller lower bound",
         "module m; parameter real r = 1.0 from [1:1]; endmodule",
         {diag::InvalidVamsParameterRange}},
        {"equal infinite endpoints are also invalid",
         "module m; parameter real r = 1.0 from [inf:inf]; endmodule",
         {diag::InvalidVamsParameterRange}},
        {"a scalar without brackets can be excluded",
         "module m; parameter real r = 1.0 from [1:2] exclude 2.0; endmodule",
         {}},
        {"a scalar without brackets cannot be included",
         "module m; parameter real r = 1.0 from 1.0; endmodule",
         {diag::InvalidVamsParameterRange}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS parameter aliases can override a parameter and cannot be read by an equation") {
    const Counterexample cases[] = {
        {"equations use the original parameter name",
         "module m; parameter real r = 1.0; aliasparam res = r; real x; "
         "analog x = res; endmodule",
         {diag::VamsParameterAliasReference}},
        {"hierarchical equations cannot use an alias either",
         "module top; leaf u(); real x; analog x = u.res; endmodule",
         {diag::VamsParameterAliasReference}},
        {"the original parameter name is valid in both domains",
         "module m; parameter real r = 1.0; aliasparam res = r; real a, d; "
         "analog a = r; initial d = r; endmodule",
         {}},
        {"inline and hierarchical overrides cannot use two spellings",
         "module top; leaf #(.r(2.0)) u(); defparam u.res = 3.0; endmodule",
         {diag::DuplicateParamAssignment}},
        {"two defparams cannot use two spellings of one parameter",
         "module top; leaf u(); defparam u.r = 2.0; defparam u.res = 3.0; endmodule",
         {diag::DuplicateParamAssignment}},
        {"two kinds of override may both use the same alias",
         "module top; leaf #(.res(2.0)) u(); defparam u.res = 3.0; endmodule",
         {}},
        {"paramset assignments cannot use two spellings of one parameter",
         "paramset p leaf; parameter real unused = 0; .r = 2.0; .res = 3.0; endparamset module "
         "top; p u(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"mutually exclusive paramset assignments can use separate spellings",
         "paramset p leaf; parameter integer select = 1; "
         "if (select) .r = 2.0; else .res = 3.0; endparamset module top; p u(); endmodule",
         {}},
        {"chained paramset assignments canonicalize their target before comparison",
         "paramset p leaf; parameter real setting = 1.0; aliasparam s = setting; "
         ".r = setting; endparamset "
         "paramset q p; parameter real unused = 0; .setting = 2.0; .s = 3.0; endparamset module "
         "top; q u(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"a conflicting alias is diagnosed for the overload that declares it",
         "paramset p leaf; parameter real setting = 1.0; aliasparam s = setting; "
         ".r = setting; endparamset "
         "paramset p leaf; parameter real other = 1.0; aliasparam s = other; "
         ".r = other; endparamset "
         "paramset q p; parameter real unused = 0; .setting = 2.0; .s = 3.0; endparamset module "
         "top; q u(); endmodule",
         {diag::DuplicateParamAssignment}},
        {"inline and defparam overrides of a paramset cannot use separate spellings",
         "paramset p leaf; parameter real setting = 1.0; aliasparam s = setting; "
         ".r = setting; endparamset "
         "module top; p #(.s(2.0)) u(); defparam u.setting = 3.0; endmodule",
         {diag::DuplicateParamAssignment}},
    };
    checkCounterexamples("module leaf; parameter real r = 1.0; aliasparam res = r; endmodule",
                         cases);
}

TEST_CASE("VAMS system parameter overrides must be finite") {
    const Counterexample cases[] = {
        {"positive infinity is not a multiplicity",
         "module top; leaf #(.$mfactor(1.0 / 0.0)) u(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"NaN is not a coordinate",
         "module top; leaf #(.$xposition(0.0 / 0.0)) u(); endmodule",
         {diag::InvalidVamsSystemParameterValue}},
        {"finite signed coordinates and positive multiplicity are accepted",
         "module top; leaf #(.$xposition(-2.0), .$mfactor(1.5)) u(); endmodule",
         {}},
    };
    checkCounterexamples("module leaf; endmodule", cases);
}

TEST_CASE("VAMS range diagnostics describe every permitted interval") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module top;
    parameter real p = 3.0 from [0.0:2.0] from (4.0:6.0] exclude 1.0;
    parameter real q = 1.0 from [0.0:2.0] from (4.0:6.0] exclude 1.0;
endmodule
)"));
    auto& diagnostics = compilation.getAllDiagnostics();
    REQUIRE(diagnostics.size() == 2);
    CHECK(diagnostics[0].code == diag::VamsParameterOutOfRange);
    CHECK(diagnostics[0].notes.size() == 2);
    CHECK(std::get<std::string>(diagnostics[0].args.back()) == "from [0.0:2.0] or from (4.0:6.0]");
    CHECK(diagnostics[1].code == diag::VamsParameterOutOfRange);
    CHECK(diagnostics[1].notes.size() == 1);
    CHECK(std::get<std::string>(diagnostics[1].args.back()) == "exclude 1.0");
}

TEST_CASE("VAMS pre-evaluated system parameter overrides can lack defparam syntax") {
    HierarchyOverrideNode node;
    Compilation compilation;
    compilation.addSyntaxTree(parseVams("module top; endmodule"));
    auto& root = compilation.getRoot();
    auto& definition = root.find<InstanceSymbol>("top").getDefinition();

    node.namedParamOverrides["$angle"].cv = real_t(45.0);
    auto& instance = InstanceSymbol::createDefault(compilation, definition, &node);
    instance.setParent(root);

    auto value = vams::getSystemParameterOverride(instance.body, "$angle");
    REQUIRE(value);
    REQUIRE(value->getConstant());
    CHECK(value->getConstant()->real() == 45.0);
    CHECK(value->sourceRange.start() == instance.location);
}
