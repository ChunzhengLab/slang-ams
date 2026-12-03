//------------------------------------------------------------------------------
// Preprocessor_vams.cpp
// Verilog-AMS compiler directives and predefined macros
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/diagnostics/GeneralDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::parsing {

using namespace syntax;
using LF = LexerFacts;

void Preprocessor::syncVamsMacros(KeywordVersion version) {
    // Verilog-AMS requires these to be defined while parsing AMS source text [10.5].
    const bool wantDefined = LF::isVamsKeywordVersion(version);
    if (wantDefined == vamsMacrosDefined)
        return;

    vamsMacrosDefined = wantDefined;
    for (auto name : {"__VAMS_ENABLE__"sv, "__VAMS_COMPACT_MODELING__"sv}) {
        auto it = macros.find(name);
        if (wantDefined) {
            if (it == macros.end())
                createBuiltInMacro(name, 1);
        }
        else if (it != macros.end() && it->second.builtIn) {
            macros.erase(it);
        }
    }
}

void Preprocessor::defineSynopsysAmsMacros() {
    // VCS User Guide (Predefined Macros; Ch. 33 Real Number Modeling):
    // VCS predefines `VCS`, `wrealXState`, and `wrealZState`.
    // Define as ordinary macros (builtIn = false) only when not already set by -D,
    // so command-line -D/-U and source `undef work normally.
    if (!macros.contains("VCS"sv))
        createBuiltInMacro("VCS"sv, 1, "1"sv, /* builtIn */ false);

    auto defineRealSentinel = [&](std::string_view name, std::string_view literalText,
                                  double magnitude) {
        if (macros.contains(name))
            return;

        const auto NL = SourceLocation::NoLocation;
        Token directive(alloc, TokenKind::Directive, {}, "`define"sv, NL,
                        SyntaxKind::DefineDirective);
        Token nameTok(alloc, TokenKind::Identifier, {}, name, NL);

        SmallVector<Token> body;
        body.push_back(Token(alloc, TokenKind::OpenParenthesis, {}, "("sv, NL));
        body.push_back(Token(alloc, TokenKind::Minus, {}, "-"sv, NL));
        body.push_back(Token(alloc, TokenKind::RealLiteral, {}, literalText, NL, magnitude,
                             /* outOfRange */ false, std::nullopt));
        body.push_back(Token(alloc, TokenKind::CloseParenthesis, {}, ")"sv, NL));

        MacroDef def;
        def.syntax = alloc.emplace<DefineDirectiveSyntax>(directive, nameTok, nullptr,
                                                          syntax::TokenList(alloc, body));
        def.builtIn = false;
        macros[name] = def;
    };

    // Match the sentinel values used by snps_msv_nettype_pkg::realX and realZ.
    defineRealSentinel("wrealXState"sv, "1.0e308"sv, 1.0e308);
    defineRealSentinel("wrealZState"sv, "1.0e307"sv, 1.0e307);
}

Trivia Preprocessor::handleDefaultDisciplineDirective(Token directive) {
    // `default_discipline [discipline_identifier [qualifier]] [10.2]
    Token discipline, qualifier;
    if (peekSameLine() && peek().kind == TokenKind::Identifier) {
        discipline = consume();
        if (peekSameLine()) {
            switch (peek().kind) {
                case TokenKind::IntegerKeyword:
                case TokenKind::RealKeyword:
                case TokenKind::RegKeyword:
                case TokenKind::WRealKeyword:
                case TokenKind::WireKeyword:
                case TokenKind::TriKeyword:
                case TokenKind::WAndKeyword:
                case TokenKind::TriAndKeyword:
                case TokenKind::WOrKeyword:
                case TokenKind::TriOrKeyword:
                case TokenKind::TriRegKeyword:
                case TokenKind::Tri0Keyword:
                case TokenKind::Tri1Keyword:
                case TokenKind::Supply0Keyword:
                case TokenKind::Supply1Keyword:
                    qualifier = consume();
                    break;
                default:
                    break;
            }
        }
    }

    auto result = alloc.emplace<DefaultDisciplineDirectiveSyntax>(directive, discipline, qualifier);
    return Trivia(TriviaKind::Directive, result);
}

Trivia Preprocessor::handleDefaultTransitionDirective(Token directive) {
    // `default_transition transition_time [10.3]; the time is a constant
    // expression, so keep the rest of the line for later evaluation.
    checkOutsideDesignElement(directive);

    SmallVector<Token> tokens;
    while (peekSameLine() && peek().kind != TokenKind::EndOfFile)
        tokens.push_back(consume());

    if (tokens.empty())
        addDiag(diag::ExpectedExpression, directive.location() + directive.rawText().length());

    auto result = alloc.emplace<DefaultTransitionDirectiveSyntax>(directive,
                                                                  syntax::TokenList(alloc, tokens));
    return Trivia(TriviaKind::Directive, result);
}

} // namespace slang::parsing
