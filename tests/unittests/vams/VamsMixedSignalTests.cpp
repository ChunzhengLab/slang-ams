// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/syntax/SyntaxPrinter.h"

TEST_CASE("VAMS connectrules declarations") {
    auto tree = parseVams(R"(
connectrules mixed;
    connect a2d;
    connect a2d merged;
    connect d2a split #(.vdd(1.8), .vss(0));
    connect a2d input \logic , output electrical;
    connect bidir electrical, \logic ;
    connect electrical, highvoltage resolveto electrical;
    connect \logic resolveto exclude;
endconnectrules
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& rules = onlyMember<ConnectRulesDeclarationSyntax>(*tree);
    CHECK(rules.name.valueText() == "mixed");
    REQUIRE(rules.items.size() == 7);

    auto insertion = [&](size_t i) -> auto& {
        return rules.items[i]->as<ConnectInsertionSyntax>();
    };
    auto resolution = [&](size_t i) -> auto& {
        return rules.items[i]->as<ConnectResolutionSyntax>();
    };

    CHECK(insertion(0).moduleName.valueText() == "a2d");
    CHECK(!insertion(0).mode);
    CHECK(!insertion(0).parameters);
    CHECK(!insertion(0).overrides);

    CHECK(insertion(1).mode.kind == TokenKind::MergedKeyword);

    CHECK(insertion(2).mode.kind == TokenKind::SplitKeyword);
    REQUIRE(insertion(2).parameters);
    CHECK(insertion(2).parameters->parameters.size() == 2);

    auto& directed = *insertion(3).overrides;
    CHECK(directed.firstDirection.kind == TokenKind::InputKeyword);
    CHECK(directed.firstDiscipline.valueText() == "logic");
    CHECK(directed.secondDirection.kind == TokenKind::OutputKeyword);
    CHECK(directed.secondDiscipline.valueText() == "electrical");

    auto& plain = *insertion(4).overrides;
    CHECK(!plain.firstDirection);
    CHECK(!plain.secondDirection);

    CHECK(resolution(5).disciplines.size() == 2);
    CHECK(resolution(5).result.valueText() == "electrical");
    CHECK(resolution(6).disciplines.size() == 1);
    CHECK(resolution(6).result.kind == TokenKind::ExcludeKeyword);
}

TEST_CASE("VAMS connectrules errors and placement") {
    auto tree = parseVams(R"(
connectrules r;
    connect a2d;
    resolveto electrical;
    connect b2d;
endconnectrules
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedConnectRulesItem});
    CHECK(onlyMember<ConnectRulesDeclarationSyntax>(*tree).items.size() == 2);

    tree = parseVams("connectrules r; connect electrical, logic; endconnectrules");
    CHECK(!tree->diagnostics().empty());

    tree = parseVams("module m; connectrules r; endconnectrules endmodule");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInModule});

    // connectrules is a design element: directives like `begin_keywords are
    // rejected inside it and accepted again after it.
    tree = parseVams(R"(
connectrules r;
`begin_keywords "VAMS-2023"
endconnectrules
`end_keywords
`begin_keywords "VAMS-2023"
`end_keywords
)");
    CHECK(std::ranges::count(diagCodes(*tree), diag::DirectiveInsideDesignElement) == 1);

    // Connect rules have semantics now; this one names no connect module.
    CHECK(compileCodes(parseVams("connectrules r; connect a2d; endconnectrules")) ==
          std::vector<DiagCode>{diag::NotAConnectModule});
}

TEST_CASE("VAMS connect modules are modules") {
    // module_keyword ::= module | macromodule | connectmodule [A.1.2]
    auto tree = parseVams(R"(
connectmodule a2d(d, a);
    input d;
    output a;
    real a;
endmodule
module top;
    wire x;
    real y;
    a2d bridge(x, y);
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& unit = tree->root().as<CompilationUnitSyntax>();
    REQUIRE(unit.members.size() == 2);
    auto& cm = unit.members[0]->as<ModuleDeclarationSyntax>();
    CHECK(cm.header->moduleKeyword.kind == TokenKind::ConnectModuleKeyword);
    CHECK(cm.endmodule.kind == TokenKind::EndModuleKeyword);

    // A connect module can be instantiated like any other module; automatic
    // insertion by connectrules is what has no semantics yet.
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    NO_COMPILATION_ERRORS;
    CHECK(compilation.getRoot().lookupName<InstanceSymbol>("top.bridge").getDefinition().name ==
          "a2d");
}

TEST_CASE("VAMS driver_update events") {
    auto tree = parseVams(R"(
module m;
    reg r;
    real x;
    always @(driver_update r or posedge r) x = 1;
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto events = findAll<SignalEventExpressionSyntax>(*tree);
    REQUIRE(events.size() == 2);
    CHECK(events[0]->edge.kind == TokenKind::DriverUpdateKeyword);
    CHECK(events[1]->edge.kind == TokenKind::PosEdgeKeyword);

    // driver_update has no edge kind of its own, so it must not pass as a
    // plain signal event.
    CHECK(compileCodes(tree) == std::vector<DiagCode>{diag::VamsNotYetSupported});
}

TEST_CASE("VAMS mixed-signal declarations round trip through the syntax printer") {
    auto text = withKeywords("VAMS-2023", R"(
connectmodule a2d (d,a); input d; output a; endmodule
connectrules r ;
  connect a2d merged #( .vdd ( 1.8 ) ) input \logic , output electrical ;
  connect electrical,\logic resolveto exclude;
endconnectrules
paramset p a2d; parameter real v=1 from[0:inf); .vdd=v; .$mfactor = 2 ; endparamset
module m; reg r; always @( driver_update r ) ; endmodule
)");
    auto tree = SyntaxTree::fromFileInMemory(text, SyntaxTree::getDefaultSourceManager());
    CHECK(report(tree->diagnostics()) == "");
    CHECK(SyntaxPrinter::printFile(*tree) == text);
}

TEST_CASE("VAMS connect modules are modules marked by their keyword") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
connectmodule a2d(d, a); input d; output a; endmodule
module m; endmodule
)"));
    NO_COMPILATION_ERRORS;

    auto definition = [&](std::string_view name) -> const DefinitionSymbol& {
        auto def = compilation.tryGetDefinition(name, compilation.getRoot()).definition;
        REQUIRE(def);
        return def->as<DefinitionSymbol>();
    };
    CHECK(vams::isConnectModule(definition("a2d")));
    CHECK(!vams::isConnectModule(definition("m")));
}
