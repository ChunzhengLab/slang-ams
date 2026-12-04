// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsResolution.h"
#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/text/Json.h"

using namespace slang::ast;
using namespace slang::ast::vams;

namespace {

constexpr std::string_view declarations = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
nature Temperature; units = "K"; access = Temp; abstol = 1m; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
discipline thermal; potential Temperature; enddiscipline
discipline ddiscrete; domain discrete; enddiscipline

module digital_out(out); output out; reg out; initial out = 0; endmodule
module digital_in(in); input in; reg r; always @(in) r = in; endmodule
module analog_in(in); input in; electrical in; analog V(in) <+ 0; endmodule
module analog_out(out); output out; electrical out; analog V(out) <+ 1; endmodule
module thermal_io(t); inout t; thermal t; endmodule

connectmodule d2a(d, a); input d; output a; ddiscrete d; electrical a; endmodule
connectmodule a2d(a, d); input a; output d; electrical a; ddiscrete d; endmodule
)";

/// All diagnostics of the given source, appended to the declarations.
std::vector<DiagCode> allCodes(std::string_view source) {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, source)));
    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    return codes;
}

} // namespace

TEST_CASE("VAMS discipline resolution across ports") {
    Compilation compilation;
    // The directive covers the modules that follow it in the text [10.2].
    compilation.addSyntaxTree(
        parseVams(fmt::format("`default_discipline ddiscrete\n{}\n{}", declarations, R"(
connectrules rules; connect d2a; endconnectrules
module top;
    wire mixed, analog_only, digital_only;
    digital_out d(mixed);
    analog_in a1(mixed);
    analog_in a2(analog_only);
    digital_out d2(digital_only);
endmodule
)")));
    NO_COMPILATION_ERRORS;

    auto& resolution = compilation.getVamsState().getResolution(compilation);
    auto segment = [&](std::string_view path) -> const NetSegment& {
        auto found = resolution.findSegment(path);
        INFO(path);
        REQUIRE(found);
        return *found;
    };

    // Continuous takes precedence where the two domains meet [F.2.1].
    auto& mixed = segment("top.mixed");
    CHECK(mixed.domain == DisciplineDomain::Continuous);
    CHECK(mixed.source == DisciplineSource::Resolved);
    CHECK(mixed.discipline->name == "electrical");

    auto& reg = segment("top.d.out");
    CHECK(reg.domain == DisciplineDomain::Discrete);
    CHECK(reg.source == DisciplineSource::Default);
    CHECK(reg.discipline->name == "ddiscrete");

    // Instances share their module's net, but each has its own segment.
    CHECK(segment("top.a1.in").source == DisciplineSource::Declared);
    CHECK(segment("top.a2.in").source == DisciplineSource::Declared);
    CHECK(&segment("top.a1.in") != &segment("top.a2.in"));
    CHECK(segment("top.analog_only").discipline->name == "electrical");

    // Signals without any declared discipline are left out.
    CHECK(!resolution.findSegment("top.digital_only"));
    CHECK(!resolution.findSegment("top.d2.out"));

    auto insertions = resolution.getInsertions();
    REQUIRE(insertions.size() == 1);
    CHECK(insertions[0].instancePath == "top.d");
    CHECK(insertions[0].port->name == "out");
    CHECK(&resolution.getSegments()[insertions[0].upper] == &mixed);
    CHECK(&resolution.getSegments()[insertions[0].lower] == &reg);
    REQUIRE(insertions[0].rule);
    CHECK(insertions[0].rule->module->name == "d2a");
}

TEST_CASE("VAMS discipline resolution leaves digital designs alone") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module leaf(output o); assign o = 1; endmodule
module top; wire w; leaf l(w); endmodule
)"));
    NO_COMPILATION_ERRORS;
    CHECK(compilation.getVamsState().getResolution(compilation).getSegments().empty());
    CHECK(compilation.getVamsState().getResolution(compilation).getInsertions().empty());
}

TEST_CASE("VAMS discipline resolution rules") {
    const Counterexample cases[] = {
        {"continuous ports connect compatible disciplines [7.4.3]",
         "module top; electrical e; thermal_io t(e); endmodule",
         {diag::IncompatiblePortDisciplines}},
        {"a signal's continuous disciplines are compatible [7.4.3]",
         "module top; wire w; analog_in a(w); thermal_io t(w); endmodule",
         {diag::IncompatibleSignalDisciplines}},
        {"a mixed port needs known disciplines on both sides [F.2.1]",
         "module top; wire w; digital_out d(w); analog_in a(w); endmodule",
         {diag::UnresolvedMixedSignal}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS connect modules are selected by direction and discipline") {
    Compilation compilation;
    compilation.addSyntaxTree(
        parseVams(fmt::format("`default_discipline ddiscrete\n{}\n{}", declarations, R"(
connectrules rules;
    connect d2a;
    connect a2d;
endconnectrules
module top;
    wire toAnalog, toDigital;
    digital_out d(toAnalog);
    analog_in a(toAnalog);
    analog_out o(toDigital);
    digital_in i(toDigital);
endmodule
)")));
    NO_COMPILATION_ERRORS;

    // Connect modules are inserted, so they are never top level [7.5].
    CHECK(std::ranges::none_of(compilation.getRoot().topInstances, [](auto top) {
        return vams::isConnectModule(top->getDefinition());
    }));

    // Data leaves digital_out through an output port and enters digital_in
    // through an input port [7.8.1].
    auto insertions = compilation.getVamsState().getResolution(compilation).getInsertions();
    REQUIRE(insertions.size() == 2);
    flat_hash_map<std::string, std::string_view> modules;
    for (auto& insertion : insertions) {
        REQUIRE(insertion.rule);
        modules[insertion.instancePath] = insertion.rule->module->name;
    }
    CHECK(modules["top.d"] == "d2a");
    CHECK(modules["top.i"] == "a2d");
}

TEST_CASE("VAMS resolveto rules pick one discipline for a net") {
    // Exact matches win over rules that merely cover the disciplines [7.7.2.1].
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
discipline electrical2; potential Voltage; flow Current; enddiscipline
discipline electrical3; potential Voltage; flow Current; enddiscipline
module analog_in2(in); input in; electrical2 in; endmodule
module analog_in3(in); input in; electrical3 in; endmodule
connectrules rules;
    connect electrical, electrical2, electrical3 resolveto electrical3;
    connect electrical, electrical2 resolveto electrical2;
endconnectrules
module top;
    wire exact, covered;
    analog_in a1(exact);
    analog_in2 a2(exact);
    analog_in2 b2(covered);
    analog_in3 b3(covered);
endmodule
)")));
    NO_COMPILATION_ERRORS;

    auto& resolution = compilation.getVamsState().getResolution(compilation);
    CHECK(resolution.findSegment("top.exact")->discipline->name == "electrical2");
    CHECK(resolution.findSegment("top.covered")->discipline->name == "electrical3");
}

TEST_CASE("VAMS connect rule diagnostics") {
    const Counterexample cases[] = {
        {"a connect statement names a connect module [7.7.1]",
         "connectrules r; connect thermal_io; endconnectrules",
         {diag::NotAConnectModule}},
        {"a connect module bridges one continuous and one discrete port [7.6]",
         "connectmodule bad(x); inout x; electrical x; endmodule\n"
         "connectrules r; connect bad; endconnectrules",
         {diag::InvalidConnectModule}},
        {"connect module ports pair input with output, or inout with inout [7.6]",
         "connectmodule bad(d, a); input d; input a; ddiscrete d; electrical a; endmodule\n"
         "connectrules r; connect bad; endconnectrules",
         {diag::InvalidConnectDirections}},
        {"overrides pair a continuous and a discrete discipline [7.7.1]",
         "connectrules r; connect d2a electrical, thermal; endconnectrules",
         {diag::ConnectOverrideDomains}},
        {"overrides are compatible with the module's disciplines [7.7.1]",
         "connectrules r; connect d2a ddiscrete, thermal; endconnectrules",
         {diag::IncompatibleConnectOverride}},
        {"resolveto exclude keeps disciplines apart [7.7.2]",
         "discipline e2; potential Voltage; flow Current; enddiscipline\n"
         "module in2(in); input in; e2 in; endmodule\n"
         "connectrules r; connect electrical, e2 resolveto exclude; endconnectrules\n"
         "module top; wire w; analog_in a(w); in2 b(w); endmodule",
         {diag::ExcludedDisciplines}},
    };
    checkCounterexamples(declarations, cases);

    // Warnings: several rules fit equally [7.7.2.1], and rules that exist but
    // bridge nothing for a mixed port [7.8.1].
    CHECK(std::ranges::count(allCodes(R"(
discipline e2; potential Voltage; flow Current; enddiscipline
module in2(in); input in; e2 in; endmodule
connectrules r;
    connect electrical, e2 resolveto electrical;
    connect electrical, e2 resolveto e2;
endconnectrules
module top; wire w; analog_in a(w); in2 b(w); endmodule
)"),
                             diag::AmbiguousResolveTo) == 1);
    // Parameters passed to a connect module are its own [7.7.3].
    CHECK(allCodes("connectrules r; connect d2a #(.vdd(1.8)); endconnectrules") ==
          std::vector<DiagCode>{diag::ParameterDoesNotExist});
    CHECK(allCodes("connectrules r; connect d2a #(1.8); endconnectrules") ==
          std::vector<DiagCode>{diag::TooManyParamAssignments});

    CHECK(std::ranges::count(allCodes(R"(
`default_discipline ddiscrete
connectrules r; connect a2d; endconnectrules
module digital_out2(out); output out; reg out; endmodule
module top; wire w; digital_out2 d(w); analog_in a(w); endmodule
)"),
                             diag::NoConnectModule) == 1);
}

TEST_CASE("VAMS disciplines of regs") {
    // A separate discipline declaration gives a reg its discipline [3.6], which
    // is how the discrete side of connect modules is usually written.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
connectmodule e2d(a, d); input a; output d; electrical a; reg d; ddiscrete d; endmodule
connectrules rules; connect e2d; endconnectrules
module digital_in2(in); input in; ddiscrete in; reg r; always @(in) r = in; endmodule
module top; reg q; ddiscrete q; wire w; analog_out o(w); digital_in2 i(w); endmodule
)")));
    NO_COMPILATION_ERRORS;

    auto& top = compilation.getRoot().lookupName<InstanceSymbol>("top").body;
    CHECK(vams::getDiscipline(top.find<VariableSymbol>("q"))->name == "ddiscrete");

    auto insertions = compilation.getVamsState().getResolution(compilation).getInsertions();
    REQUIRE(insertions.size() == 1);
    REQUIRE(insertions[0].rule);
    CHECK(insertions[0].rule->module->name == "e2d");
}

TEST_CASE("VAMS connect rules may name connect modules from elsewhere") {
    // Like unknown modules, unknown connect modules can be ignored on request.
    Bag options;
    CompilationOptions co;
    co.flags |= CompilationFlags::IgnoreUnknownModules;
    options.set(co);

    Compilation compilation(options);
    compilation.addSyntaxTree(parseVams("connectrules r; connect lib_e2l; endconnectrules"));
    NO_COMPILATION_ERRORS;
}

TEST_CASE("VAMS ports with a discipline but no direction") {
    // The LRM requires a direction [6.5.2.2], but its own examples in 7.8.6 omit
    // it for nets with a discipline; such a port is inout, with a warning that is
    // on by default.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module probe(p, q); electrical p; wire q; endmodule
)")));

    auto codes = std::vector<DiagCode>();
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    CHECK(codes ==
          std::vector<DiagCode>{diag::VamsPortWithoutDirection, diag::MissingPortIODeclaration});

    auto& body = compilation.getRoot().lookupName<InstanceSymbol>("probe").body;
    CHECK(body.findPort("p")->as<PortSymbol>().direction == ArgumentDirection::InOut);
}

TEST_CASE("VAMS out-of-context discipline declarations") {
    // A declaration from another module overrides the net's own [3.10], and the
    // name is looked up downward from the declaring instance first.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module leaf; wire n; endmodule
module top; leaf l(); electrical l.n; endmodule
)")));
    NO_COMPILATION_ERRORS;

    auto segment = compilation.getVamsState().getResolution(compilation).findSegment("top.l.n");
    REQUIRE(segment);
    CHECK(segment->discipline->name == "electrical");
    CHECK(segment->source == DisciplineSource::Declared);

    const Counterexample cases[] = {
        {"an out-of-context declaration names a net [3.10]",
         "module top; electrical nowhere.n; endmodule",
         {diag::OutOfContextNetNotFound}},
        {"it names a discipline [3.10]",
         "module leaf; wire n; endmodule\nmodule top; leaf l(); Voltage l.n; endmodule",
         {diag::NotADiscipline}},
        {"a segment has one out-of-context declaration [F.2.1 step 3]",
         "module leaf; wire n; endmodule\n"
         "module top; leaf l(); electrical l.n; electrical l.n; endmodule",
         {diag::RedeclaredNetDiscipline}},
        {"it is compatible with the net's own discipline [3.6.2]",
         "module leaf; electrical n; endmodule\n"
         "module top; leaf l(); thermal l.n; endmodule",
         {diag::IncompatibleOutOfContextDiscipline}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS basic and detailed discipline resolution") {
    // The hierarchy of LRM figure 7-6: digital blocks driving cmos1 outputs, two
    // of them below an intermediate module, and a mixed module next to them.
    // Where the connect modules go is what the two algorithms differ in [7.8.1].
    constexpr std::string_view design = R"(
discipline cmos1; domain discrete; enddiscipline
connectmodule cmos_d2a(i, o); input i; output o; cmos1 i; electrical o; endmodule
connectrules rules; connect cmos_d2a; endconnectrules
module blk(out); output out; cmos1 out; reg r; assign out = r; endmodule
module ablk(out); output out; electrical out; analog V(out) <+ 0; endmodule
module twoblks(out); output out; blk blk3(out); blk blk4(out); endmodule
module digital_blk(out); output out; blk blk1(out); blk blk2(out); twoblks two(out); endmodule
module mix(out); output out; blk blk2(out); ablk a(out); endmodule
module top; wire netD; digital_blk digital(netD); mix m(netD); endmodule
)";

    auto insertionsFor = [&](ResolutionMode mode) {
        Compilation compilation;
        compilation.getVamsState().setResolutionMode(mode);
        compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, design)));
        NO_COMPILATION_ERRORS;

        std::vector<std::string> paths;
        for (auto& insertion :
             compilation.getVamsState().getResolution(compilation).getInsertions()) {
            CHECK(insertion.rule);
            paths.push_back(insertion.instancePath);
        }
        std::ranges::sort(paths);
        return paths;
    };

    // Basic: the domains meet as high up as possible.
    CHECK(insertionsFor(ResolutionMode::Basic) ==
          std::vector<std::string>{"top.digital", "top.m.blk2"});

    // Detailed: the continuous discipline goes back down to every digital block.
    CHECK(insertionsFor(ResolutionMode::Detailed) ==
          std::vector<std::string>{"top.digital.blk1", "top.digital.blk2", "top.digital.two.blk3",
                                   "top.digital.two.blk4", "top.m.blk2"});
}

TEST_CASE("VAMS and SystemVerilog modules instantiate each other") {
    // Each file keeps its own keyword set [D2]: `logic` is a type in the SV file
    // and only an identifier in the Verilog-AMS one. The `default_discipline in
    // the first file still covers the SV modules that follow it [10.2].
    auto vams = parseVams(fmt::format("`default_discipline ddiscrete\n{}\n{}", declarations, R"(
module load(a); input a; electrical a; analog V(a) <+ 0; endmodule
module mixed_top; wire w; driver drv(w); load ld(w); endmodule
connectrules rules; connect d2a; endconnectrules
)"));
    auto sv = SyntaxTree::fromText(R"(
module driver(output logic q); initial q = 0; endmodule
module sv_top; mixed_top m(); endmodule
)");

    Compilation compilation;
    compilation.addSyntaxTree(vams);
    compilation.addSyntaxTree(sv);
    NO_COMPILATION_ERRORS;

    // The SV variable drives the Verilog-AMS wire that the analog load is on.
    auto& resolution = compilation.getVamsState().getResolution(compilation);
    auto wire = resolution.findSegment("sv_top.m.w");
    REQUIRE(wire);
    CHECK(wire->discipline->name == "electrical");

    auto driver = resolution.findSegment("sv_top.m.drv.q");
    REQUIRE(driver);
    CHECK(driver->source == DisciplineSource::Default);

    auto insertions = resolution.getInsertions();
    REQUIRE(insertions.size() == 1);
    CHECK(insertions[0].instancePath == "sv_top.m.drv");
    REQUIRE(insertions[0].rule);
    CHECK(insertions[0].rule->module->name == "d2a");
}

TEST_CASE("VAMS discipline declarations without a range on vector ports") {
    // The discipline goes to the whole port, which gives the net its shape; the
    // LRM wants identical ranges in both declarations [6.5.2.2], so it warns.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module m(trim, bus, same);
    input signed [3:0] trim; ddiscrete trim;
    inout [2:0] bus; electrical bus;
    inout [1:0] same; electrical [1:0] same;
endmodule
)")));

    auto codes = std::vector<DiagCode>();
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    CHECK(codes == std::vector<DiagCode>{diag::VamsPortRangeOmitted, diag::VamsPortRangeOmitted});

    auto& body = compilation.getRoot().lookupName<InstanceSymbol>("m").body;
    auto& trim = body.find<NetSymbol>("trim").getType();
    CHECK(trim.getBitWidth() == 4);
    CHECK(trim.isSigned());
    CHECK(body.find<NetSymbol>("bus").getType().getFixedRange() == ConstantRange(2, 0));
}

TEST_CASE("VAMS ports declared with a type and a separate discipline") {
    // `output reg o; ddiscrete o;` is one port, as `output o; reg o; ddiscrete o;`
    // is [6.5.2.2]: the discipline goes to the variable or net of the port.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module m(o, i, b, v);
    output reg o; ddiscrete o;
    input wire i; electrical i;
    inout wire [2:0] b; electrical [2:0] b;
    output reg [3:0] v; ddiscrete v;
    always #1 o = 1;
endmodule
)")));

    auto codes = std::vector<DiagCode>();
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    CHECK(codes == std::vector<DiagCode>{diag::VamsPortRangeOmitted});

    auto& body = compilation.getRoot().lookupName<InstanceSymbol>("m").body;
    auto discipline = [&](std::string_view name) {
        auto symbol = body.find(name);
        REQUIRE(symbol);
        auto value = symbol->as_if<ValueSymbol>();
        return value && vams::getDiscipline(*value) ? vams::getDiscipline(*value)->name : ""sv;
    };
    CHECK(body.find("o")->kind == SymbolKind::Variable);
    CHECK(discipline("o") == "ddiscrete");
    CHECK(discipline("i") == "electrical");
    CHECK(discipline("b") == "electrical");
    CHECK(body.find<NetSymbol>("b").getType().getFixedRange() == ConstantRange(2, 0));
    CHECK(body.find("v")->as<VariableSymbol>().getType().getBitWidth() == 4);

    const Counterexample cases[] = {
        {"a port has one discipline declaration [3.6]",
         "module m(o); output reg o; ddiscrete o; ddiscrete o; endmodule",
         {diag::RedeclaredNetDiscipline}},
    };
    checkCounterexamples(declarations, cases);

    // A port declared in the module header is not declared again [6.2].
    Compilation ansi;
    ansi.addSyntaxTree(parseVams(
        fmt::format("{}\n{}", declarations, "module m(output reg o); ddiscrete o; endmodule")));
    auto& diags = ansi.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::Redefinition);
}

TEST_CASE("VAMS port relaxations warn by default") {
    // Both relaxations accept code the LRM rejects, so neither may be silent.
    DiagnosticEngine engine(SyntaxTree::getDefaultSourceManager());
    auto group = engine.findDiagGroup("default");
    REQUIRE(group);
    auto diags = group->getDiags();
    CHECK(std::ranges::find(diags, diag::VamsPortWithoutDirection) != diags.end());
    CHECK(std::ranges::find(diags, diag::VamsPortRangeOmitted) != diags.end());
}

TEST_CASE("VAMS user-defined nettypes connected to a continuous port") {
    // Only discipline resolution judges the connection [7.4, F.2.1]: the type of a
    // continuous port is just its shape, so the nettype's type rule stays out.
    Compilation compilation;
    compilation.addSyntaxTree(SyntaxTree::fromText(R"(
package p;
    function automatic real s(input real d[]); return d[0]; endfunction
    nettype real vnet with s;
endpackage
module tb; import p::*; vnet a; real v = 1.0; assign a = v; res r(.p(a)); endmodule
)"));
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module res(p); inout p; electrical p; analog I(p) <+ V(p) / 1k; endmodule
)")));

    std::vector<DiagCode> errors;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError())
            errors.push_back(diag.code);
    }
    CHECK(errors == std::vector<DiagCode>{diag::UnresolvedMixedSignal});

    compilation.freeze();
    analysis::AnalysisManager analysis;
    analysis.analyze(compilation);
    CHECK(analysis.getDiagnostics().empty());
}

TEST_CASE("VAMS continuous nets are exempt from driver and port direction checks") {
    // Contributions, not drivers, give a continuous net its value, and port
    // directions mean nothing to it [5.6.1]: no port coercion, no undriven port.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
module res(p); inout p; electrical p; analog I(p) <+ V(p) / 1k; endmodule
module drv(o); output o; electrical o; analog V(o) <+ 1.0; endmodule
module snk(i); input i; electrical i; analog I(i) <+ V(i) / 1k; endmodule
module unused(u); output u; electrical u; endmodule
module top; electrical n, m; drv d(n); snk s(n); res q(n); unused z(m); endmodule
)"));
    NO_COMPILATION_ERRORS;

    compilation.freeze();
    analysis::AnalysisOptions options;
    options.flags |= analysis::AnalysisFlags::CheckUnused;
    analysis::AnalysisManager analysis(options);
    analysis.analyze(compilation);
    std::vector<DiagCode> codes;
    for (auto& diag : analysis.getDiagnostics())
        codes.push_back(diag.code);
    std::ranges::sort(codes);
    // Nor does a continuous net count as set but unused: m is used, by the port.
    CHECK(codes == std::vector{diag::UnusedPort});
}

TEST_CASE("VAMS unused checks follow Verilog-AMS semantics") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
module dev(p, n);
    inout p, n; electrical p, n;
    electrical inner;      // driven by a contribution only [5.6.1]
    electrical floating;   // nothing refers to it
    (* desc = "current", units = "A" *) real id;   // an output variable [3.2.1]
    real scratch;          // set but never read
    analog function real lim;
        input x; real x;   // one argument, declared in two parts [4.7.1]
        lim = x > 1 ? 1 : x;
    endfunction
    analog begin
        I(p, inner) <+ V(p, inner) / 1k;
        I(inner, n) <+ lim(V(inner, n));
        id = I(p, inner);
        scratch = 1;
    end
endmodule
module top; electrical a, b; dev d(a, b); endmodule
)"));
    NO_COMPILATION_ERRORS;

    compilation.freeze();
    analysis::AnalysisOptions options;
    options.flags |= analysis::AnalysisFlags::CheckUnused;
    analysis::AnalysisManager analysis(options);
    analysis.analyze(compilation);
    std::vector<std::pair<DiagCode, std::string>> found;
    for (auto& diag : analysis.getDiagnostics()) {
        std::string name;
        if (!diag.args.empty())
            if (auto s = std::get_if<std::string>(&diag.args.front()))
                name = *s;
        found.emplace_back(diag.code, name);
    }
    std::ranges::sort(found);
    std::vector<std::pair<DiagCode, std::string>> expected{
        {diag::UnusedNet, "floating"},
        {diag::UnusedButSetVariable, "scratch"},
    };
    std::ranges::sort(expected);
    CHECK(found == expected);
}

TEST_CASE("VAMS connect statements select by discipline") {
    // One connect module may bridge several discrete disciplines through
    // statements that override its ports [7.8.6]; a port takes the statement of
    // its own disciplines, also when the standard header comes in once on its
    // own and once more through the design's include, as with a prelude.
    auto header = (fs::path(findTestDir()) / "../disciplines.vams").string();
    Bag options;
    PreprocessorOptions pp;
    pp.keywordMapping = {{".../*.vams", KeywordVersion::vams_2023}};
    pp.additionalIncludePaths = {fs::path(header).parent_path()};
    options.set(pp);

    Compilation compilation;
    compilation.addSyntaxTree(
        SyntaxTree::fromFile(header, SyntaxTree::getDefaultSourceManager(), options).value());
    compilation.addSyntaxTree(SyntaxTree::fromText(R"(
`begin_keywords "VAMS-2023"
`include "disciplines.vams"
discipline d12; domain discrete; enddiscipline
discipline d18; domain discrete; enddiscipline
connectmodule e2l(el, cm); input el; output cm; reg cm; electrical el; ddiscrete cm; endmodule
connectrules rules;
    connect e2l input electrical, output d12;
    connect e2l input electrical, output d18;
endconnectrules
module dig12(in); input in; d12 in; endmodule
module dig18(in); input in; d18 in; endmodule
module ana(out); output out; electrical out; analog V(out) <+ 1; endmodule
module top; wire n12, n18; dig12 a(n12); ana s12(n12); dig18 b(n18); ana s18(n18); endmodule
`end_keywords
)",
                                                   options));
    NO_COMPILATION_ERRORS;

    auto insertions = compilation.getVamsState().getResolution(compilation).getInsertions();
    REQUIRE(insertions.size() == 2);
    for (auto& insertion : insertions) {
        REQUIRE(insertion.rule);
        auto expected = insertion.instancePath == "top.a" ? "d12"sv : "d18"sv;
        CHECK(insertion.rule->discretePort->discipline->name == expected);
    }
}

TEST_CASE("VAMS connect statement counterexamples") {
    const Counterexample cases[] = {
        {"a port matches one and only one connect statement [7.8.4]",
         "module dig(in); input in; ddiscrete in; endmodule\n"
         "connectrules r; connect a2d; connect a2d; endconnectrules\n"
         "module top; wire n; dig d(n); analog_out a(n); endmodule",
         {diag::AmbiguousConnectModule}},
    };
    checkCounterexamples(declarations, cases);

    // Domains meet only through a connect statement [3.11], also in a design
    // without any connect rules: an error by default in the driver.
    CHECK(allCodes("module dig(in); input in; ddiscrete in; endmodule\n"
                   "module top; wire n; dig d(n); analog_out a(n); endmodule") ==
          std::vector<DiagCode>{diag::NoConnectModule});
}

TEST_CASE("VAMS resolveto applies to purely discrete signals") {
    // Discrete disciplines meeting on a signal resolve through resolveto [7.7.2];
    // when several statements apply, the first does, with a warning [7.7.2.1].
    auto source = R"(
discipline d1; domain discrete; enddiscipline
discipline d2; domain discrete; enddiscipline
connectrules cr;
    connect d1, d2 resolveto d2;
    connect d1, d2 resolveto d1;
endconnectrules
module s1(p); inout p; d1 p; endmodule
module s2(p); inout p; d2 p; endmodule
module top; wire w; s1 u1(w); s2 u2(w); endmodule
)";
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(source));
    auto& diags = compilation.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::AmbiguousResolveTo);

    auto segment = compilation.getVamsState().getResolution(compilation).findSegment("top.w");
    REQUIRE(segment);
    CHECK(segment->discipline->name == "d2");
    CHECK(segment->source == DisciplineSource::Resolved);
}

TEST_CASE("VAMS default discrete discipline from the command line") {
    // --ams-discipline names the discrete discipline of segments that nothing else
    // gives one [3.8], after `default_discipline; it must be a discrete one.
    auto source = R"(
module dig(in); input in; reg r; always @(in) r = in; endmodule
module top; wire n; dig d(n); analog_out a(n); endmodule
)";
    auto compile = [&](std::string_view discipline, bool detailed = false) {
        CompilationOptions options;
        options.amsDefaultDiscipline = std::string(discipline);
        options.amsDetailedResolution = detailed;
        Bag bag;
        bag.set(options);
        auto compilation = std::make_unique<Compilation>(bag);
        compilation->addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, source)));
        return compilation;
    };
    auto codes = [](Compilation& compilation) {
        std::vector<DiagCode> result;
        for (auto& diag : compilation.getAllDiagnostics())
            result.push_back(diag.code);
        return result;
    };

    auto none = compile("");
    CHECK(codes(*none) == std::vector{diag::UnresolvedMixedSignal});

    auto given = compile("ddiscrete");
    CHECK(codes(*given) == std::vector{diag::NoConnectModule});
    auto segment = given->getVamsState().getResolution(*given).findSegment("top.d.in");
    REQUIRE(segment);
    CHECK(segment->discipline->name == "ddiscrete");
    CHECK(segment->source == DisciplineSource::Default);

    auto reports = [&](std::string_view discipline, DiagCode code) {
        auto compilation = compile(discipline);
        auto found = codes(*compilation);
        return std::ranges::find(found, code) != found.end();
    };
    CHECK(reports("electrical", diag::InvalidAmsDiscipline));
    CHECK(reports("nosuch", diag::InvalidAmsDiscipline));

    // The detailed algorithm applies it top-down too [F.2.2 step 5b].
    auto detailed = compile("ddiscrete", true);
    segment = detailed->getVamsState().getResolution(*detailed).findSegment("top.d.in");
    REQUIRE(segment);
    CHECK(segment->discipline->name == "ddiscrete");
}

TEST_CASE("VAMS detailed resolution passes a discrete parent's discipline down") {
    // Below a discrete segment, a segment still without a discipline takes its
    // parent's [F.2.2 step 5b]; the basic algorithm leaves it unknown.
    auto source = R"(
module leaf(p); inout p; wire p; endmodule
module mid(q); inout q; ddiscrete q; leaf l(q); endmodule
module top; wire w; mid m(w); digital_out d(w); endmodule
)";
    auto discipline = [&](bool detailed) -> std::string_view {
        CompilationOptions options;
        options.amsDetailedResolution = detailed;
        Bag bag;
        bag.set(options);
        Compilation compilation(bag);
        compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, source)));
        auto segment =
            compilation.getVamsState().getResolution(compilation).findSegment("top.m.l.p");
        return segment && segment->discipline ? segment->discipline->name : ""sv;
    };
    CHECK(discipline(false) == "");
    CHECK(discipline(true) == "ddiscrete");
}

TEST_CASE("VAMS default_discipline applies from where it appears") {
    // A directive inside a module applies to the signals declared after it [10.2].
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module dig(a, b);
    input a; reg ra; always @(a) ra = a;
`default_discipline ddiscrete
    input b; reg rb; always @(b) rb = b;
endmodule
`default_discipline
module top; wire n1, n2; dig d(n1, n2); analog_out o1(n1); analog_out o2(n2); endmodule
)")));
    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    CHECK(std::ranges::count(codes, diag::UnresolvedMixedSignal) == 1);

    auto& resolution = compilation.getVamsState().getResolution(compilation);
    auto before = resolution.findSegment("top.d.a");
    auto after = resolution.findSegment("top.d.b");
    REQUIRE(before);
    REQUIRE(after);
    CHECK(!before->discipline);
    REQUIRE(after->discipline);
    CHECK(after->discipline->name == "ddiscrete");
    CHECK(after->source == DisciplineSource::Default);
}

TEST_CASE("VAMS port connections through selects and concatenations") {
    // A discipline belongs to a whole net [3.6], so a select joins the net's
    // segment, and each net of a concatenation is connected to the port.
    auto select = allCodes(R"(
module top; wire [1:0] n; digital_in d(n[0]); analog_out a(n[0]); endmodule
)");
    CHECK(select == std::vector{diag::UnresolvedMixedSignal});

    auto concat = allCodes(R"(
module dig2(in); input [1:0] in; reg [1:0] r; always @(in) r = in; endmodule
module top; wire x, y; dig2 d({x, y}); analog_out a(x); endmodule
)");
    CHECK(concat == std::vector{diag::UnresolvedMixedSignal});
}

TEST_CASE("VAMS discipline resolution as JSON") {
    // The resolution is written by hierarchical path: the segments with their
    // nodesets [3.6.3.2], and the ports where connect modules go [7.8].
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
connectrules rules; connect a2d split; endconnectrules
module ddig(in); input in; ddiscrete in; reg r; always @(in) r = in; endmodule
module mid; electrical x = 1.0; endmodule
module top;
    electrical [0:2] bus = '{1.0, , 3.0};
    electrical top.m.x = 2.0;
    wire n;
    analog_out o(n);
    ddig d(n);
    mid m();
endmodule
)")));
    CHECK(compilation.getAllDiagnostics().empty());

    JsonWriter writer;
    serializeResolution(compilation, writer);
    CHECK(
        writer.view() ==
        R"({"resolution":"Basic","segments":[)"
        R"({"path":"analog_in.in","discipline":"electrical","domain":"Continuous",)"
        R"("source":"Declared"},)"
        R"({"path":"thermal_io.t","discipline":"thermal","domain":"Continuous",)"
        R"("source":"Declared"},)"
        R"({"path":"top.bus","discipline":"electrical","domain":"Continuous","source":"Declared",)"
        R"("nodeset":[1,null,3],"nodesetFrom":"top","hierarchicalNodeset":false},)"
        R"({"path":"top.n","discipline":"electrical","domain":"Continuous","source":"Resolved"},)"
        R"({"path":"top.o.out","discipline":"electrical","domain":"Continuous","source":"Declared"},)"
        R"({"path":"top.d.in","discipline":"ddiscrete","domain":"Discrete","source":"Declared"},)"
        R"({"path":"top.m.x","discipline":"electrical","domain":"Continuous","source":"Declared",)"
        R"("nodeset":2,"nodesetFrom":"top","hierarchicalNodeset":true}],)"
        R"("connectModules":[{"instance":"top.d","port":"in","upper":"top.n","lower":"top.d.in",)"
        R"("module":"a2d","connectRules":"rules","mode":"split","simulatorDefault":false}]})");
}
