//------------------------------------------------------------------------------
// VamsBuiltins.cpp
// Verilog-AMS math, analog operators, events, and system subroutines
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "../FmtHelpers.h"
#include "VamsElaboration.h"
#include <charconv>
#include <cmath>
#include <limits>
#include <numeric>

#include "slang/ast/Compilation.h"
#include "slang/ast/EvalContext.h"
#include "slang/ast/SystemSubroutine.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/MiscExpressions.h"
#include "slang/ast/expressions/Operator.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/vams/VamsAccess.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/diagnostics/NumericDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/LexerFacts.h"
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

enum class Usage { Math, Operator, Runtime, KernelQuery, Event, Task, BindingQuery, Table };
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

    if (auto port = symbol->as_if<PortSymbol>())
        return port->getParentScope() == instance ? port : nullptr;

    for (auto member : instance->getPortList()) {
        if (auto port = member->as_if<PortSymbol>(); port && port->internalSymbol == symbol)
            return port;
    }
    return nullptr;
}

bool isLocalBindingParameter(const Expression& expr, const Scope& scope) {
    auto symbol = expr.getSymbolReference();
    if (!symbol || symbol->kind != SymbolKind::Parameter || expr.kind != ExpressionKind::NamedValue)
        return false;

    for (auto current = &scope; current; current = current->asSymbol().getParentScope()) {
        auto kind = current->asSymbol().kind;
        if (kind == SymbolKind::InstanceBody || kind == SymbolKind::Paramset)
            return symbol->getParentScope() == current;
    }
    return false;
}

bool isParameterGiven(const ParameterSymbol& parameter) {
    if (parameter.isOverridden())
        return true;

    // Typed parameters can have an evaluated defparam value in the override tree
    // without a replacement initializer on the parameter symbol.
    auto body = parameter.getParentScope()->asSymbol().as_if<InstanceBodySymbol>();
    if (body && body->hierarchyOverrideNode) {
        const auto& overrides = body->hierarchyOverrideNode->paramOverrides;
        auto override = overrides.find(parameter.getSyntax());
        return override != overrides.end() && override->second.defparam;
    }
    return false;
}

bool isNumericVector(const Type& type) {
    auto element = type.getArrayElementType();
    return type.isUnpackedArray() && element && element->isNumeric();
}

bool isArrayLiteral(const ExpressionSyntax& syntax) {
    if (auto paren = syntax.as_if<ParenthesizedExpressionSyntax>())
        return isArrayLiteral(*paren->expression);
    return syntax.kind == SyntaxKind::AssignmentPatternExpression ||
           syntax.kind == SyntaxKind::ConcatenationExpression;
}

bool isTableControl(std::string_view control) {
    auto trim = [](std::string_view text) {
        auto first = text.find_first_not_of(" \t");
        if (first == std::string_view::npos)
            return text.substr(text.size());
        return text.substr(first, text.find_last_not_of(" \t") - first + 1);
    };

    if (auto separator = control.find(';'); separator != std::string_view::npos) {
        auto selector = trim(control.substr(separator + 1));
        control = control.substr(0, separator);
        unsigned column = 0;
        auto end = selector.data() + selector.size();
        auto result = std::from_chars(selector.data(), end, column);
        if (result.ec != std::errc{} || result.ptr != end || column == 0)
            return false;
    }

    while (!control.empty()) {
        auto comma = control.find(',');
        auto field = trim(control.substr(0, comma));
        if (!field.empty() &&
            std::string_view("ID123").find(field.front()) != std::string_view::npos) {
            field.remove_prefix(1);
        }
        if (field.size() > 2 || field.find_first_not_of("CLE") != std::string_view::npos)
            return false;
        if (comma == std::string_view::npos)
            break;
        control.remove_prefix(comma + 1);
    }
    return true;
}

bool isTableString(const Expression& expr, const ASTContext& context) {
    if (!expr.isImplicitString())
        return false;
    if (auto symbol = expr.getSymbolReference(); symbol && symbol->kind == SymbolKind::Parameter)
        return true;
    return bool(context.tryEval(expr));
}

// Verilog-AMS probabilistic distribution functions [9.13].
class DistributionFunction final : public SystemSubroutine {
public:
    enum class Bounds { None, Increasing, Positive };
    enum class Nominal { IntegerZero, RealZero, First, Second, Midpoint };

    DistributionFunction(std::string_view name, size_t required, Nominal nominal,
                         Bounds bounds = Bounds::None) :
        SystemSubroutine(std::string(name), SubroutineKind::Function), required(required),
        nominal(nominal), bounds(bounds) {}

    const Expression& bindArgument(size_t index, const ASTContext& context,
                                   const ExpressionSyntax& syntax, const Args&) const final {
        auto& arg = Expression::bind(syntax, context);
        if (index == 0 && !arg.bad() && arg.type->isIntegral() &&
            !allowsParamsetStatistics(context, false)) {
            auto symbol = arg.getSymbolReference();
            if (symbol && VariableSymbol::isKind(symbol->kind))
                return Expression::bindLValue(syntax, context);
        }
        return arg;
    }

    bool hasOutputArgs(const Args& args) const final {
        auto assignment = args.empty() ? nullptr : args.front()->as_if<AssignmentExpression>();
        return assignment && assignment->isLValueArg();
    }

    const Type& checkArguments(const ASTContext& context, const Args& args, SourceRange range,
                               const Expression*) const final {
        auto& comp = context.getCompilation();
        const bool arandom = required == 0;
        const size_t maximum = arandom ? 1 : required;
        const bool qualified = args.size() == maximum + 1 && hasMonteCarloQualifier(*args.back()) &&
                               allowsParamsetStatistics(context, true);
        if (!checkArgCount(context, false, args, range, required, maximum + size_t(qualified)))
            return comp.getErrorType();
        auto inputs = args.first(args.size() - size_t(qualified));

        if (!args.empty()) {
            auto& seed = *args.front();
            if (!seed.type->isIntegral() || seed.isImplicitString() ||
                (!hasOutputArgs(args) && !isConstantSeed(seed, context))) {
                context.addDiag(diag::VamsDistributionSeed, seed.sourceRange);
                return comp.getErrorType();
            }
        }

        for (auto arg : inputs.subspan(inputs.empty() ? 0 : 1)) {
            if (!arg->type->isNumeric() || arg->isImplicitString())
                return badArg(context, *arg);
            if (bounds == Bounds::Positive) {
                auto value = tryEvalNumber(context, *arg);
                if (value && !(*value > 0.0)) {
                    context.addDiag(diag::ValueMustBePositive, arg->sourceRange);
                    return comp.getErrorType();
                }
            }
        }

        if (bounds == Bounds::Increasing) {
            auto start = tryEvalNumber(context, *args[1]);
            auto end = tryEvalNumber(context, *args[2]);
            if (start && end && !(*start < *end)) {
                context.addDiag(diag::VamsDistributionBounds, args[2]->sourceRange);
                return comp.getErrorType();
            }
        }
        return arandom ? comp.getIntType() : comp.getRealType();
    }

    ConstantValue eval(EvalContext& context, const Args& args, SourceRange range,
                       const CallExpression::SystemCallInfo& call) const final {
        const size_t maximum = required == 0 ? 1 : required;
        // A qualifier can only survive binding in a paramset or a companion initializer.
        const bool qualified = args.size() > maximum;
        if (!qualified &&
            !allowsParamsetStatistics(ASTContext(*call.scope, LookupLocation::max), false)) {
            notConst(context, range);
            return nullptr;
        }

        SmallVector<double, 3> values;
        for (auto arg : args.first(args.size() - size_t(qualified))) {
            auto value = arg->eval(context);
            if (!value)
                return nullptr;
            if (value.isInteger() && value.integer().hasUnknown()) {
                context.addDiag(diag::VamsDistributionSeed, arg->sourceRange);
                return nullptr;
            }
            values.push_back(value.convertToReal().real());
        }

        // Elaboration uses deterministic nominal values. Sampling is a simulator operation.
        switch (nominal) {
            case Nominal::IntegerZero:
                return SVInt(32, 0, true);
            case Nominal::RealZero:
                return real_t(0.0);
            case Nominal::First:
                return real_t(values[1]);
            case Nominal::Second:
                return real_t(values[2]);
            case Nominal::Midpoint:
                return real_t(std::midpoint(values[1], values[2]));
        }
        SLANG_UNREACHABLE;
    }

private:
    size_t required;
    Nominal nominal;
    Bounds bounds;

    static bool hasMonteCarloQualifier(const Expression& arg) {
        auto literal = arg.as_if<StringLiteral>();
        return literal && (literal->getValue() == "global" || literal->getValue() == "instance");
    }

    static bool isConstantSeed(const Expression& seed, const ASTContext& context) {
        if (auto symbol = seed.getSymbolReference();
            symbol && symbol->kind == SymbolKind::Parameter)
            return true;
        return context.tryEval(seed).isInteger();
    }

    static std::optional<double> tryEvalNumber(const ASTContext& context, const Expression& arg) {
        auto value = context.tryEval(arg);
        if (value.isInteger() && value.integer().hasUnknown())
            return std::nullopt;
        if (auto real = value.convertToReal())
            return real.real();
        return std::nullopt;
    }
};

const SystemSubroutine* findDistributionFunction(std::string_view name) {
    using enum DistributionFunction::Bounds;
    using enum DistributionFunction::Nominal;
    static const DistributionFunction functions[] = {
        {"$arandom", 0, IntegerZero},
        {"$rdist_uniform", 3, Midpoint, Increasing},
        {"$rdist_normal", 3, First},
        {"$rdist_exponential", 2, First, Positive},
        {"$rdist_poisson", 2, First, Positive},
        {"$rdist_chi_square", 2, First, Positive},
        {"$rdist_t", 2, RealZero, Positive},
        {"$rdist_erlang", 3, Second, Positive},
    };
    for (auto& function : functions) {
        if (function.name == name)
            return &function;
    }
    return nullptr;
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
        auto argKind = argumentKind(index);
        if (argKind == Port && syntax.kind == SyntaxKind::IdentifierName) {
            auto identifier = syntax.as<IdentifierNameSyntax>().identifier;
            if (auto instance = context.scope->getContainingInstance()) {
                auto port = instance->findPort(identifier.valueText());
                if (port && port->kind == SymbolKind::Port) {
                    // Only the presence of a connection is needed, even when this
                    // query is used to determine the port's type or width.
                    return *comp.emplace<ArbitrarySymbolExpression>(*context.scope, *port,
                                                                    comp.getVoidType(), nullptr,
                                                                    syntax.sourceRange());
                }
            }
        }
        // These arguments name a nature, a function, or the net of a port rather
        // than compute a value.
        if (auto symbolKind = namedSymbolKind(argKind);
            symbolKind && syntax.kind == SyntaxKind::IdentifierName) {
            auto argName = syntax.as<IdentifierNameSyntax>().identifier.valueText();
            auto symbol = Lookup::unqualified(*context.scope, argName);
            if (symbol && symbol->kind == *symbolKind) {
                return *comp.emplace<ArbitrarySymbolExpression>(*context.scope, *symbol,
                                                                comp.getVoidType(), nullptr,
                                                                syntax.sourceRange());
            }
        }

        if ((argKind == Vector || argKind == VectorOrFile ||
             (signature.usage == Table && index != 0)) &&
            isArrayLiteral(syntax)) {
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
        if (usage == Table)
            return checkTableArguments(context, args, range);

        const bool analog = context.flags.has(ASTFlags::Analog);
        const bool analogStepEvent = name == "initial_step" || name == "final_step";
        const bool elaborationQuery = usage == BindingQuery &&
                                      context.flags.has(ASTFlags::ElaborationConstant);
        if (!analog && !elaborationQuery && usage != Math && usage != KernelQuery &&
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

        if (name == "$limit" && args.size() > 1) {
            auto symbol = args[1]->getSymbolReference();
            if (auto subroutine = symbol ? symbol->as_if<SubroutineSymbol>() : nullptr;
                subroutine && std::ranges::any_of(subroutine->getArguments(), [](auto formal) {
                    return formal->direction != ArgumentDirection::In;
                })) {
                context.addDiag(diag::VamsLimitOutputArgument, args[1]->sourceRange);
                return comp.getErrorType();
            }
        }

        if (name == "$bound_step") {
            auto value = context.tryEval(*args[0]).convertToReal();
            if (value && value.real() < 0.0) {
                context.addDiag(diag::VamsBoundStepNegative, args[0]->sourceRange);
                return comp.getErrorType();
            }
        }

        if (usage == Event) {
            if (!analog) {
                for (auto arg : args)
                    checkContinuousExpression(*arg, *context.scope);
            }
            return comp.getType(SyntaxKind::EventType);
        }
        if (usage == Task) {
            if (name == "$fdebug" && !FmtHelpers::checkDisplayArgs(context, args.subspan(1)))
                return comp.getErrorType();
            return comp.getVoidType();
        }
        if (usage == BindingQuery) {
            context.scope->noteInstanceDependent();
            return comp.getIntType();
        }
        if (name == "analysis")
            return comp.getIntType();
        if (usage == Math)
            return mathResultType(comp, args);
        if (name == "$simparam$str")
            return comp.getStringType();
        return comp.getRealType();
    }

    ConstantValue eval(EvalContext& context, const Args& args, SourceRange range,
                       const CallExpression::SystemCallInfo& call) const final {
        if (signature.usage == BindingQuery) {
            bool bound;
            if (name == "$param_given") {
                bound = isParameterGiven(args[0]->getSymbolReference()->as<ParameterSymbol>());
            }
            else {
                auto port = boundPort(*args[0], *call.scope);
                auto body = call.scope->getContainingInstance();
                auto connection = port && body && body->parentInstance
                                      ? body->parentInstance->getPortConnection(*port)
                                      : nullptr;
                bound = connection && connection->hasExplicitConnection();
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

        auto arg = args[0]->eval(context);
        if (!arg)
            return nullptr;
        auto op = mathName();
        auto& type = mathResultType(call.scope->getCompilation(), args);
        if (type.isIntegral()) {
            auto lhs = type.coerceValue(arg).integer();
            if (op == "abs") {
                if (!lhs.isSigned())
                    return lhs;
                auto zero = SVInt(lhs.getBitWidth(), 0, true);
                return SVInt::conditional(SVInt(lhs > zero), lhs, -lhs);
            }
            auto rhs = args[1]->eval(context);
            if (!rhs)
                return nullptr;
            auto converted = type.coerceValue(rhs).integer();
            auto condition = op == "min" ? lhs < converted : lhs > converted;
            return SVInt::conditional(SVInt(condition), lhs, converted);
        }

        auto value = arg.convertToReal().real();
        if (op == "abs")
            return real_t(std::abs(value));
        if (op == "ln1p")
            return real_t(std::log1p(value));
        if (op == "expm1")
            return real_t(std::expm1(value));

        auto rhs = args[1]->eval(context).convertToReal();
        if (!rhs)
            return nullptr;
        return real_t(op == "min" ? (value < rhs.real() ? value : rhs.real())
                                  : (value > rhs.real() ? value : rhs.real()));
    }

private:
    Signature signature;

    std::string_view mathName() const {
        std::string_view spelling = name;
        return spelling.starts_with('$') ? spelling.substr(1) : spelling;
    }

    const Type& mathResultType(Compilation& comp, Args args) const {
        auto op = mathName();
        auto left = args.front()->type;
        if (left->isIntegral()) {
            if (op == "abs")
                return *left;
            if ((op == "min" || op == "max") && args[1]->type->isIntegral())
                return *OpInfo::binaryType(comp, left, args[1]->type, false);
        }
        return comp.getRealType();
    }

    ArgumentKind argumentKind(size_t index) const {
        if (index < signature.kinds.size() && signature.kinds[index] != Unspecified)
            return signature.kinds[index];
        return signature.variadic;
    }

    const Type& checkTableArguments(const ASTContext& context, Args args, SourceRange range) const {
        auto& comp = context.getCompilation();
        if (!checkArgCount(context, false, args, range, 2, Variadic))
            return comp.getErrorType();

        // The first nonnumeric argument starts the data source [9.21].
        size_t inputs = 0;
        while (inputs < args.size() && validArgument(Numeric, *args[inputs], *context.scope))
            inputs++;
        if (!inputs)
            return badArg(context, *args.front());

        auto source = args.subspan(inputs);
        if (source.size() > 1 && source.back()->isImplicitString()) {
            const auto& control = *source.back();
            if (!isTableString(control, context)) {
                context.addDiag(diag::VamsTableControl, control.sourceRange);
                return comp.getErrorType();
            }
            if (auto value = context.tryEval(control)) {
                auto text = value.convertToStr();
                if (!text.isString() || !isTableControl(text.str())) {
                    context.addDiag(diag::VamsTableControl, control.sourceRange);
                    return comp.getErrorType();
                }
            }
            source = source.first(source.size() - 1);
        }

        if (source.size() == 1) {
            auto& data = *source.front();
            auto element = data.type->getArrayElementType();
            if (isTableString(data, context) ||
                (data.type->isUnpackedArray() && element && isNumericVector(*element))) {
                return comp.getRealType();
            }
        }
        else if (source.size() > inputs && std::ranges::all_of(source, [](auto arg) {
                     return isNumericVector(*arg->type);
                 })) {
            return comp.getRealType();
        }

        context.addDiag(diag::VamsTableData, range);
        return comp.getErrorType();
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
                return isLocalBindingParameter(arg, scope);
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
    // Synopsys VCS AMS system tasks/functions are available in pure SV/Verilog
    // as well as Verilog-AMS when --compat synopsys-ams is enabled.
    if (context.getCompilation().hasSynopsysAmsCompat()) {
        if (auto snps = findSynopsysSystemName(name))
            return snps;
    }

    // The Verilog-AMS system functions exist in designs with Verilog-AMS source,
    // also in their digital code, as for a wreal model without any discipline. A
    // SystemVerilog design keeps its unknown-name diagnostics for these names.
    if (!hasVamsSource(context.getCompilation()))
        return nullptr;
    return findBuiltin(name, context);
}

const SystemSubroutine* findBuiltin(std::string_view name, const ASTContext& context) {
    if (auto function = findDistributionFunction(name))
        return function;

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
        VamsBuiltin({"$table_model", Table, 2, Variadic}),
        VamsBuiltin({"abs", Math, 1, 1}),
        VamsBuiltin({"min", Math, 2, 2}),
        VamsBuiltin({"max", Math, 2, 2}),
        VamsBuiltin({"expm1", Math, 1, 1}),
        VamsBuiltin({"ln1p", Math, 1, 1}),
        VamsBuiltin({"$abs", Math, 1, 1}),
        VamsBuiltin({"$min", Math, 2, 2}),
        VamsBuiltin({"$max", Math, 2, 2}),
        VamsBuiltin({"$expm1", Math, 1, 1}),
        VamsBuiltin({"$ln1p", Math, 1, 1}),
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
        VamsBuiltin({"$limit", Operator, 1, Variadic, {BranchAccess, LimitingFunction}}),
        VamsBuiltin({"$discontinuity", Task, 0, 1, {Integer}}),
        VamsBuiltin({"$bound_step", Task, 1, 1}),
        VamsBuiltin({"$realfreq", Runtime, 0, 0}),
        VamsBuiltin({"$debug", Task, 1, Variadic, {String}, Any}),
        VamsBuiltin({"$fdebug", Task, 1, Variadic, {Integer}, Any, true}),
    };

    for (auto& builtin : builtins) {
        if (name == builtin.name)
            return &builtin;
    }

    static const auto systemParameters = [] {
        auto names = LexerFacts::getVamsSystemParameterNames();
        std::vector<std::unique_ptr<const VamsBuiltin>> functions;
        functions.reserve(names.size());
        for (auto parameter : names)
            functions.push_back(
                std::make_unique<const VamsBuiltin>(Signature{parameter, KernelQuery, 0, 0}));
        return functions;
    }();
    for (auto& parameter : systemParameters) {
        if (name == parameter->name)
            return parameter.get();
    }
    return findConnectBuiltin(name);
}

} // namespace slang::ast::vams
