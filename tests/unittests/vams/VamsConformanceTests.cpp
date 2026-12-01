// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

// Tests of specific requirements in the LRM text, named by section.

#include "VamsTest.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/VamsDiags.h"

namespace {

constexpr std::string_view electricalDecl = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
discipline ddiscrete; domain discrete; enddiscipline
)";

std::vector<DiagCode> allErrorsWithAnalysis(std::string_view source) {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(source));

    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError())
            codes.push_back(diag.code);
    }

    compilation.freeze();
    analysis::AnalysisManager analysis;
    analysis.analyze(compilation);
    for (auto& diag : analysis.getDiagnostics()) {
        if (diag.isError())
            codes.push_back(diag.code);
    }
    return codes;
}

} // namespace

TEST_CASE("LRM 3.3 string shall not contain NUL character") {
    CHECK(!errorCodes(R"(
module m;
    parameter string ps = "a\0b";
    string s = "x\0y";
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.4.1 string literal assigned to real or derived-real parameter") {
    CHECK(!errorCodes(R"(
module m;
    parameter real r = "abc";
endmodule
)")
               .empty());

    CHECK(!errorCodes(R"(
module sub;
    parameter r = 1.0;
endmodule
module top;
    sub #(.r("abc")) u();
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.4.2 parameter array with valid value range") {
    CHECK(errorCodes(R"(
module m;
    parameter real a[0:1] = '{1.0, 2.0} from [0:10];
endmodule
)")
              .empty());
}

TEST_CASE("LRM 3.4.2 scalar from without interval brackets") {
    CHECK(!errorCodes(R"(
module m;
    parameter real x = 1.0 from 1.0;
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.4.2 range first bound shall be smaller than second") {
    CHECK(!errorCodes(R"(
module m;
    parameter real x = 1.0 from [1:1];
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.4.7 aliasparam referenced inside module equations") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m(p);
    inout p;
    electrical p;
    parameter real r = 1.0;
    aliasparam res = r;
    analog V(p) <+ res;
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 3.4.7 conflicting parameter overrides across original name and alias") {
    CHECK(!errorCodes(R"(
module sub;
    parameter real r = 1.0;
    aliasparam res = r;
endmodule
module top;
    sub #(.r(2.0)) u();
    defparam u.res = 3.0;
endmodule
)")
               .empty());

    CHECK(!errorCodes(R"(
module sub;
    parameter real r = 1.0;
    aliasparam res = r;
endmodule
module top;
    sub u();
    defparam u.r = 2.0;
    defparam u.res = 3.0;
endmodule
)")
               .empty());

    CHECK(!errorCodes(R"(
module sub;
    parameter real r = 1.0;
    aliasparam res = r;
endmodule
paramset psub sub;
    parameter real x = 1.0;
    .r = x;
    .res = 2.0;
endparamset
module top;
    psub u();
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.6.3.2 nodeset constant, continuous discipline, and null array elements") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    real x;
    electrical n = x;
endmodule
)"))
               .empty());

    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    ddiscrete d = 1;
endmodule
)"))
               .empty());

    CHECK(errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    electrical [0:3] bus = '{2.3, 4.5, , 6.0};
endmodule
)"))
              .empty());
}

TEST_CASE("LRM 3.7 collapsed wreal net selections, digital drivers, and error-type underflow") {
    CHECK(allErrorsWithAnalysis(R"(
module sub(inout wreal a);
endmodule
module top;
    wreal [0:1] bus;
    sub u(bus[0]);
endmodule
)")
              .empty());

    CHECK(!allErrorsWithAnalysis(R"(
module sub(input wreal a);
endmodule
module top;
    wire w;
    assign w = 1'b1;
    sub u(w);
endmodule
)")
               .empty());

    auto errs = allErrorsWithAnalysis(R"(
module sub(inout wreal a);
    assign a = 1.0;
endmodule
module top;
    wreal [bad:0] w = 1.0;
    sub u(w);
endmodule
)");
    CHECK(std::ranges::find(errs, diag::MultipleUDNTDrivers) == errs.end());
}

TEST_CASE("LRM 6.2.2 expression or constant connected to continuous analog port") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module sub(p);
    input p;
    electrical p;
endmodule
module top;
    sub u(1'b0);
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 6.3 defparam targeting paramset instance") {
    CHECK(errorCodes(R"(
module sub;
    parameter real r = 1.0;
endmodule
paramset psub sub;
    parameter real x = 1.0;
    .r = x;
endparamset
module top;
    psub u();
    defparam u.x = 5.0;
endmodule
)")
              .empty());
}

TEST_CASE("LRM 6.3.6 non-finite hierarchical system parameter overrides") {
    CHECK(!errorCodes(R"(
module sub; endmodule
module top;
    sub #(.$mfactor(1.0 / 0.0)) u1();
    sub #(.$xposition(0.0 / 0.0)) u2();
endmodule
)")
               .empty());
}

TEST_CASE("LRM 3.2.1 and 6.4.3 paramset output variable with units attribute only") {
    CHECK(errorCodes(R"(
module sub;
    parameter real r = 1.0;
    (* units="A" *) real iout;
endmodule
paramset psub sub;
    parameter real x = 1.0;
    (* desc="scaled" *) real s;
    .r = x;
    s = .iout * 2.0;
endparamset
module top;
    psub u();
endmodule
)")
              .empty());
}

TEST_CASE("LRM 6.4.1 statistical function in paramset parameter expression") {
    CHECK(errorCodes(R"(
module sub;
    parameter real r = 1.0;
endmodule
paramset psub sub;
    parameter integer seed = 1;
    localparam real x = $rdist_normal(seed, 1.0, 0.1, "global");
    .r = x;
endparamset
module top;
    psub u();
endmodule
)")
              .empty());
}

TEST_CASE("LRM 6.7.1 hierarchical read and write of analog variables") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module sub(p);
    inout p;
    electrical p;
    real a_var;
    analog a_var = V(p);
endmodule
module top;
    electrical n;
    sub u(n);
    real x;
    analog x = u.a_var;
endmodule
)"))
               .empty());

    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module sub(p);
    inout p;
    electrical p;
    real a_var;
    analog a_var = V(p);
endmodule
module top;
    electrical n;
    sub u(n);
    initial u.a_var = 1.0;
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 7.2.2 variable assigned in both analog and digital contexts") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    real x;
    initial x = 1.0;
    analog x = 2.0;
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 7.3 continuous net referenced in digital function or non-monitored analog event") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    electrical e;
    function integer f(input integer x);
        f = e;
    endfunction
    integer r;
    initial r = f(1);
endmodule
)"))
               .empty());

    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    electrical e;
    real x;
    analog @(posedge e) x = 1.0;
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 7.3.2 concatenation of discrete nets compared against X/Z literal") {
    CHECK(errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    wire d1, d2;
    real v;
    analog begin
        if ({d1, d2} === 2'b1x)
            v = 0.0;
    end
endmodule
)"))
              .empty());
}

TEST_CASE("LRM 7.8.4 mixed port matching multiple connect statements") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
connectmodule c1(a, b);
    input a; ddiscrete a;
    output b; electrical b;
endmodule
connectmodule c2(a, b);
    input a; ddiscrete a;
    output b; electrical b;
endmodule
connectrules cr;
    connect c1 ddiscrete, electrical;
    connect c2 ddiscrete, electrical;
endconnectrules
module sub(p);
    input p; electrical p;
endmodule
module top;
    ddiscrete d;
    sub u(d);
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 7.7.2.1 duplicate resolveto rules on purely discrete net") {
    auto codes = compileCodes(parseVams(R"(
discipline d1; domain discrete; enddiscipline
discipline d2; domain discrete; enddiscipline
connectrules cr;
    connect d1, d2 resolveto d1;
    connect d1, d2 resolveto d2;
endconnectrules
module s1(p); inout p; d1 p; endmodule
module s2(p); inout p; d2 p; endmodule
module top;
    wire w;
    s1 u1(w);
    s2 u2(w);
endmodule
)"));
    CHECK(std::ranges::find(codes, diag::AmbiguousResolveTo) != codes.end());
}

TEST_CASE("LRM 9.5.2 $fdebug system task") {
    CHECK(compileCodes(parseVams(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    integer fd;
    analog $fdebug(fd, "x=%g", 1.0);
endmodule
)")))
              .empty());
}

TEST_CASE("LRM 9.7.2 $stop shall not be used in analog initial block") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    analog initial $stop;
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 9.17.2 $bound_step constant negative argument") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m;
    analog $bound_step(-1.0);
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 9.17.3 $limit user function arguments shall all be input") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module m(p, n);
    inout p, n;
    electrical p, n;
    analog function real mylim;
        input x;
        output y;
        real x, y;
        begin
            y = x;
            mylim = x;
        end
    endfunction
    real v;
    analog v = $limit(V(p, n), mylim);
endmodule
)"))
               .empty());
}

TEST_CASE("LRM 9.20 chained $analog_node_alias target and port flow access on $analog_port_alias") {
    CHECK(!errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module sub; electrical x; endmodule
module top;
    sub u();
    electrical a, b;
    integer ok1, ok2;
    analog initial begin
        ok1 = $analog_node_alias(a, "u.x");
        ok2 = $analog_node_alias(b, "a");
    end
endmodule
)"))
               .empty());

    CHECK(errorCodes(fmt::format("{}\n{}", electricalDecl, R"(
module sub(p); inout p; electrical p; endmodule
module top;
    electrical n, a;
    sub u(n);
    integer ok;
    real curr;
    analog initial ok = $analog_port_alias(a, "u.p");
    analog curr = I(<a>);
endmodule
)"))
              .empty());
}
