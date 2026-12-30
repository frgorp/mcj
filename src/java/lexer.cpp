#include "java/lexer.h"
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace mcj {

namespace {

TokKind lookup_keyword(std::string_view s) {
    static const std::unordered_map<std::string_view, TokKind> kw = {
        {"abstract", TokKind::KwAbstract}, {"assert", TokKind::KwAssert},
        {"boolean", TokKind::KwBoolean}, {"break", TokKind::KwBreak},
        {"byte", TokKind::KwByte}, {"case", TokKind::KwCase},
        {"catch", TokKind::KwCatch}, {"char", TokKind::KwChar},
        {"class", TokKind::KwClass}, {"const", TokKind::KwConst},
        {"continue", TokKind::KwContinue}, {"default", TokKind::KwDefault},
        {"do", TokKind::KwDo}, {"double", TokKind::KwDouble},
        {"else", TokKind::KwElse}, {"enum", TokKind::KwEnum},
        {"extends", TokKind::KwExtends}, {"false", TokKind::KwFalse},
        {"final", TokKind::KwFinal}, {"finally", TokKind::KwFinally},
        {"float", TokKind::KwFloat}, {"for", TokKind::KwFor},
        {"goto", TokKind::KwGoto}, {"if", TokKind::KwIf},
        {"implements", TokKind::KwImplements}, {"import", TokKind::KwImport},
        {"instanceof", TokKind::KwInstanceof}, {"int", TokKind::KwInt},
        {"interface", TokKind::KwInterface}, {"long", TokKind::KwLong},
        {"native", TokKind::KwNative}, {"new", TokKind::KwNew},
        {"null", TokKind::KwNull}, {"package", TokKind::KwPackage},
        {"private", TokKind::KwPrivate}, {"protected", TokKind::KwProtected},
        {"public", TokKind::KwPublic}, {"return", TokKind::KwReturn},
        {"short", TokKind::KwShort}, {"static", TokKind::KwStatic},
        {"strictfp", TokKind::KwStrictfp}, {"super", TokKind::KwSuper},
        {"switch", TokKind::KwSwitch}, {"synchronized", TokKind::KwSynchronized},
        {"this", TokKind::KwThis}, {"throw", TokKind::KwThrow},
        {"throws", TokKind::KwThrows}, {"transient", TokKind::KwTransient},
        {"true", TokKind::KwTrue}, {"try", TokKind::KwTry},
        {"void", TokKind::KwVoid}, {"volatile", TokKind::KwVolatile},
        {"while", TokKind::KwWhile},
    };
    auto it = kw.find(s);
    return it == kw.end() ? TokKind::Ident : it->second;
}

inline bool is_ident_start(unsigned char c) {
    return std::isalpha(c) || c == '_' || c == '$' || c >= 0x80;
}

inline bool is_ident_part(unsigned char c) {
    return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80;
}

} // namespace

std::vector<Token> lex_java(std::string_view src) {
    std::vector<Token> toks;
    toks.reserve(src.size() / 4 + 16);

    size_t n = src.size();
    size_t i = 0;
    int line = 1;
    int col = 1;

    auto advance = [&]() -> char {
        char c = src[i++];
        if (c == '\n') { ++line; col = 1; } else { ++col; }
        return c;
    };

    while (i < n) {
        char c = src[i];
        // Whitespace
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f') {
            advance();
            continue;
        }
        // Comments
        if (c == '/' && i + 1 < n) {
            if (src[i + 1] == '/') {
                while (i < n && src[i] != '\n') advance();
                continue;
            }
            if (src[i + 1] == '*') {
                advance(); advance();
                while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) advance();
                if (i + 1 < n) { advance(); advance(); }
                continue;
            }
        }

        int sl = line, sc = col;
        size_t start = i;

        // Identifiers / Keywords
        if (is_ident_start(static_cast<unsigned char>(c))) {
            advance();
            while (i < n && is_ident_part(static_cast<unsigned char>(src[i]))) advance();
            std::string_view sv = src.substr(start, i - start);
            toks.push_back({lookup_keyword(sv), sv, sl, sc});
            continue;
        }

        // Numbers
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            bool is_float = false;
            bool is_hex = false;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                is_hex = true;
                advance(); advance();
                while (i < n && (std::isxdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                if (i < n && src[i] == '.') {
                    is_float = true;
                    advance();
                    while (i < n && (std::isxdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                }
                if (i < n && (src[i] == 'p' || src[i] == 'P')) {
                    is_float = true;
                    advance();
                    if (i < n && (src[i] == '+' || src[i] == '-')) advance();
                    while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                }
            } else if (c == '0' && i + 1 < n && (src[i + 1] == 'b' || src[i + 1] == 'B')) {
                advance(); advance();
                while (i < n && (src[i] == '0' || src[i] == '1' || src[i] == '_')) advance();
            } else {
                while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                if (i < n && src[i] == '.' && !(i + 1 < n && src[i + 1] == '.')) {
                    is_float = true;
                    advance();
                    while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                }
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    is_float = true;
                    advance();
                    if (i < n && (src[i] == '+' || src[i] == '-')) advance();
                    while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) advance();
                }
            }
            TokKind kind = is_float ? TokKind::DoubleLit : TokKind::IntLit;
            if (i < n) {
                char suf = src[i];
                if (!is_float && (suf == 'l' || suf == 'L')) {
                    advance();
                    kind = TokKind::LongLit;
                } else if (suf == 'f' || suf == 'F') {
                    advance();
                    kind = TokKind::FloatLit;
                } else if (suf == 'd' || suf == 'D') {
                    advance();
                    kind = TokKind::DoubleLit;
                }
            }
            (void)is_hex;
            toks.push_back({kind, src.substr(start, i - start), sl, sc});
            continue;
        }

        // String / Text Block
        if (c == '"') {
            if (i + 2 < n && src[i + 1] == '"' && src[i + 2] == '"') {
                advance(); advance(); advance();
                while (i < n) {
                    if (src[i] == '\\' && i + 1 < n) { advance(); advance(); continue; }
                    if (i + 2 < n && src[i] == '"' && src[i + 1] == '"' && src[i + 2] == '"') {
                        advance(); advance(); advance();
                        break;
                    }
                    advance();
                }
            } else {
                advance();
                while (i < n && src[i] != '"' && src[i] != '\n') {
                    if (src[i] == '\\' && i + 1 < n) advance();
                    advance();
                }
                if (i < n && src[i] == '"') advance();
            }
            toks.push_back({TokKind::StringLit, src.substr(start, i - start), sl, sc});
            continue;
        }

        // Char literal
        if (c == '\'') {
            advance();
            while (i < n && src[i] != '\'' && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n) advance();
                advance();
            }
            if (i < n && src[i] == '\'') advance();
            toks.push_back({TokKind::CharLit, src.substr(start, i - start), sl, sc});
            continue;
        }

        // Punctuation & multi-char operators
        advance();
        auto match = [&](char ch) -> bool {
            if (i < n && src[i] == ch) { advance(); return true; }
            return false;
        };

        TokKind kind = TokKind::Eof;
        switch (c) {
            case '(': kind = TokKind::LParen; break;
            case ')': kind = TokKind::RParen; break;
            case '{': kind = TokKind::LBrace; break;
            case '}': kind = TokKind::RBrace; break;
            case '[': kind = TokKind::LBracket; break;
            case ']': kind = TokKind::RBracket; break;
            case ';': kind = TokKind::Semi; break;
            case ',': kind = TokKind::Comma; break;
            case '@': kind = TokKind::At; break;
            case '?': kind = TokKind::Question; break;
            case '~': kind = TokKind::Tilde; break;
            case '.':
                if (i + 1 < n && src[i] == '.' && src[i + 1] == '.') {
                    advance(); advance();
                    kind = TokKind::Ellipsis;
                } else {
                    kind = TokKind::Dot;
                }
                break;
            case ':': kind = match(':') ? TokKind::ColonColon : TokKind::Colon; break;
            case '=': kind = match('=') ? TokKind::Eq : TokKind::Assign; break;
            case '!': kind = match('=') ? TokKind::Neq : TokKind::Bang; break;
            case '+':
                if (match('+')) kind = TokKind::PlusPlus;
                else if (match('=')) kind = TokKind::PlusAssign;
                else kind = TokKind::Plus;
                break;
            case '-':
                if (match('-')) kind = TokKind::MinusMinus;
                else if (match('=')) kind = TokKind::MinusAssign;
                else if (match('>')) kind = TokKind::Arrow;
                else kind = TokKind::Minus;
                break;
            case '*': kind = match('=') ? TokKind::StarAssign : TokKind::Star; break;
            case '/': kind = match('=') ? TokKind::SlashAssign : TokKind::Slash; break;
            case '%': kind = match('=') ? TokKind::PercentAssign : TokKind::Percent; break;
            case '&':
                if (match('&')) kind = TokKind::AmpAmp;
                else if (match('=')) kind = TokKind::AmpAssign;
                else kind = TokKind::Amp;
                break;
            case '|':
                if (match('|')) kind = TokKind::PipePipe;
                else if (match('=')) kind = TokKind::PipeAssign;
                else kind = TokKind::Pipe;
                break;
            case '^': kind = match('=') ? TokKind::CaretAssign : TokKind::Caret; break;
            case '<':
                if (match('<')) kind = match('=') ? TokKind::LShiftAssign : TokKind::LShift;
                else if (match('=')) kind = TokKind::Le;
                else kind = TokKind::Lt;
                break;
            case '>':
                if (match('>')) {
                    if (match('>')) kind = match('=') ? TokKind::URShiftAssign : TokKind::URShift;
                    else if (match('=')) kind = TokKind::RShiftAssign;
                    else kind = TokKind::RShift;
                } else if (match('=')) kind = TokKind::Ge;
                else kind = TokKind::Gt;
                break;
            default:
                continue;
        }
        toks.push_back({kind, src.substr(start, i - start), sl, sc});
    }

    toks.push_back({TokKind::Eof, "", line, col});
    return toks;
}

static void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string unescape_java_string(std::string_view lit) {
    if (lit.size() >= 6 && lit.substr(0, 3) == "\"\"\"" && lit.substr(lit.size() - 3) == "\"\"\"") {
        lit = lit.substr(3, lit.size() - 6);
        if (!lit.empty() && lit.front() == '\r') lit.remove_prefix(1);
        if (!lit.empty() && lit.front() == '\n') lit.remove_prefix(1);
    } else if (lit.size() >= 2 && lit.front() == '"' && lit.back() == '"') {
        lit = lit.substr(1, lit.size() - 2);
    }

    std::string out;
    out.reserve(lit.size());
    for (size_t i = 0; i < lit.size(); ++i) {
        if (lit[i] == '\\' && i + 1 < lit.size()) {
            ++i;
            switch (lit[i]) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 's': out.push_back(' '); break;
                case '\\': out.push_back('\\'); break;
                case '\'': out.push_back('\''); break;
                case '"': out.push_back('"'); break;
                case 'u': {
                    uint32_t cp = 0;
                    for (int k = 0; k < 4 && i + 1 < lit.size(); ++k) {
                        int hv = hex_val(lit[i + 1]);
                        if (hv < 0) break;
                        cp = (cp << 4) | hv;
                        ++i;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    if (lit[i] >= '0' && lit[i] <= '7') {
                        uint32_t val = lit[i] - '0';
                        if (i + 1 < lit.size() && lit[i + 1] >= '0' && lit[i + 1] <= '7') {
                            val = val * 8 + (lit[++i] - '0');
                            if (val <= 31 && i + 1 < lit.size() && lit[i + 1] >= '0' && lit[i + 1] <= '7') {
                                val = val * 8 + (lit[++i] - '0');
                            }
                        }
                        append_utf8(out, val);
                    } else {
                        out.push_back(lit[i]);
                    }
                    break;
            }
        } else {
            out.push_back(lit[i]);
        }
    }
    return out;
}

uint16_t parse_java_char(std::string_view lit) {
    if (lit.size() >= 2 && lit.front() == '\'' && lit.back() == '\'') {
        lit = lit.substr(1, lit.size() - 2);
    }
    if (lit.empty()) return 0;
    if (lit[0] != '\\') return static_cast<uint8_t>(lit[0]);
    if (lit.size() < 2) return 0;
    switch (lit[1]) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'b': return '\b';
        case 'f': return '\f';
        case '\\': return '\\';
        case '\'': return '\'';
        case '"': return '"';
        case 'u': {
            uint16_t cp = 0;
            for (size_t i = 2; i < lit.size() && i < 6; ++i) {
                int hv = hex_val(lit[i]);
                if (hv >= 0) cp = (cp << 4) | hv;
            }
            return cp;
        }
        default:
            if (lit[1] >= '0' && lit[1] <= '7') {
                uint16_t val = 0;
                for (size_t i = 1; i < lit.size() && lit[i] >= '0' && lit[i] <= '7'; ++i) {
                    val = val * 8 + (lit[i] - '0');
                }
                return val;
            }
            return static_cast<uint8_t>(lit[1]);
    }
}

int64_t parse_java_int(std::string_view lit) {
    std::string clean;
    clean.reserve(lit.size());
    for (char c : lit) {
        if (c != '_' && c != 'l' && c != 'L') clean.push_back(c);
    }
    if (clean.empty()) return 0;
    int base = 10;
    const char* p = clean.c_str();
    if (clean.size() >= 2 && clean[0] == '0' && (clean[1] == 'x' || clean[1] == 'X')) {
        base = 16; p += 2;
    } else if (clean.size() >= 2 && clean[0] == '0' && (clean[1] == 'b' || clean[1] == 'B')) {
        base = 2; p += 2;
    } else if (clean.size() > 1 && clean[0] == '0') {
        base = 8; p += 1;
    }
    return static_cast<int64_t>(std::strtoull(p, nullptr, base));
}

double parse_java_float(std::string_view lit) {
    std::string clean;
    clean.reserve(lit.size());
    for (char c : lit) {
        if (c != '_' && c != 'f' && c != 'F' && c != 'd' && c != 'D') clean.push_back(c);
    }
    return std::strtod(clean.c_str(), nullptr);
}

} // namespace mcj
