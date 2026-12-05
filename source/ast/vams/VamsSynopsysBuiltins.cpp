//------------------------------------------------------------------------------
// VamsSynopsysBuiltins.cpp
// Synopsys VCS AMS system tasks, functions, and event functions (--compat synopsys-ams)
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"
#include <limits>
#include <string>

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/BlockSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/diagnostics/ExpressionsDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast::vams {

using namespace parsing;
using namespace syntax;

namespace {

bool isDottedPathNode(const ExpressionSyntax& syntax, std::string_view& rootIdent, bool& isRooted) {
    if (syntax.kind == SyntaxKind::ElementSelectExpression) {
        auto& elem = syntax.as<ElementSelectExpressionSyntax>();
        return isDottedPathNode(*elem.left, rootIdent, isRooted);
    }
    if (syntax.kind != SyntaxKind::ScopedName)
        return false;

    const ScopedNameSyntax* cur = &syntax.as<ScopedNameSyntax>();
    while (true) {
        if (cur->separator.kind != TokenKind::Dot)
            return false;
        auto rKind = cur->right->kind;
        if (rKind != SyntaxKind::IdentifierName && rKind != SyntaxKind::IdentifierSelectName)
            return false;

        if (cur->left->kind == SyntaxKind::ScopedName) {
            cur = &cur->left->as<ScopedNameSyntax>();
            continue;
        }

        switch (cur->left->kind) {
            case SyntaxKind::IdentifierName:
                rootIdent = cur->left->as<IdentifierNameSyntax>().identifier.valueText();
                return true;
            case SyntaxKind::IdentifierSelectName:
                rootIdent = cur->left->as<IdentifierSelectNameSyntax>().identifier.valueText();
                return true;
            case SyntaxKind::RootScope:
                isRooted = true;
                return true;
            default:
                return false;
        }
    }
}

std::string formatSyntaxText(const SyntaxNode& syntax) {
    std::string text = syntax.toString();
    // Trim leading/trailing whitespace trivia.
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

const Expression& makeSpicePathPlaceholder(Compilation& comp, const SyntaxNode& syntax) {
    std::string text = formatSyntaxText(syntax);
    auto buf = reinterpret_cast<char*>(comp.allocate(text.size(), 1));
    if (!text.empty())
        memcpy(buf, text.data(), text.size());
    std::string_view view(buf, text.size());
    auto* cv = comp.allocConstant(std::string(view));
    return *comp.emplace<StringLiteral>(comp.getStringType(), view, view, *cv,
                                        syntax.sourceRange());
}

bool isNetOrPortTarget(const Expression& expr) {
    auto sym = expr.getSymbolReference();
    if (!sym)
        return false;
    switch (sym->kind) {
        case SymbolKind::Net:
        case SymbolKind::Port:
        case SymbolKind::MultiPort:
        case SymbolKind::UninstantiatedDef:
            return true;
        default:
            return false;
    }
}

// The symbol that the longest resolvable prefix of a dotted path names, or nullptr
// if not even its root resolves.
const Symbol* findPathPrefix(const NameSyntax& name, const ASTContext& context) {
    LookupResult result;
    Lookup::name(name, context, LookupFlags::None, result);
    if (result.found && !result.hasError())
        return result.found;

    auto scoped = name.as_if<ScopedNameSyntax>();
    if (scoped && scoped->separator.kind == TokenKind::Dot)
        return findPathPrefix(*scoped->left, context);
    return nullptr;
}

// A dotted path that doesn't resolve in the Verilog view may still name a node
// of a SPICE view, which the front end can't see. It is taken as one silently
// below snps_sptop, VCS's name for a SPICE top level, or below an instance of an
// unknown module, such as a SPICE subcircuit; otherwise, as below a known
// instance that a configuration may have replaced by a SPICE view, with a
// warning, so that typos stay visible. A path into a value, such as a member of
// a net, is bound as usual, which reports it.
const Expression& bindUnresolvedPath(const ASTContext& context, const ExpressionSyntax& syntax,
                                     const NameSyntax& path, std::string_view root) {
    auto prefix = findPathPrefix(path, context);
    if (prefix && prefix->kind != SymbolKind::UninstantiatedDef && !prefix->isScope() &&
        prefix->kind != SymbolKind::Instance) {
        return Expression::bind(syntax, context);
    }

    const bool silent = prefix ? prefix->kind == SymbolKind::UninstantiatedDef
                               : root == "snps_sptop"sv;
    if (!silent)
        context.addDiag(diag::SnpsUnresolvedNode, syntax.sourceRange()) << formatSyntaxText(syntax);
    return makeSpicePathPlaceholder(context.getCompilation(), syntax);
}

// Binds a SPICE node/port target for $snps_get_volt, $snps_force_volt, etc.
// Accepts:
//   1. A string expression (string variable, literal, concat, etc.);
//   2. A declared net or port (discrete or continuous, local or hierarchical);
//   3. An unresolved dotted SPICE hierarchical path (e.g. top.i1.spcell.n2 or
//      snps_sptop.\x1_[2] .in) where intermediate SPICE subcircuits are absent
//      from the Verilog symbol table.
const Expression& bindSpiceTarget(const ASTContext& context, const ExpressionSyntax& syntax) {
    std::string_view rootIdent;
    bool isRooted = false;
    const bool dotted = isDottedPathNode(syntax, rootIdent, isRooted);

    auto isBlockedByLocal = [&] {
        if (isRooted || rootIdent.empty())
            return false;
        auto rootSym = Lookup::unqualified(*context.scope, rootIdent);
        return rootSym &&
               (VariableSymbol::isKind(rootSym->kind) || rootSym->kind == SymbolKind::Parameter ||
                rootSym->kind == SymbolKind::Net);
    };

    if (NameSyntax::isKind(syntax.kind)) {
        LookupResult result;
        Lookup::name(syntax.as<NameSyntax>(), context, LookupFlags::None, result);
        if (result.found && !result.hasError())
            return Expression::bind(syntax, context);

        if (dotted && !isBlockedByLocal())
            return bindUnresolvedPath(context, syntax, syntax.as<NameSyntax>(), rootIdent);
    }
    else if (dotted) {
        // Element-selected dotted path such as `top.i1.spcell.bus[0]`.
        const ExpressionSyntax* base = &syntax;
        while (base->kind == SyntaxKind::ElementSelectExpression)
            base = base->as<ElementSelectExpressionSyntax>().left;
        if (NameSyntax::isKind(base->kind)) {
            LookupResult result;
            Lookup::name(base->as<NameSyntax>(), context, LookupFlags::None, result);
            if (result.found && !result.hasError())
                return Expression::bind(syntax, context);
            if (!isBlockedByLocal())
                return bindUnresolvedPath(context, syntax, base->as<NameSyntax>(), rootIdent);
        }
    }

    return Expression::bind(syntax, context);
}

std::string_view extractRootIdentifier(const ExpressionSyntax& syntax) {
    switch (syntax.kind) {
        case SyntaxKind::IdentifierName:
            return syntax.as<IdentifierNameSyntax>().identifier.valueText();
        case SyntaxKind::IdentifierSelectName:
            return syntax.as<IdentifierSelectNameSyntax>().identifier.valueText();
        case SyntaxKind::ElementSelectExpression:
            return extractRootIdentifier(*syntax.as<ElementSelectExpressionSyntax>().left);
        case SyntaxKind::ScopedName: {
            auto& scoped = syntax.as<ScopedNameSyntax>();
            if (scoped.separator.kind == TokenKind::Dot)
                return extractRootIdentifier(*scoped.left);
            return {};
        }
        default:
            return {};
    }
}

bool isValidSpiceTarget(const Expression& expr) {
    if (expr.type->isString() || expr.isImplicitString())
        return true;
    return isNetOrPortTarget(expr);
}

bool isNonNegativeConstant(const ASTContext& context, const Expression& expr) {
    auto value = context.tryEval(expr);
    if (!value)
        return true;
    if (value.isInteger() && value.integer().hasUnknown())
        return true;
    if (auto realVal = value.convertToReal())
        return !(realVal.real() < 0.0);
    return true;
}

bool isNumericExpr(const Expression& expr) {
    return expr.type->isFloating() || (expr.type->isIntegral() && !expr.isImplicitString());
}

bool isIntegralExpr(const Expression& expr) {
    return expr.type->isIntegral() && !expr.isImplicitString();
}

// Whether a symbol belongs to a module with an analog block, as a Verilog-A
// module has.
bool isInAnalogModule(const Symbol& symbol) {
    auto scope = symbol.getParentScope();
    auto body = scope ? scope->getContainingInstance() : nullptr;
    if (!body)
        return false;
    for (auto& block : body->membersOfType<ProceduralBlockSymbol>()) {
        if (block.procedureKind == ProceduralBlockKind::Analog ||
            block.procedureKind == ProceduralBlockKind::AnalogInitial) {
            return true;
        }
    }
    return false;
}

bool isVariableRef(const Expression& expr) {
    auto sym = expr.getSymbolReference();
    return sym && VariableSymbol::isKind(sym->kind);
}

bool isStringExpr(const Expression& expr) {
    return expr.type->isString() || expr.isImplicitString();
}

enum class SnpsSubroutineKind {
    // Mixed-Signal UG Ch. 3 & VCS UG Ch. 33 SPICE access/force functions & tasks
    GetVolt,           // 1-arg func -> real, or 2-arg task (App. G) -> void
    GetVoltage,        // 1-arg func -> real (VCS UG Ch. 33 alias)
    GetPortCurrent,    // 1-arg func -> real
    ForceVolt,         // 2-arg task (target, numeric)
    ReleaseVolt,       // 1-arg task (target)
    InjectCurrent,     // 2-arg task (target, numeric)
    GetAReal,          // 1-arg digital func (hier Verilog-A real var) -> real
    GetAInt,           // 1-arg digital func (hier Verilog-A int var) -> integer
    GetDReal,          // 1-arg analog func (parent SV real var) -> real
    GetDInt,           // 1-arg analog func (parent SV int var) -> integer
    GetDriverStrength, // 1-arg analog func (net) -> real (VCS UG Ch. 33)

    // Mixed-Signal UG App. G Verilog-SPICE VPI tasks
    A2DNode,      // 2-arg task (net, string)
    D2ANode,      // 2-arg task (net, string)
    InoutNode,    // 2-arg task (net, string)
    AddCap,       // 2-arg task (net, nonneg numeric)
    SetVolt,      // 2-arg task (net, numeric)
    SaveWaveform, // variadic task (obj [, level], ...)
    SnpsModule,   // 0-arg task ()

    // Mixed-Signal UG Ch. 3 & VCS UG Ch. 33 digital event functions (no '$' prefix)
    SnpsAbove,    // 1..4 args -> event
    SnpsCross,    // 1..5 args -> event
    SnpsAbsdelta, // 2..5 args -> event
};

SubroutineKind getSubKind(SnpsSubroutineKind kind) {
    switch (kind) {
        case SnpsSubroutineKind::ForceVolt:
        case SnpsSubroutineKind::ReleaseVolt:
        case SnpsSubroutineKind::InjectCurrent:
        case SnpsSubroutineKind::A2DNode:
        case SnpsSubroutineKind::D2ANode:
        case SnpsSubroutineKind::InoutNode:
        case SnpsSubroutineKind::AddCap:
        case SnpsSubroutineKind::SetVolt:
        case SnpsSubroutineKind::SaveWaveform:
        case SnpsSubroutineKind::SnpsModule:
            return SubroutineKind::Task;
        default:
            return SubroutineKind::Function;
    }
}

class SynopsysBuiltin final : public SystemSubroutine {
public:
    SynopsysBuiltin(std::string_view name, SnpsSubroutineKind snpsKind) :
        SystemSubroutine(std::string(name), getSubKind(snpsKind)), snpsKind(snpsKind) {}

    bool allowEmptyArgument(size_t index) const final {
        switch (snpsKind) {
            case SnpsSubroutineKind::SnpsAbove:
                return index >= 1 && index <= 3;
            case SnpsSubroutineKind::SnpsCross:
                return index >= 1 && index <= 4;
            case SnpsSubroutineKind::SnpsAbsdelta:
                return index >= 2 && index <= 4;
            default:
                return false;
        }
    }

    bool isArgUnevaluated(size_t index) const final {
        // Note: SPICE access/force calls ($snps_get_volt..$snps_inject_current) may take
        // runtime string expressions whose variables must stay evaluated for dataflow/unused
        // analysis; their continuous-net exemption is handled via isSynopsysNetArg().
        switch (snpsKind) {
            case SnpsSubroutineKind::GetDReal:
            case SnpsSubroutineKind::GetDInt:
            case SnpsSubroutineKind::GetDriverStrength:
            case SnpsSubroutineKind::A2DNode:
            case SnpsSubroutineKind::D2ANode:
            case SnpsSubroutineKind::InoutNode:
            case SnpsSubroutineKind::AddCap:
            case SnpsSubroutineKind::SetVolt:
                return index == 0;
            case SnpsSubroutineKind::SaveWaveform:
                return true;
            default:
                return false;
        }
    }

    bool isNetTargetArg(size_t index) const {
        if (index != 0)
            return false;
        switch (snpsKind) {
            case SnpsSubroutineKind::GetVolt:
            case SnpsSubroutineKind::GetVoltage:
            case SnpsSubroutineKind::GetPortCurrent:
            case SnpsSubroutineKind::ForceVolt:
            case SnpsSubroutineKind::ReleaseVolt:
            case SnpsSubroutineKind::InjectCurrent:
                return true;
            default:
                return false;
        }
    }

    bool hasOutputArgs(const Args& args) const final {
        return snpsKind == SnpsSubroutineKind::GetVolt && args.size() == 2;
    }

    const Expression& bindArgument(size_t index, const ASTContext& context,
                                   const ExpressionSyntax& syntax,
                                   const Args& prevArgs) const final {
        auto& comp = context.getCompilation();
        switch (snpsKind) {
            case SnpsSubroutineKind::GetVolt:
                if (index == 0)
                    return bindSpiceTarget(context, syntax);
                if (index == 1)
                    return Expression::bindLValue(syntax, context);
                break;

            case SnpsSubroutineKind::GetVoltage:
            case SnpsSubroutineKind::GetPortCurrent:
            case SnpsSubroutineKind::ForceVolt:
            case SnpsSubroutineKind::ReleaseVolt:
            case SnpsSubroutineKind::InjectCurrent:
                if (index == 0)
                    return bindSpiceTarget(context, syntax);
                break;

            case SnpsSubroutineKind::GetAReal:
            case SnpsSubroutineKind::GetAInt:
                if (index == 0) {
                    auto& expr = Expression::bind(syntax, context);
                    exemptHierarchicalAnalogUse(expr, context);
                    return expr;
                }
                break;

            case SnpsSubroutineKind::GetDReal:
            case SnpsSubroutineKind::GetDInt:
                if (index == 0) {
                    // Always mark instance-dependent so a top-level or mismatched instance
                    // cannot poison canonical body caching for sibling instances.
                    context.scope->noteInstanceDependent();

                    // Mixed-Signal UG Ch. 3: $snps_get_dreal/$snps_get_dint sample a
                    // variable declared in the enclosing SystemVerilog parent module.
                    auto rootIdent = extractRootIdentifier(syntax);
                    if (!rootIdent.empty()) {
                        if (auto inst = context.scope->getContainingInstance();
                            inst && inst->parentInstance) {
                            for (auto scope = inst->parentInstance->getParentScope(); scope;
                                 scope = scope->asSymbol().getParentScope()) {
                                if (auto sym = scope->find(rootIdent); sym && sym->isValue()) {
                                    if (syntax.kind == SyntaxKind::IdentifierName) {
                                        return *comp.emplace<NamedValueExpression>(
                                            sym->as<ValueSymbol>(), syntax.sourceRange());
                                    }
                                    ASTContext parentCtx(*scope, LookupLocation::max);
                                    return Expression::bind(syntax, parentCtx);
                                }
                                if (scope->asSymbol().kind == SymbolKind::InstanceBody)
                                    break;
                            }
                        }
                    }
                }
                break;

            case SnpsSubroutineKind::SaveWaveform: {
                // Arguments are: obj1 [, level1], obj2 [, level2], ...
                // where obj is net/reg/bit/module instance, and optional level follows
                // a module instance.
                if (NameSyntax::isKind(syntax.kind)) {
                    LookupResult result;
                    Lookup::name(syntax.as<NameSyntax>(), context,
                                 LookupFlags::AllowUpwardInstances, result);
                    if (result.found && !result.hasError() &&
                        result.found->kind == SymbolKind::Instance &&
                        result.found->as<InstanceSymbol>().isModule()) {
                        return ArbitrarySymbolExpression::fromSyntax(
                            comp, syntax.as<NameSyntax>(), context,
                            LookupFlags::AllowUpwardInstances);
                    }
                }
                return Expression::bind(syntax, context);
            }

            default:
                break;
        }
        (void)prevArgs;
        return Expression::bind(syntax, context);
    }

    const Type& checkArguments(const ASTContext& context, const Args& args, SourceRange range,
                               const Expression*) const final {
        auto& comp = context.getCompilation();
        const bool analog = context.flags.has(ASTFlags::Analog);
        auto hasBadArg = [&] {
            for (auto arg : args) {
                if (arg->bad())
                    return true;
            }
            return false;
        };

        switch (snpsKind) {
            case SnpsSubroutineKind::GetVolt: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 2))
                    return comp.getErrorType();
                if (args.size() == 2) {
                    // Appendix G 2-arg task form: $snps_get_volt(net, real_var)
                    if (!isNetOrPortTarget(*args[0]))
                        return badArg(context, *args[0]);
                    if (!args[1]->type->isFloating())
                        return badArg(context, *args[1]);
                    return comp.getVoidType();
                }
                if (!isValidSpiceTarget(*args[0]))
                    return badArg(context, *args[0]);
                return comp.getRealType();
            }

            case SnpsSubroutineKind::GetVoltage:
            case SnpsSubroutineKind::GetPortCurrent: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 1))
                    return comp.getErrorType();
                if (!isValidSpiceTarget(*args[0]))
                    return badArg(context, *args[0]);
                return comp.getRealType();
            }

            case SnpsSubroutineKind::ForceVolt:
            case SnpsSubroutineKind::InjectCurrent: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 2, 2))
                    return comp.getErrorType();
                if (!isValidSpiceTarget(*args[0]))
                    return badArg(context, *args[0]);
                if (!isNumericExpr(*args[1]))
                    return badArg(context, *args[1]);
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::ReleaseVolt: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 1))
                    return comp.getErrorType();
                if (!isValidSpiceTarget(*args[0]))
                    return badArg(context, *args[0]);
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::GetAReal:
            case SnpsSubroutineKind::GetAInt: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 1))
                    return comp.getErrorType();
                const bool wantReal = snpsKind == SnpsSubroutineKind::GetAReal;
                if (!isVariableRef(*args[0]) ||
                    (wantReal ? !args[0]->type->isFloating() : !isIntegralExpr(*args[0]))) {
                    return badArg(context, *args[0]);
                }

                // The variable must belong to a Verilog-A module (PrimeSim AMS UG Ch. 3).
                auto variable = args[0]->getSymbolReference();
                if (variable && !isInAnalogModule(*variable)) {
                    context.addDiag(diag::SnpsNotAnalogVariable, args[0]->sourceRange)
                        << variable->name << name;
                    return comp.getErrorType();
                }
                return wantReal ? comp.getRealType() : comp.getIntegerType();
            }

            case SnpsSubroutineKind::GetDReal:
            case SnpsSubroutineKind::GetDInt: {
                if (!analog || context.flags.has(ASTFlags::Function)) {
                    reportRestricted(context, range, "Synopsys analog system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 1))
                    return comp.getErrorType();
                const bool wantReal = snpsKind == SnpsSubroutineKind::GetDReal;
                if (!isVariableRef(*args[0]) ||
                    (wantReal ? !args[0]->type->isFloating() : !isIntegralExpr(*args[0]))) {
                    return badArg(context, *args[0]);
                }
                return wantReal ? comp.getRealType() : comp.getIntegerType();
            }

            case SnpsSubroutineKind::GetDriverStrength: {
                if (!analog || context.flags.has(ASTFlags::Function)) {
                    reportRestricted(context, range, "Synopsys analog system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1, 1))
                    return comp.getErrorType();
                if (!isNetOrPortTarget(*args[0]))
                    return badArg(context, *args[0]);
                return comp.getRealType();
            }

            case SnpsSubroutineKind::A2DNode:
            case SnpsSubroutineKind::D2ANode:
            case SnpsSubroutineKind::InoutNode: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 2, 2))
                    return comp.getErrorType();
                if (!isNetOrPortTarget(*args[0]))
                    return badArg(context, *args[0]);
                if (!isStringExpr(*args[1]))
                    return badArg(context, *args[1]);
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::AddCap:
            case SnpsSubroutineKind::SetVolt: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 2, 2))
                    return comp.getErrorType();
                if (!isNetOrPortTarget(*args[0]))
                    return badArg(context, *args[0]);
                if (!isNumericExpr(*args[1]))
                    return badArg(context, *args[1]);
                if (snpsKind == SnpsSubroutineKind::AddCap &&
                    !isNonNegativeConstant(context, *args[1])) {
                    context.addDiag(diag::SnpsArgumentNegative, args[1]->sourceRange) << name;
                    return comp.getErrorType();
                }
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::SaveWaveform: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                if (hasBadArg() || !checkArgCount(context, false, args, range, 1,
                                                  std::numeric_limits<size_t>::max())) {
                    return comp.getErrorType();
                }
                bool prevWasInstance = false;
                for (auto arg : args) {
                    if (auto arb = arg->as_if<ArbitrarySymbolExpression>();
                        arb && arb->symbol && arb->symbol->kind == SymbolKind::Instance &&
                        arb->symbol->as<InstanceSymbol>().isModule()) {
                        prevWasInstance = true;
                        continue;
                    }
                    if (isNetOrPortTarget(*arg) || isVariableRef(*arg)) {
                        prevWasInstance = false;
                        continue;
                    }
                    if (prevWasInstance && isIntegralExpr(*arg)) {
                        if (!isNonNegativeConstant(context, *arg)) {
                            context.addDiag(diag::SnpsArgumentNegative, arg->sourceRange) << name;
                            return comp.getErrorType();
                        }
                        prevWasInstance = false;
                        continue;
                    }
                    return badArg(context, *arg);
                }
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::SnpsModule: {
                if (analog) {
                    reportRestricted(context, range, "Synopsys digital system calls"sv);
                    return comp.getErrorType();
                }
                // Appendix G: $snps_module() and SPICE-on-top $snps_module(1) (Example 60).
                if (hasBadArg() || !checkArgCount(context, false, args, range, 0, 1))
                    return comp.getErrorType();
                if (args.size() == 1 && !isIntegralExpr(*args[0]))
                    return badArg(context, *args[0]);
                return comp.getVoidType();
            }

            case SnpsSubroutineKind::SnpsAbove:
            case SnpsSubroutineKind::SnpsCross:
            case SnpsSubroutineKind::SnpsAbsdelta:
                return checkEventArguments(context, args, range);
        }
        SLANG_UNREACHABLE;
    }

    ConstantValue eval(EvalContext& context, const Args&, SourceRange range,
                       const CallExpression::SystemCallInfo&) const final {
        notConst(context, range);
        return nullptr;
    }

private:
    SnpsSubroutineKind snpsKind;

    const Type& checkEventArguments(const ASTContext& context, const Args& args,
                                    SourceRange range) const {
        auto& comp = context.getCompilation();
        if (context.flags.has(ASTFlags::Analog)) {
            reportRestricted(context, range, "Synopsys digital events"sv);
            return comp.getErrorType();
        }
        if (!context.flags.has(ASTFlags::EventExpression)) {
            context.addDiag(diag::SnpsEventOutsideControl, range) << name;
            return comp.getErrorType();
        }

        size_t minArgs = snpsKind == SnpsSubroutineKind::SnpsAbsdelta ? 2 : 1;
        size_t maxArgs = snpsKind == SnpsSubroutineKind::SnpsAbove ? 4 : 5;
        for (auto arg : args) {
            if (arg->bad())
                return comp.getErrorType();
        }
        if (!checkArgCount(context, false, args, range, minArgs, maxArgs))
            return comp.getErrorType();

        // Arg 0: monitored numeric expression.
        if (!isNumericExpr(*args[0]))
            return badArg(context, *args[0]);

        auto checkNonNegTol = [&](size_t idx) -> bool {
            if (idx >= args.size() || args[idx]->kind == ExpressionKind::EmptyArgument)
                return true;
            if (!isNumericExpr(*args[idx])) {
                badArg(context, *args[idx]);
                return false;
            }
            if (!isNonNegativeConstant(context, *args[idx])) {
                context.addDiag(diag::SnpsArgumentNegative, args[idx]->sourceRange) << name;
                return false;
            }
            return true;
        };

        auto checkEnable = [&](size_t idx) -> bool {
            if (idx >= args.size() || args[idx]->kind == ExpressionKind::EmptyArgument)
                return true;
            if (!isIntegralExpr(*args[idx])) {
                badArg(context, *args[idx]);
                return false;
            }
            return true;
        };

        if (snpsKind == SnpsSubroutineKind::SnpsAbove) {
            if (!checkNonNegTol(1) || !checkNonNegTol(2) || !checkEnable(3))
                return comp.getErrorType();
        }
        else if (snpsKind == SnpsSubroutineKind::SnpsCross) {
            if (args.size() > 1 && args[1]->kind != ExpressionKind::EmptyArgument) {
                if (!isIntegralExpr(*args[1]))
                    return badArg(context, *args[1]);
                if (auto val = context.tryEval(*args[1]);
                    val.isInteger() && !val.integer().hasUnknown()) {
                    auto dir = val.integer().as<int64_t>();
                    if (!dir || (*dir != -1 && *dir != 0 && *dir != 1)) {
                        context.addDiag(diag::SnpsCrossDirection, args[1]->sourceRange);
                        return comp.getErrorType();
                    }
                }
            }
            if (!checkNonNegTol(2) || !checkNonNegTol(3) || !checkEnable(4))
                return comp.getErrorType();
        }
        else {
            // snps_absdelta(expr, delta [, time_tol [, expr_tol [, enable]]])
            if (!checkNonNegTol(1) || !checkNonNegTol(2) || !checkNonNegTol(3) || !checkEnable(4))
                return comp.getErrorType();
        }

        return comp.getType(SyntaxKind::EventType);
    }
};

} // namespace

const SystemSubroutine* findSynopsysSystemName(std::string_view name) {
    static const SynopsysBuiltin builtins[] = {
        {"$snps_get_volt"sv, SnpsSubroutineKind::GetVolt},
        {"$snps_get_voltage"sv, SnpsSubroutineKind::GetVoltage},
        {"$snps_get_port_current"sv, SnpsSubroutineKind::GetPortCurrent},
        {"$snps_force_volt"sv, SnpsSubroutineKind::ForceVolt},
        {"$snps_release_volt"sv, SnpsSubroutineKind::ReleaseVolt},
        {"$snps_inject_current"sv, SnpsSubroutineKind::InjectCurrent},
        {"$snps_get_areal"sv, SnpsSubroutineKind::GetAReal},
        {"$snps_get_aint"sv, SnpsSubroutineKind::GetAInt},
        {"$snps_get_dreal"sv, SnpsSubroutineKind::GetDReal},
        {"$snps_get_dint"sv, SnpsSubroutineKind::GetDInt},
        {"$snps_get_driver_strength"sv, SnpsSubroutineKind::GetDriverStrength},
        {"$snps_a2d_node"sv, SnpsSubroutineKind::A2DNode},
        {"$snps_d2a_node"sv, SnpsSubroutineKind::D2ANode},
        {"$snps_inout_node"sv, SnpsSubroutineKind::InoutNode},
        {"$snps_add_cap"sv, SnpsSubroutineKind::AddCap},
        {"$snps_set_volt"sv, SnpsSubroutineKind::SetVolt},
        {"$snps_save_waveform"sv, SnpsSubroutineKind::SaveWaveform},
        {"$snps_module"sv, SnpsSubroutineKind::SnpsModule},
    };
    for (auto& builtin : builtins) {
        if (name == builtin.name)
            return &builtin;
    }
    return nullptr;
}

const SystemSubroutine* findSynopsysEventBuiltin(std::string_view name) {
    static const SynopsysBuiltin events[] = {
        {"snps_above"sv, SnpsSubroutineKind::SnpsAbove},
        {"snps_cross"sv, SnpsSubroutineKind::SnpsCross},
        {"snps_absdelta"sv, SnpsSubroutineKind::SnpsAbsdelta},
    };
    for (auto& event : events) {
        if (name == event.name)
            return &event;
    }
    return nullptr;
}

bool isSynopsysNetArg(const SystemSubroutine& subroutine, size_t index) {
    // The builtins are the static objects above, so one is a SynopsysBuiltin
    // exactly when looking up its name finds it. This keeps -fno-rtti builds working.
    if (findSynopsysSystemName(subroutine.name) != &subroutine)
        return false;
    return static_cast<const SynopsysBuiltin&>(subroutine).isNetTargetArg(index);
}

} // namespace slang::ast::vams
