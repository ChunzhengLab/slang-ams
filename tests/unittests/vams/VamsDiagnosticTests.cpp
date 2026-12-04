// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

// One counterexample per Verilog-AMS semantic rule: each source must produce
// exactly the listed errors, which also guards against cascading diagnostics.

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"

using namespace slang::ast;

namespace {

constexpr std::string_view declarations = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
nature Current; units = "A"; access = I; abstol = 1p; endnature
nature Temperature; units = "K"; access = Temp; abstol = 1m; endnature
discipline electrical; potential Voltage; flow Current; enddiscipline
discipline voltage; potential Voltage; enddiscipline
discipline thermal; potential Temperature; enddiscipline
)";

} // namespace

TEST_CASE("VAMS nature and discipline rules") {
    const Counterexample cases[] = {
        {"a discipline binds natures [3.6.2.1]",
         "discipline d; potential electrical; enddiscipline",
         {diag::NotANature}},
        {"a nature derives from discipline.potential or .flow [3.6.2.6]",
         "nature N : Voltage.potential; endnature",
         {diag::NotADiscipline}},
        {"the discipline binds the quantity a nature derives from [3.6.2.6]",
         "nature N : voltage.flow; endnature",
         {diag::DisciplineLacksNature}},
        {"derivation is acyclic [3.6.1.1]",
         "discipline d; potential A; enddiscipline\nnature A : d.potential; endnature",
         {diag::RecursiveNatureDerivation}},
        {"a base nature has abstol, access and units [3.6.1.2]",
         R"(nature N; units = "X"; access = Nx; endnature)",
         {diag::MissingNatureAttribute}},
        {"attribute names are unique within a nature [3.6.1.3]",
         R"(nature N; units = "X"; access = Nx; abstol = 1; abstol = 2; endnature)",
         {diag::DuplicateNatureAttribute}},
        {"a derived nature inherits its units [3.6.1.2]",
         R"(nature N : Voltage; units = "mV"; endnature)",
         {diag::InheritedNatureAttribute}},
        {"units is a string [3.6.1.2]",
         "nature N; units = 1; access = Nx; abstol = 1; endnature",
         {diag::InvalidNatureAttribute}},
        {"a derived ddt_nature is related to the parent's [3.6.1.2]",
         "nature N : Voltage; ddt_nature = Current; endnature",
         {diag::UnrelatedNatureAttribute}},
        {"base natures have distinct access functions [3.13.2]",
         R"(nature N; units = "X"; access = V; abstol = 1; endnature)",
         {diag::DuplicateNatureAccess}},
        {"a discipline overrides attributes its nature has [3.6.2.5]",
         "discipline d; potential Voltage; potential.foo = 1; enddiscipline",
         {diag::UnknownNatureAttribute}},
        {"a discipline binds each quantity once [3.6.2.1]",
         "discipline d; potential Voltage; potential Voltage; enddiscipline",
         {diag::DuplicateDisciplineBinding}},
        {"potential and flow natures differ [3.6.2.1]",
         "discipline d; potential Voltage; flow Voltage; enddiscipline",
         {diag::SameNatureForPotentialAndFlow}},
        {"a discrete discipline binds no natures [3.6.2.2]",
         "discipline d; domain discrete; potential Voltage; enddiscipline",
         {diag::DiscreteDomainWithNatures}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS net and branch rules") {
    const Counterexample cases[] = {
        {"a net has one discipline [3.10]",
         "module m; electrical a; voltage a; endmodule",
         {diag::RedeclaredNetDiscipline}},
        {"so does a reg [3.6]",
         "discipline ddiscrete; domain discrete; enddiscipline\n"
         "module m; reg r; ddiscrete r; ddiscrete r; endmodule",
         {diag::RedeclaredNetDiscipline}},
        {"ground has a continuous discipline [3.6.4]",
         "module m; ground g; endmodule",
         {diag::GroundWithoutContinuousDiscipline}},
        {"a branch has one or two terminals [3.12]",
         "module m; electrical a, b, c; branch (a, b, c) br; endmodule",
         {diag::TooManyBranchTerminals}},
        {"branch terminals are nets [3.12]",
         "module m; real r; branch (r) br; endmodule",
         {diag::InvalidBranchTerminal}},
        {"branch terminals have disciplines [3.12]",
         "module m; wire w; branch (w) br; endmodule",
         {diag::BranchTerminalWithoutDiscipline}},
        {"branch terminals have compatible disciplines [3.11.1]",
         "module m; electrical a; thermal t; branch (a, t) br; endmodule",
         {diag::IncompatibleBranchTerminals}},
        {"vector terminals have the same width [3.12]",
         "module m; electrical [3:0] b4; electrical [1:0] b2; branch (b4, b2) br; endmodule",
         {diag::BranchTerminalWidthMismatch}},
        {"a vector branch range matches its terminals [3.12]",
         "module m; electrical [3:0] b4; branch (b4) br[0:1]; endmodule",
         {diag::BranchRangeWidthMismatch}},
        {"a port branch names a port [3.12.1]",
         "module m; electrical n; branch (<n>) pb; endmodule",
         {diag::PortBranchNotAPort}},
        {"only a continuous net has a nodeset [3.6.3.2]",
         "discipline ddiscrete; domain discrete; enddiscipline\n"
         "module m; ddiscrete d = 1; endmodule",
         {diag::DiscreteNodeset}},
        {"a nodeset is constant [3.6.3.2]",
         "module m; real x; electrical n = x; endmodule",
         {diag::ConstEvalNonConstVariable}},
        {"a bus nodeset has a value or null for each bit at most [3.6.3.2]",
         "module m; electrical [0:1] b = '{1.0, 2.0, 3.0}; endmodule",
         {diag::NodesetTooManyValues}},
        {"a wreal net has a discrete discipline, also from out of context [3.7]",
         "module top; wreal x; endmodule\nmodule oomr; electrical top.x; endmodule",
         {diag::WrealContinuousDiscipline}},
        {"null elements belong to nodesets [3.6.3.2]",
         "module m; real r[0:2] = '{1.0, , 2.0}; endmodule",
         {diag::NullPatternElement}},
        {"a string does not contain NUL [3.3]",
         "module m; parameter string s = \"a\\0b\"; endmodule",
         {diag::VamsStringNul}},
        {"a reg reaching a continuous port needs a discipline [F.2.1 4b]",
         "module sub(p); input p; electrical p; endmodule\nmodule m; reg r; sub s(r); endmodule",
         {diag::UnresolvedMixedSignal}},
        {"a continuous input port connects to signals, not expressions [6.2.2]",
         "module sub(p); input p; electrical p; endmodule\n"
         "module m; electrical a, b; sub s1(a + b); sub s2(1'b0); endmodule",
         {diag::ContinuousPortExpression, diag::ContinuousPortExpression}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS nodesets and signal connections") {
    // A nodeset is an initial guess for the analog solver, not a driver; a bus's
    // may leave bits null [3.6.3.2]. Continuous input ports connect to nets,
    // variables, selects and concatenations of them [6.2.2].
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, R"(
module sub(p); input p; electrical p; endmodule
module bus4(b); input [3:0] b; electrical [3:0] b; endmodule
module leaf; wire w; endmodule
module m(p);
    inout p;
    electrical p = 1.0;
    electrical a = 5.0, c;
    electrical [0:4] bus = '{2.3, 4.5, , 6.0};
    electrical [7:0] w;
    reg r;
    wire [1:0] x;
    leaf l();
    electrical l.w = 250.0;
    sub s1(a); sub s2(w[3]);
    bus4 b1(w[7:4]); bus4 b2({a, c, x});
endmodule
)")));
    NO_COMPILATION_ERRORS;

    // The nodeset gives the net no initializer, and so no driver.
    auto& m = compilation.getRoot().lookupName<InstanceSymbol>("m").body;
    CHECK(!m.find<NetSymbol>("a").getInitializer());
    CHECK(!m.find<NetSymbol>("bus").getInitializer());
}

TEST_CASE("VAMS access function and contribution rules") {
    const Counterexample cases[] = {
        {"the access function matches the discipline [4.4]",
         "module m; voltage a; real x; analog x = I(a); endmodule",
         {diag::UnknownAnalogAccess}},
        {"an access takes a branch or one or two nets [5.4.1]",
         "module m; electrical a, b, c; real x; analog x = V(a, b, c); endmodule",
         {diag::BadAnalogAccessArguments}},
        {"a bus is accessed one element at a time [4.4]",
         "module m; electrical [3:0] bus; real x; analog x = V(bus); endmodule",
         {diag::InvalidAnalogAccessIndex}},
        {"a hierarchical branch names an instance [5.4.1]",
         "module m; electrical a; real x; analog x = V(a.branch(a)); endmodule",
         {diag::InvalidBranchInstance}},
        {"a nature attribute reference names an attribute [4.6]",
         "module m; electrical a; real x; analog x = a.potential.nope; endmodule",
         {diag::AnalogAttributeNotFound}},
        {"continuous nets are read through access functions [3.13.3]",
         "module m; electrical a; real x; analog x = a; endmodule",
         {diag::AnalogNetReadDirectly}},
        {"a contribution targets a branch access [5.4]",
         "module m; real x; analog x <+ 1; endmodule",
         {diag::ExpectedContributionTarget}},
        {"an indirect contribution equates a branch access [5.4.3]",
         "module m; electrical a; real x; analog V(a) : x == 0; endmodule",
         {diag::ExpectedIndirectContributionAccess}},
        {"contributions are analog behavior [5.4]",
         "module m; electrical a; initial V(a) <+ 1; endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"analog initial blocks do not contribute [5.2.1]",
         "module m; electrical a; analog initial V(a) <+ 1; endmodule",
         {diag::AnalogConstructInRestrictedContext}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS analog operator and function rules") {
    const Counterexample cases[] = {
        {"analog operators are analog behavior [4.5]",
         "module m; real x, y; initial x = ddt(y); endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"analog functions have no analog operators [4.7.1]",
         "module m; analog function real f; input real a; f = idt(a); endfunction endmodule",
         {diag::AnalogConstructInRestrictedContext}},
        {"analog events appear in event controls [5.10]",
         "module m; electrical a; real x; analog x = cross(V(a)); endmodule",
         {diag::AnalogEventOutsideControl}},
        {"analog function arguments are real, integer or string [4.7.1]",
         "module m; analog function real f; input [3:0] y; f = y; endfunction endmodule",
         {diag::InvalidAnalogFunctionType}},
        {"an analog function has an argument [4.7.1]",
         "module m; analog function real f; f = 1; endfunction endmodule",
         {diag::AnalogFunctionNeedsArgument}},
        {"analog functions are called from analog code [4.7.2]",
         "module m; analog function real f; input real y; f = y; endfunction\n"
         "real x; initial x = f(1.0); endmodule",
         {diag::AnalogCallInDigitalContext}},
        {"analog functions use only local variables [4.7.1]",
         "module m; real z; analog function real f; input real y; f = y + z; endfunction "
         "endmodule",
         {diag::AnalogFunctionNonlocalVariable}},
        {"genvar loops have constant bounds [5.9.3]",
         "module m; genvar i; real x[0:3], n; analog for (i = 0; i < n; i = i + 1) x[i] = 0; "
         "endmodule",
         {diag::ConstEvalNonConstVariable}},
        {"genvar loops end [5.9.3]",
         "module m; genvar i; real x; analog for (i = 0; i >= 0; i = i + 0) x = i; endmodule",
         {diag::MaxGenerateStepsExceeded}},
        {"genvar loops have one initialization and one step [5.9.3]",
         "module m; genvar i; real x; analog for (i = 0; i < 2; i = i + 1, i = i + 1) x = i; "
         "endmodule",
         {diag::VamsNotYetSupported}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS parameter rules") {
    const Counterexample cases[] = {
        {"a value range is well formed [3.4.2]",
         "module m; parameter real r = 1 from [2:1]; endmodule",
         {diag::InvalidVamsParameterRange}},
        {"a parameter value lies in its range [3.4.2]",
         "module m; parameter real r = 0 from (0:1); endmodule",
         {diag::VamsParameterOutOfRange}},
        {"an override lies in the range too [3.4.2]",
         "module c; parameter real r = 1 from (0:inf); endmodule\n"
         "module m; c #(.r(-1)) u(); endmodule",
         {diag::VamsParameterOutOfRange}},
        {"an aliasparam names a parameter of its module [3.4.7]",
         "module m; parameter real r = 1; aliasparam rr = nope; endmodule",
         {diag::InvalidVamsParameterAlias}},
    };
    checkCounterexamples(declarations, cases);
}

TEST_CASE("VAMS branch accesses have no constant value") {
    // Nothing in source asks for one, but evaluation must still fail cleanly.
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(
        fmt::format("{}\nmodule m(a); inout a; electrical a; real x; analog x = V(a); endmodule",
                    declarations)));
    NO_COMPILATION_ERRORS;

    const BranchAccessExpression* access = nullptr;
    compilation.getRoot().visit(
        makeVisitor([&](auto&, const BranchAccessExpression& expr) { access = &expr; }));
    REQUIRE(access);

    EvalContext context(ASTContext(compilation.getRoot(), LookupLocation::max));
    CHECK(access->eval(context).bad());
    auto diags = context.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::AnalogAccessNotConstant);
}

TEST_CASE("VAMS keeps the declaration rules of IEEE 1364-2005") {
    const Counterexample cases[] = {
        {"a variable's initializer is a constant [A.2.2.1 real_type]",
         "module m(p); inout p; electrical p;\n"
         "analog function real f; input x; real x; real y = x; f = y; endfunction\n"
         "analog V(p) <+ f(1.0); endmodule",
         {diag::VamsNonConstantInitializer}},
        {"a parameter in a parameter port list has a default [A.2.4 param_assignment]",
         "module m #(parameter real r); endmodule",
         {diag::VamsParameterNoDefault}},
        {"a paramset has a statement [A.1.9 paramset_declaration]",
         "module c; parameter real r = 1; endmodule\n"
         "paramset ps c; parameter real k = 2; endparamset",
         {diag::ParamsetWithoutStatement}},
    };
    checkCounterexamples(declarations, cases);

    // What the rules allow.
    CHECK(errorCodes(fmt::format("{}\n{}", declarations, R"(
module c; parameter real r = 1; endmodule
paramset ps c; parameter real k = 2; .r = k; endparamset
module m #(parameter real r = 1.0)(p); inout p; electrical p; wire w; reg q;
    localparam real k = r * 2;
    real g = k + 1.0;
    assign w = q;
    analog function real f; input x; real x; real y = k; f = x + y; endfunction
    analog V(p) <+ f(g);
endmodule
)"))
              .empty());

    // Two relaxations that warn by default: real code and tools write them.
    auto warnings = [&](std::string_view source) {
        Compilation compilation;
        compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", declarations, source)));
        std::vector<DiagCode> codes;
        for (auto& diag : compilation.getAllDiagnostics())
            codes.push_back(diag.code);
        return codes;
    };
    CHECK(warnings("module m; reg r; reg [1:0] v; wire w; assign r = w; "
                   "assign {v[0], w} = 2'b01; endmodule") ==
          std::vector{diag::VamsContinuousAssignToVariable, diag::VamsContinuousAssignToVariable});
    CHECK(warnings("module c; parameter real r = 1; endmodule\n"
                   "paramset ps c; .r = 2; endparamset") ==
          std::vector{diag::VamsParamsetWithoutDeclaration});
    CHECK(warnings("module c; parameter real r = 1; endmodule\n"
                   "paramset ps c; endparamset module top; ps u(); endmodule") ==
          std::vector{diag::VamsParamsetWithoutDeclaration});

    // SystemVerilog keeps its own rules.
    Compilation sv;
    sv.addSyntaxTree(SyntaxTree::fromText(R"(
module m #(parameter real r); logic q; wire w; assign q = w; endmodule
module top; m #(1.0) u(); endmodule
)"));
    for (auto& diag : sv.getAllDiagnostics())
        CHECK(!diag.isError());
}
