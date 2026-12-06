//------------------------------------------------------------------------------
//! @file LexerFacts.h
//! @brief Random lexer-related utility functions
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <optional>
#include <span>

#include "slang/util/FlatMap.h"
#include "slang/util/LanguageVersion.h"

namespace slang::syntax {
enum class SyntaxKind;
}

namespace slang::parsing {

enum class TokenKind : uint16_t;

/// Different restricted sets of keywords that can be set using the
/// begin_keywords directive.
enum class SLANG_EXPORT KeywordVersion : uint8_t {
    // Note: The values of the enum correspond to indexes to
    // allKeywords[] in LexerFacts.cpp
    v1364_1995 = 0,
    v1364_2001_noconfig = 1,
    v1364_2001 = 2,
    v1364_2005 = 3,
    v1800_2005 = 4,
    v1800_2009 = 5,
    v1800_2012 = 6,
    v1800_2017 = 7,
    v1800_2023 = 8,
    vams_2_3 = 9,
    vams_2023 = 10
};

class SLANG_EXPORT LexerFacts {
public:
    static TokenKind getSystemKeywordKind(std::string_view text);
    static std::string_view getTokenKindText(TokenKind kind);
    static KeywordVersion getDefaultKeywordVersion(LanguageVersion languageVersion);
    static std::optional<KeywordVersion> getKeywordVersion(std::string_view text);
    static const flat_hash_map<std::string_view, TokenKind>* getKeywordTable(
        KeywordVersion version);

    static syntax::SyntaxKind getDirectiveKind(std::string_view directive, bool enableLegacyProtect,
                                               bool enableVams = false);
    static std::string_view getDirectiveText(syntax::SyntaxKind kind);

    /// Gets the name of a directive from its raw token text, stripping off
    /// the leading grave character and any whitespace that follows it.
    static std::string_view getDirectiveName(std::string_view rawText);

    /// This checks all keywords, regardless of the current keyword table. Should
    /// only be used when it is ok to get a false positive for a keyword that may
    /// not currently be in the keyword table (such as handling macro arguments).
    static bool isKeyword(TokenKind kind);

    /// Returns true if the given keyword version is one of the Verilog-AMS
    /// keyword sets, which also enables Verilog-AMS lexical extensions.
    static bool isVamsKeywordVersion(KeywordVersion version);

    /// Returns whether the name denotes an implicit Verilog-AMS module parameter [6.3.6].
    static bool isVamsSystemParameter(std::string_view name);

    /// Returns the names of the implicit Verilog-AMS module parameters [6.3.6].
    static std::span<const std::string_view> getVamsSystemParameterNames();

private:
    LexerFacts() = default;
};

} // namespace slang::parsing
