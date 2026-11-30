//------------------------------------------------------------------------------
//! @file VamsElaboration.h
//! @brief Internal hooks that connect elaboration to Verilog-AMS semantics
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "slang/parsing/Token.h"
#include "slang/syntax/SyntaxFwd.h"
#include "slang/syntax/SyntaxKind.h"
#include "slang/util/SmallVector.h"

namespace slang::syntax {
template<typename T>
class SyntaxList;
struct DeclaratorSyntax;
struct ExpressionSyntax;
} // namespace slang::syntax

namespace slang::ast {
class ASTContext;
class Scope;
class Type;
class Symbol;
class NatureSymbol;
class DisciplineSymbol;
class BranchSymbol;
class ConnectRulesSymbol;
class NetSymbol;
class ParameterSymbol;
class ProceduralBlockSymbol;
class PortSymbol;
class DefinitionSymbol;
class ASTSerializer;
class Expression;
class SubroutineSymbol;
class SystemSubroutine;
class Statement;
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

/// Checks that an analog block reaches continuous nets only through access
/// functions, never by reading them directly [3.13.3].
void diagnose(const ProceduralBlockSymbol& block);

Expression& bindAccess(std::string_view name, const syntax::ArgumentListSyntax* arguments,
                       SourceRange range, const ASTContext& context);
Expression& bindNatureAttribute(const syntax::NatureAttributeReferenceSyntax& syntax,
                                const ASTContext& context);
Statement& bindContribution(const syntax::StatementSyntax& syntax, const ASTContext& context);
const PortSymbol* resolvePortBranch(const syntax::NameSyntax& name, const ASTContext& context,
                                    SmallVectorBase<const syntax::ElementSelectSyntax*>& selectors);

const SystemSubroutine* findBuiltin(std::string_view name, const ASTContext& context);

bool isAnalogFunction(const syntax::SyntaxNode& function);
bool checkAnalogCall(const SubroutineSymbol& function, const ASTContext& context,
                     SourceRange range);
/// Reports a construct that is not allowed where it appears, such as an analog
/// operator in an analog function or a contribution statement in digital code.
void reportRestricted(const ASTContext& context, SourceRange range, std::string_view what);

/// Checks a statement in analog code. Returns false if it cannot be bound at all,
/// in which case it has been diagnosed.
bool checkAnalogStatement(const syntax::StatementSyntax& syntax, const ASTContext& context);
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
void setDiscipline(NetSymbol& net, DisciplineType type);
bool addDisciplineNets(const Scope& scope, const syntax::DataDeclarationSyntax& syntax,
                       const Symbol* symbol, SmallVectorBase<const NetSymbol*>& results);
bool mergeNetDeclaration(const Scope& scope, const Symbol& symbol);
const Type* resolveNetType(const Symbol& symbol, const ASTContext& context,
                           const syntax::SyntaxList<syntax::VariableDimensionSyntax>* dimensions);
void serializeNet(const NetSymbol& net, ASTSerializer& serializer);

/// Checks a net type keyword that only exists in Verilog-AMS.
void checkNetType(const Scope& scope, parsing::Token netType);

/// Checks the edge keyword of a signal event for AMS-only events (driver_update).
void checkEventEdge(const ASTContext& context, parsing::Token edge);

/// Parameter value ranges (from / exclude) belong to the parameter declaration
/// rather than to its value. Returns the value expression without them.
const syntax::ExpressionSyntax& stripValueRanges(const syntax::ExpressionSyntax& expr);

bool isParameterAlias(syntax::SyntaxKind kind);
const Symbol* elaborateParameterAlias(const Scope& scope, const syntax::SyntaxNode& syntax);
std::string_view canonicalParameterName(const DefinitionSymbol* definition, std::string_view name);

/// Returns true for AMS statements that have no child statements.
bool isLeafStatement(syntax::SyntaxKind kind);

} // namespace slang::ast::vams
