// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"

namespace {

constexpr std::string_view disciplines = R"(
nature ElectricalPotential;
    units = "V";
    access = Sense;
    abstol = 1u;
endnature
discipline electrical; potential ElectricalPotential; domain continuous; enddiscipline
discipline discrete_signal; domain discrete; enddiscipline
)";

} // namespace

TEST_CASE("VAMS digital processes bind analog probes and monitored events") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
module m(node);
    inout node;
    electrical node;
    wire clk;
    real sample, stamp;
    always @(posedge clk or cross(Sense(node) - 0.5, 1))
        sample = Sense(node) + potential(node);
    always @(timer(2n))
        stamp = $abstime + $temperature + $vt;
endmodule
)")));
    NO_COMPILATION_ERRORS;

    SmallVector<std::string_view> builtins;
    size_t probes = 0;
    auto visitor = makeVisitor(
        [&](auto&, const BranchAccessExpression& access) {
            CHECK(&access.nature == compilation.getVamsState().findAccessNature("Sense"));
            CHECK(access.type->isFloating());
            CHECK(access.quantity == PotentialOrFlow::Potential);
            probes++;
        },
        [&](auto& self, const CallExpression& call) {
            builtins.push_back(call.getSubroutineName());
            self.visitDefault(call);
        });
    auto& body = compilation.getRoot().find<InstanceSymbol>("m").body;
    body.visit(visitor);
    CHECK(probes == 3);
    for (auto name : {"cross", "timer", "$abstime", "$temperature", "$vt"})
        CHECK(std::ranges::find(builtins, name) != builtins.end());
}

TEST_CASE("VAMS analog case comparisons can inspect X and Z on a discrete net") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
module m;
    discrete_signal [1:0] mode;
    discrete_signal [39:0] bus_value;
    reg known;
    function integer sample_mode;
        sample_mode = (mode[1] === 1'bz) ? 1 : 0;
    endfunction
    integer count;
    real result;
    initial known = 1'bz;
    analog begin
        if ((mode[1] === 1'bx) || ('z !== mode[0])) begin
            if (bus_value[8:1] == 8'd0 && count == 0)
                result = 1.0;
        end
        if ({mode[1], mode[0]} === 2'b1x) result = 4.0;
        case ({mode[1], {mode[0]}})
            2'bx1: result = 2.0;
            2'bz0: result = 3.0;
            default: result = 0.0;
        endcase
        @(posedge (sample_mode() != 0)) result = 4.0;
    end
endmodule
)")));
    NO_COMPILATION_ERRORS;
}

TEST_CASE("VAMS behavioral interaction counterexamples") {
    const Counterexample cases[] = {
        {"7.3.1: read a bit grouping wider than 31 bits",
         "module m; wire [31:0] bus_value; integer i; analog i = bus_value; endmodule",
         {diag::AnalogDiscreteVectorWidth}},
        {"7.3.2: assign an X to an integer in analog code",
         "module m; integer val; analog val = 1'bx; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: assign a Z to a real in analog code",
         "module m; real val; analog val = 1'bz; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: case equality does not inspect X or Z on a reg",
         "module m; reg state; integer val; analog if (state === 1'bx) val = 1; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: all concatenation operands must be discrete nets to allow X or Z",
         "module m; wire state; reg other; integer val; "
         "analog if ({state, other} === 2'b1x) val = 1; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: equality cannot inspect X or Z even on a discrete net",
         "module m; wire state; integer val; analog if (state == 1'bz) val = 1; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: the comparison exception does not extend to arithmetic",
         "module m; wire state; integer val; analog if (state === (1'bx + 1'b0)) val = 1; "
         "endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: a contribution cannot use a Z as its value",
         "module m; electrical n; analog Sense(n) <+ 1'bz; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2: X or Z in a named constant also needs a comparison",
         "module m; parameter [0:0] mask = 1'bx; real val; analog val = mask; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.2.1: a contribution cannot drive infinity",
         "module m; electrical n; analog Sense(n) <+ inf; endmodule",
         {diag::AnalogNonFiniteContribution}},
        {"7.3.3: the digital context still checks the discipline of a probe terminal",
         "module m; wire n; real val; initial val = Sense(n); endmodule",
         {diag::BranchTerminalWithoutDiscipline}},
        {"7.3.3: digital code must use a probe to read a continuous net",
         "module m; electrical n; real val; initial val = n; endmodule",
         {diag::DigitalContinuousNetReference}},
        {"7.3.3: digital continuous assignments cannot drive a continuous net directly",
         "module m; electrical n; assign n = 1'b0; endmodule",
         {diag::DigitalContinuousNetReference}},
        {"7.3.5: analog event arguments use analog expression rules",
         "module m; always @(cross(1'bx, 1)) ; endmodule",
         {diag::AnalogUnknownBits}},
        {"7.3.5: event functions require an event control",
         "module m; integer res; initial res = cross(1.0, 1); endmodule",
         {diag::AnalogEventOutsideControl}},
        {"7.3.7: a digital function cannot be called by analog code",
         "module m; function integer f; f = 2; endfunction "
         "integer dest; analog dest = f(); endmodule",
         {diag::DigitalCallInAnalogContext}},
        {"7.3.7: the argument of a monitored event cannot call a digital function",
         "module m; function integer f; f = 2; endfunction "
         "always @(cross(f(), 1)) ; endmodule",
         {diag::DigitalCallInAnalogContext}},
    };
    checkCounterexamples(disciplines, cases);
}

TEST_CASE("VAMS system functions stay unknown to SystemVerilog designs") {
    // Without any Verilog-AMS source, SystemVerilog keeps its own behavior.
    Compilation compilation;
    compilation.addSyntaxTree(
        SyntaxTree::fromText("module m; real t; initial t = $abstime; endmodule"));
    auto& diags = compilation.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::UnknownSystemName);
}

TEST_CASE("VAMS system functions in the digital code of a wreal model") {
    // $abstime is available in digital code [9.1, Table 9-7], also in a model
    // that declares no discipline or nature, such as a wreal model.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module rnm(out, clk);
    output out; wreal out;
    input clk;
    real t;
    always @(posedge clk) t = $abstime;
    assign out = t;
endmodule
)"));
    NO_COMPILATION_ERRORS;
}

TEST_CASE("VAMS %r formats reals in engineering notation") {
    // The scale factors of 2.6.2 [9.4.3]; SystemVerilog has no %r.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m;
    localparam string s = $sformatf("%r|%r|%r|%r|%r|%.2r|%r|%8r|%-8r|",
        1.5e-9, 4.7e3, -2.2e-6, 0.0, 1000.0, 12345.678, 3.0e20, 1.0e6, 2.0);
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& s = compilation.getRoot().lookupName<ParameterSymbol>("m.s");
    CHECK(s.getValue().str() == "1.5n|4.7k|-2.2u|0|1k|12k|3.000000e+20|      1M|2       |");

    Compilation sv;
    sv.addSyntaxTree(
        SyntaxTree::fromText("module m; real x; initial $display(\"%r\", x); endmodule"));
    auto& diags = sv.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::UnknownFormatSpecifier);
}

TEST_CASE("Real formats take C's sign and alternate form flags") {
    // Real formats have "the full formatting capabilities available in the C
    // language" [VAMS 9.4.3], so '+', ' ' and '#' work as in printf; other
    // formats don't take them. Plain SystemVerilog code gets the same.
    Compilation sv;
    sv.addSyntaxTree(SyntaxTree::fromText(R"(
module m;
    localparam string s = $sformatf("%+10.3e|% f|%#.0f|%+g|%- 8.2f|", 1.5, 1.5, 2.0, -0.5, 3.0);
    initial $display("%+d", 1);
    initial $display("% s", "x");
endmodule
)"));
    auto& diags = sv.getAllDiagnostics();
    REQUIRE(diags.size() == 2);
    CHECK(diags[0].code == diag::FormatSpecifierNotFloat);
    CHECK(diags[1].code == diag::FormatSpecifierNotFloat);
    auto& s = sv.getRoot().lookupName<ParameterSymbol>("m.s");
    CHECK(s.getValue().str() == "+1.500e+00| 1.500000|2.|-0.5| 3.00   |");

    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m;
    localparam string s = $sformatf("%+r|% r|%#.3r|%+8r|", 4.7e3, 1.5e-9, 1000.0, 2.0);
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& r = compilation.getRoot().lookupName<ParameterSymbol>("m.s");
    CHECK(r.getValue().str() == "+4.7k| 1.5n|1.00k|      +2|");
}

TEST_CASE("VAMS variable domains follow assignments in the elaborated instance") {
    const Counterexample cases[] = {
        {"analog variables cannot be read hierarchically",
         "module child; real x; analog x = 1.0; endmodule "
         "module top; child first(), second(); real y; analog y = second.x; endmodule",
         {diag::VamsHierarchicalAnalogVariable}},
        {"analog variables cannot be written hierarchically",
         "module child; real x; analog x = 1.0; endmodule "
         "module top; child u(); analog u.x = 2.0; endmodule",
         {diag::VamsHierarchicalAnalogVariable}},
        {"a digital variable may be read from an analog process hierarchically",
         "module child; real x; initial x = 1.0; endmodule "
         "module top; child u(); real y; analog y = u.x; endmodule",
         {}},
        {"analog initial and digital writes cannot assign one variable",
         "module top; real x; initial x = 1.0; analog initial x = 2.0; endmodule",
         {diag::VamsMixedVariableAssignment}},
        {"reads do not define the assignment domain of a variable",
         "module top; real x, y; initial x = 1.0; analog y = x; endmodule",
         {}},
    };
    checkCounterexamples("", cases);
}

TEST_CASE("VAMS continuous nets require probes in digital functions and event operands") {
    const Counterexample cases[] = {
        {"digital function cannot directly read a continuous net",
         "module m; electrical n; function integer read(input integer a); read = n; endfunction "
         "integer y; initial y = read(0); endmodule",
         {diag::DigitalContinuousNetReference}},
        {"ordinary edge control in analog code cannot directly read a continuous net",
         "module m; electrical n; real x; analog @(posedge n) x = 1.0; endmodule",
         {diag::DigitalContinuousNetReference}},
        {"discrete edge controls and continuous monitored events are accepted",
         "module m; electrical n; wire d; real x; "
         "analog begin @(posedge d) x = 1.0; @(cross(Sense(n), 1)) x = 2.0; end endmodule",
         {}},
    };
    checkCounterexamples(disciplines, cases);
}
