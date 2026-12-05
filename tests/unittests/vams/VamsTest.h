// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
#pragma once

#include "Test.h"
#include <fmt/format.h>
#include <type_traits>

#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxVisitor.h"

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

/// The codes of the tree's parse diagnostics, in order.
inline std::vector<DiagCode> diagCodes(SyntaxTree& tree) {
    std::vector<DiagCode> codes;
    for (auto& diag : tree.diagnostics())
        codes.push_back(diag.code);
    return codes;
}

/// Elaborates the tree and returns the codes of all resulting diagnostics.
inline std::vector<DiagCode> compileCodes(const std::shared_ptr<SyntaxTree>& tree) {
    Compilation compilation;
    compilation.addSyntaxTree(tree);
    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics())
        codes.push_back(diag.code);
    return codes;
}

/// The error codes from elaborating the given source, in order.
inline std::vector<DiagCode> errorCodes(std::string_view source) {
    // The sources are small, so a low step limit only makes the cases that
    // run into it fail fast, which matters on slow targets like WASI.
    CompilationOptions options;
    options.maxGenerateSteps = 1024;
    Compilation compilation(Bag{options});
    compilation.addSyntaxTree(parseVams(source));

    std::vector<DiagCode> codes;
    for (auto& diag : compilation.getAllDiagnostics()) {
        if (diag.isError())
            codes.push_back(diag.code);
    }
    return codes;
}

/// A source that breaks one semantic rule, and the errors it must produce.
struct Counterexample {
    std::string_view rule;
    std::string_view source;
    std::vector<DiagCode> expected;
};

/// Checks that each source, appended to the shared declarations, produces
/// exactly its expected errors, so that no rule cascades into others.
inline void checkCounterexamples(
    std::string_view declarations, std::span<const Counterexample> cases,
    function_ref<std::vector<DiagCode>(std::string_view)> getErrors = errorCodes) {
    for (auto& c : cases) {
        INFO(c.rule << ":\n" << c.source);
        CHECK(getErrors(fmt::format("{}\n{}", declarations, c.source)) == c.expected);
    }
}

/// The single top-level member of the tree, which must be a T.
template<typename T>
const T& onlyMember(const SyntaxTree& tree) {
    auto& unit = tree.root().as<CompilationUnitSyntax>();
    REQUIRE(unit.members.size() == 1);
    INFO("member kind: " << toString(unit.members[0]->kind));
    REQUIRE(T::isKind(unit.members[0]->kind));
    return unit.members[0]->as<T>();
}

/// The first module declared at the top level of the tree.
inline const ModuleDeclarationSyntax& firstModule(const SyntaxTree& tree) {
    for (auto member : tree.root().as<CompilationUnitSyntax>().members) {
        if (member->kind == SyntaxKind::ModuleDeclaration)
            return member->as<ModuleDeclarationSyntax>();
    }
    FAIL("no module in tree");
    SLANG_UNREACHABLE;
}

/// The direct members of a module that are of type T.
template<typename T>
std::vector<const T*> membersOfKind(const ModuleDeclarationSyntax& module) {
    std::vector<const T*> results;
    for (auto member : module.members) {
        if (T::isKind(member->kind))
            results.push_back(&member->as<T>());
    }
    return results;
}

/// Every syntax node of type T anywhere in the tree, in source order.
template<typename T>
std::vector<const T*> findAll(const SyntaxTree& tree) {
    std::vector<const T*> results;
    tree.root().visit(makeSyntaxVisitor([&](auto& v, const auto& node) {
        if constexpr (std::is_same_v<std::decay_t<decltype(node)>, T>)
            results.push_back(&node);
        v.visitDefault(node);
    }));
    return results;
}
