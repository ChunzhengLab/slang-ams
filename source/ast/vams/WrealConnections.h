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

    // Each group lists the segments of one real net, starting with a wreal declaration.
    std::vector<std::vector<const NetSymbol*>> groups;
    flat_hash_set<const PortSymbol*> ports;
    flat_hash_set<const NetSymbol*> nets;
    flat_hash_set<const InstanceBodySymbol*> uniqueBodies;
    std::vector<const InstanceSymbol*> cachedInstances;
};

} // namespace vams
} // namespace slang::ast
