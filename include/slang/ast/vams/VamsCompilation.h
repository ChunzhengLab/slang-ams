//------------------------------------------------------------------------------
//! @file VamsCompilation.h
//! @brief Verilog-AMS state that belongs to a whole compilation
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "slang/ast/vams/VamsResolution.h"
#include "slang/syntax/SyntaxFwd.h"
#include "slang/util/FlatMap.h"
#include "slang/util/SmallVector.h"

namespace slang::ast {

class Compilation;
class CompilationUnitSymbol;
class DisciplineSymbol;
class InstanceBodySymbol;
class InstanceSymbol;
class NatureSymbol;
class ParamsetSymbol;
class RootSymbol;
class Symbol;
class VariableSymbol;

} // namespace slang::ast

namespace slang::ast::vams {

class WrealConnections;
struct SystemParameterAssignments;

/// The Verilog-AMS declarations and analyses that span a whole compilation
/// rather than one scope. The compilation owns one; see Compilation::getVamsState.
class SLANG_EXPORT CompilationState {
public:
    CompilationState();
    ~CompilationState();

    /// The nature or discipline with the given name. Like definitions, they have
    /// global scope [3.13.1]. Returns nullptr if there is none.
    const Symbol* findGlobal(std::string_view name) const;

    /// Registers a nature or discipline declared in a compilation unit. Returns the
    /// one registered earlier with the same name, if any, in which case the new one
    /// is not registered. Reports base natures that reuse an access function [3.13.2].
    const Symbol* addGlobal(const Symbol& symbol);

    /// True once any nature or discipline has been registered.
    bool hasGlobals() const { return !globals.empty(); }

    /// The base nature that declares the given access function [3.13.2].
    const NatureSymbol* findAccessNature(std::string_view name) const;

    /// The paramsets declared with the given name, in declaration order [6.4].
    std::span<const ParamsetSymbol* const> getParamsets(std::string_view name) const;

    void addParamset(const ParamsetSymbol& paramset);

    /// True once any paramset has been declared.
    bool hasParamsets() const { return !paramsets.empty(); }

    SystemParameterAssignments* findSystemParameterAssignments(
        const InstanceBodySymbol& body) const;
    void addSystemParameterAssignments(const InstanceBodySymbol& body,
                                       SystemParameterAssignments& assignments);

    /// The discipline that a separate discipline declaration gives a variable,
    /// such as `reg r; ddiscrete r;` [3.6], or nullptr if none did.
    const DisciplineSymbol* getDiscipline(const VariableSymbol& variable) const;

    void setDiscipline(const VariableSymbol& variable, const DisciplineSymbol& discipline);

    /// The discipline resolution of the elaborated design [7.4], computed on first use.
    const DisciplineResolution& getResolution(Compilation& compilation);

    /// The discipline resolution if it has been computed, which elaboration does
    /// for any design with disciplines; nullptr otherwise.
    const DisciplineResolution* getResolutionIfComputed() const { return resolution.get(); }

    /// Chooses the discipline resolution algorithm, which the LRM leaves to the tool
    /// [7.4.4]. It takes effect only before the resolution is first computed.
    void setResolutionMode(ResolutionMode mode) { resolutionMode = mode; }

    /// Records that an input text declares a design element in Verilog-AMS source.
    void noteVamsSource() { anyVamsSource = true; }

    /// True if the design has any Verilog-AMS source; its system functions, such
    /// as $abstime, exist only then, also in digital code [9.1].
    bool hasVamsSource() const { return anyVamsSource; }

    /// Records a module, interface, or program that was parsed as Verilog-AMS.
    /// A file can mix them with SystemVerilog ones through `begin_keywords.
    void noteVamsElement(const syntax::ModuleDeclarationSyntax& syntax) {
        vamsElements.insert(&syntax);
    }

    /// Whether the given module, interface, or program was parsed as Verilog-AMS.
    bool isVamsElement(const syntax::ModuleDeclarationSyntax& syntax) const {
        return vamsElements.contains(&syntax);
    }

    /// Records that an input text declares at least one wreal net or port.
    void noteWrealNets() { anyWrealNets = true; }

    /// True if elaboration needs to collapse real net segments before driver analysis.
    bool hasWrealNets() const { return anyWrealNets; }

    struct VariableUse {
        const Scope* scope;
        SourceRange range;
    };
    struct VariableDomains {
        std::optional<VariableUse> analogAssignment;
        std::optional<VariableUse> digitalAssignment;
        std::vector<VariableUse> hierarchicalUses;
    };
    flat_hash_map<const VariableSymbol*, VariableDomains> variableDomains;

    /// Builds the real net connections and returns cached instances to revisit [3.7].
    std::vector<const InstanceSymbol*> resolveWrealConnections(const RootSymbol& root);

    /// Gets the real net connections after elaboration.
    const WrealConnections* getWrealConnections() const { return wrealConnections.get(); }

private:
    flat_hash_map<std::string_view, const Symbol*> globals;
    flat_hash_map<std::string_view, const NatureSymbol*> accessNatures;
    flat_hash_map<std::string_view, SmallVector<const ParamsetSymbol*>> paramsets;
    flat_hash_map<const InstanceBodySymbol*, SystemParameterAssignments*>
        systemParameterAssignments;
    flat_hash_map<const VariableSymbol*, const DisciplineSymbol*> variableDisciplines;
    std::unique_ptr<DisciplineResolution> resolution;
    ResolutionMode resolutionMode = ResolutionMode::Basic;
    std::unique_ptr<WrealConnections> wrealConnections;
    bool anyWrealNets = false;
    bool anyVamsSource = false;
    flat_hash_set<const syntax::ModuleDeclarationSyntax*> vamsElements;
};

/// True if the compilation has any Verilog-AMS source; see CompilationState::hasVamsSource.
SLANG_EXPORT bool hasVamsSource(const Compilation& compilation);

} // namespace slang::ast::vams
