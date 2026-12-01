//------------------------------------------------------------------------------
//! @file ParamsetSymbol.h
//! @brief Verilog-AMS paramset declarations and their instance bindings
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "slang/ast/Scope.h"
#include "slang/ast/Symbol.h"

namespace slang::syntax {
struct ParamSetAssignmentSyntax;
}

namespace slang::ast {

class ASTSerializer;
class Expression;
class InstanceBodySymbol;
class Statement;
class ValueSymbol;

/// A Verilog-AMS paramset declaration or the parameter scope selected for an instance [6.4].
class SLANG_EXPORT ParamsetSymbol final : public Symbol, public Scope {
public:
    struct Output {
        const ValueSymbol* variable;
        const Expression* assignment = nullptr;
    };

    ParamsetSymbol(Compilation& compilation, std::string_view name, SourceLocation location,
                   const ParamsetSymbol* declaration);

    /// Null for a declaration; the source declaration for an instantiated paramset.
    const ParamsetSymbol* const declaration;

    /// The next paramset, if the declaration refers to another paramset.
    ParamsetSymbol* associatedParamset = nullptr;

    /// The elaborated module whose parameters and outputs this paramset configures.
    const InstanceBodySymbol* module = nullptr;

    /// The body of variable assignments bound for this paramset instance [6.4.1].
    const Statement* body = nullptr;

    /// The module assignments executed by the statically selected branches [6.4.1].
    std::span<const syntax::ParamSetAssignmentSyntax* const> selectedAssignments;

    /// Effective output variables and any constant assignments to them [6.4.3].
    std::span<const Output> outputs;

    /// Module system parameter assignments made by this paramset instance [6.4].
    std::span<const std::pair<std::string_view, const Expression*>> systemParameters;

    void serializeTo(ASTSerializer& serializer) const;
    static bool isKind(SymbolKind kind) { return kind == SymbolKind::Paramset; }
};

} // namespace slang::ast
