//------------------------------------------------------------------------------
// VamsSynopsysPackages.cpp
// Synopsys VCS AMS predefined nettype package (snps_msv_nettype_pkg),
// wreal resolution variants, and predefined converter port rules
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "VamsElaboration.h"

#include "slang/ast/ASTContext.h"
#include "slang/ast/Compilation.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/MemberSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/PortSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/SymbolBuilders.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/NetType.h"
#include "slang/ast/vams/VamsCompilation.h"
#include "slang/ast/vams/VamsSymbols.h"
#include "slang/diagnostics/VamsDiags.h"

namespace slang::ast::vams {

namespace {

const auto NL = SourceLocation::NoLocation;

// The front end's placeholder values for the real X and Z states, which a
// simulator represents its own way; `wrealXState and `wrealZState name these
// constants rather than repeating the values.
constexpr double SynopsysRealX = -1.0e308;
constexpr double SynopsysRealZ = -1.0e307;

struct StructFieldSpec {
    std::string_view name;
    const Type* type;
};

const TypeAliasType& addStructTypedef(Compilation& comp, PackageSymbol& pkg, std::string_view name,
                                      int systemId, std::initializer_list<StructFieldSpec> specs) {
    ASTContext ctx(pkg, LookupLocation::max);
    auto structType = comp.emplace<UnpackedStructType>(comp, NL, ctx);
    structType->systemId = systemId;

    uint64_t bitOffset = 0;
    uint64_t bitstreamWidth = 0;
    SmallVector<const FieldSymbol*> fields;
    for (auto& spec : specs) {
        auto field = comp.emplace<FieldSymbol>(spec.name, NL, bitOffset, (uint32_t)fields.size());
        field->setType(*spec.type);
        structType->addMember(*field);
        fields.push_back(field);

        bitOffset += spec.type->getSelectableWidth();
        bitstreamWidth += spec.type->getBitstreamWidth();
    }
    structType->selectableWidth = bitOffset;
    structType->bitstreamWidth = bitstreamWidth;
    structType->fields = fields.copy(comp);

    auto alias = comp.emplace<TypeAliasType>(name, NL);
    alias->targetType.setType(*structType);
    pkg.addMember(*alias);
    return *alias;
}

const SubroutineSymbol& addResolutionFunction(Compilation& comp, PackageSymbol& pkg,
                                              std::string_view name, const Type& dataType) {
    MethodBuilder builder(comp, name, dataType, SubroutineKind::Function);
    // Clear MethodFlags::BuiltIn so user nettypes can also reference these resolution functions.
    builder.symbol.flags = MethodFlags::None;
    auto& driversType = *comp.emplace<DynamicArrayType>(dataType);
    builder.addArg("drivers"sv, driversType, ArgumentDirection::In);
    pkg.addMember(builder.symbol);
    // Pre-initialize the empty body before Compilation::freeze() so AnalysisManager
    // can inspect resolution functions without allocating on a frozen BumpAllocator.
    (void)builder.symbol.getBody();
    return builder.symbol;
}

const NetType& addNetType(Compilation& comp, PackageSymbol& pkg, std::string_view name,
                          const Type& dataType, const SubroutineSymbol* resolver) {
    auto nt = comp.emplace<NetType>(NetType::UserDefined, name, dataType, resolver);
    pkg.addMember(*nt);
    return *nt;
}

bool isInSynopsysMsvPackage(const NetType& netType) {
    auto& canonical = netType.getCanonicalNetType();
    auto parent = canonical.getParentScope();
    if (!parent || !parent->getCompilation().hasSynopsysAmsCompat())
        return false;
    auto& sym = parent->asSymbol();
    return sym.kind == SymbolKind::Package && sym.name == "snps_msv_nettype_pkg"sv;
}

bool isWrealVariantName(std::string_view name) {
    return name == "wreal1driver"sv || name == "wreal4state"sv || name == "wrealavg"sv ||
           name == "wrealmax"sv || name == "wrealmin"sv || name == "wrealsum"sv;
}

bool isLogicConverterNetTypeName(std::string_view name) {
    // VCS User Guide Ch. 33 Predefined Converter Modules table:
    // logic <-> {wreal*, voltage_r, current_r, th_wire, v_wire_*}.
    // Note: r_wire and i_wire do not have predefined logic converters.
    if (isWrealVariantName(name))
        return true;
    return name == "voltage_r"sv || name == "current_r"sv || name == "th_wire"sv ||
           name == "v_wire_4state"sv || name == "v_wire_avg"sv || name == "v_wire_max"sv ||
           name == "v_wire_min"sv || name == "v_wire_one"sv || name == "v_wire_sum"sv;
}

bool matchesRealConverterShape(const Type& a, const Type& b) {
    if (a.getCanonicalType().kind != SymbolKind::FixedSizeUnpackedArrayType) {
        return b.getCanonicalType().kind != SymbolKind::FixedSizeUnpackedArrayType &&
               a.isFloating() && b.isFloating();
    }
    if (b.getCanonicalType().kind != SymbolKind::FixedSizeUnpackedArrayType ||
        a.getFixedRange().width() != b.getFixedRange().width()) {
        return false;
    }
    return matchesRealConverterShape(*a.getArrayElementType(), *b.getArrayElementType());
}

bool matchesLogicConverterShape(const Type& convType, const Type& logicType) {
    if (convType.getCanonicalType().kind != SymbolKind::FixedSizeUnpackedArrayType)
        return logicType.isScalar() && logicType.isIntegral();
    if (!logicType.isArray() || !logicType.hasFixedRange() ||
        convType.getFixedRange().width() != logicType.getFixedRange().width()) {
        return false;
    }
    return matchesLogicConverterShape(*convType.getArrayElementType(),
                                      *logicType.getArrayElementType());
}

const NetSymbol* getNetSym(const Symbol* symbol) {
    return symbol ? symbol->as_if<NetSymbol>() : nullptr;
}

const NetSymbol* getPortNetSym(const PortSymbol& port) {
    if (port.internalSymbol)
        return getNetSym(port.internalSymbol);
    if (auto expr = port.getInternalExpr())
        return getNetSym(expr->getSymbolReference());
    return nullptr;
}

const Expression& unwrapPortExpr(const Expression& expr) {
    const Expression* cur = &expr;
    if (auto assign = cur->as_if<AssignmentExpression>(); assign && assign->isLValueArg())
        cur = &assign->left();
    if (auto conv = cur->as_if<ConversionExpression>(); conv && conv->isImplicit())
        cur = &conv->operand();
    return *cur;
}

bool isBuiltinLogicNet(const NetSymbol* net) {
    return net && net->netType.isBuiltIn() && !isGround(*net) &&
           getNetDomain(*net) == DisciplineDomain::Discrete;
}

bool isBuiltinLogicExpr(const Expression& expr) {
    if (auto net = getNetSym(expr.getSymbolReference()))
        return isBuiltinLogicNet(net);
    if (auto concat = expr.as_if<ConcatenationExpression>()) {
        return std::ranges::all_of(concat->operands(),
                                   [](auto op) { return isBuiltinLogicExpr(*op); });
    }
    if (auto conv = expr.as_if<ConversionExpression>(); conv && conv->isImplicit())
        return isBuiltinLogicExpr(conv->operand());
    return true;
}

bool isValidConverterPair(const Compilation& comp, const NetSymbol* internalNet,
                          const Type& internalType, const NetSymbol* externalNet,
                          const Expression& externalExpr) {
    if (!comp.hasSynopsysAmsCompat())
        return false;

    const Type& externalType = *externalExpr.type;
    const bool intWreal = internalNet && isWreal(*internalNet);
    const bool extWreal = externalNet && isWreal(*externalNet);
    const bool intVariant = internalNet && isSynopsysWrealVariant(internalNet->netType);
    const bool extVariant = externalNet && isSynopsysWrealVariant(externalNet->netType);

    // 1. wreal <-> wreal* (VCS UG Ch. 33 wreal_to_wreal*, wreal*_to_wreal). There is
    //    no converter between two different variants, and VCS reports an error when
    //    it finds no converter of the right types.
    if ((intWreal && extVariant) || (extWreal && intVariant))
        return matchesRealConverterShape(internalType, externalType);

    // 2. logic <-> {wreal*, voltage_r, current_r, th_wire, v_wire_*}
    //    (VCS UG Ch. 33 Predefined Converter Modules).
    const bool intConv = internalNet && isSynopsysConverterNetType(internalNet->netType);
    const bool extConv = externalNet && isSynopsysConverterNetType(externalNet->netType);

    if (intConv &&
        (externalNet ? isBuiltinLogicNet(externalNet) : isBuiltinLogicExpr(externalExpr)))
        return matchesLogicConverterShape(internalType, externalType);

    if (extConv && (!internalNet || isBuiltinLogicNet(internalNet)))
        return matchesLogicConverterShape(externalType, internalType);

    return false;
}

} // namespace

const PackageSymbol& createSynopsysMsvPackage(Compilation& comp) {
    // Mixed-Signal Simulation User Guide Appendix E & VCS User Guide Ch. 33:
    // Predefined snps_msv_nettype_pkg package with 17 nettypes, 4 struct types,
    // 16 resolution functions, and realX / realZ state constants.
    auto pkg = comp.emplace<PackageSymbol>(comp, "snps_msv_nettype_pkg"sv, NL,
                                           comp.getWireNetType(), VariableLifetime::Static);

    auto& realType = comp.getRealType();
    auto& logicType = comp.getLogicType();

    // Real X/Z state constants matching `wrealXState and `wrealZState (VCS UG Ch. 33).
    auto addRealConst = [&](std::string_view name, double value) {
        auto param = comp.emplace<ParameterSymbol>(name, NL, /* isLocal */ true,
                                                   /* isPort */ false);
        param->setType(realType);
        param->setValue(comp, ConstantValue(real_t(value)), /* needsCoercion */ false);
        pkg->addMember(*param);
    };
    addRealConst("realX"sv, SynopsysRealX);
    addRealConst("realZ"sv, SynopsysRealZ);

    // 4 predefined struct types (use high systemIds like std::process::state).
    // Note: r_wiret's single real field name 'r' is inferred (VCS UG Ch. 33 specifies
    // a single real member without naming the field).
    constexpr int BaseSystemId = INT32_MAX - 4096;
    auto& rWireT = addStructTypedef(comp, *pkg, "r_wiret"sv, BaseSystemId, {{"r"sv, &realType}});
    auto& iWireT = addStructTypedef(comp, *pkg, "i_wiret"sv, BaseSystemId + 1,
                                    {{"i"sv, &realType}, {"active"sv, &logicType}});
    auto& thWireT =
        addStructTypedef(comp, *pkg, "th_wiret"sv, BaseSystemId + 2,
                         {{"vth"sv, &realType}, {"rth"sv, &realType}, {"active"sv, &logicType}});
    auto& vWireT = addStructTypedef(comp, *pkg, "v_wiret"sv, BaseSystemId + 3,
                                    {{"v"sv, &realType}, {"active"sv, &logicType}});

    // 16 resolution functions (IEEE 1800 6.6.7 signature).
    auto& rfSumOfDrivers = addResolutionFunction(comp, *pkg, "rf_sum_of_drivers"sv, realType);
    auto& rf1Driver = addResolutionFunction(comp, *pkg, "rf_1_driver"sv, realType);
    auto& wrealRfDef = addResolutionFunction(comp, *pkg, "wreal_rf_def"sv, realType);
    auto& wrealRf4State = addResolutionFunction(comp, *pkg, "wreal_rf_4state"sv, realType);
    auto& wrealRfAvg = addResolutionFunction(comp, *pkg, "wreal_rf_avg"sv, realType);
    auto& wrealRfMax = addResolutionFunction(comp, *pkg, "wreal_rf_max"sv, realType);
    auto& wrealRfMin = addResolutionFunction(comp, *pkg, "wreal_rf_min"sv, realType);
    auto& wrealRfSum = addResolutionFunction(comp, *pkg, "wreal_rf_sum"sv, realType);

    auto& iWireRf = addResolutionFunction(comp, *pkg, "i_wire_rf"sv, iWireT);
    auto& thWireRf = addResolutionFunction(comp, *pkg, "th_wire_rf"sv, thWireT);

    auto& vWireRf4State = addResolutionFunction(comp, *pkg, "v_wire_rf_4state"sv, vWireT);
    auto& vWireRfAvg = addResolutionFunction(comp, *pkg, "v_wire_rf_avg"sv, vWireT);
    auto& vWireRfMax = addResolutionFunction(comp, *pkg, "v_wire_rf_max"sv, vWireT);
    auto& vWireRfMin = addResolutionFunction(comp, *pkg, "v_wire_rf_min"sv, vWireT);
    auto& vWireRfOne = addResolutionFunction(comp, *pkg, "v_wire_rf_one"sv, vWireT);
    auto& vWireRfSum = addResolutionFunction(comp, *pkg, "v_wire_rf_sum"sv, vWireT);

    // 17 predefined nettypes (Mixed-Signal UG Appendix E).
    addNetType(comp, *pkg, "i_wire"sv, iWireT, &iWireRf);
    addNetType(comp, *pkg, "r_wire"sv, rWireT, nullptr); // single-driver, no resolution function
    addNetType(comp, *pkg, "current_r"sv, realType, &rfSumOfDrivers);
    addNetType(comp, *pkg, "voltage_r"sv, realType, &rf1Driver);
    addNetType(comp, *pkg, "wreal1driver"sv, realType, &wrealRfDef);
    addNetType(comp, *pkg, "wreal4state"sv, realType, &wrealRf4State);
    addNetType(comp, *pkg, "wrealavg"sv, realType, &wrealRfAvg);
    addNetType(comp, *pkg, "wrealmax"sv, realType, &wrealRfMax);
    addNetType(comp, *pkg, "wrealmin"sv, realType, &wrealRfMin);
    addNetType(comp, *pkg, "wrealsum"sv, realType, &wrealRfSum);
    addNetType(comp, *pkg, "th_wire"sv, thWireT, &thWireRf);
    addNetType(comp, *pkg, "v_wire_4state"sv, vWireT, &vWireRf4State);
    addNetType(comp, *pkg, "v_wire_avg"sv, vWireT, &vWireRfAvg);
    addNetType(comp, *pkg, "v_wire_max"sv, vWireT, &vWireRfMax);
    addNetType(comp, *pkg, "v_wire_min"sv, vWireT, &vWireRfMin);
    addNetType(comp, *pkg, "v_wire_one"sv, vWireT, &vWireRfOne);
    addNetType(comp, *pkg, "v_wire_sum"sv, vWireT, &vWireRfSum);

    return *pkg;
}

void noteWrealResolution(Diagnostic& diag, const NetType& netType, const Compilation& compilation) {
    if (compilation.hasSynopsysAmsCompat() &&
        &netType == &compilation.getNetType(parsing::TokenKind::WRealKeyword)) {
        diag.addNote(diag::NoteWrealResolution, diag.location);
    }
}

bool isSimulatorResolver(const SubroutineSymbol& subroutine) {
    auto scope = subroutine.getParentScope();
    return scope && &scope->asSymbol() == scope->getCompilation().getSynopsysMsvPackage();
}

const NetType* findSynopsysWreal(const Scope& scope, std::string_view name) {
    auto& comp = scope.getCompilation();
    if (name != "wreal"sv || !comp.hasSynopsysAmsCompat())
        return nullptr;
    return &comp.getNetType(parsing::TokenKind::WRealKeyword);
}

const SubroutineSymbol* findSynopsysWrealResolver(const Compilation& comp,
                                                  std::string_view option) {
    // VCS UG Ch. 33, Table 75: each -wreal value corresponds to a wreal nettype;
    // the guide spells 4state also as res_4state.
    static constexpr std::pair<std::string_view, std::string_view> functions[] = {
        {"res_def"sv, "wreal_rf_def"sv},       {"4state"sv, "wreal_rf_4state"sv},
        {"res_4state"sv, "wreal_rf_4state"sv}, {"res_avg"sv, "wreal_rf_avg"sv},
        {"res_max"sv, "wreal_rf_max"sv},       {"res_min"sv, "wreal_rf_min"sv},
        {"res_sum"sv, "wreal_rf_sum"sv}};

    auto pkg = comp.getSynopsysMsvPackage();
    auto it = std::ranges::find(functions, option,
                                &std::pair<std::string_view, std::string_view>::first);
    if (!pkg || it == std::end(functions))
        return nullptr;

    auto symbol = pkg->find(it->second);
    return symbol ? symbol->as_if<SubroutineSymbol>() : nullptr;
}

bool isSynopsysWrealVariant(const NetType& netType) {
    return isInSynopsysMsvPackage(netType) &&
           isWrealVariantName(netType.getCanonicalNetType().name);
}

bool isSynopsysConverterNetType(const NetType& netType) {
    return isInSynopsysMsvPackage(netType) &&
           isLogicConverterNetTypeName(netType.getCanonicalNetType().name);
}

bool isSynopsysConverterConnection(const PortSymbol& port, const Expression& expr) {
    auto scope = port.getParentScope();
    if (!scope)
        return false;
    auto& comp = scope->getCompilation();
    if (!comp.hasSynopsysAmsCompat())
        return false;

    auto& actual = unwrapPortExpr(expr);
    auto internalNet = getPortNetSym(port);
    auto externalNet = getNetSym(actual.getSymbolReference());
    return isValidConverterPair(comp, internalNet, port.getType(), externalNet, actual);
}

const Type* checkSynopsysConverterPort(const PortSymbol* port, const Type& expected,
                                       const Expression& actual, const ASTContext& context) {
    if (!port || actual.bad() || expected.isError())
        return nullptr;

    auto& comp = context.getCompilation();
    if (!comp.hasSynopsysAmsCompat())
        return nullptr;

    auto internalNet = getPortNetSym(*port);
    auto externalNet = getNetSym(actual.getSymbolReference());
    if (isValidConverterPair(comp, internalNet, expected, externalNet, actual))
        return actual.type;

    return nullptr;
}

} // namespace slang::ast::vams
