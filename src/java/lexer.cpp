#include "java/lexer.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace mcj {

namespace {

inline bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }
inline bool is_ascii_hex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
inline bool is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80;
}
inline bool is_ident_part(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80;
}

// Fast length + first-char keyword dispatch (avoids unordered_map hashing on every identifier)
TokKind lookup_keyword(std::string_view s) {
    const size_t n = s.size();
    if (n < 2 || n > 12) return TokKind::Ident;
    const char c0 = s[0];
    if (c0 < 'a' || c0 > 'w') return TokKind::Ident;
    switch (c0) {
        case 'a':
            if (n == 8 && s == "abstract") return TokKind::KwAbstract;
            if (n == 6 && s == "assert") return TokKind::KwAssert;
            return TokKind::Ident;
        case 'b':
            if (n == 7 && s == "boolean") return TokKind::KwBoolean;
            if (n == 5 && s == "break") return TokKind::KwBreak;
            if (n == 4 && s == "byte") return TokKind::KwByte;
            return TokKind::Ident;
        case 'c':
            if (n == 4) {
                if (s == "case") return TokKind::KwCase;
                if (s == "char") return TokKind::KwChar;
            } else if (n == 5) {
                if (s == "catch") return TokKind::KwCatch;
                if (s == "class") return TokKind::KwClass;
                if (s == "const") return TokKind::KwConst;
            } else if (n == 8 && s == "continue") {
                return TokKind::KwContinue;
            }
            return TokKind::Ident;
        case 'd':
            if (n == 2 && s == "do") return TokKind::KwDo;
            if (n == 6 && s == "double") return TokKind::KwDouble;
            if (n == 7 && s == "default") return TokKind::KwDefault;
            return TokKind::Ident;
        case 'e':
            if (n == 4) {
                if (s == "else") return TokKind::KwElse;
                if (s == "enum") return TokKind::KwEnum;
            } else if (n == 7 && s == "extends") {
                return TokKind::KwExtends;
            }
            return TokKind::Ident;
        case 'f':
            if (n == 3 && s == "for") return TokKind::KwFor;
            if (n == 5) {
                if (s == "false") return TokKind::KwFalse;
                if (s == "final") return TokKind::KwFinal;
                if (s == "float") return TokKind::KwFloat;
            } else if (n == 7 && s == "finally") {
                return TokKind::KwFinally;
            }
            return TokKind::Ident;
        case 'g':
            if (n == 4 && s == "goto") return TokKind::KwGoto;
            return TokKind::Ident;
        case 'i':
            if (n == 2 && s == "if") return TokKind::KwIf;
            if (n == 3 && s == "int") return TokKind::KwInt;
            if (n == 6 && s == "import") return TokKind::KwImport;
            if (n == 9 && s == "interface") return TokKind::KwInterface;
            if (n == 10) {
                if (s == "implements") return TokKind::KwImplements;
                if (s == "instanceof") return TokKind::KwInstanceof;
            }
            return TokKind::Ident;
        case 'l':
            if (n == 4 && s == "long") return TokKind::KwLong;
            return TokKind::Ident;
        case 'n':
            if (n == 3 && s == "new") return TokKind::KwNew;
            if (n == 4 && s == "null") return TokKind::KwNull;
            if (n == 6 && s == "native") return TokKind::KwNative;
            return TokKind::Ident;
        case 'p':
            if (n == 6 && s == "public") return TokKind::KwPublic;
            if (n == 7) {
                if (s == "package") return TokKind::KwPackage;
                if (s == "private") return TokKind::KwPrivate;
            } else if (n == 9 && s == "protected") {
                return TokKind::KwProtected;
            }
            return TokKind::Ident;
        case 'r':
            if (n == 6 && s == "return") return TokKind::KwReturn;
            return TokKind::Ident;
        case 's':
            if (n == 5) {
                if (s == "short") return TokKind::KwShort;
                if (s == "super") return TokKind::KwSuper;
            } else if (n == 6) {
                if (s == "static") return TokKind::KwStatic;
                if (s == "switch") return TokKind::KwSwitch;
            } else if (n == 8 && s == "strictfp") {
                return TokKind::KwStrictfp;
            } else if (n == 12 && s == "synchronized") {
                return TokKind::KwSynchronized;
            }
            return TokKind::Ident;
        case 't':
            if (n == 3 && s == "try") return TokKind::KwTry;
            if (n == 4) {
                if (s == "this") return TokKind::KwThis;
                if (s == "true") return TokKind::KwTrue;
            } else if (n == 5 && s == "throw") {
                return TokKind::KwThrow;
            } else if (n == 6 && s == "throws") {
                return TokKind::KwThrows;
            } else if (n == 9 && s == "transient") {
                return TokKind::KwTransient;
            }
            return TokKind::Ident;
        case 'v':
            if (n == 4 && s == "void") return TokKind::KwVoid;
            if (n == 8 && s == "volatile") return TokKind::KwVolatile;
            return TokKind::Ident;
        case 'w':
            if (n == 5 && s == "while") return TokKind::KwWhile;
            return TokKind::Ident;
        default:
            return TokKind::Ident;
    }
}

static void append_utf8_bmp(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        // Note: emits 3-byte CESU-8 for surrogates too, which matches JVM Modified UTF-8
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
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

static inline bool is_tb_ws(char c) {
    return c == ' ' || c == '\t' || c == '\f';
}

static std::string translate_escapes(std::string_view lit, bool is_text_block) {
    std::string out;
    out.reserve(lit.size());
    const size_t n = lit.size();
    for (size_t i = 0; i < n; ++i) {
        if (lit[i] == '\\' && i + 1 < n) {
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
                case '\n':
                    if (!is_text_block) out.push_back('\n');
                    // In text blocks (JEP 378), `\<LF>` is a line continuation (discarded)
                    break;
                case '\r':
                    if (is_text_block) {
                        if (i + 1 < n && lit[i + 1] == '\n') ++i;
                    } else {
                        out.push_back('\r');
                    }
                    break;
                case 'u': {
                    while (i + 1 < n && lit[i + 1] == 'u') ++i;
                    uint32_t cp = 0;
                    for (int k = 0; k < 4 && i + 1 < n; ++k) {
                        int hv = hex_val(lit[i + 1]);
                        if (hv < 0) break;
                        cp = (cp << 4) | static_cast<uint32_t>(hv);
                        ++i;
                    }
                    append_utf8_bmp(out, cp);
                    break;
                }
                default:
                    if (lit[i] >= '0' && lit[i] <= '7') {
                        uint32_t val = static_cast<uint32_t>(lit[i] - '0');
                        if (i + 1 < n && lit[i + 1] >= '0' && lit[i + 1] <= '7') {
                            val = val * 8 + static_cast<uint32_t>(lit[++i] - '0');
                            if (val <= 31 && i + 1 < n && lit[i + 1] >= '0' && lit[i + 1] <= '7') {
                                val = val * 8 + static_cast<uint32_t>(lit[++i] - '0');
                            }
                        }
                        append_utf8_bmp(out, val);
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

} // namespace

std::vector<Token> lex_java(std::string_view src) {
    std::vector<Token> toks;
    toks.reserve(src.size() / 4 + 16);

    const char* p = src.data();
    const size_t n = src.size();
    size_t i = 0;
    int line = 1;
    int col = 1;

    // Skip optional UTF-8 BOM
    if (n >= 3 && static_cast<unsigned char>(p[0]) == 0xEF &&
        static_cast<unsigned char>(p[1]) == 0xBB && static_cast<unsigned char>(p[2]) == 0xBF) {
        i = 3;
    }

    auto advance = [&]() -> char {
        char c = p[i++];
        if (c == '\n') { ++line; col = 1; } else { ++col; }
        return c;
    };

    while (i < n) {
        char c = p[i];
        // Fast whitespace skip
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f') {
            ++i; ++col;
            while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\f')) { ++i; ++col; }
            continue;
        }
        if (c == '\n') {
            ++i; ++line; col = 1;
            continue;
        }
        // Comments
        if (c == '/' && i + 1 < n) {
            if (p[i + 1] == '/') {
                i += 2; col += 2;
                while (i < n && p[i] != '\n') { ++i; ++col; }
                continue;
            }
            if (p[i + 1] == '*') {
                i += 2; col += 2;
                while (i + 1 < n && !(p[i] == '*' && p[i + 1] == '/')) advance();
                if (i + 1 < n) { i += 2; col += 2; }
                continue;
            }
        }

        const int sl = line, sc = col;
        const size_t start = i;

        // Identifiers / Keywords (cannot contain '\n')
        if (is_ident_start(static_cast<unsigned char>(c))) {
            ++i;
            while (i < n && is_ident_part(static_cast<unsigned char>(p[i]))) ++i;
            const size_t len = i - start;
            col += static_cast<int>(len);
            std::string_view sv(p + start, len);
            toks.push_back({lookup_keyword(sv), sv, sl, sc});
            continue;
        }

        // Numbers (cannot contain '\n')
        if (is_ascii_digit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < n && is_ascii_digit(static_cast<unsigned char>(p[i + 1])))) {
            bool is_float = false;
            if (c == '0' && i + 1 < n && (p[i + 1] == 'x' || p[i + 1] == 'X')) {
                i += 2;
                while (i < n && (is_ascii_hex(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                if (i < n && p[i] == '.') {
                    is_float = true; ++i;
                    while (i < n && (is_ascii_hex(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                }
                if (i < n && (p[i] == 'p' || p[i] == 'P')) {
                    is_float = true; ++i;
                    if (i < n && (p[i] == '+' || p[i] == '-')) ++i;
                    while (i < n && (is_ascii_digit(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                }
            } else if (c == '0' && i + 1 < n && (p[i + 1] == 'b' || p[i + 1] == 'B')) {
                i += 2;
                while (i < n && (p[i] == '0' || p[i] == '1' || p[i] == '_')) ++i;
            } else {
                while (i < n && (is_ascii_digit(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                if (i < n && p[i] == '.' && !(i + 1 < n && p[i + 1] == '.')) {
                    is_float = true; ++i;
                    while (i < n && (is_ascii_digit(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                }
                if (i < n && (p[i] == 'e' || p[i] == 'E')) {
                    is_float = true; ++i;
                    if (i < n && (p[i] == '+' || p[i] == '-')) ++i;
                    while (i < n && (is_ascii_digit(static_cast<unsigned char>(p[i])) || p[i] == '_')) ++i;
                }
            }
            TokKind kind = is_float ? TokKind::DoubleLit : TokKind::IntLit;
            if (i < n) {
                char suf = p[i];
                if (!is_float && (suf == 'l' || suf == 'L')) {
                    ++i; kind = TokKind::LongLit;
                } else if (suf == 'f' || suf == 'F') {
                    ++i; kind = TokKind::FloatLit;
                } else if (suf == 'd' || suf == 'D') {
                    ++i; kind = TokKind::DoubleLit;
                }
            }
            const size_t len = i - start;
            col += static_cast<int>(len);
            toks.push_back({kind, std::string_view(p + start, len), sl, sc});
            continue;
        }

        // String / Text Block
        if (c == '"') {
            if (i + 2 < n && p[i + 1] == '"' && p[i + 2] == '"') {
                i += 3; col += 3;
                while (i < n) {
                    if (p[i] == '\\' && i + 1 < n) { advance(); advance(); continue; }
                    if (i + 2 < n && p[i] == '"' && p[i + 1] == '"' && p[i + 2] == '"') {
                        i += 3; col += 3;
                        break;
                    }
                    advance();
                }
            } else {
                ++i; ++col;
                while (i < n && p[i] != '"' && p[i] != '\n') {
                    if (p[i] == '\\' && i + 1 < n) { ++i; ++col; }
                    ++i; ++col;
                }
                if (i < n && p[i] == '"') { ++i; ++col; }
            }
            toks.push_back({TokKind::StringLit, std::string_view(p + start, i - start), sl, sc});
            continue;
        }

        // Char literal
        if (c == '\'') {
            ++i; ++col;
            while (i < n && p[i] != '\'' && p[i] != '\n') {
                if (p[i] == '\\' && i + 1 < n) { ++i; ++col; }
                ++i; ++col;
            }
            if (i < n && p[i] == '\'') { ++i; ++col; }
            toks.push_back({TokKind::CharLit, std::string_view(p + start, i - start), sl, sc});
            continue;
        }

        // Punctuation & multi-char operators
        ++i; ++col;
        auto match = [&](char ch) -> bool {
            if (i < n && p[i] == ch) { ++i; ++col; return true; }
            return false;
        };

        TokKind kind = TokKind::Invalid;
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
                if (i + 1 < n && p[i] == '.' && p[i + 1] == '.') {
                    i += 2; col += 2;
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
                kind = TokKind::Invalid;
                break;
        }
        toks.push_back({kind, std::string_view(p + start, i - start), sl, sc});
    }

    toks.push_back({TokKind::Eof, "", line, col});
    return toks;
}

std::string unescape_java_string(std::string_view lit) {
    if (lit.size() >= 6 && lit.substr(0, 3) == "\"\"\"" && lit.substr(lit.size() - 3) == "\"\"\"") {
        // JEP 378 Text Blocks:
        // 1. Strip opening/closing `"""`, skip horizontal whitespace after opening `"""`, normalize line terminators to `\n`.
        std::string_view body = lit.substr(3, lit.size() - 6);
        while (!body.empty() && is_tb_ws(body.front())) body.remove_prefix(1);
        if (!body.empty() && body.front() == '\r') body.remove_prefix(1);
        if (!body.empty() && body.front() == '\n') body.remove_prefix(1);

        std::string norm;
        norm.reserve(body.size());
        for (size_t i = 0; i < body.size(); ++i) {
            if (body[i] == '\r') {
                norm.push_back('\n');
                if (i + 1 < body.size() && body[i + 1] == '\n') ++i;
            } else {
                norm.push_back(body[i]);
            }
        }

        // 2. Split into lines (preserving the final line before closing `"""`).
        std::vector<std::string_view> lines;
        size_t start = 0;
        for (size_t i = 0; i <= norm.size(); ++i) {
            if (i == norm.size() || norm[i] == '\n') {
                lines.emplace_back(norm.data() + start, i - start);
                start = i + 1;
            }
        }

        // 3. Determine incidental whitespace across all non-blank lines plus the final line.
        size_t min_indent = std::numeric_limits<size_t>::max();
        for (size_t li = 0; li < lines.size(); ++li) {
            std::string_view ln = lines[li];
            size_t ws = 0;
            while (ws < ln.size() && is_tb_ws(ln[ws])) ++ws;
            bool is_blank = (ws == ln.size());
            bool is_last = (li + 1 == lines.size());
            if (!is_blank || is_last) {
                if (ws < min_indent) min_indent = ws;
            }
        }
        if (min_indent == std::numeric_limits<size_t>::max()) min_indent = 0;

        // 4. Remove min_indent leading whitespace and ALL trailing whitespace on each line.
        std::string stripped;
        stripped.reserve(norm.size());
        for (size_t li = 0; li < lines.size(); ++li) {
            if (li > 0) stripped.push_back('\n');
            std::string_view ln = lines[li];
            size_t cut = 0;
            while (cut < min_indent && cut < ln.size() && is_tb_ws(ln[cut])) ++cut;
            ln.remove_prefix(cut);
            while (!ln.empty() && is_tb_ws(ln.back())) ln.remove_suffix(1);
            stripped.append(ln.data(), ln.size());
        }

        // 5. Interpret escape sequences (including `\<LF>` and `\s`) after whitespace stripping.
        return translate_escapes(stripped, true);
    }

    if (lit.size() >= 2 && lit.front() == '"' && lit.back() == '"') {
        lit = lit.substr(1, lit.size() - 2);
    }
    // Fast path: no backslash
    if (lit.find('\\') == std::string_view::npos) {
        return std::string(lit);
    }
    return translate_escapes(lit, false);
}

uint16_t parse_java_char(std::string_view lit) {
    if (lit.size() >= 2 && lit.front() == '\'' && lit.back() == '\'') {
        lit = lit.substr(1, lit.size() - 2);
    }
    if (lit.empty()) return 0;
    if (lit[0] != '\\') {
        unsigned char b0 = static_cast<unsigned char>(lit[0]);
        if (b0 < 0x80) return b0;
        if ((b0 & 0xE0) == 0xC0 && lit.size() >= 2) {
            return static_cast<uint16_t>(((b0 & 0x1F) << 6) | (static_cast<unsigned char>(lit[1]) & 0x3F));
        }
        if ((b0 & 0xF0) == 0xE0 && lit.size() >= 3) {
            return static_cast<uint16_t>(((b0 & 0x0F) << 12) |
                                         ((static_cast<unsigned char>(lit[1]) & 0x3F) << 6) |
                                         (static_cast<unsigned char>(lit[2]) & 0x3F));
        }
        return b0;
    }
    if (lit.size() < 2) return 0;
    switch (lit[1]) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case 'b': return '\b';
        case 'f': return '\f';
        case 's': return ' ';
        case '\\': return '\\';
        case '\'': return '\'';
        case '"': return '"';
        case 'u': {
            size_t i = 2;
            while (i < lit.size() && lit[i] == 'u') ++i;
            uint16_t cp = 0;
            for (int k = 0; k < 4 && i < lit.size(); ++k, ++i) {
                int hv = hex_val(lit[i]);
                if (hv >= 0) cp = static_cast<uint16_t>((cp << 4) | hv);
            }
            return cp;
        }
        default:
            if (lit[1] >= '0' && lit[1] <= '7') {
                uint16_t val = static_cast<uint16_t>(lit[1] - '0');
                if (lit.size() > 2 && lit[2] >= '0' && lit[2] <= '7') {
                    val = static_cast<uint16_t>(val * 8 + (lit[2] - '0'));
                    if (val <= 31 && lit.size() > 3 && lit[3] >= '0' && lit[3] <= '7') {
                        val = static_cast<uint16_t>(val * 8 + (lit[3] - '0'));
                    }
                }
                return val;
            }
            return static_cast<uint8_t>(lit[1]);
    }
}

int64_t parse_java_int(std::string_view lit) {
    char stack_buf[96];
    char* dst = stack_buf;
    std::string heap_buf;
    if (lit.size() >= sizeof(stack_buf)) {
        heap_buf.resize(lit.size() + 1);
        dst = heap_buf.data();
    }
    size_t len = 0;
    for (char c : lit) {
        if (c != '_' && c != 'l' && c != 'L') dst[len++] = c;
    }
    dst[len] = '\0';
    if (len == 0) return 0;
    int base = 10;
    const char* p = dst;
    if (len >= 2 && dst[0] == '0' && (dst[1] == 'x' || dst[1] == 'X')) {
        base = 16; p += 2;
    } else if (len >= 2 && dst[0] == '0' && (dst[1] == 'b' || dst[1] == 'B')) {
        base = 2; p += 2;
    } else if (len > 1 && dst[0] == '0') {
        base = 8; p += 1;
    }
    return static_cast<int64_t>(std::strtoull(p, nullptr, base));
}

double parse_java_float(std::string_view lit) {
    char stack_buf[128];
    char* dst = stack_buf;
    std::string heap_buf;
    if (lit.size() >= sizeof(stack_buf)) {
        heap_buf.resize(lit.size() + 1);
        dst = heap_buf.data();
    }
    size_t len = 0;
    for (char c : lit) {
        if (c != '_') dst[len++] = c;
    }
    if (len > 0 && (dst[len - 1] == 'f' || dst[len - 1] == 'F' ||
                    dst[len - 1] == 'd' || dst[len - 1] == 'D')) {
        --len;
    }
    dst[len] = '\0';
    return std::strtod(dst, nullptr);
}

} // namespace mcj
