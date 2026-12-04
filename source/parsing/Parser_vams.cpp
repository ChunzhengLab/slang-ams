//------------------------------------------------------------------------------
// Parser_vams.cpp
// Parsing of Verilog-AMS declarations
//
// SPDX-FileCopyrightText: Chunzheng Wang
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/diagnostics/GeneralDiags.h"
#include "slang/diagnostics/ParserDiags.h"
#include "slang/diagnostics/VamsDiags.h"
#include "slang/parsing/LexerFacts.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/text/CharInfo.h"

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
            potentialOrFlow = isNatureAccessSelector(peek().kind)
                                  ? consume()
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

void Parser::parseBranchTerminalList(Token& openParen, SmallVectorBase<TokenOrSyntax>& terminals,
                                     Token& closeParen) {
    // ( branch_terminal [ , branch_terminal ] ) or ( < port > )
    if (peek(TokenKind::OpenParenthesis) && peek(1).kind == TokenKind::LessThan) {
        openParen = consume();
        terminals.push_back(&parsePortBranchExpression());
        closeParen = expect(TokenKind::CloseParenthesis);
        return;
    }

    openParen = expect(TokenKind::OpenParenthesis);
    if (openParen.isMissing()) {
        closeParen = missingToken(TokenKind::CloseParenthesis, openParen.location());
        return;
    }

    parseList<isPossibleExpressionOrComma, isEndOfParenList>(
        terminals, TokenKind::CloseParenthesis, TokenKind::Comma, closeParen, RequireItems::True,
        diag::ExpectedExpression, [this] { return &parseExpression(); });
}

void Parser::checkVamsParameterPortDefaults(
    const SeparatedSyntaxList<DeclaratorSyntax>& declarators) {
    // Verilog-AMS follows IEEE 1364-2005: every parameter, including one in a
    // parameter port list, has a default [A.2.4 param_assignment].
    if (!LexerFacts::isVamsKeywordVersion(getPP().getCurrentKeywordVersion()))
        return;
    for (auto decl : declarators) {
        if (!decl->initializer)
            addDiag(diag::VamsParameterNoDefault, decl->name.location());
    }
}

bool Parser::isOutOfContextNetDeclaration() {
    // `electrical top.m.sig;` declares the discipline of a net in another module
    // [3.10]. No other declaration has a dotted name, so the dot decides.
    return LexerFacts::isVamsKeywordVersion(getPP().getCurrentKeywordVersion()) &&
           peek(0).kind == TokenKind::Identifier && peek(1).kind == TokenKind::Identifier &&
           peek(2).kind == TokenKind::Dot;
}

OutOfContextNetDeclarationSyntax& Parser::parseOutOfContextNetDeclaration(AttrList attributes) {
    auto discipline = consume();

    Token semi;
    SmallVector<TokenOrSyntax, 4> declarators;
    parseList<isIdentifierOrComma, isSemicolon>(
        declarators, TokenKind::Semicolon, TokenKind::Comma, semi, RequireItems::True,
        diag::ExpectedDeclarator, [this] {
            auto& name = parseName();
            EqualsValueClauseSyntax* initializer = nullptr;
            if (peek(TokenKind::Equals)) {
                auto equals = consume();
                initializer = &factory.equalsValueClause(equals, parseExpression());
            }
            return &factory.outOfContextNetDeclarator(name, initializer);
        });

    return factory.outOfContextNetDeclaration(attributes, discipline, {alloc, declarators}, semi);
}

BranchDeclarationSyntax& Parser::parseBranchDeclaration(AttrList attributes) {
    auto keyword = consume();

    Token openParen, closeParen;
    SmallVector<TokenOrSyntax, 4> terminals;
    parseBranchTerminalList(openParen, terminals, closeParen);

    Token semi;
    auto declarators = parseDeclarators(semi);
    return factory.branchDeclaration(attributes, keyword, openParen, {alloc, terminals}, closeParen,
                                     declarators, semi);
}

MemberSyntax& Parser::parseAnalogMember(AttrList attributes, SyntaxKind parentKind) {
    auto analog = consume();

    // analog_function_declaration ::= analog function ... endfunction
    if (peek(TokenKind::FunctionKeyword)) {
        auto& function = parseFunctionDeclaration({}, SyntaxKind::FunctionDeclaration,
                                                  TokenKind::EndFunctionKeyword, parentKind);
        return factory.analogFunctionDeclaration(attributes, analog, function);
    }

    // analog_construct ::= analog analog_statement | analog initial analog_function_statement
    Token initial;
    if (peek(TokenKind::InitialKeyword))
        initial = consume();

    return factory.analogBlock(attributes, analog, initial, parseStatement());
}

bool Parser::isVamsSystemParameterToken() {
    return peek(TokenKind::SystemIdentifier) &&
           LexerFacts::isVamsKeywordVersion(getPP().getCurrentKeywordVersion()) &&
           LexerFacts::isVamsSystemParameter(peek().valueText());
}

Token Parser::parseVamsParameterName() {
    return isVamsSystemParameterToken() ? consume() : expect(TokenKind::Identifier);
}

AliasParamDeclarationSyntax& Parser::parseAliasParamDeclaration(AttrList attributes) {
    // The target can also be a hierarchical system parameter [3.4.7].
    auto keyword = consume();
    auto name = expect(TokenKind::Identifier);
    auto equals = expect(TokenKind::Equals);
    auto target = parseVamsParameterName();
    return factory.aliasParamDeclaration(attributes, keyword, name, equals, target,
                                         expect(TokenKind::Semicolon));
}

StatementSyntax& Parser::parseContributionStatement(NamedLabelSyntax* label, AttrList attributes,
                                                    ExpressionSyntax& lvalue) {
    // contribution_statement ::= branch_lvalue <+ analog_expression ;
    auto op = consume();
    auto& expr = parseExpression();
    return factory.contributionStatement(label, attributes, lvalue, op, expr,
                                         expect(TokenKind::Semicolon));
}

StatementSyntax& Parser::parseIndirectContributionStatement(NamedLabelSyntax* label,
                                                            AttrList attributes,
                                                            ExpressionSyntax& lvalue) {
    // indirect_contribution_statement ::=
    //     branch_lvalue : indirect_expression == analog_expression ;
    // Parse the indirect expression at equality precedence so it stops at '=='.
    auto colon = consume();
    auto& indirect = parseSubExpression(ExpressionOptions::None,
                                        getPrecedence(SyntaxKind::EqualityExpression));
    auto equals = expect(TokenKind::DoubleEquals);
    auto& expr = parseExpression();
    return factory.indirectContributionStatement(label, attributes, lvalue, colon, indirect, equals,
                                                 expr, expect(TokenKind::Semicolon));
}

ExpressionSyntax* Parser::tryParseVamsSystemCall() {
    if (!LexerFacts::isVamsKeywordVersion(getPP().getCurrentKeywordVersion()))
        return nullptr;

    auto name = peek().valueText();
    if (LexerFacts::isVamsSystemParameter(name) || name == "$simparam"sv ||
        name == "$table_model"sv || name == "$arandom"sv || name == "$param_given"sv ||
        name == "$port_connected"sv || name == "$abs"sv || name == "$min"sv || name == "$max"sv ||
        name == "$ln1p"sv || name == "$expm1"sv || name == "$rdist_uniform"sv ||
        name == "$rdist_normal"sv || name == "$rdist_exponential"sv || name == "$rdist_poisson"sv ||
        name == "$rdist_chi_square"sv || name == "$rdist_t"sv || name == "$rdist_erlang"sv) {
        return &parseAnalogBuiltinCall();
    }

    return nullptr;
}

AnalogBuiltinCallExpressionSyntax& Parser::parseAnalogBuiltinCall() {
    // Event keywords like initial_step may appear without an argument list.
    auto name = consume();
    ArgumentListSyntax* arguments = nullptr;
    if (peek(TokenKind::OpenParenthesis))
        arguments = &parseArgumentList();

    return factory.analogBuiltinCallExpression(name, arguments);
}

NatureAttributeReferenceSyntax& Parser::parseNatureAttributeReference(ExpressionSyntax& net) {
    // nature_attribute_reference ::= net_identifier . potential_or_flow .
    // nature_attribute_identifier
    auto firstDot = consume();
    auto potentialOrFlow = consume();
    auto secondDot = expect(TokenKind::Dot);
    auto attribute = isNatureAttributeName(peek().kind) ? consume() : expect(TokenKind::Identifier);
    return factory.natureAttributeReference(net, firstDot, potentialOrFlow, secondDot, attribute);
}

ExpressionSyntax& Parser::parseParamValueRanges(ExpressionSyntax& expr) {
    // value_range ::= value_range_type ( expr : expr ) | ... [ expr : expr ]
    //               | value_range_type '{ string { , string } }
    //               | exclude constant_expression
    // Interval bounds may mix bracket kinds, e.g. [0:inf).
    SmallVector<ParamValueRangeSyntax*> ranges;
    while (peek(TokenKind::FromKeyword) || peek(TokenKind::ExcludeKeyword)) {
        auto keyword = consume();
        if (!peek(TokenKind::OpenParenthesis) && !peek(TokenKind::OpenBracket)) {
            ranges.push_back(&factory.paramValueSetRange(keyword, parseExpression()));
            continue;
        }

        auto openToken = consume();
        auto& left = parseExpression();

        // 'exclude (value)' is a parenthesized single value, not an interval.
        if (openToken.kind == TokenKind::OpenParenthesis && !peek(TokenKind::Colon)) {
            auto closeParen = expect(TokenKind::CloseParenthesis);
            ranges.push_back(&factory.paramValueSetRange(
                keyword, factory.parenthesizedExpression(openToken, left, closeParen)));
            continue;
        }

        auto colon = expect(TokenKind::Colon);
        auto& right = parseExpression();

        Token closeToken;
        if (peek(TokenKind::CloseParenthesis) || peek(TokenKind::CloseBracket))
            closeToken = consume();
        else
            closeToken = expect(openToken.kind == TokenKind::OpenParenthesis
                                    ? TokenKind::CloseParenthesis
                                    : TokenKind::CloseBracket);

        ranges.push_back(
            &factory.paramIntervalRange(keyword, openToken, left, colon, right, closeToken));
    }

    return factory.paramValueRangeExpression(expr, {alloc, ranges});
}

void Parser::checkDelayScaleFactor(const ExpressionSyntax& delay) {
    // Scale factors are not allowed in digital delays, e.g. #5u [2.6.2].
    if (delay.kind != SyntaxKind::RealLiteralExpression)
        return;

    auto raw = delay.as<LiteralExpressionSyntax>().literal.rawText();
    if (!raw.empty() && isAlphaNumeric(raw.back()) && !isDecimalDigit(raw.back()))
        addDiag(diag::ScaleFactorInDelay, delay.sourceRange());
}

HierarchicalBranchReferenceSyntax& Parser::parseHierarchicalBranchReference(
    ExpressionSyntax& instance) {
    // hierarchical_unnamed_branch_reference ::=
    //     hierarchical_inst_identifier.branch ( branch_terminal [ , branch_terminal ] )
    //   | hierarchical_inst_identifier.branch ( < port > )
    auto dot = consume();
    auto branchKeyword = consume();

    Token openParen, closeParen;
    SmallVector<TokenOrSyntax, 4> terminals;
    parseBranchTerminalList(openParen, terminals, closeParen);

    return factory.hierarchicalBranchReference(instance, dot, branchKeyword, openParen,
                                               {alloc, terminals}, closeParen);
}

ParamSetAssignmentSyntax& Parser::parseParamSetAssignment(NamedLabelSyntax* label,
                                                          AttrList attributes) {
    // .module_parameter_identifier = paramset_constant_expression ;
    // (also module output variables and system parameters such as $mfactor)
    auto dot = consume();
    auto name = peek(TokenKind::SystemIdentifier) ? consume() : expect(TokenKind::Identifier);
    auto equals = expect(TokenKind::Equals);
    auto& expr = parseExpression();
    return factory.paramSetAssignment(label, attributes, dot, name, equals, expr,
                                      expect(TokenKind::Semicolon));
}

ParamSetDeclarationSyntax& Parser::parseParamSetDeclaration(AttrList attributes) {
    // paramset is a design element, which matters for directives like `begin_keywords.
    auto& pp = getPP();
    pp.pushDesignElementStack();
    inParamset = true;

    // Only Verilog-AMS has paramsets, so the source is Verilog-AMS even when
    // all its modules are SystemVerilog ones.
    meta.hasVamsSource = true;

    auto keyword = consume();
    auto name = expect(TokenKind::Identifier);
    auto moduleName = expect(TokenKind::Identifier);
    auto semi = expect(TokenKind::Semicolon);

    // Items are declarations (parameters, variables, aliasparams), parameter
    // assignments (.name = expr;), and analog function statements.
    SmallVector<SyntaxNode*> items;
    bool recovering = false;
    while (!peek(TokenKind::EndParamSetKeyword) && !isDescriptionStart(peek().kind)) {
        SyntaxNode* item = nullptr;
        uint32_t index = 0;
        const bool aliasParam = scanAttributes(index) &&
                                peek(index).kind == TokenKind::AliasParamKeyword;
        if (aliasParam || isVariableDeclaration()) {
            bool anyLocalModules = false;
            item = parseMember(SyntaxKind::ParamSetDeclaration, anyLocalModules);
        }
        else if (isPossibleStatement(peek().kind) || peek(TokenKind::Dot)) {
            item = &parseStatement();
        }

        if (item) {
            items.push_back(item);
            recovering = false;
        }
        else {
            skipToken(recovering ? std::nullopt : std::make_optional(diag::ExpectedParamSetItem));
            recovering = true;
        }
    }

    auto endKeyword = expect(TokenKind::EndParamSetKeyword);
    inParamset = false;
    pp.popDesignElementStack();

    return factory.paramSetDeclaration(attributes, keyword, name, moduleName, semi, {alloc, items},
                                       endKeyword);
}

ConnectRulesItemSyntax& Parser::parseConnectRulesItem() {
    auto connect = consume();

    // connect_resolution ::= connect discipline { , discipline } resolveto discipline_or_exclude ;
    // The other form starts with a single connect module name, so a comma or
    // 'resolveto' right after the first name means this is a resolution.
    if (peek(1).kind == TokenKind::Comma || peek(1).kind == TokenKind::ResolveToKeyword) {
        SmallVector<TokenOrSyntax, 4> disciplines;
        disciplines.push_back(&factory.identifierName(expect(TokenKind::Identifier)));
        while (peek(TokenKind::Comma)) {
            disciplines.push_back(consume());
            disciplines.push_back(&factory.identifierName(expect(TokenKind::Identifier)));
        }

        auto resolveTo = expect(TokenKind::ResolveToKeyword);
        auto result = peek(TokenKind::ExcludeKeyword) ? consume() : expect(TokenKind::Identifier);
        return factory.connectResolution(connect, {alloc, disciplines}, resolveTo, result,
                                         expect(TokenKind::Semicolon));
    }

    // connect_insertion ::= connect connectmodule [ merged | split ] [ #(...) ]
    //                       [ connect_port_overrides ] ;
    auto moduleName = expect(TokenKind::Identifier);

    Token mode;
    if (peek(TokenKind::MergedKeyword) || peek(TokenKind::SplitKeyword))
        mode = consume();

    ParameterValueAssignmentSyntax* parameters = nullptr;
    if (peek(TokenKind::Hash))
        parameters = parseParameterValueAssignment();

    ConnectPortOverridesSyntax* overrides = nullptr;
    if (!peek(TokenKind::Semicolon)) {
        auto direction = [this] { return isPortDirection(peek().kind) ? consume() : Token(); };
        auto firstDirection = direction();
        auto firstDiscipline = expect(TokenKind::Identifier);
        auto comma = expect(TokenKind::Comma);
        auto secondDirection = direction();
        auto secondDiscipline = expect(TokenKind::Identifier);
        overrides = &factory.connectPortOverrides(firstDirection, firstDiscipline, comma,
                                                  secondDirection, secondDiscipline);
    }

    return factory.connectInsertion(connect, moduleName, mode, parameters, overrides,
                                    expect(TokenKind::Semicolon));
}

ConnectRulesDeclarationSyntax& Parser::parseConnectRulesDeclaration(AttrList attributes) {
    // connectrules is a design element, which matters for directives like `begin_keywords.
    auto& pp = getPP();
    pp.pushDesignElementStack();

    auto keyword = consume();
    auto name = expect(TokenKind::Identifier);
    auto semi = expect(TokenKind::Semicolon);

    SmallVector<ConnectRulesItemSyntax*> items;
    bool recovering = false;
    while (!peek(TokenKind::EndConnectRulesKeyword) && !isDescriptionStart(peek().kind)) {
        if (peek(TokenKind::ConnectKeyword)) {
            items.push_back(&parseConnectRulesItem());
            recovering = false;
        }
        else {
            skipToken(recovering ? std::nullopt
                                 : std::make_optional(diag::ExpectedConnectRulesItem));
            recovering = true;
        }
    }

    auto endKeyword = expect(TokenKind::EndConnectRulesKeyword);
    pp.popDesignElementStack();

    return factory.connectRulesDeclaration(attributes, keyword, name, semi, {alloc, items},
                                           endKeyword);
}

} // namespace slang::parsing
