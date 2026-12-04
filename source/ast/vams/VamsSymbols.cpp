//------------------------------------------------------------------------------
// VamsSymbols.cpp
// Verilog-AMS natures, disciplines and branches
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/ast/vams/VamsSymbols.h"

#include "VamsElaboration.h"

#include "slang/ast/ASTSerializer.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/types/Type.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/DeclarationsDiags.h"
#include "slang/diagnostics/LookupDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast {

using namespace parsing;
using namespace syntax;

namespace {

constexpr std::array bothBindings = {PotentialOrFlow::Potential, PotentialOrFlow::Flow};

PotentialOrFlow toPotentialOrFlow(Token keyword) {
    return keyword.kind == TokenKind::FlowKeyword ? PotentialOrFlow::Flow
                                                  : PotentialOrFlow::Potential;
}

// The keyword for the potential or flow, as it is written in source and diagnostics.
std::string_view keywordFor(PotentialOrFlow which) {
    return which == PotentialOrFlow::Flow ? "flow"sv : "potential"sv;
}

// Attributes that derived natures always inherit from their base nature [3.6.1.2]
// and that disciplines cannot override [3.6.2.5].
bool isInheritedOnly(std::string_view attributeName) {
    return attributeName == "access"sv || attributeName == "units"sv;
}

const NatureAttribute* findByName(std::span<const NatureAttribute> attributes,
                                  std::string_view name) {
    auto it = std::ranges::find(attributes, name, &NatureAttribute::name);
    return it == attributes.end() ? nullptr : &*it;
}

Diagnostic& addDiag(const NatureAttribute& attribute, DiagCode code) {
    return attribute.owner->getParentScope()->addDiag(code, attribute.syntax->name.range());
}

// The nature named by an access, ddt_nature or idt_nature attribute, if any.
const NatureSymbol* findNamedNature(const NatureAttribute* attribute) {
    if (!attribute || attribute->getAssignedName().empty())
        return nullptr;

    auto found = Lookup::unqualified(*attribute->owner->getParentScope(),
                                     attribute->getAssignedName());
    return found ? found->as_if<NatureSymbol>() : nullptr;
}

void checkDuplicates(std::span<const NatureAttribute> attributes) {
    for (size_t i = 0; i < attributes.size(); i++) {
        auto& attribute = attributes[i];
        if (auto first = findByName(attributes.first(i), attribute.name)) {
            auto& diag = addDiag(attribute, diag::DuplicateNatureAttribute) << attribute.name;
            diag.addNote(diag::NotePreviousDefinition, first->syntax->name.location());
        }
    }
}

// Checks that a predefined attribute is assigned the right kind of value
// [3.6.1.2], and evaluates the value of the others.
void checkValue(const NatureAttribute& attribute) {
    if (NatureAttribute::isAssignedName(attribute.name)) {
        const bool isAccess = attribute.name == "access"sv;
        auto assigned = attribute.getAssignedName();
        if (assigned.empty()) {
            addDiag(attribute, diag::InvalidNatureAttribute)
                << attribute.name << (isAccess ? "an identifier"sv : "the name of a nature"sv);
        }
        else if (!isAccess) {
            auto& scope = *attribute.owner->getParentScope();
            auto range = attribute.syntax->value->sourceRange();
            auto found = Lookup::unqualifiedAt(scope, assigned, LookupLocation::max, range);
            if (found && !found->as_if<NatureSymbol>())
                scope.addDiag(diag::NotANature, range) << assigned;
        }
        return;
    }

    auto& value = attribute.getValue();
    if (value.bad())
        return;

    if (attribute.name == "units"sv && !value.isString())
        addDiag(attribute, diag::InvalidNatureAttribute) << attribute.name << "a string"sv;
    else if (attribute.name == "abstol"sv && !value.isReal() && !value.isInteger())
        addDiag(attribute, diag::InvalidNatureAttribute) << attribute.name << "a real constant"sv;
}

void serializeAttributes(ASTSerializer& serializer, std::string_view name,
                         std::span<const NatureAttribute> attributes) {
    if (attributes.empty())
        return;

    serializer.startArray(name);
    for (auto& attribute : attributes) {
        serializer.startObject();
        serializer.write("name", attribute.name);
        serializer.write("value", attribute.getValue());
        serializer.endObject();
    }
    serializer.endArray();
}

// The net a branch terminal refers to; diagnoses terminals that are not nets.
const NetSymbol* getTerminalNet(const Scope& scope, const Expression& expr) {
    if (expr.bad())
        return nullptr;

    if (auto symbol = expr.getSymbolReference()) {
        if (auto net = symbol->as_if<NetSymbol>())
            return net;
    }

    scope.addDiag(diag::InvalidBranchTerminal, expr.sourceRange);
    return nullptr;
}

const DisciplineSymbol* getTerminalDiscipline(const Scope& scope, const NetSymbol& net,
                                              SourceRange range) {
    if (!net.discipline && !net.name.empty())
        scope.addDiag(diag::BranchTerminalWithoutDiscipline, range) << net.name;
    return net.discipline;
}

} // namespace

NatureAttribute::NatureAttribute(const Symbol& owner, const NatureAttributeSyntax& syntax) :
    name(syntax.name.valueText()), owner(&owner), syntax(&syntax) {
}

bool NatureAttribute::isAssignedName(std::string_view attributeName) {
    return attributeName == "access"sv || attributeName == "ddt_nature"sv ||
           attributeName == "idt_nature"sv;
}

std::string_view NatureAttribute::getAssignedName() const {
    if (syntax->value->kind != SyntaxKind::IdentifierName)
        return {};
    return syntax->value->as<IdentifierNameSyntax>().identifier.valueText();
}

const ConstantValue& NatureAttribute::getValue() const {
    if (!value) {
        auto& scope = *owner->getParentScope();
        auto& comp = scope.getCompilation();
        if (isAssignedName(name)) {
            valueType = &comp.getStringType();
            value = comp.allocConstant(ConstantValue(std::string(getAssignedName())));
        }
        else {
            ASTContext context(scope, LookupLocation::before(*owner), ASTFlags::NonProcedural);
            auto& expr = Expression::bind(*syntax->value, context);
            auto constant = context.eval(expr);
            valueType = expr.type;
            if (expr.isImplicitString() && constant) {
                constant = constant.convertToStr();
                valueType = &comp.getStringType();
            }
            value = comp.allocConstant(std::move(constant));
        }
    }
    return *value;
}

const Type* NatureAttribute::getValueType() const {
    getValue();
    return valueType;
}

NatureSymbol::NatureSymbol(std::string_view name, SourceLocation loc) :
    Symbol(SymbolKind::Nature, name, loc) {
}

NatureSymbol& NatureSymbol::fromSyntax(const Scope& scope, const NatureDeclarationSyntax& syntax) {
    auto& comp = scope.getCompilation();
    auto nature = comp.emplace<NatureSymbol>(syntax.name.valueText(), syntax.name.location());
    nature->setSyntax(syntax);
    nature->setAttributes(scope, syntax.attributes);

    SmallVector<NatureAttribute> attributes;
    for (auto item : syntax.items) {
        if (!item->name.valueText().empty())
            attributes.emplace_back(*nature, *item);
    }
    nature->attributes = attributes.copy(comp);
    return *nature;
}

const NatureSymbol* NatureSymbol::getParent() const {
    // While the parent is being resolved this returns nullptr, which is what
    // lets resolveParent detect a nature that is derived from itself.
    if (parentState == ParentState::Unresolved) {
        parentState = ParentState::Resolving;
        resolveParent();
        parentState = ParentState::Resolved;
    }
    return parent;
}

const DisciplineSymbol* NatureSymbol::getParentDiscipline() const {
    getParent();
    return parentDiscipline;
}

void NatureSymbol::resolveParent() const {
    auto clause = getSyntax()->as<NatureDeclarationSyntax>().parent;
    if (!clause)
        return;

    // The parent must be declared before the derived nature [3.6.1.1].
    auto& scope = *getParentScope();
    auto parentName = clause->name;
    if (parentName.valueText().empty())
        return;
    auto found = Lookup::unqualifiedAt(scope, parentName.valueText(), LookupLocation::before(*this),
                                       parentName.range());
    if (!found)
        return;

    const NatureSymbol* candidate;
    const DisciplineSymbol* discipline = nullptr;
    auto binding = toPotentialOrFlow(clause->potentialOrFlow);
    if (clause->dot) {
        discipline = found->as_if<DisciplineSymbol>();
        if (!discipline) {
            scope.addDiag(diag::NotADiscipline, parentName.range()) << parentName.valueText();
            return;
        }

        candidate = discipline->getNature(binding);
        if (!candidate) {
            scope.addDiag(diag::DisciplineLacksNature, clause->sourceRange())
                << discipline->name << keywordFor(binding);
            return;
        }
    }
    else {
        candidate = found->as_if<NatureSymbol>();
        if (!candidate) {
            scope.addDiag(diag::NotANature, parentName.range()) << parentName.valueText();
            return;
        }
    }

    for (auto ancestor = candidate; ancestor; ancestor = ancestor->getParent()) {
        if (ancestor == this) {
            scope.addDiag(diag::RecursiveNatureDerivation, parentName.range()) << name;
            return;
        }
    }

    parent = candidate;
    parentDiscipline = discipline;
    parentBinding = binding;
}

const NatureSymbol& NatureSymbol::getBaseNature() const {
    auto nature = this;
    while (auto next = nature->getParent())
        nature = next;
    return *nature;
}

const NatureAttribute* NatureSymbol::findAttribute(std::string_view attributeName) const {
    if (auto attribute = findByName(attributes, attributeName))
        return attribute;
    return findInheritedAttribute(attributeName);
}

const NatureAttribute* NatureSymbol::findInheritedAttribute(std::string_view attributeName) const {
    if (auto discipline = getParentDiscipline())
        return discipline->findAttribute(parentBinding, attributeName);
    if (auto nature = getParent())
        return nature->findAttribute(attributeName);
    return nullptr;
}

std::string_view NatureSymbol::getAccessFunctionName() const {
    auto attribute = findAttribute("access"sv);
    return attribute ? attribute->getAssignedName() : ""sv;
}

const NatureSymbol& NatureSymbol::getDdtNature() const {
    auto nature = findNamedNature(findAttribute("ddt_nature"sv));
    return nature ? *nature : *this;
}

const NatureSymbol& NatureSymbol::getIdtNature() const {
    auto nature = findNamedNature(findAttribute("idt_nature"sv));
    return nature ? *nature : *this;
}

bool NatureSymbol::isCompatibleWith(const NatureSymbol& other) const {
    // The self, base nature and derived nature rules all come down to sharing a
    // base nature; failing that, natures with the same units are compatible.
    if (&getBaseNature() == &other.getBaseNature())
        return true;

    auto units = findAttribute("units"sv);
    auto otherUnits = other.findAttribute("units"sv);
    return units && otherUnits && units->getValue() == otherUnits->getValue();
}

void NatureSymbol::checkAttributes() const {
    const bool isDerived = getSyntax()->as<NatureDeclarationSyntax>().parent != nullptr;
    getParent();

    checkDuplicates(attributes);
    for (auto& attribute : attributes) {
        if (isDerived && isInheritedOnly(attribute.name)) {
            addDiag(attribute, diag::InheritedNatureAttribute) << attribute.name;
            continue;
        }

        checkValue(attribute);
        if (parent)
            checkDerivedNature(attribute);
    }

    if (!isDerived) {
        for (auto required : {"abstol"sv, "access"sv, "units"sv}) {
            if (!findByName(attributes, required))
                getParentScope()->addDiag(diag::MissingNatureAttribute, location)
                    << name << required;
        }
    }
}

void NatureSymbol::checkDerivedNature(const NatureAttribute& attribute) const {
    // A derived nature may override ddt_nature and idt_nature only with a nature
    // related to the one the parent uses [3.6.1.2].
    if (attribute.name != "ddt_nature"sv && attribute.name != "idt_nature"sv)
        return;

    auto nature = findNamedNature(&attribute);
    if (!nature)
        return;

    auto inherited = findNamedNature(findInheritedAttribute(attribute.name));
    auto& parentValue = inherited ? *inherited : *parent;
    if (&nature->getBaseNature() != &parentValue.getBaseNature()) {
        addDiag(attribute, diag::UnrelatedNatureAttribute)
            << nature->name << parentValue.name << attribute.name;
    }
}

void NatureSymbol::serializeTo(ASTSerializer& serializer) const {
    if (auto nature = getParent())
        serializer.writeLink("parent", *nature);
    if (auto discipline = getParentDiscipline())
        serializer.writeLink("parentDiscipline", *discipline);
    serializeAttributes(serializer, "attributes", attributes);
}

DisciplineSymbol::DisciplineSymbol(std::string_view name, SourceLocation loc) :
    Symbol(SymbolKind::Discipline, name, loc) {
}

DisciplineSymbol& DisciplineSymbol::fromSyntax(const Scope& scope,
                                               const DisciplineDeclarationSyntax& syntax) {
    auto& comp = scope.getCompilation();
    auto discipline = comp.emplace<DisciplineSymbol>(syntax.name.valueText(),
                                                     syntax.name.location());
    discipline->setSyntax(syntax);
    discipline->setAttributes(scope, syntax.attributes);

    // The first of several bindings of the same kind takes effect;
    // checkBindings diagnoses the others.
    std::array<SmallVector<NatureAttribute>, 2> overrides;
    for (auto item : syntax.items) {
        switch (item->kind) {
            case SyntaxKind::NatureBinding: {
                auto& binding = item->as<NatureBindingSyntax>();
                auto& slot =
                    discipline->bindings[size_t(toPotentialOrFlow(binding.potentialOrFlow))];
                if (!slot.syntax)
                    slot.syntax = &binding;
                break;
            }
            case SyntaxKind::DisciplineDomainBinding:
                if (!discipline->domainSyntax)
                    discipline->domainSyntax = &item->as<DisciplineDomainBindingSyntax>();
                break;
            case SyntaxKind::NatureAttributeOverride: {
                auto& overrideSyntax = item->as<NatureAttributeOverrideSyntax>();
                if (!overrideSyntax.attribute->name.valueText().empty()) {
                    overrides[size_t(toPotentialOrFlow(overrideSyntax.potentialOrFlow))]
                        .emplace_back(*discipline, *overrideSyntax.attribute);
                }
                break;
            }
            default:
                break;
        }
    }

    for (auto which : bothBindings)
        discipline->bindings[size_t(which)].overrides = overrides[size_t(which)].copy(comp);
    return *discipline;
}

const NatureSymbol* DisciplineSymbol::getNature(PotentialOrFlow which) const {
    auto& binding = bindings[size_t(which)];
    if (!binding.resolved) {
        binding.resolved = true;
        if (binding.syntax) {
            auto& scope = *getParentScope();
            auto natureName = binding.syntax->nature;
            if (natureName.valueText().empty())
                return nullptr;
            if (auto found = Lookup::unqualifiedAt(scope, natureName.valueText(),
                                                   LookupLocation::max, natureName.range())) {
                binding.nature = found->as_if<NatureSymbol>();
                if (!binding.nature)
                    scope.addDiag(diag::NotANature, natureName.range()) << natureName.valueText();
            }
        }
    }
    return binding.nature;
}

const NatureAttribute* DisciplineSymbol::findAttribute(PotentialOrFlow which,
                                                       std::string_view attributeName) const {
    if (auto attribute = findByName(getOverrides(which), attributeName))
        return attribute;

    auto nature = getNature(which);
    return nature ? nature->findAttribute(attributeName) : nullptr;
}

std::optional<DisciplineDomain> DisciplineSymbol::getDomain() const {
    if (domainSyntax) {
        return domainSyntax->discreteOrContinuous.kind == TokenKind::DiscreteKeyword
                   ? DisciplineDomain::Discrete
                   : DisciplineDomain::Continuous;
    }

    if (bindings[0].syntax || bindings[1].syntax)
        return DisciplineDomain::Continuous;
    return std::nullopt;
}

bool DisciplineSymbol::isCompatibleWith(const DisciplineSymbol& other) const {
    if (this == &other)
        return true;

    // Domainless disciplines are compatible with everything; otherwise the
    // domains must match, and so must each pair of bound natures. A missing
    // binding is compatible with any nature, which also covers natureless
    // disciplines.
    auto domain = getDomain();
    auto otherDomain = other.getDomain();
    if (!domain || !otherDomain)
        return true;
    if (*domain != *otherDomain)
        return false;

    return std::ranges::all_of(bothBindings, [&](PotentialOrFlow which) {
        auto nature = getNature(which);
        auto otherNature = other.getNature(which);
        return !nature || !otherNature || nature->isCompatibleWith(*otherNature);
    });
}

void DisciplineSymbol::checkBindings() const {
    auto& scope = *getParentScope();
    for (auto item : getSyntax()->as<DisciplineDeclarationSyntax>().items) {
        const SyntaxNode* first = nullptr;
        std::string_view what;
        if (item->kind == SyntaxKind::NatureBinding) {
            auto which = toPotentialOrFlow(item->as<NatureBindingSyntax>().potentialOrFlow);
            first = bindings[size_t(which)].syntax;
            what = keywordFor(which);
        }
        else if (item->kind == SyntaxKind::DisciplineDomainBinding) {
            first = domainSyntax;
            what = "domain"sv;
        }

        if (first && first != item) {
            auto& diag = scope.addDiag(diag::DuplicateDisciplineBinding, item->sourceRange());
            diag << name << what;
            diag.addNote(diag::NotePreviousDefinition, first->getFirstToken().location());
        }
    }

    auto potential = getNature(PotentialOrFlow::Potential);
    if (potential && potential == getNature(PotentialOrFlow::Flow))
        scope.addDiag(diag::SameNatureForPotentialAndFlow, bindings[1].syntax->sourceRange());

    if (domainSyntax && getDomain() == DisciplineDomain::Discrete &&
        (bindings[0].syntax || bindings[1].syntax)) {
        scope.addDiag(diag::DiscreteDomainWithNatures, domainSyntax->sourceRange());
    }

    for (auto which : bothBindings) {
        auto nature = getNature(which);
        auto overrides = getOverrides(which);
        checkDuplicates(overrides);
        for (auto& attribute : overrides) {
            if (!bindings[size_t(which)].syntax)
                addDiag(attribute, diag::DisciplineLacksNature) << name << keywordFor(which);
            else if (isInheritedOnly(attribute.name))
                addDiag(attribute, diag::InheritedNatureAttribute) << attribute.name;
            else if (nature && !nature->findAttribute(attribute.name))
                addDiag(attribute, diag::UnknownNatureAttribute) << nature->name << attribute.name;
            else
                checkValue(attribute);
        }
    }
}

void DisciplineSymbol::serializeTo(ASTSerializer& serializer) const {
    for (auto which : bothBindings) {
        if (auto nature = getNature(which))
            serializer.writeLink(keywordFor(which), *nature);
    }

    if (auto domain = getDomain())
        serializer.write("domain", toString(*domain));

    serializeAttributes(serializer, "potentialOverrides", getOverrides(PotentialOrFlow::Potential));
    serializeAttributes(serializer, "flowOverrides", getOverrides(PotentialOrFlow::Flow));
}

BranchSymbol::BranchSymbol(std::string_view name, SourceLocation loc) :
    Symbol(SymbolKind::Branch, name, loc) {
}

BranchSymbol& BranchSymbol::fromSyntax(const Scope& scope, const BranchDeclarationSyntax& syntax,
                                       const DeclaratorSyntax& declarator) {
    auto& comp = scope.getCompilation();
    auto branch = comp.emplace<BranchSymbol>(declarator.name.valueText(),
                                             declarator.name.location());
    branch->setSyntax(declarator);
    branch->setAttributes(scope, syntax.attributes);

    return *branch;
}

std::span<const Expression* const> BranchSymbol::getTerminals() const {
    return resolve().terminals;
}

const PortSymbol* BranchSymbol::getPort() const {
    return resolve().port;
}

std::optional<ConstantRange> BranchSymbol::getRange() const {
    return resolve().range;
}

const NatureSymbol* BranchSymbol::getNature(PotentialOrFlow which) const {
    auto& result = resolve();
    auto [first, second] = result.disciplines;
    if (!first)
        return nullptr;

    // With a single terminal, which includes port branches, the branch goes to ground.
    if (result.terminals.size() < 2)
        return vams::getBranchNature(*first, nullptr, which);
    return second ? vams::getBranchNature(*first, second, which) : nullptr;
}

const BranchSymbol::Resolved& BranchSymbol::resolve() const {
    if (resolved)
        return *resolved;

    auto& scope = *getParentScope();
    auto& terminalSyntax = getSyntax()->parent->as<BranchDeclarationSyntax>().terminals;
    Resolved result;
    ASTContext context(scope, LookupLocation::after(*this), ASTFlags::NonProcedural);
    std::optional<bitwidth_t> width;
    auto noteWidth = [&](const Type& type, SourceRange range) {
        if (type.isUnpackedArray() || (type.isIntegral() && type.getBitWidth() > 1)) {
            auto current = type.getFixedRange().width();
            if (width && *width != current)
                scope.addDiag(diag::BranchTerminalWidthMismatch, range);
            else
                width = current;
        }
    };

    if (terminalSyntax.size() == 1 && terminalSyntax[0]->kind == SyntaxKind::PortBranchExpression) {
        auto& portName = *terminalSyntax[0]->as<PortBranchExpressionSyntax>().port;
        SmallVector<const ElementSelectSyntax*, 2> selectors;
        result.port = vams::resolvePortBranch(portName, context, selectors);
        if (!selectors.empty()) {
            scope.addDiag(diag::InvalidBranchTerminal, portName.sourceRange());
        }
        else if (result.port) {
            auto symbol = result.port->internalSymbol;
            if (auto net = symbol ? symbol->as_if<NetSymbol>() : nullptr) {
                result.disciplines[0] = getTerminalDiscipline(scope, *net, portName.sourceRange());
                noteWidth(result.port->getType(), portName.sourceRange());
            }
            else {
                scope.addDiag(diag::InvalidBranchTerminal, portName.sourceRange());
            }
        }
    }
    else {
        if (terminalSyntax.size() > 2)
            scope.addDiag(diag::TooManyBranchTerminals, terminalSyntax[2]->sourceRange());

        SmallVector<const Expression*, 2> terminals;
        for (auto syntax : terminalSyntax) {
            if (terminals.size() == 2)
                break;

            auto& expr = Expression::bind(*syntax, context);
            if (auto net = getTerminalNet(scope, expr)) {
                result.disciplines[terminals.size()] = getTerminalDiscipline(scope, *net,
                                                                             expr.sourceRange);
                noteWidth(*expr.type, expr.sourceRange);
            }
            terminals.push_back(&expr);
        }
        result.terminals = terminals.copy(scope.getCompilation());

        auto [first, second] = result.disciplines;
        if (first && second && !first->isCompatibleWith(*second)) {
            scope.addDiag(diag::IncompatibleBranchTerminals, terminalSyntax.sourceRange())
                << first->name << second->name;
        }
    }

    auto& dimensions = getSyntax()->as<DeclaratorSyntax>().dimensions;
    if (!dimensions.empty()) {
        auto dim = context.evalUnpackedDimension(*dimensions[0]);
        if (dim.isRange()) {
            result.range = dim.range;
            if (dim.range.width() != width.value_or(1))
                scope.addDiag(diag::BranchRangeWidthMismatch, dimensions.sourceRange());
        }
        if (dimensions.size() > 1)
            scope.addDiag(diag::BranchRangeWidthMismatch, dimensions.sourceRange());
    }
    else if (width) {
        result.range.emplace(0, int32_t(*width - 1));
    }

    resolved = result;
    return *resolved;
}

void BranchSymbol::serializeTo(ASTSerializer& serializer) const {
    if (auto port = getPort())
        serializer.writeLink("port", *port);

    if (auto terminals = getTerminals(); !terminals.empty()) {
        serializer.startArray("terminals");
        for (auto terminal : terminals)
            serializer.serialize(*terminal);
        serializer.endArray();
    }

    for (auto which : bothBindings) {
        if (auto nature = getNature(which))
            serializer.writeLink(keywordFor(which), *nature);
    }
    if (auto range = getRange())
        serializer.write("range", range->toString());
}

namespace {

const DisciplineSymbol* findDiscipline(const Scope& scope, Token name) {
    if (name.valueText().empty())
        return nullptr;

    auto found = Lookup::unqualifiedAt(scope, name.valueText(), LookupLocation::max, name.range());
    if (found && !found->as_if<DisciplineSymbol>())
        scope.addDiag(diag::NotADiscipline, name.range()) << name.valueText();
    return found ? found->as_if<DisciplineSymbol>() : nullptr;
}

// The port directions a connect module can have [7.6, Table 7-2].
bool isValidConnectDirections(ArgumentDirection continuous, ArgumentDirection discrete) {
    using enum ArgumentDirection;
    return (continuous == In && discrete == Out) || (continuous == Out && discrete == In) ||
           (continuous == InOut && discrete == InOut);
}

// The continuous and discrete ports of a connect module, or nothing (after a
// diagnostic) if it doesn't have exactly one of each with valid directions.
std::optional<std::pair<ConnectPort, ConnectPort>> getConnectPorts(const Scope& scope,
                                                                   const DefinitionSymbol& module,
                                                                   SourceRange range) {
    auto& instance = InstanceSymbol::createDefault(scope.getCompilation(), module);
    auto portList = instance.body.getPortList();

    std::optional<ConnectPort> continuous, discrete;
    bool valid = portList.size() == 2;
    for (auto member : portList) {
        // The discrete side is often a reg given a discipline separately [3.6].
        auto port = member->as_if<PortSymbol>();
        auto value = port && port->internalSymbol ? port->internalSymbol->as_if<ValueSymbol>()
                                                  : nullptr;
        auto discipline = value ? vams::getDiscipline(*value) : nullptr;
        if (!discipline) {
            valid = false;
            break;
        }

        auto& slot = discipline->getDomain() == DisciplineDomain::Continuous ? continuous
                                                                             : discrete;
        valid &= !slot;
        auto net = value->as_if<NetSymbol>();
        slot = ConnectPort{port->direction, discipline, net && vams::isWreal(*net)};
    }

    if (!valid || !continuous || !discrete) {
        scope.addDiag(diag::InvalidConnectModule, range) << module.name;
        return std::nullopt;
    }
    if (!isValidConnectDirections(continuous->direction, discrete->direction)) {
        scope.addDiag(diag::InvalidConnectDirections, range);
        return std::nullopt;
    }
    return std::pair{*continuous, *discrete};
}

// Applies `connect m d1, d2;` or `connect m input d1, output d2;`: the
// disciplines replace the module's own, which they must be compatible with,
// and directions, if given, replace its directions [7.7.1].
bool applyOverrides(const Scope& scope, const ConnectPortOverridesSyntax& syntax,
                    ConnectInsertionRule& rule) {
    auto first = findDiscipline(scope, syntax.firstDiscipline);
    auto second = findDiscipline(scope, syntax.secondDiscipline);
    if (!first || !second)
        return false;

    auto isContinuous = [](const DisciplineSymbol& d) {
        return d.getDomain() == DisciplineDomain::Continuous;
    };
    if (isContinuous(*first) == isContinuous(*second)) {
        scope.addDiag(diag::ConnectOverrideDomains, syntax.sourceRange());
        return false;
    }

    auto override = [&](ConnectPort& port, const DisciplineSymbol& discipline, Token direction,
                        Token name) {
        if (!discipline.isCompatibleWith(*port.discipline)) {
            scope.addDiag(diag::IncompatibleConnectOverride, name.range())
                << discipline.name << port.discipline->name << rule.module->name;
            return false;
        }
        port.discipline = &discipline;
        if (direction)
            port.direction = SemanticFacts::getDirection(direction.kind);
        return true;
    };

    // Both overrides are checked, so that each problem is reported.
    auto& continuousPort = *rule.continuousPort;
    auto& discretePort = *rule.discretePort;
    const bool firstIsContinuous = isContinuous(*first);
    const bool firstOk = override(firstIsContinuous ? continuousPort : discretePort, *first,
                                  syntax.firstDirection, syntax.firstDiscipline);
    const bool secondOk = override(firstIsContinuous ? discretePort : continuousPort, *second,
                                   syntax.secondDirection, syntax.secondDiscipline);
    bool ok = firstOk && secondOk;
    if (ok && !isValidConnectDirections(continuousPort.direction, discretePort.direction)) {
        scope.addDiag(diag::InvalidConnectDirections, syntax.sourceRange());
        ok = false;
    }
    return ok;
}

// The parameters a connect statement passes are those of its module [7.7.3],
// checked the way instance parameter assignments are.
void checkConnectParameters(const Scope& scope, const DefinitionSymbol& module,
                            const ParameterValueAssignmentSyntax& syntax) {
    size_t overridable = 0;
    for (auto& param : module.parameters)
        overridable += !param.isLocalParam;

    size_t ordered = 0;
    for (auto param : syntax.parameters) {
        if (auto named = param->as_if<NamedParamAssignmentSyntax>()) {
            auto name = named->name.valueText();
            if (!name.empty() && std::ranges::none_of(module.parameters, [&](auto& decl) {
                    return decl.name == name && !decl.isLocalParam;
                })) {
                scope.addDiag(diag::ParameterDoesNotExist, named->name.location())
                    << name << module.name;
            }
        }
        else {
            ordered++;
        }
    }

    if (ordered > overridable) {
        scope.addDiag(diag::TooManyParamAssignments, syntax.sourceRange())
            << module.name << ordered << overridable;
    }
}

ConnectInsertionRule resolveInsertion(const Scope& scope, const ConnectInsertionSyntax& syntax) {
    ConnectInsertionRule rule{&syntax};
    auto name = syntax.moduleName;
    if (name.valueText().empty())
        return rule;

    // An unknown name is ignored like an unknown module when the user asks for
    // that, since connect modules often come from a separate library.
    auto& comp = scope.getCompilation();
    auto found = comp.tryGetDefinition(name.valueText(), scope).definition;
    auto module = found ? found->as_if<DefinitionSymbol>() : nullptr;
    if (!module && comp.hasFlag(CompilationFlags::IgnoreUnknownModules))
        return rule;
    if (!module || !vams::isConnectModule(*module)) {
        scope.addDiag(diag::NotAConnectModule, name.range()) << name.valueText();
        return rule;
    }

    if (syntax.parameters)
        checkConnectParameters(scope, *module, *syntax.parameters);

    auto ports = getConnectPorts(scope, *module, name.range());
    if (!ports)
        return rule;

    rule.module = module;
    rule.continuousPort = ports->first;
    rule.discretePort = ports->second;
    if (syntax.overrides && !applyOverrides(scope, *syntax.overrides, rule)) {
        rule.module = nullptr;
        rule.continuousPort.reset();
        rule.discretePort.reset();
    }
    return rule;
}

ConnectResolutionRule resolveResolution(const Scope& scope, const ConnectResolutionSyntax& syntax) {
    SmallVector<const DisciplineSymbol*> disciplines;
    for (auto name : syntax.disciplines) {
        if (auto discipline = findDiscipline(scope, name->identifier))
            disciplines.push_back(discipline);
    }

    ConnectResolutionRule rule{&syntax, disciplines.copy(scope.getCompilation())};
    if (syntax.result.kind != TokenKind::ExcludeKeyword)
        rule.result = findDiscipline(scope, syntax.result);
    return rule;
}

void serializePort(ASTSerializer& serializer, std::string_view name,
                   const std::optional<ConnectPort>& port) {
    if (!port)
        return;

    serializer.writeProperty(name);
    serializer.startObject();
    serializer.write("direction", toString(port->direction));
    serializer.writeLink("discipline", *port->discipline);
    serializer.endObject();
}

} // namespace

ConnectRulesSymbol::ConnectRulesSymbol(std::string_view name, SourceLocation loc) :
    Symbol(SymbolKind::ConnectRules, name, loc) {
}

ConnectRulesSymbol& ConnectRulesSymbol::fromSyntax(const Scope& scope,
                                                   const ConnectRulesDeclarationSyntax& syntax) {
    auto rules = scope.getCompilation().emplace<ConnectRulesSymbol>(syntax.name.valueText(),
                                                                    syntax.name.location());
    rules->setSyntax(syntax);
    rules->setAttributes(scope, syntax.attributes);
    return *rules;
}

const ConnectRulesSymbol::Rules& ConnectRulesSymbol::resolve() const {
    if (rules)
        return *rules;

    auto& scope = *getParentScope();
    SmallVector<ConnectInsertionRule> insertions;
    SmallVector<ConnectResolutionRule> resolutions;
    for (auto item : getSyntax()->as<ConnectRulesDeclarationSyntax>().items) {
        if (auto insertion = item->as_if<ConnectInsertionSyntax>())
            insertions.push_back(resolveInsertion(scope, *insertion));
        else if (auto resolution = item->as_if<ConnectResolutionSyntax>())
            resolutions.push_back(resolveResolution(scope, *resolution));
    }

    auto& comp = scope.getCompilation();
    rules = Rules{insertions.copy(comp), resolutions.copy(comp)};
    return *rules;
}

void ConnectRulesSymbol::serializeTo(ASTSerializer& serializer) const {
    serializer.startArray("insertions");
    for (auto& rule : getInsertionRules()) {
        serializer.startObject();
        if (rule.module)
            serializer.writeLink("module", *rule.module);
        if (auto mode = rule.syntax->mode)
            serializer.write("mode", mode.valueText());
        serializePort(serializer, "continuousPort", rule.continuousPort);
        serializePort(serializer, "discretePort", rule.discretePort);
        serializer.endObject();
    }
    serializer.endArray();

    serializer.startArray("resolutions");
    for (auto& rule : getResolutionRules()) {
        serializer.startObject();
        serializer.startArray("disciplines");
        for (auto discipline : rule.disciplines)
            serializer.serialize(discipline->name);
        serializer.endArray();
        if (rule.result)
            serializer.writeLink("result", *rule.result);
        else
            serializer.write("result", "exclude"sv);
        serializer.endObject();
    }
    serializer.endArray();
}

namespace vams {

const NatureSymbol* getBranchNature(const DisciplineSymbol& first, const DisciplineSymbol* second,
                                    PotentialOrFlow which) {
    auto nature = first.getNature(which);
    if (nature && second && !second->getNature(which))
        return nullptr;
    return nature;
}

const DisciplineSymbol* getDiscipline(const ValueSymbol& symbol) {
    if (auto net = symbol.as_if<NetSymbol>())
        return net->discipline;

    auto variable = symbol.as_if<VariableSymbol>();
    auto scope = symbol.getParentScope();
    return variable && scope ? scope->getCompilation().getVamsState().getDiscipline(*variable)
                             : nullptr;
}

DisciplineDomain getNetDomain(const NetSymbol& net) {
    auto domain = net.discipline ? net.discipline->getDomain() : std::nullopt;
    return domain.value_or(DisciplineDomain::Discrete);
}

bool isContinuousNet(const NetSymbol& net) {
    if (getNetDomain(net) == DisciplineDomain::Continuous)
        return true;
    if (net.discipline)
        return false;

    auto state = net.getParentScope()->getCompilation().getVamsStateIfPresent();
    auto resolution = state ? state->getResolutionIfComputed() : nullptr;
    return resolution && resolution->isContinuousAnywhere(net);
}

bool isOutputVariable(const VariableSymbol& variable) {
    auto scope = variable.getParentScope();
    if (variable.kind != SymbolKind::Variable || !scope)
        return false;

    // A generate block is part of the module's scope, unlike a procedural block,
    // whose variables are block-level ones [3.2.1].
    auto outer = scope;
    while (outer->asSymbol().kind == SymbolKind::GenerateBlock ||
           outer->asSymbol().kind == SymbolKind::GenerateBlockArray) {
        outer = outer->asSymbol().getParentScope();
    }
    auto kind = outer->asSymbol().kind;
    if ((kind != SymbolKind::InstanceBody && kind != SymbolKind::Paramset) ||
        !isInVamsSource(*scope)) {
        return false;
    }

    return std::ranges::any_of(scope->getCompilation().getAttributes(variable), [](auto attr) {
        return attr->name == "desc"sv || attr->name == "units"sv;
    });
}

bool isConnectModule(const DefinitionSymbol& definition) {
    auto syntax = definition.getSyntax();
    return syntax && syntax->as<ModuleDeclarationSyntax>().header->moduleKeyword.kind ==
                         TokenKind::ConnectModuleKeyword;
}

bool isWreal(const NetSymbol& net) {
    // Check the name before consulting the owning compilation. Ordinary nets
    // can be queried before insertion into a scope.
    return net.netType.name == "wreal"sv && net.getParentScope() &&
           &net.netType ==
               &net.getParentScope()->getCompilation().getNetType(TokenKind::WRealKeyword);
}

bool isGround(const NetSymbol& net) {
    return net.isGround;
}

} // namespace vams

} // namespace slang::ast
