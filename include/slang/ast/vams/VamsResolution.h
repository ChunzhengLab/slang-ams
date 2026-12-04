//------------------------------------------------------------------------------
//! @file VamsResolution.h
//! @brief Verilog-AMS discipline resolution across the elaborated hierarchy
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <string>
#include <vector>

#include "slang/ast/vams/VamsSymbols.h"
#include "slang/numeric/ConstantValue.h"
#include "slang/util/FlatMap.h"

namespace slang::ast {

class Compilation;
class PortSymbol;
class ValueSymbol;

} // namespace slang::ast

namespace slang {

class JsonWriter;

} // namespace slang

namespace slang::ast::vams {

// clang-format off
#define DISCIPLINE_SOURCE(x) x(Declared) x(Resolved) x(Default) x(Unknown)
SLANG_ENUM(DisciplineSource, DISCIPLINE_SOURCE)
#undef DISCIPLINE_SOURCE

#define RESOLUTION_MODE(x) x(Basic) x(Detailed)
SLANG_ENUM(ResolutionMode, RESOLUTION_MODE)
#undef RESOLUTION_MODE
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

    /// The initial value of the potential that a discipline declaration gives the
    /// net, a nodeset for the analog solver [3.6.3.2]: a real, or for a bus an
    /// unpacked array whose bad elements give no value. Empty if none.
    ConstantValue nodeset;

    /// The path of the instance whose declaration gives the nodeset, and whether
    /// that is a hierarchical declaration such as `electrical top.m.n = 1;`, which
    /// wins over the net's own [3.6.3.2].
    std::string nodesetFrom;
    bool hierarchicalNodeset = false;

    /// Whether some segment that ports connect this one to, directly or through
    /// others, is continuous; that is, whether the signal is a mixed one rather
    /// than purely discrete.
    bool continuousSignal = false;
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

    /// Under --compat synopsys-ams, whether the simulator bridges the port with
    /// its own connect module or interface element rather than a rule of the
    /// design: when the design has no connect rules, or when a real-valued or
    /// nettype signal meets a continuous one.
    bool simulatorDefault = false;
};

/// The disciplines of the segments of every signal that reaches the continuous
/// domain, and the ports where those signals cross between domains. Purely
/// discrete signals are left out. The basic algorithm [7.4.4.1, F.2.1] meets the
/// domains as high in the hierarchy as it can; the detailed one [7.4.4.2, F.2.2]
/// carries continuous disciplines back down to digital code, so that connect
/// modules go lower.
class SLANG_EXPORT DisciplineResolution {
public:
    std::span<const NetSegment> getSegments() const { return segments; }

    /// Finds the segment with the given hierarchical path, if it was resolved.
    const NetSegment* findSegment(std::string_view path) const;

    std::span<const ConnectInsertion> getInsertions() const { return insertions; }

    ResolutionMode getMode() const { return mode; }

    /// Whether some segment of the given net or variable, at any place in the
    /// hierarchy, is in the continuous domain.
    bool isContinuousAnywhere(const Symbol& symbol) const {
        return continuousSymbols.contains(&symbol);
    }

    /// Resolves the elaborated design, reporting errors through its scopes.
    explicit DisciplineResolution(Compilation& compilation,
                                  ResolutionMode mode = ResolutionMode::Basic);

private:
    std::vector<NetSegment> segments;
    std::vector<ConnectInsertion> insertions;
    flat_hash_map<std::string_view, size_t> pathIndex;
    flat_hash_set<const Symbol*> continuousSymbols;
    ResolutionMode mode;
};

/// Writes the discipline resolution of a Verilog-AMS design as a JSON object:
/// the mode, the segments with their disciplines and nodesets, and the ports
/// where connect modules go, each named by hierarchical path.
SLANG_EXPORT void serializeResolution(Compilation& compilation, JsonWriter& writer);

} // namespace slang::ast::vams
