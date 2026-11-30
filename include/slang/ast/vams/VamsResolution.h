//------------------------------------------------------------------------------
//! @file VamsResolution.h
//! @brief Verilog-AMS discipline resolution across the elaborated hierarchy
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <string>
#include <vector>

#include "slang/ast/vams/VamsSymbols.h"
#include "slang/util/FlatMap.h"

namespace slang::ast {

class Compilation;
class PortSymbol;
class ValueSymbol;

} // namespace slang::ast

namespace slang::ast::vams {

// clang-format off
#define DISCIPLINE_SOURCE(x) x(Declared) x(Resolved) x(Default) x(Unknown)
SLANG_ENUM(DisciplineSource, DISCIPLINE_SOURCE)
#undef DISCIPLINE_SOURCE
// clang-format on

/// A net at one place in the elaborated hierarchy, or a variable on the inside of
/// a port [7.2.3]. Instances of a module share its symbols, but each instance has
/// its own segments, which can resolve to different disciplines.
struct SLANG_EXPORT NetSegment {
    /// The hierarchical path of the segment, such as `top.u1.n`.
    std::string path;

    /// The net or variable.
    not_null<const ValueSymbol*> symbol;

    /// The discipline, or nullptr if it is unknown [F.2.1].
    const DisciplineSymbol* discipline = nullptr;

    DisciplineDomain domain = DisciplineDomain::Discrete;
    DisciplineSource source = DisciplineSource::Unknown;
};

/// A port whose two connections lie in different domains: the place where a
/// connect module goes [7.8]. Segments are indices into the resolution's segments.
struct SLANG_EXPORT ConnectInsertion {
    /// The hierarchical path of the instance whose port this is.
    std::string instancePath;

    not_null<const PortSymbol*> port;

    /// The segment outside the instance (the upper connection) and inside it (the
    /// lower connection).
    size_t upper;
    size_t lower;

    /// The connect statement that selects the connect module for this port
    /// [7.8.1], or nullptr if no connect rule fits.
    const ConnectInsertionRule* rule = nullptr;
};

/// The disciplines of the segments of every signal that reaches the continuous
/// domain, resolved by the default algorithm of Annex F.2.1, and the ports where
/// those signals cross between domains. Purely discrete signals are left out.
class SLANG_EXPORT DisciplineResolution {
public:
    std::span<const NetSegment> getSegments() const { return segments; }

    /// Finds the segment with the given hierarchical path, if it was resolved.
    const NetSegment* findSegment(std::string_view path) const;

    std::span<const ConnectInsertion> getInsertions() const { return insertions; }

    /// Resolves the elaborated design, reporting errors through its scopes.
    explicit DisciplineResolution(Compilation& compilation);

private:
    std::vector<NetSegment> segments;
    std::vector<ConnectInsertion> insertions;
    flat_hash_map<std::string_view, size_t> pathIndex;
};

} // namespace slang::ast::vams
