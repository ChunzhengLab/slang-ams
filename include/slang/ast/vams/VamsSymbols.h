//------------------------------------------------------------------------------
//! @file VamsSymbols.h
//! @brief Verilog-AMS natures, disciplines and branches
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <array>
#include <optional>

#include "slang/ast/Expression.h"
#include "slang/ast/SemanticFacts.h"
#include "slang/ast/Symbol.h"
#include "slang/syntax/SyntaxFwd.h"
#include "slang/util/Enum.h"

namespace slang {
class ConstantValue;
}

namespace slang::ast {

class ASTSerializer;
class ValueSymbol;
class DefinitionSymbol;
class DisciplineSymbol;
class NetSymbol;
class PortSymbol;

// clang-format off
#define POTENTIAL_OR_FLOW(x) x(Potential) x(Flow)
SLANG_ENUM(PotentialOrFlow, POTENTIAL_OR_FLOW)
#undef POTENTIAL_OR_FLOW

#define DISCIPLINE_DOMAIN(x) x(Discrete) x(Continuous)
SLANG_ENUM(DisciplineDomain, DISCIPLINE_DOMAIN)
#undef DISCIPLINE_DOMAIN
// clang-format on

/// An attribute assignment in a nature [3.6.1.2], or an override of a nature
/// attribute in a discipline [3.6.2.5].
class SLANG_EXPORT NatureAttribute {
public:
    /// The attribute name: abstol, access, ddt_nature, idt_nature, units, or a
    /// user-defined name [3.6.1.3].
    std::string_view name;

    /// The nature or discipline in which the assignment appears.
    not_null<const Symbol*> owner;

    not_null<const syntax::NatureAttributeSyntax*> syntax;

    NatureAttribute(const Symbol& owner, const syntax::NatureAttributeSyntax& syntax);

    /// The constant value assigned to the attribute. The access, ddt_nature and
    /// idt_nature attributes are assigned a name rather than an expression, and
    /// their value is that name as a string.
    const ConstantValue& getValue() const;
    const Type* getValueType() const;

    /// For the access, ddt_nature and idt_nature attributes, the assigned name,
    /// or empty if something other than a name is assigned.
    std::string_view getAssignedName() const;

    /// True for the attributes whose value is a name rather than an expression.
    static bool isAssignedName(std::string_view attributeName);

private:
    mutable const ConstantValue* value = nullptr;
    mutable const Type* valueType = nullptr;
};

/// A nature: a named set of attributes that characterizes the potential or the
/// flow of a net [3.6.1].
class SLANG_EXPORT NatureSymbol final : public Symbol {
public:
    NatureSymbol(std::string_view name, SourceLocation loc);

    /// The attributes assigned in this nature's own declaration, in source order.
    std::span<const NatureAttribute> getOwnAttributes() const { return attributes; }

    /// The nature this one is derived from [3.6.1.1], or nullptr for a base nature.
    /// For a nature derived from `discipline.potential` or `discipline.flow`
    /// [3.6.2.6] this is the nature the discipline binds there.
    const NatureSymbol* getParent() const;

    /// For a nature derived from `discipline.potential` or `discipline.flow`, the
    /// discipline, whose attribute overrides apply on top of the parent's attributes.
    const DisciplineSymbol* getParentDiscipline() const;

    /// The base nature at the root of the derivation chain [3.6.1.1].
    const NatureSymbol& getBaseNature() const;

    /// Finds an attribute by name: one assigned by this nature, or else inherited
    /// along the derivation chain.
    const NatureAttribute* findAttribute(std::string_view name) const;

    /// The name of the access function [3.6.1.2], or empty if none is specified.
    std::string_view getAccessFunctionName() const;

    /// The nature of the time derivative [3.6.1.2]; by default the nature itself.
    const NatureSymbol& getDdtNature() const;

    /// The nature of the time integral [3.6.1.2]; by default the nature itself.
    const NatureSymbol& getIdtNature() const;

    /// Whether the two natures are compatible [3.11.1].
    bool isCompatibleWith(const NatureSymbol& other) const;

    /// Issues the diagnostics for the nature's derivation and attributes.
    void checkAttributes() const;

    void serializeTo(ASTSerializer& serializer) const;

    static NatureSymbol& fromSyntax(const Scope& scope,
                                    const syntax::NatureDeclarationSyntax& syntax);

    static bool isKind(SymbolKind kind) { return kind == SymbolKind::Nature; }

private:
    enum class ParentState : uint8_t { Unresolved, Resolving, Resolved };

    void resolveParent() const;
    const NatureAttribute* findInheritedAttribute(std::string_view name) const;
    void checkDerivedNature(const NatureAttribute& attribute) const;

    std::span<const NatureAttribute> attributes;

    mutable const NatureSymbol* parent = nullptr;
    mutable const DisciplineSymbol* parentDiscipline = nullptr;
    mutable PotentialOrFlow parentBinding = PotentialOrFlow::Potential;
    mutable ParentState parentState = ParentState::Unresolved;
};

/// A discipline: the natures bound to the potential and flow of its nets, and
/// their domain [3.6.2].
class SLANG_EXPORT DisciplineSymbol final : public Symbol {
public:
    DisciplineSymbol(std::string_view name, SourceLocation loc);

    /// The nature bound to the potential or the flow [3.6.2.1], or nullptr if none is.
    const NatureSymbol* getNature(PotentialOrFlow which) const;

    /// The attribute overrides this discipline applies to the nature bound to the
    /// potential or the flow [3.6.2.5], in source order.
    std::span<const NatureAttribute> getOverrides(PotentialOrFlow which) const {
        return bindings[size_t(which)].overrides;
    }

    /// Finds an attribute of the nature bound to the potential or the flow, as
    /// overridden by this discipline [3.6.2.5].
    const NatureAttribute* findAttribute(PotentialOrFlow which, std::string_view name) const;

    /// The domain [3.6.2.2]. Without a domain binding a discipline is continuous if
    /// it binds a nature, and domainless otherwise [3.6.2.3].
    std::optional<DisciplineDomain> getDomain() const;

    /// Whether nets of the two disciplines are compatible [3.11.1].
    bool isCompatibleWith(const DisciplineSymbol& other) const;

    /// Issues the diagnostics for the discipline's bindings and overrides.
    void checkBindings() const;

    void serializeTo(ASTSerializer& serializer) const;

    static DisciplineSymbol& fromSyntax(const Scope& scope,
                                        const syntax::DisciplineDeclarationSyntax& syntax);

    static bool isKind(SymbolKind kind) { return kind == SymbolKind::Discipline; }

private:
    struct Binding {
        const syntax::NatureBindingSyntax* syntax = nullptr;
        std::span<const NatureAttribute> overrides;
        mutable const NatureSymbol* nature = nullptr;
        mutable bool resolved = false;
    };

    std::array<Binding, 2> bindings;
    const syntax::DisciplineDomainBindingSyntax* domainSyntax = nullptr;
};

/// A named branch [3.12]: a path between two nets, or between a net and ground,
/// or across a port of the enclosing module [3.12.1].
class SLANG_EXPORT BranchSymbol final : public Symbol {
public:
    BranchSymbol(std::string_view name, SourceLocation loc);

    /// References to the nets the branch connects: one or two of them; with one,
    /// the branch goes to ground. Empty for a port branch.
    std::span<const Expression* const> getTerminals() const;

    /// The port of a port branch [3.12.1], or nullptr for any other branch.
    const PortSymbol* getPort() const;

    /// The index range of a vector branch, or no range for a scalar branch.
    std::optional<ConstantRange> getRange() const;

    /// The nature of the branch's potential or flow, derived from the disciplines
    /// of its terminals [3.12], or nullptr if the branch has no such quantity.
    const NatureSymbol* getNature(PotentialOrFlow which) const;

    void serializeTo(ASTSerializer& serializer) const;

    static BranchSymbol& fromSyntax(const Scope& scope,
                                    const syntax::BranchDeclarationSyntax& syntax,
                                    const syntax::DeclaratorSyntax& declarator);

    static bool isKind(SymbolKind kind) { return kind == SymbolKind::Branch; }

    template<typename TVisitor>
    decltype(auto) visitExprs(TVisitor&& visitor) const {
        for (auto expr : getTerminals())
            expr->visit(visitor);
    }

private:
    struct Resolved {
        std::span<const Expression* const> terminals;
        const PortSymbol* port = nullptr;
        std::array<const DisciplineSymbol*, 2> disciplines = {};
        std::optional<ConstantRange> range;
    };

    const Resolved& resolve() const;

    mutable std::optional<Resolved> resolved;
};

/// One port of a connect module as a connect rule uses it: its direction and
/// discipline, taken from the module or overridden by the rule [7.6, 7.7.1].
struct SLANG_EXPORT ConnectPort {
    ArgumentDirection direction;
    not_null<const DisciplineSymbol*> discipline;

    /// Whether the port is a wreal net, which VCS matches against the signal as
    /// well as its discipline (VCS UG Ch. 33).
    bool wreal = false;
};

/// A connect statement naming a connect module to insert where the continuous
/// and discrete domains meet [7.7.1].
struct SLANG_EXPORT ConnectInsertionRule {
    not_null<const syntax::ConnectInsertionSyntax*> syntax;

    /// The connect module, or nullptr if the statement doesn't name a valid one.
    const DefinitionSymbol* module = nullptr;

    /// The module's continuous and discrete ports, as the rule uses them. Both
    /// are present whenever the module is.
    std::optional<ConnectPort> continuousPort = std::nullopt;
    std::optional<ConnectPort> discretePort = std::nullopt;
};

/// A connect statement that resolves several disciplines meeting on one net
/// to a single one, or excludes them from meeting [7.7.2].
struct SLANG_EXPORT ConnectResolutionRule {
    not_null<const syntax::ConnectResolutionSyntax*> syntax;
    std::span<const DisciplineSymbol* const> disciplines;

    /// The resulting discipline, or nullptr for `resolveto exclude`.
    const DisciplineSymbol* result = nullptr;
};

/// A connectrules declaration: the connect statements that steer connect module
/// insertion and discipline resolution [7.7].
class SLANG_EXPORT ConnectRulesSymbol final : public Symbol {
public:
    ConnectRulesSymbol(std::string_view name, SourceLocation loc);

    std::span<const ConnectInsertionRule> getInsertionRules() const { return resolve().insertions; }
    std::span<const ConnectResolutionRule> getResolutionRules() const {
        return resolve().resolutions;
    }

    void serializeTo(ASTSerializer& serializer) const;

    static ConnectRulesSymbol& fromSyntax(const Scope& scope,
                                          const syntax::ConnectRulesDeclarationSyntax& syntax);

    static bool isKind(SymbolKind kind) { return kind == SymbolKind::ConnectRules; }

private:
    struct Rules {
        std::span<const ConnectInsertionRule> insertions;
        std::span<const ConnectResolutionRule> resolutions;
    };

    const Rules& resolve() const;

    mutable std::optional<Rules> rules;
};

namespace vams {

/// The nature of the potential or flow of a branch between nets of the given
/// disciplines [3.12]. The second discipline is nullptr for a branch to ground. A
/// branch only has the quantities that the disciplines of both its nets bind.
SLANG_EXPORT const NatureSymbol* getBranchNature(const DisciplineSymbol& first,
                                                 const DisciplineSymbol* second,
                                                 PotentialOrFlow which);

/// The discipline of a net, or of a variable given one by a separate discipline
/// declaration [3.6], or nullptr if it has none.
SLANG_EXPORT const DisciplineSymbol* getDiscipline(const ValueSymbol& symbol);

/// The domain in which behavioral code sees a net: that of its discipline, or
/// discrete for a net without one or with a domainless discipline [3.6.2.4].
SLANG_EXPORT DisciplineDomain getNetDomain(const NetSymbol& net);

/// Whether a net is continuous: by its own discipline, or, for a net without
/// one, by discipline resolution at some place in the hierarchy [Annex F].
SLANG_EXPORT bool isContinuousNet(const NetSymbol& net);

/// Whether a variable is an output variable, whose value the simulator reports:
/// one in Verilog-AMS source at module scope (generate blocks included) or
/// paramset scope with a desc or units attribute [3.2.1, 6.4.3].
SLANG_EXPORT bool isOutputVariable(const VariableSymbol& variable);

/// True for a module declared with `connectmodule` [7.6].
SLANG_EXPORT bool isConnectModule(const DefinitionSymbol& definition);

/// True for the built-in, single-driver real nettype [3.7].
SLANG_EXPORT bool isWreal(const NetSymbol& net);

/// True for a net declared with `ground` [3.6.4]: the global reference node.
SLANG_EXPORT bool isGround(const NetSymbol& net);

} // namespace vams

} // namespace slang::ast
