// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT

#include "VamsTest.h"

#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/driver/Driver.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceManager.h"
#include "slang/util/OS.h"

using namespace slang::driver;

namespace {

Token lexVams(std::string_view text, std::string_view version = "VAMS-2023") {
    return lexToken(withKeywords(version, text));
}

std::vector<Token> lexAll(std::string_view text, const Bag& options = {}) {
    diagnostics.clear();
    Preprocessor preprocessor(getSourceManager(), alloc, diagnostics, options);
    preprocessor.pushSource(text);

    std::vector<Token> tokens;
    while (true) {
        Token token = preprocessor.next();
        if (token.kind == TokenKind::EndOfFile)
            break;
        tokens.push_back(token);
    }
    return tokens;
}

std::string preprocessText(std::string_view text) {
    std::string result;
    for (auto& token : lexAll(text))
        result += token.toString();

    // Normalize whitespace so expectations don't depend on trivia layout.
    std::string normalized;
    bool space = false;
    for (char c : result) {
        if (c == ' ' || c == '\n' || c == '\t') {
            space = !normalized.empty();
            continue;
        }
        if (space)
            normalized += ' ';
        normalized += c;
        space = false;
    }
    return normalized;
}

struct KeywordEntry {
    std::string_view text;
    TokenKind kind;
    bool inVams23;
    bool inVams2023;
};

// Generated from Annex B of the Verilog-AMS 2.3.1 and 2023 LRMs, restricted
// to the keywords that IEEE 1364-2005 does not already reserve.
constexpr KeywordEntry VamsKeywords[] = {
    {"above"sv, TokenKind::AboveKeyword, true, true},
    {"abs"sv, TokenKind::AbsKeyword, true, true},
    {"absdelay"sv, TokenKind::AbsDelayKeyword, true, true},
    {"absdelta"sv, TokenKind::AbsDeltaKeyword, false, true},
    {"abstol"sv, TokenKind::AbsTolKeyword, true, true},
    {"ac_stim"sv, TokenKind::AcStimKeyword, true, true},
    {"access"sv, TokenKind::AccessKeyword, true, true},
    {"acos"sv, TokenKind::AcosKeyword, true, true},
    {"acosh"sv, TokenKind::AcoshKeyword, true, true},
    {"aliasparam"sv, TokenKind::AliasParamKeyword, true, true},
    {"analog"sv, TokenKind::AnalogKeyword, true, true},
    {"analysis"sv, TokenKind::AnalysisKeyword, true, true},
    {"asin"sv, TokenKind::AsinKeyword, true, true},
    {"asinh"sv, TokenKind::AsinhKeyword, true, true},
    {"assert"sv, TokenKind::AssertKeyword, true, false},
    {"atan"sv, TokenKind::AtanKeyword, true, true},
    {"atan2"sv, TokenKind::Atan2Keyword, true, true},
    {"atanh"sv, TokenKind::AtanhKeyword, true, true},
    {"branch"sv, TokenKind::BranchKeyword, true, true},
    {"break"sv, TokenKind::BreakKeyword, false, true},
    {"ceil"sv, TokenKind::CeilKeyword, true, true},
    {"connect"sv, TokenKind::ConnectKeyword, true, true},
    {"connectmodule"sv, TokenKind::ConnectModuleKeyword, true, true},
    {"connectrules"sv, TokenKind::ConnectRulesKeyword, true, true},
    {"continue"sv, TokenKind::ContinueKeyword, false, true},
    {"continuous"sv, TokenKind::ContinuousKeyword, true, true},
    {"cos"sv, TokenKind::CosKeyword, true, true},
    {"cosh"sv, TokenKind::CoshKeyword, true, true},
    {"cross"sv, TokenKind::CrossKeyword, true, true},
    {"ddt"sv, TokenKind::DdtKeyword, true, true},
    {"ddt_nature"sv, TokenKind::DdtNatureKeyword, true, true},
    {"ddx"sv, TokenKind::DdxKeyword, true, true},
    {"discipline"sv, TokenKind::DisciplineKeyword, true, true},
    {"discrete"sv, TokenKind::DiscreteKeyword, true, true},
    {"domain"sv, TokenKind::DomainKeyword, true, true},
    {"driver_update"sv, TokenKind::DriverUpdateKeyword, true, true},
    {"endconnectrules"sv, TokenKind::EndConnectRulesKeyword, true, true},
    {"enddiscipline"sv, TokenKind::EndDisciplineKeyword, true, true},
    {"endnature"sv, TokenKind::EndNatureKeyword, true, true},
    {"endparamset"sv, TokenKind::EndParamSetKeyword, true, true},
    {"exclude"sv, TokenKind::ExcludeKeyword, true, true},
    {"exp"sv, TokenKind::ExpKeyword, true, true},
    {"expm1"sv, TokenKind::Expm1Keyword, false, true},
    {"final_step"sv, TokenKind::FinalStepKeyword, true, true},
    {"flicker_noise"sv, TokenKind::FlickerNoiseKeyword, true, true},
    {"floor"sv, TokenKind::FloorKeyword, true, true},
    {"flow"sv, TokenKind::FlowKeyword, true, true},
    {"from"sv, TokenKind::FromKeyword, true, true},
    {"ground"sv, TokenKind::GroundKeyword, true, true},
    {"hypot"sv, TokenKind::HypotKeyword, true, true},
    {"idt"sv, TokenKind::IdtKeyword, true, true},
    {"idt_nature"sv, TokenKind::IdtNatureKeyword, true, true},
    {"idtmod"sv, TokenKind::IdtModKeyword, true, true},
    {"inf"sv, TokenKind::InfKeyword, true, true},
    {"initial_step"sv, TokenKind::InitialStepKeyword, true, true},
    {"laplace_nd"sv, TokenKind::LaplaceNdKeyword, true, true},
    {"laplace_np"sv, TokenKind::LaplaceNpKeyword, true, true},
    {"laplace_zd"sv, TokenKind::LaplaceZdKeyword, true, true},
    {"laplace_zp"sv, TokenKind::LaplaceZpKeyword, true, true},
    {"last_crossing"sv, TokenKind::LastCrossingKeyword, true, true},
    {"limexp"sv, TokenKind::LimExpKeyword, true, true},
    {"ln"sv, TokenKind::LnKeyword, true, true},
    {"ln1p"sv, TokenKind::Ln1pKeyword, false, true},
    {"log"sv, TokenKind::LogKeyword, true, true},
    {"max"sv, TokenKind::MaxKeyword, true, true},
    {"merged"sv, TokenKind::MergedKeyword, true, true},
    {"min"sv, TokenKind::MinKeyword, true, true},
    {"nature"sv, TokenKind::NatureKeyword, true, true},
    {"net_resolution"sv, TokenKind::NetResolutionKeyword, true, false},
    {"noise_table"sv, TokenKind::NoiseTableKeyword, true, true},
    {"noise_table_log"sv, TokenKind::NoiseTableLogKeyword, false, true},
    {"paramset"sv, TokenKind::ParamSetKeyword, true, true},
    {"potential"sv, TokenKind::PotentialKeyword, true, true},
    {"pow"sv, TokenKind::PowKeyword, true, true},
    {"resolveto"sv, TokenKind::ResolveToKeyword, true, true},
    {"return"sv, TokenKind::ReturnKeyword, false, true},
    {"sin"sv, TokenKind::SinKeyword, true, true},
    {"sinh"sv, TokenKind::SinhKeyword, true, true},
    {"slew"sv, TokenKind::SlewKeyword, true, true},
    {"split"sv, TokenKind::SplitKeyword, true, true},
    {"sqrt"sv, TokenKind::SqrtKeyword, true, true},
    {"string"sv, TokenKind::StringKeyword, true, true},
    {"tan"sv, TokenKind::TanKeyword, true, true},
    {"tanh"sv, TokenKind::TanhKeyword, true, true},
    {"timer"sv, TokenKind::TimerKeyword, true, true},
    {"transition"sv, TokenKind::TransitionKeyword, true, true},
    {"units"sv, TokenKind::UnitsKeyword, true, true},
    {"white_noise"sv, TokenKind::WhiteNoiseKeyword, true, true},
    {"wreal"sv, TokenKind::WRealKeyword, true, true},
    {"zi_nd"sv, TokenKind::ZiNdKeyword, true, true},
    {"zi_np"sv, TokenKind::ZiNpKeyword, true, true},
    {"zi_zd"sv, TokenKind::ZiZdKeyword, true, true},
    {"zi_zp"sv, TokenKind::ZiZpKeyword, true, true},
};

} // namespace

TEST_CASE("VAMS keyword version specifiers") {
    CHECK(LexerFacts::getKeywordVersion("VAMS-2.3") == KeywordVersion::vams_2_3);
    CHECK(LexerFacts::getKeywordVersion("VAMS-2023") == KeywordVersion::vams_2023);
    CHECK(!LexerFacts::getKeywordVersion("VAMS-2.4"));

    CHECK(LexerFacts::isVamsKeywordVersion(KeywordVersion::vams_2_3));
    CHECK(LexerFacts::isVamsKeywordVersion(KeywordVersion::vams_2023));
    CHECK(!LexerFacts::isVamsKeywordVersion(KeywordVersion::v1364_2005));
    CHECK(!LexerFacts::isVamsKeywordVersion(KeywordVersion::v1800_2023));

    lexVams("x", "VAMS-2.4");
    REQUIRE(!diagnostics.empty());
    CHECK(diagnostics.back().code == diag::UnrecognizedKeywordVersion);
}

TEST_CASE("VAMS keyword sets") {
    for (auto& entry : VamsKeywords) {
        INFO(entry.text);
        CHECK(LexerFacts::getTokenKindText(entry.kind) == entry.text);
        CHECK(LexerFacts::isKeyword(entry.kind));

        auto expected23 = entry.inVams23 ? entry.kind : TokenKind::Identifier;
        CHECK(lexVams(entry.text, "VAMS-2.3").kind == expected23);

        auto expected2023 = entry.inVams2023 ? entry.kind : TokenKind::Identifier;
        CHECK(lexVams(entry.text, "VAMS-2023").kind == expected2023);

        // None of these are reserved by plain Verilog.
        CHECK(lexVams(entry.text, "1364-2005").kind == TokenKind::Identifier);
    }

    // Every 1364-2005 keyword stays reserved under both AMS keyword sets.
    auto v2005 = LexerFacts::getKeywordTable(KeywordVersion::v1364_2005);
    for (auto version : {KeywordVersion::vams_2_3, KeywordVersion::vams_2023}) {
        auto table = LexerFacts::getKeywordTable(version);
        for (auto& [text, kind] : *v2005) {
            INFO(text);
            auto it = table->find(text);
            REQUIRE(it != table->end());
            CHECK(it->second == kind);
        }
    }

    CHECK(LexerFacts::getKeywordTable(KeywordVersion::vams_2_3)->size() == 210);
    CHECK(LexerFacts::getKeywordTable(KeywordVersion::vams_2023)->size() == 215);

    // SystemVerilog keywords that AMS doesn't reserve are plain identifiers.
    CHECK(lexVams("logic").kind == TokenKind::Identifier);
    CHECK(lexVams("int").kind == TokenKind::Identifier);
    CHECK(lexToken("sin").kind == TokenKind::Identifier);
}

TEST_CASE("VAMS contribution operator") {
    auto tokens = lexAll(withKeywords("VAMS-2023", "I(a,b) <+ x; y<+z;"));
    CHECK_DIAGNOSTICS_EMPTY;
    REQUIRE(tokens.size() == 13);
    CHECK(tokens[6].kind == TokenKind::LessThanPlus);
    CHECK(tokens[6].rawText() == "<+");
    CHECK(tokens[10].kind == TokenKind::LessThanPlus);
    CHECK(LexerFacts::getTokenKindText(TokenKind::LessThanPlus) == "<+");

    // Outside of AMS source text this is still less-than followed by plus.
    tokens = lexAll("y<+z");
    REQUIRE(tokens.size() == 4);
    CHECK(tokens[1].kind == TokenKind::LessThan);
    CHECK(tokens[2].kind == TokenKind::Plus);

    // Other operators starting with '<' are unaffected.
    tokens = lexAll(withKeywords("VAMS-2023", "a <= b << c <<< d <<= e"));
    REQUIRE(tokens.size() == 9);
    CHECK(tokens[1].kind == TokenKind::LessThanEquals);
    CHECK(tokens[3].kind == TokenKind::LeftShift);
    CHECK(tokens[5].kind == TokenKind::TripleLeftShift);
    CHECK(tokens[7].kind == TokenKind::LeftShiftEqual);
}

TEST_CASE("VAMS real scale factors") {
    struct Case {
        std::string_view text;
        double value;
    };
    constexpr Case cases[] = {
        {"1T"sv, 1e12},       {"2G"sv, 2e9},       {"3M"sv, 3e6},   {"4K"sv, 4e3},
        {"7k"sv, 7e3},        {"24.7K"sv, 24.7e3}, {"6m"sv, 6e-3},  {"1.3u"sv, 1.3e-6},
        {"10n"sv, 10e-9},     {"1.5p"sv, 1.5e-12}, {"2f"sv, 2e-15}, {"5a"sv, 5e-18},
        {"1_000k"sv, 1000e3}, {"0.5m"sv, 0.5e-3},
    };

    for (auto& c : cases) {
        INFO(c.text);
        Token token = lexVams(c.text);
        CHECK_DIAGNOSTICS_EMPTY;
        CHECK(token.kind == TokenKind::RealLiteral);
        CHECK(token.rawText() == c.text);
        CHECK(token.realValue() == c.value);
    }

    // Time literal suffixes win, so `timescale keeps working in AMS files.
    CHECK(lexVams("1ns").kind == TokenKind::TimeLiteral);
    CHECK(lexVams("10ms").kind == TokenKind::TimeLiteral);
    CHECK(lexVams("1fs").kind == TokenKind::TimeLiteral);

    // A scale factor must end the number.
    auto tokens = lexAll(withKeywords("VAMS-2023", "1meg 2uA"));
    REQUIRE(tokens.size() == 4);
    CHECK(tokens[0].kind == TokenKind::IntegerLiteral);
    CHECK(tokens[1].kind == TokenKind::Identifier);
    CHECK(tokens[1].rawText() == "meg");
    CHECK(tokens[2].kind == TokenKind::IntegerLiteral);
    CHECK(tokens[3].rawText() == "uA");

    // Exponents are unchanged.
    Token exp = lexVams("1.5e3");
    CHECK(exp.kind == TokenKind::RealLiteral);
    CHECK(exp.realValue() == 1.5e3);

    // Without AMS keywords there are no scale factors.
    tokens = lexAll("1k 1.5n");
    REQUIRE(tokens.size() == 4);
    CHECK(tokens[0].kind == TokenKind::IntegerLiteral);
    CHECK(tokens[1].kind == TokenKind::Identifier);
}

TEST_CASE("VAMS scale factor letters inside based literals") {
    // Hex digits like 'f' and 'a' are also scale factors; the number parser
    // must still see them as digits of a based literal.
    auto tree = SyntaxTree::fromText(withKeywords("VAMS-2023", R"(
module m;
    localparam p0 = 'h1f;
    localparam p1 = 'h 1a;
    localparam p2 = 8'h1f;
    localparam p3 = 'h1fa;
    localparam real r0 = 2.5k;
endmodule
)"));
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    NO_COMPILATION_ERRORS;

    auto& root = compilation.getRoot();
    CHECK(root.lookupName<ParameterSymbol>("m.p0").getValue().integer() == 0x1f);
    CHECK(root.lookupName<ParameterSymbol>("m.p1").getValue().integer() == 0x1a);
    CHECK(root.lookupName<ParameterSymbol>("m.p2").getValue().integer() == 0x1f);
    CHECK(root.lookupName<ParameterSymbol>("m.p3").getValue().integer() == 0x1fa);
    CHECK(root.lookupName<ParameterSymbol>("m.r0").getValue().real() == 2.5e3);
}

TEST_CASE("VAMS predefined macros") {
    auto test = R"(
`ifdef __VAMS_ENABLE__ ams `else digital `endif
`ifdef __VAMS_COMPACT_MODELING__ cm `endif
)";

    CHECK(preprocessText(test) == "digital");
    CHECK(preprocessText(withKeywords("VAMS-2023", test)) == "ams cm");
    CHECK(preprocessText(withKeywords("VAMS-2.3", test)) == "ams cm");
    CHECK_DIAGNOSTICS_EMPTY;

    // They go away again once the AMS keywords are no longer active.
    auto scoped = R"(
`begin_keywords "VAMS-2023"
`ifdef __VAMS_ENABLE__ inside `endif
`end_keywords
`ifdef __VAMS_ENABLE__ outside `endif
)";
    CHECK(preprocessText(scoped) == "inside");
    CHECK_DIAGNOSTICS_EMPTY;

    // `undefineall doesn't remove them.
    CHECK(preprocessText(withKeywords("VAMS-2023", "`undefineall\n" + std::string(test))) ==
          "ams cm");
    CHECK_DIAGNOSTICS_EMPTY;
}

TEST_CASE("VAMS predefined macros can't be changed") {
    // `undef is allowed but has no effect [10.4].
    auto result = preprocessText(withKeywords("VAMS-2023", R"(
`undef __VAMS_ENABLE__
`ifdef __VAMS_ENABLE__ still `endif
)"));
    CHECK(result == "still");
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::UndefineVamsMacro);

    preprocessText(withKeywords("VAMS-2023", "`define __VAMS_ENABLE__ 2\n"));
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::InvalidMacroName);

    // Other names in the reserved prefix are rejected too...
    preprocessText(withKeywords("VAMS-2023", "`define __VAMS_MINE__ 2\n"));
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::ReservedVamsMacroName);

    // ...but only in AMS source text.
    CHECK(preprocessText("`define __VAMS_MINE__ 2\n`__VAMS_MINE__") == "2");
    CHECK_DIAGNOSTICS_EMPTY;
}

TEST_CASE("VAMS default_discipline directive") {
    auto tokens = lexAll(withKeywords("VAMS-2023", R"(
`default_discipline electrical
`default_discipline \logic reg
`default_discipline
x
)"));
    CHECK_DIAGNOSTICS_EMPTY;
    REQUIRE(tokens.size() == 1);

    SmallVector<const DefaultDisciplineDirectiveSyntax*> directives;
    for (auto& trivia : tokens[0].trivia()) {
        if (auto syntax = trivia.syntax();
            syntax && syntax->kind == SyntaxKind::DefaultDisciplineDirective)
            directives.push_back(&syntax->as<DefaultDisciplineDirectiveSyntax>());
    }

    REQUIRE(directives.size() == 3);
    CHECK(directives[0]->discipline.valueText() == "electrical");
    CHECK(!directives[0]->qualifier);
    CHECK(directives[1]->discipline.valueText() == "logic");
    CHECK(directives[1]->qualifier.kind == TokenKind::RegKeyword);
    CHECK(!directives[2]->discipline);
    CHECK(!directives[2]->qualifier);

    CHECK(LexerFacts::getDirectiveText(SyntaxKind::DefaultDisciplineDirective) ==
          "`default_discipline");

    // Not a directive outside of AMS source text.
    lexAll("`default_discipline electrical\n");
    REQUIRE(!diagnostics.empty());
    CHECK(diagnostics[0].code == diag::UnknownDirective);
}

TEST_CASE("VAMS default_transition directive") {
    auto tokens = lexAll(withKeywords("VAMS-2023", R"(
`define TR 2n
`default_transition 1.5n
`default_transition `TR * 2
x
)"));
    CHECK_DIAGNOSTICS_EMPTY;
    REQUIRE(tokens.size() == 1);

    SmallVector<const DefaultTransitionDirectiveSyntax*> directives;
    for (auto& trivia : tokens[0].trivia()) {
        if (auto syntax = trivia.syntax();
            syntax && syntax->kind == SyntaxKind::DefaultTransitionDirective)
            directives.push_back(&syntax->as<DefaultTransitionDirectiveSyntax>());
    }

    REQUIRE(directives.size() == 2);
    REQUIRE(directives[0]->transitionTime.size() == 1);
    CHECK(directives[0]->transitionTime[0].realValue() == 1.5e-9);
    REQUIRE(directives[1]->transitionTime.size() == 3);
    CHECK(directives[1]->transitionTime[0].realValue() == 2e-9);
    CHECK(directives[1]->transitionTime[1].kind == TokenKind::Star);

    lexAll(withKeywords("VAMS-2023", "`default_transition\nx"));
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::ExpectedExpression);

    // Only allowed outside of module definitions [10.3].
    auto tree = SyntaxTree::fromText(
        withKeywords("VAMS-2023", "module m;\n`default_transition 1n\nendmodule\n"));
    REQUIRE(tree->diagnostics().size() == 1);
    CHECK(tree->diagnostics()[0].code == diag::DirectiveInsideDesignElement);
}

TEST_CASE("VAMS directives with a space after the grave") {
    // --allow-directive-space applies to the Verilog-AMS directives too.
    LexerOptions lexerOptions;
    lexerOptions.allowDirectiveSpace = true;
    Bag options;
    options.set(lexerOptions);

    auto tokens = lexAll(withKeywords("VAMS-2023", R"(
` default_discipline electrical
`  default_transition 1
x
)"),
                         options);
    CHECK_DIAGNOSTICS_EMPTY;
    REQUIRE(tokens.size() == 1);

    SmallVector<SyntaxKind> kinds;
    for (auto& trivia : tokens[0].trivia()) {
        if (auto syntax = trivia.syntax())
            kinds.push_back(syntax->kind);
    }
    CHECK(std::ranges::count(kinds, SyntaxKind::DefaultDisciplineDirective) == 1);
    CHECK(std::ranges::count(kinds, SyntaxKind::DefaultTransitionDirective) == 1);
}

TEST_CASE("VAMS standard attribute names") {
    // 'units' is reserved in AMS but is also a standard attribute name [2.9.2].
    // Compact models put it first, as in the CMC parameter macros below.
    auto tree = SyntaxTree::fromText(withKeywords("VAMS-2023", R"(
`define IPRco(nam, def, uni, lwr, upr, des) (*units=uni, type="instance", ask="yes", desc=des*) parameter real nam=def from[lwr:upr);
module m;
    `IPRco( w, 1.0e-05, "m", 1.0e-9, inf, "design width of channel")
    (* desc="effective resistance", units="Ohms", op="yes" *) parameter real r = 1.0;
endmodule
)"));
    CHECK(report(tree->diagnostics()) == "");

    Compilation compilation;
    compilation.addSyntaxTree(tree);

    auto unitsOf = [&](std::string_view name) {
        auto& param = compilation.getRoot().lookupName<ParameterSymbol>(name);
        for (auto attr : compilation.getAttributes(param)) {
            if (attr->name == "units")
                return attr->getValue().convertToStr().str();
        }
        return std::string();
    };
    CHECK(unitsOf("m.w") == "m");
    CHECK(unitsOf("m.r") == "Ohms");
}

TEST_CASE("VAMS files are mapped to the AMS keyword set by default") {
    // Scale factors only lex correctly under the AMS keyword set.
    TempFile header("real hr = 2u;\n", ".include");
    TempFile ams(fmt::format("module ams_top;\n`include \"{}\"\n    real r = 1.5k;\nendmodule\n",
                             header.path.generic_string()),
                 ".vams");
    TempFile va("module va_top; real r = 3n; endmodule\n", ".va");
    TempFile sv(fmt::format("`include \"{}\"\nmodule sv_top; logic sin; endmodule\n",
                            ams.path.generic_string()),
                ".sv");

    auto guard = OS::captureOutput();
    Driver driver;
    driver.addStandardArgs();

    auto args = fmt::format("testfoo \"{}\" \"{}\" \"{}\"", ams.path.generic_string(),
                            va.path.generic_string(), sv.path.generic_string());
    REQUIRE(driver.parseCommandLine(args));
    REQUIRE(driver.processOptions());
    REQUIRE(driver.parseAllSources());

    // The .include file inherits the AMS keywords of the file that includes it,
    // and the .sv file returns to SystemVerilog keywords ('sin') after including
    // AMS text.
    CHECK(driver.reportParseDiags());
}

TEST_CASE("VAMS files default to the LRM 2.x keyword set") {
    // Existing models define names that VAMS-2023 later reserved, such as their
    // own expm1 function, so files are parsed with VAMS-2.3 keywords unless a
    // newer set is requested explicitly.
    TempFile model(R"(
module m;
    analog function real expm1;
        input x; real x;
        expm1 = exp(x) - 1.0;
    endfunction
endmodule
)",
                   ".va");

    auto parse = [&](std::string extraArgs) {
        auto guard = OS::captureOutput();
        Driver driver;
        driver.addStandardArgs();
        auto args = fmt::format("testfoo \"{}\" {}", model.path.generic_string(), extraArgs);
        REQUIRE(driver.parseCommandLine(args));
        REQUIRE(driver.processOptions());
        REQUIRE(driver.parseAllSources());
        return driver.reportParseDiags();
    };

    CHECK(parse(""));
    CHECK(!parse("--map-keyword-version \"VAMS-2023+.../*.va\""));
}

TEST_CASE("VAMS line continuations outside macros") {
    // Accepted in AMS text with a pedantic warning; still an error otherwise.
    auto text = "module m;\n    wire a, \\\n        b;\nendmodule\n";

    lexAll(withKeywords("VAMS-2023", text));
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::NonstandardLineContinuation);
    CHECK(!diagnostics[0].isError());

    lexAll(text);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0].code == diag::MacroOpsOutsideDefinition);
}

TEST_CASE("VAMS default mapping yields to explicit mappings") {
    TempFile ams("module ams_top; real r = 1.5k; endmodule\n", ".vams");

    auto guard = OS::captureOutput();
    Driver driver;
    driver.addStandardArgs();

    auto args = fmt::format("testfoo \"{}\" --map-keyword-version \"1364-2005+.../*.vams\"",
                            ams.path.generic_string());
    REQUIRE(driver.parseCommandLine(args));
    REQUIRE(driver.processOptions());
    REQUIRE(driver.parseAllSources());
    CHECK(!driver.reportParseDiags());
}
