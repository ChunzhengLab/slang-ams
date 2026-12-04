//------------------------------------------------------------------------------
//! @file VamsElaboration.h
//! @brief Internal hooks that connect elaboration to Verilog-AMS semantics
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <utility>

#include "slang/ast/Statement.h"
#include "slang/parsing/Token.h"
#include "slang/syntax/SyntaxFwd.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/util/Function.h"
#include "slang/util/SmallVector.h"

namespace slang::syntax {
template<typename T>
class SyntaxList;
struct DeclaratorSyntax;
struct ExpressionSyntax;
struct PortReferenceSyntax;
} // namespace slang::syntax

namespace slang::analysis {
class AnalysisContext;
class DriverTracker;
} // namespace slang::analysis

namespace slang::ast {
enum class ASTFlags : uint64_t;
class Compilation;
class ASTContext;
class Scope;
struct HierarchyOverrideNode;
struct LookupResult;
class Type;
class Symbol;
class NatureSymbol;
class DisciplineSymbol;
class ValueSymbol;
class HierarchicalValueExpression;
class BranchSymbol;
class ConnectRulesSymbol;
class NetSymbol;
class NetType;
class ParameterSymbol;
class ParameterBuilder;
class PackageSymbol;
class ParamsetSymbol;
class InstanceBodySymbol;
class InstanceSymbol;
enum class SymbolKind : int;
class ProceduralBlockSymbol;
class ContinuousAssignSymbol;
class PortSymbol;
class DefinitionSymbol;
class ASTSerializer;
class Expression;
class SubroutineSymbol;
class FormalArgumentSymbol;
class SystemSubroutine;
class Statement;
class TimingControl;
} // namespace slang::ast

/// Elaboration reaches Verilog-AMS semantics through exactly two kinds of seams,
/// both implemented in VamsElaboration.cpp:
///
/// - One member per core class, called from the default branch of that class's
///   syntax dispatch: Scope::addVamsMembers, Expression::createVams, and
///   Statement::bindVams.
/// - The point checks declared below, called where an AMS construct can appear
///   inside otherwise ordinary syntax.
///
/// Constructs without semantics yet are reported with diag::VamsNotYetSupported
/// instead of being silently accepted or elaborated as something else.
namespace slang::ast::vams {

inline void diagnose(const auto&) {
}
void diagnose(const NatureSymbol& symbol);
void diagnose(const DisciplineSymbol& symbol);
void diagnose(const NetSymbol& symbol);
void diagnose(const BranchSymbol& symbol);
void diagnose(const ConnectRulesSymbol& symbol);
void diagnose(const ParameterSymbol& symbol);
void diagnose(const SubroutineSymbol& symbol);

/// Checks domain and value rules in procedural blocks and continuous assignments [7.3].
void diagnose(const ProceduralBlockSymbol& block);
void diagnose(const ContinuousAssignSymbol& assignment);

/// Checks continuous statements and monitored event arguments [7.3.1–7.3.5].
/// Records the context in which a module variable is assigned [7.2.2].
void noteVariableAssignment(const ValueSymbol& symbol, const ASTContext& context,
                            SourceRange range);

/// Records a hierarchical variable reference for checking after elaboration [6.7.1].
void noteHierarchicalVariable(const HierarchicalValueExpression& expr, const ASTContext& context);

/// Exempts a hierarchical reference inside a Synopsys analog-read builtin ($snps_get_areal/aint)
/// from the LRM 6.7.1 hierarchical analog variable error.
void exemptHierarchicalAnalogUse(const Expression& expr, const ASTContext& context);

/// Checks variable domains after elaborating every referenced instance.
void checkVariableDomains(Compilation& compilation);

/// Lint checks that need the whole elaborated design: continuous nets whose
/// potential nothing determines, branches between a net and itself, and named
/// branches that nothing accesses.
void lintDesign(Compilation& compilation);

/// Checks for continuous nets in expressions evaluated in the digital domain [7.3].
void checkDigitalBody(const Statement& body, const Scope& scope);
void checkContinuousBody(const Statement& body, const Scope& scope);
void checkContinuousExpression(const Expression& expr, const Scope& scope);

/// Selects the context of a signal event operand [7.3.4–7.3.5].
ASTContext signalEventContext(const syntax::ExpressionSyntax& syntax, const ASTContext& context);

Expression& bindAccess(std::string_view name, const syntax::ArgumentListSyntax* arguments,
                       SourceRange range, const ASTContext& context);
Expression& bindNatureAttribute(const syntax::NatureAttributeReferenceSyntax& syntax,
                                const ASTContext& context);
Statement& bindContribution(const syntax::StatementSyntax& syntax, const ASTContext& context);
const PortSymbol* resolvePortBranch(const syntax::NameSyntax& name, const ASTContext& context,
                                    SmallVectorBase<const syntax::ElementSelectSyntax*>& selectors,
                                    const NetSymbol** portAlias = nullptr);

const SystemSubroutine* findBuiltin(std::string_view name, const ASTContext& context);

/// Finds the Verilog-AMS system function or task for a system name that
/// SystemVerilog doesn't know [9]. Compilations without Verilog-AMS
/// declarations keep SystemVerilog's behavior.
const SystemSubroutine* findSystemName(std::string_view name, const ASTContext& context);

/// Finds Synopsys VCS AMS system tasks/functions ($snps_*) and digital event
/// functions (snps_above/cross/absdelta) when --compat synopsys-ams is active.
const SystemSubroutine* findSynopsysSystemName(std::string_view name);
const SystemSubroutine* findSynopsysEventBuiltin(std::string_view name);

/// True if argument @a index of @a subroutine names a net/SPICE target without
/// performing a digital logic read (used to exempt continuous nets in DigitalNetChecks
/// while keeping runtime string expressions evaluated by dataflow analysis).
bool isSynopsysNetArg(const SystemSubroutine& subroutine, size_t index);

/// Builds the predefined Synopsys VCS snps_msv_nettype_pkg package.
const PackageSymbol& createSynopsysMsvPackage(Compilation& compilation);

/// Under Synopsys compatibility, notes on a diagnostic about several drivers of a
/// wreal net that --wreal gives wreal a resolution function (VCS UG Ch. 33).
void noteWrealResolution(Diagnostic& diag, const NetType& netType, const Compilation& compilation);

/// Whether a function is a resolution function of the built-in
/// snps_msv_nettype_pkg, which the simulator computes and which has no constant
/// value in the front end.
bool isSimulatorResolver(const SubroutineSymbol& subroutine);

/// Whether a symbol is a wreal net named by an SV source under Synopsys
/// compatibility: VCS accepts wreal in Verilog and SystemVerilog (VCS UG Ch. 33).
const NetType* findSynopsysWreal(const Scope& scope, std::string_view name);

/// The resolution function of snps_msv_nettype_pkg that VCS's -wreal option
/// names, such as wreal_rf_sum for res_sum, or nullptr for an empty option.
const SubroutineSymbol* findSynopsysWrealResolver(const Compilation& compilation,
                                                  std::string_view option);

/// True if netType is one of the 6 Synopsys wreal resolution nettypes.
bool isSynopsysWrealVariant(const NetType& netType);

/// True if netType has a predefined Synopsys logic converter (VCS UG Ch. 33).
bool isSynopsysConverterNetType(const NetType& netType);

/// True if this port connection is bridged by a predefined Synopsys converter module.
bool isSynopsysConverterConnection(const PortSymbol& port, const Expression& expr);

/// Returns the connection target type if a predefined Synopsys converter applies,
/// or nullptr otherwise.
const Type* checkSynopsysConverterPort(const PortSymbol* port, const Type& expected,
                                       const Expression& actual, const ASTContext& context);

/// Whether two natures or disciplines from different compilation units are the
/// same declaration, from a header that each unit includes. Such repeats are
/// not redefinitions [3.13.1].
bool isSameDeclaration(const Compilation& compilation, const Symbol& first, const Symbol& second);

bool isAnalogFunction(const syntax::SyntaxNode& function);
/// Rejects a second direction declaration for the same analog function argument [4.7.1].
bool checkAnalogArgumentDirection(const Scope& scope, parsing::Token name,
                                  std::span<const FormalArgumentSymbol* const> preceding);
bool checkAnalogCall(const SubroutineSymbol& function, const ASTContext& context,
                     SourceRange range);
/// Creates a non-ANSI port for a net that has a discipline but no direction
/// declaration. The LRM requires one [6.5.2.2], yet its own examples and real
/// models omit it, and tools take such a port as inout; so does this, with a
/// pedantic warning. Returns nullptr for any other port without a direction.
PortSymbol* createUndirectedPort(const Scope& scope, std::string_view externalName,
                                 SourceLocation externalLoc,
                                 const syntax::PortReferenceSyntax& syntax);

/// Reports a construct that is not allowed where it appears, such as an analog
/// operator in an analog function or a contribution statement in digital code.
void reportRestricted(const ASTContext& context, SourceRange range, std::string_view what);

/// Binds a statement that analog code treats specially: a for loop over a genvar,
/// which is unrolled [5.9.3]. Also checks the restrictions on statements in
/// analog functions. Returns nullptr for statements that bind as usual.
const Statement* bindAnalogStatement(const syntax::StatementSyntax& syntax,
                                     const ASTContext& context,
                                     Statement::StatementContext& stmtCtx);

/// Unrolls an analog for loop over a genvar [5.9.3]; see VamsLoops.cpp.
const Statement& bindGenvarLoop(const syntax::ForLoopStatementSyntax& loop,
                                const ASTContext& context, Statement::StatementContext& stmtCtx);
bool checkAnalogTiming(const syntax::TimingControlSyntax& syntax, const ASTContext& context);
bool checkAnalogVariable(const Symbol& symbol, const ASTContext& context, SourceRange range);
Expression* bindMissingCall(const syntax::NameSyntax& name,
                            const syntax::InvocationExpressionSyntax* invocation,
                            const ASTContext& context);

struct DisciplineType {
    const DisciplineSymbol* discipline = nullptr;
    const syntax::DataTypeSyntax* syntax = nullptr;
    explicit operator bool() const { return discipline != nullptr; }
};

DisciplineType findDiscipline(const Scope& scope, const syntax::DataTypeSyntax& syntax);

/// Finds the discipline of an explicit net port and preserves its range syntax [6.5.2.2].
DisciplineType findPortDiscipline(const Scope& scope, const syntax::NetPortHeaderSyntax& header);
void setDiscipline(NetSymbol& net, DisciplineType type);
bool addDisciplineNets(const Scope& scope, const syntax::DataDeclarationSyntax& syntax,
                       const Symbol* symbol, SmallVectorBase<const NetSymbol*>& results);
bool mergeNetDeclaration(const Scope& scope, const Symbol& symbol);

/// Whether an element of an assignment pattern is null, as in the nodeset
/// '{2.3, 4.5, , 6.0} of an analog bus [3.6.3.2].
bool isNullPatternElement(const syntax::ExpressionSyntax& syntax);

/// Checks the nodeset a discipline declaration gives a net [3.6.3.2], and returns
/// its value: a real, or for a bus an unpacked array whose bad elements stand for
/// null ones. Empty if it is invalid.
ConstantValue checkNodeset(const Scope& scope, const NetSymbol& net,
                           const DisciplineSymbol& discipline,
                           const syntax::ExpressionSyntax& nodeset);

/// The nodeset that the net's own discipline declaration gives it, if any.
const syntax::ExpressionSyntax* findNodeset(const NetSymbol& net);

/// Checks that a continuous-domain input port connects to a signal rather than to
/// an expression [6.2.2].
void checkPortConnection(const PortSymbol* port, const Expression& actual,
                         const ASTContext& context);

/// Gives a port declared with a type, like `output reg o;`, the discipline of a
/// separate discipline declaration of the same name [6.5.2.2].
void applyPortDiscipline(const Scope& scope, const Symbol& symbol,
                         const syntax::PortHeaderSyntax& header);
const Type* resolveNetType(const Symbol& symbol, const ASTContext& context,
                           const syntax::SyntaxList<syntax::VariableDimensionSyntax>* dimensions);
/// True if a separate port direction declaration applies to a wreal net.
bool isWrealPortNet(const Symbol& symbol);

/// Forms the real element type and optional fixed range of a wreal net [3.7].
const Type& resolveWrealType(const NetSymbol& net, const ASTContext& context,
                             const syntax::SyntaxList<syntax::VariableDimensionSyntax>* dimensions);

/// Checks the discrete discipline requirement for real nets [3.7, 6.5.3].
void diagnoseWreal(const NetSymbol& net);

/// Checks or adjusts the expected type for a port connection involving a real net [3.7].
const Type& checkWrealPort(const PortSymbol* port, const Type& expected, const Expression& actual,
                           const ASTContext& context);

/// Whether the design declares real nets or ports [3.7].
bool hasWrealNets(const Compilation& compilation);

/// Resolves real net groups and revisits instances that cannot use their cached body [3.7].
void revisitWrealInstances(Compilation& compilation,
                           function_ref<bool(const InstanceBodySymbol&)> wasVisited,
                           function_ref<void(const InstanceSymbol&)> visit);

/// Whether the body must be analyzed at its actual site for real net collapse [3.7].
bool requiresUniqueWrealBody(const InstanceBodySymbol& body);

/// True when this port just connects two segments of one real net [3.7].
bool isCollapsedWrealPort(const PortSymbol& port);

/// A real net has no driver from an absent or invalid port connection [3.7].
bool isUndrivenWrealPort(const PortSymbol& port);

/// Returns the effective wreal nettype for a discrete wire or tri segment, if any [3.7].
const NetType* getCollapsedWrealType(const NetSymbol& net);

/// Tests if a range of the net is connected to wreal through a port [3.7].
bool isCollapsedWrealDriver(const NetSymbol& net, std::pair<uint64_t, uint64_t> bounds);

/// Checks single-driver overlap across segments of the same real net [3.7].
void checkCollapsedWrealDrivers(const Compilation& compilation,
                                const analysis::DriverTracker& tracker,
                                analysis::AnalysisContext& context);

/// True when the VAMS real-net rules supersede SV nettype matching on this port.
bool isWrealConnection(const PortSymbol& port, const Expression& actual);

/// Whether the module, interface, or program around a scope comes from a source
/// file parsed as Verilog-AMS.
bool isInVamsSource(const Scope& scope);

/// Checks that a continuous assignment in Verilog-AMS source drives only nets, as
/// IEEE 1364-2005, which Verilog-AMS extends, requires [A.6.1 net_assignment].
void checkContinuousAssignment(const Expression& assignment, const ASTContext& context);

/// Checks that a continuous assignment or a real net's initializer connects real values [3.7].
void checkWrealAssignment(const Expression& assignment, const ASTContext& context);
void checkWrealInitializer(const Symbol& symbol, const Expression& initializer,
                           const ASTContext& context);

/// Checks that a variable's initializer in Verilog-AMS source is a constant
/// expression [A.2.2.1 real_type, variable_type].
void checkVariableInitializer(const Symbol& symbol, const Expression& initializer,
                              const ASTContext& context);

void serializeNet(const NetSymbol& net, ASTSerializer& serializer);

/// Binds driver_update events on discrete nets in connect modules [9.22.5].
TimingControl* bindDriverUpdate(parsing::Token edge, const Expression& signal,
                                const Expression* condition, const ASTContext& context,
                                SourceRange range);

/// Finds driver access and analog node alias system functions [9.20, 9.22–9.23].
const SystemSubroutine* findConnectBuiltin(std::string_view name);

/// The port net of a module body with the given name, if an $analog_port_alias
/// call in the body may make it an alias of another port [9.20].
const NetSymbol* findAnalogPortAlias(const InstanceBodySymbol& body, std::string_view name);

/// Checks that alias calls occur under constant conditional guards [9.20].
void checkAnalogAliasGuards(const Statement& body, const Scope& scope);

/// The net that an $analog_node_alias or $analog_port_alias call makes its
/// first argument an alias of [9.20], with the instance it is in when the path
/// names one; both are nullptr if the call is not such a call or the path
/// names no net.
struct AliasTarget {
    const NetSymbol* net = nullptr;
    const InstanceSymbol* instance = nullptr;
};
AliasTarget findAliasTarget(const CallExpression& call);

/// Parameter value ranges (from / exclude) belong to the parameter declaration
/// rather than to its value. Returns the value expression without them.
const syntax::ExpressionSyntax& stripValueRanges(const syntax::ExpressionSyntax& expr);

bool isParameterAlias(syntax::SyntaxKind kind);
const Symbol* elaborateParameterAlias(const Scope& scope, const syntax::SyntaxNode& syntax);
std::string_view canonicalParameterName(const DefinitionSymbol* definition, std::string_view name);

/// Checks Verilog-AMS restrictions on parameter string conversions [3.4.1].
bool checkParameterStringConversion(const Symbol& symbol, const Expression& initializer,
                                    const Type& type, const ASTContext& context, bool isOverride);

/// Restricts parameter aliases to override syntax [3.4.7].
bool checkParameterAliasReference(const Symbol& symbol, const syntax::SyntaxNode* reference,
                                  const Scope& scope, LookupResult& result);

/// Diagnoses two spellings used to override one parameter [3.4.7].
bool checkParameterOverrideAliases(const Scope& scope, std::string_view name, parsing::Token first,
                                   parsing::Token second);

/// Whether this definition can accept a named hierarchical system parameter [6.3.6].
bool acceptsSystemParameter(const DefinitionSymbol* definition, std::string_view name);

/// Returns the canonical name if a defparam lookup selected an implicit AMS parameter [6.3.6].
std::string_view implicitSystemParameterName(const Symbol& target);

/// Resolves a defparam's system-identifier target through the ordinary instance path lookup.
bool lookupSystemParameterDefparam(const syntax::NameSyntax& name, const ASTContext& context,
                                   LookupResult& result);

/// Binds and checks a specified system parameter value [9.18].
const Expression& bindSystemParameterOverride(std::string_view name,
                                              const syntax::ExpressionSyntax& expr,
                                              const ASTContext& context);

/// Diagnoses use of different spellings for the same parameter in defparam statements [3.4.7].
bool checkParameterDefparamAliases(const Scope& scope, std::string_view canonicalName,
                                   const syntax::SyntaxNode& earlier,
                                   const syntax::SyntaxNode& later);

/// Binds instance-level overrides before diagnostic caching can skip this body [6.3.6].
void finalizeSystemParameterOverrides(const InstanceBodySymbol& body);

/// Serializes instance-level system parameter overrides [6.3.6].
void serializeSystemParameterOverrides(const InstanceBodySymbol& body, ASTSerializer& serializer);

/// Returns true for AMS statements that have no child statements.
bool isLeafStatement(syntax::SyntaxKind kind);

// Paramsets [6.4].

/// Registers an overloadable paramset declaration in the compilation-wide namespace.
void declareParamset(Scope& scope, const syntax::ParamSetDeclarationSyntax& syntax);

/// Paramsets are looked up through the compilation-wide overload set.
bool canLookupInScope(SymbolKind kind);

/// Checks a paramset declaration's associated definition.
void diagnose(const ParamsetSymbol& symbol);

/// The selected module, paramset scope and parameter assignments for one instance.
struct ParamsetBinding {
    const DefinitionSymbol* module = nullptr;
    const ParamsetSymbol* scope = nullptr;
    const ASTContext* context = nullptr;
    SmallVector<std::pair<std::string_view, const syntax::ExpressionSyntax*>> assignments;
    SmallVector<std::pair<std::string_view, const syntax::NamedParamAssignmentSyntax*>>
        systemParameterAssignments;
};

/// Checks whether an instantiation names an overloadable paramset [6.4.2].
bool isParamsetInstantiation(const syntax::HierarchyInstantiationSyntax& syntax,
                             const ASTContext& context);

/// Selects the paramset for an instance, including overrides of this array element.
ParamsetBinding selectParamset(const syntax::HierarchyInstantiationSyntax& syntax,
                               const syntax::HierarchicalInstanceSyntax& instance,
                               const ASTContext& context, const HierarchyOverrideNode* overrides);

/// Applies selected paramset assignments in the paramset scope instead of the caller's scope.
void applyParamsetBinding(ParameterBuilder& builder, const ParamsetBinding& binding);

/// Materializes instance-specific paramset metadata from a selected parameter scope.
ParamsetSymbol* cloneParamset(const ParamsetSymbol* selected);

/// Binds the selected paramset's statements and effective outputs once the module is elaborated.
void finalizeParamset(const InstanceBodySymbol& module);

/// Allows hierarchical references to local parameters in paramset constant expressions [6.4.1].
bool isParamsetLocalConstant(const Symbol& symbol, const ASTContext& context);

/// Rejects defparam statements in or under a paramset instance [6.3.1].
bool checkParamsetDefparam(const ASTContext& context, SourceRange range);

const InstanceSymbol* lookupParamsetDefparam(const syntax::NameSyntax& name,
                                             const ASTContext& context, LookupResult& result);

/// Checks whether elaboration can use a nominal statistical value [6.4.1].
bool allowsParamsetStatistics(const ASTContext& context, bool hasMonteCarloQualifier);

/// Serializes the selected paramset scope alongside the associated module instance.
void serializeParamset(const InstanceBodySymbol& module, ASTSerializer& serializer);

/// Binds a dot reference to an output of the module associated with the containing paramset.
Expression& bindParamsetOutput(const syntax::ParamsetOutputReferenceSyntax& syntax,
                               const ASTContext& context);

} // namespace slang::ast::vams
