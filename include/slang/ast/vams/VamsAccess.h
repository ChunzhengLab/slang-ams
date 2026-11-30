//------------------------------------------------------------------------------
//! @file VamsAccess.h
//! @brief Verilog-AMS access expressions and contribution statements
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include "slang/ast/Expression.h"
#include "slang/ast/Statement.h"
#include "slang/ast/vams/VamsSymbols.h"

namespace slang::ast {

/// A potential or flow access to a named, unnamed, or port branch [5.4, 5.5].
class SLANG_EXPORT BranchAccessExpression final : public Expression {
public:
    BranchAccessExpression(const Type& type, const NatureSymbol& nature, PotentialOrFlow quantity,
                           std::span<const Expression* const> operands, SourceRange range) :
        Expression(ExpressionKind::BranchAccess, type, range), nature(nature), quantity(quantity),
        operands(operands) {}

    const NatureSymbol& nature;
    PotentialOrFlow quantity;
    std::span<const Expression* const> operands;

    ConstantValue evalImpl(EvalContext& context) const;
    bool isEquivalentImpl(const BranchAccessExpression& rhs) const;
    void serializeTo(ASTSerializer& serializer) const;

    template<typename TVisitor>
    void visitExprs(TVisitor&& visitor) const {
        for (auto operand : operands)
            operand->visit(visitor);
    }

    static bool isKind(ExpressionKind kind) { return kind == ExpressionKind::BranchAccess; }
};

/// A constant attribute of a net's potential or flow nature [5.5.3].
class SLANG_EXPORT NatureAttributeExpression final : public Expression {
public:
    NatureAttributeExpression(const Type& type, const Expression& net,
                              const NatureAttribute& attribute, SourceRange range) :
        Expression(ExpressionKind::NatureAttribute, type, range), net(net), attribute(attribute) {}

    const Expression& net;
    const NatureAttribute& attribute;

    ConstantValue evalImpl(EvalContext&) const { return attribute.getValue(); }
    bool isEquivalentImpl(const NatureAttributeExpression& rhs) const;
    void serializeTo(ASTSerializer& serializer) const;

    template<typename TVisitor>
    void visitExprs(TVisitor&& visitor) const {
        net.visit(visitor);
    }

    static bool isKind(ExpressionKind kind) { return kind == ExpressionKind::NatureAttribute; }
};

/// A direct or indirect contribution to a branch [5.6].
class SLANG_EXPORT ContributionStatement final : public Statement {
public:
    ContributionStatement(const BranchAccessExpression& target, const Expression& value,
                          const Expression* equation, SourceRange range) :
        Statement(StatementKind::Contribution, range), target(target), value(value),
        equation(equation) {}

    const BranchAccessExpression& target;
    const Expression& value;
    const Expression* equation;

    EvalResult evalImpl(EvalContext& context) const;
    void serializeTo(ASTSerializer& serializer) const;

    template<typename TVisitor>
    void visitExprs(TVisitor&& visitor) const {
        target.visit(visitor);
        if (equation)
            equation->visit(visitor);
        value.visit(visitor);
    }

    static bool isKind(StatementKind kind) { return kind == StatementKind::Contribution; }
};

} // namespace slang::ast
