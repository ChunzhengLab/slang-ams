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
