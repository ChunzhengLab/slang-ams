// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
#pragma once

#include "Test.h"
#include <fmt/format.h>

/// Wraps the given source text so that it is lexed with a Verilog-AMS
/// keyword set (or any other `begin_keywords version).
inline std::string withKeywords(std::string_view version, std::string_view text) {
    return fmt::format("`begin_keywords \"{}\"\n{}\n`end_keywords\n", version, text);
}

/// Parses the given text as a Verilog-AMS 2023 source file. Unlike
/// SyntaxTree::fromText this never guesses: the root is always a compilation unit.
inline std::shared_ptr<SyntaxTree> parseVams(std::string_view text) {
    return SyntaxTree::fromFileInMemory(withKeywords("VAMS-2023", text),
                                        SyntaxTree::getDefaultSourceManager());
}
