// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"

namespace {

constexpr std::string_view disciplines = R"(
nature Voltage; units = "V"; access = V; abstol = 1u; endnature
discipline electrical; potential Voltage; domain continuous; enddiscipline
discipline discrete_signal; domain discrete; enddiscipline
)";

} // namespace

TEST_CASE("VAMS driver access calls and driver_update keep their runtime AST") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
connectmodule bridge(d, a);
    input d;
    inout a;
    discrete_signal d;
    electrical a;
    integer count, receivers, driver_kind, next_strength, i;
    reg current, next;
    reg [5:0] strength;
    real pending;
    always @(driver_update(d) or posedge d) begin
        count = $driver_count(d);
        current = $driver_state(d, i);
        strength = $driver_strength(d, i);
        pending = $driver_delay(d, i);
        next = $driver_next_state(d, i);
        next_strength = $driver_next_strength(d, i);
        driver_kind = $driver_type(d, i);
    end
    analog receivers = $receiver_count(d);
endmodule
module top;
    discrete_signal d;
    electrical a;
    bridge conv(d, a);
endmodule
)")));
    NO_COMPILATION_ERRORS;

    const SignalEventControl* update = nullptr;
    flat_hash_map<std::string_view, const CallExpression*> calls;
    auto visitor = makeVisitor(
        [&](auto& self, const SignalEventControl& event) {
            if (event.edge == EdgeKind::DriverUpdate)
                update = &event;
            self.visitDefault(event);
        },
        [&](auto& self, const CallExpression& call) {
            calls.emplace(call.getSubroutineName(), &call);
            self.visitDefault(call);
        });
    auto& body = compilation.getRoot().lookupName<InstanceSymbol>("top.conv").body;
    body.visit(visitor);
    auto& d = body.find<NetSymbol>("d");
    REQUIRE(update);
    CHECK(update->expr.getSymbolReference() == &d);
    REQUIRE(calls.size() == 8);
    for (auto [name, call] : calls) {
        INFO(name);
        CHECK(call->isSystemCall());
        CHECK(call->arguments().front()->getSymbolReference() == &d);
        EvalContext context(ASTContext(body, LookupLocation::max));
        CHECK(call->eval(context).bad());
        auto diags = context.getAllDiagnostics();
        REQUIRE(diags.size() == 1);
        CHECK(diags[0].code == diag::SysFuncNotConst);
    }
    CHECK(calls.at("$driver_state")->type->getBitWidth() == 1);
    CHECK(calls.at("$driver_state")->type->isFourState());
    CHECK(calls.at("$driver_next_state")->type->getBitWidth() == 1);
    CHECK(calls.at("$driver_strength")->type->getBitWidth() == 6);
    CHECK(calls.at("$driver_delay")->type->isFloating());
    for (auto name : {"$driver_count", "$receiver_count", "$driver_next_strength", "$driver_type"})
        CHECK(calls.at(name)->type->isIntegral());

    CHECK(errorCodes(R"(
connectmodule monitor;
    wire signal;
    integer count;
    always @(driver_update signal) count = $driver_count(signal);
endmodule
module wrapper;
    monitor watch();
endmodule
)")
              .empty());
}

TEST_CASE("VAMS driver access counterexamples") {
    const Counterexample cases[] = {
        {"9.22: driver functions are restricted to connect modules",
         "module m; wire n; integer count; initial count = $driver_count(n); endmodule",
         {diag::VamsDriverAccessOutsideConnectModule}},
        {"9.22: driver state queries require a digital context",
         "connectmodule c; wire n; integer state; analog state = $driver_state(n, 0); endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessRequiresDigital}},
        {"9.22: an arbitrary expression is not a signal name",
         "connectmodule c; wire n; integer count; initial count = $driver_count(!n); endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessSignal}},
        {"9.22.3: a logic state query requires a single bit",
         "connectmodule c; wire [3:0] n; reg state; initial state = $driver_state(n, 0); endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessBit}},
        {"9.22.3: a negative driver index is invalid",
         "connectmodule c; wire n; reg state; initial state = $driver_state(n, -1); endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessIndex}},
        {"9.23.1: X and Z are invalid driver indices",
         "connectmodule c; wire n; real d; initial d = $driver_delay(n, 1'bz); endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessIndex}},
        {"9.23: supplementary driver functions require an index",
         "connectmodule c; wire n; integer kind; initial kind = $driver_type(n); endmodule "
         "module m; c c1(); endmodule",
         {diag::TooFewArguments}},
        {"9.22.5: driver_update requires a digital context",
         "connectmodule c; wire n; analog @(driver_update n) ; endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessRequiresDigital}},
        {"9.22.5: driver_update must name a discrete net",
         "connectmodule c; electrical a; always @(driver_update a) ; endmodule "
         "module m; c c1(); endmodule",
         {diag::VamsDriverAccessSignal}},
    };
    checkCounterexamples(disciplines, cases);
}

TEST_CASE("VAMS analog initial retains whole-node alias operands and their target paths") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(fmt::format("{}\n{}", disciplines, R"(
module m;
    parameter string path = "$root.supply.p";
    parameter enabled = 1;
    electrical node, other_node;
    integer result;
    analog initial begin
        if (enabled)
            result = $analog_node_alias(node, path);
        result = $analog_port_alias(other_node, "$root.supply.p");
    end
endmodule
)")));
    NO_COMPILATION_ERRORS;

    flat_hash_map<std::string_view, const CallExpression*> aliases;
    auto visitor = makeVisitor([&](auto&, const CallExpression& call) {
        aliases.emplace(call.getSubroutineName(), &call);
    });
    auto& body = compilation.getRoot().find<InstanceSymbol>("m").body;
    body.visit(visitor);
    REQUIRE(aliases.size() == 2);
    auto& nodeAlias = *aliases.at("$analog_node_alias");
    auto& portAlias = *aliases.at("$analog_port_alias");
    CHECK(nodeAlias.arguments()[0]->kind == ExpressionKind::ArbitrarySymbol);
    CHECK(nodeAlias.arguments()[0]->getSymbolReference() == &body.find<NetSymbol>("node"));
    CHECK(nodeAlias.arguments()[1]->getSymbolReference()->name == "path");
    CHECK(portAlias.arguments()[0]->getSymbolReference() == &body.find<NetSymbol>("other_node"));
    CHECK(portAlias.arguments()[1]->isImplicitString());
    CHECK(nodeAlias.type->isIntegral());
    EvalContext context(ASTContext(body, LookupLocation::max));
    CHECK(nodeAlias.eval(context).bad());
    auto diags = context.getAllDiagnostics();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].code == diag::SysFuncNotConst);
}

TEST_CASE("VAMS connect module driver and alias checks accept parameters from connect rules") {
    auto errors = errorCodes(fmt::format("{}\n{}", disciplines, R"(
connectmodule unbound_probe;
    parameter integer enabled = 1;
    parameter integer index = 0;
    parameter string path = "$root.top.node";
    electrical local_node;
    wire d;
    reg state;
    integer status;
    initial state = $driver_state(d, index);
    analog initial if (enabled == 1)
        status = $analog_node_alias(local_node, path);
endmodule
)"));
    CHECK(errors.empty());
}

TEST_CASE("VAMS analog node alias counterexamples") {
    const Counterexample cases[] = {
        {"9.20: alias functions require analog initial",
         "module m; electrical n; integer r; analog r = $analog_node_alias(n, \"x.n\"); endmodule",
         {diag::VamsAnalogAliasContext}},
        {"9.20: aliases name continuous nodes",
         "module m; wire n; integer r; analog initial r = $analog_node_alias(n, \"x.n\"); "
         "endmodule",
         {diag::VamsAnalogAliasNode}},
        {"9.20: a vector alias names the full node",
         "module m; electrical [1:0] n; integer r; "
         "analog initial r = $analog_port_alias(n[1], \"x.n\"); endmodule",
         {diag::VamsAnalogAliasNode}},
        {"9.20: a port cannot be the local alias node",
         "module m(n); inout n; electrical n; integer r; "
         "analog initial r = $analog_node_alias(n, \"x.n\"); endmodule",
         {diag::VamsAnalogAliasPort}},
        {"9.20: a node used in a child port connection cannot be aliased",
         "module device(p); inout p; electrical p; endmodule "
         "module m; electrical n; integer r; device d(n); "
         "analog initial r = $analog_node_alias(n, \"x.n\"); endmodule",
         {diag::VamsAnalogAliasPort}},
        {"9.20: the path is a constant string",
         "module m; electrical n; string path; integer r; "
         "analog initial r = $analog_node_alias(n, path); endmodule",
         {diag::VamsAnalogAliasPath}},
        {"9.20: alias calls require a constant guard",
         "module m; electrical n; integer runtime_guard, r; "
         "analog initial if (runtime_guard) r = $analog_node_alias(n, \"x.n\"); endmodule",
         {diag::VamsAnalogAliasConditional}},
    };
    checkCounterexamples(disciplines, cases);
}

TEST_CASE("VAMS port aliases support a port flow access") {
    const Counterexample cases[] = {
        {"the access can precede the analog initial block",
         R"(module sub(p); inout p; electrical p; endmodule
            module top;
                electrical n, a;
                sub u(n);
                integer ok; real current;
                analog current = I(<a>);
                analog initial ok = $analog_port_alias(a, "u.p");
            endmodule)",
         {}},
        {"a nonexistent port does not turn a node into a port alias",
         R"(module top;
                electrical a;
                integer ok; real current;
                analog initial ok = $analog_port_alias(a, "missing.p");
                analog current = I(<a>);
            endmodule)",
         {diag::PortBranchNotAPort}},
    };
    checkCounterexamples(R"(
nature Current; units = "A"; access = I; abstol = 1p; endnature
discipline electrical; flow Current; domain continuous; enddiscipline
)",
                         cases);
}

TEST_CASE("VAMS node aliases cannot target other aliases") {
    const Counterexample cases[] = {
        {"a local alias node cannot be the target of another alias",
         R"(module child; electrical n; endmodule
            module top;
                electrical a, b;
                child u();
                integer ok;
                analog initial begin
                    ok = $analog_node_alias(b, "a");
                    ok = $analog_node_alias(a, "u.n");
                end
            endmodule)",
         {diag::VamsAnalogAliasChained}},
        {"a hierarchical alias target cannot be an aliased node in another instance",
         R"(module child(p); inout p; electrical p; endmodule
            module top;
                electrical a, b, n;
                child u(n);
                integer ok;
                analog initial begin
                    ok = $analog_port_alias(a, "u.p");
                    ok = $analog_node_alias(b, "top.a");
                end
            endmodule)",
         {diag::VamsAnalogAliasChained}},
        {"two aliases may refer directly to the same ordinary target",
         R"(module child; electrical n; endmodule
            module top;
                electrical a, b;
                child u();
                integer ok;
                analog initial begin
                    ok = $analog_node_alias(a, "u.n");
                    ok = $analog_node_alias(b, "u.n");
                end
            endmodule)",
         {}},
    };
    checkCounterexamples(disciplines, cases);
}
