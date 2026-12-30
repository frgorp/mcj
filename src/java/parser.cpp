#include "java/parser.h"
#include <algorithm>
#include <iostream>

namespace mcj {

namespace {

class JavaParser {
public:
    JavaParser(const std::string& filename, const std::vector<Token>& toks, Diagnostics& diag)
        : file_(filename), toks_(toks), diag_(diag) {}

    std::unique_ptr<CompilationUnit> parse_unit() {
        auto cu = std::make_unique<CompilationUnit>();
        cu->filename = file_;

        // Optional annotations before package
        std::vector<Annotation> leading_annos;
        while (check(TokKind::At)) leading_annos.push_back(parse_annotation());

        if (match(TokKind::KwPackage)) {
            cu->package_name = parse_qualified_name();
            expect(TokKind::Semi);
            leading_annos.clear();
        }

        while (check(TokKind::KwImport)) {
            cu->imports.push_back(parse_import());
        }

        while (!at_end()) {
            if (match(TokKind::Semi)) continue;
            auto cls = parse_type_decl(false, std::move(leading_annos));
            leading_annos.clear();
            if (cls) cu->types.push_back(std::move(cls));
            else advance();
        }
        return cu;
    }

private:
    const std::string& file_;
    const std::vector<Token>& toks_;
    Diagnostics& diag_;
    size_t pos_ = 0;

    const Token& peek(size_t offset = 0) const {
        size_t idx = pos_ + offset;
        return idx < toks_.size() ? toks_[idx] : toks_.back();
    }
    bool at_end() const { return peek().kind == TokKind::Eof; }
    bool check(TokKind k, size_t offset = 0) const { return peek(offset).kind == k; }
    const Token& advance() {
        if (pos_ + 1 < toks_.size()) return toks_[pos_++];
        return toks_.back();
    }
    bool match(TokKind k) {
        if (check(k)) { advance(); return true; }
        return false;
    }
    bool expect(TokKind k, const char* msg = nullptr) {
        if (match(k)) return true;
        if (error_count_ < 32) {
            ++error_count_;
            std::string got = peek().kind == TokKind::Eof ? "<eof>" : std::string(peek().text);
            diag_.error(file_, peek().line, peek().col,
                        msg ? std::string(msg) : ("expected " + std::string(tok_name(k)) + ", got '" + got + "'"));
        }
        return false;
    }

    int error_count_ = 0;
    int in_switch_expr_ = 0;

    static const char* tok_name(TokKind k) {
        switch (k) {
            case TokKind::LParen: return "'('";
            case TokKind::RParen: return "')'";
            case TokKind::LBrace: return "'{'";
            case TokKind::RBrace: return "'}'";
            case TokKind::LBracket: return "'['";
            case TokKind::RBracket: return "']'";
            case TokKind::Semi: return "';'";
            case TokKind::Comma: return "','";
            case TokKind::Dot: return "'.'";
            case TokKind::Colon: return "':'";
            case TokKind::Arrow: return "'->'";
            case TokKind::At: return "'@'";
            case TokKind::KwWhile: return "'while'";
            case TokKind::KwClass: return "'class'";
            case TokKind::KwImport: return "'import'";
            case TokKind::Ident: return "identifier";
            default: return "token";
        }
    }

    void error_at(const Token& t, std::string msg) {
        if (error_count_ < 32) {
            ++error_count_;
            diag_.error(file_, t.line, t.col, std::move(msg));
        }
    }

    std::string parse_ident() {
        if (check(TokKind::Ident)) return std::string(advance().text);
        // Allow contextual keywords as identifiers (var, record, sealed, permits, yield, etc. are already Ident)
        std::string got = peek().kind == TokKind::Eof ? "<eof>" : std::string(peek().text);
        error_at(peek(), "expected identifier, got '" + got + "'");
        return "_err_";
    }

    std::string parse_qualified_name() {
        std::string s = parse_ident();
        while (check(TokKind::Dot) && check(TokKind::Ident, 1)) {
            advance();
            s += '.';
            s += parse_ident();
        }
        return s;
    }

    ImportDecl parse_import() {
        ImportDecl imp;
        expect(TokKind::KwImport);
        if (match(TokKind::KwStatic)) imp.is_static = true;
        imp.path = parse_ident();
        while (match(TokKind::Dot)) {
            if (match(TokKind::Star)) {
                imp.is_wildcard = true;
                break;
            }
            imp.path += '.';
            imp.path += parse_ident();
        }
        expect(TokKind::Semi);
        return imp;
    }

    AnnoValue parse_annotation_value() {
        AnnoValue av;
        if (check(TokKind::At)) {
            av.kind = AnnoValue::AnnotationVal;
            av.nested = std::make_shared<Annotation>(parse_annotation());
            return av;
        }
        if (match(TokKind::LBrace)) {
            av.kind = AnnoValue::ArrayVal;
            while (!at_end() && !check(TokKind::RBrace)) {
                size_t before = pos_;
                av.array.push_back(parse_annotation_value());
                if (!match(TokKind::Comma)) break;
                if (pos_ == before) advance();
            }
            expect(TokKind::RBrace);
            return av;
        }
        av.kind = AnnoValue::ExprVal;
        av.expr = std::shared_ptr<Expr>(parse_ternary().release());
        return av;
    }

    Annotation parse_annotation() {
        Annotation a;
        expect(TokKind::At);
        a.name = parse_qualified_name();
        if (match(TokKind::LParen)) {
            if (!check(TokKind::RParen)) {
                if (check(TokKind::Ident) && check(TokKind::Assign, 1)) {
                    do {
                        size_t before = pos_;
                        std::string k = parse_ident();
                        expect(TokKind::Assign);
                        AnnoValue v = parse_annotation_value();
                        a.elements.push_back({std::move(k), std::move(v)});
                        if (pos_ == before) { advance(); break; }
                    } while (match(TokKind::Comma) && !check(TokKind::RParen));
                } else {
                    AnnoValue v = parse_annotation_value();
                    a.elements.push_back({"value", std::move(v)});
                }
            }
            if (!check(TokKind::RParen)) {
                // Recovery: skip to matching ')'
                int depth = 1;
                while (!at_end() && depth > 0) {
                    if (check(TokKind::LParen)) ++depth;
                    else if (check(TokKind::RParen)) --depth;
                    advance();
                }
            } else {
                advance();
            }
        }
        return a;
    }

    struct Mods {
        uint16_t flags = 0;
        bool is_default = false;
        bool is_sealed = false;
        bool is_non_sealed = false;
        std::vector<Annotation> annos;
    };

    bool looks_like_type_or_mod_after_sealed(size_t off) const {
        TokKind k = peek(off).kind;
        return k == TokKind::KwClass || k == TokKind::KwInterface ||
               k == TokKind::KwAbstract || k == TokKind::KwFinal ||
               k == TokKind::KwPublic || k == TokKind::KwProtected ||
               k == TokKind::KwPrivate || k == TokKind::KwStatic ||
               k == TokKind::KwStrictfp || k == TokKind::At;
    }

    Mods parse_modifiers(std::vector<Annotation> existing = {}) {
        Mods m;
        m.annos = std::move(existing);
        while (true) {
            if (check(TokKind::At)) {
                if (check(TokKind::KwInterface, 1)) break; // @interface declaration
                m.annos.push_back(parse_annotation());
            } else if (match(TokKind::KwPublic)) m.flags |= ACC_PUBLIC;
            else if (match(TokKind::KwPrivate)) m.flags |= ACC_PRIVATE;
            else if (match(TokKind::KwProtected)) m.flags |= ACC_PROTECTED;
            else if (match(TokKind::KwStatic)) m.flags |= ACC_STATIC;
            else if (match(TokKind::KwFinal)) m.flags |= ACC_FINAL;
            else if (match(TokKind::KwAbstract)) m.flags |= ACC_ABSTRACT;
            else if (match(TokKind::KwNative)) m.flags |= ACC_NATIVE;
            else if (match(TokKind::KwSynchronized)) m.flags |= ACC_SYNCHRONIZED;
            else if (match(TokKind::KwTransient)) m.flags |= ACC_TRANSIENT;
            else if (match(TokKind::KwVolatile)) m.flags |= ACC_VOLATILE;
            else if (match(TokKind::KwStrictfp)) m.flags |= ACC_STRICT;
            else if (match(TokKind::KwDefault)) m.is_default = true;
            else if (check(TokKind::Ident) && peek().text == "sealed" && looks_like_type_or_mod_after_sealed(1)) {
                m.is_sealed = true;
                advance();
            } else if (check(TokKind::Ident) && peek().text == "non" && check(TokKind::Minus, 1) &&
                       check(TokKind::Ident, 2) && peek(2).text == "sealed") {
                m.is_non_sealed = true;
                advance(); advance(); advance();
            } else break;
        }
        return m;
    }

    // Split `>>` or `>>>` when closing nested generic type arguments `<A<B>>`
    // Instead of mutating tokens, track pending `>` count!
    int pending_gt_ = 0;

    bool match_gt_in_generics() {
        if (pending_gt_ > 0) { --pending_gt_; return true; }
        if (match(TokKind::Gt)) return true;
        if (match(TokKind::RShift)) { pending_gt_ = 1; return true; }
        if (match(TokKind::URShift)) { pending_gt_ = 2; return true; }
        return false;
    }

    void parse_type_params(std::vector<std::string>& params, std::vector<TypeRef>& bounds) {
        if (!match(TokKind::Lt)) return;
        while (!at_end()) {
            size_t before = pos_;
            while (check(TokKind::At)) parse_annotation();
            params.push_back(parse_ident());
            TypeRef first_bound;
            if (match(TokKind::KwExtends)) {
                first_bound = parse_type();
                while (match(TokKind::Amp)) parse_type();
            }
            bounds.push_back(std::move(first_bound));
            if (match(TokKind::Comma)) continue;
            if (match_gt_in_generics()) break;
            if (pos_ == before) { advance(); break; }
            break;
        }
    }

    bool is_primitive_tok(TokKind k) const {
        switch (k) {
            case TokKind::KwBoolean: case TokKind::KwByte: case TokKind::KwChar:
            case TokKind::KwShort: case TokKind::KwInt: case TokKind::KwLong:
            case TokKind::KwFloat: case TokKind::KwDouble: case TokKind::KwVoid:
                return true;
            default: return false;
        }
    }

    TypeRef parse_type(bool allow_void = false) {
        TypeRef tr;
        while (check(TokKind::At)) parse_annotation();

        if (is_primitive_tok(peek().kind)) {
            if (peek().kind == TokKind::KwVoid && !allow_void) {
                diag_.error(file_, peek().line, peek().col, "void not allowed here");
            }
            tr.name = std::string(advance().text);
        } else if (match(TokKind::Question)) {
            tr.name = "java.lang.Object";
            tr.wildcard = 1;
            if (match(TokKind::KwExtends)) {
                TypeRef bound = parse_type();
                tr.name = std::move(bound.name);
                tr.type_args = std::move(bound.type_args);
                tr.array_dims = bound.array_dims;
                tr.wildcard = 2;
            } else if (match(TokKind::KwSuper)) {
                // Erasure of `? super T` is java.lang.Object
                parse_type();
                tr.name = "java.lang.Object";
                tr.wildcard = 3;
            }
            return tr;
        } else {
            tr.name = parse_ident();
            if (check(TokKind::Lt)) parse_type_args(tr.type_args);
            while (check(TokKind::Dot) && (check(TokKind::Ident, 1) || check(TokKind::At, 1))) {
                advance();
                while (check(TokKind::At)) parse_annotation();
                tr.name += '.';
                tr.name += parse_ident();
                if (check(TokKind::Lt)) {
                    std::vector<TypeRef> nested_args;
                    parse_type_args(nested_args);
                    tr.type_args = std::move(nested_args);
                }
            }
        }
        while (true) {
            while (check(TokKind::At)) parse_annotation();
            if (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                advance(); advance();
                tr.array_dims++;
            } else break;
        }
        return tr;
    }

    void parse_type_args(std::vector<TypeRef>& out) {
        if (!match(TokKind::Lt)) return;
        if (match_gt_in_generics()) return; // diamond <>
        while (!at_end()) {
            size_t before = pos_;
            out.push_back(parse_type());
            if (match(TokKind::Comma)) continue;
            if (match_gt_in_generics()) break;
            if (pos_ == before) advance();
            break;
        }
    }

    std::unique_ptr<ClassDecl> parse_type_decl(bool in_interface, std::vector<Annotation> leading = {}) {
        Mods m = parse_modifiers(std::move(leading));
        return parse_type_decl_after_mods(m, in_interface);
    }

    std::unique_ptr<ClassDecl> parse_type_decl_after_mods(const Mods& m, bool in_interface) {
        auto cls = std::make_unique<ClassDecl>();
        cls->line = peek().line;
        cls->access_flags = m.flags;
        cls->is_sealed = m.is_sealed;
        cls->annotations = m.annos;
        if (in_interface) cls->access_flags |= ACC_PUBLIC | ACC_STATIC;

        if (match(TokKind::KwClass)) {
            cls->kind = ClassDecl::Class;
            cls->access_flags |= ACC_SUPER;
        } else if (match(TokKind::KwInterface)) {
            cls->kind = ClassDecl::Interface;
            cls->access_flags |= ACC_INTERFACE | ACC_ABSTRACT;
        } else if (match(TokKind::KwEnum)) {
            cls->kind = ClassDecl::Enum;
            cls->access_flags |= ACC_ENUM | ACC_SUPER;
        } else if (check(TokKind::At) && check(TokKind::KwInterface, 1)) {
            advance(); advance();
            cls->kind = ClassDecl::Annotation;
            cls->access_flags |= ACC_INTERFACE | ACC_ABSTRACT | ACC_ANNOTATION;
        } else if (check(TokKind::Ident) && peek().text == "record") {
            advance();
            cls->kind = ClassDecl::Record;
            cls->access_flags |= ACC_FINAL | ACC_SUPER;
        } else {
            return nullptr;
        }

        cls->name = parse_ident();
        if (check(TokKind::Lt)) parse_type_params(cls->type_params, cls->type_param_bounds);

        if (cls->kind == ClassDecl::Record && match(TokKind::LParen)) {
            if (!check(TokKind::RParen)) {
                do {
                    ParamDecl p;
                    while (true) {
                        if (check(TokKind::At)) p.annotations.push_back(parse_annotation());
                        else if (match(TokKind::KwFinal)) p.is_final = true;
                        else break;
                    }
                    p.type = parse_type();
                    if (match(TokKind::Ellipsis)) {
                        p.type.is_varargs = true;
                        p.type.array_dims++;
                    }
                    p.name = parse_ident();
                    while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                        advance(); advance(); p.type.array_dims++;
                    }
                    cls->record_components.push_back(std::move(p));
                } while (match(TokKind::Comma));
            }
            expect(TokKind::RParen);
        }

        if (match(TokKind::KwExtends)) {
            if (cls->kind == ClassDecl::Interface) {
                do { cls->implements_types.push_back(parse_type()); } while (match(TokKind::Comma));
            } else {
                cls->extends_type = parse_type();
            }
        }
        if (match(TokKind::KwImplements)) {
            do { cls->implements_types.push_back(parse_type()); } while (match(TokKind::Comma));
        }
        if (check(TokKind::Ident) && peek().text == "permits") {
            cls->is_sealed = true;
            advance();
            do { cls->permitted_types.push_back(parse_type()); } while (match(TokKind::Comma));
        }

        expect(TokKind::LBrace, "expected '{' for class body");
        parse_class_body(*cls);
        expect(TokKind::RBrace, "expected '}' closing class body");
        return cls;
    }

    void parse_class_body(ClassDecl& cls) {
        bool is_iface = (cls.kind == ClassDecl::Interface || cls.kind == ClassDecl::Annotation);

        if (cls.kind == ClassDecl::Enum) {
            while (!at_end() && !check(TokKind::RBrace) && !check(TokKind::Semi)) {
                while (check(TokKind::At)) parse_annotation();
                if (check(TokKind::RBrace) || check(TokKind::Semi)) break;
                EnumConstDecl ec;
                ec.line = peek().line;
                ec.name = parse_ident();
                if (match(TokKind::LParen)) {
                    if (!check(TokKind::RParen)) {
                        do { ec.args.push_back(parse_expr()); } while (match(TokKind::Comma));
                    }
                    expect(TokKind::RParen);
                }
                if (match(TokKind::LBrace)) {
                    ec.body = std::make_unique<ClassDecl>();
                    ec.body->kind = ClassDecl::Class;
                    parse_class_body(*ec.body);
                    expect(TokKind::RBrace);
                }
                cls.enum_constants.push_back(std::move(ec));
                if (!match(TokKind::Comma)) break;
            }
            match(TokKind::Semi);
        }

        while (!at_end() && !check(TokKind::RBrace)) {
            if (match(TokKind::Semi)) continue;
            size_t member_start_pos = pos_;

            // Static or instance initializer block
            if (check(TokKind::LBrace)) {
                InitBlock ib;
                ib.is_static = false;
                ib.line = peek().line;
                ib.body = parse_block();
                cls.init_blocks.push_back(std::move(ib));
                continue;
            }
            if (check(TokKind::KwStatic) && check(TokKind::LBrace, 1)) {
                int ln = peek().line;
                advance();
                InitBlock ib;
                ib.is_static = true;
                ib.line = ln;
                ib.body = parse_block();
                cls.init_blocks.push_back(std::move(ib));
                continue;
            }

            Mods m = parse_modifiers();

            // Nested type declaration?
            if (check(TokKind::KwClass) || check(TokKind::KwInterface) || check(TokKind::KwEnum) ||
                (check(TokKind::At) && check(TokKind::KwInterface, 1)) ||
                (check(TokKind::Ident) && peek().text == "record" && check(TokKind::Ident, 1))) {
                auto nested = parse_type_decl_after_mods(m, is_iface);
                if (nested) cls.nested_classes.push_back(std::move(nested));
                continue;
            }

            // Optional generic method/constructor type parameters
            std::vector<std::string> m_tparams;
            std::vector<TypeRef> m_tbounds;
            if (check(TokKind::Lt)) parse_type_params(m_tparams, m_tbounds);

            // Compact record constructor? `RecordName { ... }`
            if (cls.kind == ClassDecl::Record && check(TokKind::Ident) &&
                peek().text == cls.name && check(TokKind::LBrace, 1)) {
                MethodDecl md;
                md.line = peek().line; md.col = peek().col;
                md.access_flags = m.flags ? m.flags : ACC_PUBLIC;
                md.is_constructor = true;
                md.is_compact_constructor = true;
                md.name = "<init>";
                md.return_type.name = "void";
                md.annotations = std::move(m.annos);
                advance(); // name
                md.body = parse_block();
                cls.methods.push_back(std::move(md));
                continue;
            }

            // Constructor? `ClassName(`
            if (check(TokKind::Ident) && peek().text == cls.name && check(TokKind::LParen, 1)) {
                MethodDecl md;
                md.line = peek().line; md.col = peek().col;
                md.access_flags = m.flags;
                md.is_constructor = true;
                md.name = "<init>";
                md.return_type.name = "void";
                md.type_params = std::move(m_tparams);
                md.type_param_bounds = std::move(m_tbounds);
                md.annotations = std::move(m.annos);
                advance(); // name
                parse_param_list(md.params, md.access_flags);
                if (match(TokKind::KwThrows)) {
                    do { md.throws_types.push_back(parse_type()); } while (match(TokKind::Comma));
                }
                md.body = parse_block();
                cls.methods.push_back(std::move(md));
                continue;
            }

            // Field or Method
            int member_line = peek().line;
            int member_col = peek().col;
            TypeRef t = parse_type(true);
            std::string name = parse_ident();

            if (check(TokKind::LParen)) {
                MethodDecl md;
                md.line = member_line; md.col = member_col;
                md.access_flags = m.flags;
                md.is_default_method = m.is_default;
                if (is_iface) {
                    if (!(md.access_flags & ACC_PRIVATE)) {
                        md.access_flags |= ACC_PUBLIC;
                    }
                    if (!m.is_default && !(md.access_flags & ACC_STATIC) && !(md.access_flags & ACC_PRIVATE)) {
                        md.access_flags |= ACC_ABSTRACT;
                    }
                }
                md.return_type = std::move(t);
                md.name = std::move(name);
                md.type_params = std::move(m_tparams);
                md.type_param_bounds = std::move(m_tbounds);
                md.annotations = std::move(m.annos);
                parse_param_list(md.params, md.access_flags);
                // C-style trailing array dims on return type: `int foo()[]`
                while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                    advance(); advance();
                    md.return_type.array_dims++;
                }
                if (match(TokKind::KwThrows)) {
                    do { md.throws_types.push_back(parse_type()); } while (match(TokKind::Comma));
                }
                if (cls.kind == ClassDecl::Annotation && match(TokKind::KwDefault)) {
                    md.has_anno_default = true;
                    md.anno_default = parse_annotation_value();
                    expect(TokKind::Semi);
                } else if (check(TokKind::LBrace)) {
                    md.body = parse_block();
                } else {
                    expect(TokKind::Semi);
                }
                cls.methods.push_back(std::move(md));
            } else {
                FieldDecl fd;
                fd.line = member_line;
                fd.access_flags = m.flags;
                if (is_iface) fd.access_flags |= ACC_PUBLIC | ACC_STATIC | ACC_FINAL;
                fd.type = std::move(t);
                fd.annotations = std::move(m.annos);

                auto parse_vdecl = [&](std::string vname) {
                    VarDeclarator vd;
                    vd.name = std::move(vname);
                    while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                        advance(); advance();
                        vd.extra_array_dims++;
                    }
                    if (match(TokKind::Assign)) {
                        vd.init = parse_var_init();
                    }
                    fd.vars.push_back(std::move(vd));
                };
                parse_vdecl(std::move(name));
                while (match(TokKind::Comma)) {
                    parse_vdecl(parse_ident());
                }
                expect(TokKind::Semi);
                cls.fields.push_back(std::move(fd));
            }
            if (pos_ == member_start_pos) advance();
        }
    }

    void parse_param_list(std::vector<ParamDecl>& params, uint16_t& method_flags) {
        expect(TokKind::LParen);
        if (!check(TokKind::RParen)) {
            do {
                ParamDecl p;
                while (true) {
                    if (check(TokKind::At)) p.annotations.push_back(parse_annotation());
                    else if (match(TokKind::KwFinal)) p.is_final = true;
                    else break;
                }
                p.type = parse_type();
                if (match(TokKind::Ellipsis)) {
                    p.type.is_varargs = true;
                    p.type.array_dims++;
                    method_flags |= ACC_VARARGS;
                }
                // Receiver parameter `Foo this`
                if (check(TokKind::KwThis)) {
                    advance();
                    continue;
                }
                p.name = parse_ident();
                while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                    advance(); advance();
                    p.type.array_dims++;
                }
                params.push_back(std::move(p));
            } while (match(TokKind::Comma));
        }
        expect(TokKind::RParen);
    }

    ExprPtr parse_var_init() {
        if (check(TokKind::LBrace)) return parse_array_init();
        return parse_expr();
    }

    ExprPtr parse_array_init() {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::ArrayInit;
        e->line = peek().line;
        expect(TokKind::LBrace);
        while (!at_end() && !check(TokKind::RBrace)) {
            e->args.push_back(parse_var_init());
            if (!match(TokKind::Comma)) break;
        }
        expect(TokKind::RBrace);
        return e;
    }

    StmtPtr parse_block() {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Block;
        s->line = peek().line; s->col = peek().col;
        expect(TokKind::LBrace);
        while (!at_end() && !check(TokKind::RBrace)) {
            size_t before = pos_;
            auto st = parse_stmt();
            if (st) s->stmts.push_back(std::move(st));
            if (pos_ == before) advance();
        }
        expect(TokKind::RBrace);
        return s;
    }

    // Speculatively check if current position starts a local variable declaration
    bool is_local_var_decl() {
        size_t save = pos_;
        int save_gt = pending_gt_;
        auto restore = [&]() { pos_ = save; pending_gt_ = save_gt; };

        while (check(TokKind::At)) {
            advance();
            if (!check(TokKind::Ident)) { restore(); return false; }
            advance();
            while (check(TokKind::Dot) && check(TokKind::Ident, 1)) { advance(); advance(); }
            if (check(TokKind::LParen)) {
                int d = 1; advance();
                while (!at_end() && d > 0) {
                    if (check(TokKind::LParen)) ++d;
                    else if (check(TokKind::RParen)) --d;
                    advance();
                }
            }
        }
        if (match(TokKind::KwFinal)) { restore(); return true; }

        if (is_primitive_tok(peek().kind) && peek().kind != TokKind::KwVoid) {
            advance();
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) { advance(); advance(); }
            bool ok = check(TokKind::Ident);
            restore();
            return ok;
        }

        if (!check(TokKind::Ident)) { restore(); return false; }
        advance();
        auto skip_generics = [&]() -> bool {
            if (!check(TokKind::Lt)) return true;
            int depth = 1; advance();
            while (!at_end() && depth > 0) {
                TokKind k = peek().kind;
                if (k == TokKind::Lt) { ++depth; advance(); }
                else if (k == TokKind::Gt) { --depth; advance(); }
                else if (k == TokKind::RShift) { depth -= 2; advance(); }
                else if (k == TokKind::URShift) { depth -= 3; advance(); }
                else if (k == TokKind::Ident || k == TokKind::Dot || k == TokKind::Comma ||
                         k == TokKind::Question || k == TokKind::KwExtends || k == TokKind::KwSuper ||
                         k == TokKind::LBracket || k == TokKind::RBracket || k == TokKind::Amp ||
                         k == TokKind::At || is_primitive_tok(k)) {
                    advance();
                } else return false;
            }
            return depth <= 0;
        };
        if (!skip_generics()) { restore(); return false; }
        while (check(TokKind::Dot) && check(TokKind::Ident, 1)) {
            advance(); advance();
            if (!skip_generics()) { restore(); return false; }
        }
        while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) { advance(); advance(); }
        bool ok = check(TokKind::Ident);
        restore();
        return ok;
    }

    StmtPtr parse_var_decl_stmt(bool expect_semi) {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::VarDecl;
        s->line = peek().line; s->col = peek().col;
        while (true) {
            if (check(TokKind::At)) parse_annotation();
            else if (match(TokKind::KwFinal)) s->var_final = true;
            else break;
        }
        s->var_type = parse_type();
        do {
            VarDeclarator vd;
            vd.name = parse_ident();
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                advance(); advance();
                vd.extra_array_dims++;
            }
            if (match(TokKind::Assign)) {
                vd.init = parse_var_init();
            }
            s->vars.push_back(std::move(vd));
        } while (match(TokKind::Comma));
        if (expect_semi) expect(TokKind::Semi);
        return s;
    }

    StmtPtr parse_stmt() {
        int ln = peek().line;
        int col = peek().col;
        if (check(TokKind::Invalid)) {
            error_at(peek(), "unexpected character '" + std::string(peek().text) + "'");
            advance();
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Empty; s->line = ln; s->col = col;
            return s;
        }
        if (match(TokKind::Semi)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Empty; s->line = ln; s->col = col;
            return s;
        }
        if (check(TokKind::LBrace)) return parse_block();

        // Labeled statement `label: stmt`
        if (check(TokKind::Ident) && check(TokKind::Colon, 1)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Labeled; s->line = ln; s->col = col;
            s->label = parse_ident();
            advance(); // ':'
            s->then_stmt = parse_stmt();
            return s;
        }

        // Java 14+ `yield expr;` (contextual keyword)
        if (check(TokKind::Ident) && peek().text == "yield" && !check(TokKind::Semi, 1)) {
            TokKind nk = peek(1).kind;
            bool is_yield = (nk != TokKind::Assign && nk != TokKind::Dot && nk != TokKind::Colon &&
                             nk != TokKind::PlusPlus && nk != TokKind::MinusMinus && nk != TokKind::LBracket &&
                             nk != TokKind::PlusAssign && nk != TokKind::MinusAssign &&
                             nk != TokKind::StarAssign && nk != TokKind::SlashAssign &&
                             nk != TokKind::PercentAssign && nk != TokKind::AmpAssign &&
                             nk != TokKind::PipeAssign && nk != TokKind::CaretAssign &&
                             nk != TokKind::LShiftAssign && nk != TokKind::RShiftAssign &&
                             nk != TokKind::URShiftAssign && nk != TokKind::Arrow);
            if (is_yield && (in_switch_expr_ > 0 || nk != TokKind::LParen)) {
                // Only treat `yield ident` outside a switch expr as yield if followed by `;`? No, outside switch expr it's a diagnostic in sema or `yield` variable decl;
                // require `in_switch_expr_ > 0` unless not a valid var decl, wait: `yield x;` inside a method without switch expr IS a syntax/sema error if `yield` is used as a statement.
                // Check: if `in_switch_expr_ > 0`, always `Stmt::Yield`!
                if (in_switch_expr_ > 0) {
                    advance(); // yield
                    auto s = std::make_unique<Stmt>();
                    s->kind = Stmt::Yield; s->line = ln; s->col = col;
                    s->expr = parse_expr();
                    expect(TokKind::Semi);
                    return s;
                }
            }
        }

        // Local class / interface / enum / record
        if (check(TokKind::KwClass) || check(TokKind::KwInterface) || check(TokKind::KwEnum) ||
            (check(TokKind::KwAbstract) && check(TokKind::KwClass, 1)) ||
            (check(TokKind::KwFinal) && check(TokKind::KwClass, 1)) ||
            (check(TokKind::Ident) && peek().text == "record" && check(TokKind::Ident, 1) && check(TokKind::LParen, 2))) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::LocalClass; s->line = ln; s->col = col;
            s->local_class = parse_type_decl(false);
            return s;
        }

        if (match(TokKind::KwIf)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::If; s->line = ln;
            expect(TokKind::LParen);
            s->expr = parse_expr();
            expect(TokKind::RParen);
            s->then_stmt = parse_stmt();
            if (match(TokKind::KwElse)) s->else_stmt = parse_stmt();
            return s;
        }

        if (match(TokKind::KwWhile)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::While; s->line = ln;
            expect(TokKind::LParen);
            s->expr = parse_expr();
            expect(TokKind::RParen);
            s->then_stmt = parse_stmt();
            return s;
        }

        if (match(TokKind::KwDo)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::DoWhile; s->line = ln;
            s->then_stmt = parse_stmt();
            expect(TokKind::KwWhile);
            expect(TokKind::LParen);
            s->expr = parse_expr();
            expect(TokKind::RParen);
            expect(TokKind::Semi);
            return s;
        }

        if (match(TokKind::KwFor)) {
            return parse_for_stmt(ln);
        }

        if (match(TokKind::KwSwitch)) {
            return parse_switch_stmt(ln);
        }

        if (match(TokKind::KwReturn)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Return; s->line = ln;
            if (!check(TokKind::Semi)) s->expr = parse_expr();
            expect(TokKind::Semi);
            return s;
        }

        if (match(TokKind::KwThrow)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Throw; s->line = ln;
            s->expr = parse_expr();
            expect(TokKind::Semi);
            return s;
        }

        if (match(TokKind::KwBreak)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Break; s->line = ln; s->col = col;
            if (check(TokKind::Ident)) s->label = parse_ident();
            expect(TokKind::Semi);
            return s;
        }

        if (match(TokKind::KwContinue)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Continue; s->line = ln; s->col = col;
            if (check(TokKind::Ident)) s->label = parse_ident();
            expect(TokKind::Semi);
            return s;
        }

        if (match(TokKind::KwTry)) {
            return parse_try_stmt(ln);
        }

        if (match(TokKind::KwSynchronized)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Synchronized; s->line = ln;
            expect(TokKind::LParen);
            s->expr = parse_expr();
            expect(TokKind::RParen);
            s->then_stmt = parse_block();
            return s;
        }

        if (match(TokKind::KwAssert)) {
            auto s = std::make_unique<Stmt>();
            s->kind = Stmt::Assert; s->line = ln;
            s->expr = parse_expr();
            if (match(TokKind::Colon)) s->expr2 = parse_expr();
            expect(TokKind::Semi);
            return s;
        }

        if (is_local_var_decl()) {
            return parse_var_decl_stmt(true);
        }

        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::ExprStmt; s->line = ln;
        s->expr = parse_expr();
        expect(TokKind::Semi);
        return s;
    }

    StmtPtr parse_for_stmt(int ln) {
        expect(TokKind::LParen);

        // Check enhanced for-each: `for ([final] Type name : iterable)`
        if (is_local_var_decl()) {
            size_t save = pos_;
            int save_gt = pending_gt_;
            bool is_final = false;
            while (true) {
                if (check(TokKind::At)) parse_annotation();
                else if (match(TokKind::KwFinal)) is_final = true;
                else break;
            }
            TypeRef t = parse_type();
            std::string vname = parse_ident();
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                advance(); advance(); t.array_dims++;
            }
            if (match(TokKind::Colon)) {
                auto s = std::make_unique<Stmt>();
                s->kind = Stmt::ForEach; s->line = ln;
                s->var_type = std::move(t);
                s->var_final = is_final;
                VarDeclarator vd; vd.name = std::move(vname);
                s->vars.push_back(std::move(vd));
                s->expr = parse_expr();
                expect(TokKind::RParen);
                s->then_stmt = parse_stmt();
                return s;
            }
            pos_ = save; pending_gt_ = save_gt;
        }

        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::For; s->line = ln;
        if (!check(TokKind::Semi)) {
            if (is_local_var_decl()) {
                s->init_stmt = parse_var_decl_stmt(false);
            } else {
                auto blk = std::make_unique<Stmt>();
                blk->kind = Stmt::Block; blk->line = ln;
                do {
                    auto es = std::make_unique<Stmt>();
                    es->kind = Stmt::ExprStmt; es->line = peek().line;
                    es->expr = parse_expr();
                    blk->stmts.push_back(std::move(es));
                } while (match(TokKind::Comma));
                s->init_stmt = std::move(blk);
            }
        }
        expect(TokKind::Semi);
        if (!check(TokKind::Semi)) s->expr = parse_expr();
        expect(TokKind::Semi);
        if (!check(TokKind::RParen)) {
            do { s->for_updates.push_back(parse_expr()); } while (match(TokKind::Comma));
        }
        expect(TokKind::RParen);
        s->then_stmt = parse_stmt();
        return s;
    }

    void parse_switch_groups(std::vector<SwitchGroup>& groups, bool is_expr) {
        if (is_expr) ++in_switch_expr_;
        expect(TokKind::LBrace);
        while (!at_end() && !check(TokKind::RBrace)) {
            size_t before = pos_;
            SwitchGroup g;
            bool arrow_case = false;
            bool saw_label = false;
            while (check(TokKind::KwCase) || check(TokKind::KwDefault)) {
                saw_label = true;
                if (match(TokKind::KwCase)) {
                    do {
                        if (match(TokKind::KwNull)) {
                            g.has_null = true;
                        } else if (match(TokKind::KwDefault)) {
                            g.is_default = true;
                        } else {
                            g.case_labels.push_back(parse_ternary());
                        }
                    } while (match(TokKind::Comma));
                    if (match(TokKind::Arrow)) { arrow_case = true; break; }
                    expect(TokKind::Colon);
                } else if (match(TokKind::KwDefault)) {
                    g.is_default = true;
                    if (match(TokKind::Arrow)) { arrow_case = true; break; }
                    expect(TokKind::Colon);
                }
            }
            if (!saw_label) {
                error_at(peek(), "expected 'case' or 'default' in switch, got '" + std::string(peek().text) + "'");
                advance();
                continue;
            }
            g.is_arrow = arrow_case;
            if (arrow_case) {
                if (is_expr) {
                    if (check(TokKind::LBrace)) {
                        g.stmts.push_back(parse_block());
                    } else if (check(TokKind::KwThrow)) {
                        g.stmts.push_back(parse_stmt());
                    } else {
                        auto ys = std::make_unique<Stmt>();
                        ys->kind = Stmt::Yield;
                        ys->line = peek().line; ys->col = peek().col;
                        ys->expr = parse_expr();
                        expect(TokKind::Semi);
                        g.stmts.push_back(std::move(ys));
                    }
                } else {
                    g.stmts.push_back(parse_stmt());
                    auto brk = std::make_unique<Stmt>();
                    brk->kind = Stmt::Break; brk->line = peek().line;
                    g.stmts.push_back(std::move(brk));
                }
            } else {
                while (!at_end() && !check(TokKind::RBrace) && !check(TokKind::KwCase) && !check(TokKind::KwDefault)) {
                    size_t sb = pos_;
                    g.stmts.push_back(parse_stmt());
                    if (pos_ == sb) advance();
                }
            }
            groups.push_back(std::move(g));
            if (pos_ == before) advance();
        }
        expect(TokKind::RBrace);
        if (is_expr) --in_switch_expr_;
    }

    StmtPtr parse_switch_stmt(int ln) {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Switch; s->line = ln;
        expect(TokKind::LParen);
        s->expr = parse_expr();
        expect(TokKind::RParen);
        parse_switch_groups(s->switch_groups, false);
        return s;
    }

    StmtPtr parse_try_stmt(int ln) {
        auto s = std::make_unique<Stmt>();
        s->kind = Stmt::Try; s->line = ln;
        if (match(TokKind::LParen)) {
            while (!at_end() && !check(TokKind::RParen)) {
                if (is_local_var_decl()) {
                    s->resources.push_back(parse_var_decl_stmt(false));
                } else {
                    auto rs = std::make_unique<Stmt>();
                    rs->kind = Stmt::ExprStmt; rs->line = peek().line;
                    rs->expr = parse_expr();
                    s->resources.push_back(std::move(rs));
                }
                if (!match(TokKind::Semi)) break;
            }
            expect(TokKind::RParen);
        }
        s->then_stmt = parse_block();
        while (match(TokKind::KwCatch)) {
            CatchClause cc;
            expect(TokKind::LParen);
            while (true) {
                if (check(TokKind::At)) parse_annotation();
                else if (match(TokKind::KwFinal)) {}
                else break;
            }
            do { cc.types.push_back(parse_type()); } while (match(TokKind::Pipe));
            cc.var_name = parse_ident();
            expect(TokKind::RParen);
            cc.body = parse_block();
            s->catches.push_back(std::move(cc));
        }
        if (match(TokKind::KwFinally)) {
            s->else_stmt = parse_block();
        }
        return s;
    }

    // Expressions
    ExprPtr parse_expr() { return parse_assign(); }

    bool is_lambda_start() {
        size_t save = pos_;
        int save_gt = pending_gt_;
        auto restore = [&]() { pos_ = save; pending_gt_ = save_gt; };

        if (check(TokKind::Ident) && check(TokKind::Arrow, 1)) {
            restore(); return true;
        }
        if (!check(TokKind::LParen)) { restore(); return false; }
        int depth = 1;
        advance();
        while (!at_end() && depth > 0) {
            if (check(TokKind::LParen)) ++depth;
            else if (check(TokKind::RParen)) --depth;
            advance();
        }
        bool ok = check(TokKind::Arrow);
        restore();
        return ok;
    }

    ExprPtr parse_lambda() {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Lambda;
        e->line = peek().line;
        if (check(TokKind::Ident)) {
            ParamDecl p;
            p.name = parse_ident();
            e->lambda_params.push_back(std::move(p));
        } else {
            expect(TokKind::LParen);
            if (!check(TokKind::RParen)) {
                do {
                    ParamDecl p;
                    if (check(TokKind::Ident) && (check(TokKind::Comma, 1) || check(TokKind::RParen, 1))) {
                        p.name = parse_ident();
                    } else {
                        while (true) {
                            if (check(TokKind::At)) p.annotations.push_back(parse_annotation());
                            else if (match(TokKind::KwFinal)) p.is_final = true;
                            else break;
                        }
                        p.type = parse_type();
                        if (match(TokKind::Ellipsis)) { p.type.is_varargs = true; p.type.array_dims++; }
                        p.name = parse_ident();
                    }
                    e->lambda_params.push_back(std::move(p));
                } while (match(TokKind::Comma));
            }
            expect(TokKind::RParen);
        }
        expect(TokKind::Arrow);
        if (check(TokKind::LBrace)) {
            e->lambda_body = parse_block();
        } else {
            e->lambda_expr = parse_expr();
        }
        return e;
    }

    ExprPtr parse_assign() {
        if (is_lambda_start()) return parse_lambda();
        ExprPtr lhs = parse_ternary();
        TokKind k = peek().kind;
        if (k == TokKind::Assign || k == TokKind::PlusAssign || k == TokKind::MinusAssign ||
            k == TokKind::StarAssign || k == TokKind::SlashAssign || k == TokKind::PercentAssign ||
            k == TokKind::AmpAssign || k == TokKind::PipeAssign || k == TokKind::CaretAssign ||
            k == TokKind::LShiftAssign || k == TokKind::RShiftAssign || k == TokKind::URShiftAssign) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary;
            e->line = peek().line;
            e->op = std::string(advance().text);
            e->lhs = std::move(lhs);
            e->rhs = parse_assign();
            return e;
        }
        return lhs;
    }

    ExprPtr parse_ternary() {
        ExprPtr cond = parse_or();
        if (match(TokKind::Question)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Ternary;
            e->line = cond->line;
            e->lhs = std::move(cond);
            e->rhs = parse_expr();
            expect(TokKind::Colon);
            e->third = parse_assign();
            return e;
        }
        return cond;
    }

    ExprPtr parse_or() {
        ExprPtr lhs = parse_and();
        while (check(TokKind::PipePipe)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_and();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_and() {
        ExprPtr lhs = parse_bitor();
        while (check(TokKind::AmpAmp)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_bitor();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_bitor() {
        ExprPtr lhs = parse_bitxor();
        while (check(TokKind::Pipe)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_bitxor();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_bitxor() {
        ExprPtr lhs = parse_bitand();
        while (check(TokKind::Caret)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_bitand();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_bitand() {
        ExprPtr lhs = parse_equality();
        while (check(TokKind::Amp)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_equality();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_equality() {
        ExprPtr lhs = parse_relational();
        while (check(TokKind::Eq) || check(TokKind::Neq)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_relational();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_relational() {
        ExprPtr lhs = parse_shift();
        while (check(TokKind::Lt) || check(TokKind::Le) || check(TokKind::Gt) ||
               check(TokKind::Ge) || check(TokKind::KwInstanceof)) {
            if (match(TokKind::KwInstanceof)) {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::InstanceOf; e->line = lhs->line;
                e->lhs = std::move(lhs);
                match(TokKind::KwFinal); // Java 16+ `x instanceof final Foo f`
                e->type_ref = parse_type();
                if (check(TokKind::Ident)) e->pattern_var = parse_ident();
                lhs = std::move(e);
            } else {
                auto e = std::make_unique<Expr>();
                e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
                e->lhs = std::move(lhs); e->rhs = parse_shift();
                lhs = std::move(e);
            }
        }
        return lhs;
    }

    ExprPtr parse_shift() {
        ExprPtr lhs = parse_additive();
        while (check(TokKind::LShift) || check(TokKind::RShift) || check(TokKind::URShift)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_additive();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_additive() {
        ExprPtr lhs = parse_multiplicative();
        while (check(TokKind::Plus) || check(TokKind::Minus)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_multiplicative();
            lhs = std::move(e);
        }
        return lhs;
    }

    ExprPtr parse_multiplicative() {
        ExprPtr lhs = parse_unary();
        while (check(TokKind::Star) || check(TokKind::Slash) || check(TokKind::Percent)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Binary; e->line = peek().line; e->op = std::string(advance().text);
            e->lhs = std::move(lhs); e->rhs = parse_unary();
            lhs = std::move(e);
        }
        return lhs;
    }

    bool looks_like_cast() {
        size_t save = pos_;
        int save_gt = pending_gt_;
        auto restore = [&]() { pos_ = save; pending_gt_ = save_gt; };

        if (!match(TokKind::LParen)) { restore(); return false; }
        while (check(TokKind::At)) {
            advance();
            if (!check(TokKind::Ident)) { restore(); return false; }
            advance();
            if (check(TokKind::LParen)) {
                int d = 1; advance();
                while (!at_end() && d > 0) {
                    if (check(TokKind::LParen)) ++d;
                    else if (check(TokKind::RParen)) --d;
                    advance();
                }
            }
        }

        if (is_primitive_tok(peek().kind) && peek().kind != TokKind::KwVoid) {
            advance();
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) { advance(); advance(); }
            bool ok = match(TokKind::RParen);
            restore();
            return ok;
        }

        if (!check(TokKind::Ident)) { restore(); return false; }
        advance();
        auto skip_gen = [&]() -> bool {
            if (!check(TokKind::Lt)) return true;
            int d = 1; advance();
            while (!at_end() && d > 0) {
                TokKind k = peek().kind;
                if (k == TokKind::Lt) { ++d; advance(); }
                else if (k == TokKind::Gt) { --d; advance(); }
                else if (k == TokKind::RShift) { d -= 2; advance(); }
                else if (k == TokKind::URShift) { d -= 3; advance(); }
                else if (k == TokKind::Ident || k == TokKind::Dot || k == TokKind::Comma ||
                         k == TokKind::Question || k == TokKind::KwExtends || k == TokKind::KwSuper ||
                         k == TokKind::LBracket || k == TokKind::RBracket || k == TokKind::Amp ||
                         is_primitive_tok(k)) advance();
                else return false;
            }
            return d <= 0;
        };
        if (!skip_gen()) { restore(); return false; }
        while (check(TokKind::Dot) && check(TokKind::Ident, 1)) {
            advance(); advance();
            if (!skip_gen()) { restore(); return false; }
        }
        while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) { advance(); advance(); }
        // Optional intersection cast bounds `(A & B & C)`
        while (match(TokKind::Amp)) {
            if (!check(TokKind::Ident)) { restore(); return false; }
            advance();
            if (!skip_gen()) { restore(); return false; }
            while (check(TokKind::Dot) && check(TokKind::Ident, 1)) {
                advance(); advance();
                if (!skip_gen()) { restore(); return false; }
            }
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) { advance(); advance(); }
        }
        if (!match(TokKind::RParen)) { restore(); return false; }

        // After `(Type)`, next token must be able to start a unary/primary/lambda expression (NOT binary op like `+`, `-`, `*`, `;`, `)`)
        TokKind next = peek().kind;
        bool ok = (next == TokKind::Ident || next == TokKind::LParen || next == TokKind::KwNew ||
                   next == TokKind::KwThis || next == TokKind::KwSuper || next == TokKind::KwNull ||
                   next == TokKind::KwTrue || next == TokKind::KwFalse || next == TokKind::Bang ||
                   next == TokKind::Tilde || next == TokKind::IntLit || next == TokKind::LongLit ||
                   next == TokKind::FloatLit || next == TokKind::DoubleLit || next == TokKind::CharLit ||
                   next == TokKind::StringLit || next == TokKind::PlusPlus || next == TokKind::MinusMinus ||
                   next == TokKind::KwSwitch);
        restore();
        return ok;
    }

    ExprPtr parse_unary() {
        int ln = peek().line;
        if (check(TokKind::Plus) || check(TokKind::Minus) || check(TokKind::Bang) || check(TokKind::Tilde)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Unary; e->line = ln;
            e->op = std::string(advance().text);
            e->lhs = parse_unary();
            return e;
        }
        if (check(TokKind::PlusPlus) || check(TokKind::MinusMinus)) {
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Unary; e->line = ln;
            e->op = std::string(advance().text) + "pre";
            e->lhs = parse_unary();
            return e;
        }
        if (check(TokKind::LParen) && looks_like_cast()) {
            advance(); // (
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Cast; e->line = ln;
            e->type_ref = parse_type();
            while (match(TokKind::Amp)) parse_type(); // intersection cast
            expect(TokKind::RParen);
            e->lhs = is_lambda_start() ? parse_lambda() : parse_unary();
            return e;
        }
        return parse_postfix();
    }

    ExprPtr parse_postfix() {
        ExprPtr e = parse_primary();
        while (true) {
            if (match(TokKind::Dot)) {
                int ln = peek().line;
                // Explicit generic method call `obj.<T>foo()`
                if (check(TokKind::Lt)) {
                    std::vector<TypeRef> dummy;
                    parse_type_args(dummy);
                }
                if (match(TokKind::KwClass)) {
                    auto cl = std::make_unique<Expr>();
                    cl->kind = Expr::ClassLit; cl->line = ln;
                    cl->type_ref = expr_to_typeref(*e);
                    e = std::move(cl);
                } else if (match(TokKind::KwThis)) {
                    auto th = std::make_unique<Expr>();
                    th->kind = Expr::This; th->line = ln;
                    th->name = expr_to_name(*e); // qualified Outer.this
                    e = std::move(th);
                } else if (match(TokKind::KwSuper)) {
                    auto sp = std::make_unique<Expr>();
                    sp->kind = Expr::Super; sp->line = ln;
                    sp->name = expr_to_name(*e);
                    e = std::move(sp);
                } else if (match(TokKind::KwNew)) {
                    // Qualified inner class `outer.new Inner(...)`
                    auto ne = parse_new_expr(ln);
                    ne->third = std::move(e);
                    e = std::move(ne);
                } else {
                    std::string mname = parse_ident();
                    if (match(TokKind::LParen)) {
                        auto call = std::make_unique<Expr>();
                        call->kind = Expr::MethodCall; call->line = ln;
                        call->lhs = std::move(e);
                        call->name = std::move(mname);
                        parse_call_args(call->args);
                        e = std::move(call);
                    } else {
                        auto fa = std::make_unique<Expr>();
                        fa->kind = Expr::FieldAccess; fa->line = ln;
                        fa->lhs = std::move(e);
                        fa->name = std::move(mname);
                        e = std::move(fa);
                    }
                }
            } else if (check(TokKind::LBracket) && check(TokKind::RBracket, 1) &&
                       (e->kind == Expr::Ident || e->kind == Expr::FieldAccess)) {
                // Check `pkg.Foo[].class` or `pkg.Foo[]::new`
                size_t save = pos_;
                int dims = 0;
                while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                    advance(); advance(); ++dims;
                }
                if (check(TokKind::Dot) && check(TokKind::KwClass, 1)) {
                    advance(); advance();
                    auto cl = std::make_unique<Expr>();
                    cl->kind = Expr::ClassLit; cl->line = e->line;
                    cl->type_ref.name = expr_to_name(*e);
                    cl->type_ref.array_dims = dims;
                    e = std::move(cl);
                    continue;
                }
                if (match(TokKind::ColonColon)) {
                    auto mr = std::make_unique<Expr>();
                    mr->kind = Expr::MethodRef; mr->line = e->line;
                    mr->type_ref.name = expr_to_name(*e);
                    mr->type_ref.array_dims = dims;
                    if (match(TokKind::KwNew)) mr->name = "new"; else mr->name = parse_ident();
                    e = std::move(mr);
                    continue;
                }
                pos_ = save;
                break;
            } else if (match(TokKind::LBracket)) {
                auto aa = std::make_unique<Expr>();
                aa->kind = Expr::ArrayAccess; aa->line = peek().line;
                aa->lhs = std::move(e);
                aa->rhs = parse_expr();
                expect(TokKind::RBracket);
                e = std::move(aa);
            } else if (check(TokKind::PlusPlus) || check(TokKind::MinusMinus)) {
                auto u = std::make_unique<Expr>();
                u->kind = Expr::Unary; u->line = peek().line;
                u->op = std::string(advance().text) + "post";
                u->lhs = std::move(e);
                e = std::move(u);
            } else if (check(TokKind::Lt) && (e->kind == Expr::Ident || e->kind == Expr::FieldAccess)) {
                // Check `Foo<Bar>::new` or `Foo<Bar>::method` or `pkg.Foo<Bar>[]::new`
                size_t save = pos_;
                int save_gt = pending_gt_;
                int d = 1; advance();
                bool ok = true;
                while (!at_end() && d > 0) {
                    TokKind k = peek().kind;
                    if (k == TokKind::Lt) { ++d; advance(); }
                    else if (k == TokKind::Gt) { --d; advance(); }
                    else if (k == TokKind::RShift) { d -= 2; advance(); }
                    else if (k == TokKind::URShift) { d -= 3; advance(); }
                    else if (k == TokKind::Ident || k == TokKind::Dot || k == TokKind::Comma ||
                             k == TokKind::Question || k == TokKind::KwExtends || k == TokKind::KwSuper ||
                             k == TokKind::LBracket || k == TokKind::RBracket || k == TokKind::Amp ||
                             k == TokKind::At || is_primitive_tok(k)) advance();
                    else { ok = false; break; }
                }
                if (ok && d == 0) {
                    int dims = 0;
                    while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                        advance(); advance(); ++dims;
                    }
                    if (match(TokKind::ColonColon)) {
                        auto mr = std::make_unique<Expr>();
                        mr->kind = Expr::MethodRef; mr->line = e->line;
                        if (dims > 0) {
                            mr->type_ref.name = expr_to_name(*e);
                            mr->type_ref.array_dims = dims;
                        } else {
                            mr->lhs = std::move(e);
                        }
                        if (check(TokKind::Lt)) { std::vector<TypeRef> dm; parse_type_args(dm); }
                        if (match(TokKind::KwNew)) mr->name = "new"; else mr->name = parse_ident();
                        e = std::move(mr);
                        continue;
                    }
                }
                pos_ = save; pending_gt_ = save_gt;
                break;
            } else if (match(TokKind::ColonColon)) {
                auto mr = std::make_unique<Expr>();
                mr->kind = Expr::MethodRef; mr->line = peek().line;
                mr->lhs = std::move(e);
                if (check(TokKind::Lt)) { std::vector<TypeRef> d; parse_type_args(d); }
                if (match(TokKind::KwNew)) mr->name = "new";
                else mr->name = parse_ident();
                e = std::move(mr);
            } else break;
        }
        return e;
    }

    static std::string expr_to_name(const Expr& e) {
        if (e.kind == Expr::Ident) return e.name;
        if (e.kind == Expr::FieldAccess && e.lhs) return expr_to_name(*e.lhs) + "." + e.name;
        return e.name;
    }

    static TypeRef expr_to_typeref(const Expr& e) {
        TypeRef tr;
        tr.name = expr_to_name(e);
        return tr;
    }

    void parse_call_args(std::vector<ExprPtr>& args) {
        if (!check(TokKind::RParen)) {
            do { args.push_back(parse_expr()); } while (match(TokKind::Comma));
        }
        expect(TokKind::RParen);
    }

    ExprPtr parse_new_expr(int ln) {
        if (check(TokKind::Lt)) { std::vector<TypeRef> d; parse_type_args(d); }
        TypeRef base;
        if (is_primitive_tok(peek().kind)) {
            base.name = std::string(advance().text);
        } else {
            base.name = parse_ident();
            if (check(TokKind::Lt)) parse_type_args(base.type_args);
            while (check(TokKind::Dot) && check(TokKind::Ident, 1)) {
                advance();
                base.name += '.';
                base.name += parse_ident();
                if (check(TokKind::Lt)) {
                    std::vector<TypeRef> na;
                    parse_type_args(na);
                    base.type_args = std::move(na);
                }
            }
        }

        // Array creation `new T[n][m]` or `new T[]{...}`
        if (check(TokKind::LBracket)) {
            auto na = std::make_unique<Expr>();
            na->kind = Expr::NewArray; na->line = ln;
            na->type_ref = std::move(base);
            while (match(TokKind::LBracket)) {
                na->type_ref.array_dims++;
                if (!check(TokKind::RBracket)) {
                    na->args.push_back(parse_expr());
                }
                expect(TokKind::RBracket);
            }
            if (check(TokKind::LBrace)) {
                na->rhs = parse_array_init();
            }
            return na;
        }

        auto no = std::make_unique<Expr>();
        no->kind = Expr::NewObj; no->line = ln;
        no->type_ref = std::move(base);
        expect(TokKind::LParen);
        parse_call_args(no->args);
        if (match(TokKind::LBrace)) {
            no->anon_class = std::make_unique<ClassDecl>();
            no->anon_class->kind = ClassDecl::Class;
            no->anon_class->line = ln;
            parse_class_body(*no->anon_class);
            expect(TokKind::RBrace);
        }
        return no;
    }

    ExprPtr parse_primary() {
        int ln = peek().line;
        const Token& t = peek();

        if (t.kind == TokKind::IntLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::IntLit; e->line = ln;
            e->int_val = parse_java_int(t.text);
            return e;
        }
        if (t.kind == TokKind::LongLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::LongLit; e->line = ln;
            e->int_val = parse_java_int(t.text);
            return e;
        }
        if (t.kind == TokKind::FloatLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::FloatLit; e->line = ln;
            e->float_val = parse_java_float(t.text);
            return e;
        }
        if (t.kind == TokKind::DoubleLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::DoubleLit; e->line = ln;
            e->float_val = parse_java_float(t.text);
            return e;
        }
        if (t.kind == TokKind::CharLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::CharLit; e->line = ln;
            e->int_val = parse_java_char(t.text);
            return e;
        }
        if (t.kind == TokKind::StringLit) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::StringLit; e->line = ln;
            e->str_val = unescape_java_string(t.text);
            return e;
        }
        if (t.kind == TokKind::KwTrue || t.kind == TokKind::KwFalse) {
            bool bv = (t.kind == TokKind::KwTrue);
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::BoolLit; e->line = ln; e->bool_val = bv;
            return e;
        }
        if (t.kind == TokKind::KwNull) {
            advance();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::NullLit; e->line = ln;
            return e;
        }
        if (t.kind == TokKind::KwThis) {
            advance();
            if (match(TokKind::LParen)) {
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = ln;
                call->name = "this";
                parse_call_args(call->args);
                return call;
            }
            auto e = std::make_unique<Expr>();
            e->kind = Expr::This; e->line = ln;
            return e;
        }
        if (t.kind == TokKind::KwSuper) {
            advance();
            if (match(TokKind::LParen)) {
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = ln;
                call->name = "super";
                parse_call_args(call->args);
                return call;
            }
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Super; e->line = ln;
            return e;
        }
        if (match(TokKind::KwNew)) {
            return parse_new_expr(ln);
        }
        if (match(TokKind::KwSwitch)) {
            auto sw = std::make_unique<Expr>();
            sw->kind = Expr::SwitchExpr; sw->line = ln; sw->col = t.col;
            expect(TokKind::LParen);
            sw->lhs = parse_expr();
            expect(TokKind::RParen);
            parse_switch_groups(sw->switch_groups, true);
            return sw;
        }
        if (match(TokKind::LParen)) {
            ExprPtr inner = parse_expr();
            expect(TokKind::RParen);
            return inner;
        }
        // Primitive class literal `int.class`, `void.class`, `byte[].class`, or `int[]::new` / `int[]::clone`
        if (is_primitive_tok(t.kind)) {
            TypeRef tr;
            tr.name = std::string(advance().text);
            while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                advance(); advance(); tr.array_dims++;
            }
            if (tr.array_dims > 0 && match(TokKind::ColonColon)) {
                auto mr = std::make_unique<Expr>();
                mr->kind = Expr::MethodRef; mr->line = ln;
                mr->type_ref = std::move(tr);
                if (match(TokKind::KwNew)) mr->name = "new"; else mr->name = parse_ident();
                return mr;
            }
            expect(TokKind::Dot);
            expect(TokKind::KwClass);
            auto cl = std::make_unique<Expr>();
            cl->kind = Expr::ClassLit; cl->line = ln;
            cl->type_ref = std::move(tr);
            return cl;
        }
        // Identifier, possibly `Foo[].class` or `foo(...)`
        if (t.kind == TokKind::Ident) {
            std::string id = parse_ident();
            if (match(TokKind::LParen)) {
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = ln;
                call->name = std::move(id);
                parse_call_args(call->args);
                return call;
            }
            // Check `Foo[].class` or `Foo[]::new`
            if (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                size_t save = pos_;
                int dims = 0;
                while (check(TokKind::LBracket) && check(TokKind::RBracket, 1)) {
                    advance(); advance(); ++dims;
                }
                if (check(TokKind::Dot) && check(TokKind::KwClass, 1)) {
                    advance(); advance();
                    auto cl = std::make_unique<Expr>();
                    cl->kind = Expr::ClassLit; cl->line = ln;
                    cl->type_ref.name = std::move(id);
                    cl->type_ref.array_dims = dims;
                    return cl;
                }
                if (check(TokKind::ColonColon)) {
                    advance();
                    auto mr = std::make_unique<Expr>();
                    mr->kind = Expr::MethodRef; mr->line = ln;
                    mr->type_ref.name = std::move(id);
                    mr->type_ref.array_dims = dims;
                    if (match(TokKind::KwNew)) mr->name = "new"; else mr->name = parse_ident();
                    return mr;
                }
                pos_ = save;
            }
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Ident; e->line = ln; e->name = std::move(id);
            return e;
        }

        error_at(t, "unexpected token in expression: '" + (t.kind == TokKind::Eof ? std::string("<eof>") : std::string(t.text)) + "'");
        advance();
        auto err = std::make_unique<Expr>();
        err->kind = Expr::NullLit; err->line = ln;
        return err;
    }
};

} // namespace

std::unique_ptr<CompilationUnit> parse_java(
    const std::string& filename,
    const std::string& source,
    Diagnostics& diag) {
    auto toks = lex_java(source);
    JavaParser p(filename, toks, diag);
    return p.parse_unit();
}

} // namespace mcj
