// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"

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
