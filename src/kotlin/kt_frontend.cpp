#include "kotlin/kt_frontend.h"
#include "java/lexer.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

enum class KTok : uint16_t {
    Eof = 0, Invalid, Newline, Ident, IntLit, LongLit, FloatLit, DoubleLit, CharLit, StringLit,
    // Keywords
    KwPackage, KwImport, KwClass, KwData, KwObject, KwInterface, KwEnum,
    KwOpen, KwAbstract, KwFinal, KwPrivate, KwProtected, KwPublic, KwInternal, KwOverride,
    KwFun, KwVal, KwVar, KwInit, KwConstructor,
    KwIf, KwElse, KwWhen, KwFor, KwIn, KwWhile, KwDo, KwReturn, KwThrow,
    KwBreak, KwContinue, KwTry, KwCatch, KwFinally,
    KwTrue, KwFalse, KwNull, KwThis, KwSuper, KwIs, KwAs,
    // Punctuation & Ops
    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Comma, Semi, Dot, DotDot, Colon, ColonColon, Question, QuestionDot, QuestionColon,
    Arrow, At, Bang, BangBang,
    Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    Eq, Neq, EqEqEq, NeqEq, Lt, Le, Gt, Ge,
    Plus, Minus, Star, Slash, Percent, PlusPlus, MinusMinus,
    AmpAmp, PipePipe,
};

struct KtToken {
    KTok kind = KTok::Eof;
    std::string text;
    int line = 1;
    int col = 1;
};

KTok kt_keyword(std::string_view s) {
    static const std::unordered_map<std::string_view, KTok> m = {
        {"package", KTok::KwPackage}, {"import", KTok::KwImport},
        {"class", KTok::KwClass}, {"data", KTok::KwData}, {"object", KTok::KwObject},
        {"interface", KTok::KwInterface}, {"enum", KTok::KwEnum},
        {"open", KTok::KwOpen}, {"abstract", KTok::KwAbstract}, {"final", KTok::KwFinal},
        {"private", KTok::KwPrivate}, {"protected", KTok::KwProtected},
        {"public", KTok::KwPublic}, {"internal", KTok::KwInternal}, {"override", KTok::KwOverride},
        {"fun", KTok::KwFun}, {"val", KTok::KwVal}, {"var", KTok::KwVar},
        {"init", KTok::KwInit}, {"constructor", KTok::KwConstructor},
        {"if", KTok::KwIf}, {"else", KTok::KwElse}, {"when", KTok::KwWhen},
        {"for", KTok::KwFor}, {"in", KTok::KwIn}, {"while", KTok::KwWhile}, {"do", KTok::KwDo},
        {"return", KTok::KwReturn}, {"throw", KTok::KwThrow},
        {"break", KTok::KwBreak}, {"continue", KTok::KwContinue},
        {"try", KTok::KwTry}, {"catch", KTok::KwCatch}, {"finally", KTok::KwFinally},
        {"true", KTok::KwTrue}, {"false", KTok::KwFalse}, {"null", KTok::KwNull},
        {"this", KTok::KwThis}, {"super", KTok::KwSuper}, {"is", KTok::KwIs}, {"as", KTok::KwAs},
    };
    auto it = m.find(s);
    return it == m.end() ? KTok::Ident : it->second;
}

std::vector<KtToken> lex_kotlin(std::string_view src) {
    std::vector<KtToken> out;
    out.reserve(src.size() / 4 + 16);
    size_t n = src.size(), i = 0;
    int line = 1, col = 1;
    // Skip UTF-8 BOM if present
    if (n >= 3 && static_cast<unsigned char>(src[0]) == 0xEF &&
        static_cast<unsigned char>(src[1]) == 0xBB &&
        static_cast<unsigned char>(src[2]) == 0xBF) {
        i = 3;
    }
    auto adv = [&]() -> char {
        char c = src[i++];
        if (c == '\n') { ++line; col = 1; } else { ++col; }
        return c;
    };

    while (i < n) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r') { adv(); continue; }
        if (c == '\n') {
            int sl = line, sc = col;
            adv();
            if (!out.empty() && out.back().kind != KTok::Newline) {
                out.push_back({KTok::Newline, "\n", sl, sc});
            }
            continue;
        }
        if (c == '/' && i + 1 < n) {
            if (src[i + 1] == '/') { while (i < n && src[i] != '\n') adv(); continue; }
            if (src[i + 1] == '*') {
                int sl = line, sc = col;
                adv(); adv();
                int depth = 1;
                while (i + 1 < n && depth > 0) {
                    if (src[i] == '/' && src[i + 1] == '*') { adv(); adv(); ++depth; }
                    else if (src[i] == '*' && src[i + 1] == '/') { adv(); adv(); --depth; }
                    else adv();
                }
                if (depth > 0) {
                    while (i < n) adv();
                    out.push_back({KTok::Invalid, "/*unterminated", sl, sc});
                }
                continue;
            }
        }
        int sl = line, sc = col;
        size_t start = i;
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            adv();
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) adv();
            std::string_view sv = src.substr(start, i - start);
            out.push_back({kt_keyword(sv), std::string(sv), sl, sc});
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            bool is_fp = false;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X' || src[i + 1] == 'b' || src[i + 1] == 'B')) {
                adv(); adv();
                while (i < n && (std::isxdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) adv();
            } else {
                while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) adv();
                if (i + 1 < n && src[i] == '.' && std::isdigit(static_cast<unsigned char>(src[i + 1]))) {
                    is_fp = true; adv();
                    while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) adv();
                }
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    is_fp = true; adv();
                    if (i < n && (src[i] == '+' || src[i] == '-')) adv();
                    while (i < n && (std::isdigit(static_cast<unsigned char>(src[i])) || src[i] == '_')) adv();
                }
            }
            KTok k = is_fp ? KTok::DoubleLit : KTok::IntLit;
            if (i < n) {
                if (!is_fp && (src[i] == 'L' || src[i] == 'l')) { adv(); k = KTok::LongLit; }
                else if (src[i] == 'f' || src[i] == 'F') { adv(); k = KTok::FloatLit; }
            }
            out.push_back({k, std::string(src.substr(start, i - start)), sl, sc});
            continue;
        }
        if (c == '"') {
            bool closed = false;
            if (i + 2 < n && src[i + 1] == '"' && src[i + 2] == '"') {
                adv(); adv(); adv();
                while (i < n) {
                    if (i + 2 < n && src[i] == '"' && src[i + 1] == '"' && src[i + 2] == '"') {
                        adv(); adv(); adv(); closed = true; break;
                    }
                    adv();
                }
            } else {
                adv();
                while (i < n && src[i] != '"' && src[i] != '\n') {
                    if (src[i] == '\\' && i + 1 < n) { adv(); adv(); continue; }
                    // Track balanced `${...}` string templates (including nested quoted strings)
                    if (src[i] == '$' && i + 1 < n && src[i + 1] == '{') {
                        adv(); adv();
                        int bd = 1;
                        while (i < n && bd > 0) {
                            if (src[i] == '"') {
                                adv();
                                while (i < n && src[i] != '"' && src[i] != '\n') {
                                    if (src[i] == '\\' && i + 1 < n) { adv(); adv(); continue; }
                                    adv();
                                }
                                if (i < n && src[i] == '"') adv();
                            } else if (src[i] == '{') { ++bd; adv(); }
                            else if (src[i] == '}') { --bd; adv(); }
                            else adv();
                        }
                        continue;
                    }
                    adv();
                }
                if (i < n && src[i] == '"') { adv(); closed = true; }
            }
            out.push_back({closed ? KTok::StringLit : KTok::Invalid,
                           std::string(src.substr(start, i - start)), sl, sc});
            continue;
        }
        if (c == '\'') {
            bool closed = false;
            adv();
            while (i < n && src[i] != '\'' && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n) { adv(); adv(); continue; }
                adv();
            }
            if (i < n && src[i] == '\'') { adv(); closed = true; }
            out.push_back({closed ? KTok::CharLit : KTok::Invalid,
                           std::string(src.substr(start, i - start)), sl, sc});
            continue;
        }

        adv();
        auto match = [&](char ch) -> bool { if (i < n && src[i] == ch) { adv(); return true; } return false; };
        KTok k = KTok::Eof;
        switch (c) {
            case '(': k = KTok::LParen; break;
            case ')': k = KTok::RParen; break;
            case '{': k = KTok::LBrace; break;
            case '}': k = KTok::RBrace; break;
            case '[': k = KTok::LBracket; break;
            case ']': k = KTok::RBracket; break;
            case ',': k = KTok::Comma; break;
            case ';': k = KTok::Semi; break;
            case '@': k = KTok::At; break;
            case '.': k = match('.') ? KTok::DotDot : KTok::Dot; break;
            case ':': k = match(':') ? KTok::ColonColon : KTok::Colon; break;
            case '?':
                if (match('.')) k = KTok::QuestionDot;
                else if (match(':')) k = KTok::QuestionColon;
                else k = KTok::Question;
                break;
            case '!':
                if (match('!')) k = KTok::BangBang;
                else if (match('=')) k = match('=') ? KTok::NeqEq : KTok::Neq;
                else k = KTok::Bang;
                break;
            case '=':
                if (match('=')) k = match('=') ? KTok::EqEqEq : KTok::Eq;
                else k = KTok::Assign;
                break;
            case '<': k = match('=') ? KTok::Le : KTok::Lt; break;
            case '>': k = match('=') ? KTok::Ge : KTok::Gt; break;
            case '+':
                if (match('+')) k = KTok::PlusPlus;
                else if (match('=')) k = KTok::PlusAssign;
                else k = KTok::Plus;
                break;
            case '-':
                if (match('>')) k = KTok::Arrow;
                else if (match('-')) k = KTok::MinusMinus;
                else if (match('=')) k = KTok::MinusAssign;
                else k = KTok::Minus;
                break;
            case '*': k = match('=') ? KTok::StarAssign : KTok::Star; break;
            case '/': k = match('=') ? KTok::SlashAssign : KTok::Slash; break;
            case '%': k = match('=') ? KTok::PercentAssign : KTok::Percent; break;
            case '&': k = match('&') ? KTok::AmpAmp : KTok::Invalid; break;
            case '|': k = match('|') ? KTok::PipePipe : KTok::Invalid; break;
            default: k = KTok::Invalid; break;
        }
        if (k != KTok::Eof) out.push_back({k, std::string(src.substr(start, i - start)), sl, sc});
    }
    out.push_back({KTok::Eof, "", line, col});
    return out;
}

std::string facade_class_name(const std::string& filename) {
    std::string stem = fs::path(filename).stem().string();
    if (stem.empty()) return "MainKt";
    stem[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(stem[0])));
    return stem + "Kt";
}

TypeRef map_kt_type(const std::string& kt_name, bool nullable, const std::vector<TypeRef>& targs) {
    TypeRef tr;
    if (kt_name == "Int") tr.name = nullable ? "java.lang.Integer" : "int";
    else if (kt_name == "Long") tr.name = nullable ? "java.lang.Long" : "long";
    else if (kt_name == "Float") tr.name = nullable ? "java.lang.Float" : "float";
    else if (kt_name == "Double") tr.name = nullable ? "java.lang.Double" : "double";
    else if (kt_name == "Boolean") tr.name = nullable ? "java.lang.Boolean" : "boolean";
    else if (kt_name == "Char") tr.name = nullable ? "java.lang.Character" : "char";
    else if (kt_name == "Byte") tr.name = nullable ? "java.lang.Byte" : "byte";
    else if (kt_name == "Short") tr.name = nullable ? "java.lang.Short" : "short";
    else if (kt_name == "Unit") tr.name = "void";
    else if (kt_name == "Any") tr.name = "java.lang.Object";
    else if (kt_name == "String") tr.name = "java.lang.String";
    else if (kt_name == "IntArray") { tr.name = "int"; tr.array_dims = 1; }
    else if (kt_name == "LongArray") { tr.name = "long"; tr.array_dims = 1; }
    else if (kt_name == "ByteArray") { tr.name = "byte"; tr.array_dims = 1; }
    else if (kt_name == "DoubleArray") { tr.name = "double"; tr.array_dims = 1; }
    else if (kt_name == "FloatArray") { tr.name = "float"; tr.array_dims = 1; }
    else if (kt_name == "BooleanArray") { tr.name = "boolean"; tr.array_dims = 1; }
    else if (kt_name == "CharArray") { tr.name = "char"; tr.array_dims = 1; }
    else if (kt_name == "Array" && !targs.empty()) {
        tr = targs[0];
        tr.array_dims++;
    } else if (kt_name == "List" || kt_name == "MutableList") {
        tr.name = "java.util.List"; tr.type_args = targs;
    } else if (kt_name == "Map" || kt_name == "MutableMap") {
        tr.name = "java.util.Map"; tr.type_args = targs;
    } else if (kt_name == "Set" || kt_name == "MutableSet") {
        tr.name = "java.util.Set"; tr.type_args = targs;
    } else {
        tr.name = kt_name;
        tr.type_args = targs;
    }
    return tr;
}

std::string cap_first(const std::string& s) {
    if (s.empty()) return s;
    std::string r = s;
    r[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(r[0])));
    return r;
}

class KtParser {
public:
    KtParser(const std::string& filename, const std::vector<KtToken>& toks, Diagnostics& diag)
        : file_(filename), toks_(toks), diag_(diag) {}

    std::unique_ptr<CompilationUnit> parse() {
        auto cu = std::make_unique<CompilationUnit>();
        cu->filename = file_;
        skip_nl();

        if (match(KTok::KwPackage)) {
            cu->package_name = parse_qname();
            skip_stmt_end();
        }
        while (check(KTok::KwImport)) {
            advance();
            ImportDecl imp;
            imp.path = parse_ident();
            while (match(KTok::Dot)) {
                if (match(KTok::Star)) { imp.is_wildcard = true; break; }
                imp.path += '.';
                imp.path += parse_ident();
            }
            cu->imports.push_back(std::move(imp));
            skip_stmt_end();
        }

        // Top-level facade class `<FileName>Kt` for top-level fun/val/var
        auto facade = std::make_unique<ClassDecl>();
        facade->kind = ClassDecl::Class;
        facade->access_flags = ACC_PUBLIC | ACC_FINAL | ACC_SUPER;
        facade->name = facade_class_name(file_);
        facade->line = 1;
        bool has_facade_members = false;

        while (!at_end()) {
            skip_stmt_end();
            if (at_end()) break;
            Mods m = parse_mods();
            if (check(KTok::KwClass) || check(KTok::KwInterface) || check(KTok::KwObject) || check(KTok::KwEnum)) {
                auto cls = parse_class(m);
                if (cls) {
                    if (cls->kind == ClassDecl::Class || cls->kind == ClassDecl::Enum || cls->kind == ClassDecl::Interface) {
                        known_classes_.insert(cls->name);
                    }
                    cu->types.push_back(std::move(cls));
                }
            } else if (check(KTok::KwFun)) {
                auto md = parse_fun(m, true, false);
                facade->methods.push_back(std::move(md));
                has_facade_members = true;
            } else if (check(KTok::KwVal) || check(KTok::KwVar)) {
                auto fd = parse_prop_field(m, true);
                facade->fields.push_back(std::move(fd));
                has_facade_members = true;
            } else {
                diag_.error(file_, peek().line, peek().col, "unexpected Kotlin top-level token '" + peek().text + "'");
                advance();
            }
        }

        if (has_facade_members) {
            cu->types.push_back(std::move(facade));
        }
        return cu;
    }

private:
    const std::string& file_;
    const std::vector<KtToken>& toks_;
    Diagnostics& diag_;
    size_t pos_ = 0;
    std::unordered_set<std::string> known_classes_;

    const KtToken& peek(size_t off = 0) const {
        size_t idx = pos_ + off;
        return idx < toks_.size() ? toks_[idx] : toks_.back();
    }
    bool at_end() const { return peek().kind == KTok::Eof; }
    bool check(KTok k, size_t off = 0) const { return peek(off).kind == k; }
    const KtToken& advance() {
        if (pos_ + 1 < toks_.size()) return toks_[pos_++];
        return toks_.back();
    }
    bool match(KTok k) { if (check(k)) { advance(); return true; } return false; }
    void skip_nl() { while (check(KTok::Newline)) advance(); }
    void skip_stmt_end() { while (check(KTok::Newline) || check(KTok::Semi)) advance(); }
    bool expect(KTok k) {
        skip_nl();
        if (match(k)) return true;
        diag_.error(file_, peek().line, peek().col, "unexpected token '" + peek().text + "'");
        return false;
    }

    std::string parse_ident() {
        if (check(KTok::Ident)) return advance().text;
        diag_.error(file_, peek().line, peek().col, "expected identifier, got '" + peek().text + "'");
        return "_err_";
    }

    std::string parse_qname() {
        std::string s = parse_ident();
        while (check(KTok::Dot) && check(KTok::Ident, 1)) {
            advance();
            s += '.';
            s += parse_ident();
        }
        return s;
    }

    struct Mods {
        uint16_t flags = ACC_PUBLIC;
        bool is_data = false;
        bool is_open = false;
        bool is_override = false;
    };

    Mods parse_mods() {
        Mods m;
        while (true) {
            skip_nl();
            if (check(KTok::At)) {
                advance();
                parse_qname();
                if (match(KTok::LParen)) {
                    int d = 1;
                    while (!at_end() && d > 0) {
                        if (check(KTok::LParen)) ++d;
                        else if (check(KTok::RParen)) --d;
                        advance();
                    }
                }
            } else if (match(KTok::KwPublic) || match(KTok::KwInternal)) { m.flags = (m.flags & ~uint16_t(ACC_PRIVATE | ACC_PROTECTED)) | ACC_PUBLIC; }
            else if (match(KTok::KwPrivate)) { m.flags = (m.flags & ~uint16_t(ACC_PUBLIC | ACC_PROTECTED)) | ACC_PRIVATE; }
            else if (match(KTok::KwProtected)) { m.flags = (m.flags & ~uint16_t(ACC_PUBLIC | ACC_PRIVATE)) | ACC_PROTECTED; }
            else if (match(KTok::KwAbstract)) { m.flags |= ACC_ABSTRACT; m.is_open = true; }
            else if (match(KTok::KwOpen)) { m.is_open = true; }
            else if (match(KTok::KwFinal)) { m.flags |= ACC_FINAL; }
            else if (match(KTok::KwData)) { m.is_data = true; }
            else if (match(KTok::KwOverride)) { m.is_override = true; }
            else break;
        }
        return m;
    }

    TypeRef parse_type() {
        skip_nl();
        std::string name = parse_qname();
        std::vector<TypeRef> targs;
        if (match(KTok::Lt)) {
            if (!check(KTok::Gt)) {
                do {
                    skip_nl();
                    if (check(KTok::Star)) { advance(); TypeRef o; o.name = "java.lang.Object"; targs.push_back(o); }
                    else targs.push_back(parse_type());
                } while (match(KTok::Comma));
            }
            expect(KTok::Gt);
        }
        bool nullable = match(KTok::Question);
        return map_kt_type(name, nullable, targs);
    }

    std::unique_ptr<ClassDecl> parse_class(const Mods& m) {
        auto cls = std::make_unique<ClassDecl>();
        cls->line = peek().line;
        cls->access_flags = m.flags | ACC_SUPER;
        bool is_object = false;

        if (match(KTok::KwInterface)) {
            cls->kind = ClassDecl::Interface;
            cls->access_flags = (m.flags | ACC_INTERFACE | ACC_ABSTRACT) & ~ACC_SUPER;
        } else if (match(KTok::KwEnum)) {
            expect(KTok::KwClass);
            cls->kind = ClassDecl::Enum;
            cls->access_flags |= ACC_ENUM;
        } else if (match(KTok::KwObject)) {
            cls->kind = ClassDecl::Class;
            is_object = true;
        } else {
            expect(KTok::KwClass);
            cls->kind = ClassDecl::Class;
        }

        cls->name = parse_ident();
        known_classes_.insert(cls->name);

        // Optional generic type params <T, U>
        if (match(KTok::Lt)) {
            while (!at_end() && !check(KTok::Gt)) {
                cls->type_params.push_back(parse_ident());
                if (match(KTok::Colon)) parse_type();
                if (!match(KTok::Comma)) break;
            }
            expect(KTok::Gt);
        }

        // Primary constructor `(val x: Int, var y: String = "hi")`
        struct PrimProp { bool is_prop; bool is_val; ParamDecl param; };
        std::vector<PrimProp> prim_props;
        bool has_prim_ctor = false;
        if (match(KTok::LParen)) {
            has_prim_ctor = true;
            skip_nl();
            while (!at_end() && !check(KTok::RParen)) {
                skip_nl();
                parse_mods();
                bool is_prop = false, is_val = true;
                if (match(KTok::KwVal)) { is_prop = true; is_val = true; }
                else if (match(KTok::KwVar)) { is_prop = true; is_val = false; }
                ParamDecl pd;
                pd.name = parse_ident();
                expect(KTok::Colon);
                pd.type = parse_type();
                if (match(KTok::Assign)) {
                    // skip default arg expr for now
                    parse_expr();
                }
                prim_props.push_back({is_prop, is_val, std::move(pd)});
                skip_nl();
                if (!match(KTok::Comma)) break;
                skip_nl();
            }
            expect(KTok::RParen);
        }

        // Supertypes `: Base(args), Iface1, Iface2`
        std::vector<ExprPtr> super_args;
        skip_nl();
        if (match(KTok::Colon)) {
            do {
                skip_nl();
                TypeRef st = parse_type();
                if (match(KTok::LParen)) {
                    // Superclass constructor call!
                    cls->extends_type = st;
                    skip_nl();
                    if (!check(KTok::RParen)) {
                        do { skip_nl(); super_args.push_back(parse_expr()); skip_nl(); } while (match(KTok::Comma));
                    }
                    expect(KTok::RParen);
                } else {
                    cls->implements_types.push_back(st);
                }
            } while (match(KTok::Comma));
        }

        // Generate fields, constructor, getters/setters from primary constructor
        if (has_prim_ctor) {
            MethodDecl ctor;
            ctor.access_flags = (cls->kind == ClassDecl::Enum) ? ACC_PRIVATE : ACC_PUBLIC;
            ctor.is_constructor = true;
            ctor.name = "<init>";
            ctor.return_type.name = "void";
            ctor.line = cls->line;
            ctor.body = std::make_unique<Stmt>();
            ctor.body->kind = Stmt::Block;

            if (!super_args.empty()) {
                auto es = std::make_unique<Stmt>(); es->kind = Stmt::ExprStmt;
                auto sc = std::make_unique<Expr>(); sc->kind = Expr::MethodCall; sc->name = "super";
                sc->args = std::move(super_args);
                es->expr = std::move(sc);
                ctor.body->stmts.push_back(std::move(es));
            }

            for (const auto& pp : prim_props) {
                ctor.params.push_back(pp.param);
                if (pp.is_prop) {
                    FieldDecl fd;
                    fd.access_flags = ACC_PUBLIC | (pp.is_val ? ACC_FINAL : 0);
                    fd.type = pp.param.type;
                    VarDeclarator vd; vd.name = pp.param.name;
                    fd.vars.push_back(std::move(vd));
                    cls->fields.push_back(std::move(fd));

                    // Assign `this.name = name;`
                    auto es = std::make_unique<Stmt>(); es->kind = Stmt::ExprStmt;
                    auto as = std::make_unique<Expr>(); as->kind = Expr::Binary; as->op = "=";
                    as->lhs = std::make_unique<Expr>(); as->lhs->kind = Expr::FieldAccess;
                    as->lhs->lhs = std::make_unique<Expr>(); as->lhs->lhs->kind = Expr::This;
                    as->lhs->name = pp.param.name;
                    as->rhs = std::make_unique<Expr>(); as->rhs->kind = Expr::Ident; as->rhs->name = pp.param.name;
                    es->expr = std::move(as);
                    ctor.body->stmts.push_back(std::move(es));

                    // Getter `getName()`
                    MethodDecl get;
                    get.access_flags = ACC_PUBLIC;
                    get.return_type = pp.param.type;
                    get.name = "get" + cap_first(pp.param.name);
                    get.body = std::make_unique<Stmt>(); get.body->kind = Stmt::Block;
                    auto rt = std::make_unique<Stmt>(); rt->kind = Stmt::Return;
                    auto fa = std::make_unique<Expr>(); fa->kind = Expr::FieldAccess;
                    fa->lhs = std::make_unique<Expr>(); fa->lhs->kind = Expr::This;
                    fa->name = pp.param.name;
                    rt->expr = std::move(fa);
                    get.body->stmts.push_back(std::move(rt));
                    cls->methods.push_back(std::move(get));
                }
            }
            cls->methods.push_back(std::move(ctor));

            // For `data class`: synthesize `toString()`!
            if (m.is_data && !prim_props.empty()) {
                MethodDecl ts;
                ts.access_flags = ACC_PUBLIC;
                ts.return_type.name = "java.lang.String";
                ts.name = "toString";
                ts.body = std::make_unique<Stmt>(); ts.body->kind = Stmt::Block;
                auto rt = std::make_unique<Stmt>(); rt->kind = Stmt::Return;
                auto make_str = [](const std::string& v) {
                    auto e = std::make_unique<Expr>(); e->kind = Expr::StringLit; e->str_val = v; return e;
                };
                auto cat = [](ExprPtr a, ExprPtr b) {
                    auto e = std::make_unique<Expr>(); e->kind = Expr::Binary; e->op = "+";
                    e->lhs = std::move(a); e->rhs = std::move(b); return e;
                };
                ExprPtr acc = make_str(cls->name + "(");
                bool first = true;
                for (const auto& pp : prim_props) {
                    if (!pp.is_prop) continue;
                    acc = cat(std::move(acc), make_str((first ? "" : ", ") + pp.param.name + "="));
                    first = false;
                    auto fa = std::make_unique<Expr>(); fa->kind = Expr::FieldAccess;
                    fa->lhs = std::make_unique<Expr>(); fa->lhs->kind = Expr::This;
                    fa->name = pp.param.name;
                    acc = cat(std::move(acc), std::move(fa));
                }
                acc = cat(std::move(acc), make_str(")"));
                rt->expr = std::move(acc);
                ts.body->stmts.push_back(std::move(rt));
                cls->methods.push_back(std::move(ts));
            }
        }

        // Singleton `object Foo`: add `public static final Foo INSTANCE = new Foo();`
        if (is_object) {
            FieldDecl inst;
            inst.access_flags = ACC_PUBLIC | ACC_STATIC | ACC_FINAL;
            inst.type.name = cls->name;
            VarDeclarator vd; vd.name = "INSTANCE";
            vd.init = std::make_unique<Expr>();
            vd.init->kind = Expr::NewObj;
            vd.init->type_ref.name = cls->name;
            inst.vars.push_back(std::move(vd));
            cls->fields.push_back(std::move(inst));
        }

        // Optional class body `{ ... }`
        skip_nl();
        if (match(KTok::LBrace)) {
            skip_stmt_end();
            if (cls->kind == ClassDecl::Enum) {
                while (!at_end() && !check(KTok::RBrace) && !check(KTok::Semi)) {
                    skip_nl();
                    if (check(KTok::RBrace) || check(KTok::Semi)) break;
                    EnumConstDecl ec;
                    ec.line = peek().line;
                    ec.name = parse_ident();
                    if (match(KTok::LParen)) {
                        skip_nl();
                        if (!check(KTok::RParen)) {
                            do { skip_nl(); ec.args.push_back(parse_expr()); skip_nl(); } while (match(KTok::Comma));
                        }
                        expect(KTok::RParen);
                    }
                    cls->enum_constants.push_back(std::move(ec));
                    skip_nl();
                    if (!match(KTok::Comma)) break;
                    skip_nl();
                }
                match(KTok::Semi);
                skip_stmt_end();
            }

            bool in_iface = (cls->kind == ClassDecl::Interface);
            while (!at_end() && !check(KTok::RBrace)) {
                skip_stmt_end();
                if (check(KTok::RBrace)) break;
                if (match(KTok::KwInit)) {
                    InitBlock ib;
                    ib.is_static = false;
                    ib.line = peek().line;
                    ib.body = parse_block();
                    cls->init_blocks.push_back(std::move(ib));
                    continue;
                }
                Mods mm = parse_mods();
                if (check(KTok::KwFun)) {
                    // For `object`, also make methods static-callable? Keep instance on INSTANCE, plus static?
                    // Standard Kotlin object methods are instance methods accessed via Foo.INSTANCE.bar() OR we can
                    // make `object` methods static so `Foo.bar()` works directly in our lowered Java AST!
                    cls->methods.push_back(parse_fun(mm, is_object, in_iface));
                } else if (check(KTok::KwVal) || check(KTok::KwVar)) {
                    cls->fields.push_back(parse_prop_field(mm, is_object));
                } else if (check(KTok::KwClass) || check(KTok::KwInterface) || check(KTok::KwObject) || check(KTok::KwEnum)) {
                    auto nc = parse_class(mm);
                    if (nc) cls->nested_classes.push_back(std::move(nc));
                } else {
                    diag_.error(file_, peek().line, peek().col, "unexpected token in Kotlin class body: '" + peek().text + "'");
                    advance();
                }
            }
            expect(KTok::RBrace);
        }
        return cls;
    }

    FieldDecl parse_prop_field(const Mods& m, bool is_static) {
        FieldDecl fd;
        fd.line = peek().line;
        bool is_val = match(KTok::KwVal);
        if (!is_val) expect(KTok::KwVar);
        fd.access_flags = m.flags | (is_static ? ACC_STATIC : 0) | (is_val ? ACC_FINAL : 0);
        VarDeclarator vd;
        vd.name = parse_ident();
        if (match(KTok::Colon)) {
            fd.type = parse_type();
        } else {
            fd.type.name = "java.lang.Object";
        }
        if (match(KTok::Assign)) {
            vd.init = parse_expr();
            if (fd.type.name == "java.lang.Object") fd.type = infer_simple_type(vd.init.get());
        }
        fd.vars.push_back(std::move(vd));
        skip_stmt_end();
        return fd;
    }

    TypeRef infer_simple_type(const Expr* e) {
        TypeRef tr; tr.name = "java.lang.Object";
        if (!e) return tr;
        if (e->kind == Expr::IntLit) tr.name = "int";
        else if (e->kind == Expr::LongLit) tr.name = "long";
        else if (e->kind == Expr::FloatLit) tr.name = "float";
        else if (e->kind == Expr::DoubleLit) tr.name = "double";
        else if (e->kind == Expr::BoolLit) tr.name = "boolean";
        else if (e->kind == Expr::CharLit) tr.name = "char";
        else if (e->kind == Expr::StringLit) tr.name = "java.lang.String";
        else if (e->kind == Expr::NewObj) tr = e->type_ref;
        else if (e->kind == Expr::NewArray) tr = e->type_ref;
        return tr;
    }

    MethodDecl parse_fun(const Mods& m, bool is_static, bool in_iface) {
        MethodDecl md;
        md.line = peek().line;
        expect(KTok::KwFun);
        md.access_flags = m.flags | (is_static ? ACC_STATIC : 0);
        if (in_iface) md.access_flags |= ACC_PUBLIC;
        md.name = parse_ident();

        expect(KTok::LParen);
        skip_nl();
        if (!check(KTok::RParen)) {
            do {
                skip_nl();
                if (check(KTok::RParen)) break;
                ParamDecl p;
                p.name = parse_ident();
                expect(KTok::Colon);
                p.type = parse_type();
                md.params.push_back(std::move(p));
                skip_nl();
            } while (match(KTok::Comma));
        }
        expect(KTok::RParen);

        // Kotlin parameterless `fun main()` -> JVM `public static void main(String[] args)`!
        if (is_static && md.name == "main" && md.params.empty()) {
            ParamDecl args_p;
            args_p.name = "$args";
            args_p.type.name = "java.lang.String";
            args_p.type.array_dims = 1;
            md.params.push_back(std::move(args_p));
        }

        if (match(KTok::Colon)) {
            md.return_type = parse_type();
        } else {
            md.return_type.name = "void";
        }

        skip_nl();
        if (match(KTok::Assign)) {
            ExprPtr ex = parse_expr();
            if (md.return_type.name == "void") md.return_type = infer_simple_type(ex.get());
            md.body = std::make_unique<Stmt>();
            md.body->kind = Stmt::Block; md.body->line = md.line;
            auto rs = std::make_unique<Stmt>();
            rs->kind = (md.return_type.name == "void") ? Stmt::ExprStmt : Stmt::Return;
            rs->line = ex->line;
            rs->expr = std::move(ex);
            md.body->stmts.push_back(std::move(rs));
        } else if (check(KTok::LBrace)) {
            md.body = parse_block();
        } else {
            if (in_iface) md.access_flags |= ACC_ABSTRACT;
        }
        skip_stmt_end();
        return md;
    }

    StmtPtr parse_block() {
        auto blk = std::make_unique<Stmt>();
        blk->kind = Stmt::Block;
        blk->line = peek().line;
        expect(KTok::LBrace);
        skip_stmt_end();
        while (!at_end() && !check(KTok::RBrace)) {
            auto st = parse_stmt();
            if (st) blk->stmts.push_back(std::move(st));
            skip_stmt_end();
        }
        expect(KTok::RBrace);
        return blk;
    }

    StmtPtr parse_stmt() {
        skip_stmt_end();
        int ln = peek().line;
        if (check(KTok::LBrace)) return parse_block();

        if (check(KTok::KwVal) || check(KTok::KwVar)) {
            bool is_val = match(KTok::KwVal);
            if (!is_val) advance();
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::VarDecl; s->line = ln; s->var_final = is_val;
            VarDeclarator vd;
            vd.name = parse_ident();
            if (match(KTok::Colon)) s->var_type = parse_type();
            else s->var_type.name = "var";
            if (match(KTok::Assign)) vd.init = parse_expr();
            s->vars.push_back(std::move(vd));
            return s;
        }
        if (match(KTok::KwIf)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::If; s->line = ln;
            expect(KTok::LParen); s->expr = parse_expr(); expect(KTok::RParen);
            skip_nl();
            s->then_stmt = parse_stmt();
            skip_nl();
            if (match(KTok::KwElse)) { skip_nl(); s->else_stmt = parse_stmt(); }
            return s;
        }
        if (match(KTok::KwWhile)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::While; s->line = ln;
            expect(KTok::LParen); s->expr = parse_expr(); expect(KTok::RParen);
            skip_nl();
            s->then_stmt = parse_stmt();
            return s;
        }
        if (match(KTok::KwDo)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::DoWhile; s->line = ln;
            skip_nl();
            s->then_stmt = parse_stmt();
            skip_nl();
            expect(KTok::KwWhile); expect(KTok::LParen); s->expr = parse_expr(); expect(KTok::RParen);
            return s;
        }
        if (match(KTok::KwFor)) {
            expect(KTok::LParen);
            std::string vname = parse_ident();
            expect(KTok::KwIn);
            ExprPtr start_e = parse_expr();
            // Range `for (i in a..b)` or `for (i in a until b)`
            bool is_incl = match(KTok::DotDot);
            bool is_until = !is_incl && (check(KTok::Ident) && peek().text == "until" && (advance(), true));
            if (is_incl || is_until) {
                ExprPtr end_e = parse_expr();
                expect(KTok::RParen);
                skip_nl();
                auto fs = std::make_unique<Stmt>();
                fs->kind = Stmt::For; fs->line = ln;
                // init: `int vname = start_e;`
                auto init = std::make_unique<Stmt>();
                init->kind = Stmt::VarDecl; init->line = ln;
                init->var_type.name = "int";
                VarDeclarator vd; vd.name = vname; vd.init = std::move(start_e);
                init->vars.push_back(std::move(vd));
                fs->init_stmt = std::move(init);
                // cond: `vname <= end_e` (or `<` for until)
                auto cond = std::make_unique<Expr>();
                cond->kind = Expr::Binary; cond->line = ln;
                cond->op = is_incl ? "<=" : "<";
                cond->lhs = std::make_unique<Expr>(); cond->lhs->kind = Expr::Ident; cond->lhs->name = vname;
                cond->rhs = std::move(end_e);
                fs->expr = std::move(cond);
                // update: `vname++`
                auto upd = std::make_unique<Expr>();
                upd->kind = Expr::Unary; upd->line = ln; upd->op = "++post";
                upd->lhs = std::make_unique<Expr>(); upd->lhs->kind = Expr::Ident; upd->lhs->name = vname;
                fs->for_updates.push_back(std::move(upd));
                fs->then_stmt = parse_stmt();
                return fs;
            }
            expect(KTok::RParen);
            skip_nl();
            auto fe = std::make_unique<Stmt>();
            fe->kind = Stmt::ForEach; fe->line = ln;
            fe->var_type.name = "var";
            VarDeclarator vd; vd.name = vname;
            fe->vars.push_back(std::move(vd));
            fe->expr = std::move(start_e);
            fe->then_stmt = parse_stmt();
            return fe;
        }
        if (match(KTok::KwWhen)) {
            return parse_when_stmt(ln);
        }
        if (match(KTok::KwReturn)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Return; s->line = ln;
            if (!check(KTok::Newline) && !check(KTok::Semi) && !check(KTok::RBrace) && !at_end()) {
                s->expr = parse_expr();
            }
            return s;
        }
        if (match(KTok::KwThrow)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Throw; s->line = ln;
            s->expr = parse_expr();
            return s;
        }
        if (match(KTok::KwBreak)) { auto s = std::make_unique<Stmt>(); s->kind = Stmt::Break; s->line = ln; return s; }
        if (match(KTok::KwContinue)) { auto s = std::make_unique<Stmt>(); s->kind = Stmt::Continue; s->line = ln; return s; }
        if (match(KTok::KwTry)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Try; s->line = ln;
            skip_nl();
            s->then_stmt = parse_block();
            skip_nl();
            while (match(KTok::KwCatch)) {
                CatchClause cc;
                expect(KTok::LParen);
                cc.var_name = parse_ident();
                expect(KTok::Colon);
                cc.types.push_back(parse_type());
                expect(KTok::RParen);
                skip_nl();
                cc.body = parse_block();
                s->catches.push_back(std::move(cc));
                skip_nl();
            }
            if (match(KTok::KwFinally)) { skip_nl(); s->else_stmt = parse_block(); }
            return s;
        }

        auto es = std::make_unique<Stmt>();
        es->kind = Stmt::ExprStmt; es->line = ln;
        es->expr = parse_expr();
        return es;
    }

    StmtPtr parse_when_stmt(int ln) {
        auto sw = std::make_unique<Stmt>();
        sw->kind = Stmt::Switch; sw->line = ln;
        expect(KTok::LParen);
        sw->expr = parse_expr();
        expect(KTok::RParen);
        expect(KTok::LBrace);
        skip_stmt_end();
        while (!at_end() && !check(KTok::RBrace)) {
            SwitchGroup g;
            if (match(KTok::KwElse)) {
                g.is_default = true;
            } else {
                do { skip_nl(); g.case_labels.push_back(parse_expr()); } while (match(KTok::Comma));
            }
            expect(KTok::Arrow);
            skip_nl();
            g.stmts.push_back(parse_stmt());
            auto brk = std::make_unique<Stmt>(); brk->kind = Stmt::Break; brk->line = peek().line;
            g.stmts.push_back(std::move(brk));
            sw->switch_groups.push_back(std::move(g));
            skip_stmt_end();
        }
        expect(KTok::RBrace);
        return sw;
    }

    // Expressions
    ExprPtr parse_expr() { return parse_assign(); }

    ExprPtr parse_assign() {
        ExprPtr lhs = parse_elvis();
        KTok k = peek().kind;
        if (k == KTok::Assign || k == KTok::PlusAssign || k == KTok::MinusAssign ||
            k == KTok::StarAssign || k == KTok::SlashAssign || k == KTok::PercentAssign) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = advance().text;
            e->lhs = std::move(lhs); e->rhs = parse_assign();
            return e;
        }
        return lhs;
    }

    // `a ?: b` -> `(a != null) ? a : b`
    ExprPtr parse_elvis() {
        ExprPtr lhs = parse_or();
        while (match(KTok::QuestionColon)) {
            int ln = lhs->line;
            ExprPtr rhs = parse_or();
            // Lower cleanly for idempotent expressions (Ident / FieldAccess) via ternary
            auto cond = std::make_unique<Expr>();
            cond->kind = Expr::Binary; cond->line = ln; cond->op = "!=";
            cond->lhs = clone_simple(lhs.get());
            cond->rhs = std::make_unique<Expr>(); cond->rhs->kind = Expr::NullLit; cond->rhs->line = ln;
            auto t = std::make_unique<Expr>();
            t->kind = Expr::Ternary; t->line = ln;
            t->lhs = std::move(cond);
            t->rhs = std::move(lhs);
            t->third = std::move(rhs);
            lhs = std::move(t);
        }
        return lhs;
    }

    ExprPtr clone_simple(const Expr* e) {
        auto c = std::make_unique<Expr>();
        c->kind = e->kind; c->line = e->line; c->name = e->name; c->op = e->op;
        c->int_val = e->int_val; c->float_val = e->float_val; c->str_val = e->str_val; c->bool_val = e->bool_val;
        if (e->lhs) c->lhs = clone_simple(e->lhs.get());
        if (e->rhs) c->rhs = clone_simple(e->rhs.get());
        return c;
    }

    ExprPtr parse_or() {
        ExprPtr l = parse_and();
        while (match(KTok::PipePipe)) {
            auto e = std::make_unique<Expr>(); e->kind = Expr::Binary; e->line = l->line; e->op = "||";
            e->lhs = std::move(l); e->rhs = parse_and(); l = std::move(e);
        }
        return l;
    }

    ExprPtr parse_and() {
        ExprPtr l = parse_eq();
        while (match(KTok::AmpAmp)) {
            auto e = std::make_unique<Expr>(); e->kind = Expr::Binary; e->line = l->line; e->op = "&&";
            e->lhs = std::move(l); e->rhs = parse_eq(); l = std::move(e);
        }
        return l;
    }

    ExprPtr parse_eq() {
        ExprPtr l = parse_rel();
        while (check(KTok::Eq) || check(KTok::Neq) || check(KTok::EqEqEq) || check(KTok::NeqEq)) {
            KTok k = advance().kind;
            ExprPtr r = parse_rel();
            if (k == KTok::EqEqEq || k == KTok::NeqEq || l->kind == Expr::NullLit || r->kind == Expr::NullLit ||
                l->kind == Expr::IntLit || r->kind == Expr::IntLit || l->kind == Expr::BoolLit || r->kind == Expr::BoolLit) {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::Binary; e->line = l->line;
                e->op = (k == KTok::Eq || k == KTok::EqEqEq) ? "==" : "!=";
                e->lhs = std::move(l); e->rhs = std::move(r);
                l = std::move(e);
            } else {
                // Structural equality `Objects.equals(l, r)` for objects/Strings or `==` for primitives:
                // Use Java `==` for non-String/Ident, and `l.equals(r)` if String literal involved!
                if (l->kind == Expr::StringLit || r->kind == Expr::StringLit) {
                    auto call = std::make_unique<Expr>();
                    call->kind = Expr::MethodCall; call->line = l->line; call->name = "equals";
                    call->lhs = (l->kind == Expr::StringLit) ? std::move(l) : std::move(r);
                    call->args.push_back((call->lhs.get() == nullptr) ? std::move(l) : (l ? std::move(l) : std::move(r)));
                    if (k == KTok::Neq) {
                        auto neg = std::make_unique<Expr>(); neg->kind = Expr::Unary; neg->line = call->line; neg->op = "!";
                        neg->lhs = std::move(call);
                        l = std::move(neg);
                    } else {
                        l = std::move(call);
                    }
                } else {
                    auto e = std::make_unique<Expr>();
                    e->kind = Expr::Binary; e->line = l->line;
                    e->op = (k == KTok::Eq) ? "==" : "!=";
                    e->lhs = std::move(l); e->rhs = std::move(r);
                    l = std::move(e);
                }
            }
        }
        return l;
    }

    ExprPtr parse_rel() {
        ExprPtr l = parse_add();
        while (check(KTok::Lt) || check(KTok::Le) || check(KTok::Gt) || check(KTok::Ge) ||
               check(KTok::KwIs) || check(KTok::KwAs)) {
            if (match(KTok::KwIs)) {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::InstanceOf; e->line = l->line;
                e->lhs = std::move(l); e->type_ref = parse_type();
                l = std::move(e);
            } else if (match(KTok::KwAs)) {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::Cast; e->line = l->line;
                e->type_ref = parse_type(); e->lhs = std::move(l);
                l = std::move(e);
            } else {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::Binary; e->line = peek().line; e->op = advance().text;
                e->lhs = std::move(l); e->rhs = parse_add();
                l = std::move(e);
            }
        }
        return l;
    }

    ExprPtr parse_add() {
        ExprPtr l = parse_mul();
        while (check(KTok::Plus) || check(KTok::Minus)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = advance().text;
            e->lhs = std::move(l); e->rhs = parse_mul();
            l = std::move(e);
        }
        return l;
    }

    ExprPtr parse_mul() {
        ExprPtr l = parse_unary();
        while (check(KTok::Star) || check(KTok::Slash) || check(KTok::Percent)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = advance().text;
            e->lhs = std::move(l); e->rhs = parse_unary();
            l = std::move(e);
        }
        return l;
    }

    ExprPtr parse_unary() {
        int ln = peek().line;
        if (check(KTok::Plus) || check(KTok::Minus) || check(KTok::Bang)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Unary; e->line = ln; e->op = advance().text;
            e->lhs = parse_unary();
            return e;
        }
        if (check(KTok::PlusPlus) || check(KTok::MinusMinus)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Unary; e->line = ln; e->op = advance().text + "pre";
            e->lhs = parse_unary();
            return e;
        }
        return parse_postfix();
    }

    ExprPtr parse_postfix() {
        ExprPtr e = parse_primary();
        while (true) {
            if (match(KTok::Dot) || match(KTok::QuestionDot)) {
                bool safe = (toks_[pos_ - 1].kind == KTok::QuestionDot);
                int ln = peek().line;
                std::string mname = parse_ident();
                ExprPtr access;
                if (match(KTok::LParen)) {
                    auto call = std::make_unique<Expr>();
                    call->kind = Expr::MethodCall; call->line = ln;
                    call->lhs = safe ? clone_simple(e.get()) : std::move(e);
                    call->name = mname;
                    parse_args(call->args);
                    access = std::move(call);
                } else {
                    auto fa = std::make_unique<Expr>();
                    fa->kind = Expr::FieldAccess; fa->line = ln;
                    fa->lhs = safe ? clone_simple(e.get()) : std::move(e);
                    fa->name = mname;
                    // Kotlin `str.length` -> `str.length()`? Leave `.length` for arrays; handle `.size`?
                    access = std::move(fa);
                }
                if (safe) {
                    auto cond = std::make_unique<Expr>();
                    cond->kind = Expr::Binary; cond->line = ln; cond->op = "!=";
                    cond->lhs = std::move(e);
                    cond->rhs = std::make_unique<Expr>(); cond->rhs->kind = Expr::NullLit; cond->rhs->line = ln;
                    auto t = std::make_unique<Expr>();
                    t->kind = Expr::Ternary; t->line = ln;
                    t->lhs = std::move(cond); t->rhs = std::move(access);
                    t->third = std::make_unique<Expr>(); t->third->kind = Expr::NullLit; t->third->line = ln;
                    e = std::move(t);
                } else {
                    e = std::move(access);
                }
            } else if (match(KTok::LBracket)) {
                auto aa = std::make_unique<Expr>();
                aa->kind = Expr::ArrayAccess; aa->line = peek().line;
                aa->lhs = std::move(e); aa->rhs = parse_expr();
                expect(KTok::RBracket);
                e = std::move(aa);
            } else if (match(KTok::BangBang)) {
                // Non-null assertion (no-op in erased bytecode)
            } else if (check(KTok::PlusPlus) || check(KTok::MinusMinus)) {
                auto u = std::make_unique<Expr>();
                u->kind = Expr::Unary; u->line = peek().line;
                u->op = advance().text + "post";
                u->lhs = std::move(e);
                e = std::move(u);
            } else break;
        }
        return e;
    }

    void parse_args(std::vector<ExprPtr>& args) {
        skip_nl();
        if (!check(KTok::RParen)) {
            do {
                skip_nl();
                if (check(KTok::RParen)) break;
                // Allow named args `name = expr` by skipping `name =`
                if (check(KTok::Ident) && check(KTok::Assign, 1)) { advance(); advance(); }
                args.push_back(parse_expr());
                skip_nl();
            } while (match(KTok::Comma));
        }
        expect(KTok::RParen);
    }

    // Parse Kotlin string template `"Hi $name, x=${a + b}!"` into String concat expression tree!
    ExprPtr parse_kt_string(const KtToken& tok) {
        std::string raw = tok.text;
        if (raw.size() >= 6 && raw.substr(0, 3) == "\"\"\"") {
            raw = raw.substr(3, raw.size() - 6);
        } else if (raw.size() >= 2) {
            raw = raw.substr(1, raw.size() - 2);
        }

        auto make_str = [&](const std::string& s) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::StringLit; e->line = tok.line; e->str_val = s;
            return e;
        };
        auto cat = [&](ExprPtr a, ExprPtr b) {
            if (!a) return b;
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = tok.line; e->op = "+";
            e->lhs = std::move(a); e->rhs = std::move(b);
            return e;
        };

        ExprPtr result;
        std::string lit;
        size_t i = 0, n = raw.size();
        while (i < n) {
            if (raw[i] == '\\' && i + 1 < n) {
                ++i;
                switch (raw[i]) {
                    case 'n': lit.push_back('\n'); break;
                    case 'r': lit.push_back('\r'); break;
                    case 't': lit.push_back('\t'); break;
                    case '$': lit.push_back('$'); break;
                    case '"': lit.push_back('"'); break;
                    case '\\': lit.push_back('\\'); break;
                    default: lit.push_back(raw[i]); break;
                }
                ++i;
            } else if (raw[i] == '$' && i + 1 < n && (raw[i + 1] == '{' || std::isalpha(static_cast<unsigned char>(raw[i + 1])) || raw[i + 1] == '_')) {
                if (!lit.empty()) { result = cat(std::move(result), make_str(lit)); lit.clear(); }
                ++i;
                std::string expr_src;
                if (raw[i] == '{') {
                    ++i;
                    int depth = 1;
                    while (i < n && depth > 0) {
                        if (raw[i] == '{') ++depth;
                        else if (raw[i] == '}') { if (--depth == 0) { ++i; break; } }
                        expr_src.push_back(raw[i++]);
                    }
                } else {
                    while (i < n && (std::isalnum(static_cast<unsigned char>(raw[i])) || raw[i] == '_')) {
                        expr_src.push_back(raw[i++]);
                    }
                }
                auto sub_toks = lex_kotlin(expr_src);
                KtParser sub(file_, sub_toks, diag_);
                sub.known_classes_ = known_classes_;
                ExprPtr sub_e = sub.parse_expr();
                if (!result) result = cat(make_str(""), std::move(sub_e));
                else result = cat(std::move(result), std::move(sub_e));
            } else {
                lit.push_back(raw[i++]);
            }
        }
        if (!lit.empty() || !result) result = cat(std::move(result), make_str(lit));
        return result;
    }

    ExprPtr parse_primary() {
        skip_nl();
        int ln = peek().line;
        const KtToken& t = peek();

        if (t.kind == KTok::IntLit) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::IntLit; e->line = ln; e->int_val = parse_java_int(t.text); return e; }
        if (t.kind == KTok::LongLit) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::LongLit; e->line = ln; e->int_val = parse_java_int(t.text); return e; }
        if (t.kind == KTok::FloatLit) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::FloatLit; e->line = ln; e->float_val = parse_java_float(t.text); return e; }
        if (t.kind == KTok::DoubleLit) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::DoubleLit; e->line = ln; e->float_val = parse_java_float(t.text); return e; }
        if (t.kind == KTok::CharLit) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::CharLit; e->line = ln; e->int_val = parse_java_char(t.text); return e; }
        if (t.kind == KTok::StringLit) { KtToken st = advance(); return parse_kt_string(st); }
        if (t.kind == KTok::KwTrue || t.kind == KTok::KwFalse) { bool b = (t.kind == KTok::KwTrue); advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::BoolLit; e->line = ln; e->bool_val = b; return e; }
        if (t.kind == KTok::KwNull) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::NullLit; e->line = ln; return e; }
        if (t.kind == KTok::KwThis) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::This; e->line = ln; return e; }
        if (t.kind == KTok::KwSuper) { advance(); auto e = std::make_unique<Expr>(); e->kind = Expr::Super; e->line = ln; return e; }

        // Expression `if (c) a else b` -> ternary!
        if (match(KTok::KwIf)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Ternary; e->line = ln;
            expect(KTok::LParen); e->lhs = parse_expr(); expect(KTok::RParen);
            skip_nl();
            e->rhs = parse_expr();
            skip_nl();
            expect(KTok::KwElse);
            skip_nl();
            e->third = parse_expr();
            return e;
        }

        // Expression `when (x) { a -> v1; else -> v2 }` -> nested ternary!
        if (match(KTok::KwWhen)) {
            expect(KTok::LParen);
            ExprPtr sel = parse_expr();
            expect(KTok::RParen);
            expect(KTok::LBrace);
            skip_stmt_end();
            std::vector<std::pair<ExprPtr, ExprPtr>> branches;
            ExprPtr def_val;
            while (!at_end() && !check(KTok::RBrace)) {
                if (match(KTok::KwElse)) {
                    expect(KTok::Arrow); skip_nl();
                    def_val = parse_expr();
                } else {
                    ExprPtr cond_val = parse_expr();
                    expect(KTok::Arrow); skip_nl();
                    ExprPtr res_val = parse_expr();
                    branches.push_back({std::move(cond_val), std::move(res_val)});
                }
                skip_stmt_end();
            }
            expect(KTok::RBrace);
            ExprPtr acc = def_val ? std::move(def_val) : std::make_unique<Expr>();
            if (!def_val) { acc->kind = Expr::NullLit; acc->line = ln; }
            for (auto it = branches.rbegin(); it != branches.rend(); ++it) {
                auto cmp = std::make_unique<Expr>();
                cmp->kind = Expr::Binary; cmp->line = ln; cmp->op = "==";
                cmp->lhs = clone_simple(sel.get());
                cmp->rhs = std::move(it->first);
                auto ter = std::make_unique<Expr>();
                ter->kind = Expr::Ternary; ter->line = ln;
                ter->lhs = std::move(cmp); ter->rhs = std::move(it->second); ter->third = std::move(acc);
                acc = std::move(ter);
            }
            return acc;
        }

        if (match(KTok::LParen)) {
            ExprPtr inner = parse_expr();
            expect(KTok::RParen);
            return inner;
        }

        if (t.kind == KTok::Ident) {
            std::string id = advance().text;
            if (match(KTok::LParen)) {
                // Builtin Kotlin stdlib helpers!
                if (id == "println" || id == "print") {
                    auto sys_out = std::make_unique<Expr>();
                    sys_out->kind = Expr::FieldAccess; sys_out->line = ln; sys_out->name = "out";
                    sys_out->lhs = std::make_unique<Expr>(); sys_out->lhs->kind = Expr::Ident; sys_out->lhs->name = "System";
                    auto call = std::make_unique<Expr>();
                    call->kind = Expr::MethodCall; call->line = ln; call->name = id;
                    call->lhs = std::move(sys_out);
                    parse_args(call->args);
                    return call;
                }
                if (id == "intArrayOf" || id == "arrayOf") {
                    auto na = std::make_unique<Expr>();
                    na->kind = Expr::NewArray; na->line = ln;
                    na->type_ref.name = (id == "intArrayOf") ? "int" : "java.lang.String";
                    na->type_ref.array_dims = 1;
                    auto ai = std::make_unique<Expr>();
                    ai->kind = Expr::ArrayInit; ai->line = ln;
                    parse_args(ai->args);
                    na->rhs = std::move(ai);
                    return na;
                }
                // Uppercase identifier `Foo(...)` -> constructor call `new Foo(...)`!
                bool is_ctor = (!id.empty() && std::isupper(static_cast<unsigned char>(id[0]))) ||
                               known_classes_.count(id) > 0;
                if (is_ctor) {
                    auto ne = std::make_unique<Expr>();
                    ne->kind = Expr::NewObj; ne->line = ln;
                    ne->type_ref.name = id;
                    parse_args(ne->args);
                    return ne;
                }
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = ln; call->name = id;
                parse_args(call->args);
                return call;
            }
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Ident; e->line = ln; e->name = id;
            return e;
        }

        diag_.error(file_, ln, t.col, "unexpected token in Kotlin expression: '" + t.text + "'");
        advance();
        auto err = std::make_unique<Expr>(); err->kind = Expr::NullLit; err->line = ln;
        return err;
    }
};

// ===========================================================================
// Conservative, lexer/comment/string-aware Kotlin classifier & partitioner
// ===========================================================================

bool is_ident_start_ascii(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalpha(uc) || uc == '_';
}

bool is_ident_part_ascii(char c) {
    unsigned char uc = static_cast<unsigned char>(c);
    return std::isalnum(uc) || uc == '_';
}

bool is_expr_prefix(KTok k) {
    switch (k) {
        case KTok::Assign: case KTok::PlusAssign: case KTok::MinusAssign:
        case KTok::StarAssign: case KTok::SlashAssign: case KTok::PercentAssign:
        case KTok::LParen: case KTok::LBracket: case KTok::Comma:
        case KTok::QuestionColon: case KTok::KwReturn: case KTok::KwThrow:
        case KTok::Arrow: case KTok::Colon:
        case KTok::Plus: case KTok::Minus: case KTok::Star: case KTok::Slash: case KTok::Percent:
        case KTok::Eq: case KTok::Neq: case KTok::EqEqEq: case KTok::NeqEq:
        case KTok::Lt: case KTok::Le: case KTok::Gt: case KTok::Ge:
        case KTok::AmpAmp: case KTok::PipePipe: case KTok::Bang:
            return true;
        default:
            return false;
    }
}

bool is_expr_end(KTok k) {
    switch (k) {
        case KTok::Ident: case KTok::IntLit: case KTok::LongLit:
        case KTok::FloatLit: case KTok::DoubleLit: case KTok::CharLit: case KTok::StringLit:
        case KTok::KwTrue: case KTok::KwFalse: case KTok::KwNull:
        case KTok::KwThis: case KTok::KwSuper:
        case KTok::RParen: case KTok::RBracket: case KTok::BangBang:
            return true;
        default:
            return false;
    }
}

bool is_expr_start(KTok k) {
    switch (k) {
        case KTok::Ident: case KTok::IntLit: case KTok::LongLit:
        case KTok::FloatLit: case KTok::DoubleLit: case KTok::CharLit: case KTok::StringLit:
        case KTok::KwTrue: case KTok::KwFalse: case KTok::KwNull:
        case KTok::KwThis: case KTok::KwSuper:
        case KTok::LParen: case KTok::LBrace: case KTok::Minus: case KTok::Plus: case KTok::Bang:
        case KTok::KwIf: case KTok::KwWhen: case KTok::KwObject:
            return true;
        default:
            return false;
    }
}

bool is_simple_literal(KTok k) {
    return k == KTok::IntLit || k == KTok::LongLit || k == KTok::FloatLit ||
           k == KTok::DoubleLit || k == KTok::CharLit || k == KTok::StringLit ||
           k == KTok::KwTrue || k == KTok::KwFalse;
}

bool is_k2_hard_keyword(std::string_view s) {
    static const std::unordered_set<std::string_view> ks = {
        "suspend", "reified", "companion", "sealed", "inline", "crossinline", "noinline",
        "operator", "infix", "typealias", "lateinit", "actual", "expect", "vararg",
        "tailrec", "inner", "external", "where",
    };
    return ks.count(s) != 0;
}

bool is_k2_special_type(std::string_view s) {
    static const std::unordered_set<std::string_view> ts = {
        "UByte", "UShort", "UInt", "ULong",
        "UByteArray", "UShortArray", "UIntArray", "ULongArray",
        "Result", "Nothing",
    };
    return ts.count(s) != 0;
}

bool is_k2_stdlib_member(std::string_view s) {
    static const std::unordered_set<std::string_view> ms = {
        "let", "apply", "also", "run", "takeIf", "takeUnless",
        "map", "mapNotNull", "mapIndexed", "flatMap",
        "filter", "filterNot", "filterNotNull", "filterIsInstance",
        "forEach", "forEachIndexed", "any", "all", "none",
        "find", "first", "firstOrNull", "last", "lastOrNull",
        "single", "singleOrNull", "count", "sumOf", "fold", "reduce",
        "groupBy", "associate", "associateBy", "associateWith",
        "sortedBy", "sortedByDescending", "sortedWith", "distinct", "distinctBy",
        "zip", "chunked", "windowed", "joinToString",
        "toList", "toMutableList", "toSet", "toMutableSet", "toMap", "toMutableMap",
        "toTypedArray", "toIntArray", "toByteArray", "toLongArray",
        "toDoubleArray", "toFloatArray", "toCharArray",
        "orEmpty", "ifEmpty", "ifBlank",
        "isNullOrEmpty", "isNullOrBlank", "isBlank", "isNotBlank", "isNotEmpty",
        "lowercase", "uppercase", "trimIndent", "trimMargin",
        "removePrefix", "removeSuffix", "substringBefore", "substringAfter",
        "toIntOrNull", "toLongOrNull", "toDoubleOrNull", "toFloatOrNull",
        "toInt", "toLong", "toDouble", "toFloat", "toByte", "toShort",
        "coerceIn", "coerceAtLeast", "coerceAtMost",
        "use", "copy", "component1", "component2", "component3",
        "contentEquals", "contentHashCode", "indices", "lastIndex",
        "sp", "dp", "em",
    };
    return ms.count(s) != 0;
}

bool is_k2_stdlib_fn(std::string_view s) {
    static const std::unordered_set<std::string_view> fs_set = {
        "with", "run", "repeat",
        "listOf", "mutableListOf", "arrayListOf",
        "mapOf", "mutableMapOf", "hashMapOf", "linkedMapOf",
        "setOf", "mutableSetOf", "hashSetOf",
        "emptyList", "emptyMap", "emptySet", "sequenceOf",
        "buildList", "buildMap", "buildSet", "buildString",
        "Pair", "Triple",
        "check", "checkNotNull", "require", "requireNotNull", "error", "TODO", "lazy",
        "remember", "launch", "async", "withContext", "flow",
        "runBlocking", "coroutineScope", "supervisorScope",
        "compareBy", "maxOf", "minOf", "enumValues", "enumValueOf",
    };
    return fs_set.count(s) != 0;
}

bool is_k2_infix_op(std::string_view s) {
    static const std::unordered_set<std::string_view> ops = {
        "and", "or", "xor", "shl", "shr", "ushr", "to", "downTo", "step",
    };
    return ops.count(s) != 0;
}

bool is_modifier_tok(const KtToken& tk) {
    if (tk.kind == KTok::KwPublic || tk.kind == KTok::KwPrivate ||
        tk.kind == KTok::KwProtected || tk.kind == KTok::KwInternal ||
        tk.kind == KTok::KwOpen || tk.kind == KTok::KwAbstract ||
        tk.kind == KTok::KwFinal || tk.kind == KTok::KwData ||
        tk.kind == KTok::KwOverride || tk.kind == KTok::KwEnum) {
        return true;
    }
    if (tk.kind == KTok::Ident) {
        return is_k2_hard_keyword(tk.text) || tk.text == "const" ||
               tk.text == "value" || tk.text == "annotation";
    }
    return false;
}

// Inspect string template spans inside a Kotlin StringLit token.
// Also collects referenced identifiers into `out_idents` when non-null.
// Returns non-empty K2 reason if the string uses unsupported raw escapes or complex templates.
std::string inspect_string_literal(const std::string& raw_tok,
                                   std::unordered_set<std::string>* out_idents) {
    bool is_raw = (raw_tok.size() >= 6 && raw_tok.compare(0, 3, "\"\"\"") == 0 &&
                   raw_tok.compare(raw_tok.size() - 3, 3, "\"\"\"") == 0);
    std::string_view body = is_raw
        ? std::string_view(raw_tok).substr(3, raw_tok.size() - 6)
        : (raw_tok.size() >= 2 ? std::string_view(raw_tok).substr(1, raw_tok.size() - 2) : std::string_view{});

    std::string reason;
    size_t i = 0, n = body.size();
    while (i < n) {
        if (body[i] == '\\') {
            if (is_raw) {
                if (reason.empty()) reason = "raw string escape";
                ++i;
            } else {
                i += (i + 1 < n) ? 2 : 1;
            }
            continue;
        }
        if (body[i] == '$' && i + 1 < n && (body[i + 1] == '{' || is_ident_start_ascii(body[i + 1]))) {
            ++i;
            if (body[i] == '{') {
                ++i;
                size_t start = i;
                int depth = 1;
                while (i < n && depth > 0) {
                    if (body[i] == '"') {
                        if (reason.empty()) reason = "complex string template";
                        ++i;
                        while (i < n && body[i] != '"') {
                            if (body[i] == '\\' && i + 1 < n) i += 2;
                            else ++i;
                        }
                        if (i < n) ++i;
                    } else if (body[i] == '{') {
                        if (reason.empty()) reason = "complex string template";
                        ++depth; ++i;
                    } else if (body[i] == '}') {
                        --depth;
                        if (depth > 0) ++i;
                    } else {
                        ++i;
                    }
                }
                std::string_view expr_sv = body.substr(start, i - start);
                if (i < n && body[i] == '}') ++i;
                // Lex sub-expression to check for K2 syntax and collect identifiers
                auto sub = lex_kotlin(expr_sv);
                for (size_t si = 0; si < sub.size(); ++si) {
                    const auto& st = sub[si];
                    if (st.kind == KTok::Invalid || st.kind == KTok::At || st.kind == KTok::Arrow ||
                        st.kind == KTok::ColonColon || st.kind == KTok::LBrace ||
                        st.kind == KTok::StringLit) {
                        if (reason.empty()) reason = "complex string template";
                    } else if (st.kind == KTok::KwAs && si + 1 < sub.size() && sub[si + 1].kind == KTok::Question) {
                        if (reason.empty()) reason = "complex string template";
                    } else if (st.kind == KTok::Ident) {
                        if (out_idents) out_idents->insert(st.text);
                        if (si > 0 && (sub[si - 1].kind == KTok::Dot || sub[si - 1].kind == KTok::QuestionDot) &&
                            is_k2_stdlib_member(st.text)) {
                            if (reason.empty()) reason = "stdlib ." + st.text;
                        } else if (si + 1 < sub.size() && sub[si + 1].kind == KTok::LParen &&
                                   (si == 0 || (sub[si - 1].kind != KTok::Dot && sub[si - 1].kind != KTok::QuestionDot)) &&
                                   is_k2_stdlib_fn(st.text)) {
                            if (reason.empty()) reason = "stdlib " + st.text;
                        }
                    }
                }
            } else {
                size_t start = i;
                while (i < n && is_ident_part_ascii(body[i])) ++i;
                if (out_idents) out_idents->emplace(body.substr(start, i - start));
            }
            continue;
        }
        ++i;
    }
    return reason;
}

enum class BraceCtx : uint8_t {
    TopLevel,
    ClassBody,
    InterfaceBody,
    EnumBody,
    ObjectBody,
    WhenStmt,
    WhenExpr,
    Block,
};

struct KtFileAnalysis {
    KtClassifyResult cls;
    std::string pkg;
    std::vector<std::pair<std::string, bool>> imports; // (path, is_wildcard)
    std::unordered_set<std::string> top_decls;         // non-private top-level declarations (+ FooKt facade)
    std::unordered_set<std::string> idents;            // all referenced identifiers (incl. template ids)
    std::unordered_set<std::string> qname_prefixes;    // all length>=2 dotted identifier prefixes (for FQN refs)
};

// Skip balanced `<...>` starting at `pos` (where t[pos] == Lt). Returns index after `>`, or `pos` if unbalanced/not generic.
size_t skip_type_args(const std::vector<const KtToken*>& t, size_t pos) {
    size_t n = t.size();
    if (pos >= n || t[pos]->kind != KTok::Lt) return pos;
    int depth = 1;
    size_t i = pos + 1;
    while (i < n && depth > 0) {
        KTok k = t[i]->kind;
        if (k == KTok::Lt) ++depth;
        else if (k == KTok::Gt) --depth;
        else if (k == KTok::Semi || k == KTok::LBrace || k == KTok::RBrace || k == KTok::Assign) return pos;
        ++i;
    }
    return (depth == 0) ? i : pos;
}

// Find matching `RParen` for `t[pos] == LParen`. Returns index of `RParen` or `n`.
size_t find_matching_rparen(const std::vector<const KtToken*>& t, size_t pos) {
    size_t n = t.size();
    if (pos >= n || t[pos]->kind != KTok::LParen) return n;
    int depth = 1;
    size_t i = pos + 1;
    while (i < n && depth > 0) {
        if (t[i]->kind == KTok::LParen) ++depth;
        else if (t[i]->kind == KTok::RParen) { if (--depth == 0) return i; }
        ++i;
    }
    return n;
}

// Check whether a Kotlin type starting at `pos` contains a function type `(...) -> ...`,
// and advance `pos` past the type (best-effort).
bool scan_type_for_fn(const std::vector<const KtToken*>& t, size_t& pos,
                      std::string& out_special_type) {
    size_t n = t.size();
    if (pos >= n) return false;
    // Skip `suspend` modifier on function type
    if (t[pos]->kind == KTok::Ident && t[pos]->text == "suspend") ++pos;
    if (pos >= n) return false;
    if (t[pos]->kind == KTok::LParen) {
        size_t rp = find_matching_rparen(t, pos);
        if (rp < n) {
            if (rp + 1 < n && t[rp + 1]->kind == KTok::Arrow) {
                pos = rp + 2;
                return true;
            }
            // Nullable parenthesized function type `((Int) -> Unit)?`
            size_t inner = pos + 1;
            for (size_t k = inner; k < rp; ++k) {
                if (t[k]->kind == KTok::Arrow) return true;
            }
            pos = rp + 1;
            if (pos < n && t[pos]->kind == KTok::Question) ++pos;
            return false;
        }
    }
    if (t[pos]->kind != KTok::Ident) return false;
    if (is_k2_special_type(t[pos]->text) && out_special_type.empty()) {
        out_special_type = t[pos]->text;
    }
    ++pos;
    while (pos + 1 < n && t[pos]->kind == KTok::Dot && t[pos + 1]->kind == KTok::Ident) {
        if (is_k2_special_type(t[pos + 1]->text) && out_special_type.empty()) {
            out_special_type = t[pos + 1]->text;
        }
        pos += 2;
    }
    if (pos < n && t[pos]->kind == KTok::Lt) {
        size_t end = skip_type_args(t, pos);
        if (end > pos) {
            for (size_t k = pos + 1; k + 1 < end; ++k) {
                if (t[k]->kind == KTok::Arrow) return true;
                if (t[k]->kind == KTok::Ident && is_k2_special_type(t[k]->text) && out_special_type.empty()) {
                    out_special_type = t[k]->text;
                }
            }
            pos = end;
        }
    }
    if (pos < n && t[pos]->kind == KTok::Question) ++pos;
    // Receiver function type `Receiver.() -> Unit`
    if (pos + 1 < n && t[pos]->kind == KTok::Dot && t[pos + 1]->kind == KTok::LParen) {
        size_t rp = find_matching_rparen(t, pos + 1);
        if (rp + 1 < n && t[rp + 1]->kind == KTok::Arrow) return true;
    }
    return false;
}

KtFileAnalysis analyze_kotlin_tokens(const std::string& filename,
                                     const std::vector<KtToken>& raw_toks,
                                     bool collect_meta) {
    KtFileAnalysis out;
    out.cls.tier = KtTier::NativeMixSafe;

    // Flatten non-newline tokens (excluding trailing Eof) while preserving newline-before flag.
    std::vector<const KtToken*> t;
    std::vector<uint8_t> nl_before;
    t.reserve(raw_toks.size());
    nl_before.reserve(raw_toks.size());
    bool saw_nl = false;
    for (const auto& tk : raw_toks) {
        if (tk.kind == KTok::Eof) break;
        if (tk.kind == KTok::Newline) { saw_nl = true; continue; }
        t.push_back(&tk);
        nl_before.push_back(saw_nl ? 1 : 0);
        saw_nl = false;
    }
    const size_t n = t.size();

    std::string k2_reason;
    int k2_prio = 0; // 1 = import/minor, 2 = construct, 3 = annotation/hard keyword
    std::string standalone_reason;

    auto mark_k2 = [&](std::string_view r, int prio = 2) {
        if (k2_reason.empty() || prio > k2_prio) {
            k2_reason = std::string(r);
            k2_prio = prio;
        }
    };
    auto mark_standalone = [&](std::string_view r) {
        if (standalone_reason.empty()) standalone_reason = std::string(r);
    };

    // Pre-mark structural braces/parens so trailing-lambda, when-expr, and named-arg checks are exact.
    // 0 = normal/block, 1 = class/enum/object/iface body (encoded via BraceCtx)
    std::vector<uint8_t> brace_hint(n, 0);      // 0 = none, 1+ = static_cast<uint8_t>(BraceCtx)+1
    std::vector<uint8_t> is_param_paren(n, 0);  // LParen index of fun/class primary ctor
    std::vector<uint8_t> is_ctrl_paren(n, 0);   // LParen index of if/while/for/when/catch
    std::vector<uint8_t> is_for_paren(n, 0);    // LParen index of for
    std::vector<uint8_t> is_decl_brace(n, 0);   // LBrace of class/fun/init/control-flow
    std::vector<uint8_t> is_ctrl_rparen(n, 0);  // matching RParen of if/while/for/when/catch

    // Package & imports scan
    size_t scan = 0;
    if (scan < n && t[scan]->kind == KTok::KwPackage) {
        ++scan;
        if (scan < n && t[scan]->kind == KTok::Ident) {
            out.pkg = t[scan++]->text;
            while (scan + 1 < n && t[scan]->kind == KTok::Dot && t[scan + 1]->kind == KTok::Ident) {
                out.pkg += '.';
                out.pkg += t[scan + 1]->text;
                scan += 2;
            }
        }
        if (scan < n && t[scan]->kind == KTok::Semi) ++scan;
    }
    const size_t body_start = scan;
    while (scan < n && t[scan]->kind == KTok::KwImport) {
        ++scan;
        std::string ip;
        bool wc = false;
        if (scan < n && t[scan]->kind == KTok::Ident) {
            ip = t[scan++]->text;
            while (scan < n && t[scan]->kind == KTok::Dot) {
                ++scan;
                if (scan < n && t[scan]->kind == KTok::Star) { wc = true; ++scan; break; }
                if (scan < n && t[scan]->kind == KTok::Ident) {
                    ip += '.';
                    ip += t[scan++]->text;
                } else break;
            }
        }
        if (scan < n && t[scan]->kind == KTok::KwAs) {
            mark_k2("import alias", 2);
            ++scan;
            if (scan < n && t[scan]->kind == KTok::Ident) ++scan;
        }
        if (scan < n && t[scan]->kind == KTok::Semi) ++scan;
        if (!ip.empty()) {
            if (collect_meta) out.imports.push_back({ip, wc});
            if (starts_with(ip, "androidx.compose.") || ip == "androidx.compose") {
                mark_k2("import androidx.compose", 1);
            } else if (starts_with(ip, "kotlinx.coroutines.") || ip == "kotlinx.coroutines") {
                mark_k2("import kotlinx.coroutines", 1);
            } else if (starts_with(ip, "kotlinx.serialization.") || ip == "kotlinx.serialization") {
                mark_k2("import kotlinx.serialization", 1);
            } else if (starts_with(ip, "kotlinx.")) {
                mark_k2("import kotlinx", 1);
            } else if (starts_with(ip, "kotlin.")) {
                mark_k2("import kotlin", 1);
            }
        }
    }

    // Collect identifiers and dotted qualified-name prefixes (after package header) for partitioning
    if (collect_meta) {
        for (size_t i = scan; i < n; ++i) {
            if (t[i]->kind == KTok::Ident) {
                out.idents.insert(t[i]->text);
                if (i == scan || (t[i - 1]->kind != KTok::Dot && t[i - 1]->kind != KTok::QuestionDot)) {
                    if (i + 2 < n && t[i + 1]->kind == KTok::Dot && t[i + 2]->kind == KTok::Ident) {
                        std::string q = t[i]->text;
                        size_t j = i;
                        while (j + 2 < n && t[j + 1]->kind == KTok::Dot && t[j + 2]->kind == KTok::Ident) {
                            q += '.';
                            q += t[j + 2]->text;
                            out.qname_prefixes.insert(q);
                            j += 2;
                        }
                    }
                }
            }
        }
    }
    (void)body_start;

    std::vector<BraceCtx> bstack;
    bstack.push_back(BraceCtx::TopLevel);
    std::vector<uint8_t> enum_in_consts; // parallel to EnumBody occurrences
    bool has_top_facade = false;

    // Paren stack: 0 = expr/call, 1 = param list, 2 = ctrl (non-for), 3 = for header
    struct ParenInfo { uint8_t kind; bool for_saw_in; };
    std::vector<ParenInfo> pstack;

    // Track whether the immediately preceding declaration was a property (for `get()`/`set(` detection)
    bool allow_accessor = false;

    // Track modifier flags accumulated right before a declaration
    bool mod_private = false;
    bool mod_enum = false;
    auto reset_mods = [&]() { mod_private = mod_enum = false; };

    auto cur_bctx = [&]() -> BraceCtx { return bstack.empty() ? BraceCtx::TopLevel : bstack.back(); };

    // Wait: scan `0..n-1` for annotations (`@file:` before package) then from `scan..n-1` for body!
    for (size_t i = 0; i < scan; ++i) {
        if (t[i]->kind == KTok::Invalid) mark_k2("invalid/unsupported token", 3);
        else if (t[i]->kind == KTok::At) {
            if (i + 2 < n && t[i + 1]->text == "file" && t[i + 2]->kind == KTok::Colon) {
                mark_k2("@file:", 3);
            } else {
                mark_k2("annotation", 3);
            }
        }
    }

    for (size_t i = scan; i < n; ++i) {
        const KtToken& tk = *t[i];
        KTok k = tk.kind;
        const KtToken* prev = (i > scan) ? t[i - 1] : nullptr;
        const KtToken* next = (i + 1 < n) ? t[i + 1] : nullptr;
        bool nlb = (i > scan) ? (nl_before[i] != 0) : true;
        BraceCtx bctx = cur_bctx();

        if (k == KTok::Invalid) {
            if (!tk.text.empty() && tk.text[0] == '`') mark_k2("backtick identifier", 3);
            else if (starts_with(tk.text, "/*")) mark_k2("unterminated comment", 3);
            else if (!tk.text.empty() && (tk.text[0] == '"' || tk.text[0] == '\'')) mark_k2("unterminated literal", 3);
            else mark_k2("unsupported token", 3);
            continue;
        }

        if (k == KTok::StringLit) {
            std::string sr = inspect_string_literal(tk.text, collect_meta ? &out.idents : nullptr);
            if (!sr.empty()) mark_k2(sr, 2);
            continue;
        }

        if (k == KTok::At) {
            if (next && next->kind == KTok::Ident) {
                if (i + 2 < n && next->text == "file" && t[i + 2]->kind == KTok::Colon) {
                    mark_k2("@file:", 3);
                } else if (next->text == "Composable") {
                    mark_k2("@Composable", 3);
                } else if (next->text == "Serializable") {
                    mark_k2("@Serializable", 3);
                } else if (next->text == "Test") {
                    mark_k2("@Test", 3);
                } else if (starts_with(next->text, "Jvm")) {
                    mark_k2("@Jvm*", 3);
                } else if (prev && !nlb &&
                           (prev->kind == KTok::KwThis || prev->kind == KTok::KwSuper ||
                            prev->kind == KTok::KwReturn || prev->kind == KTok::KwBreak ||
                            prev->kind == KTok::KwContinue)) {
                    mark_k2("label@", 2);
                } else {
                    mark_k2("annotation", 2);
                }
            } else if (prev && !nlb && prev->kind == KTok::Ident) {
                mark_k2("label@", 2);
            } else {
                mark_k2("annotation", 2);
            }
            continue;
        }

        // Track brace stack
        if (k == KTok::LBrace) {
            if (!is_decl_brace[i]) {
                bool is_ctrl_open = prev && (prev->kind == KTok::KwElse || prev->kind == KTok::KwDo ||
                                             prev->kind == KTok::KwTry || prev->kind == KTok::KwFinally ||
                                             prev->kind == KTok::KwInit || is_ctrl_rparen[i - 1]);
                bool is_when_stmt_arm = prev && prev->kind == KTok::Arrow && bctx == BraceCtx::WhenStmt;
                if (!is_ctrl_open && !is_when_stmt_arm) {
                    // Enum entry anonymous body?
                    if (bctx == BraceCtx::EnumBody && !enum_in_consts.empty() && enum_in_consts.back()) {
                        mark_k2("enum entry body", 2);
                    } else if (prev && prev->kind == KTok::Arrow && bctx == BraceCtx::WhenExpr) {
                        mark_k2("when expr block", 2);
                    } else if (prev && (is_expr_prefix(prev->kind) ||
                                        (!nlb && (prev->kind == KTok::Ident || prev->kind == KTok::RParen ||
                                                  prev->kind == KTok::RBracket)))) {
                        mark_k2("lambda", 2);
                    }
                }
            }
            BraceCtx pushed = brace_hint[i] ? static_cast<BraceCtx>(brace_hint[i] - 1) : BraceCtx::Block;
            bstack.push_back(pushed);
            if (pushed == BraceCtx::EnumBody) enum_in_consts.push_back(1);
            reset_mods();
            allow_accessor = false;
            continue;
        }
        if (k == KTok::RBrace) {
            if (bstack.size() > 1) {
                if (bstack.back() == BraceCtx::EnumBody && !enum_in_consts.empty()) enum_in_consts.pop_back();
                bstack.pop_back();
            }
            reset_mods();
            continue;
        }
        if (k == KTok::Semi) {
            if (bctx == BraceCtx::EnumBody && !enum_in_consts.empty() && enum_in_consts.back()) {
                enum_in_consts.back() = 0;
            }
            reset_mods();
            continue;
        }

        // Track paren stack
        if (k == KTok::LParen) {
            uint8_t pk = 0;
            if (is_param_paren[i]) pk = 1;
            else if (is_for_paren[i]) pk = 3;
            else if (is_ctrl_paren[i]) pk = 2;
            pstack.push_back({pk, false});
            continue;
        }
        if (k == KTok::RParen) {
            if (!pstack.empty()) pstack.pop_back();
            continue;
        }

        // Inside call argument list (pk == 0): detect named args `ident = expr` and spread `*expr`
        if (!pstack.empty() && pstack.back().kind == 0) {
            if (k == KTok::Ident && next && next->kind == KTok::Assign &&
                prev && (prev->kind == KTok::LParen || prev->kind == KTok::Comma)) {
                mark_k2("named arg", 2);
            }
            if (k == KTok::Star && prev && (prev->kind == KTok::LParen || prev->kind == KTok::Comma) &&
                next && (next->kind == KTok::Ident || next->kind == KTok::LParen)) {
                mark_k2("spread (*)", 2);
            }
        }
        // Inside for header: detect destructuring `for ((` and `in`
        if (!pstack.empty() && pstack.back().kind == 3) {
            if (prev && prev->kind == KTok::LParen && is_for_paren[i - 1] && k == KTok::LParen) {
                mark_k2("destructuring", 2);
            }
            if (k == KTok::KwIn) {
                if (pstack.back().for_saw_in) mark_k2("in operator", 2);
                else pstack.back().for_saw_in = true;
                continue;
            }
        }

        // Control-flow keywords
        if (k == KTok::KwIf || k == KTok::KwWhile || k == KTok::KwFor || k == KTok::KwWhen || k == KTok::KwCatch) {
            bool as_expr = (k == KTok::KwIf || k == KTok::KwWhen) && prev && is_expr_prefix(prev->kind);
            if (k == KTok::KwWhen && next && next->kind == KTok::LBrace) {
                mark_k2("subjectless when", 2);
                is_decl_brace[i + 1] = 1;
                brace_hint[i + 1] = static_cast<uint8_t>(as_expr ? BraceCtx::WhenExpr : BraceCtx::WhenStmt) + 1;
            } else if (next && next->kind == KTok::LParen) {
                size_t lp = i + 1;
                size_t rp = find_matching_rparen(t, lp);
                is_ctrl_paren[lp] = 1;
                if (k == KTok::KwFor) is_for_paren[lp] = 1;
                if (rp < n) {
                    is_ctrl_rparen[rp] = 1;
                    if (k == KTok::KwWhen) {
                        if (lp + 1 < rp && t[lp + 1]->kind == KTok::KwVal) mark_k2("when subject var", 2);
                        if (rp + 1 < n && t[rp + 1]->kind == KTok::LBrace) {
                            is_decl_brace[rp + 1] = 1;
                            brace_hint[rp + 1] = static_cast<uint8_t>(as_expr ? BraceCtx::WhenExpr : BraceCtx::WhenStmt) + 1;
                        }
                    } else if (k == KTok::KwIf && as_expr) {
                        if (rp + 1 < n && t[rp + 1]->kind == KTok::LBrace) {
                            mark_k2("if expr block", 2);
                        }
                    } else if (rp + 1 < n && t[rp + 1]->kind == KTok::LBrace) {
                        is_decl_brace[rp + 1] = 1;
                    }
                }
            }
            reset_mods();
            continue;
        }
        if (k == KTok::KwTry) {
            if (prev && is_expr_prefix(prev->kind)) mark_k2("try expr", 2);
            if (next && next->kind == KTok::LBrace) is_decl_brace[i + 1] = 1;
            reset_mods();
            continue;
        }
        if (k == KTok::KwElse || k == KTok::KwDo || k == KTok::KwFinally || k == KTok::KwInit) {
            if (next && next->kind == KTok::LBrace) is_decl_brace[i + 1] = 1;
            reset_mods();
            continue;
        }

        // Inside `when` body: check branch patterns (`is`, `in`, `!`, `..`, comma in WhenExpr)
        if ((bctx == BraceCtx::WhenStmt || bctx == BraceCtx::WhenExpr) && pstack.empty()) {
            // Detect multiple labels in `WhenExpr` before `->` on same arm
            if (bctx == BraceCtx::WhenExpr && k == KTok::Comma) {
                // Only flag if there's an Arrow ahead on the same line (not inside a call)
                for (size_t j = i + 1; j < n && !nl_before[j]; ++j) {
                    if (t[j]->kind == KTok::Arrow) { mark_k2("when expr multi-label", 2); break; }
                    if (t[j]->kind == KTok::LParen || t[j]->kind == KTok::LBrace) break;
                }
            }
        }
        if ((bctx == BraceCtx::WhenStmt || bctx == BraceCtx::WhenExpr) && k == KTok::Arrow) {
            // Walk back across the arm condition (same line / after LBrace) for `is`
            for (size_t j = i; j > scan; --j) {
                KTok pk = t[j - 1]->kind;
                if (pk == KTok::LBrace || pk == KTok::Semi || (nl_before[j] && pk != KTok::Comma)) break;
                if (pk == KTok::KwIs) { mark_k2("when pattern (is)", 2); break; }
            }
            continue;
        }
        if (k == KTok::Arrow) {
            mark_k2("lambda", 2);
            continue;
        }

        // Operator checks
        if (k == KTok::ColonColon) { mark_k2("callable/class ref (::)", 2); continue; }
        if (k == KTok::KwAs && next && next->kind == KTok::Question) { mark_k2("as?", 2); continue; }
        if (k == KTok::KwAs && next) {
            size_t tp = i + 1; std::string sp;
            if (scan_type_for_fn(t, tp, sp)) mark_k2("function type", 2);
            if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
            continue;
        }
        if (k == KTok::Bang && next && next->kind == KTok::KwIs) { mark_k2("!is", 2); continue; }
        if (k == KTok::Bang && next && next->kind == KTok::KwIn) { mark_k2("!in", 2); continue; }
        if (k == KTok::KwIs && next) {
            size_t tp = i + 1; std::string sp;
            if (scan_type_for_fn(t, tp, sp)) mark_k2("function type", 2);
            if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
            continue;
        }
        if (k == KTok::KwIn) {
            // `in` outside `for` header: variance `<in T>` or `x in range`
            if (prev && (prev->kind == KTok::Lt || prev->kind == KTok::Comma) &&
                next && next->kind == KTok::Ident) {
                mark_k2("variance (in/out)", 2);
            } else {
                mark_k2("in operator", 2);
            }
            continue;
        }
        if (k == KTok::DotDot) {
            if (next && next->kind == KTok::Lt) {
                mark_k2("range (..<)", 2);
            } else if (pstack.empty() || pstack.back().kind != 3 || !pstack.back().for_saw_in) {
                mark_k2("range (..)", 2);
            }
            continue;
        }
        if (k == KTok::QuestionColon) {
            if (next && (next->kind == KTok::KwReturn || next->kind == KTok::KwThrow ||
                         next->kind == KTok::KwBreak || next->kind == KTok::KwContinue)) {
                mark_k2("elvis jump", 2);
            } else if (prev && (prev->kind == KTok::RParen || prev->kind == KTok::RBracket)) {
                mark_k2("elvis on call", 2);
            }
            continue;
        }
        if (k == KTok::QuestionDot) {
            if (prev && (prev->kind == KTok::RParen || prev->kind == KTok::RBracket)) {
                mark_k2("safe call on call", 2);
            }
            continue;
        }
        if (k == KTok::KwConstructor) {
            mark_k2("secondary constructor", 2);
            continue;
        }

        // Modifiers
        if (k == KTok::KwPrivate) { mod_private = true; continue; }
        if (k == KTok::KwProtected) { continue; }
        if (k == KTok::KwInternal) { mark_standalone("internal"); continue; }
        if (k == KTok::KwData) {
            if (next && next->kind == KTok::KwObject) mark_k2("data object", 3);
            else if (next && next->kind == KTok::KwClass) mark_standalone("data class");
            continue;
        }
        if (k == KTok::KwEnum) { mod_enum = true; continue; }
        if (k == KTok::KwPublic || k == KTok::KwOpen || k == KTok::KwAbstract ||
            k == KTok::KwFinal || k == KTok::KwOverride) {
            continue;
        }

        // `object` (expression vs declaration)
        if (k == KTok::KwObject && pstack.empty()) {
            bool is_expr = (next && (next->kind == KTok::Colon || next->kind == KTok::LBrace)) ||
                           (prev && is_expr_prefix(prev->kind));
            if (is_expr) {
                mark_k2("object :", 3);
            } else {
                mark_standalone("object");
                if (next && next->kind == KTok::Ident) {
                    if (collect_meta && bctx == BraceCtx::TopLevel && !mod_private) {
                        out.top_decls.insert(next->text);
                    }
                    // Find header brace
                    size_t j = i + 2;
                    while (j < n && t[j]->kind != KTok::LBrace && !nl_before[j]) {
                        if (t[j]->kind == KTok::LParen) j = find_matching_rparen(t, j);
                        ++j;
                    }
                    if (j < n && t[j]->kind == KTok::LBrace) {
                        is_decl_brace[j] = 1;
                        brace_hint[j] = static_cast<uint8_t>(BraceCtx::ObjectBody) + 1;
                    }
                }
            }
            reset_mods();
            allow_accessor = false;
            continue;
        }
        if (k == KTok::KwObject && !pstack.empty()) {
            mark_k2("object :", 3);
            reset_mods();
            continue;
        }

        // `class` / `interface` declarations
        if ((k == KTok::KwClass || k == KTok::KwInterface) && pstack.empty()) {
            bool is_iface = (k == KTok::KwInterface);
            bool is_enum = mod_enum;
            if (next && next->kind == KTok::Ident) {
                if (collect_meta && bctx == BraceCtx::TopLevel && !mod_private) {
                    out.top_decls.insert(next->text);
                }
                size_t j = i + 2;
                // Generic type params `<T>` (kt_frontend omits Signature attr -> not mix-safe)
                if (j < n && t[j]->kind == KTok::Lt) {
                    mark_standalone("generic type");
                    size_t end = skip_type_args(t, j);
                    if (end > j) j = end;
                }
                // Primary constructor `(...)`
                if (j < n && t[j]->kind == KTok::LParen) {
                    size_t rp = find_matching_rparen(t, j);
                    is_param_paren[j] = 1;
                    if (rp < n) {
                        int depth = 0;
                        for (size_t pk = j + 1; pk < rp; ++pk) {
                            if (t[pk]->kind == KTok::LParen || t[pk]->kind == KTok::Lt) ++depth;
                            else if (t[pk]->kind == KTok::RParen || t[pk]->kind == KTok::Gt) { if (depth > 0) --depth; }
                            else if (depth == 0) {
                                if (t[pk]->kind == KTok::Assign) mark_k2("default param", 2);
                                else if (t[pk]->kind == KTok::Arrow) mark_k2("function type", 2);
                                else if (t[pk]->kind == KTok::KwVar) mark_standalone("var property");
                                else if (t[pk]->kind == KTok::KwVal) {
                                    if (pk > j + 1 && (t[pk - 1]->kind == KTok::KwPrivate || t[pk - 1]->kind == KTok::KwProtected)) {
                                        mark_standalone("non-public property");
                                    }
                                    if (pk + 1 < rp && t[pk + 1]->kind == KTok::Ident &&
                                        starts_with(t[pk + 1]->text, "is") && t[pk + 1]->text.size() > 2 &&
                                        std::isupper(static_cast<unsigned char>(t[pk + 1]->text[2]))) {
                                        mark_standalone("is-boolean property");
                                    }
                                } else if (t[pk]->kind == KTok::Colon && pk + 1 < rp) {
                                    size_t tp = pk + 1; std::string sp;
                                    if (scan_type_for_fn(t, tp, sp)) mark_k2("function type", 2);
                                    if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
                                }
                            }
                        }
                        j = rp + 1;
                    }
                }
                // Optional supertypes `: ...` up to `{`
                if (j < n && t[j]->kind == KTok::Colon) {
                    ++j;
                    while (j < n && t[j]->kind != KTok::LBrace) {
                        if (t[j]->kind == KTok::LParen) {
                            size_t rp = find_matching_rparen(t, j);
                            j = (rp < n) ? rp + 1 : n;
                        } else if (t[j]->kind == KTok::Lt) {
                            size_t end = skip_type_args(t, j);
                            j = (end > j) ? end : j + 1;
                        } else if (t[j]->kind == KTok::Semi) {
                            break;
                        } else if (t[j]->kind == KTok::Ident &&
                                   (is_modifier_tok(*t[j]) || t[j]->text == "fun" || t[j]->text == "class")) {
                            break;
                        } else if (t[j]->kind == KTok::KwFun || t[j]->kind == KTok::KwVal ||
                                   t[j]->kind == KTok::KwVar || t[j]->kind == KTok::KwClass ||
                                   t[j]->kind == KTok::KwInterface || t[j]->kind == KTok::KwObject ||
                                   t[j]->kind == KTok::KwEnum || t[j]->kind == KTok::KwData ||
                                   t[j]->kind == KTok::RBrace) {
                            break;
                        } else {
                            ++j;
                        }
                    }
                }
                if (j < n && t[j]->kind == KTok::LBrace) {
                    is_decl_brace[j] = 1;
                    BraceCtx bc = is_iface ? BraceCtx::InterfaceBody
                                           : (is_enum ? BraceCtx::EnumBody : BraceCtx::ClassBody);
                    brace_hint[j] = static_cast<uint8_t>(bc) + 1;
                }
            }
            reset_mods();
            allow_accessor = false;
            continue;
        }

        // `fun` declaration
        if (k == KTok::KwFun && pstack.empty()) {
            if (next && next->kind == KTok::KwInterface) {
                mark_k2("fun interface", 3);
                reset_mods();
                continue;
            }
            if (bctx == BraceCtx::TopLevel) {
                mark_standalone("top-level fun");
                has_top_facade = true;
            }
            size_t j = i + 1;
            if (j < n && t[j]->kind == KTok::Lt) {
                mark_k2("generic fun", 2);
                size_t end = skip_type_args(t, j);
                if (end > j) j = end;
            }
            // Detect receiver extension fun `fun Foo<T>?.bar(...)`
            if (j < n && t[j]->kind == KTok::Ident) {
                size_t r = j + 1;
                while (r < n) {
                    if (t[r]->kind == KTok::Lt) {
                        size_t end = skip_type_args(t, r);
                        if (end > r) { r = end; continue; }
                        break;
                    }
                    if (t[r]->kind == KTok::Question) { ++r; continue; }
                    break;
                }
                if (r + 1 < n && t[r]->kind == KTok::Dot && t[r + 1]->kind == KTok::Ident) {
                    mark_k2("extension fun", 2);
                    // Walk to final `.name`
                    while (r + 1 < n && t[r]->kind == KTok::Dot && t[r + 1]->kind == KTok::Ident) {
                        j = r + 1;
                        r += 2;
                        while (r < n && (t[r]->kind == KTok::Lt || t[r]->kind == KTok::Question)) {
                            if (t[r]->kind == KTok::Lt) {
                                size_t end = skip_type_args(t, r);
                                if (end > r) r = end; else break;
                            } else ++r;
                        }
                    }
                }
                if (collect_meta && bctx == BraceCtx::TopLevel && !mod_private) {
                    out.top_decls.insert(t[j]->text);
                }
                j = r;
            }
            if (j < n && t[j]->kind == KTok::LParen) {
                size_t rp = find_matching_rparen(t, j);
                is_param_paren[j] = 1;
                if (rp < n) {
                    int depth = 0;
                    for (size_t pk = j + 1; pk < rp; ++pk) {
                        if (t[pk]->kind == KTok::LParen || t[pk]->kind == KTok::Lt) ++depth;
                        else if (t[pk]->kind == KTok::RParen || t[pk]->kind == KTok::Gt) { if (depth > 0) --depth; }
                        else if (depth == 0) {
                            if (t[pk]->kind == KTok::Assign) mark_k2("default param", 2);
                            else if (t[pk]->kind == KTok::Arrow) mark_k2("function type", 2);
                            else if (t[pk]->kind == KTok::Colon && pk + 1 < rp) {
                                size_t tp = pk + 1; std::string sp;
                                if (scan_type_for_fn(t, tp, sp)) mark_k2("function type", 2);
                                if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
                            }
                        }
                    }
                    j = rp + 1;
                }
            }
            bool has_ret_type = false;
            if (j < n && t[j]->kind == KTok::Colon) {
                has_ret_type = true;
                ++j;
                std::string sp;
                if (scan_type_for_fn(t, j, sp)) mark_k2("function type", 2);
                if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
            }
            if (j < n && t[j]->kind == KTok::LBrace) {
                if (bctx == BraceCtx::InterfaceBody) mark_k2("interface default fun", 2);
                is_decl_brace[j] = 1;
            } else if (j < n && t[j]->kind == KTok::Assign) {
                if (bctx == BraceCtx::InterfaceBody) mark_k2("interface default fun", 2);
                if (!has_ret_type && j + 1 < n && !is_simple_literal(t[j + 1]->kind)) {
                    mark_k2("inferred return type", 2);
                }
            }
            reset_mods();
            allow_accessor = false;
            continue;
        }

        // `val` / `var` declaration (outside param list)
        if ((k == KTok::KwVal || k == KTok::KwVar) && pstack.empty()) {
            if (next && next->kind == KTok::LParen) {
                mark_k2("destructuring", 2);
            } else if (next && next->kind == KTok::Ident) {
                // Check extension property `val Foo<T>?.bar`
                size_t r = i + 2;
                while (r < n) {
                    if (t[r]->kind == KTok::Lt) {
                        size_t end = skip_type_args(t, r);
                        if (end > r) { r = end; continue; }
                        break;
                    }
                    if (t[r]->kind == KTok::Question) { ++r; continue; }
                    break;
                }
                if (r + 1 < n && t[r]->kind == KTok::Dot && t[r + 1]->kind == KTok::Ident) {
                    mark_k2("extension prop", 2);
                } else if (collect_meta && bctx == BraceCtx::TopLevel && !mod_private) {
                    out.top_decls.insert(next->text);
                }
                if (r < n && t[r]->kind == KTok::Colon) {
                    size_t tp = r + 1; std::string sp;
                    if (scan_type_for_fn(t, tp, sp)) mark_k2("function type", 2);
                    if (!sp.empty()) mark_k2("kotlin type " + sp, 2);
                }
            }
            if (bctx == BraceCtx::InterfaceBody) {
                mark_k2("interface property", 2);
            } else if (bctx == BraceCtx::TopLevel) {
                mark_standalone("top-level prop");
                has_top_facade = true;
            } else if ((bctx == BraceCtx::ClassBody || bctx == BraceCtx::EnumBody) && !mod_private) {
                mark_standalone("body property");
            }
            allow_accessor = (bctx == BraceCtx::TopLevel || bctx == BraceCtx::ClassBody ||
                              bctx == BraceCtx::EnumBody || bctx == BraceCtx::ObjectBody);
            reset_mods();
            continue;
        }

        // Identifiers (soft keywords, stdlib inline extensions/helpers, infix ops, custom accessors)
        if (k == KTok::Ident) {
            std::string_view sv = tk.text;
            bool after_dot = prev && (prev->kind == KTok::Dot || prev->kind == KTok::QuestionDot);
            if (!after_dot) {
                if (sv == "const" && next && next->kind == KTok::KwVal) {
                    mark_k2("const val", 2);
                } else if (sv == "value" && next && next->kind == KTok::KwClass) {
                    mark_k2("value class", 3);
                } else if (sv == "annotation" && next && next->kind == KTok::KwClass) {
                    mark_k2("annotation class", 3);
                } else if (sv == "by" && prev &&
                           (prev->kind == KTok::Ident || prev->kind == KTok::RParen ||
                            prev->kind == KTok::Gt || prev->kind == KTok::Question) &&
                           next && is_expr_start(next->kind)) {
                    mark_k2("by", 3);
                } else if (sv == "out" && prev && (prev->kind == KTok::Lt || prev->kind == KTok::Comma) &&
                           next && next->kind == KTok::Ident) {
                    mark_k2("variance (in/out)", 2);
                } else if (is_k2_hard_keyword(sv)) {
                    mark_k2(sv, 3);
                    if (sv == "typealias" && collect_meta && bctx == BraceCtx::TopLevel &&
                        !mod_private && next && next->kind == KTok::Ident) {
                        out.top_decls.insert(next->text);
                    }
                } else if (allow_accessor && pstack.empty() &&
                           ((sv == "get" && i + 2 < n && t[i + 1]->kind == KTok::LParen && t[i + 2]->kind == KTok::RParen &&
                             (i + 3 < n && (t[i + 3]->kind == KTok::Assign || t[i + 3]->kind == KTok::LBrace))) ||
                            (sv == "set" && next && next->kind == KTok::LParen))) {
                    mark_k2("custom accessor", 2);
                } else if (next && next->kind == KTok::LParen && is_k2_stdlib_fn(sv)) {
                    mark_k2("stdlib " + std::string(sv), 2);
                } else if (prev && !nlb && is_expr_end(prev->kind) && next && is_expr_start(next->kind)) {
                    if (is_k2_infix_op(sv)) {
                        mark_k2("infix " + std::string(sv), 2);
                    } else if (sv == "until" &&
                               (pstack.empty() || pstack.back().kind != 3 || !pstack.back().for_saw_in)) {
                        mark_k2("infix until", 2);
                    }
                }
            } else {
                if (is_k2_stdlib_member(sv)) {
                    mark_k2("stdlib ." + std::string(sv), 2);
                }
            }
            if (!is_modifier_tok(tk)) reset_mods();
            continue;
        }

        if (!is_modifier_tok(tk)) reset_mods();
    }

    if (collect_meta && has_top_facade && !filename.empty()) {
        out.top_decls.insert(facade_class_name(filename));
    }

    if (!k2_reason.empty()) {
        out.cls.tier = KtTier::RequiresK2;
        out.cls.reason = std::move(k2_reason);
    } else if (!standalone_reason.empty()) {
        out.cls.tier = KtTier::NativeStandalone;
        out.cls.reason = std::move(standalone_reason);
    }
    return out;
}

std::string short_filename(const std::string& p, size_t idx) {
    if (p.empty()) return "file#" + std::to_string(idx);
    std::string fn = fs::path(p).filename().string();
    return fn.empty() ? p : fn;
}

// Returns the first matched top-level declaration of `dst` referenced by `src`, or empty string.
std::string find_ref_between(const KtFileAnalysis& src, const KtFileAnalysis& dst) {
    if (dst.top_decls.empty()) return {};
    bool same_pkg = (src.pkg == dst.pkg);
    bool imports_dst_pkg_wc = false;
    if (!dst.pkg.empty()) {
        for (const auto& [ip, wc] : src.imports) {
            if (wc && ip == dst.pkg) { imports_dst_pkg_wc = true; break; }
        }
    }
    for (const auto& decl : dst.top_decls) {
        if ((same_pkg || imports_dst_pkg_wc) && src.idents.count(decl)) {
            return decl;
        }
        std::string fqn = dst.pkg.empty() ? decl : (dst.pkg + "." + decl);
        std::string fqn_dot = fqn + ".";
        for (const auto& [ip, wc] : src.imports) {
            (void)wc;
            if (ip == fqn || starts_with(ip, fqn_dot)) {
                return decl;
            }
        }
        if (!dst.pkg.empty() && src.qname_prefixes.count(fqn)) {
            return decl;
        }
    }
    return {};
}

} // namespace

KtClassifyResult kt_classify(const std::string& src) {
    auto toks = lex_kotlin(src);
    return analyze_kotlin_tokens("", toks, false).cls;
}

bool kt_needs_k2(const std::string& src) {
    return kt_classify(src).tier == KtTier::RequiresK2;
}

KtPartition partition_kotlin_files(
    const std::vector<std::string>& filenames,
    const std::vector<std::string>& sources) {
    const size_t n = sources.size();
    KtPartition part;
    part.reasons.resize(n);
    if (n == 0) return part;

    std::vector<KtFileAnalysis> analyses(n);
    auto run_one = [&](size_t i) {
        std::string fn = (i < filenames.size()) ? filenames[i] : "";
        auto toks = lex_kotlin(sources[i]);
        analyses[i] = analyze_kotlin_tokens(fn, toks, true);
    };
    if (n >= 8) {
        parallel_for(n, run_one);
    } else {
        for (size_t i = 0; i < n; ++i) run_one(i);
    }

    bool any_k2 = false;
    for (size_t i = 0; i < n; ++i) {
        part.reasons[i] = analyses[i].cls.reason;
        if (analyses[i].cls.tier == KtTier::RequiresK2) any_k2 = true;
    }

    if (!any_k2) {
        part.native_indices.reserve(n);
        for (size_t i = 0; i < n; ++i) part.native_indices.push_back(i);
        return part;
    }

    std::vector<uint8_t> is_k2(n, 0);
    for (size_t i = 0; i < n; ++i) {
        if (analyses[i].cls.tier == KtTier::RequiresK2) is_k2[i] = 1;
    }

    // Fixed-point promotion
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < n; ++i) {
            if (is_k2[i]) continue;
            // Rule 1: native file references any K2 top-level declaration
            for (size_t k = 0; k < n; ++k) {
                if (!is_k2[k]) continue;
                std::string dep = find_ref_between(analyses[i], analyses[k]);
                if (!dep.empty()) {
                    is_k2[i] = 1;
                    std::string kfn = short_filename(k < filenames.size() ? filenames[k] : "", k);
                    part.reasons[i] = "refs K2 " + kfn + " (" + dep + ")";
                    changed = true;
                    break;
                }
            }
            if (is_k2[i]) continue;
            // Rule 2: NativeStandalone file referenced by any K2 file
            if (analyses[i].cls.tier == KtTier::NativeStandalone) {
                for (size_t k = 0; k < n; ++k) {
                    if (!is_k2[k]) continue;
                    std::string dep = find_ref_between(analyses[k], analyses[i]);
                    if (!dep.empty()) {
                        is_k2[i] = 1;
                        std::string kfn = short_filename(k < filenames.size() ? filenames[k] : "", k);
                        part.reasons[i] = "referenced by K2 " + kfn + " (" + dep + ")";
                        changed = true;
                        break;
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < n; ++i) {
        if (is_k2[i]) part.k2_indices.push_back(i);
        else part.native_indices.push_back(i);
    }
    return part;
}

std::unique_ptr<CompilationUnit> parse_kotlin_to_ast(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag) {
    auto toks = lex_kotlin(source);
    KtParser p(filename, toks, diag);
    return p.parse();
}

} // namespace mcj
