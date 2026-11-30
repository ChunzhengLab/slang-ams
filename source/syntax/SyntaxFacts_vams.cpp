//------------------------------------------------------------------------------
// SyntaxFacts_vams.cpp
// Syntax helpers for Verilog-AMS
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/SyntaxFacts.h"

namespace slang::syntax {

using namespace parsing;

bool SyntaxFacts::isAnalogBuiltinFunction(TokenKind kind) {
    switch (kind) {
        // analog_built_in_function_name [A.8.2]
        case TokenKind::PotentialKeyword:
        case TokenKind::FlowKeyword:
        case TokenKind::LnKeyword:
        case TokenKind::Ln1pKeyword:
        case TokenKind::LogKeyword:
        case TokenKind::ExpKeyword:
        case TokenKind::Expm1Keyword:
        case TokenKind::SqrtKeyword:
        case TokenKind::MinKeyword:
        case TokenKind::MaxKeyword:
        case TokenKind::AbsKeyword:
        case TokenKind::PowKeyword:
        case TokenKind::FloorKeyword:
        case TokenKind::CeilKeyword:
        case TokenKind::SinKeyword:
        case TokenKind::CosKeyword:
        case TokenKind::TanKeyword:
        case TokenKind::AsinKeyword:
        case TokenKind::AcosKeyword:
        case TokenKind::AtanKeyword:
        case TokenKind::Atan2Keyword:
        case TokenKind::HypotKeyword:
        case TokenKind::SinhKeyword:
        case TokenKind::CoshKeyword:
        case TokenKind::TanhKeyword:
        case TokenKind::AsinhKeyword:
        case TokenKind::AcoshKeyword:
        case TokenKind::AtanhKeyword:
        // analog_filter_function_call
        case TokenKind::DdtKeyword:
        case TokenKind::DdxKeyword:
        case TokenKind::IdtKeyword:
        case TokenKind::IdtModKeyword:
        case TokenKind::AbsDelayKeyword:
        case TokenKind::TransitionKeyword:
        case TokenKind::SlewKeyword:
        case TokenKind::LastCrossingKeyword:
        case TokenKind::LimExpKeyword:
        case TokenKind::LaplaceNdKeyword:
        case TokenKind::LaplaceNpKeyword:
        case TokenKind::LaplaceZdKeyword:
        case TokenKind::LaplaceZpKeyword:
        case TokenKind::ZiNdKeyword:
        case TokenKind::ZiNpKeyword:
        case TokenKind::ZiZdKeyword:
        case TokenKind::ZiZpKeyword:
        // analog_small_signal_function_call
        case TokenKind::AcStimKeyword:
        case TokenKind::WhiteNoiseKeyword:
        case TokenKind::FlickerNoiseKeyword:
        case TokenKind::NoiseTableKeyword:
        case TokenKind::NoiseTableLogKeyword:
        // analysis_function_call
        case TokenKind::AnalysisKeyword:
        // analog_event_functions and analog event keywords [A.6.5]
        case TokenKind::CrossKeyword:
        case TokenKind::AboveKeyword:
        case TokenKind::TimerKeyword:
        case TokenKind::AbsDeltaKeyword:
        case TokenKind::InitialStepKeyword:
        case TokenKind::FinalStepKeyword:
            return true;
        default:
            return false;
    }
}

bool SyntaxFacts::isNatureAccessSelector(TokenKind kind) {
    return kind == TokenKind::PotentialKeyword || kind == TokenKind::FlowKeyword;
}

bool SyntaxFacts::isPossibleAttributeSpec(TokenKind kind) {
    return isIdentifierOrComma(kind) || kind == TokenKind::UnitsKeyword;
}

} // namespace slang::syntax
