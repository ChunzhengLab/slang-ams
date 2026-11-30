//------------------------------------------------------------------------------
// Parser_vams.cpp
// Parsing of Verilog-AMS declarations
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/diagnostics/GeneralDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/Parser.h"

namespace slang::parsing {

using namespace syntax;

namespace {

// nature_attribute_identifier [A.9.3]
bool isNatureAttributeName(TokenKind kind) {
    switch (kind) {
        case TokenKind::Identifier:
        case TokenKind::AbsTolKeyword:
        case TokenKind::AccessKeyword:
        case TokenKind::DdtNatureKeyword:
        case TokenKind::IdtNatureKeyword:
        case TokenKind::UnitsKeyword:
            return true;
        default:
            return false;
    }
}

// Tokens that can begin a new description [A.1.2]. Error recovery inside a
// nature or discipline body stops here so that a missing end keyword doesn't
// swallow the rest of the file.
bool isDescriptionStart(TokenKind kind) {
    switch (kind) {
        case TokenKind::ModuleKeyword:
        case TokenKind::MacromoduleKeyword:
        case TokenKind::ConnectModuleKeyword:
        case TokenKind::PrimitiveKeyword:
        case TokenKind::ConfigKeyword:
        case TokenKind::ParamSetKeyword:
        case TokenKind::NatureKeyword:
        case TokenKind::DisciplineKeyword:
        case TokenKind::ConnectRulesKeyword:
        case TokenKind::EndOfFile:
            return true;
        default:
            return false;
    }
}

bool isPotentialOrFlow(TokenKind kind) {
    return kind == TokenKind::PotentialKeyword || kind == TokenKind::FlowKeyword;
}

} // namespace

NatureAttributeSyntax& Parser::parseNatureAttribute() {
    auto name = isNatureAttributeName(peek().kind) ? consume() : expect(TokenKind::Identifier);
    auto equals = expect(TokenKind::Equals);
    auto& value = parseExpression();
    return factory.natureAttribute(name, equals, value, expect(TokenKind::Semicolon));
}

NatureDeclarationSyntax& Parser::parseNatureDeclaration(AttrList attributes) {
    auto keyword = consume();
    auto name = expect(TokenKind::Identifier);

    // parent_nature ::= nature_identifier | discipline_identifier . potential_or_flow
    NatureParentClauseSyntax* parent = nullptr;
    if (peek(TokenKind::Colon)) {
        auto colon = consume();
        auto parentName = expect(TokenKind::Identifier);

        Token dot, potentialOrFlow;
        if (peek(TokenKind::Dot)) {
            dot = consume();
            potentialOrFlow = isPotentialOrFlow(peek().kind) ? consume()
                                                             : expect(TokenKind::PotentialKeyword);
        }
        parent = &factory.natureParentClause(colon, parentName, dot, potentialOrFlow);
    }

    // The semicolon after the header is optional.
    Token semi;
    if (peek(TokenKind::Semicolon))
        semi = consume();

    SmallVector<NatureAttributeSyntax*> items;
    bool recovering = false;
    while (!peek(TokenKind::EndNatureKeyword) && !isDescriptionStart(peek().kind)) {
        if (isNatureAttributeName(peek().kind)) {
            items.push_back(&parseNatureAttribute());
            recovering = false;
        }
        else {
            skipToken(recovering ? std::nullopt
                                 : std::make_optional(diag::ExpectedNatureAttribute));
            recovering = true;
        }
    }

    auto endKeyword = expect(TokenKind::EndNatureKeyword);
    return factory.natureDeclaration(attributes, keyword, name, parent, semi, {alloc, items},
                                     endKeyword);
}

DisciplineItemSyntax* Parser::parseDisciplineItem() {
    switch (peek().kind) {
        case TokenKind::PotentialKeyword:
        case TokenKind::FlowKeyword: {
            auto potentialOrFlow = consume();
            if (peek(TokenKind::Dot)) {
                // nature_attribute_override ::= potential_or_flow . nature_attribute
                auto dot = consume();
                return &factory.natureAttributeOverride(potentialOrFlow, dot,
                                                        parseNatureAttribute());
            }

            auto nature = expect(TokenKind::Identifier);
            return &factory.natureBinding(potentialOrFlow, nature, expect(TokenKind::Semicolon));
        }
        case TokenKind::DomainKeyword: {
            auto domain = consume();
            Token value;
            if (peek(TokenKind::DiscreteKeyword) || peek(TokenKind::ContinuousKeyword))
                value = consume();
            else
                value = expect(TokenKind::ContinuousKeyword);

            return &factory.disciplineDomainBinding(domain, value, expect(TokenKind::Semicolon));
        }
        default:
            return nullptr;
    }
}

DisciplineDeclarationSyntax& Parser::parseDisciplineDeclaration(AttrList attributes) {
    auto keyword = consume();
    auto name = expect(TokenKind::Identifier);

    // The semicolon after the header is optional.
    Token semi;
    if (peek(TokenKind::Semicolon))
        semi = consume();

    SmallVector<DisciplineItemSyntax*> items;
    bool recovering = false;
    while (!peek(TokenKind::EndDisciplineKeyword) && !isDescriptionStart(peek().kind)) {
        if (auto item = parseDisciplineItem()) {
            items.push_back(item);
            recovering = false;
        }
        else {
            skipToken(recovering ? std::nullopt : std::make_optional(diag::ExpectedDisciplineItem));
            recovering = true;
        }
    }

    auto endKeyword = expect(TokenKind::EndDisciplineKeyword);
    return factory.disciplineDeclaration(attributes, keyword, name, semi, {alloc, items},
                                         endKeyword);
}

PortBranchExpressionSyntax& Parser::parsePortBranchExpression() {
    // < port_identifier > or < hierarchical_port_identifier >
    auto openAngle = expect(TokenKind::LessThan);
    auto& port = parseName();
    return factory.portBranchExpression(openAngle, port, expect(TokenKind::GreaterThan));
}

BranchDeclarationSyntax& Parser::parseBranchDeclaration(AttrList attributes) {
    auto keyword = consume();

    // branch ( branch_terminal [ , branch_terminal ] ) or branch ( < port > )
    Token openParen, closeParen;
    SmallVector<TokenOrSyntax, 4> terminals;
    if (peek(TokenKind::OpenParenthesis) && peek(1).kind == TokenKind::LessThan) {
        openParen = consume();
        terminals.push_back(&parsePortBranchExpression());
        closeParen = expect(TokenKind::CloseParenthesis);
    }
    else {
        openParen = expect(TokenKind::OpenParenthesis);
        if (openParen.isMissing()) {
            closeParen = missingToken(TokenKind::CloseParenthesis, openParen.location());
        }
        else {
            parseList<isPossibleExpressionOrComma, isEndOfParenList>(
                terminals, TokenKind::CloseParenthesis, TokenKind::Comma, closeParen,
                RequireItems::True, diag::ExpectedExpression,
                [this] { return &parseExpression(); });
        }
    }

    Token semi;
    auto declarators = parseDeclarators(semi);
    return factory.branchDeclaration(attributes, keyword, openParen, {alloc, terminals}, closeParen,
                                     declarators, semi);
}

} // namespace slang::parsing
