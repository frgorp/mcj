#include "java/sema.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

namespace mcj {

std::vector<std::string> parse_method_param_descs(std::string_view d) {
    std::vector<std::string> out;
    size_t i = 0;
    if (i < d.size() && d[i] == '(') ++i;
    while (i < d.size() && d[i] != ')') {
        size_t start = i;
        while (i < d.size() && d[i] == '[') ++i;
        if (i < d.size() && d[i] == 'L') {
            size_t semi = d.find(';', i);
            if (semi == std::string_view::npos) break;
            i = semi + 1;
        } else if (i < d.size()) {
            ++i;
        }
        out.emplace_back(d.substr(start, i - start));
    }
    return out;
}

std::string parse_method_return_desc(std::string_view d) {
    size_t p = d.find(')');
    if (p == std::string_view::npos) return "V";
    return std::string(d.substr(p + 1));
}

bool is_primitive_desc(std::string_view d) {
    return d.size() == 1 && (d[0] == 'Z' || d[0] == 'B' || d[0] == 'C' || d[0] == 'S' ||
                             d[0] == 'I' || d[0] == 'J' || d[0] == 'F' || d[0] == 'D' || d[0] == 'V');
}

bool is_wide_desc(std::string_view d) {
    return d == "J" || d == "D";
}

bool is_ref_desc(std::string_view d) {
    return !d.empty() && (d[0] == 'L' || d[0] == '[');
}

std::string box_type_internal(std::string_view p) {
    if (p == "Z") return "java/lang/Boolean";
    if (p == "B") return "java/lang/Byte";
    if (p == "C") return "java/lang/Character";
    if (p == "S") return "java/lang/Short";
    if (p == "I") return "java/lang/Integer";
    if (p == "J") return "java/lang/Long";
    if (p == "F") return "java/lang/Float";
    if (p == "D") return "java/lang/Double";
    return "";
}

std::string unbox_prim_desc(std::string_view b) {
    if (b == "java/lang/Boolean") return "Z";
    if (b == "java/lang/Byte") return "B";
    if (b == "java/lang/Character") return "C";
    if (b == "java/lang/Short") return "S";
    if (b == "java/lang/Integer") return "I";
    if (b == "java/lang/Long") return "J";
    if (b == "java/lang/Float") return "F";
    if (b == "java/lang/Double") return "D";
    return "";
}

namespace {

bool is_numeric_prim(std::string_view d) {
    return d == "B" || d == "C" || d == "S" || d == "I" || d == "J" || d == "F" || d == "D";
}

int prim_rank(std::string_view d) {
    if (d == "B") return 1;
    if (d == "S") return 2;
    if (d == "C") return 2;
    if (d == "I") return 3;
    if (d == "J") return 4;
    if (d == "F") return 5;
    if (d == "D") return 6;
    return 0;
}

bool can_widen_prim(std::string_view from, std::string_view to) {
    if (from == to) return true;
    if (from == "B") return to == "S" || to == "I" || to == "J" || to == "F" || to == "D";
    if (from == "S") return to == "I" || to == "J" || to == "F" || to == "D";
    if (from == "C") return to == "I" || to == "J" || to == "F" || to == "D";
    if (from == "I") return to == "J" || to == "F" || to == "D";
    if (from == "J") return to == "F" || to == "D";
    if (from == "F") return to == "D";
    return false;
}

std::string binary_promote(std::string_view a, std::string_view b) {
    if (a == "D" || b == "D") return "D";
    if (a == "F" || b == "F") return "F";
    if (a == "J" || b == "J") return "J";
    return "I";
}

struct LocalVar {
    std::string name;
    std::string desc;
    int depth = 0; // enclosing class depth (for capture detection)
};

class Sema {
public:
    Sema(Classpath& cp,
         std::vector<std::unique_ptr<ClassDecl>>& extra,
         std::vector<std::pair<std::string, ClassDecl*>>& all_classes,
         Diagnostics& diag)
        : cp_(cp), extra_(extra), all_classes_(all_classes), diag_(diag) {}

    void run(std::vector<std::unique_ptr<CompilationUnit>>& units) {
        // Pass 1: Assign internal names & register skeleton classes
        for (auto& cu : units) {
            std::string pkg_prefix = cu->package_name.empty() ? "" : (dot_to_slash(cu->package_name) + "/");
            for (auto& cls : cu->types) {
                register_skeleton(*cu, cls.get(), pkg_prefix + cls->name, "");
            }
        }

        // Pass 2: Resolve headers, fields, method signatures & publish ClassSummary to Classpath
        for (auto& cu : units) {
            cur_cu_ = cu.get();
            for (auto& cls : cu->types) {
                resolve_class_signatures(cls.get());
            }
        }

        // Pass 3: Analyze method bodies, field initializers, lower anonymous/local classes & lambdas
        for (auto& cu : units) {
            cur_cu_ = cu.get();
            for (auto& cls : cu->types) {
                analyze_class_body(cls.get());
            }
        }
    }

private:
    Classpath& cp_;
    std::vector<std::unique_ptr<ClassDecl>>& extra_;
    std::vector<std::pair<std::string, ClassDecl*>>& all_classes_;
    Diagnostics& diag_;

    CompilationUnit* cur_cu_ = nullptr;
    std::vector<ClassDecl*> class_stack_;
    std::vector<std::string> method_tparams_;
    std::vector<std::vector<LocalVar>> scopes_;
    std::unordered_map<std::string, int> anon_counters_;
    bool in_static_context_ = false;
    std::string cur_return_desc_ = "V";

    // Track captured locals per active anonymous/local class
    struct CaptureCtx {
        int scope_base_depth = 0; // class_stack_.size() of the inner class
        std::vector<std::pair<std::string, std::string>> captured;
        bool captures_this = false;
    };
    std::vector<CaptureCtx> capture_stack_;

    ClassDecl* cur_class() const { return class_stack_.empty() ? nullptr : class_stack_.back(); }

    void register_skeleton(CompilationUnit& cu, ClassDecl* cls, const std::string& internal_name, const std::string& outer_internal) {
        cls->internal_name = internal_name;
        if (!outer_internal.empty() && !(cls->access_flags & ACC_STATIC) &&
            cls->kind == ClassDecl::Class) {
            cls->outer_internal = outer_internal;
            cls->captures_outer_this = true;
        }
        all_classes_.push_back({cu.filename, cls});

        ClassSummary skel;
        skel.access_flags = cls->access_flags;
        skel.name = internal_name;
        skel.super_name = (cls->kind == ClassDecl::Enum) ? "java/lang/Enum" : "java/lang/Object";
        cp_.register_class(std::move(skel));

        // Expand records into fields + constructor + accessors
        if (cls->kind == ClassDecl::Record && !cls->record_components.empty()) {
            for (const auto& rc : cls->record_components) {
                FieldDecl fd;
                fd.access_flags = ACC_PRIVATE | ACC_FINAL;
                fd.type = rc.type;
                VarDeclarator vd; vd.name = rc.name;
                fd.vars.push_back(std::move(vd));
                cls->fields.push_back(std::move(fd));

                MethodDecl acc;
                acc.access_flags = ACC_PUBLIC;
                acc.return_type = rc.type;
                acc.name = rc.name;
                acc.body = std::make_unique<Stmt>();
                acc.body->kind = Stmt::Block;
                auto ret = std::make_unique<Stmt>();
                ret->kind = Stmt::Return;
                auto fa = std::make_unique<Expr>();
                fa->kind = Expr::FieldAccess;
                fa->lhs = std::make_unique<Expr>();
                fa->lhs->kind = Expr::This;
                fa->name = rc.name;
                ret->expr = std::move(fa);
                acc.body->stmts.push_back(std::move(ret));
                cls->methods.push_back(std::move(acc));
            }
            bool has_ctor = false;
            for (const auto& m : cls->methods) if (m.is_constructor) has_ctor = true;
            if (!has_ctor) {
                MethodDecl ctor;
                ctor.access_flags = ACC_PUBLIC;
                ctor.is_constructor = true;
                ctor.name = "<init>";
                ctor.return_type.name = "void";
                ctor.params = cls->record_components;
                ctor.body = std::make_unique<Stmt>();
                ctor.body->kind = Stmt::Block;
                for (const auto& rc : cls->record_components) {
                    auto es = std::make_unique<Stmt>();
                    es->kind = Stmt::ExprStmt;
                    auto asgn = std::make_unique<Expr>();
                    asgn->kind = Expr::Binary; asgn->op = "=";
                    asgn->lhs = std::make_unique<Expr>();
                    asgn->lhs->kind = Expr::FieldAccess;
                    asgn->lhs->lhs = std::make_unique<Expr>();
                    asgn->lhs->lhs->kind = Expr::This;
                    asgn->lhs->name = rc.name;
                    asgn->rhs = std::make_unique<Expr>();
                    asgn->rhs->kind = Expr::Ident;
                    asgn->rhs->name = rc.name;
                    es->expr = std::move(asgn);
                    ctor.body->stmts.push_back(std::move(es));
                }
                cls->methods.push_back(std::move(ctor));
            }
        }

        // Register nested classes
        for (auto& nested : cls->nested_classes) {
            if (cls->kind == ClassDecl::Interface || cls->kind == ClassDecl::Annotation ||
                nested->kind == ClassDecl::Interface || nested->kind == ClassDecl::Enum ||
                nested->kind == ClassDecl::Annotation) {
                nested->access_flags |= ACC_STATIC;
            }
            register_skeleton(cu, nested.get(), internal_name + "$" + nested->name, internal_name);
        }
    }

    bool is_type_param(const std::string& name) const {
        for (const auto& tp : method_tparams_) if (tp == name) return true;
        for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
            for (const auto& tp : (*it)->type_params) if (tp == name) return true;
        }
        return false;
    }

    // Resolve a class/interface name (like "String", "Build.VERSION", "android.os.Build") to internal name ("java/lang/String", "android/os/Build$VERSION")
    std::string resolve_class_name(const std::string& raw_name) const {
        if (raw_name.empty()) return "java/lang/Object";
        if (raw_name == "var") return "java/lang/Object";
        if (is_type_param(raw_name)) return "java/lang/Object";

        // Split on '.'
        auto parts = split_string(raw_name, '.');

        // Helper: given a base internal class name and remaining nested parts[idx..], check if exists
        auto try_nested = [&](std::string base, size_t idx) -> std::string {
            if (!cp_.has_class(base)) return "";
            for (size_t i = idx; i < parts.size(); ++i) {
                std::string cand = base + "$" + parts[i];
                if (cp_.has_class(cand)) {
                    base = std::move(cand);
                } else {
                    // Check inherited nested class from superclass/interfaces
                    std::string found;
                    const ClassSummary* cs = cp_.find_class(base);
                    std::unordered_set<std::string> vis;
                    std::vector<std::string> q;
                    if (cs) {
                        if (!cs->super_name.empty()) q.push_back(cs->super_name);
                        for (const auto& inf : cs->interfaces) q.push_back(inf);
                    }
                    for (size_t qi = 0; qi < q.size(); ++qi) {
                        if (!vis.insert(q[qi]).second) continue;
                        std::string sc = q[qi] + "$" + parts[i];
                        if (cp_.has_class(sc)) { found = sc; break; }
                        if (const ClassSummary* scs = cp_.find_class(q[qi])) {
                            if (!scs->super_name.empty()) q.push_back(scs->super_name);
                            for (const auto& inf : scs->interfaces) q.push_back(inf);
                        }
                    }
                    if (!found.empty()) base = std::move(found);
                    else return "";
                }
            }
            return base;
        };

        // 1. Check current & enclosing classes and their nested classes / superclasses' nested classes
        for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
            const ClassDecl* c = *it;
            if (c->name == parts[0]) {
                if (auto r = try_nested(c->internal_name, 1); !r.empty()) return r;
            }
            if (auto r = try_nested(c->internal_name + "$" + parts[0], 1); !r.empty()) return r;
            // Inherited nested types
            if (const ClassSummary* cs = cp_.find_class(c->internal_name)) {
                std::unordered_set<std::string> vis;
                std::vector<std::string> q;
                if (!cs->super_name.empty()) q.push_back(cs->super_name);
                for (const auto& inf : cs->interfaces) q.push_back(inf);
                for (size_t qi = 0; qi < q.size(); ++qi) {
                    if (!vis.insert(q[qi]).second) continue;
                    if (auto r = try_nested(q[qi] + "$" + parts[0], 1); !r.empty()) return r;
                    if (const ClassSummary* scs = cp_.find_class(q[qi])) {
                        if (!scs->super_name.empty()) q.push_back(scs->super_name);
                        for (const auto& inf : scs->interfaces) q.push_back(inf);
                    }
                }
            }
        }

        // 2. Explicit single-type imports
        if (cur_cu_) {
            for (const auto& imp : cur_cu_->imports) {
                if (imp.is_wildcard) continue;
                auto dot = imp.path.rfind('.');
                std::string simple = (dot == std::string::npos) ? imp.path : imp.path.substr(dot + 1);
                if (simple == parts[0]) {
                    // Could be pkg.Outer or pkg.Outer.Inner
                    std::string imp_resolved = resolve_fqn(imp.path);
                    if (!imp_resolved.empty()) {
                        if (auto r = try_nested(imp_resolved, 1); !r.empty()) return r;
                    }
                }
            }
        }

        // 3. Same package
        if (cur_cu_) {
            std::string pkg_prefix = cur_cu_->package_name.empty() ? "" : (dot_to_slash(cur_cu_->package_name) + "/");
            if (auto r = try_nested(pkg_prefix + parts[0], 1); !r.empty()) return r;
        }

        // 4. java.lang.*
        if (auto r = try_nested("java/lang/" + parts[0], 1); !r.empty()) return r;

        // 5. Wildcard imports (including static wildcard imports of nested types)
        if (cur_cu_) {
            for (const auto& imp : cur_cu_->imports) {
                if (!imp.is_wildcard) continue;
                std::string base_slash = dot_to_slash(imp.path);
                if (auto r = try_nested(base_slash + "/" + parts[0], 1); !r.empty()) return r;
                if (auto r = try_nested(base_slash + "$" + parts[0], 1); !r.empty()) return r;
                // Static wildcard import of nested class inside an outer class
                std::string imp_cls = resolve_fqn(imp.path);
                if (!imp_cls.empty()) {
                    if (auto r = try_nested(imp_cls + "$" + parts[0], 1); !r.empty()) return r;
                }
            }
        }

        // 6. Fully qualified name (possibly with nested classes like android.os.Build.VERSION)
        if (auto r = resolve_fqn(raw_name); !r.empty()) return r;

        // Fallback: convert dots to slashes (best effort for missing optional stubs)
        return dot_to_slash(raw_name);
    }

    std::string resolve_fqn(const std::string& fqn) const {
        auto parts = split_string(fqn, '.');
        // Try splitting package vs class$inner at each boundary from right to left
        for (size_t cls_idx = parts.size(); cls_idx >= 1; --cls_idx) {
            std::string cand;
            for (size_t i = 0; i < parts.size(); ++i) {
                if (i > 0) cand.push_back(i < cls_idx ? '/' : '$');
                cand += parts[i];
            }
            if (cp_.has_class(cand)) return cand;
            if (cls_idx == 1) break;
        }
        return "";
    }

    std::string resolve_type_desc(TypeRef& tr, int extra_dims = 0) const {
        int dims = tr.array_dims + extra_dims;
        std::string base;
        if (tr.name == "void") base = "V";
        else if (tr.name == "boolean") base = "Z";
        else if (tr.name == "byte") base = "B";
        else if (tr.name == "char") base = "C";
        else if (tr.name == "short") base = "S";
        else if (tr.name == "int") base = "I";
        else if (tr.name == "long") base = "J";
        else if (tr.name == "float") base = "F";
        else if (tr.name == "double") base = "D";
        else {
            std::string iname = resolve_class_name(tr.name);
            base = "L" + iname + ";";
        }
        std::string res(dims, '[');
        res += base;
        tr.resolved_desc = res;
        return res;
    }

    bool eval_const_expr(const Expr* e, ConstValue& out) const {
        if (!e) return false;
        switch (e->kind) {
            case Expr::IntLit:
            case Expr::CharLit:
                out.kind = ConstValue::INT; out.i = e->int_val; return true;
            case Expr::LongLit:
                out.kind = ConstValue::LONG; out.i = e->int_val; return true;
            case Expr::FloatLit:
                out.kind = ConstValue::FLOAT; out.d = e->float_val; return true;
            case Expr::DoubleLit:
                out.kind = ConstValue::DOUBLE; out.d = e->float_val; return true;
            case Expr::BoolLit:
                out.kind = ConstValue::INT; out.i = e->bool_val ? 1 : 0; return true;
            case Expr::StringLit:
                out.kind = ConstValue::STRING; out.s = e->str_val; return true;
            case Expr::Unary: {
                ConstValue sub;
                if (!eval_const_expr(e->lhs.get(), sub)) return false;
                if (e->op == "-") {
                    out = sub;
                    if (sub.kind == ConstValue::INT || sub.kind == ConstValue::LONG) out.i = -sub.i;
                    else if (sub.kind == ConstValue::FLOAT || sub.kind == ConstValue::DOUBLE) out.d = -sub.d;
                    return true;
                }
                if (e->op == "+") { out = sub; return true; }
                if (e->op == "~" && (sub.kind == ConstValue::INT || sub.kind == ConstValue::LONG)) {
                    out = sub; out.i = ~sub.i; return true;
                }
                if (e->op == "!" && sub.kind == ConstValue::INT) {
                    out.kind = ConstValue::INT; out.i = sub.i ? 0 : 1; return true;
                }
                return false;
            }
            case Expr::Cast: {
                ConstValue sub;
                if (!eval_const_expr(e->lhs.get(), sub)) return false;
                if (e->type_ref.name == "byte") { out.kind = ConstValue::INT; out.i = static_cast<int8_t>(sub.i); return true; }
                if (e->type_ref.name == "short") { out.kind = ConstValue::INT; out.i = static_cast<int16_t>(sub.i); return true; }
                if (e->type_ref.name == "char") { out.kind = ConstValue::INT; out.i = static_cast<uint16_t>(sub.i); return true; }
                if (e->type_ref.name == "int") { out.kind = ConstValue::INT; out.i = static_cast<int32_t>(sub.i); return true; }
                if (e->type_ref.name == "long") { out.kind = ConstValue::LONG; out.i = sub.i; return true; }
                if (e->type_ref.name == "float") { out.kind = ConstValue::FLOAT; out.d = (sub.kind == ConstValue::FLOAT || sub.kind == ConstValue::DOUBLE) ? sub.d : double(sub.i); return true; }
                if (e->type_ref.name == "double") { out.kind = ConstValue::DOUBLE; out.d = (sub.kind == ConstValue::FLOAT || sub.kind == ConstValue::DOUBLE) ? sub.d : double(sub.i); return true; }
                return false;
            }
            case Expr::Binary: {
                ConstValue a, b;
                if (!eval_const_expr(e->lhs.get(), a) || !eval_const_expr(e->rhs.get(), b)) return false;
                if (e->op == "+" && (a.kind == ConstValue::STRING || b.kind == ConstValue::STRING)) {
                    auto to_s = [](const ConstValue& v) -> std::string {
                        if (v.kind == ConstValue::STRING) return v.s;
                        if (v.kind == ConstValue::INT || v.kind == ConstValue::LONG) return std::to_string(v.i);
                        return std::to_string(v.d);
                    };
                    out.kind = ConstValue::STRING; out.s = to_s(a) + to_s(b); return true;
                }
                if ((a.kind == ConstValue::INT || a.kind == ConstValue::LONG) &&
                    (b.kind == ConstValue::INT || b.kind == ConstValue::LONG)) {
                    bool is_long = (a.kind == ConstValue::LONG || b.kind == ConstValue::LONG);
                    out.kind = is_long ? ConstValue::LONG : ConstValue::INT;
                    int64_t x = a.i, y = b.i;
                    if (e->op == "+") out.i = x + y;
                    else if (e->op == "-") out.i = x - y;
                    else if (e->op == "*") out.i = x * y;
                    else if (e->op == "/" && y != 0) out.i = x / y;
                    else if (e->op == "%" && y != 0) out.i = x % y;
                    else if (e->op == "|") out.i = x | y;
                    else if (e->op == "&") out.i = x & y;
                    else if (e->op == "^") out.i = x ^ y;
                    else if (e->op == "<<") out.i = is_long ? (x << (y & 63)) : int32_t(uint32_t(x) << (y & 31));
                    else if (e->op == ">>") out.i = is_long ? (x >> (y & 63)) : (int32_t(x) >> (y & 31));
                    else if (e->op == ">>>") out.i = is_long ? int64_t(uint64_t(x) >> (y & 63)) : int32_t(uint32_t(x) >> (y & 31));
                    else return false;
                    if (!is_long) out.i = static_cast<int32_t>(out.i);
                    return true;
                }
                return false;
            }
            case Expr::Ident: {
                // Look up static final constant in current/enclosing classes or static imports
                for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
                    auto hit = cp_.find_field((*it)->internal_name, e->name);
                    if (hit.field && hit.field->const_value.kind != ConstValue::NONE) {
                        out = hit.field->const_value;
                        return true;
                    }
                }
                if (cur_cu_) {
                    for (const auto& imp : cur_cu_->imports) {
                        if (!imp.is_static) continue;
                        if (imp.is_wildcard) {
                            std::string cls = resolve_fqn(imp.path);
                            if (!cls.empty()) {
                                auto hit = cp_.find_field(cls, e->name);
                                if (hit.field && hit.field->const_value.kind != ConstValue::NONE) {
                                    out = hit.field->const_value;
                                    return true;
                                }
                            }
                        } else {
                            auto dot = imp.path.rfind('.');
                            if (dot != std::string::npos && imp.path.substr(dot + 1) == e->name) {
                                std::string cls = resolve_fqn(imp.path.substr(0, dot));
                                if (!cls.empty()) {
                                    auto hit = cp_.find_field(cls, e->name);
                                    if (hit.field && hit.field->const_value.kind != ConstValue::NONE) {
                                        out = hit.field->const_value;
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                }
                return false;
            }
            case Expr::FieldAccess: {
                if (e->lhs) {
                    std::string qn;
                    const Expr* cur = e->lhs.get();
                    std::vector<std::string> segs;
                    while (cur) {
                        if (cur->kind == Expr::Ident) { segs.push_back(cur->name); break; }
                        if (cur->kind == Expr::FieldAccess) { segs.push_back(cur->name); cur = cur->lhs.get(); }
                        else { segs.clear(); break; }
                    }
                    if (!segs.empty()) {
                        std::reverse(segs.begin(), segs.end());
                        for (size_t i = 0; i < segs.size(); ++i) {
                            if (i) qn += '.';
                            qn += segs[i];
                        }
                        std::string cls = resolve_class_name(qn);
                        auto hit = cp_.find_field(cls, e->name);
                        if (hit.field && hit.field->const_value.kind != ConstValue::NONE) {
                            out = hit.field->const_value;
                            return true;
                        }
                    }
                }
                return false;
            }
            default: return false;
        }
    }

    void resolve_class_signatures(ClassDecl* cls) {
        class_stack_.push_back(cls);

        if (cls->kind == ClassDecl::Enum) {
            cls->super_internal = "java/lang/Enum";
        } else if (cls->kind == ClassDecl::Interface || cls->kind == ClassDecl::Annotation) {
            cls->super_internal = "java/lang/Object";
            if (cls->kind == ClassDecl::Annotation) {
                cls->iface_internals.push_back("java/lang/annotation/Annotation");
            }
        } else if (!cls->extends_type.name.empty()) {
            cls->super_internal = resolve_class_name(cls->extends_type.name);
        } else {
            cls->super_internal = "java/lang/Object";
        }

        for (auto& it : cls->implements_types) {
            cls->iface_internals.push_back(resolve_class_name(it.name));
        }

        // Default constructor if class/enum has none
        if (cls->kind == ClassDecl::Class || cls->kind == ClassDecl::Enum) {
            bool has_ctor = false;
            for (const auto& m : cls->methods) if (m.is_constructor) has_ctor = true;
            if (!has_ctor) {
                MethodDecl def;
                def.access_flags = (cls->kind == ClassDecl::Enum) ? ACC_PRIVATE : (cls->access_flags & ACC_PUBLIC ? ACC_PUBLIC : 0);
                def.is_constructor = true;
                def.name = "<init>";
                def.return_type.name = "void";
                def.body = std::make_unique<Stmt>();
                def.body->kind = Stmt::Block;
                def.line = cls->line;
                cls->methods.push_back(std::move(def));
            }
        }

        // Build ClassSummary
        ClassSummary cs;
        cs.access_flags = cls->access_flags;
        cs.name = cls->internal_name;
        cs.super_name = cls->super_internal;
        cs.interfaces = cls->iface_internals;

        // Enum constants as fields + values() / valueOf(String)
        if (cls->kind == ClassDecl::Enum) {
            std::string self_desc = "L" + cls->internal_name + ";";
            for (const auto& ec : cls->enum_constants) {
                cs.fields.push_back({ACC_PUBLIC | ACC_STATIC | ACC_FINAL | ACC_ENUM, ec.name, self_desc, {}});
            }
            cs.fields.push_back({ACC_PRIVATE | ACC_STATIC | ACC_FINAL | ACC_SYNTHETIC, "$VALUES", "[" + self_desc, {}});
            cs.methods.push_back({ACC_PUBLIC | ACC_STATIC, "values", "()[" + self_desc});
            cs.methods.push_back({ACC_PUBLIC | ACC_STATIC, "valueOf", "(Ljava/lang/String;)" + self_desc});
        }

        // Outer this$0 field for non-static inner classes
        if (cls->captures_outer_this && !cls->outer_internal.empty()) {
            cs.fields.push_back({ACC_FINAL | ACC_SYNTHETIC, "this$0", "L" + cls->outer_internal + ";", {}});
        }

        // Fields
        for (auto& fd : cls->fields) {
            resolve_type_desc(fd.type);
            for (auto& vd : fd.vars) {
                TypeRef tmp = fd.type;
                std::string fdesc = resolve_type_desc(tmp, vd.extra_array_dims);
                FieldSummary fs;
                fs.access_flags = fd.access_flags;
                fs.name = vd.name;
                fs.descriptor = fdesc;
                if ((fd.access_flags & ACC_STATIC) && (fd.access_flags & ACC_FINAL) && vd.init) {
                    if (is_primitive_desc(fdesc) || fdesc == "Ljava/lang/String;") {
                        eval_const_expr(vd.init.get(), fs.const_value);
                    }
                }
                cs.fields.push_back(std::move(fs));
            }
        }

        // Methods
        for (auto& md : cls->methods) {
            method_tparams_ = md.type_params;
            std::string desc = "(";
            if (md.is_constructor) {
                if (cls->kind == ClassDecl::Enum) {
                    desc += "Ljava/lang/String;I";
                } else if (cls->captures_outer_this && !cls->outer_internal.empty()) {
                    desc += "L" + cls->outer_internal + ";";
                }
            }
            for (auto& p : md.params) {
                desc += resolve_type_desc(p.type);
            }
            desc += ")";
            desc += resolve_type_desc(md.return_type);
            md.resolved_desc = desc;
            cs.methods.push_back({md.access_flags, md.name, desc});
            method_tparams_.clear();
        }

        for (auto& nested : cls->nested_classes) {
            cs.inner_classes.push_back(nested->internal_name);
        }

        cp_.register_class(std::move(cs));

        for (auto& nested : cls->nested_classes) {
            resolve_class_signatures(nested.get());
        }

        class_stack_.pop_back();
    }

    // Scope management
    void push_scope() { scopes_.emplace_back(); }
    void pop_scope() { if (!scopes_.empty()) scopes_.pop_back(); }
    void add_local(const std::string& name, const std::string& desc) {
        if (!scopes_.empty()) {
            scopes_.back().push_back({name, desc, static_cast<int>(class_stack_.size())});
        }
    }

    const LocalVar* find_local(const std::string& name) {
        for (auto sit = scopes_.rbegin(); sit != scopes_.rend(); ++sit) {
            for (auto vit = sit->rbegin(); vit != sit->rend(); ++vit) {
                if (vit->name == name) {
                    // Record capture if crossing into an anonymous/local class boundary!
                    if (!capture_stack_.empty() && vit->depth < capture_stack_.back().scope_base_depth) {
                        for (auto& cap : capture_stack_) {
                            if (vit->depth < cap.scope_base_depth) {
                                bool already = false;
                                for (const auto& p : cap.captured) if (p.first == vit->name) already = true;
                                if (!already) cap.captured.push_back({vit->name, vit->desc});
                            }
                        }
                    }
                    return &(*vit);
                }
            }
        }
        return nullptr;
    }

    void analyze_class_body(ClassDecl* cls) {
        class_stack_.push_back(cls);

        // Enum constant args
        if (cls->kind == ClassDecl::Enum) {
            in_static_context_ = true;
            for (auto& ec : cls->enum_constants) {
                for (auto& arg : ec.args) analyze_expr(arg.get());
            }
        }

        // Field initializers
        for (auto& fd : cls->fields) {
            in_static_context_ = (fd.access_flags & ACC_STATIC) != 0;
            for (auto& vd : fd.vars) {
                if (vd.init) {
                    TypeRef tmp = fd.type;
                    std::string fdesc = resolve_type_desc(tmp, vd.extra_array_dims);
                    analyze_expr(vd.init.get(), fdesc);
                }
            }
        }

        // Init blocks
        for (auto& ib : cls->init_blocks) {
            in_static_context_ = ib.is_static;
            cur_return_desc_ = "V";
            push_scope();
            analyze_stmt(ib.body.get());
            pop_scope();
        }

        // Methods
        for (auto& md : cls->methods) {
            if (!md.body) continue;
            method_tparams_ = md.type_params;
            in_static_context_ = (md.access_flags & ACC_STATIC) != 0;
            cur_return_desc_ = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
            push_scope();
            for (const auto& p : md.params) {
                add_local(p.name, p.type.resolved_desc);
            }
            analyze_stmt(md.body.get());
            pop_scope();
            method_tparams_.clear();
        }

        // Nested classes
        for (auto& nested : cls->nested_classes) {
            analyze_class_body(nested.get());
        }

        class_stack_.pop_back();
    }

    void analyze_stmt(Stmt* s) {
        if (!s) return;
        switch (s->kind) {
            case Stmt::Empty:
            case Stmt::Break:
            case Stmt::Continue:
                return;
            case Stmt::Block:
                push_scope();
                for (auto& sub : s->stmts) analyze_stmt(sub.get());
                pop_scope();
                return;
            case Stmt::VarDecl: {
                bool is_var = (s->var_type.name == "var" && s->var_type.array_dims == 0);
                if (!is_var) resolve_type_desc(s->var_type);
                for (auto& vd : s->vars) {
                    std::string vdesc;
                    if (is_var && vd.init) {
                        analyze_expr(vd.init.get());
                        vdesc = vd.init->type_desc;
                        if (vdesc.empty() || vdesc == "<null>" || vdesc == "V") vdesc = "Ljava/lang/Object;";
                        s->var_type.resolved_desc = vdesc;
                    } else {
                        TypeRef tmp = s->var_type;
                        vdesc = resolve_type_desc(tmp, vd.extra_array_dims);
                        if (vd.init) analyze_expr(vd.init.get(), vdesc);
                    }
                    add_local(vd.name, vdesc);
                }
                return;
            }
            case Stmt::ExprStmt:
                analyze_expr(s->expr.get());
                return;
            case Stmt::If:
                analyze_expr(s->expr.get(), "Z");
                analyze_stmt(s->then_stmt.get());
                if (s->else_stmt) analyze_stmt(s->else_stmt.get());
                return;
            case Stmt::While:
            case Stmt::DoWhile:
                analyze_expr(s->expr.get(), "Z");
                analyze_stmt(s->then_stmt.get());
                return;
            case Stmt::For:
                push_scope();
                if (s->init_stmt) analyze_stmt(s->init_stmt.get());
                if (s->expr) analyze_expr(s->expr.get(), "Z");
                for (auto& u : s->for_updates) analyze_expr(u.get());
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                return;
            case Stmt::ForEach: {
                push_scope();
                analyze_expr(s->expr.get());
                std::string vdesc;
                if (s->var_type.name == "var") {
                    if (!s->expr->type_desc.empty() && s->expr->type_desc[0] == '[') {
                        vdesc = s->expr->type_desc.substr(1);
                    } else {
                        vdesc = "Ljava/lang/Object;";
                    }
                    s->var_type.resolved_desc = vdesc;
                } else {
                    vdesc = resolve_type_desc(s->var_type);
                }
                if (!s->vars.empty()) add_local(s->vars[0].name, vdesc);
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                return;
            }
            case Stmt::Switch: {
                analyze_expr(s->expr.get());
                std::string sel_desc = s->expr->type_desc;
                for (auto& g : s->switch_groups) {
                    for (auto& lbl : g.case_labels) {
                        // Enum switch labels can be unqualified constant names!
                        if (lbl->kind == Expr::Ident && is_ref_desc(sel_desc) && sel_desc != "Ljava/lang/String;") {
                            std::string enum_cls = descriptor_to_internal(sel_desc);
                            if (cp_.find_field(enum_cls, lbl->name).field) {
                                lbl->resolved_owner = enum_cls;
                                lbl->resolved_desc = sel_desc;
                                lbl->type_desc = sel_desc;
                                lbl->is_static_member = true;
                                continue;
                            }
                        }
                        analyze_expr(lbl.get(), sel_desc);
                        ConstValue cv;
                        if (eval_const_expr(lbl.get(), cv)) lbl->const_val = cv;
                    }
                    push_scope();
                    for (auto& st : g.stmts) analyze_stmt(st.get());
                    pop_scope();
                }
                return;
            }
            case Stmt::Return:
                if (s->expr) analyze_expr(s->expr.get(), cur_return_desc_);
                return;
            case Stmt::Throw:
                analyze_expr(s->expr.get(), "Ljava/lang/Throwable;");
                return;
            case Stmt::Try:
                push_scope();
                for (auto& res : s->resources) analyze_stmt(res.get());
                analyze_stmt(s->then_stmt.get());
                for (auto& cc : s->catches) {
                    push_scope();
                    std::string ex_desc = "Ljava/lang/Throwable;";
                    for (auto& t : cc.types) {
                        ex_desc = resolve_type_desc(t);
                    }
                    if (cc.types.size() > 1) ex_desc = "Ljava/lang/Throwable;";
                    add_local(cc.var_name, ex_desc);
                    analyze_stmt(cc.body.get());
                    pop_scope();
                }
                if (s->else_stmt) analyze_stmt(s->else_stmt.get());
                pop_scope();
                return;
            case Stmt::Synchronized:
                analyze_expr(s->expr.get(), "Ljava/lang/Object;");
                analyze_stmt(s->then_stmt.get());
                return;
            case Stmt::Assert:
                analyze_expr(s->expr.get(), "Z");
                if (s->expr2) analyze_expr(s->expr2.get());
                return;
            case Stmt::Labeled:
                analyze_stmt(s->then_stmt.get());
                return;
            case Stmt::LocalClass: {
                if (!s->local_class) return;
                std::string parent_in = cur_class()->internal_name;
                int id = ++anon_counters_[parent_in];
                std::string iname = parent_in + "$" + std::to_string(id) + s->local_class->name;
                register_skeleton(*cur_cu_, s->local_class.get(), iname, in_static_context_ ? "" : parent_in);
                resolve_class_signatures(s->local_class.get());
                analyze_class_body(s->local_class.get());
                return;
            }
        }
    }

    // Check if expr `a.b.c` resolves to a class name (not a local/field)
    std::string try_resolve_as_type_expr(const Expr* e) const {
        if (!e) return "";
        if (e->kind == Expr::Ident) {
            if (is_type_param(e->name)) return "java/lang/Object";
            // Must NOT be a local variable or field of current/enclosing class
            for (auto sit = scopes_.rbegin(); sit != scopes_.rend(); ++sit) {
                for (auto vit = sit->rbegin(); vit != sit->rend(); ++vit) {
                    if (vit->name == e->name) return "";
                }
            }
            for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
                if (cp_.find_field((*it)->internal_name, e->name).field) return "";
            }
            std::string cand = resolve_class_name(e->name);
            if (cp_.has_class(cand)) return cand;
            return "";
        }
        if (e->kind == Expr::FieldAccess && e->lhs) {
            // Collect chain `a.b.c`
            std::vector<std::string> segs;
            const Expr* cur = e;
            while (cur) {
                if (cur->kind == Expr::Ident) { segs.push_back(cur->name); break; }
                if (cur->kind == Expr::FieldAccess) { segs.push_back(cur->name); cur = cur->lhs.get(); }
                else return "";
            }
            std::reverse(segs.begin(), segs.end());
            std::string qn;
            for (size_t i = 0; i < segs.size(); ++i) {
                if (i) qn += '.';
                qn += segs[i];
            }
            std::string cand = resolve_class_name(qn);
            if (cp_.has_class(cand)) return cand;
            // Also check if prefix is a known package prefix (for partial chains like `android.os`)
            return "";
        }
        return "";
    }

    // Score match between argument type and parameter type
    // Returns -1 if incompatible, 0 exact, 1 widen/subtype, 2 box/unbox
    int match_arg(const std::string& arg, const std::string& param) const {
        if (arg == param) return 0;
        if (arg == "<null>") return is_ref_desc(param) ? 1 : -1;
        if (arg == "<lambda>") return is_ref_desc(param) ? 1 : -1;
        if (is_primitive_desc(arg) && is_primitive_desc(param)) {
            return can_widen_prim(arg, param) ? 1 : -1;
        }
        if (is_ref_desc(arg) && is_ref_desc(param)) {
            if (param == "Ljava/lang/Object;") return 1;
            if (arg[0] == '[' && param[0] == '[') {
                return match_arg(arg.substr(1), param.substr(1)) >= 0 ? 1 : -1;
            }
            if (arg[0] == '[' && (param == "Ljava/io/Serializable;" || param == "Ljava/lang/Cloneable;")) {
                return 1;
            }
            if (arg[0] == 'L' && param[0] == 'L') {
                if (cp_.is_subtype(descriptor_to_internal(arg), descriptor_to_internal(param))) return 1;
                // Lenient for erased generics when arg is Object
                if (arg == "Ljava/lang/Object;") return 2;
            }
            return -1;
        }
        // Boxing / unboxing
        if (is_primitive_desc(arg) && is_ref_desc(param)) {
            std::string box = box_type_internal(arg);
            if (!box.empty() && cp_.is_subtype(box, descriptor_to_internal(param))) return 2;
        }
        if (is_ref_desc(arg) && is_primitive_desc(param)) {
            std::string unbox = unbox_prim_desc(descriptor_to_internal(arg));
            if (!unbox.empty() && can_widen_prim(unbox, param)) return 2;
        }
        return -1;
    }

    struct ResolvedCall {
        bool found = false;
        std::string owner;
        std::string desc;
        bool is_static = false;
        bool is_interface = false;
        bool is_varargs = false;
        std::string varargs_elem;
        int fixed_count = 0;
    };

    ResolvedCall resolve_overload(const std::string& owner_internal,
                                  const std::string& name,
                                  const std::vector<std::string>& arg_descs) const {
        auto hits = cp_.find_methods(owner_internal, name);
        ResolvedCall best;
        int best_phase = 999;
        int best_score = 999999;
        std::vector<std::string> best_params;

        for (const auto& h : hits) {
            auto params = parse_method_param_descs(h.method->descriptor);
            bool is_va = (h.method->access_flags & ACC_VARARGS) != 0 && !params.empty() && !params.back().empty() && params.back()[0] == '[';

            // Non-varargs match
            if (params.size() == arg_descs.size()) {
                int max_p = 0;
                int score = 0;
                bool ok = true;
                for (size_t i = 0; i < params.size(); ++i) {
                    int m = match_arg(arg_descs[i], params[i]);
                    if (m < 0) { ok = false; break; }
                    max_p = std::max(max_p, m);
                    score += m * 10;
                    // Prefer more specific types over Object
                    if (params[i] == "Ljava/lang/Object;" && arg_descs[i] != "Ljava/lang/Object;") score += 5;
                }
                if (ok) {
                    bool better = (max_p < best_phase) || (max_p == best_phase && score < best_score);
                    if (!better && max_p == best_phase && score == best_score && !best_params.empty()) {
                        // Prefer more specific subtype parameters
                        int spec = 0;
                        for (size_t i = 0; i < params.size() && i < best_params.size(); ++i) {
                            if (params[i] != best_params[i] && is_ref_desc(params[i]) && is_ref_desc(best_params[i])) {
                                if (cp_.is_subtype(descriptor_to_internal(params[i]), descriptor_to_internal(best_params[i]))) ++spec;
                                else if (cp_.is_subtype(descriptor_to_internal(best_params[i]), descriptor_to_internal(params[i]))) --spec;
                            }
                        }
                        if (spec > 0) better = true;
                    }
                    if (better) {
                        best_phase = max_p;
                        best_score = score;
                        best_params = params;
                        best.found = true;
                        best.owner = h.owner->name;
                        best.desc = h.method->descriptor;
                        best.is_static = (h.method->access_flags & ACC_STATIC) != 0;
                        best.is_interface = (h.owner->access_flags & ACC_INTERFACE) != 0;
                        best.is_varargs = false;
                    }
                }
            }

            // Varargs match (phase 3)
            if (is_va && arg_descs.size() >= params.size() - 1) {
                int fixed = static_cast<int>(params.size()) - 1;
                std::string elem = params.back().substr(1);
                bool ok = true;
                int score = 100;
                for (int i = 0; i < fixed; ++i) {
                    int m = match_arg(arg_descs[i], params[i]);
                    if (m < 0) { ok = false; break; }
                    score += m * 10;
                }
                for (size_t i = fixed; ok && i < arg_descs.size(); ++i) {
                    int m = match_arg(arg_descs[i], elem);
                    if (m < 0) { ok = false; break; }
                    score += m * 10;
                }
                if (ok && (3 < best_phase || (3 == best_phase && score < best_score))) {
                    best_phase = 3;
                    best_score = score;
                    best_params = params;
                    best.found = true;
                    best.owner = h.owner->name;
                    best.desc = h.method->descriptor;
                    best.is_static = (h.method->access_flags & ACC_STATIC) != 0;
                    best.is_interface = (h.owner->access_flags & ACC_INTERFACE) != 0;
                    best.is_varargs = true;
                    best.varargs_elem = elem;
                    best.fixed_count = fixed;
                }
            }
        }

        // Fallback if there's an exact-arity candidate (handles missing transitive stub types)
        if (!best.found && !hits.empty()) {
            for (const auto& h : hits) {
                auto params = parse_method_param_descs(h.method->descriptor);
                if (params.size() == arg_descs.size()) {
                    best.found = true;
                    best.owner = h.owner->name;
                    best.desc = h.method->descriptor;
                    best.is_static = (h.method->access_flags & ACC_STATIC) != 0;
                    best.is_interface = (h.owner->access_flags & ACC_INTERFACE) != 0;
                    break;
                }
            }
            if (!best.found) {
                best.found = true;
                best.owner = hits[0].owner->name;
                best.desc = hits[0].method->descriptor;
                best.is_static = (hits[0].method->access_flags & ACC_STATIC) != 0;
                best.is_interface = (hits[0].owner->access_flags & ACC_INTERFACE) != 0;
            }
        }

        return best;
    }

    // Find SAM (Single Abstract Method) of a functional interface
    bool find_sam_method(const std::string& iface_internal, std::string& out_name, std::string& out_desc) const {
        const ClassSummary* cs = cp_.find_class(iface_internal);
        if (!cs) return false;
        for (const auto& m : cs->methods) {
            if ((m.access_flags & ACC_ABSTRACT) && m.name != "equals" && m.name != "hashCode" && m.name != "toString") {
                out_name = m.name;
                out_desc = m.descriptor;
                return true;
            }
        }
        for (const auto& sup : cs->interfaces) {
            if (find_sam_method(sup, out_name, out_desc)) return true;
        }
        return false;
    }

    void lower_lambda(Expr* e, const std::string& expected_desc) {
        std::string iface = is_ref_desc(expected_desc) ? descriptor_to_internal(expected_desc) : "java/lang/Runnable";
        std::string sam_name = "run", sam_desc = "()V";
        find_sam_method(iface, sam_name, sam_desc);

        auto sam_params = parse_method_param_descs(sam_desc);
        std::string sam_ret = parse_method_return_desc(sam_desc);

        std::string parent_in = cur_class()->internal_name;
        int id = ++anon_counters_[parent_in];
        std::string syn_name = parent_in + "$$Lambda$" + std::to_string(id);

        auto cls = std::make_unique<ClassDecl>();
        cls->kind = ClassDecl::Class;
        cls->access_flags = ACC_FINAL | ACC_SYNTHETIC | ACC_SUPER;
        cls->name = "$$Lambda$" + std::to_string(id);
        cls->internal_name = syn_name;
        cls->super_internal = "java/lang/Object";
        cls->iface_internals.push_back(iface);
        cls->line = e->line;

        // Build SAM method
        MethodDecl md;
        md.access_flags = ACC_PUBLIC;
        md.name = sam_name;
        md.resolved_desc = sam_desc;
        md.return_type.resolved_desc = sam_ret;
        md.line = e->line;
        for (size_t i = 0; i < e->lambda_params.size(); ++i) {
            ParamDecl p = e->lambda_params[i];
            if (p.type.name.empty()) {
                p.type.resolved_desc = (i < sam_params.size()) ? sam_params[i] : "Ljava/lang/Object;";
            } else {
                resolve_type_desc(p.type);
            }
            md.params.push_back(std::move(p));
        }
        if (e->lambda_body) {
            md.body = std::move(e->lambda_body);
        } else if (e->lambda_expr) {
            auto blk = std::make_unique<Stmt>();
            blk->kind = Stmt::Block; blk->line = e->line;
            if (sam_ret == "V") {
                auto es = std::make_unique<Stmt>();
                es->kind = Stmt::ExprStmt; es->line = e->line;
                es->expr = std::move(e->lambda_expr);
                blk->stmts.push_back(std::move(es));
            } else {
                auto rs = std::make_unique<Stmt>();
                rs->kind = Stmt::Return; rs->line = e->line;
                rs->expr = std::move(e->lambda_expr);
                blk->stmts.push_back(std::move(rs));
            }
            md.body = std::move(blk);
        }
        cls->methods.push_back(std::move(md));

        // Analyze lambda body with capture tracking
        ClassDecl* raw = cls.get();
        bool saved_static = in_static_context_;
        std::string saved_ret = cur_return_desc_;

        class_stack_.push_back(raw);
        capture_stack_.push_back({static_cast<int>(class_stack_.size()), {}, false});

        cur_return_desc_ = sam_ret;
        push_scope();
        for (const auto& p : raw->methods[0].params) add_local(p.name, p.type.resolved_desc);
        analyze_stmt(raw->methods[0].body.get());
        pop_scope();

        CaptureCtx cap = std::move(capture_stack_.back());
        capture_stack_.pop_back();
        class_stack_.pop_back();
        in_static_context_ = saved_static;
        cur_return_desc_ = saved_ret;

        if (cap.captures_this && !saved_static) {
            raw->captures_outer_this = true;
            raw->outer_internal = parent_in;
            e->captures_this = true;
        }
        raw->captured_locals = cap.captured;

        // Synthesize constructor
        MethodDecl ctor;
        ctor.access_flags = ACC_PUBLIC;
        ctor.is_constructor = true;
        ctor.name = "<init>";
        ctor.return_type.resolved_desc = "V";
        std::string cdesc = "(";
        if (raw->captures_outer_this) cdesc += "L" + raw->outer_internal + ";";
        for (const auto& cv : raw->captured_locals) {
            cdesc += cv.second;
            e->captured_vars.push_back(cv.first);
            e->captured_types.push_back(cv.second);
        }
        cdesc += ")V";
        ctor.resolved_desc = cdesc;
        ctor.body = std::make_unique<Stmt>();
        ctor.body->kind = Stmt::Block;
        raw->methods.push_back(std::move(ctor));

        // Register synthetic lambda class
        ClassSummary cs;
        cs.access_flags = raw->access_flags;
        cs.name = syn_name;
        cs.super_name = "java/lang/Object";
        cs.interfaces = raw->iface_internals;
        if (raw->captures_outer_this && !raw->outer_internal.empty()) {
            cs.fields.push_back({ACC_FINAL | ACC_SYNTHETIC, "this$0", "L" + raw->outer_internal + ";", {}});
        }
        for (const auto& cv : raw->captured_locals) {
            cs.fields.push_back({ACC_FINAL | ACC_SYNTHETIC, "val$" + cv.first, cv.second, {}});
        }
        for (const auto& m : raw->methods) cs.methods.push_back({m.access_flags, m.name, m.resolved_desc});
        cp_.register_class(std::move(cs));

        all_classes_.push_back({cur_cu_->filename, raw});
        extra_.push_back(std::move(cls));

        e->synthetic_class_name = syn_name;
        e->resolved_owner = syn_name;
        e->resolved_desc = cdesc;
        e->sam_method_name = sam_name;
        e->sam_method_desc = sam_desc;
        e->sam_interface_internal = iface;
        e->type_desc = "L" + iface + ";";
    }

    void analyze_expr(Expr* e, const std::string& expected_desc = "") {
        if (!e) return;
        switch (e->kind) {
            case Expr::IntLit: e->type_desc = "I"; return;
            case Expr::LongLit: e->type_desc = "J"; return;
            case Expr::FloatLit: e->type_desc = "F"; return;
            case Expr::DoubleLit: e->type_desc = "D"; return;
            case Expr::CharLit: e->type_desc = "C"; return;
            case Expr::BoolLit: e->type_desc = "Z"; return;
            case Expr::StringLit: e->type_desc = "Ljava/lang/String;"; return;
            case Expr::NullLit: e->type_desc = "<null>"; return;

            case Expr::This: {
                if (!capture_stack_.empty()) capture_stack_.back().captures_this = true;
                if (!e->name.empty()) {
                    std::string target = resolve_class_name(e->name);
                    e->resolved_owner = target;
                    e->type_desc = "L" + target + ";";
                } else {
                    e->resolved_owner = cur_class()->internal_name;
                    e->type_desc = "L" + cur_class()->internal_name + ";";
                }
                return;
            }
            case Expr::Super: {
                if (!capture_stack_.empty()) capture_stack_.back().captures_this = true;
                std::string target = cur_class()->super_internal;
                if (!e->name.empty()) {
                    std::string oc = resolve_class_name(e->name);
                    if (const ClassSummary* cs = cp_.find_class(oc)) target = cs->super_name;
                }
                e->resolved_owner = target;
                e->type_desc = "L" + target + ";";
                return;
            }
            case Expr::Ident: {
                // 1. Local variable
                if (const LocalVar* lv = find_local(e->name)) {
                    e->type_desc = lv->desc;
                    return;
                }
                // 2. Field in current or enclosing classes
                for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                    auto hit = cp_.find_field(class_stack_[idx]->internal_name, e->name);
                    if (hit.field) {
                        e->resolved_owner = hit.owner->name;
                        e->resolved_desc = hit.field->descriptor;
                        e->is_static_member = (hit.field->access_flags & ACC_STATIC) != 0;
                        e->type_desc = hit.field->descriptor;
                        e->const_val = hit.field->const_value;
                        if (!e->is_static_member && !capture_stack_.empty() &&
                            idx + 1 < capture_stack_.back().scope_base_depth) {
                            capture_stack_.back().captures_this = true;
                        }
                        return;
                    }
                }
                // 3. Static imports
                if (cur_cu_) {
                    for (const auto& imp : cur_cu_->imports) {
                        if (!imp.is_static) continue;
                        if (imp.is_wildcard) {
                            std::string cls = resolve_fqn(imp.path);
                            if (!cls.empty()) {
                                auto hit = cp_.find_field(cls, e->name);
                                if (hit.field) {
                                    e->resolved_owner = hit.owner->name;
                                    e->resolved_desc = hit.field->descriptor;
                                    e->is_static_member = true;
                                    e->type_desc = hit.field->descriptor;
                                    e->const_val = hit.field->const_value;
                                    return;
                                }
                            }
                        } else {
                            auto dot = imp.path.rfind('.');
                            if (dot != std::string::npos && imp.path.substr(dot + 1) == e->name) {
                                std::string cls = resolve_fqn(imp.path.substr(0, dot));
                                if (!cls.empty()) {
                                    auto hit = cp_.find_field(cls, e->name);
                                    if (hit.field) {
                                        e->resolved_owner = hit.owner->name;
                                        e->resolved_desc = hit.field->descriptor;
                                        e->is_static_member = true;
                                        e->type_desc = hit.field->descriptor;
                                        e->const_val = hit.field->const_value;
                                        return;
                                    }
                                }
                            }
                        }
                    }
                }
                // 4. Type name (for static member access like `System.out`)
                std::string tname = resolve_class_name(e->name);
                if (cp_.has_class(tname)) {
                    e->is_type_name = true;
                    e->resolved_owner = tname;
                    e->type_desc = "L" + tname + ";";
                    return;
                }
                // Could be a package prefix like `android` in `android.os.Build.VERSION.SDK_INT`
                e->is_type_name = true;
                e->resolved_owner = e->name;
                e->type_desc = "Ljava/lang/Object;";
                return;
            }
            case Expr::FieldAccess: {
                // First check if entire `a.b.c` is a class name (nested class or FQN)
                std::string as_type = try_resolve_as_type_expr(e);
                if (!as_type.empty()) {
                    e->is_type_name = true;
                    e->resolved_owner = as_type;
                    e->type_desc = "L" + as_type + ";";
                    return;
                }
                analyze_expr(e->lhs.get());
                if (e->lhs->is_type_name) {
                    // Check if lhs is a known class -> static field access
                    std::string owner = e->lhs->resolved_owner;
                    if (cp_.has_class(owner)) {
                        auto hit = cp_.find_field(owner, e->name);
                        if (hit.field) {
                            e->resolved_owner = hit.owner->name;
                            e->resolved_desc = hit.field->descriptor;
                            e->is_static_member = true;
                            e->type_desc = hit.field->descriptor;
                            e->const_val = hit.field->const_value;
                            return;
                        }
                        // Nested class?
                        if (cp_.has_class(owner + "$" + e->name)) {
                            e->is_type_name = true;
                            e->resolved_owner = owner + "$" + e->name;
                            e->type_desc = "L" + e->resolved_owner + ";";
                            return;
                        }
                    }
                    // Still building a package prefix e.g. `android.os`
                    e->is_type_name = true;
                    e->resolved_owner = owner + "/" + e->name;
                    e->type_desc = "Ljava/lang/Object;";
                    return;
                }
                // Array `.length`
                if (!e->lhs->type_desc.empty() && e->lhs->type_desc[0] == '[' && e->name == "length") {
                    e->type_desc = "I";
                    e->resolved_desc = "I";
                    return;
                }
                // Instance (or static accessed via instance) field
                std::string owner = descriptor_to_internal(e->lhs->type_desc);
                auto hit = cp_.find_field(owner, e->name);
                if (hit.field) {
                    e->resolved_owner = hit.owner->name;
                    e->resolved_desc = hit.field->descriptor;
                    e->is_static_member = (hit.field->access_flags & ACC_STATIC) != 0;
                    e->type_desc = hit.field->descriptor;
                    e->const_val = hit.field->const_value;
                } else {
                    e->resolved_owner = owner;
                    e->resolved_desc = "Ljava/lang/Object;";
                    e->type_desc = "Ljava/lang/Object;";
                }
                return;
            }
            case Expr::MethodCall: {
                // First analyze non-lambda arguments to discover types; defer lambdas until we know param types!
                std::vector<std::string> arg_descs;
                arg_descs.reserve(e->args.size());
                for (auto& a : e->args) {
                    if (a->kind == Expr::Lambda) {
                        arg_descs.push_back("<lambda>");
                    } else {
                        analyze_expr(a.get());
                        arg_descs.push_back(a->type_desc.empty() ? "Ljava/lang/Object;" : a->type_desc);
                    }
                }

                // Explicit constructor invocation `this(...)` or `super(...)`
                if (!e->lhs && (e->name == "this" || e->name == "super")) {
                    std::string target = (e->name == "this") ? cur_class()->internal_name : cur_class()->super_internal;
                    // For inner class `this(...)`, prepend outer_internal when matching our own constructor
                    std::vector<std::string> call_args = arg_descs;
                    if (e->name == "this" && cur_class()->captures_outer_this && !cur_class()->outer_internal.empty()) {
                        call_args.insert(call_args.begin(), "L" + cur_class()->outer_internal + ";");
                    }
                    auto rc = resolve_overload(target, "<init>", call_args);
                    e->resolved_owner = target;
                    e->resolved_desc = rc.found ? rc.desc : "()V";
                    e->is_super_call = true;
                    e->is_varargs_call = rc.is_varargs;
                    e->varargs_elem_desc = rc.varargs_elem;
                    e->varargs_fixed_count = rc.fixed_count;
                    e->type_desc = "V";
                    finalize_lambda_args(e);
                    return;
                }

                if (!e->lhs) {
                    // Unqualified call: check current & enclosing classes, then static imports
                    ResolvedCall rc;
                    for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                        auto cand = resolve_overload(class_stack_[idx]->internal_name, e->name, arg_descs);
                        if (cand.found) {
                            rc = cand;
                            if (!rc.is_static && !capture_stack_.empty() &&
                                idx + 1 < capture_stack_.back().scope_base_depth) {
                                capture_stack_.back().captures_this = true;
                            }
                            break;
                        }
                    }
                    if (!rc.found && cur_cu_) {
                        for (const auto& imp : cur_cu_->imports) {
                            if (!imp.is_static) continue;
                            std::string cls;
                            if (imp.is_wildcard) cls = resolve_fqn(imp.path);
                            else {
                                auto dot = imp.path.rfind('.');
                                if (dot != std::string::npos && imp.path.substr(dot + 1) == e->name)
                                    cls = resolve_fqn(imp.path.substr(0, dot));
                            }
                            if (!cls.empty()) {
                                auto cand = resolve_overload(cls, e->name, arg_descs);
                                if (cand.found) { rc = cand; break; }
                            }
                        }
                    }
                    e->resolved_owner = rc.found ? rc.owner : cur_class()->internal_name;
                    e->resolved_desc = rc.found ? rc.desc : "()V";
                    e->is_static_member = rc.is_static;
                    e->is_interface_call = rc.is_interface;
                    e->is_varargs_call = rc.is_varargs;
                    e->varargs_elem_desc = rc.varargs_elem;
                    e->varargs_fixed_count = rc.fixed_count;
                    e->type_desc = parse_method_return_desc(e->resolved_desc);
                    finalize_lambda_args(e);
                    return;
                }

                // Qualified call `lhs.foo(...)`
                analyze_expr(e->lhs.get());
                std::string owner;
                if (e->lhs->is_type_name) {
                    owner = e->lhs->resolved_owner;
                } else if (!e->lhs->type_desc.empty() && e->lhs->type_desc[0] == '[') {
                    owner = "java/lang/Object";
                    if (e->name == "clone" && e->args.empty()) {
                        e->resolved_owner = e->lhs->type_desc;
                        e->resolved_desc = "()Ljava/lang/Object;";
                        e->type_desc = e->lhs->type_desc;
                        return;
                    }
                } else {
                    owner = descriptor_to_internal(e->lhs->type_desc);
                }

                auto rc = resolve_overload(owner, e->name, arg_descs);
                e->resolved_owner = rc.found ? rc.owner : owner;
                e->resolved_desc = rc.found ? rc.desc : "()V";
                e->is_static_member = e->lhs->is_type_name || rc.is_static;
                e->is_interface_call = rc.is_interface && !e->is_static_member;
                e->is_super_call = (e->lhs->kind == Expr::Super);
                e->is_varargs_call = rc.is_varargs;
                e->varargs_elem_desc = rc.varargs_elem;
                e->varargs_fixed_count = rc.fixed_count;
                e->type_desc = parse_method_return_desc(e->resolved_desc);
                finalize_lambda_args(e);
                return;
            }
            case Expr::NewObj: {
                std::string cls_in = resolve_class_name(e->type_ref.name);
                e->type_ref.resolved_desc = "L" + cls_in + ";";

                std::vector<std::string> arg_descs;
                for (auto& a : e->args) {
                    if (a->kind == Expr::Lambda) arg_descs.push_back("<lambda>");
                    else {
                        analyze_expr(a.get());
                        arg_descs.push_back(a->type_desc.empty() ? "Ljava/lang/Object;" : a->type_desc);
                    }
                }

                if (e->anon_class) {
                    lower_anon_class(e, cls_in, arg_descs);
                    return;
                }

                // Check if cls_in is a non-static inner class of current/enclosing class
                if (e->third) {
                    analyze_expr(e->third.get());
                    arg_descs.insert(arg_descs.begin(), e->third->type_desc);
                } else {
                    const ClassSummary* target_cs = cp_.find_class(cls_in);
                    if (target_cs) {
                        for (const auto& f : target_cs->fields) {
                            if (f.name == "this$0") {
                                arg_descs.insert(arg_descs.begin(), f.descriptor);
                                e->captures_this = true;
                                break;
                            }
                        }
                    }
                }

                auto rc = resolve_overload(cls_in, "<init>", arg_descs);
                e->resolved_owner = cls_in;
                e->resolved_desc = rc.found ? rc.desc : "()V";
                e->is_varargs_call = rc.is_varargs;
                e->varargs_elem_desc = rc.varargs_elem;
                e->varargs_fixed_count = rc.fixed_count;
                e->type_desc = "L" + cls_in + ";";
                finalize_lambda_args(e);
                return;
            }
            case Expr::NewArray: {
                std::string desc = resolve_type_desc(e->type_ref);
                e->type_desc = desc;
                for (auto& d : e->args) analyze_expr(d.get(), "I");
                if (e->rhs) {
                    analyze_expr(e->rhs.get(), desc);
                }
                return;
            }
            case Expr::ArrayInit: {
                e->type_desc = expected_desc.empty() ? "[Ljava/lang/Object;" : expected_desc;
                std::string elem_desc = (!e->type_desc.empty() && e->type_desc[0] == '[')
                    ? e->type_desc.substr(1) : "Ljava/lang/Object;";
                for (auto& el : e->args) analyze_expr(el.get(), elem_desc);
                return;
            }
            case Expr::ArrayAccess: {
                analyze_expr(e->lhs.get());
                analyze_expr(e->rhs.get(), "I");
                if (!e->lhs->type_desc.empty() && e->lhs->type_desc[0] == '[') {
                    e->type_desc = e->lhs->type_desc.substr(1);
                } else {
                    e->type_desc = "Ljava/lang/Object;";
                }
                return;
            }
            case Expr::Unary: {
                analyze_expr(e->lhs.get());
                std::string t = e->lhs->type_desc;
                if (e->op == "!") e->type_desc = "Z";
                else if (e->op == "+" || e->op == "-" || e->op == "~") {
                    if (t == "B" || t == "S" || t == "C") e->type_desc = "I";
                    else if (is_ref_desc(t)) {
                        std::string u = unbox_prim_desc(descriptor_to_internal(t));
                        e->type_desc = (u == "B" || u == "S" || u == "C" || u.empty()) ? "I" : u;
                    } else e->type_desc = t;
                } else {
                    // ++pre, ++post, --pre, --post
                    e->type_desc = t;
                }
                return;
            }
            case Expr::Binary: {
                if (e->op == "=") {
                    analyze_expr(e->lhs.get());
                    analyze_expr(e->rhs.get(), e->lhs->type_desc);
                    e->type_desc = e->lhs->type_desc;
                    return;
                }
                if (e->op.size() >= 2 && e->op.back() == '=' && e->op != "==" && e->op != "!=" && e->op != "<=" && e->op != ">=") {
                    analyze_expr(e->lhs.get());
                    analyze_expr(e->rhs.get());
                    e->type_desc = e->lhs->type_desc;
                    return;
                }
                analyze_expr(e->lhs.get());
                analyze_expr(e->rhs.get());
                std::string lt = e->lhs->type_desc;
                std::string rt = e->rhs->type_desc;

                if (e->op == "&&" || e->op == "||" || e->op == "==" || e->op == "!=" ||
                    e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                    e->type_desc = "Z";
                    return;
                }
                if (e->op == "+" && (lt == "Ljava/lang/String;" || rt == "Ljava/lang/String;")) {
                    e->type_desc = "Ljava/lang/String;";
                    return;
                }
                // Unbox if needed for numeric/boolean ops
                if (is_ref_desc(lt)) { std::string u = unbox_prim_desc(descriptor_to_internal(lt)); if (!u.empty()) lt = u; }
                if (is_ref_desc(rt)) { std::string u = unbox_prim_desc(descriptor_to_internal(rt)); if (!u.empty()) rt = u; }

                if (e->op == "<<" || e->op == ">>" || e->op == ">>>") {
                    e->type_desc = (lt == "J") ? "J" : "I";
                    return;
                }
                if ((e->op == "&" || e->op == "|" || e->op == "^") && lt == "Z" && rt == "Z") {
                    e->type_desc = "Z";
                    return;
                }
                e->type_desc = binary_promote(lt, rt);
                return;
            }
            case Expr::Ternary: {
                analyze_expr(e->lhs.get(), "Z");
                analyze_expr(e->rhs.get(), expected_desc);
                analyze_expr(e->third.get(), expected_desc);
                std::string t1 = e->rhs->type_desc;
                std::string t2 = e->third->type_desc;
                if (t1 == t2) e->type_desc = t1;
                else if (t1 == "<null>") e->type_desc = t2;
                else if (t2 == "<null>") e->type_desc = t1;
                else if (is_numeric_prim(t1) && is_numeric_prim(t2)) {
                    if (prim_rank(t1) >= prim_rank(t2)) e->type_desc = (t1 == "B" || t1 == "S" || t1 == "C") ? "I" : t1;
                    else e->type_desc = (t2 == "B" || t2 == "S" || t2 == "C") ? "I" : t2;
                } else if (is_ref_desc(t1) && is_ref_desc(t2)) {
                    if (cp_.is_subtype(descriptor_to_internal(t1), descriptor_to_internal(t2))) e->type_desc = t2;
                    else if (cp_.is_subtype(descriptor_to_internal(t2), descriptor_to_internal(t1))) e->type_desc = t1;
                    else e->type_desc = !expected_desc.empty() && is_ref_desc(expected_desc) ? expected_desc : "Ljava/lang/Object;";
                } else {
                    e->type_desc = !expected_desc.empty() ? expected_desc : t1;
                }
                return;
            }
            case Expr::Cast: {
                std::string td = resolve_type_desc(e->type_ref);
                analyze_expr(e->lhs.get(), td);
                e->type_desc = td;
                return;
            }
            case Expr::InstanceOf: {
                analyze_expr(e->lhs.get());
                std::string td = resolve_type_desc(e->type_ref);
                if (!e->pattern_var.empty()) add_local(e->pattern_var, td);
                e->type_desc = "Z";
                return;
            }
            case Expr::ClassLit: {
                resolve_type_desc(e->type_ref);
                e->type_desc = "Ljava/lang/Class;";
                return;
            }
            case Expr::Lambda: {
                lower_lambda(e, expected_desc);
                return;
            }
            case Expr::MethodRef: {
                // Convert `target::method` into an equivalent synthetic lambda!
                std::string iface = is_ref_desc(expected_desc) ? descriptor_to_internal(expected_desc) : "java/lang/Runnable";
                std::string sam_name = "run", sam_desc = "()V";
                find_sam_method(iface, sam_name, sam_desc);
                auto sam_params = parse_method_param_descs(sam_desc);

                // Build lambda params & call expression
                e->kind = Expr::Lambda;
                for (size_t i = 0; i < sam_params.size(); ++i) {
                    ParamDecl p;
                    p.name = "$p" + std::to_string(i);
                    p.type.resolved_desc = sam_params[i];
                    e->lambda_params.push_back(std::move(p));
                }
                if (e->name == "new") {
                    auto ne = std::make_unique<Expr>();
                    ne->kind = Expr::NewObj; ne->line = e->line;
                    if (e->lhs) ne->type_ref.name = e->lhs->name;
                    else ne->type_ref = e->type_ref;
                    for (size_t i = 0; i < sam_params.size(); ++i) {
                        auto arg = std::make_unique<Expr>();
                        arg->kind = Expr::Ident; arg->line = e->line;
                        arg->name = "$p" + std::to_string(i);
                        ne->args.push_back(std::move(arg));
                    }
                    e->lambda_expr = std::move(ne);
                } else {
                    auto call = std::make_unique<Expr>();
                    call->kind = Expr::MethodCall; call->line = e->line;
                    call->lhs = std::move(e->lhs);
                    call->name = e->name;
                    for (size_t i = 0; i < sam_params.size(); ++i) {
                        auto arg = std::make_unique<Expr>();
                        arg->kind = Expr::Ident; arg->line = e->line;
                        arg->name = "$p" + std::to_string(i);
                        call->args.push_back(std::move(arg));
                    }
                    e->lambda_expr = std::move(call);
                }
                lower_lambda(e, expected_desc);
                return;
            }
        }
    }

    void finalize_lambda_args(Expr* call) {
        auto params = parse_method_param_descs(call->resolved_desc);
        for (size_t i = 0; i < call->args.size(); ++i) {
            if (call->args[i]->kind == Expr::Lambda && call->args[i]->synthetic_class_name.empty()) {
                std::string pdesc = (i < params.size()) ? params[i] : "Ljava/lang/Object;";
                lower_lambda(call->args[i].get(), pdesc);
            }
        }
    }

    void lower_anon_class(Expr* e, const std::string& base_in, const std::vector<std::string>& super_arg_descs) {
        std::string parent_in = cur_class()->internal_name;
        int id = ++anon_counters_[parent_in];
        std::string anon_in = parent_in + "$" + std::to_string(id);

        auto cls = std::move(e->anon_class);
        cls->name = std::to_string(id);
        cls->internal_name = anon_in;
        cls->access_flags = ACC_SUPER;

        const ClassSummary* base_cs = cp_.find_class(base_in);
        bool base_is_iface = base_cs && (base_cs->access_flags & ACC_INTERFACE);
        if (base_is_iface) {
            cls->super_internal = "java/lang/Object";
            cls->iface_internals.push_back(base_in);
        } else {
            cls->super_internal = base_in;
        }

        if (!in_static_context_) {
            cls->outer_internal = parent_in;
            cls->captures_outer_this = true;
            e->captures_this = true;
        }

        // Resolve super constructor
        std::string super_ctor_desc = "()V";
        if (!base_is_iface) {
            auto rc = resolve_overload(base_in, "<init>", super_arg_descs);
            if (rc.found) super_ctor_desc = rc.desc;
        }

        // Register skeleton & resolve member signatures of anonymous class
        ClassDecl* raw = cls.get();
        ClassSummary skel;
        skel.access_flags = raw->access_flags;
        skel.name = anon_in;
        skel.super_name = raw->super_internal;
        skel.interfaces = raw->iface_internals;
        cp_.register_class(std::move(skel));

        // Resolve fields & methods of anonymous class
        bool saved_static = in_static_context_;
        std::string saved_ret = cur_return_desc_;
        class_stack_.push_back(raw);
        {
            ClassSummary cs;
            cs.access_flags = raw->access_flags;
            cs.name = anon_in;
            cs.super_name = raw->super_internal;
            cs.interfaces = raw->iface_internals;
            if (raw->captures_outer_this) {
                cs.fields.push_back({ACC_FINAL | ACC_SYNTHETIC, "this$0", "L" + raw->outer_internal + ";", {}});
            }
            for (auto& fd : raw->fields) {
                resolve_type_desc(fd.type);
                for (auto& vd : fd.vars) {
                    TypeRef tmp = fd.type;
                    cs.fields.push_back({fd.access_flags, vd.name, resolve_type_desc(tmp, vd.extra_array_dims), {}});
                }
            }
            for (auto& md : raw->methods) {
                std::string d = "(";
                for (auto& p : md.params) d += resolve_type_desc(p.type);
                d += ")";
                d += resolve_type_desc(md.return_type);
                md.resolved_desc = d;
                cs.methods.push_back({md.access_flags, md.name, d});
            }
            cp_.register_class(std::move(cs));
        }

        // Analyze anonymous class bodies with capture tracking
        capture_stack_.push_back({static_cast<int>(class_stack_.size()), {}, false});
        for (auto& fd : raw->fields) {
            in_static_context_ = (fd.access_flags & ACC_STATIC) != 0;
            for (auto& vd : fd.vars) {
                if (vd.init) {
                    TypeRef tmp = fd.type;
                    analyze_expr(vd.init.get(), resolve_type_desc(tmp, vd.extra_array_dims));
                }
            }
        }
        for (auto& ib : raw->init_blocks) {
            in_static_context_ = ib.is_static;
            cur_return_desc_ = "V";
            push_scope();
            analyze_stmt(ib.body.get());
            pop_scope();
        }
        for (auto& md : raw->methods) {
            if (!md.body) continue;
            in_static_context_ = (md.access_flags & ACC_STATIC) != 0;
            cur_return_desc_ = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
            push_scope();
            for (const auto& p : md.params) add_local(p.name, p.type.resolved_desc);
            analyze_stmt(md.body.get());
            pop_scope();
        }

        CaptureCtx cap = std::move(capture_stack_.back());
        capture_stack_.pop_back();
        class_stack_.pop_back();
        in_static_context_ = saved_static;
        cur_return_desc_ = saved_ret;

        raw->captured_locals = cap.captured;

        // Synthesize anonymous class constructor:
        // <init>([Outer this$0,] [captured val$...,] [super args...])
        MethodDecl ctor;
        ctor.access_flags = 0;
        ctor.is_constructor = true;
        ctor.name = "<init>";
        ctor.return_type.resolved_desc = "V";
        ctor.line = e->line;
        std::string cdesc = "(";
        if (raw->captures_outer_this) cdesc += "L" + raw->outer_internal + ";";
        for (const auto& cv : raw->captured_locals) {
            cdesc += cv.second;
            e->captured_vars.push_back(cv.first);
            e->captured_types.push_back(cv.second);
        }
        auto sp = parse_method_param_descs(super_ctor_desc);
        for (size_t i = 0; i < sp.size(); ++i) {
            cdesc += sp[i];
            ParamDecl pd;
            pd.name = "$s" + std::to_string(i);
            pd.type.resolved_desc = sp[i];
            ctor.params.push_back(std::move(pd));
        }
        cdesc += ")V";
        ctor.resolved_desc = cdesc;
        ctor.body = std::make_unique<Stmt>();
        ctor.body->kind = Stmt::Block;
        if (!sp.empty()) {
            // Insert explicit `super($s0, $s1, ...)` call
            auto es = std::make_unique<Stmt>();
            es->kind = Stmt::ExprStmt; es->line = e->line;
            auto sc = std::make_unique<Expr>();
            sc->kind = Expr::MethodCall; sc->name = "super"; sc->line = e->line;
            sc->resolved_owner = raw->super_internal;
            sc->resolved_desc = super_ctor_desc;
            sc->is_super_call = true;
            sc->type_desc = "V";
            for (size_t i = 0; i < sp.size(); ++i) {
                auto id_e = std::make_unique<Expr>();
                id_e->kind = Expr::Ident; id_e->name = "$s" + std::to_string(i);
                id_e->type_desc = sp[i];
                sc->args.push_back(std::move(id_e));
            }
            es->expr = std::move(sc);
            ctor.body->stmts.push_back(std::move(es));
        }
        raw->methods.push_back(std::move(ctor));

        all_classes_.push_back({cur_cu_->filename, raw});
        extra_.push_back(std::move(cls));

        e->synthetic_class_name = anon_in;
        e->resolved_owner = anon_in;
        e->resolved_desc = cdesc;
        e->type_desc = "L" + base_in + ";";
    }
};

} // namespace

bool analyze_java(
    std::vector<std::unique_ptr<CompilationUnit>>& units,
    Classpath& cp,
    std::vector<std::unique_ptr<ClassDecl>>& extra_classes,
    std::vector<std::pair<std::string, ClassDecl*>>& all_classes,
    Diagnostics& diag) {
    Sema sema(cp, extra_classes, all_classes, diag);
    sema.run(units);
    return !diag.has_errors();
}

} // namespace mcj
