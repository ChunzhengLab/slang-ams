// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsResolution.h"
#include "slang/ast/vams/VamsSymbols.h"

namespace {

constexpr std::string_view disciplines = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; domain continuous; enddiscipline
discipline discrete_signal; domain discrete; enddiscipline
)";

std::vector<DiagCode> analysisErrors(std::string_view source) {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(source));
    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError())
            codes.push_back(diag.code);
    }
    if (codes.empty()) {
        compilation.freeze();
        analysis::AnalysisManager analysis;
        analysis.analyze(compilation);
        for (auto& diag : analysis.getDiagnostics()) {
            if (diag.isError())
                codes.push_back(diag.code);
        }
    }
    return codes;
}

} // namespace

TEST_CASE("VAMS wreal net type, ranges, zero default and real ports") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
module receive(input discrete_signal wreal [1:0] data, spare);
    real reading;
    always @(data[0]) reading = data[0];
endmodule
module drive(out);
    output discrete_signal wreal signed out;
    assign out = 2.5;
endmodule
module vector_source(out);
    output signed [0:1] out;
    wreal [0:1] out;
    assign out[0] = 3.0;
    assign out[1] = 4.0;
endmodule
module top;
    wreal discrete_signal [2:3] samples;
    wreal [1:0] backup;
    vector_source vector_driver(backup);
    wreal undriven;
    discrete_signal attached;
    wreal attached;
    wreal [2:1] tagged_vector;
    discrete_signal tagged_vector;
    receive receiver(samples, backup);
    drive driver(attached);
    assign samples[2] = attached;
    assign samples[3] = 1.0;
endmodule
)")));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().topInstances.front()->body;
    auto& netType = compilation.getNetType(TokenKind::WRealKeyword);
    CHECK(netType.name == "wreal");
    CHECK(netType.netKind == NetType::UserDefined);
    CHECK(netType.getResolutionFunction() == nullptr);
    CHECK(&netType.getDataType() == &compilation.getRealType());

    auto& undriven = top.find<NetSymbol>("undriven");
    CHECK(vams::isWreal(undriven));
    CHECK(vams::getNetDomain(undriven) == DisciplineDomain::Discrete);
    CHECK(&undriven.getType() == &compilation.getRealType());
    CHECK(undriven.getType().getDefaultValue().real() == 0.0);

    auto& samples = top.find<NetSymbol>("samples");
    CHECK(vams::isWreal(samples));
    CHECK(samples.discipline->name == "discrete_signal");
    CHECK(samples.getType().getFixedRange() == ConstantRange{2, 3});
    CHECK(samples.getType().getArrayElementType()->isFloating());
    auto& receiver = top.find<InstanceSymbol>("receiver");
    REQUIRE(receiver.getPortConnections().size() == 2);
    CHECK(receiver.getPortConnections().front()->getExpression()->getSymbolReference() == &samples);
    CHECK(receiver.body.find<NetSymbol>("spare").getType().getFixedRange() == ConstantRange{1, 0});

    auto& attached = top.find<NetSymbol>("attached");
    CHECK(vams::isWreal(attached));
    CHECK(attached.discipline->name == "discrete_signal");
    auto& taggedVector = top.find<NetSymbol>("tagged_vector");
    CHECK(taggedVector.discipline->name == "discrete_signal");
    CHECK(taggedVector.getType().getFixedRange() == ConstantRange{2, 1});

    compilation.freeze();
    analysis::AnalysisManager analysis;
    analysis.analyze(compilation);
    CHECK(report(analysis.getDiagnostics()) == "");
}

TEST_CASE("VAMS wreal compatible ports collapse without a numeric conversion") {
    auto source = R"(
module source(output wreal p);
    assign p = 1.25;
endmodule
module bridge(inout wire p);
    source s(p);
endmodule
module sink(input wreal p);
    real sample;
    always @(p) sample = p;
endmodule
module top;
    tri p;
    bridge b(.p);
    sink s(.*);
    real x;
    sink s2(2.5 * x);
    wire [63:0] bits;
    wreal real_net;
    assign real_net = $bitstoreal(bits);
    assign bits = $realtobits(real_net);
endmodule
)";
    CHECK(analysisErrors(source).empty());

    Compilation compilation;
    compilation.addSyntaxTree(parseVams(source));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().topInstances.front()->body;
    auto& p = top.find<NetSymbol>("p");
    auto& sink = top.find<InstanceSymbol>("s");
    auto expr = sink.getPortConnections().front()->getExpression();
    REQUIRE(expr);
    CHECK(expr->kind == ExpressionKind::NamedValue);
    CHECK(expr->getSymbolReference() == &p);
    CHECK(sink.body.find<NetSymbol>("p").getType().isFloating());
}

TEST_CASE("VAMS wreal stays discrete when connected to a continuous port") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
module sink(p);
    input p;
    electrical p;
    analog V(p) <+ 0.0;
endmodule
connectmodule r2e(r, e); input r; output e; wreal discrete_signal r; electrical e; endmodule
connectrules rules; connect r2e; endconnectrules
module top;
    wreal discrete_signal p;
    sink s(p);
endmodule
)")));
    NO_COMPILATION_ERRORS;
    auto& resolution = compilation.getVamsState().getResolution(compilation);
    auto segment = resolution.findSegment("top.p");
    REQUIRE(segment);
    CHECK(segment->domain == DisciplineDomain::Discrete);
    CHECK(segment->symbol->getType().isFloating());
    REQUIRE(resolution.getInsertions().size() == 1);
}

TEST_CASE("VAMS wreal declaration and connection counterexamples") {
    const Counterexample cases[] = {
        {"3.7: wreal carries real values",
         "module m; wreal real n; endmodule",
         {diag::WrealDeclarationType}},
        {"3.7: the discipline identifier names a discipline",
         "module m; wreal missing n; endmodule",
         {diag::UnknownWrealDiscipline}},
        {"6.5.2.2: the port discipline identifier names a discipline",
         "module m(input missing wreal n); endmodule",
         {diag::UnknownWrealDiscipline}},
        {"6.5.3: wreal ports have a discrete-time discipline",
         "module m(input electrical wreal n); endmodule",
         {diag::WrealContinuousDiscipline}},
        {"3.7: an ordinary wire needs an explicit conversion in an assignment to wreal",
         "module m; wire [63:0] bits; wreal n; assign n = bits; endmodule",
         {diag::WrealConnectionType}},
        {"3.7: an ordinary wire needs an explicit conversion in an assignment from wreal",
         "module m; wire [63:0] bits; wreal n; assign bits = n; endmodule",
         {diag::WrealConnectionType}},
        {"3.7: an integral net concatenation needs an explicit conversion from wreal",
         "module m; wire a, b; wreal n; assign {a, b} = n; endmodule",
         {diag::WrealConnectionType}},
        {"3.7: a declaration assignment must also provide a real value",
         "module m; wire n; wreal r = n; endmodule",
         {diag::WrealConnectionType}},
        {"3.7: a different net type cannot collapse into wreal",
         "module sink(input wreal n); endmodule "
         "module m; wand n; sink s(n); endmodule",
         {diag::WrealConnectionType}},
        {"3.7: incompatible net kinds also fail after a wire port alias",
         "module source(output wreal n); endmodule "
         "module sink(input wand n); endmodule "
         "module m; wire n; source a(n); sink b(n); endmodule",
         {diag::WrealConnectionType}},
        {"3.7: a bit variable is not a real output destination",
         "module source(output wreal n); endmodule "
         "module m; reg n; source s(n); endmodule",
         {diag::WrealConnectionType}},
        {"6.5.2.2: split port declarations must have identical ranges",
         "module m(n); input [1:0] n; wreal [0:1] n; endmodule",
         {diag::PortDeclDimensionsMismatch}},
        {"3.7: an output connection can collapse a wreal array element",
         "module source(output wreal n); endmodule "
         "module m; wreal [1:0] n; source s(n[0]); endmodule",
         {}},
        {"3.7: incompatible wire and real net array shapes cannot collapse",
         "module sink(input wreal [1:0] n); endmodule "
         "module m; wire [2:0] n; sink s(n); endmodule",
         {diag::WrealConnectionShape}},
    };
    checkCounterexamples(disciplines, cases);
}

TEST_CASE("VAMS wreal permits a single driver across collapsed port segments") {
    const Counterexample cases[] = {
        {"3.7: multiple drivers on one net",
         "module m; wreal n; assign n = 1.0; assign n = 2.0; endmodule",
         {diag::MultipleUDNTDrivers}},
        {"3.7: multiple drivers through two instances of the same module",
         "module source(output wreal n); assign n = 1.0; endmodule "
         "module m; wire n; source a(n), b(n); endmodule",
         {diag::MultipleUDNTDrivers}},
        {"3.7: initializers count across multiple transitive wire and tri aliases",
         "module source(inout wreal n); assign n = 1.0; endmodule "
         "module bridge(inout wire n); source a(n); endmodule "
         "module m; tri n = 0.0; bridge a(n); endmodule",
         {diag::MultipleUDNTDrivers}},
        {"3.7: packed and unpacked alias driver positions match in declaration order",
         "module source(inout wreal [7:6] n); assign n[7] = 1.0; endmodule "
         "module m; wire [0:1] n; assign n[0] = 0.0; source s(n); endmodule",
         {diag::MultipleUDNTDrivers}},
        {"3.7: distinct array elements have distinct drivers",
         "module source(inout wreal [7:6] n); assign n[7] = 1.0; endmodule "
         "module m; wire [0:1] n; assign n[1] = 0.0; source s(n); endmodule",
         {}},
        {"3.7: port aliases without drivers do not introduce a driver",
         "module relay(inout wreal n); endmodule "
         "module m; wreal n; relay a(n), b(n); endmodule",
         {}},
    };
    checkCounterexamples("", cases, analysisErrors);
}

TEST_CASE("VAMS wreal input with a real expression keeps its instance-specific driver") {
    const Counterexample cases[] = {
        {"3.7 a driven wreal input cannot share the checks for an unconnected input",
         R"(
module sink(input wreal input_net);
    assign input_net = 1.0;
endmodule
module top;
    sink unconnected();
    sink connected(2.0);
endmodule
)",
         {diag::MultipleUDNTDrivers}},
    };
    checkCounterexamples("", cases, analysisErrors);
}

TEST_CASE("VAMS wreal collapse only uncaches the affected hierarchy") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module drive(output wreal p);
    assign p = 1.0;
endmodule
module tap(input wire p);
    wire copy;
    assign copy = p;
endmodule
module relay(input wire p);
    tap nested(p);
endmodule
module top;
    wire real_path, ordinary_path;
    drive driver(real_path);
    relay hot0(real_path), cold0(ordinary_path), cold1(ordinary_path), hot1(real_path);
endmodule
)"));
    NO_COMPILATION_ERRORS;
    auto& top = compilation.getRoot().find<InstanceSymbol>("top").body;
    auto& hot0 = top.find<InstanceSymbol>("hot0");
    auto& hot1 = top.find<InstanceSymbol>("hot1");
    auto& cold0 = top.find<InstanceSymbol>("cold0");
    auto& cold1 = top.find<InstanceSymbol>("cold1");
    CHECK(hot0.getCanonicalBody() == nullptr);
    CHECK(hot1.getCanonicalBody() == nullptr);
    CHECK(hot0.body.find<InstanceSymbol>("nested").getCanonicalBody() == nullptr);
    CHECK(hot1.body.find<InstanceSymbol>("nested").getCanonicalBody() == nullptr);
    CHECK(cold1.getCanonicalBody() == &cold0.body);
    CHECK(cold0.body.find<InstanceSymbol>("nested").getCanonicalBody() == nullptr);

    compilation.freeze();
    analysis::AnalysisManager analysis;
    analysis.analyze(compilation);
    REQUIRE(analysis.getDiagnostics().empty());
}

TEST_CASE("VAMS collapsed wreal selections keep drivers on separate elements") {
    auto sources = R"(
module source(output wreal a); assign a = 1.0; endmodule
module tap(inout wreal a); endmodule
)";
    CHECK(analysisErrors(fmt::format("{}{}", sources, R"(
module top;
    wreal [0:1] bus;
    source s0(bus[0]), s1(bus[1]);
    tap t(bus[0]);
endmodule
)"))
              .empty());
    CHECK(analysisErrors(fmt::format("{}{}", sources, R"(
module top;
    wreal [0:1] bus;
    source s0(bus[0]), s1(bus[0]);
endmodule
)")) == std::vector<DiagCode>{diag::MultipleUDNTDrivers});

    const Counterexample cases[] = {
        {"a collapsed connection needs a static select",
         "module top; wreal [0:1] bus; integer index; tap t(bus[index]); endmodule",
         {diag::WrealConnectionStaticSelection}},
    };
    checkCounterexamples(sources, cases);
}

TEST_CASE("VAMS ordinary wire segments take on the selected wreal driving rules") {
    const Counterexample cases[] = {
        {"a logic assignment cannot drive a collapsed wire",
         "module top; wire w; assign w = 1'b1; tap t(w); endmodule",
         {diag::WrealDigitalDriver}},
        {"a gate cannot drive a collapsed wire",
         "module top; wire w, x; buf b(w, x); tap t(w); endmodule",
         {diag::WrealDigitalDriver}},
        {"a logic initializer cannot drive a collapsed tri",
         "module top; tri w = 1'b0; tap t(w); endmodule",
         {diag::WrealDigitalDriver}},
        {"a real assignment may drive a collapsed wire",
         "module top; wire w; assign w = 2.0; tap t(w); endmodule",
         {}},
        {"logic drivers on uncollapsed bits do not drive the wreal element",
         "module top; wire [1:0] w; assign w[1] = 1'b0; assign w[1] = 1'b1; "
         "assign w[0] = 2.0; tap t(w[0]); endmodule",
         {}},
    };
    checkCounterexamples("module tap(input wreal p); endmodule", cases, analysisErrors);
}

TEST_CASE("VAMS malformed wreal bounds do not generate a second driver error") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module child(inout wreal p);
    assign p = 1.0;
endmodule
module top;
    wreal [bad:0] w = 1.0;
    child u(w);
endmodule
)"));
    std::vector<DiagCode> errors;
    for (auto& diagnostic : compilation.getAllDiagnostics()) {
        if (diagnostic.isError())
            errors.push_back(diagnostic.code);
    }
    CHECK(errors == std::vector<DiagCode>{diag::UndeclaredIdentifier});

    compilation.freeze();
    analysis::AnalysisManager analysis;
    analysis.analyze(compilation);
    CHECK(std::ranges::none_of(analysis.getDiagnostics(), &Diagnostic::isError));
}

TEST_CASE("VAMS incompatible port diagnostics respect the selected wreal lanes") {
    const Counterexample cases[] = {
        {"a digital port on a separate lane has no connection to wreal",
         "module top; wire [1:0] w; source s(w[1]); tap t(w[0]); endmodule",
         {}},
        {"the same digital port cannot connect to a real lane",
         "module top; wire [1:0] w; source s(w[0]); tap t(w[0]); endmodule",
         {diag::WrealConnectionType}},
    };
    checkCounterexamples("module source(output wand p); assign p = 1'b0; endmodule "
                         "module tap(input wreal p); endmodule",
                         cases);
}

TEST_CASE("VAMS wreal signed is permitted on ports and keeps the real type") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module ansi_port(input wreal signed p); endmodule
module separate_port(p); input wreal signed p; endmodule
)"));
    NO_COMPILATION_ERRORS;
    for (auto module : compilation.getRoot().topInstances) {
        auto& p = module->body.find<NetSymbol>("p");
        CHECK(p.getType().isFloating());
        CHECK_FALSE(p.getType().isSigned());
    }

    const Counterexample cases[] = {
        {"signed is not part of a standalone wreal declaration",
         "module top; wreal signed p; endmodule",
         {diag::WrealDeclarationType}},
    };
    checkCounterexamples("", cases);
}
