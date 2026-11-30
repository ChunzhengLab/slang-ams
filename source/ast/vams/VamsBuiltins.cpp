//------------------------------------------------------------------------------
// VamsBuiltins.cpp
// Verilog-AMS math, analog operators, events, and system subroutines
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"
#include <cmath>
#include <limits>

#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/syntax/AllSyntax.h"

namespace slang::ast::vams {

using namespace parsing;
using namespace syntax;

namespace {

enum class ArgumentKind {
    Unspecified,
    Numeric,
    Integer,
    String,
    Vector,
    VectorOrFile,
    Tolerance,
    PotentialAccess,
    BranchAccess,
    LimitingFunction,
    Parameter,
    Port,
    Any
};
using enum ArgumentKind;

enum class Usage { Math, Operator, Runtime, KernelQuery, Event, Task, BindingQuery };
using enum Usage;

constexpr size_t Variadic = std::numeric_limits<size_t>::max();

struct Signature {
    std::string_view name;
    Usage usage;
    size_t required;
    size_t maximum;
    std::array<ArgumentKind, 6> kinds = {};
    ArgumentKind variadic = Numeric;
    bool optionalEmpty = false;
};

std::optional<SymbolKind> namedSymbolKind(ArgumentKind kind) {
    switch (kind) {
        case Tolerance:
            return SymbolKind::Nature;
        case LimitingFunction:
            return SymbolKind::Subroutine;
        case Port:
            return SymbolKind::Net;
        default:
            return std::nullopt;
    }
}

const PortSymbol* boundPort(const Expression& expr, const Scope& scope) {
    auto instance = scope.getContainingInstance();
    auto symbol = expr.getSymbolReference();
    if (!instance || !symbol)
        return nullptr;

    for (auto member : instance->getPortList()) {
        if (auto port = member->as_if<PortSymbol>(); port && port->internalSymbol == symbol)
            return port;
    }
    return nullptr;
}

bool isNumericVector(const Type& type) {
    auto element = type.getArrayElementType();
    return type.isUnpackedArray() && element && element->isNumeric();
}

class VamsBuiltin final : public SystemSubroutine {
public:
    explicit VamsBuiltin(Signature signature) :
        SystemSubroutine(std::string(signature.name),
                         signature.usage == Task ? SubroutineKind::Task : SubroutineKind::Function),
        signature(signature) {}

    bool allowEmptyArgument(size_t index) const final {
        return signature.optionalEmpty && index >= signature.required && index < signature.maximum;
    }

    const Expression& bindArgument(size_t index, const ASTContext& context,
                                   const ExpressionSyntax& syntax, const Args&) const final {
        auto& comp = context.getCompilation();
        auto kind = argumentKind(index);
        // These arguments name a nature, a function, or the net of a port rather
        // than compute a value.
        if (auto symbolKind = namedSymbolKind(kind);
            symbolKind && syntax.kind == SyntaxKind::IdentifierName) {
            auto name = syntax.as<IdentifierNameSyntax>().identifier.valueText();
            auto symbol = Lookup::unqualified(*context.scope, name);
            if (symbol && symbol->kind == *symbolKind) {
                return *comp.emplace<ArbitrarySymbolExpression>(*context.scope, *symbol,
                                                                comp.getVoidType(), nullptr,
                                                                syntax.sourceRange());
            }
        }

        if ((kind == Vector || kind == VectorOrFile) &&
            syntax.kind == SyntaxKind::AssignmentPatternExpression) {
            auto array = comp.emplace<DynamicArrayType>(comp.getRealType());
            return Expression::bindRValue(*array, syntax, {}, context);
        }

        if (signature.usage == Event && context.flags.has(ASTFlags::EventExpression)) {
            // Monitored event arguments are evaluated in the continuous context [7.3.5].
            auto argContext = context;
            argContext.flags |= ASTFlags::Analog;
            argContext.flags &= ~ASTFlags::EventExpression;
            return Expression::bind(syntax, argContext);
        }
        return Expression::bind(syntax, context);
    }

    const Type& checkArguments(const ASTContext& context, const Args& args, SourceRange range,
                               const Expression*) const final {
        auto& comp = context.getCompilation();
        auto usage = signature.usage;
        const bool analog = context.flags.has(ASTFlags::Analog);
        const bool analogStepEvent = name == "initial_step" || name == "final_step";
        if (!analog && usage != Math && usage != KernelQuery &&
            (usage != Event || analogStepEvent)) {
            reportRestricted(context, range, "analog builtins"sv);
            return comp.getErrorType();
        }
        if ((usage == Operator || usage == Event) &&
            context.flags.has(ASTFlags::AnalogInitial | ASTFlags::Function)) {
            reportRestricted(context, range,
                             usage == Event ? "analog events"sv : "analog operators"sv);
            return comp.getErrorType();
        }
        if (usage == Event && !context.flags.has(ASTFlags::EventExpression)) {
            context.addDiag(diag::AnalogEventOutsideControl, range) << name;
            return comp.getErrorType();
        }
        if (!checkArgCount(context, false, args, range, signature.required, signature.maximum))
            return comp.getErrorType();

        for (size_t i = 0; i < args.size(); i++) {
            auto& arg = *args[i];
            if (arg.kind == ExpressionKind::EmptyArgument)
                continue;
            if (!validArgument(argumentKind(i), arg, *context.scope))
                return badArg(context, arg);
        }

        if (usage == Event) {
            if (!analog) {
                for (auto arg : args)
                    checkContinuousExpression(*arg, *context.scope);
            }
            return comp.getType(SyntaxKind::EventType);
        }
        if (usage == Task)
            return comp.getVoidType();
        if (usage == BindingQuery || name == "analysis")
            return comp.getIntType();
        if (name == "$simparam$str")
            return comp.getStringType();
        return comp.getRealType();
    }

    ConstantValue eval(EvalContext& context, const Args& args, SourceRange range,
                       const CallExpression::SystemCallInfo& call) const final {
        if (signature.usage == BindingQuery) {
            bool bound;
            if (name == "$param_given") {
                bound = args[0]->getSymbolReference()->as<ParameterSymbol>().isOverridden();
            }
            else {
                auto port = boundPort(*args[0], *call.scope);
                auto body = call.scope->getContainingInstance();
                auto connection = port && body && body->parentInstance
                                      ? body->parentInstance->getPortConnection(*port)
                                      : nullptr;
                bound = connection && connection->getExpression();
            }
            return SVInt(32, uint64_t(bound), true);
        }

        // Without a simulator, a supplied default is the elaboration value [9.15].
        if (name == "$simparam" && args.size() == 2)
            return args[1]->eval(context).convertToReal();

        if (signature.usage != Math) {
            notConst(context, range);
            return nullptr;
        }

        auto arg = args[0]->eval(context).convertToReal();
        if (!arg)
            return nullptr;
        auto value = arg.real();
        if (name == "abs")
            return real_t(std::abs(value));
        if (name == "ln1p")
            return real_t(std::log1p(value));
        if (name == "expm1")
            return real_t(std::expm1(value));

        auto rhs = args[1]->eval(context).convertToReal();
        if (!rhs)
            return nullptr;
        return real_t(name == "min" ? std::min(value, rhs.real()) : std::max(value, rhs.real()));
    }

private:
    Signature signature;

    ArgumentKind argumentKind(size_t index) const {
        if (index < signature.kinds.size() && signature.kinds[index] != Unspecified)
            return signature.kinds[index];
        return signature.variadic;
    }

    static bool validArgument(ArgumentKind kind, const Expression& arg, const Scope& scope) {
        auto symbol = arg.getSymbolReference();
        switch (kind) {
            case Unspecified:
                SLANG_UNREACHABLE;
            case Numeric:
                return arg.type->isFloating() ||
                       (arg.type->isIntegral() && !arg.isImplicitString());
            case Integer:
                return arg.type->isIntegral() && !arg.isImplicitString();
            case String:
                return arg.type->isString() || arg.isImplicitString();
            case Vector:
                return isNumericVector(*arg.type);
            case VectorOrFile:
                return arg.type->isString() || arg.isImplicitString() || isNumericVector(*arg.type);
            case Tolerance:
                return arg.type->isNumeric() || (symbol && symbol->kind == SymbolKind::Nature);
            case PotentialAccess: {
                auto access = arg.as_if<BranchAccessExpression>();
                return access && access->quantity == PotentialOrFlow::Potential;
            }
            case BranchAccess:
                return arg.kind == ExpressionKind::BranchAccess;
            case LimitingFunction:
                return arg.type->isString() || arg.isImplicitString() ||
                       (symbol && symbol->kind == SymbolKind::Subroutine);
            case Parameter:
                return symbol && symbol->kind == SymbolKind::Parameter &&
                       symbol->getParentScope() == scope.getContainingInstance();
            case Port:
                return boundPort(arg, scope) != nullptr;
            case Any:
                return true;
        }
        SLANG_UNREACHABLE;
    }
};

} // namespace

const SystemSubroutine* findSystemName(std::string_view name, const ASTContext& context) {
    auto state = context.getCompilation().getVamsStateIfPresent();
    if (!context.flags.has(ASTFlags::Analog) && !(state && state->hasGlobals())) {
        auto instance = context.scope->getContainingInstance();
        if (!instance || !isConnectModule(instance->getDefinition()))
            return nullptr;
    }
    return findBuiltin(name, context);
}

const SystemSubroutine* findBuiltin(std::string_view name, const ASTContext& context) {
    // Share the existing math implementations, including their constant evaluation.
    using Name = KnownSystemName;
    static constexpr std::pair<std::string_view, Name> mathAliases[] = {
        {"ln", Name::Ln},       {"log", Name::Log10},   {"exp", Name::Exp},
        {"sqrt", Name::Sqrt},   {"floor", Name::Floor}, {"ceil", Name::Ceil},
        {"sin", Name::Sin},     {"cos", Name::Cos},     {"tan", Name::Tan},
        {"asin", Name::Asin},   {"acos", Name::Acos},   {"atan", Name::Atan},
        {"sinh", Name::Sinh},   {"cosh", Name::Cosh},   {"tanh", Name::Tanh},
        {"asinh", Name::Asinh}, {"acosh", Name::Acosh}, {"atanh", Name::Atanh},
        {"pow", Name::Pow},     {"atan2", Name::Atan2}, {"hypot", Name::Hypot},
    };
    for (auto [alias, system] : mathAliases) {
        if (name == alias)
            return context.getCompilation().getSystemSubroutine(system);
    }

    // [4.3], [4.5], [4.6], [5.10], [9]. Unspecified argument kinds are numeric.
    static const VamsBuiltin builtins[] = {
        VamsBuiltin({"abs", Math, 1, 1}),
        VamsBuiltin({"min", Math, 2, 2}),
        VamsBuiltin({"max", Math, 2, 2}),
        VamsBuiltin({"expm1", Math, 1, 1}),
        VamsBuiltin({"ln1p", Math, 1, 1}),
        VamsBuiltin({"ddt", Operator, 1, 2, {Numeric, Tolerance}}),
        VamsBuiltin({"ddx", Operator, 2, 2, {Numeric, PotentialAccess}}),
        VamsBuiltin({"idt", Operator, 1, 4, {Numeric, Numeric, Integer, Tolerance}, Numeric, true}),
        VamsBuiltin({"idtmod",
                     Operator,
                     1,
                     5,
                     {Numeric, Numeric, Numeric, Numeric, Tolerance},
                     Numeric,
                     true}),
        VamsBuiltin({"absdelay", Operator, 2, 3}),
        VamsBuiltin({"transition", Operator, 1, 5, {}, Numeric, true}),
        VamsBuiltin({"slew", Operator, 1, 3, {}, Numeric, true}),
        VamsBuiltin({"last_crossing", Operator, 1, 2, {Numeric, Integer}}),
        VamsBuiltin({"limexp", Operator, 1, 1}),
        VamsBuiltin({"laplace_nd", Operator, 3, 4, {Numeric, Vector, Vector}}),
        VamsBuiltin({"laplace_np", Operator, 3, 4, {Numeric, Vector, Vector}}),
        VamsBuiltin({"laplace_zd", Operator, 3, 4, {Numeric, Vector, Vector}}),
        VamsBuiltin({"laplace_zp", Operator, 3, 4, {Numeric, Vector, Vector}}),
        VamsBuiltin({"zi_nd", Operator, 4, 6, {Numeric, Vector, Vector}, Numeric, true}),
        VamsBuiltin({"zi_np", Operator, 4, 6, {Numeric, Vector, Vector}, Numeric, true}),
        VamsBuiltin({"zi_zd", Operator, 4, 6, {Numeric, Vector, Vector}, Numeric, true}),
        VamsBuiltin({"zi_zp", Operator, 4, 6, {Numeric, Vector, Vector}, Numeric, true}),
        VamsBuiltin({"ac_stim", Operator, 0, 3, {String, Numeric, Numeric}, Numeric, true}),
        VamsBuiltin({"white_noise", Operator, 1, 2, {Numeric, String}}),
        VamsBuiltin({"flicker_noise", Operator, 2, 3, {Numeric, Numeric, String}}),
        VamsBuiltin({"noise_table", Operator, 1, 2, {VectorOrFile, String}}),
        VamsBuiltin({"noise_table_log", Operator, 1, 2, {VectorOrFile, String}}),
        VamsBuiltin({"analysis", Runtime, 1, Variadic, {String}, String}),
        VamsBuiltin(
            {"cross", Event, 1, 5, {Numeric, Integer, Numeric, Numeric, Integer}, Numeric, true}),
        VamsBuiltin({"above", Event, 1, 4, {Numeric, Numeric, Numeric, Integer}, Numeric, true}),
        VamsBuiltin({"timer", Event, 1, 4, {Numeric, Numeric, Numeric, Integer}, Numeric, true}),
        VamsBuiltin({"absdelta",
                     Event,
                     2,
                     5,
                     {Numeric, Numeric, Numeric, Numeric, Integer},
                     Numeric,
                     true}),
        VamsBuiltin({"initial_step", Event, 0, Variadic, {}, String}),
        VamsBuiltin({"final_step", Event, 0, Variadic, {}, String}),
        VamsBuiltin({"$temperature", KernelQuery, 0, 0}),
        VamsBuiltin({"$vt", KernelQuery, 0, 1}),
        VamsBuiltin({"$abstime", KernelQuery, 0, 0}),
        VamsBuiltin({"$simparam", KernelQuery, 1, 2, {String, Numeric}}),
        VamsBuiltin({"$simparam$str", KernelQuery, 1, 1, {String}}),
        VamsBuiltin({"$simprobe", Runtime, 2, 3, {String, String, Numeric}}),
        VamsBuiltin({"$param_given", BindingQuery, 1, 1, {Parameter}}),
        VamsBuiltin({"$port_connected", BindingQuery, 1, 1, {Port}}),
        VamsBuiltin({"$mfactor", KernelQuery, 0, 0}),
        VamsBuiltin({"$xposition", KernelQuery, 0, 0}),
        VamsBuiltin({"$yposition", KernelQuery, 0, 0}),
        VamsBuiltin({"$angle", KernelQuery, 0, 0}),
        VamsBuiltin({"$hflip", KernelQuery, 0, 0}),
        VamsBuiltin({"$vflip", KernelQuery, 0, 0}),
        VamsBuiltin({"$limit", Operator, 1, Variadic, {BranchAccess, LimitingFunction}}),
        VamsBuiltin({"$discontinuity", Task, 0, 1, {Integer}}),
        VamsBuiltin({"$bound_step", Task, 1, 1}),
        VamsBuiltin({"$realfreq", Runtime, 0, 0}),
        VamsBuiltin({"$debug", Task, 1, Variadic, {String}, Any}),
    };

    for (auto& builtin : builtins) {
        if (name == builtin.name)
            return &builtin;
    }
    return findConnectBuiltin(name);
}

} // namespace slang::ast::vams
