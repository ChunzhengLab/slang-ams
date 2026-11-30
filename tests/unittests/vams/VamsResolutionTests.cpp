// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/vams/VamsResolution.h"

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
module analog_in(in); input in; electrical in; analog V(in) <+ 0; endmodule
module thermal_io(t); inout t; thermal t; endmodule
)";

} // namespace

TEST_CASE("VAMS discipline resolution across ports") {
    Compilation compilation;
    // The directive covers the modules that follow it in the text [10.2].
    compilation.addSyntaxTree(
        parseVams(fmt::format("`default_discipline ddiscrete\n{}\n{}", declarations, R"(
module top;
    wire mixed, analog_only, digital_only;
    digital_out d(mixed);
    analog_in a1(mixed);
    analog_in a2(analog_only);
    digital_out d2(digital_only);
endmodule
)")));
    NO_COMPILATION_ERRORS;

    auto& resolution = compilation.getVamsResolution();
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

    // Signals that never reach the continuous domain are left out.
    CHECK(!resolution.findSegment("top.digital_only"));
    CHECK(!resolution.findSegment("top.d2.out"));

    auto insertions = resolution.getInsertions();
    REQUIRE(insertions.size() == 1);
    CHECK(insertions[0].instancePath == "top.d");
    CHECK(insertions[0].port->name == "out");
    CHECK(&resolution.getSegments()[insertions[0].upper] == &mixed);
    CHECK(&resolution.getSegments()[insertions[0].lower] == &reg);
}

TEST_CASE("VAMS discipline resolution leaves digital designs alone") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module leaf(output o); assign o = 1; endmodule
module top; wire w; leaf l(w); endmodule
)"));
    NO_COMPILATION_ERRORS;
    CHECK(compilation.getVamsResolution().getSegments().empty());
    CHECK(compilation.getVamsResolution().getInsertions().empty());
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
