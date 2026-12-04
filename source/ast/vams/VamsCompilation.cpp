//------------------------------------------------------------------------------
// VamsCompilation.cpp
// Verilog-AMS state that belongs to a whole compilation
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/ast/vams/VamsCompilation.h"

#include "WrealConnections.h"

#include "slang/ast/Compilation.h"
#include "slang/ast/Scope.h"
#include "slang/ast/vams/ParamsetSymbol.h"
#include "slang/ast/vams/VamsResolution.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast {

vams::CompilationState& Compilation::getVamsState() const {
    if (!vamsState)
        vamsState = std::make_unique<vams::CompilationState>();
    return *vamsState;
}

namespace vams {

CompilationState::CompilationState() = default;
CompilationState::~CompilationState() = default;

const Symbol* CompilationState::findGlobal(std::string_view name) const {
    auto it = globals.find(name);
    return it == globals.end() ? nullptr : it->second;
}

const Symbol* CompilationState::addGlobal(const Symbol& symbol) {
    if (symbol.name.empty())
        return nullptr;

    auto [it, inserted] = globals.emplace(symbol.name, &symbol);
    if (!inserted)
        return it->second;

    // The access function of each base nature is unique [3.13.2].
    if (auto nature = symbol.as_if<NatureSymbol>();
        nature && !symbol.getSyntax()->as<syntax::NatureDeclarationSyntax>().parent) {
        auto name = nature->getAccessFunctionName();
        if (!name.empty()) {
            auto [access, unique] = accessNatures.emplace(name, nature);
            if (!unique) {
                auto& diag =
                    symbol.getParentScope()->addDiag(diag::DuplicateNatureAccess, symbol.location)
                    << name;
                diag.addNote(diag::NotePreviousDefinition, access->second->location);
            }
        }
    }
    return nullptr;
}

const NatureSymbol* CompilationState::findAccessNature(std::string_view name) const {
    auto it = accessNatures.find(name);
    return it == accessNatures.end() ? nullptr : it->second;
}

std::span<const ParamsetSymbol* const> CompilationState::getParamsets(std::string_view name) const {
    auto it = paramsets.find(name);
    if (it == paramsets.end())
        return {};
    return it->second;
}

void CompilationState::addParamset(const ParamsetSymbol& paramset) {
    paramsets[paramset.name].push_back(&paramset);
}

SystemParameterAssignments* CompilationState::findSystemParameterAssignments(
    const InstanceBodySymbol& body) const {
    auto it = systemParameterAssignments.find(&body);
    return it == systemParameterAssignments.end() ? nullptr : it->second;
}

void CompilationState::addSystemParameterAssignments(const InstanceBodySymbol& body,
                                                     SystemParameterAssignments& assignments) {
    systemParameterAssignments.emplace(&body, &assignments);
}

const DisciplineSymbol* CompilationState::getDiscipline(const VariableSymbol& variable) const {
    auto it = variableDisciplines.find(&variable);
    return it == variableDisciplines.end() ? nullptr : it->second;
}

void CompilationState::setDiscipline(const VariableSymbol& variable,
                                     const DisciplineSymbol& discipline) {
    variableDisciplines[&variable] = &discipline;
}

const DisciplineResolution& CompilationState::getResolution(Compilation& compilation) {
    if (!resolution) {
        auto mode = compilation.getOptions().amsDetailedResolution ? ResolutionMode::Detailed
                                                                   : resolutionMode;
        resolution = std::make_unique<DisciplineResolution>(compilation, mode);
    }
    return *resolution;
}

std::vector<const InstanceSymbol*> CompilationState::resolveWrealConnections(
    const RootSymbol& root) {
    if (!anyWrealNets)
        return {};
    wrealConnections = std::make_unique<WrealConnections>(root);
    return std::move(wrealConnections->cachedInstances);
}

bool hasVamsSource(const Compilation& compilation) {
    auto state = compilation.getVamsStateIfPresent();
    return state && state->hasVamsSource();
}

} // namespace vams

} // namespace slang::ast
