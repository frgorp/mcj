#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mcj {

enum class TokKind : uint16_t {
    Eof = 0,
    Invalid,
    Ident,
    IntLit,
    LongLit,
    FloatLit,
    DoubleLit,
    CharLit,
    StringLit,

    // Keywords
    KwAbstract, KwAssert, KwBoolean, KwBreak, KwByte, KwCase, KwCatch,
    KwChar, KwClass, KwConst, KwContinue, KwDefault, KwDo, KwDouble,
    KwElse, KwEnum, KwExtends, KwFalse, KwFinal, KwFinally, KwFloat,
    KwFor, KwGoto, KwIf, KwImplements, KwImport, KwInstanceof, KwInt,
    KwInterface, KwLong, KwNative, KwNew, KwNull, KwPackage, KwPrivate,
    KwProtected, KwPublic, KwReturn, KwShort, KwStatic, KwStrictfp,
    KwSuper, KwSwitch, KwSynchronized, KwThis, KwThrow, KwThrows,
    KwTransient, KwTrue, KwTry, KwVoid, KwVolatile, KwWhile,

    // Punctuation & Operators
    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Semi, Comma, Dot, Ellipsis, At, Colon, ColonColon, Question, Arrow,
    Assign, Eq, Neq, Lt, Le, Gt, Ge,
    Plus, Minus, Star, Slash, Percent,
    PlusPlus, MinusMinus,
    Bang, Tilde,
    Amp, Pipe, Caret, AmpAmp, PipePipe,
    LShift, RShift, URShift,
    PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    AmpAssign, PipeAssign, CaretAssign, LShiftAssign, RShiftAssign, URShiftAssign,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string_view text;
    int line = 1;
    int col = 1;
};

std::vector<Token> lex_java(std::string_view src);
std::string unescape_java_string(std::string_view lit);
uint16_t parse_java_char(std::string_view lit);
int64_t parse_java_int(std::string_view lit);
double parse_java_float(std::string_view lit);

} // namespace mcj
