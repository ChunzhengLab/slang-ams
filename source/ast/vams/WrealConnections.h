//------------------------------------------------------------------------------
// WrealConnections.h
// Collapsed real nets across module ports [Verilog-AMS 3.7]
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <vector>

#include "slang/util/FlatMap.h"
#include "slang/util/SmallVector.h"

namespace slang::ast {
class InstanceBodySymbol;
class InstanceSymbol;
class NetSymbol;
class PortSymbol;
class RootSymbol;

namespace vams {

class WrealConnections {
public:
    explicit WrealConnections(const RootSymbol& root);

    using Bounds = std::pair<uint64_t, uint64_t>;
    struct Alias {
        const PortSymbol* port;
        const NetSymbol* other;
        Bounds source;
        Bounds destination;
    };

    // A port can join a selected portion of a net to another segment.
    flat_hash_map<const NetSymbol*, SmallVector<Alias, 2>> adjacent;
    flat_hash_map<const NetSymbol*, SmallVector<Bounds, 2>> realRanges;
    std::vector<std::vector<const NetSymbol*>> groups;
    flat_hash_set<const PortSymbol*> ports;
    flat_hash_set<const NetSymbol*> nets;
    flat_hash_set<const InstanceBodySymbol*> uniqueBodies;
    std::vector<const InstanceSymbol*> cachedInstances;
};

} // namespace vams
} // namespace slang::ast
