#include "kotlin/kt_frontend.h"
#include "java/lexer.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

bool kt_needs_k2_daemon(const std::string& src) {
    static const char* markers[] = {
        "@Composable", "@Serializable", "suspend fun", "suspend ", "reified ",
        "companion object", "sealed class", "sealed interface", " by ",
        "inline fun", "crossinline", "noinline", "operator fun", "infix fun",
        "typealias ", "lateinit var", "actual ", "expect ",
    };
    for (const char* m : markers) {
        if (src.find(m) != std::string::npos) return true;
    }
    return false;
}

namespace {

enum class KTok : uint16_t {
    Eof = 0, Newline, Ident, IntLit, LongLit, FloatLit, DoubleLit, CharLit, StringLit,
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
                adv(); adv();
                int depth = 1;
                while (i + 1 < n && depth > 0) {
                    if (src[i] == '/' && src[i + 1] == '*') { adv(); adv(); ++depth; }
                    else if (src[i] == '*' && src[i + 1] == '/') { adv(); adv(); --depth; }
                    else adv();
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
            if (i + 2 < n && src[i + 1] == '"' && src[i + 2] == '"') {
                adv(); adv(); adv();
                while (i < n) {
                    if (i + 2 < n && src[i] == '"' && src[i + 1] == '"' && src[i + 2] == '"') {
                        adv(); adv(); adv(); break;
                    }
                    adv();
                }
            } else {
                adv();
                while (i < n && src[i] != '"' && src[i] != '\n') {
                    if (src[i] == '\\' && i + 1 < n) adv();
                    adv();
                }
                if (i < n && src[i] == '"') adv();
            }
            out.push_back({KTok::StringLit, std::string(src.substr(start, i - start)), sl, sc});
            continue;
        }
        if (c == '\'') {
            adv();
            while (i < n && src[i] != '\'' && src[i] != '\n') {
                if (src[i] == '\\' && i + 1 < n) adv();
                adv();
            }
            if (i < n && src[i] == '\'') adv();
            out.push_back({KTok::CharLit, std::string(src.substr(start, i - start)), sl, sc});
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
            case '&': if (match('&')) k = KTok::AmpAmp; break;
            case '|': if (match('|')) k = KTok::PipePipe; break;
            default: continue;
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

} // namespace

std::unique_ptr<CompilationUnit> parse_kotlin_to_ast(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag) {
    auto toks = lex_kotlin(source);
    KtParser p(filename, toks, diag);
    return p.parse();
}

} // namespace mcj
