// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

#include "Test.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsResolution.h"
#include "slang/diagnostics/AnalysisDiags.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/text/Json.h"

using namespace slang::analysis;
using namespace slang::ast::vams;

namespace {

constexpr std::string_view Disciplines = R"(
nature Voltage;
    units = "V";
    access = V;
    abstol = 1e-6;
endnature
nature Current;
    units = "A";
    access = I;
    abstol = 1e-12;
endnature
discipline electrical;
    potential Voltage;
    flow Current;
    domain continuous;
enddiscipline
discipline ddiscrete;
    domain discrete;
enddiscipline
)";

std::unique_ptr<Compilation> compileVams(std::string_view source, bool includeDisciplines = true,
                                         CompilationOptions compOpts = {}) {
    std::string full = "`begin_keywords \"VAMS-2023\"\n";
    if (includeDisciplines) {
        full.append(Disciplines);
        full.push_back('\n');
    }
    full.append(source);
    full.append("\n`end_keywords\n");

    auto tree = SyntaxTree::fromText(full);
    auto compilation = std::make_unique<Compilation>(compOpts);
    compilation->addSyntaxTree(tree);
    return compilation;
}

bool hasDiag(const Diagnostics& diags, DiagCode code) {
    return std::ranges::any_of(diags, [&](const Diagnostic& d) { return d.code == code; });
}

size_t countDiag(const Diagnostics& diags, DiagCode code) {
    return size_t(
        std::ranges::count_if(diags, [&](const Diagnostic& d) { return d.code == code; }));
}

Diagnostics analyzeUnused(Compilation& compilation) {
    auto diags = compilation.getAllDiagnostics();
    compilation.freeze();

    AnalysisOptions options;
    options.flags |= AnalysisFlags::CheckUnused;
    AnalysisManager manager(options);
    manager.analyze(compilation);
    auto analysisDiags = manager.getDiagnostics();
    diags.append_range(analysisDiags);
    return diags;
}

std::string resolutionJson(Compilation& compilation) {
    compilation.getAllDiagnostics();
    JsonWriter writer;
    serializeResolution(compilation, writer);
    return std::string(writer.view());
}

} // namespace

// =============================================================================
// Section 1: Lint rules (-Wvams-nodeset-race, -Wvams-floating-node,
//            -Wvams-self-branch, -Wvams-unused-branch)
// =============================================================================

TEST_CASE("Bus bit-selects to distinct nodes do not race on nodeset") {
    auto comp = compileVams(R"(
module leaf1(p);
    inout p;
    electrical p = 1.0;
    analog V(p) <+ 1.0;
endmodule
module leaf2(p);
    inout p;
    electrical p = 2.0;
    analog V(p) <+ 2.0;
endmodule
module top;
    electrical [1:0] bus;
    leaf1 l1(bus[0]);
    leaf2 l2(bus[1]);
endmodule
)");
    auto diags = comp->getAllDiagnostics();
    CHECK(!hasDiag(diags, diag::VamsNodesetRace));
}

TEST_CASE("Concatenated port connection to distinct nets does not race on nodeset") {
    auto comp = compileVams(R"(
module bus_in(b);
    input [1:0] b;
    electrical [1:0] b;
endmodule
module top;
    electrical a = 1.0;
    electrical b = 2.0;
    bus_in u({a, b});
endmodule
)");
    auto diags = comp->getAllDiagnostics();
    CHECK(!hasDiag(diags, diag::VamsNodesetRace));
}

TEST_CASE("Generate block depth does not invert hierarchical nodeset precedence") {
    // Module-level-2 holder inside two generate blocks must beat module-level-3 mid1/mid2
    // [3.6.3.2].
    auto compFP = compileVams(R"(
module leaf(p); inout p; electrical p; endmodule
module mid1(p); inout p; electrical p; leaf l(p); electrical l.p = 2.0; endmodule
module mid2(p); inout p; electrical p; leaf l(p); electrical l.p = 3.0; endmodule
module holder(p); inout p; electrical p; leaf l(p); electrical l.p = 1.0; endmodule
module deep1(p); inout p; electrical p; mid1 m(p); endmodule
module deep2(p); inout p; electrical p; mid2 m(p); endmodule
module top;
    electrical a;
    if (1) begin : g1
        if (1) begin : g2
            holder h(a);
        end
    end
    deep1 d1(a);
    deep2 d2(a);
endmodule
)");
    CHECK(!hasDiag(compFP->getAllDiagnostics(), diag::VamsNodesetRace));

    // Same module level (both level 2), one inside a generate block: must report a race [3.6.3.2].
    auto compFN = compileVams(R"(
module leaf(p); inout p; electrical p; endmodule
module h1(p); inout p; electrical p; leaf l(p); electrical l.p = 1.0; endmodule
module h2(p); inout p; electrical p; leaf l(p); electrical l.p = 2.0; endmodule
module top;
    electrical a;
    if (1) begin : g1
        h1 u1(a);
    end
    h2 u2(a);
endmodule
)");
    CHECK(hasDiag(compFN->getAllDiagnostics(), diag::VamsNodesetRace));
}

TEST_CASE("Escaped identifier dot does not distort hierarchical nodeset depth") {
    auto comp = compileVams(R"(
module leaf(p); inout p; electrical p; endmodule
module h1(p); inout p; electrical p; leaf l(p); electrical l.p = 1.0; endmodule
module h2(p); inout p; electrical p; leaf l(p); electrical l.p = 2.0; endmodule
module top;
    electrical a;
    h1 \x.y (a);
    h2 z(a);
endmodule
)");
    CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsNodesetRace));
}

TEST_CASE("Typed non-ANSI port preserves nodeset and rejects discrete nodeset") {
    auto compContinuous = compileVams(R"(
module leaf(p);
    inout wire p;
    electrical p = 1.5;
    analog V(p) <+ 1.0;
endmodule
module top;
    electrical a = 2.5;
    leaf l(a);
endmodule
)");
    auto diags = compContinuous->getAllDiagnostics();
    CHECK(hasDiag(diags, diag::VamsNodesetRace));
    auto seg = compContinuous->getVamsState().getResolution(*compContinuous).findSegment("top.l.p");
    REQUIRE(seg != nullptr);
    CHECK(bool(seg->nodeset));

    auto compDiscrete = compileVams(R"(
module m(p);
    inout wire p;
    ddiscrete p = 1.5;
endmodule
)");
    CHECK(hasDiag(compDiscrete->getAllDiagnostics(), diag::DiscreteNodeset));
}

TEST_CASE("Flow probe determines node potential without floating-node warning") {
    auto compUnnamed = compileVams(R"(
module m(out);
    output out;
    electrical out, mid;
    analog I(out) <+ I(mid);
endmodule
)");
    CHECK(!hasDiag(compUnnamed->getAllDiagnostics(), diag::VamsFloatingNode));

    auto compNamed = compileVams(R"(
module m(p, n);
    inout p, n;
    electrical p, n, mid;
    branch (p, mid) sense;
    analog I(n) <+ I(sense);
endmodule
)");
    CHECK(!hasDiag(compNamed->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("analog_node_alias target driven from another module is not floating") {
    auto comp = compileVams(R"(
module drv;
    electrical a;
    integer st;
    analog initial st = $analog_node_alias(a, "top.n");
    analog V(a) <+ 1.0;
endmodule
module top(out);
    output out;
    electrical out, n;
    drv d();
    analog I(out) <+ V(n);
endmodule
)");
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Net used only for compile-time nature attribute is not floating") {
    auto comp = compileVams(R"(
module top(out);
    output out;
    electrical out, n;
    analog V(out) <+ n.potential.abstol;
endmodule
)");
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Indirect contribution RHS and probed equation do not feed floating nets") {
    auto comp = compileVams(R"(
module m(out);
    output out;
    electrical out, flt;
    analog V(out) : V(out) == V(flt);
endmodule
)");
    CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Branch access inside port expression does not connect net to port") {
    auto comp = compileVams(R"(
module sub(input real x);
    real y;
    always @(*) y = x;
endmodule
module top;
    electrical flt;
    sub u(.x(V(flt)));
endmodule
)");
    CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Shared canonical body detects floating node in undriven sibling instance") {
    auto comp = compileVams(R"(
module child(p);
    inout p;
    electrical p, x;
    analog I(p) <+ V(x);
endmodule
module top;
    electrical a, b;
    child c1(a);
    child c2(b);
    analog begin
        V(a) <+ 0;
        V(b) <+ 0;
        V(c1.x) <+ 1.0;
    end
endmodule
)");
    CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("self-branch reported in continuous assign, digital function, and port conn") {
    auto compAssign = compileVams(R"(
module m(a);
    inout a;
    electrical a;
    wreal y;
    assign y = V(a, a);
endmodule
)");
    CHECK(hasDiag(compAssign->getAllDiagnostics(), diag::VamsSelfBranch));

    auto compFunc = compileVams(R"(
module m(a);
    inout a;
    electrical a;
    function real f(input real x);
        f = x + V(a, a);
    endfunction
    real r;
    initial r = f(1.0);
endmodule
)");
    CHECK(hasDiag(compFunc->getAllDiagnostics(), diag::VamsSelfBranch));

    auto compPort = compileVams(R"(
module sub(input real x);
    real y;
    always @(*) y = x;
endmodule
module top(a);
    inout a;
    electrical a;
    sub u(.x(V(a, a)));
endmodule
)");
    CHECK(hasDiag(compPort->getAllDiagnostics(), diag::VamsSelfBranch));
}

TEST_CASE("self-branch detects equivalent constant indices and local vs hier net") {
    auto compIdx = compileVams(R"(
module m(a, out);
    inout [1:0] a;
    output out;
    electrical [1:0] a;
    electrical out;
    parameter integer P = 0;
    analog I(out) <+ V(a[0], a[P]);
endmodule
)");
    CHECK(hasDiag(compIdx->getAllDiagnostics(), diag::VamsSelfBranch));

    auto compHier = compileVams(R"(
module top(a, out);
    inout a;
    output out;
    electrical a, out;
    analog I(out) <+ V(top.a, a);
endmodule
)");
    CHECK(hasDiag(compHier->getAllDiagnostics(), diag::VamsSelfBranch));
}

TEST_CASE("unused-branch respects unused attribute") {
    auto comp = compileVams(R"(
module m(p, n);
    inout p, n;
    electrical p, n;
    (* unused *) branch (p, n) b;
    analog V(p, n) <+ 1.0;
endmodule
)");
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsUnusedBranch));
}

// =============================================================================
// Section 2: JSON output & Connect module selection
// =============================================================================

TEST_CASE("Inf and nan nodesets serialize to valid JSON") {
    auto compInf = compileVams(R"(
module top;
    electrical a = inf;
    analog V(a) <+ 1.0;
endmodule
)");
    auto jsonInf = resolutionJson(*compInf);
    CHECK(!contains(jsonInf, ": inf"));
    CHECK(!contains(jsonInf, ":inf"));

    auto compNan = compileVams(R"(
module top;
    electrical a = 0.0 / 0.0;
    analog V(a) <+ 1.0;
endmodule
)");
    auto jsonNan = resolutionJson(*compNan);
    CHECK(!contains(jsonNan, ": nan"));
    CHECK(!contains(jsonNan, ":nan"));
}

TEST_CASE("Bidirectional connect module bridges input and output mixed ports") {
    auto comp = compileVams(R"(
connectmodule bidir(a, d);
    inout a, d;
    electrical a;
    ddiscrete d;
    analog V(a) <+ 0.0;
endmodule
connectrules cr;
    connect bidir;
endconnectrules
module dig(in);
    input in;
    ddiscrete in;
    reg y;
    always @(*) y = in;
endmodule
module top;
    electrical e;
    analog V(e) <+ 1.0;
    dig d(e);
endmodule
)");
    auto diags = comp->getAllDiagnostics();
    CHECK(!hasDiag(diags, diag::NoConnectModule));
    auto& res = comp->getVamsState().getResolution(*comp);
    REQUIRE(res.getInsertions().size() == 1);
    REQUIRE(res.getInsertions()[0].rule != nullptr);
    CHECK(res.getInsertions()[0].rule->module->name == "bidir");
}

TEST_CASE("Bus nodeset accepts replicated pattern and param array, rejects scalar array") {
    auto compRepl = compileVams(R"(
module top;
    electrical [0:3] bus = '{4{1.5}};
    analog V(bus[0]) <+ 1.0;
endmodule
)");
    CHECK(filterWarnings(compRepl->getAllDiagnostics()).empty());

    auto compParam = compileVams(R"(
module top;
    parameter real P[0:1] = '{1.0, 2.0};
    electrical [0:1] bus = P;
    analog V(bus[0]) <+ 1.0;
endmodule
)");
    CHECK(filterWarnings(compParam->getAllDiagnostics()).empty());

    auto compScalar = compileVams(R"(
module top;
    electrical a = '{1.0};
    analog V(a) <+ 1.0;
endmodule
)");
    CHECK(!filterWarnings(compScalar->getAllDiagnostics()).empty());
}

TEST_CASE("JSON omits purely discrete signals and includes default merged mode") {
    auto compDisc = compileVams(R"(
module top;
    ddiscrete a;
    assign a = 1'b0;
endmodule
)");
    // Resolution still resolves the signal; only the JSON leaves it out.
    auto& res = compDisc->getVamsState().getResolution(*compDisc);
    REQUIRE(res.findSegment("top.a"));
    CHECK(!res.findSegment("top.a")->continuousSignal);
    CHECK(!contains(resolutionJson(*compDisc), "top.a"));

    auto compMode = compileVams(R"(
connectmodule a2d(a, d);
    input a; output d;
    electrical a; ddiscrete d; reg d;
    always @(cross(V(a) - 0.5)) d = 1;
endmodule
connectrules cr;
    connect a2d;
endconnectrules
module dig(in);
    input in; ddiscrete in;
    reg y; always @(*) y = in;
endmodule
module top;
    electrical e;
    analog V(e) <+ 1.0;
    dig d(e);
endmodule
)");
    auto json = resolutionJson(*compMode);
    CHECK(contains(json, "\"mode\":\"merged\""));
}

// =============================================================================
// Section 3: IEEE 1364-2005 / VAMS declaration & resolution rules
// =============================================================================

TEST_CASE("Inout and output concatenated port connections resolve disciplines") {
    auto compInout = compileVams(R"(
module ana_bus(b);
    inout [1:0] b;
    electrical [1:0] b;
    analog begin
        V(b[0]) <+ 1.0;
        V(b[1]) <+ 2.0;
    end
endmodule
module top;
    wire a, b;
    ana_bus u({a, b});
endmodule
)");
    compInout->getAllDiagnostics();
    auto& res = compInout->getVamsState().getResolution(*compInout);
    auto segA = res.findSegment("top.a");
    auto segB = res.findSegment("top.b");
    REQUIRE(segA != nullptr);
    REQUIRE(segB != nullptr);
    CHECK(segA->domain == DisciplineDomain::Continuous);
    CHECK(segB->domain == DisciplineDomain::Continuous);
}

TEST_CASE("SystemVerilog module in mixed begin_keywords file is not checked as VAMS") {
    auto tree = SyntaxTree::fromText(R"(
`begin_keywords "VAMS-2023"
module vams_m;
    real a = 1.0;
endmodule
`end_keywords

`begin_keywords "1800-2017"
module sv_m(input logic x);
    logic y;
    assign y = x;
    initial begin
        automatic int z = x;
    end
endmodule
`end_keywords
)");
    Compilation comp;
    comp.addSyntaxTree(tree);
    auto diags = comp.getAllDiagnostics();
    CHECK(!hasDiag(diags, diag::VamsNonConstantInitializer));
    CHECK(!hasDiag(diags, diag::VamsContinuousAssignToVariable));
}

TEST_CASE("System parameter mfactor is accepted as constant variable initializer") {
    auto comp = compileVams(R"(
module m;
    real x = $mfactor;
endmodule
)");
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsNonConstantInitializer));
}

TEST_CASE("explicit-static warning suppressed in VAMS procedural blocks and routines") {
    auto compAnalogBlk = compileVams(R"(
module m(p);
    inout p;
    electrical p;
    analog begin : blk
        real y = 1.0;
        V(p) <+ y;
    end
endmodule
)");
    CHECK(!hasDiag(compAnalogBlk->getAllDiagnostics(), diag::StaticInitializerMustBeExplicit));

    auto compFunc = compileVams(R"(
module m;
    function integer f(input integer x);
        integer y = 1;
        f = x + y;
    endfunction
    integer r;
    initial r = f(2);
endmodule
)");
    CHECK(!hasDiag(compFunc->getAllDiagnostics(), diag::StaticInitializerMustBeExplicit));
}

TEST_CASE("Paramset rejects missing default, non-constant init, empty stmt, bad order") {
    auto compNoDefault = compileVams(R"(
module m; parameter real r = 1.0; endmodule
paramset ps m;
    parameter real p;
    .r = p;
endparamset
module top;
    ps #(.p(2.0)) u();
endmodule
)");
    CHECK(!filterWarnings(compNoDefault->getAllDiagnostics()).empty());

    auto compNonConst = compileVams(R"(
module m; parameter real r = 1.0; endmodule
paramset ps m;
    real x = 1.0;
    real y = x;
    .r = 2.0;
endparamset
module top;
    ps u();
endmodule
)");
    CHECK(hasDiag(compNonConst->getAllDiagnostics(), diag::VamsNonConstantInitializer));

    auto compEmptyStmt = compileVams(R"(
module m; parameter real r = 1.0; endmodule
paramset ps m;
    parameter real p = 1.0;
    ;
endparamset
)");
    CHECK(hasDiag(compEmptyStmt->getAllDiagnostics(), diag::ParamsetWithoutStatement));

    auto compOrder = compileVams(R"(
module m; parameter real r = 1.0; endmodule
paramset ps m;
    .r = 2.0;
    parameter real p = 1.0;
endparamset
)");
    CHECK(!filterWarnings(compOrder->getAllDiagnostics()).empty());
}

TEST_CASE("Bare default_discipline clears qualified default disciplines") {
    auto comp = compileVams(R"(
`default_discipline ddiscrete wire
`default_discipline
module dig(input wire a);
    reg y;
    always @(*) y = a;
endmodule
module top;
    electrical e;
    analog V(e) <+ 1.0;
    dig d(e);
endmodule
)");
    comp->getAllDiagnostics();
    auto seg = comp->getVamsState().getResolution(*comp).findSegment("top.d.a");
    REQUIRE(seg != nullptr);
    CHECK(seg->discipline == nullptr);
}

TEST_CASE("Localparam without default in parameter port list emits single error") {
    auto comp = compileVams(R"(
module m #(localparam real a);
endmodule
)");
    auto errors = filterWarnings(comp->getAllDiagnostics());
    CHECK(errors.size() == 1);
}

// =============================================================================
// Section 4: Unused analysis (-Wunused -Wextra)
// =============================================================================

TEST_CASE("Pure SystemVerilog desc attribute does not silence unused-but-set-variable") {
    auto tree = SyntaxTree::fromText(R"(
module pure_sv;
    (* desc = "my var" *) int x;
    initial x = 1;
endmodule
)");
    Compilation comp;
    comp.addSyntaxTree(tree);
    auto diags = analyzeUnused(comp);
    CHECK(hasDiag(diags, diag::UnusedButSetVariable));
}

TEST_CASE("Continuous port accessed only via port branch is not reported unused") {
    auto comp = compileVams(R"(
module m(p, q);
    inout p, q;
    electrical p, q;
    analog V(q) <+ I(<p>);
endmodule
)");
    auto diags = analyzeUnused(*comp);
    CHECK(!hasDiag(diags, diag::UnusedPort));
}

TEST_CASE("Wire resolved to continuous domain is not undriven or unused-but-set") {
    auto compOut = compileVams(R"(
module drv(p);
    output p;
    electrical p;
    analog V(p) <+ 1.0;
endmodule
module top;
    wire n;
    drv d(n);
endmodule
)");
    CHECK(!hasDiag(analyzeUnused(*compOut), diag::UnusedButSetNet));

    auto compIn = compileVams(R"(
module rcv(p);
    input p;
    electrical p;
    real r;
    analog r = V(p);
endmodule
module top;
    wire n;
    rcv r(n);
endmodule
)");
    CHECK(!hasDiag(analyzeUnused(*compIn), diag::UndrivenNet));
}

TEST_CASE("Output variable with constant initializer is not reported unused") {
    auto comp = compileVams(R"(
module m;
    (* desc = "version" *) real ver = 1.0;
endmodule
)");
    CHECK(!hasDiag(analyzeUnused(*comp), diag::UnusedVariable));
}

// =============================================================================
// Section 6: Detailed resolution multi-parent concatenation [F.2.2 step 5b]
// =============================================================================

TEST_CASE("Detailed resolution resolves multi-parent concat with resolveto rule") {
    CompilationOptions opts;
    opts.amsDetailedResolution = true;
    auto comp = compileVams(R"(
discipline elec1; potential Voltage; flow Current; domain continuous; enddiscipline
discipline elec2; potential Voltage; flow Current; domain continuous; enddiscipline
discipline elec_res; potential Voltage; flow Current; domain continuous; enddiscipline
connectrules cr;
    connect elec1, elec2 resolveto elec_res;
endconnectrules
module sub(input [1:0] p);
    wire x;
    assign x = 1'b0;
endmodule
module top;
    elec1 a;
    elec2 b;
    analog begin V(a) <+ 1.0; V(b) <+ 2.0; end
    sub u({a, b});
endmodule
)",
                            true, opts);
    comp->getAllDiagnostics();
    auto seg = comp->getVamsState().getResolution(*comp).findSegment("top.u.p");
    REQUIRE(seg != nullptr);
    REQUIRE(seg->discipline != nullptr);
    CHECK(seg->discipline->name == "elec_res");
}

// =============================================================================
// Section 5: Shared instance bodies, resolution, and declarations
// =============================================================================

TEST_CASE("Port branch through a vector port alias does not hang") {
    auto comp = compileVams(R"(
module sub(p);
    inout [1:0] p; electrical [1:0] p;
    analog begin V(p[0]) <+ 1.0; V(p[1]) <+ 2.0; end
endmodule
module top;
    electrical [1:0] a, pa;
    integer st; real r;
    sub u(a);
    analog initial st = $analog_port_alias(pa, "u.p[0]");
    analog r = I(<pa[0]>);
endmodule
)");
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsSelfBranch));
}

TEST_CASE("Hierarchical drives into instances sharing a body") {
    auto compSiblings = compileVams(R"(
module child(p);
    inout p; electrical p, x;
    branch (x) b;
    analog I(p) <+ V(x);
endmodule
module top;
    electrical a, b;
    child c1(a); child c2(b);
    analog begin
        V(a) <+ 0; V(b) <+ 0;
        V(c1.x) <+ 1.0;
        V(c2.b) <+ 2.0;
    end
endmodule
)");
    auto diags = compSiblings->getAllDiagnostics();
    CHECK(!hasDiag(diags, diag::VamsFloatingNode));
    CHECK(!hasDiag(diags, diag::VamsUnusedBranch));

    auto compArray = compileVams(R"(
module child(p);
    inout p; electrical p, x;
    analog I(p) <+ V(x);
endmodule
module top;
    electrical a;
    child c[0:1](a);
    analog begin
        V(a) <+ 0;
        V(c[0].x) <+ 1.0;
        V(c[1].x) <+ 2.0;
    end
endmodule
)");
    CHECK(!hasDiag(compArray->getAllDiagnostics(), diag::VamsFloatingNode));

    auto compAlias = compileVams(R"(
module child(p);
    inout p; electrical p, x;
    analog I(p) <+ V(x);
endmodule
module top;
    electrical a, b, n;
    integer st;
    child c1(a); child c2(b);
    analog initial st = $analog_node_alias(n, "top.c2.x");
    analog begin
        V(a) <+ 0; V(b) <+ 0; V(n) <+ 0;
        V(c1.x) <+ 1.0;
    end
endmodule
)");
    CHECK(!hasDiag(compAlias->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Undriven nodes in other instances of a shared body") {
    auto compNested = compileVams(R"(
module leaf(p);
    inout p; electrical p, x;
    analog I(p) <+ V(x);
endmodule
module mid(p);
    inout p; electrical p;
    leaf l(p);
endmodule
module top;
    electrical a, b;
    mid m1(a); mid m2(b);
    analog begin
        V(a) <+ 0; V(b) <+ 0;
        V(m1.l.x) <+ 1.0;
    end
endmodule
)");
    CHECK(hasDiag(compNested->getAllDiagnostics(), diag::VamsFloatingNode));

    for (auto target : {"V(c1.b) <+ 1.0;", "V(top.c1.branch(x)) <+ 1.0;"}) {
        auto comp = compileVams(fmt::format(R"(
module child(p);
    inout p; electrical p, x;
    branch (x) b;
    analog I(p) <+ V(x);
endmodule
module top;
    electrical a, b;
    child c1(a); child c2(b);
    analog begin
        V(a) <+ 0; V(b) <+ 0;
        {}
    end
endmodule
)",
                                            target));
        CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
    }
}

TEST_CASE("Detailed resolution keeps variables and real nets discrete") {
    CompilationOptions options;
    options.amsDetailedResolution = true;
    for (auto port : {"output reg p; initial p = 1'b0;", "input p; wreal p;"}) {
        auto comp = compileVams(fmt::format(R"(
module sub(p);
    {}
endmodule
module top;
    electrical e;
    analog V(e) <+ 1.0;
    sub u(e);
endmodule
)",
                                            port),
                                true, options);
        comp->getAllDiagnostics();
        auto segment = comp->getVamsState().getResolution(*comp).findSegment("top.u.p");
        REQUIRE(segment);
        CHECK(segment->domain == DisciplineDomain::Discrete);
    }
}

TEST_CASE("Detailed resolution of several parent disciplines") {
    CompilationOptions options;
    options.amsDetailedResolution = true;
    constexpr std::string_view design = R"(
discipline elec1; potential Voltage; flow Current; domain continuous; enddiscipline
discipline elec2; potential Voltage; flow Current; domain continuous; enddiscipline
{}
module sub(input [1:0] p); wire x; assign x = 1'b0; endmodule
module top;
    elec1 a; elec2 b;
    analog begin V(a) <+ 1.0; V(b) <+ 2.0; end
    sub u({{a, b}});
endmodule
)";

    auto compExclude =
        compileVams(fmt::format(design, "connectrules cr; connect elec1, elec2 resolveto exclude; "
                                        "endconnectrules"),
                    true, options);
    CHECK(hasDiag(compExclude->getAllDiagnostics(), diag::ExcludedDisciplines));

    auto compNoRule = compileVams(fmt::format(design, ""), true, options);
    compNoRule->getAllDiagnostics();
    auto segment = compNoRule->getVamsState().getResolution(*compNoRule).findSegment("top.u.p");
    REQUIRE(segment);
    CHECK(segment->discipline == nullptr);
    CHECK(segment->source == DisciplineSource::Unknown);
}

TEST_CASE("System parameters don't make other initializers constant") {
    auto comp = compileVams(R"(
module top(p);
    inout p; electrical p;
    real a = $mfactor + $abstime;
    real b = $mfactor + $temperature;
    real c = $mfactor + I(<p>);
    real d = $sqrt($mfactor) * 2.0;
    analog V(p) <+ 1.0;
endmodule
)");
    CHECK(countDiag(comp->getAllDiagnostics(), diag::VamsNonConstantInitializer) == 3);
}

TEST_CASE("A paramset makes its source Verilog-AMS") {
    auto tree = SyntaxTree::fromText(R"(
`begin_keywords "1800-2017"
module m; parameter real r = 1.0; endmodule
`end_keywords
`begin_keywords "VAMS-2023"
paramset ps m;
    real x = 1.0;
    real y = x;
    parameter real p = "abc";
    .r = 2.0;
endparamset
`end_keywords
`begin_keywords "1800-2017"
module top; ps u(); endmodule
`end_keywords
)");
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    auto diags = compilation.getAllDiagnostics();
    CHECK(hasDiag(diags, diag::VamsNonConstantInitializer));
    CHECK(hasDiag(diags, diag::VamsParameterStringConversion));
}

TEST_CASE("Output variable in a for-generate block is used") {
    auto comp = compileVams(R"(
module top;
    genvar i;
    for (i = 0; i < 2; i = i + 1) begin : g
        (* desc = "output" *) real x;
    end
endmodule
)");
    auto diags = analyzeUnused(*comp);
    CHECK(!hasDiag(diags, diag::UnusedVariable));
}

TEST_CASE("A net reached hierarchically is a candidate only there") {
    constexpr std::string_view design = R"(
module child(p);
    inout p; electrical p, x;
    analog V(p) <+ 1.0;
endmodule
module top;
    electrical a, b; real r;
    child c1(a); child c2(b);
    analog {}
endmodule
)";
    for (auto probe : {"r = V(c2.x);", "r = V(top.c2.branch(x));"}) {
        auto comp = compileVams(fmt::format(design, probe));
        CHECK(hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
    }

    auto comp = compileVams(fmt::format(design, "begin V(c1.x) <+ 1.0; r = V(c1.x); end"));
    CHECK(!hasDiag(comp->getAllDiagnostics(), diag::VamsFloatingNode));
}

TEST_CASE("Only math functions pass system parameters through") {
    auto comp = compileVams(R"(
module top;
    real a = $mfactor + $simparam("gmin");
    real b = $simparam("gmin", $mfactor);
    real c = $mfactor + $vt(300.0);
    real d = $mfactor + $fopen("foo");
    real e = $sqrt($mfactor) + $max($mfactor, 2.0);
    real f = abs($mfactor) + min($mfactor, 2.0) + max($mfactor, 2.0);
    real g = ln1p($mfactor) + expm1($mfactor) + ln($mfactor);
endmodule
)");
    CHECK(countDiag(comp->getAllDiagnostics(), diag::VamsNonConstantInitializer) == 4);
}
