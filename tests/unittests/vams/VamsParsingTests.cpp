// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/syntax/SyntaxPrinter.h"

namespace {

const ModuleDeclarationSyntax& onlyModule(const SyntaxTree& tree) {
    return onlyMember<ModuleDeclarationSyntax>(tree);
}

} // namespace

TEST_CASE("VAMS nature declarations") {
    auto tree = parseVams(R"(
nature Current;
    units = "A";
    access = I;
    idt_nature = Charge;
    abstol = 1e-12;
    custom_attr = 2 * 3;
endnature
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& nature = onlyMember<NatureDeclarationSyntax>(*tree);
    CHECK(nature.name.valueText() == "Current");
    CHECK(!nature.parent);
    CHECK(nature.semi.kind == TokenKind::Semicolon);
    REQUIRE(nature.items.size() == 5);
    CHECK(nature.items[0]->name.kind == TokenKind::UnitsKeyword);
    CHECK(nature.items[0]->value->kind == SyntaxKind::StringLiteralExpression);
    CHECK(nature.items[1]->name.kind == TokenKind::AccessKeyword);
    CHECK(nature.items[1]->value->kind == SyntaxKind::IdentifierName);
    CHECK(nature.items[2]->name.kind == TokenKind::IdtNatureKeyword);
    CHECK(nature.items[3]->name.kind == TokenKind::AbsTolKeyword);
    CHECK(nature.items[4]->name.kind == TokenKind::Identifier);
    CHECK(nature.items[4]->value->kind == SyntaxKind::MultiplyExpression);
}

TEST_CASE("VAMS nature parents and optional semicolon") {
    auto tree = parseVams(R"(
nature Base units = "V"; endnature
nature Derived : Base; abstol = 1u; endnature
nature FromDiscipline : electrical.flow
    abstol = 1p;
endnature
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& members = tree->root().as<CompilationUnitSyntax>().members;
    REQUIRE(members.size() == 3);

    auto& base = members[0]->as<NatureDeclarationSyntax>();
    CHECK(!base.semi);
    CHECK(base.items.size() == 1);

    auto& derived = members[1]->as<NatureDeclarationSyntax>();
    REQUIRE(derived.parent);
    CHECK(derived.parent->name.valueText() == "Base");
    CHECK(!derived.parent->dot);

    auto& fromDisc = members[2]->as<NatureDeclarationSyntax>();
    REQUIRE(fromDisc.parent);
    CHECK(fromDisc.parent->name.valueText() == "electrical");
    CHECK(fromDisc.parent->potentialOrFlow.kind == TokenKind::FlowKeyword);
}

TEST_CASE("VAMS nature declaration errors") {
    // Junk inside the body is reported once and skipped.
    auto tree = parseVams(R"(
nature N;
    units = "A";
    42 + + ;
    abstol = 1;
endnature
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedNatureAttribute});
    CHECK(onlyMember<NatureDeclarationSyntax>(*tree).items.size() == 2);

    // A missing end keyword doesn't swallow the following description.
    tree = parseVams(R"(
nature N;
    units = "A";
module m; endmodule
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedToken});
    auto& members = tree->root().as<CompilationUnitSyntax>().members;
    REQUIRE(members.size() == 2);
    CHECK(members[1]->kind == SyntaxKind::ModuleDeclaration);

    // The parent's potential/flow selector is required after a dot.
    tree = parseVams("nature N : electrical.abstol; endnature");
    CHECK(!tree->diagnostics().empty());
}

TEST_CASE("VAMS discipline declarations") {
    auto tree = parseVams(R"(
discipline electrical;
    potential Voltage;
    flow Current;
    potential.abstol = 1m;
    flow.units = "mA";
    domain continuous;
enddiscipline
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& disc = onlyMember<DisciplineDeclarationSyntax>(*tree);
    CHECK(disc.name.valueText() == "electrical");
    REQUIRE(disc.items.size() == 5);

    auto& potential = disc.items[0]->as<NatureBindingSyntax>();
    CHECK(potential.potentialOrFlow.kind == TokenKind::PotentialKeyword);
    CHECK(potential.nature.valueText() == "Voltage");

    auto& flow = disc.items[1]->as<NatureBindingSyntax>();
    CHECK(flow.potentialOrFlow.kind == TokenKind::FlowKeyword);

    auto& override1 = disc.items[2]->as<NatureAttributeOverrideSyntax>();
    CHECK(override1.potentialOrFlow.kind == TokenKind::PotentialKeyword);
    CHECK(override1.attribute->name.kind == TokenKind::AbsTolKeyword);

    auto& override2 = disc.items[3]->as<NatureAttributeOverrideSyntax>();
    CHECK(override2.attribute->name.kind == TokenKind::UnitsKeyword);

    auto& domain = disc.items[4]->as<DisciplineDomainBindingSyntax>();
    CHECK(domain.discreteOrContinuous.kind == TokenKind::ContinuousKeyword);
}

TEST_CASE("VAMS discipline names and errors") {
    // Escaped names, empty bodies and the optional semicolon.
    auto tree = parseVams(R"(
discipline \logic ;
    domain discrete;
enddiscipline
discipline empty enddiscipline
)");
    CHECK(report(tree->diagnostics()) == "");
    auto& members = tree->root().as<CompilationUnitSyntax>().members;
    REQUIRE(members.size() == 2);
    CHECK(members[0]->as<DisciplineDeclarationSyntax>().name.valueText() == "logic");
    CHECK(members[1]->as<DisciplineDeclarationSyntax>().items.empty());

    tree = parseVams(R"(
discipline d;
    potential Voltage;
    units = "V";
enddiscipline
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedDisciplineItem});

    tree = parseVams("discipline d; domain analog; enddiscipline");
    CHECK(!tree->diagnostics().empty());
}

TEST_CASE("VAMS branch declarations") {
    auto tree = parseVams(R"(
module m(p, n);
    inout p, n;
    electrical p, n;
    electrical [3:0] bus;
    branch (p, n) res, cap;
    branch (p) toGround;
    branch (bus[1], bus[0]) b10;
    branch (bus[3:2], n) arr[0:1];
    branch (<p>) pb;
    (* desc = "attributed" *) branch (n) attr;
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    SmallVector<const BranchDeclarationSyntax*> branches;
    for (auto member : onlyModule(*tree).members) {
        if (member->kind == SyntaxKind::BranchDeclaration)
            branches.push_back(&member->as<BranchDeclarationSyntax>());
    }
    REQUIRE(branches.size() == 6);

    CHECK(branches[0]->terminals.size() == 2);
    CHECK(branches[0]->declarators.size() == 2);
    CHECK(branches[1]->terminals.size() == 1);
    CHECK(branches[2]->terminals[0]->kind == SyntaxKind::IdentifierSelectName);
    REQUIRE(branches[3]->declarators.size() == 1);
    CHECK(branches[3]->declarators[0]->dimensions.size() == 1);

    REQUIRE(branches[4]->terminals.size() == 1);
    auto& portBranch = branches[4]->terminals[0]->as<PortBranchExpressionSyntax>();
    CHECK(portBranch.port->as<IdentifierNameSyntax>().identifier.valueText() == "p");

    CHECK(branches[5]->attributes.size() == 1);
}

TEST_CASE("VAMS branch declaration errors") {
    auto tree = parseVams("module m; branch res; endmodule");
    CHECK(!tree->diagnostics().empty());

    tree = parseVams("module m; branch (a, b); endmodule");
    CHECK(!tree->diagnostics().empty());

    tree = parseVams("module m; branch (<p) b; endmodule");
    CHECK(!tree->diagnostics().empty());
}

TEST_CASE("VAMS ground and wreal net declarations") {
    auto tree = parseVams(R"(
module m(a, b, c);
    input wreal a;
    output wreal b;
    inout c;
    electrical c;
    ground gnd;
    ground electrical vss;
    wreal w1, w2 = 1.5;
    wreal [0:3] warr;
endmodule
module ansi(input wreal x, output wreal y);
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& members = tree->root().as<CompilationUnitSyntax>().members;
    REQUIRE(members.size() == 2);

    SmallVector<const NetDeclarationSyntax*> nets;
    for (auto member : members[0]->as<ModuleDeclarationSyntax>().members) {
        if (member->kind == SyntaxKind::NetDeclaration)
            nets.push_back(&member->as<NetDeclarationSyntax>());
    }
    REQUIRE(nets.size() == 4);
    CHECK(nets[0]->netType.kind == TokenKind::GroundKeyword);
    CHECK(nets[0]->type->kind == SyntaxKind::ImplicitType);
    CHECK(nets[1]->netType.kind == TokenKind::GroundKeyword);
    CHECK(nets[1]->type->kind == SyntaxKind::NamedType);
    CHECK(nets[2]->netType.kind == TokenKind::WRealKeyword);
    CHECK(nets[2]->declarators.size() == 2);
    CHECK(nets[2]->declarators[1]->initializer);
    CHECK(nets[3]->netType.kind == TokenKind::WRealKeyword);

    auto& ansiPorts = *members[1]->as<ModuleDeclarationSyntax>().header->ports;
    auto& firstPort = ansiPorts.as<AnsiPortListSyntax>().ports[0]->as<ImplicitAnsiPortSyntax>();
    CHECK(firstPort.header->as<NetPortHeaderSyntax>().netType.kind == TokenKind::WRealKeyword);
}

TEST_CASE("VAMS declarations are only allowed in the right places") {
    auto tree = parseVams("module m; nature N; endnature endmodule");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInModule});

    tree = parseVams("module m; discipline D; enddiscipline endmodule");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInModule});

    tree = parseVams("branch (a, b) br;");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInCU});

    // Branches are allowed in generate blocks.
    tree = parseVams(R"(
module m;
    electrical a, b;
    generate if (1) begin : g
        branch (a, b) br;
    end endgenerate
endmodule
)");
    CHECK(report(tree->diagnostics()) == "");
}

TEST_CASE("VAMS declarations round trip through the syntax printer") {
    auto text = withKeywords("VAMS-2023", R"(
nature Voltage;
  units = "V"; access = V; // comment
  abstol = 1u;
endnature
discipline electrical potential Voltage; potential.abstol=1n; domain continuous; enddiscipline
module m(p, n); inout p, n; electrical p, n; ground gnd; wreal w;
  branch ( p , n ) br [0:1] ; branch (<p>) pb;
endmodule
)");
    auto tree = SyntaxTree::fromFileInMemory(text, SyntaxTree::getDefaultSourceManager());
    CHECK(report(tree->diagnostics()) == "");
    CHECK(SyntaxPrinter::printFile(*tree) == text);
}

TEST_CASE("VAMS wreal nets elaborate") {
    auto codes = compileCodes(parseVams(R"(
module m;
    wreal w;
endmodule
module ports(input wreal i);
endmodule
)"));
    CHECK(codes.empty());
}

TEST_CASE("VAMS paramset declarations") {
    auto tree = parseVams(R"(
paramset nch nmos_model;
    (* desc = "length" *) parameter real l = 1u from (0:inf);
    localparam real lmin = 0.1u;
    real area;
    aliasparam length = l;
    .l = l;
    .$mfactor = 2;
    area = l * 1u;
    if (l < lmin) area = 0;
endparamset
)");
    CHECK(report(tree->diagnostics()) == "");

    auto& ps = onlyMember<ParamSetDeclarationSyntax>(*tree);
    CHECK(ps.name.valueText() == "nch");
    CHECK(ps.moduleName.valueText() == "nmos_model");

    std::vector<SyntaxKind> kinds;
    for (auto item : ps.items)
        kinds.push_back(item->kind);
    CHECK(kinds ==
          std::vector<SyntaxKind>{SyntaxKind::ParameterDeclarationStatement,
                                  SyntaxKind::ParameterDeclarationStatement,
                                  SyntaxKind::DataDeclaration, SyntaxKind::AliasParamDeclaration,
                                  SyntaxKind::ParamSetAssignment, SyntaxKind::ParamSetAssignment,
                                  SyntaxKind::ExpressionStatement,
                                  SyntaxKind::ConditionalStatement});

    auto& system = ps.items[5]->as<ParamSetAssignmentSyntax>();
    CHECK(system.name.kind == TokenKind::SystemIdentifier);
    CHECK(system.name.valueText() == "$mfactor");
}

TEST_CASE("VAMS paramset errors and placement") {
    auto tree = parseVams(R"(
paramset p m;
    parameter real x = 1;
    ) ] )
    .x = x;
endparamset
)");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedParamSetItem});
    CHECK(onlyMember<ParamSetDeclarationSyntax>(*tree).items.size() == 2);

    // A paramset conditional keeps each assignment as a separate syntax node.
    tree = parseVams("paramset p m; parameter v = 0; if (v) .x = 1; else .x = 2; endparamset");
    CHECK(tree->diagnostics().empty());
    auto& conditional =
        onlyMember<ParamSetDeclarationSyntax>(*tree).items[1]->as<ConditionalStatementSyntax>();
    CHECK(conditional.statement->kind == SyntaxKind::ParamSetAssignment);
    REQUIRE(conditional.elseClause);
    CHECK(conditional.elseClause->clause->kind == SyntaxKind::ParamSetAssignment);

    // A missing endparamset stops at the next description.
    tree = parseVams("paramset p m; .x = 1;\nmodule m; endmodule");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::ExpectedToken});
    CHECK(tree->root().as<CompilationUnitSyntax>().members.size() == 2);

    tree = parseVams("module m; paramset p m; .x = 1; endparamset endmodule");
    CHECK(diagCodes(*tree) == std::vector<DiagCode>{diag::NotAllowedInModule});

    // A paramset is a design element, so `begin_keywords can't appear inside it.
    tree = parseVams("paramset p m;\n`begin_keywords \"VAMS-2023\"\n.x = 1;\nendparamset");
    CHECK(std::ranges::count(diagCodes(*tree), diag::DirectiveInsideDesignElement) == 1);

    CHECK(errorCodes("paramset p m; parameter real k = 1; .x = k; endparamset") ==
          std::vector<DiagCode>{diag::InvalidParamsetTarget});
}

TEST_CASE("VAMS value ranges are only allowed on parameters") {
    // value_range is part of param_assignment only [A.2.4].
    auto tree = parseVams("module m; real r = 1 from [0:1]; endmodule");
    CHECK(!tree->diagnostics().empty());
    CHECK(findAll<ParamValueRangeExpressionSyntax>(*tree).empty());

    tree = parseVams(
        "module m #(parameter p = 1 from [0:1], localparam q = 2 exclude 0); endmodule");
    CHECK(report(tree->diagnostics()) == "");
    CHECK(findAll<ParamValueRangeExpressionSyntax>(*tree).size() == 2);
}
