// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"

using namespace slang::ast;

TEST_CASE("VAMS standard disciplines across compilation units") {
    Bag options;
    PreprocessorOptions pp;
    pp.keywordMapping = {{".../*.vams", KeywordVersion::vams_2023}};
    options.set(pp);
    auto header = SyntaxTree::fromFile((fs::path(findTestDir()) / "../disciplines.vams").string(),
                                       SyntaxTree::getDefaultSourceManager(), options);
    REQUIRE(header);

    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
module m(p, n);
    inout p, n;
    electrical p, n;
    wire w;
    electrical w;
    electrical [5:3] bus;
    ground electrical gnd;
    electrical gnd2;
    ground gnd2;
    branch (bus, p) vectorBranch;
    branch (bus[3], n) selected;
    branch (<p>) portBranch;
    analog begin
        I(vectorBranch[0]) <+ V(vectorBranch[0]); // indexed from 0 [3.12]
        I(selected) <+ I(portBranch);
    end
endmodule
module ansi(inout electrical [2:0] a, b);
    branch (a, b) vectorBranch;
    analog I(vectorBranch[0]) <+ V(vectorBranch[0]);
endmodule
)"));
    compilation.addSyntaxTree(*header);
    NO_COMPILATION_ERRORS;

    auto global = compilation.getVamsState().findGlobal("electrical");
    REQUIRE(global);
    auto& electrical = global->as<DisciplineSymbol>();
    REQUIRE(electrical.getNature(PotentialOrFlow::Potential));
    CHECK(electrical.getNature(PotentialOrFlow::Potential)->getAccessFunctionName() == "V");
    REQUIRE(electrical.getNature(PotentialOrFlow::Flow));
    CHECK(electrical.getNature(PotentialOrFlow::Flow)->getAccessFunctionName() == "I");

    auto& m = compilation.getRoot().find<InstanceSymbol>("m").body;
    for (auto name : {"p", "n", "w", "bus", "gnd", "gnd2"})
        CHECK(m.find<NetSymbol>(name).discipline == &electrical);
    // The data type of an analog net only gives its shape [3.13.3].
    CHECK(m.find<NetSymbol>("w").getType().isMatching(compilation.getLogicType()));
    CHECK(m.find<NetSymbol>("bus").getType().isPackedArray());
    CHECK(m.find<NetSymbol>("bus").getType().getFixedRange() == ConstantRange(5, 3));
    CHECK(vams::isGround(m.find<NetSymbol>("gnd")));
    CHECK(vams::isGround(m.find<NetSymbol>("gnd2")));
    CHECK(m.find<BranchSymbol>("vectorBranch").getRange() == ConstantRange(0, 2));
    CHECK_FALSE(m.find<BranchSymbol>("selected").getRange());
    CHECK(m.find<BranchSymbol>("portBranch").getPort() == m.findPort("p"));

    auto& ansi = compilation.getRoot().find<InstanceSymbol>("ansi").body;
    CHECK(ansi.find<NetSymbol>("b").discipline == &electrical);
    CHECK(ansi.find<BranchSymbol>("vectorBranch").getRange() == ConstantRange(0, 2));
}

TEST_CASE("VAMS nature inheritance and invalid declarations") {
    Compilation compilation;
    compilation.addSyntaxTree(parseVams(R"(
nature Voltage;
    units = "V";
    access = V;
    abstol = 1u;
endnature
discipline electrical;
    potential Voltage;
    potential.abstol = 2u;
enddiscipline
nature Precise : electrical.potential;
    scale = 3.0;
endnature
discipline invalidBinding;
    flow electrical;
enddiscipline
discipline invalidOverride;
    potential Voltage;
    potential.nonexistent = 1;
enddiscipline
nature Missing;
    units = "V";
    abstol = 1u;
endnature
)"));
    compilation.addSyntaxTree(parseVams("discipline electrical; enddiscipline"));
    auto& diags = compilation.getAllDiagnostics();
    CHECK(std::ranges::count(diags, diag::NotANature, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::UnknownNatureAttribute, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::MissingNatureAttribute, &Diagnostic::code) == 1);
    CHECK(std::ranges::count(diags, diag::Redefinition, &Diagnostic::code) == 1);

    auto global = compilation.getVamsState().findGlobal("Precise");
    REQUIRE(global);
    auto& precise = global->as<NatureSymbol>();
    CHECK(precise.getAccessFunctionName() == "V");
    REQUIRE(precise.findAttribute("abstol"));
    CHECK(precise.findAttribute("abstol")->getValue().real() == 2e-6);
    REQUIRE(precise.findAttribute("scale"));
    CHECK(precise.findAttribute("scale")->getValue().real() == 3.0);
}

TEST_CASE("VAMS natures and disciplines repeated across compilation units") {
    // Every file includes the standard header, so with separate compilation
    // units its declarations repeat; that is one declaration, not two [3.13.1].
    auto path = (fs::path(findTestDir()) / "../disciplines.vams").string();
    Bag options;
    PreprocessorOptions pp;
    pp.keywordMapping = {{".../*.vams", KeywordVersion::vams_2023}};
    options.set(pp);

    Compilation compilation;
    for (int i = 0; i < 2; i++) {
        auto header = SyntaxTree::fromFile(path, SyntaxTree::getDefaultSourceManager(), options);
        REQUIRE(header);
        compilation.addSyntaxTree(*header);
    }
    NO_COMPILATION_ERRORS;

    // A different declaration of the same name in another unit still clashes.
    Compilation clash;
    clash.addSyntaxTree(parseVams(R"(nature N; units = "A"; access = Na; abstol = 1; endnature)"));
    clash.addSyntaxTree(parseVams(R"(nature N; units = "B"; access = Nb; abstol = 1; endnature)"));
    std::vector<DiagCode> codes;
    for (auto& diag : clash.getAllDiagnostics())
        codes.push_back(diag.code);
    CHECK(codes == std::vector<DiagCode>{diag::Redefinition});
}
