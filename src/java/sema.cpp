#include "java/sema.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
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
    ConstValue const_val; // populated for final locals initialized to compile-time constants
    TypeRef generic_type; // optional non-erased type for lightweight generic propagation
};

static int32_t float_to_jint(double v) {
    if (std::isnan(v)) return 0;
    if (v >= 2147483647.0) return std::numeric_limits<int32_t>::max();
    if (v <= -2147483648.0) return std::numeric_limits<int32_t>::min();
    return static_cast<int32_t>(v);
}

static int64_t float_to_jlong(double v) {
    if (std::isnan(v)) return 0;
    if (v >= 9223372036854775808.0) return std::numeric_limits<int64_t>::max();
    if (v <= -9223372036854775808.0) return std::numeric_limits<int64_t>::min();
    return static_cast<int64_t>(v);
}

static void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

static std::string expr_chain_to_name(const Expr* e) {
    if (!e) return "";
    if (e->kind == Expr::Ident) return e->name;
    if (e->kind == Expr::FieldAccess && e->lhs) {
        std::string p = expr_chain_to_name(e->lhs.get());
        return p.empty() ? e->name : (p + "." + e->name);
    }
    return e->name;
}

static bool coerce_const_to_desc(const ConstValue& in, const std::string& desc, ConstValue& out) {
    if (in.kind == ConstValue::NONE) return false;
    auto as_i64 = [&]() -> int64_t {
        if (in.kind == ConstValue::FLOAT || in.kind == ConstValue::DOUBLE) return float_to_jlong(in.d);
        return in.i;
    };
    auto as_f64 = [&]() -> double {
        if (in.kind == ConstValue::FLOAT || in.kind == ConstValue::DOUBLE) return in.d;
        return static_cast<double>(in.i);
    };
    if (desc == "Ljava/lang/String;") {
        if (in.kind != ConstValue::STRING) return false;
        out = in;
        return true;
    }
    if (in.kind == ConstValue::STRING) return false;
    if (desc == "Z") { out.kind = ConstValue::INT; out.i = as_i64() ? 1 : 0; return true; }
    if (desc == "B") { out.kind = ConstValue::INT; out.i = static_cast<int8_t>(as_i64()); return true; }
    if (desc == "S") { out.kind = ConstValue::INT; out.i = static_cast<int16_t>(as_i64()); return true; }
    if (desc == "C") { out.kind = ConstValue::INT; out.i = static_cast<uint16_t>(as_i64()); return true; }
    if (desc == "I") { out.kind = ConstValue::INT; out.i = static_cast<int32_t>(as_i64()); return true; }
    if (desc == "J") { out.kind = ConstValue::LONG; out.i = as_i64(); return true; }
    if (desc == "F") {
        float fv = static_cast<float>(as_f64());
        uint32_t bits = 0; std::memcpy(&bits, &fv, 4);
        out.kind = ConstValue::FLOAT; out.d = static_cast<double>(fv); out.raw_bits = bits;
        return true;
    }
    if (desc == "D") {
        double dv = as_f64();
        uint64_t bits = 0; std::memcpy(&bits, &dv, 8);
        out.kind = ConstValue::DOUBLE; out.d = dv; out.raw_bits = bits;
        return true;
    }
    return false;
}

static bool stmt_completes_abruptly(const Stmt* s) {
    if (!s) return false;
    switch (s->kind) {
        case Stmt::Return:
        case Stmt::Throw:
        case Stmt::Break:
        case Stmt::Continue:
        case Stmt::Yield:
            return true;
        case Stmt::Block:
            for (const auto& sub : s->stmts) {
                if (stmt_completes_abruptly(sub.get())) return true;
            }
            return false;
        case Stmt::If:
            return s->else_stmt && stmt_completes_abruptly(s->then_stmt.get()) &&
                   stmt_completes_abruptly(s->else_stmt.get());
        case Stmt::Labeled:
            return stmt_completes_abruptly(s->then_stmt.get());
        case Stmt::Synchronized:
            return stmt_completes_abruptly(s->then_stmt.get());
        default:
            return false;
    }
}

struct SemaSvHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
    size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
};
struct SemaSvEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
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
        caches_active_ = false;
        for (auto& cu : units) {
            std::string pkg_prefix = cu->package_name.empty() ? "" : (dot_to_slash(cu->package_name) + "/");
            for (auto& cls : cu->types) {
                register_skeleton(*cu, cls.get(), pkg_prefix + cls->name, "", pkg_prefix + cls->name);
            }
        }
        caches_active_ = true;

        // Pass 2: Resolve headers, fields, method signatures & publish ClassSummary to Classpath
        for (auto& cu : units) {
            cur_cu_ = cu.get();
            class_name_cache_.clear();
            for (auto& cls : cu->types) {
                resolve_class_signatures(cls.get());
            }
        }

        // Pass 2b: Generate synthetic bridge methods for covariant returns / generic overrides
        // and resolve annotations on classes/fields/methods/params.
        for (auto& cu : units) {
            cur_cu_ = cu.get();
            class_name_cache_.clear();
            for (auto& cls : cu->types) {
                generate_bridges_recursive(cls.get());
            }
        }

        // Pass 3: Analyze method bodies, field initializers, lower anonymous/local classes & lambdas
        for (auto& cu : units) {
            cur_cu_ = cu.get();
            class_name_cache_.clear();
            for (auto& cls : cu->types) {
                analyze_class_body(cls.get());
            }
        }

        // Pass 4: Widen private methods accessed from nested/inner/anon/lambda classes to package-private
        if (!widened_private_methods_.empty()) {
            for (auto& entry : all_classes_) {
                ClassDecl* cls = entry.second;
                if (cls->kind == ClassDecl::Interface || cls->kind == ClassDecl::Annotation) continue;
                for (auto& md : cls->methods) {
                    if (!(md.access_flags & ACC_PRIVATE)) continue;
                    std::string key = cls->internal_name + '\0' + md.name + '\0' + md.resolved_desc;
                    if (widened_private_methods_.count(key)) {
                        md.access_flags &= static_cast<uint16_t>(~ACC_PRIVATE);
                    }
                }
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
    std::vector<TypeRef> method_tparam_bounds_;
    std::vector<std::vector<LocalVar>> scopes_;
    std::unordered_map<std::string, int> anon_counters_;
    bool in_static_context_ = false;
    std::string cur_return_desc_ = "V";
    TypeRef cur_return_gt_;
    bool has_cur_return_gt_ = false;
    std::vector<std::string> active_labels_;

    // Track switch expression yield targets
    struct SwitchExprCtx {
        std::string expected_desc;
        std::vector<std::string> yielded_descs;
    };
    std::vector<SwitchExprCtx> switch_expr_stack_;

    // Lookup caches with transparent string_view lookup (zero heap alloc on cache hits!)
    bool caches_active_ = false;
    mutable std::string key_scratch_;
    mutable std::unordered_map<std::string, Classpath::FieldHit, SemaSvHash, SemaSvEq> field_cache_;
    mutable std::unordered_map<std::string, std::vector<Classpath::MethodHit>, SemaSvHash, SemaSvEq> method_cache_;
    mutable std::unordered_map<std::string, bool, SemaSvHash, SemaSvEq> subtype_cache_;
    mutable std::unordered_map<std::string, std::string, SemaSvHash, SemaSvEq> class_name_cache_;
    mutable std::unordered_map<std::string, std::vector<std::string>, SemaSvHash, SemaSvEq> param_desc_cache_;
    mutable std::vector<std::string> resolving_tparams_;

    // Same-CU metadata
    std::unordered_map<std::string, ConstValue> in_progress_consts_; // owner\0field -> ConstValue
    std::unordered_map<std::string, std::unordered_map<std::string, int>> local_enum_ordinals_;
    std::unordered_map<std::string, uint8_t> local_anno_retention_; // internal_name -> 0/1/2
    std::unordered_map<std::string, TypeRef> field_generic_types_;  // owner\0field -> TypeRef
    std::unordered_map<const Expr*, TypeRef> expr_generic_types_;
    std::unordered_map<std::string, ClassDecl*> local_class_decls_; // internal_name -> ClassDecl*
    std::vector<std::unordered_map<std::string, std::string>> local_type_scopes_; // simple_name -> internal_name
    std::unordered_set<std::string> widened_private_methods_;       // owner\0name\0desc

    void invalidate_caches() {
        if (!caches_active_) return;
        if (!field_cache_.empty()) field_cache_.clear();
        if (!method_cache_.empty()) method_cache_.clear();
        if (!subtype_cache_.empty()) subtype_cache_.clear();
        if (!class_name_cache_.empty()) class_name_cache_.clear();
    }

    void register_cls(ClassSummary cs) {
        cp_.register_class(std::move(cs));
        invalidate_caches();
    }

    std::string_view make_pair_key(std::string_view a, std::string_view b) const {
        key_scratch_.clear();
        key_scratch_.append(a.data(), a.size());
        key_scratch_.push_back('\0');
        key_scratch_.append(b.data(), b.size());
        return key_scratch_;
    }

    const std::vector<std::string>& cached_param_descs(std::string_view d) const {
        auto it = param_desc_cache_.find(d);
        if (it != param_desc_cache_.end()) return it->second;
        auto [ins, _] = param_desc_cache_.emplace(std::string(d), parse_method_param_descs(d));
        return ins->second;
    }

    Classpath::FieldHit cached_find_field(const std::string& owner, const std::string& name) const {
        if (owner.empty()) return {};
        std::string_view key = make_pair_key(owner, name);
        auto it = field_cache_.find(key);
        if (it != field_cache_.end()) return it->second;
        auto hit = cp_.find_field(owner, name);
        field_cache_.emplace(std::string(key), hit);
        return hit;
    }

    const std::vector<Classpath::MethodHit>& cached_find_methods(const std::string& owner, const std::string& name) const {
        static const std::vector<Classpath::MethodHit> kEmpty;
        if (owner.empty()) return kEmpty;
        std::string_view key = make_pair_key(owner, name);
        auto it = method_cache_.find(key);
        if (it != method_cache_.end()) return it->second;
        auto hits = cp_.find_methods(owner, name);
        auto [ins, _] = method_cache_.emplace(std::string(key), std::move(hits));
        return ins->second;
    }

    bool cached_is_subtype(const std::string& sub, const std::string& sup) const {
        if (sub == sup || sup == "java/lang/Object") return true;
        if (sub.empty() || sup.empty()) return false;
        std::string_view key = make_pair_key(sub, sup);
        auto it = subtype_cache_.find(key);
        if (it != subtype_cache_.end()) return it->second;
        bool r = cp_.is_subtype(sub, sup);
        subtype_cache_.emplace(std::string(key), r);
        return r;
    }

    // Track captured locals per active anonymous/local class
    struct CaptureCtx {
        int scope_base_depth = 0; // class_stack_.size() of the inner class
        std::vector<std::pair<std::string, std::string>> captured;
        bool captures_this = false;
    };
    std::vector<CaptureCtx> capture_stack_;

    ClassDecl* cur_class() const { return class_stack_.empty() ? nullptr : class_stack_.back(); }

    void register_skeleton(CompilationUnit& cu, ClassDecl* cls, const std::string& internal_name,
                           const std::string& outer_internal, const std::string& top_level_internal) {
        cls->internal_name = internal_name;
        cls->top_level_internal = top_level_internal.empty() ? internal_name : top_level_internal;
        if (!outer_internal.empty() && !(cls->access_flags & ACC_STATIC) &&
            cls->kind == ClassDecl::Class) {
            cls->outer_internal = outer_internal;
            cls->captures_outer_this = true;
        }
        all_classes_.push_back({cu.filename, cls});
        local_class_decls_[internal_name] = cls;

        ClassSummary skel;
        skel.access_flags = cls->access_flags;
        skel.name = internal_name;
        if (cls->kind == ClassDecl::Enum) skel.super_name = "java/lang/Enum";
        else if (cls->kind == ClassDecl::Record && cp_.has_class("java/lang/Record")) skel.super_name = "java/lang/Record";
        else skel.super_name = "java/lang/Object";
        register_cls(std::move(skel));

        // Expand records into fields + accessors + compact/canonical constructors
        if (cls->kind == ClassDecl::Record) {
            for (const auto& rc : cls->record_components) {
                FieldDecl fd;
                fd.access_flags = ACC_PRIVATE | ACC_FINAL;
                fd.type = rc.type;
                fd.annotations = rc.annotations;
                VarDeclarator vd; vd.name = rc.name;
                fd.vars.push_back(std::move(vd));
                cls->fields.push_back(std::move(fd));

                bool has_accessor = false;
                for (const auto& m : cls->methods) {
                    if (!m.is_constructor && m.name == rc.name && m.params.empty()) {
                        has_accessor = true; break;
                    }
                }
                if (!has_accessor) {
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
            }
            // Expand compact constructors (if any)
            bool has_compact = false;
            for (auto& m : cls->methods) {
                if (m.is_compact_constructor) {
                    has_compact = true;
                    m.params = cls->record_components;
                    if (!m.body) { m.body = std::make_unique<Stmt>(); m.body->kind = Stmt::Block; }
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
                        m.body->stmts.push_back(std::move(es));
                    }
                    if (!rc_has_varargs(cls->record_components)) {}
                }
            }
            // Canonical constructor will be verified/synthesized in resolve_class_signatures
            // (so non-canonical user constructors like `Point() { this(0, 0); }` don't suppress it).
            (void)has_compact;
        }

        // Register nested classes (interfaces, enums, annotations, and records are implicitly static)
        for (auto& nested : cls->nested_classes) {
            nested->declaring_outer_internal = internal_name;
            if (cls->kind == ClassDecl::Interface || cls->kind == ClassDecl::Annotation ||
                nested->kind == ClassDecl::Interface || nested->kind == ClassDecl::Enum ||
                nested->kind == ClassDecl::Annotation || nested->kind == ClassDecl::Record) {
                nested->access_flags |= ACC_STATIC;
            }
            register_skeleton(cu, nested.get(), internal_name + "$" + nested->name, internal_name, cls->top_level_internal);
        }
    }

    static bool rc_has_varargs(const std::vector<ParamDecl>& rcs) {
        return !rcs.empty() && rcs.back().type.is_varargs;
    }

    const TypeRef* find_type_param_bound(const std::string& name) const {
        for (size_t i = 0; i < method_tparams_.size(); ++i) {
            if (method_tparams_[i] == name) {
                return (i < method_tparam_bounds_.size() && !method_tparam_bounds_[i].name.empty())
                    ? &method_tparam_bounds_[i] : nullptr;
            }
        }
        for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
            const ClassDecl* c = *it;
            for (size_t i = 0; i < c->type_params.size(); ++i) {
                if (c->type_params[i] == name) {
                    return (i < c->type_param_bounds.size() && !c->type_param_bounds[i].name.empty())
                        ? &c->type_param_bounds[i] : nullptr;
                }
            }
        }
        return nullptr;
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
        if (is_type_param(raw_name)) {
            const TypeRef* b = find_type_param_bound(raw_name);
            if (!b || b->name.empty()) return "java/lang/Object";
            if (std::find(resolving_tparams_.begin(), resolving_tparams_.end(), raw_name) != resolving_tparams_.end()) {
                return "java/lang/Object";
            }
            resolving_tparams_.push_back(raw_name);
            std::string res = resolve_class_name(b->name);
            resolving_tparams_.pop_back();
            return res;
        }

        // Cache key scoped to current class (and only when not resolving method type params or local types)
        bool can_cache = method_tparams_.empty() && resolving_tparams_.empty() && local_type_scopes_.empty();
        if (can_cache) {
            std::string_view cn = class_stack_.empty() ? std::string_view{} : std::string_view(class_stack_.back()->internal_name);
            std::string_view ckey = make_pair_key(cn, raw_name);
            auto it = class_name_cache_.find(ckey);
            if (it != class_name_cache_.end()) return it->second;
        }
        auto finish = [&](std::string r) -> std::string {
            if (can_cache) {
                std::string_view cn = class_stack_.empty() ? std::string_view{} : std::string_view(class_stack_.back()->internal_name);
                class_name_cache_.emplace(std::string(make_pair_key(cn, raw_name)), r);
            }
            return r;
        };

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

        // 0. Check local classes declared in enclosing statement blocks
        for (auto it = local_type_scopes_.rbegin(); it != local_type_scopes_.rend(); ++it) {
            auto found = it->find(parts[0]);
            if (found != it->end()) {
                if (auto r = try_nested(found->second, 1); !r.empty()) return finish(std::move(r));
            }
        }

        // 1. Check current & enclosing classes and their nested classes / superclasses' nested classes
        for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
            const ClassDecl* c = *it;
            if (c->name == parts[0]) {
                if (auto r = try_nested(c->internal_name, 1); !r.empty()) return finish(std::move(r));
            }
            if (auto r = try_nested(c->internal_name + "$" + parts[0], 1); !r.empty()) return finish(std::move(r));
            // Inherited nested types
            if (const ClassSummary* cs = cp_.find_class(c->internal_name)) {
                std::unordered_set<std::string> vis;
                std::vector<std::string> q;
                if (!cs->super_name.empty()) q.push_back(cs->super_name);
                for (const auto& inf : cs->interfaces) q.push_back(inf);
                for (size_t qi = 0; qi < q.size(); ++qi) {
                    if (!vis.insert(q[qi]).second) continue;
                    if (auto r = try_nested(q[qi] + "$" + parts[0], 1); !r.empty()) return finish(std::move(r));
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
                    std::string imp_resolved = resolve_fqn(imp.path);
                    if (!imp_resolved.empty()) {
                        if (auto r = try_nested(imp_resolved, 1); !r.empty()) return finish(std::move(r));
                    }
                }
            }
        }

        // 3. Same package
        if (cur_cu_) {
            std::string pkg_prefix = cur_cu_->package_name.empty() ? "" : (dot_to_slash(cur_cu_->package_name) + "/");
            if (auto r = try_nested(pkg_prefix + parts[0], 1); !r.empty()) return finish(std::move(r));
        }

        // 4. java.lang.*
        if (auto r = try_nested("java/lang/" + parts[0], 1); !r.empty()) return finish(std::move(r));

        // 5. Wildcard imports (including static wildcard imports of nested types)
        if (cur_cu_) {
            for (const auto& imp : cur_cu_->imports) {
                if (!imp.is_wildcard) continue;
                std::string base_slash = dot_to_slash(imp.path);
                if (auto r = try_nested(base_slash + "/" + parts[0], 1); !r.empty()) return finish(std::move(r));
                if (auto r = try_nested(base_slash + "$" + parts[0], 1); !r.empty()) return finish(std::move(r));
                std::string imp_cls = resolve_fqn(imp.path);
                if (!imp_cls.empty()) {
                    if (auto r = try_nested(imp_cls + "$" + parts[0], 1); !r.empty()) return finish(std::move(r));
                }
            }
        }

        // 6. Fully qualified name (possibly with nested classes like android.os.Build.VERSION)
        if (auto r = resolve_fqn(raw_name); !r.empty()) return finish(std::move(r));

        // Fallback: convert dots to slashes (best effort for missing optional stubs)
        return finish(dot_to_slash(raw_name));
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

    bool eval_const_expr(const Expr* e, ConstValue& out, std::string* out_prim_hint = nullptr) const {
        if (!e) return false;
        auto set_hint = [&](const char* h) { if (out_prim_hint) *out_prim_hint = h; };
        switch (e->kind) {
            case Expr::IntLit:
                out.kind = ConstValue::INT; out.i = static_cast<int32_t>(e->int_val); set_hint("I"); return true;
            case Expr::CharLit:
                out.kind = ConstValue::INT; out.i = static_cast<uint16_t>(e->int_val); set_hint("C"); return true;
            case Expr::LongLit:
                out.kind = ConstValue::LONG; out.i = e->int_val; set_hint("J"); return true;
            case Expr::FloatLit: {
                float fv = static_cast<float>(e->float_val);
                uint32_t bits = 0; std::memcpy(&bits, &fv, 4);
                out.kind = ConstValue::FLOAT; out.d = static_cast<double>(fv); out.raw_bits = bits; set_hint("F"); return true;
            }
            case Expr::DoubleLit: {
                uint64_t bits = 0; std::memcpy(&bits, &e->float_val, 8);
                out.kind = ConstValue::DOUBLE; out.d = e->float_val; out.raw_bits = bits; set_hint("D"); return true;
            }
            case Expr::BoolLit:
                out.kind = ConstValue::INT; out.i = e->bool_val ? 1 : 0; set_hint("Z"); return true;
            case Expr::StringLit:
                out.kind = ConstValue::STRING; out.s = e->str_val; set_hint("Ljava/lang/String;"); return true;
            case Expr::Unary: {
                if (e->op == "++pre" || e->op == "++post" || e->op == "--pre" || e->op == "--post") return false;
                ConstValue sub; std::string sh;
                if (!eval_const_expr(e->lhs.get(), sub, &sh)) return false;
                if (e->op == "-") {
                    out = sub;
                    if (sub.kind == ConstValue::INT) {
                        out.i = static_cast<int32_t>(0u - static_cast<uint32_t>(sub.i));
                        set_hint("I");
                    } else if (sub.kind == ConstValue::LONG) {
                        out.i = static_cast<int64_t>(0ull - static_cast<uint64_t>(sub.i));
                        set_hint("J");
                    } else if (sub.kind == ConstValue::FLOAT) {
                        float fv = -static_cast<float>(sub.d);
                        uint32_t bits = 0; std::memcpy(&bits, &fv, 4);
                        out.d = static_cast<double>(fv); out.raw_bits = bits; set_hint("F");
                    } else if (sub.kind == ConstValue::DOUBLE) {
                        double dv = -sub.d;
                        uint64_t bits = 0; std::memcpy(&bits, &dv, 8);
                        out.d = dv; out.raw_bits = bits; set_hint("D");
                    } else return false;
                    return true;
                }
                if (e->op == "+") {
                    out = sub;
                    set_hint(sh == "B" || sh == "S" || sh == "C" ? "I" : sh.c_str());
                    return true;
                }
                if (e->op == "~" && (sub.kind == ConstValue::INT || sub.kind == ConstValue::LONG)) {
                    out = sub;
                    out.i = (sub.kind == ConstValue::INT) ? static_cast<int32_t>(~static_cast<uint32_t>(sub.i))
                                                          : static_cast<int64_t>(~static_cast<uint64_t>(sub.i));
                    set_hint(sub.kind == ConstValue::INT ? "I" : "J");
                    return true;
                }
                if (e->op == "!" && sub.kind == ConstValue::INT) {
                    out.kind = ConstValue::INT; out.i = sub.i ? 0 : 1; set_hint("Z"); return true;
                }
                return false;
            }
            case Expr::Cast: {
                if (e->type_ref.array_dims > 0) return false;
                ConstValue sub;
                if (!eval_const_expr(e->lhs.get(), sub)) return false;
                const std::string& tn = e->type_ref.name;
                std::string td;
                if (tn == "byte") td = "B";
                else if (tn == "short") td = "S";
                else if (tn == "char") td = "C";
                else if (tn == "int") td = "I";
                else if (tn == "long") td = "J";
                else if (tn == "float") td = "F";
                else if (tn == "double") td = "D";
                else if (tn == "boolean") td = "Z";
                else if (tn == "String" || tn == "java.lang.String") td = "Ljava/lang/String;";
                else return false;
                if (sub.kind == ConstValue::FLOAT || sub.kind == ConstValue::DOUBLE) {
                    int32_t iv = float_to_jint(sub.d);
                    if (td == "I") { out.kind = ConstValue::INT; out.i = iv; set_hint("I"); return true; }
                    if (td == "B") { out.kind = ConstValue::INT; out.i = static_cast<int8_t>(iv); set_hint("B"); return true; }
                    if (td == "S") { out.kind = ConstValue::INT; out.i = static_cast<int16_t>(iv); set_hint("S"); return true; }
                    if (td == "C") { out.kind = ConstValue::INT; out.i = static_cast<uint16_t>(iv); set_hint("C"); return true; }
                    if (td == "J") { out.kind = ConstValue::LONG; out.i = float_to_jlong(sub.d); set_hint("J"); return true; }
                }
                if (coerce_const_to_desc(sub, td, out)) { set_hint(td.c_str()); return true; }
                return false;
            }
            case Expr::Ternary: {
                ConstValue c;
                if (!eval_const_expr(e->lhs.get(), c) || c.kind != ConstValue::INT) return false;
                // Only fold if BOTH branches are compile-time constants? Actually JLS constant expr requires all three,
                // and for dead-branch elimination codegen already handles `if (c)` / `c ? a : b`.
                return eval_const_expr(c.i ? e->rhs.get() : e->third.get(), out, out_prim_hint);
            }
            case Expr::Binary: {
                if (e->op == "&&") {
                    ConstValue a, b;
                    if (!eval_const_expr(e->lhs.get(), a) || a.kind != ConstValue::INT) return false;
                    if (!a.i) { out.kind = ConstValue::INT; out.i = 0; set_hint("Z"); return true; }
                    if (!eval_const_expr(e->rhs.get(), b) || b.kind != ConstValue::INT) return false;
                    out.kind = ConstValue::INT; out.i = b.i ? 1 : 0; set_hint("Z"); return true;
                }
                if (e->op == "||") {
                    ConstValue a, b;
                    if (!eval_const_expr(e->lhs.get(), a) || a.kind != ConstValue::INT) return false;
                    if (a.i) { out.kind = ConstValue::INT; out.i = 1; set_hint("Z"); return true; }
                    if (!eval_const_expr(e->rhs.get(), b) || b.kind != ConstValue::INT) return false;
                    out.kind = ConstValue::INT; out.i = b.i ? 1 : 0; set_hint("Z"); return true;
                }
                ConstValue a, b; std::string ha, hb;
                if (!eval_const_expr(e->lhs.get(), a, &ha) || !eval_const_expr(e->rhs.get(), b, &hb)) return false;
                if (e->op == "+" && (a.kind == ConstValue::STRING || b.kind == ConstValue::STRING)) {
                    auto to_s = [](const ConstValue& v, const std::string& h, const Expr* node, std::string& dst) -> bool {
                        if (v.kind == ConstValue::STRING) { dst += v.s; return true; }
                        std::string td = !h.empty() ? h : node->type_desc;
                        if (v.kind == ConstValue::INT) {
                            if (td == "Z") { dst += (v.i ? "true" : "false"); return true; }
                            if (td == "C") { append_utf8_cp(dst, static_cast<uint16_t>(v.i)); return true; }
                            dst += std::to_string(static_cast<int32_t>(v.i)); return true;
                        }
                        if (v.kind == ConstValue::LONG) { dst += std::to_string(v.i); return true; }
                        // Skip float/double string-concat folding so Java's exact Double.toString() applies
                        return false;
                    };
                    std::string s;
                    if (!to_s(a, ha, e->lhs.get(), s) || !to_s(b, hb, e->rhs.get(), s)) return false;
                    out.kind = ConstValue::STRING; out.s = std::move(s); set_hint("Ljava/lang/String;"); return true;
                }
                if (a.kind == ConstValue::STRING || b.kind == ConstValue::STRING) return false;
                bool is_fp = (a.kind == ConstValue::FLOAT || a.kind == ConstValue::DOUBLE ||
                              b.kind == ConstValue::FLOAT || b.kind == ConstValue::DOUBLE);
                if (is_fp) {
                    bool is_dbl = (a.kind == ConstValue::DOUBLE || b.kind == ConstValue::DOUBLE);
                    double dx = (a.kind == ConstValue::FLOAT || a.kind == ConstValue::DOUBLE) ? a.d : double(a.i);
                    double dy = (b.kind == ConstValue::FLOAT || b.kind == ConstValue::DOUBLE) ? b.d : double(b.i);
                    if (is_dbl) {
                        double r = 0.0;
                        if (e->op == "+") r = dx + dy;
                        else if (e->op == "-") r = dx - dy;
                        else if (e->op == "*") r = dx * dy;
                        else if (e->op == "/") r = dx / dy;
                        else if (e->op == "%") r = std::fmod(dx, dy);
                        else if (e->op == "==") { out.kind = ConstValue::INT; out.i = (dx == dy); set_hint("Z"); return true; }
                        else if (e->op == "!=") { out.kind = ConstValue::INT; out.i = (dx != dy); set_hint("Z"); return true; }
                        else if (e->op == "<") { out.kind = ConstValue::INT; out.i = (dx < dy); set_hint("Z"); return true; }
                        else if (e->op == "<=") { out.kind = ConstValue::INT; out.i = (dx <= dy); set_hint("Z"); return true; }
                        else if (e->op == ">") { out.kind = ConstValue::INT; out.i = (dx > dy); set_hint("Z"); return true; }
                        else if (e->op == ">=") { out.kind = ConstValue::INT; out.i = (dx >= dy); set_hint("Z"); return true; }
                        else return false;
                        return coerce_const_to_desc([&]{ ConstValue t; t.kind = ConstValue::DOUBLE; t.d = r; return t; }(), "D", out) && (set_hint("D"), true);
                    } else {
                        float fx = static_cast<float>(dx), fy = static_cast<float>(dy), r = 0.0f;
                        if (e->op == "+") r = fx + fy;
                        else if (e->op == "-") r = fx - fy;
                        else if (e->op == "*") r = fx * fy;
                        else if (e->op == "/") r = fx / fy;
                        else if (e->op == "%") r = std::fmod(fx, fy);
                        else if (e->op == "==") { out.kind = ConstValue::INT; out.i = (fx == fy); set_hint("Z"); return true; }
                        else if (e->op == "!=") { out.kind = ConstValue::INT; out.i = (fx != fy); set_hint("Z"); return true; }
                        else if (e->op == "<") { out.kind = ConstValue::INT; out.i = (fx < fy); set_hint("Z"); return true; }
                        else if (e->op == "<=") { out.kind = ConstValue::INT; out.i = (fx <= fy); set_hint("Z"); return true; }
                        else if (e->op == ">") { out.kind = ConstValue::INT; out.i = (fx > fy); set_hint("Z"); return true; }
                        else if (e->op == ">=") { out.kind = ConstValue::INT; out.i = (fx >= fy); set_hint("Z"); return true; }
                        else return false;
                        return coerce_const_to_desc([&]{ ConstValue t; t.kind = ConstValue::FLOAT; t.d = r; return t; }(), "F", out) && (set_hint("F"), true);
                    }
                }
                if ((a.kind == ConstValue::INT || a.kind == ConstValue::LONG) &&
                    (b.kind == ConstValue::INT || b.kind == ConstValue::LONG)) {
                    bool is_shift = (e->op == "<<" || e->op == ">>" || e->op == ">>>");
                    bool is_long = is_shift ? (a.kind == ConstValue::LONG)
                                            : (a.kind == ConstValue::LONG || b.kind == ConstValue::LONG);
                    int64_t x = is_long ? a.i : static_cast<int32_t>(a.i);
                    int64_t y = is_long ? b.i : static_cast<int32_t>(b.i);
                    if (e->op == "==" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                        out.kind = ConstValue::INT;
                        if (e->op == "==") out.i = (x == y);
                        else if (e->op == "!=") out.i = (x != y);
                        else if (e->op == "<") out.i = (x < y);
                        else if (e->op == "<=") out.i = (x <= y);
                        else if (e->op == ">") out.i = (x > y);
                        else out.i = (x >= y);
                        set_hint("Z");
                        return true;
                    }
                    out.kind = is_long ? ConstValue::LONG : ConstValue::INT;
                    bool both_bool = (ha == "Z" && hb == "Z");
                    if (is_long) {
                        uint64_t ux = static_cast<uint64_t>(x), uy = static_cast<uint64_t>(y);
                        if (e->op == "+") out.i = static_cast<int64_t>(ux + uy);
                        else if (e->op == "-") out.i = static_cast<int64_t>(ux - uy);
                        else if (e->op == "*") out.i = static_cast<int64_t>(ux * uy);
                        else if (e->op == "/") {
                            if (y == 0) return false;
                            out.i = (x == std::numeric_limits<int64_t>::min() && y == -1) ? x : (x / y);
                        } else if (e->op == "%") {
                            if (y == 0) return false;
                            out.i = (x == std::numeric_limits<int64_t>::min() && y == -1) ? 0 : (x % y);
                        } else if (e->op == "|") out.i = x | y;
                        else if (e->op == "&") out.i = x & y;
                        else if (e->op == "^") out.i = x ^ y;
                        else if (e->op == "<<") out.i = static_cast<int64_t>(ux << (b.i & 63));
                        else if (e->op == ">>") out.i = x >> (b.i & 63);
                        else if (e->op == ">>>") out.i = static_cast<int64_t>(ux >> (b.i & 63));
                        else return false;
                        set_hint("J");
                    } else {
                        int32_t ix = static_cast<int32_t>(x), iy = static_cast<int32_t>(y);
                        uint32_t ux = static_cast<uint32_t>(ix), uy = static_cast<uint32_t>(iy);
                        if (e->op == "+") out.i = static_cast<int32_t>(ux + uy);
                        else if (e->op == "-") out.i = static_cast<int32_t>(ux - uy);
                        else if (e->op == "*") out.i = static_cast<int32_t>(ux * uy);
                        else if (e->op == "/") {
                            if (iy == 0) return false;
                            out.i = (ix == std::numeric_limits<int32_t>::min() && iy == -1) ? ix : (ix / iy);
                        } else if (e->op == "%") {
                            if (iy == 0) return false;
                            out.i = (ix == std::numeric_limits<int32_t>::min() && iy == -1) ? 0 : (ix % iy);
                        } else if (e->op == "|") out.i = ix | iy;
                        else if (e->op == "&") out.i = ix & iy;
                        else if (e->op == "^") out.i = ix ^ iy;
                        else if (e->op == "<<") out.i = static_cast<int32_t>(ux << (b.i & 31));
                        else if (e->op == ">>") out.i = ix >> (b.i & 31);
                        else if (e->op == ">>>") out.i = static_cast<int32_t>(ux >> (b.i & 31));
                        else return false;
                        set_hint((both_bool && (e->op == "&" || e->op == "|" || e->op == "^")) ? "Z" : "I");
                    }
                    return true;
                }
                return false;
            }
            case Expr::Ident: {
                // Check final local constant first
                for (auto sit = scopes_.rbegin(); sit != scopes_.rend(); ++sit) {
                    for (auto vit = sit->rbegin(); vit != sit->rend(); ++vit) {
                        if (vit->name == e->name) {
                            if (vit->const_val.kind != ConstValue::NONE) {
                                out = vit->const_val;
                                if (out_prim_hint) *out_prim_hint = vit->desc;
                                return true;
                            }
                            return false;
                        }
                    }
                }
                // Look up static final constant in current/enclosing classes (incl. in-progress Pass 2 constants)
                for (auto it = class_stack_.rbegin(); it != class_stack_.rend(); ++it) {
                    std::string pk = (*it)->internal_name + '\0' + e->name;
                    auto pit = in_progress_consts_.find(pk);
                    if (pit != in_progress_consts_.end()) {
                        out = pit->second;
                        if (out_prim_hint) *out_prim_hint = e->type_desc;
                        return true;
                    }
                    auto hit = cached_find_field((*it)->internal_name, e->name);
                    if (hit.field) {
                        if ((hit.field->access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL) &&
                            hit.field->const_value.kind != ConstValue::NONE) {
                            out = hit.field->const_value;
                            if (out_prim_hint) *out_prim_hint = hit.field->descriptor;
                            return true;
                        }
                        return false;
                    }
                }
                if (cur_cu_) {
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
                            auto hit = cached_find_field(cls, e->name);
                            if (hit.field && (hit.field->access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL) &&
                                hit.field->const_value.kind != ConstValue::NONE) {
                                out = hit.field->const_value;
                                if (out_prim_hint) *out_prim_hint = hit.field->descriptor;
                                return true;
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
                        std::string pk = cls + '\0' + e->name;
                        auto pit = in_progress_consts_.find(pk);
                        if (pit != in_progress_consts_.end()) {
                            out = pit->second;
                            if (out_prim_hint) *out_prim_hint = e->type_desc;
                            return true;
                        }
                        auto hit = cached_find_field(cls, e->name);
                        if (hit.field && (hit.field->access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL) &&
                            hit.field->const_value.kind != ConstValue::NONE) {
                            out = hit.field->const_value;
                            if (out_prim_hint) *out_prim_hint = hit.field->descriptor;
                            return true;
                        }
                    }
                }
                return false;
            }
            default: return false;
        }
    }

    static uint8_t detect_known_external_retention(const std::string& internal_name) {
        if (internal_name == "java/lang/Override" ||
            internal_name == "java/lang/SuppressWarnings" ||
            internal_name == "java/lang/annotation/Native") {
            return 0; // SOURCE
        }
        if (internal_name == "java/lang/Deprecated" ||
            internal_name == "java/lang/FunctionalInterface" ||
            internal_name == "java/lang/SafeVarargs" ||
            starts_with(internal_name, "java/lang/annotation/") ||
            starts_with(internal_name, "org/junit/") ||
            internal_name == "org/godotengine/godot/plugin/UsedByGodot" ||
            internal_name == "UsedByGodot" ||
            internal_name == "android/webkit/JavascriptInterface" ||
            internal_name == "javax/inject/Inject" ||
            internal_name == "jakarta/inject/Inject" ||
            internal_name == "kotlin/Metadata" ||
            internal_name == "kotlinx/serialization/Serializable" ||
            internal_name == "kotlinx/serialization/SerialName") {
            return 2; // RUNTIME
        }
        return 1; // CLASS (JVM default when @Retention is omitted)
    }

    uint8_t extract_retention_policy(const ClassDecl* cls) const {
        for (const auto& a : cls->annotations) {
            if (a.name == "Retention" || a.name == "java.lang.annotation.Retention") {
                for (const auto& kv : a.elements) {
                    if (kv.first == "value" && kv.second.kind == AnnoValue::ExprVal && kv.second.expr) {
                        std::string nm = expr_chain_to_name(kv.second.expr.get());
                        if (ends_with(nm, "SOURCE")) return 0;
                        if (ends_with(nm, "RUNTIME")) return 2;
                        if (ends_with(nm, "CLASS")) return 1;
                    }
                }
            }
        }
        return 1; // CLASS
    }

    void resolve_anno_value(AnnoValue& av) {
        if (av.kind == AnnoValue::AnnotationVal && av.nested) {
            resolve_annotation(*av.nested);
        } else if (av.kind == AnnoValue::ArrayVal) {
            for (auto& el : av.array) resolve_anno_value(el);
        } else if (av.kind == AnnoValue::ExprVal && av.expr) {
            analyze_expr(av.expr.get());
            ConstValue cv;
            if (eval_const_expr(av.expr.get(), cv)) av.expr->const_val = cv;
        }
    }

    void resolve_annotation(Annotation& a) {
        std::string iname = resolve_class_name(a.name);
        a.resolved_desc = "L" + iname + ";";
        auto it = local_anno_retention_.find(iname);
        if (it != local_anno_retention_.end()) a.retention = it->second;
        else a.retention = detect_known_external_retention(iname);
        for (auto& kv : a.elements) resolve_anno_value(kv.second);
    }

    void resolve_class_signatures(ClassDecl* cls) {
        class_stack_.push_back(cls);
        if (cls->top_level_internal.empty()) cls->top_level_internal = cls->internal_name;

        if (cls->kind == ClassDecl::Annotation) {
            local_anno_retention_[cls->internal_name] = extract_retention_policy(cls);
        }

        if (cls->kind == ClassDecl::Enum) {
            cls->super_internal = "java/lang/Enum";
            bool any_body = false;
            for (const auto& ec : cls->enum_constants) if (ec.body) { any_body = true; break; }
            bool any_abstract = false;
            for (const auto& m : cls->methods) if (m.access_flags & ACC_ABSTRACT) { any_abstract = true; break; }
            if (any_abstract) cls->access_flags |= ACC_ABSTRACT;
            else if (!any_body) cls->access_flags |= ACC_FINAL;
        } else if (cls->kind == ClassDecl::Record) {
            cls->super_internal = cp_.has_class("java/lang/Record") ? "java/lang/Record" : "java/lang/Object";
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
        for (auto& pt : cls->permitted_types) {
            cls->permitted_internals.push_back(resolve_class_name(pt.name));
        }
        if (cls->kind == ClassDecl::Record) {
            for (auto& rc : cls->record_components) resolve_type_desc(rc.type);
            // Synthesize canonical constructor if none with matching parameter descriptors exists
            std::string canon_desc = "(";
            for (const auto& rc : cls->record_components) canon_desc += rc.type.resolved_desc;
            canon_desc += ")V";
            bool has_canon = false;
            for (auto& m : cls->methods) {
                if (!m.is_constructor) continue;
                std::string d = "(";
                for (auto& p : m.params) d += resolve_type_desc(p.type);
                d += ")V";
                if (d == canon_desc) { has_canon = true; break; }
            }
            if (!has_canon) {
                MethodDecl ctor;
                ctor.access_flags = (cls->access_flags & ACC_PUBLIC) ? ACC_PUBLIC :
                                    (cls->access_flags & ACC_PROTECTED) ? ACC_PROTECTED :
                                    (cls->access_flags & ACC_PRIVATE) ? ACC_PRIVATE : ACC_PUBLIC;
                if (rc_has_varargs(cls->record_components)) ctor.access_flags |= ACC_VARARGS;
                ctor.is_constructor = true;
                ctor.name = "<init>";
                ctor.return_type.name = "void";
                ctor.params = cls->record_components;
                ctor.body = std::make_unique<Stmt>();
                ctor.body->kind = Stmt::Block;
                ctor.line = cls->line;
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

        // Enum constants as fields + values() / valueOf(String) + ordinal table
        if (cls->kind == ClassDecl::Enum) {
            std::string self_desc = "L" + cls->internal_name + ";";
            auto& ord_map = local_enum_ordinals_[cls->internal_name];
            int ord = 0;
            for (const auto& ec : cls->enum_constants) {
                cs.fields.push_back({ACC_PUBLIC | ACC_STATIC | ACC_FINAL | ACC_ENUM, ec.name, self_desc, {}});
                ord_map[ec.name] = ord++;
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
                if (!fd.type.type_args.empty()) {
                    field_generic_types_[cls->internal_name + '\0' + vd.name] = fd.type;
                }
                FieldSummary fs;
                fs.access_flags = fd.access_flags;
                fs.name = vd.name;
                fs.descriptor = fdesc;
                if ((fd.access_flags & ACC_STATIC) && (fd.access_flags & ACC_FINAL) && vd.init) {
                    if (is_primitive_desc(fdesc) || fdesc == "Ljava/lang/String;") {
                        ConstValue raw_cv, coerced;
                        if (eval_const_expr(vd.init.get(), raw_cv) && coerce_const_to_desc(raw_cv, fdesc, coerced)) {
                            fs.const_value = coerced;
                            in_progress_consts_[cls->internal_name + '\0' + vd.name] = coerced;
                        }
                    }
                }
                cs.fields.push_back(std::move(fs));
            }
        }

        // Methods
        bool rec_has_equals = false, rec_has_hash = false, rec_has_to_string = false;
        bool enum_has_body = false;
        if (cls->kind == ClassDecl::Enum) {
            for (const auto& ec : cls->enum_constants) if (ec.body) { enum_has_body = true; break; }
        }
        for (auto& md : cls->methods) {
            if (cls->kind == ClassDecl::Enum && md.is_constructor && enum_has_body) {
                // Allow synthetic enum-constant subclasses to invoke enum constructor
                md.access_flags &= static_cast<uint16_t>(~ACC_PRIVATE);
            }
            method_tparams_ = md.type_params;
            method_tparam_bounds_ = md.type_param_bounds;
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
            if (cls->kind == ClassDecl::Record) {
                if (md.name == "equals" && desc == "(Ljava/lang/Object;)Z") rec_has_equals = true;
                if (md.name == "hashCode" && desc == "()I") rec_has_hash = true;
                if (md.name == "toString" && desc == "()Ljava/lang/String;") rec_has_to_string = true;
            }
            method_tparams_.clear();
            method_tparam_bounds_.clear();
        }
        if (cls->kind == ClassDecl::Record) {
            if (!rec_has_equals) cs.methods.push_back({ACC_PUBLIC, "equals", "(Ljava/lang/Object;)Z"});
            if (!rec_has_hash) cs.methods.push_back({ACC_PUBLIC, "hashCode", "()I"});
            if (!rec_has_to_string) cs.methods.push_back({ACC_PUBLIC, "toString", "()Ljava/lang/String;"});
        }

        for (auto& nested : cls->nested_classes) {
            cs.inner_classes.push_back(nested->internal_name);
        }

        register_cls(std::move(cs));

        for (auto& nested : cls->nested_classes) {
            resolve_class_signatures(nested.get());
        }

        class_stack_.pop_back();
    }

    bool desc_is_subtype(const std::string& sub, const std::string& sup) const {
        if (sub == sup) return true;
        if (is_ref_desc(sub) && is_ref_desc(sup)) {
            if (sup == "Ljava/lang/Object;") return true;
            if (sub[0] == 'L' && sup[0] == 'L') {
                return cached_is_subtype(descriptor_to_internal(sub), descriptor_to_internal(sup));
            }
            if (sub[0] == '[' && sup[0] == '[') return desc_is_subtype(sub.substr(1), sup.substr(1));
        }
        return false;
    }

    void generate_bridges_for(ClassDecl* cls) {
        if (!cls || cls->kind == ClassDecl::Interface || cls->kind == ClassDecl::Annotation) return;
        std::unordered_set<std::string> declared;
        for (const auto& m : cls->methods) {
            declared.insert(m.name + '\0' + m.resolved_desc);
        }
        std::vector<MethodDecl> bridges;
        auto check_super = [&](const MethodDecl& m, const std::string& m_ret,
                               const std::vector<std::string>& m_params,
                               const std::string& sup_name) {
            if (sup_name.empty()) return;
            if (sup_name == "java/lang/Object" &&
                m.name != "clone" && m.name != "equals" && m.name != "hashCode" &&
                m.name != "toString" && m.name != "finalize") {
                return;
            }
            const auto& hits = cached_find_methods(sup_name, m.name);
            for (const auto& h : hits) {
                uint16_t sf = h.method->access_flags;
                if (sf & (ACC_STATIC | ACC_PRIVATE | ACC_FINAL)) continue;
                if (h.method->descriptor == m.resolved_desc) continue;
                std::string key = m.name + '\0' + h.method->descriptor;
                if (declared.count(key)) continue;
                auto s_params = parse_method_param_descs(h.method->descriptor);
                if (s_params.size() != m_params.size()) continue;
                std::string s_ret = parse_method_return_desc(h.method->descriptor);
                if (!desc_is_subtype(m_ret, s_ret)) continue;
                bool ok = true;
                for (size_t i = 0; i < m_params.size(); ++i) {
                    if (!desc_is_subtype(m_params[i], s_params[i])) { ok = false; break; }
                }
                if (!ok) continue;
                declared.insert(key);
                MethodDecl br;
                br.access_flags = static_cast<uint16_t>((m.access_flags & (ACC_PUBLIC | ACC_PROTECTED)) | ACC_BRIDGE | ACC_SYNTHETIC);
                br.is_bridge = true;
                br.bridge_target_desc = m.resolved_desc;
                br.name = m.name;
                br.resolved_desc = h.method->descriptor;
                br.return_type.resolved_desc = s_ret;
                br.line = m.line;
                bridges.push_back(std::move(br));
            }
        };
        for (const auto& m : cls->methods) {
            if (m.is_constructor || m.is_bridge || m.name == "<clinit>") continue;
            if (m.access_flags & (ACC_STATIC | ACC_PRIVATE | ACC_ABSTRACT)) continue;
            auto m_params = parse_method_param_descs(m.resolved_desc);
            std::string m_ret = parse_method_return_desc(m.resolved_desc);
            check_super(m, m_ret, m_params, cls->super_internal);
            for (const auto& inf : cls->iface_internals) check_super(m, m_ret, m_params, inf);
        }
        if (!bridges.empty()) {
            const ClassSummary* old_cs = cp_.find_class(cls->internal_name);
            ClassSummary updated = old_cs ? *old_cs : ClassSummary{};
            for (auto& br : bridges) {
                updated.methods.push_back({br.access_flags, br.name, br.resolved_desc});
                cls->methods.push_back(std::move(br));
            }
            register_cls(std::move(updated));
        }
    }

    void generate_bridges_recursive(ClassDecl* cls) {
        generate_bridges_for(cls);
        for (auto& nested : cls->nested_classes) generate_bridges_recursive(nested.get());
    }

    // Scope management
    void push_scope() { scopes_.emplace_back(); }
    void pop_scope() { if (!scopes_.empty()) scopes_.pop_back(); }
    void add_local(const std::string& name, const std::string& desc,
                   ConstValue cv = {}, TypeRef gt = {}) {
        if (!scopes_.empty()) {
            scopes_.back().push_back({name, desc, static_cast<int>(class_stack_.size()), std::move(cv), std::move(gt)});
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

    static bool stmt_has_unlabeled_break(const Stmt* s) {
        if (!s) return false;
        switch (s->kind) {
            case Stmt::Break: return s->label.empty();
            case Stmt::Block:
                for (const auto& sub : s->stmts) if (stmt_has_unlabeled_break(sub.get())) return true;
                return false;
            case Stmt::If:
                return stmt_has_unlabeled_break(s->then_stmt.get()) || stmt_has_unlabeled_break(s->else_stmt.get());
            case Stmt::Try:
                if (stmt_has_unlabeled_break(s->then_stmt.get())) return true;
                for (const auto& c : s->catches) if (stmt_has_unlabeled_break(c.body.get())) return true;
                return stmt_has_unlabeled_break(s->else_stmt.get());
            case Stmt::Synchronized:
            case Stmt::Labeled:
                return stmt_has_unlabeled_break(s->then_stmt.get());
            default:
                return false; // nested loops/switches intercept unlabeled break
        }
    }

    void collect_pattern_bindings(const Expr* e, bool when_true,
                                  std::vector<std::pair<std::string, std::string>>& out) const {
        if (!e) return;
        if (e->kind == Expr::InstanceOf && !e->pattern_var.empty() && when_true) {
            std::string td = e->type_ref.resolved_desc.empty() ? "Ljava/lang/Object;" : e->type_ref.resolved_desc;
            out.push_back({e->pattern_var, td});
            return;
        }
        if (e->kind == Expr::Unary && e->op == "!") {
            collect_pattern_bindings(e->lhs.get(), !when_true, out);
            return;
        }
        if (e->kind == Expr::Binary) {
            if (e->op == "&&" && when_true) {
                collect_pattern_bindings(e->lhs.get(), true, out);
                collect_pattern_bindings(e->rhs.get(), true, out);
            } else if (e->op == "||" && !when_true) {
                collect_pattern_bindings(e->lhs.get(), false, out);
                collect_pattern_bindings(e->rhs.get(), false, out);
            }
        }
    }

    void lower_enum_const_body(ClassDecl* enum_cls, EnumConstDecl& ec) {
        std::string parent_in = enum_cls->internal_name;
        int id = ++anon_counters_[parent_in];
        std::string sub_in = parent_in + "$" + std::to_string(id);
        ec.anon_internal_name = sub_in;

        auto sub = std::move(ec.body);
        sub->kind = ClassDecl::Class;
        sub->name = std::to_string(id);
        sub->internal_name = sub_in;
        sub->top_level_internal = enum_cls->top_level_internal;
        sub->access_flags = ACC_FINAL | ACC_SUPER | ACC_ENUM;
        sub->super_internal = parent_in;
        sub->line = ec.line;

        // Match enum constructor matching ec.args.size() + 2
        std::string super_ctor = "(Ljava/lang/String;I)V";
        std::vector<std::string> extra_params;
        for (const auto& m : enum_cls->methods) {
            if (m.is_constructor) {
                auto mp = parse_method_param_descs(m.resolved_desc);
                if (mp.size() == ec.args.size() + 2) {
                    super_ctor = m.resolved_desc;
                    extra_params = mp;
                    break;
                }
            }
        }
        if (extra_params.empty()) {
            extra_params = {"Ljava/lang/String;", "I"};
            for (const auto& a : ec.args) extra_params.push_back(a->type_desc.empty() ? "Ljava/lang/Object;" : a->type_desc);
            super_ctor = "(";
            for (const auto& p : extra_params) super_ctor += p;
            super_ctor += ")V";
        }

        MethodDecl ctor;
        ctor.access_flags = 0;
        ctor.is_constructor = true;
        ctor.name = "<init>";
        ctor.return_type.resolved_desc = "V";
        ctor.resolved_desc = super_ctor;
        ctor.line = ec.line;
        for (size_t i = 0; i < extra_params.size(); ++i) {
            ParamDecl pd;
            pd.name = "$e" + std::to_string(i);
            pd.type.resolved_desc = extra_params[i];
            ctor.params.push_back(std::move(pd));
        }
        ctor.body = std::make_unique<Stmt>();
        ctor.body->kind = Stmt::Block;
        auto es = std::make_unique<Stmt>();
        es->kind = Stmt::ExprStmt; es->line = ec.line;
        auto sc = std::make_unique<Expr>();
        sc->kind = Expr::MethodCall; sc->name = "super"; sc->line = ec.line;
        sc->resolved_owner = parent_in; sc->resolved_desc = super_ctor;
        sc->is_super_call = true; sc->type_desc = "V";
        for (size_t i = 0; i < extra_params.size(); ++i) {
            auto id_e = std::make_unique<Expr>();
            id_e->kind = Expr::Ident; id_e->name = "$e" + std::to_string(i);
            id_e->type_desc = extra_params[i];
            sc->args.push_back(std::move(id_e));
        }
        es->expr = std::move(sc);
        ctor.body->stmts.push_back(std::move(es));
        sub->methods.push_back(std::move(ctor));

        ClassDecl* raw = sub.get();
        ClassSummary cs;
        cs.access_flags = raw->access_flags;
        cs.name = sub_in;
        cs.super_name = parent_in;
        for (auto& fd : raw->fields) {
            resolve_type_desc(fd.type);
            for (auto& vd : fd.vars) {
                TypeRef tmp = fd.type;
                cs.fields.push_back({fd.access_flags, vd.name, resolve_type_desc(tmp, vd.extra_array_dims), {}});
            }
        }
        for (auto& md : raw->methods) {
            if (!md.is_constructor) {
                std::string d = "(";
                for (auto& p : md.params) d += resolve_type_desc(p.type);
                d += ")" + resolve_type_desc(md.return_type);
                md.resolved_desc = d;
            }
            cs.methods.push_back({md.access_flags, md.name, md.resolved_desc});
        }
        register_cls(std::move(cs));
        generate_bridges_for(raw);

        bool saved_static = in_static_context_;
        std::string saved_ret = cur_return_desc_;
        class_stack_.push_back(raw);
        for (auto& md : raw->methods) {
            if (!md.body || md.is_constructor) continue;
            in_static_context_ = (md.access_flags & ACC_STATIC) != 0;
            cur_return_desc_ = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
            push_scope();
            for (const auto& p : md.params) add_local(p.name, p.type.resolved_desc, {}, p.type);
            analyze_stmt(md.body.get());
            pop_scope();
        }
        class_stack_.pop_back();
        in_static_context_ = saved_static;
        cur_return_desc_ = saved_ret;

        all_classes_.push_back({cur_cu_->filename, raw});
        extra_.push_back(std::move(sub));
    }

    void analyze_class_body(ClassDecl* cls) {
        class_stack_.push_back(cls);

        // Resolve class/field/method/param annotations
        for (auto& a : cls->annotations) resolve_annotation(a);

        // Enum constant args & bodies
        if (cls->kind == ClassDecl::Enum) {
            in_static_context_ = true;
            for (auto& ec : cls->enum_constants) {
                for (auto& arg : ec.args) analyze_expr(arg.get());
                if (ec.body) lower_enum_const_body(cls, ec);
            }
        }

        // Field initializers & annotations
        for (auto& fd : cls->fields) {
            for (auto& a : fd.annotations) resolve_annotation(a);
            in_static_context_ = (fd.access_flags & ACC_STATIC) != 0;
            for (auto& vd : fd.vars) {
                if (vd.init) {
                    TypeRef tmp = fd.type;
                    std::string fdesc = resolve_type_desc(tmp, vd.extra_array_dims);
                    analyze_expr(vd.init.get(), fdesc, &fd.type);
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
            for (auto& a : md.annotations) resolve_annotation(a);
            for (auto& p : md.params) {
                for (auto& a : p.annotations) resolve_annotation(a);
            }
            if (md.has_anno_default) resolve_anno_value(md.anno_default);
            if (!md.body) continue;
            method_tparams_ = md.type_params;
            method_tparam_bounds_ = md.type_param_bounds;
            in_static_context_ = (md.access_flags & ACC_STATIC) != 0;
            cur_return_desc_ = md.return_type.resolved_desc.empty() ? "V" : md.return_type.resolved_desc;
            push_scope();
            for (const auto& p : md.params) {
                add_local(p.name, p.type.resolved_desc, {}, p.type);
            }
            analyze_stmt(md.body.get());
            pop_scope();
            method_tparams_.clear();
            method_tparam_bounds_.clear();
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
                return;
            case Stmt::Break:
            case Stmt::Continue:
                if (!s->label.empty()) {
                    bool found = std::find(active_labels_.begin(), active_labels_.end(), s->label) != active_labels_.end();
                    if (!found) {
                        diag_.error(cur_cu_->filename, s->line, s->col > 0 ? s->col : 1,
                                    "undefined label '" + s->label + "'");
                    }
                }
                return;
            case Stmt::Block:
                push_scope();
                local_type_scopes_.emplace_back();
                for (auto& sub : s->stmts) analyze_stmt(sub.get());
                local_type_scopes_.pop_back();
                pop_scope();
                return;
            case Stmt::VarDecl: {
                if (s->var_type.name == "yield" && s->var_type.array_dims == 0 &&
                    !cp_.has_class(resolve_class_name("yield"))) {
                    diag_.error(cur_cu_->filename, s->line, s->col > 0 ? s->col : 1,
                                "yield outside of switch expression");
                    return;
                }
                bool is_var = (s->var_type.name == "var" && s->var_type.array_dims == 0);
                if (!is_var) resolve_type_desc(s->var_type);
                for (auto& vd : s->vars) {
                    std::string vdesc;
                    TypeRef gt = s->var_type;
                    ConstValue lcv;
                    if (is_var) {
                        if (!vd.init) {
                            diag_.error(cur_cu_->filename, s->line, s->col > 0 ? s->col : 1,
                                        "cannot infer type for local variable '" + vd.name + "' without initializer");
                            vdesc = "Ljava/lang/Object;";
                        } else if (vd.init->kind == Expr::NullLit) {
                            diag_.error(cur_cu_->filename, s->line, s->col > 0 ? s->col : 1,
                                        "cannot infer type for local variable '" + vd.name + "' from null initializer");
                            vdesc = "Ljava/lang/Object;";
                        } else {
                            analyze_expr(vd.init.get());
                            vdesc = vd.init->type_desc;
                            if (vdesc.empty() || vdesc == "<null>" || vdesc == "V") vdesc = "Ljava/lang/Object;";
                            s->var_type.resolved_desc = vdesc;
                            auto git = expr_generic_types_.find(vd.init.get());
                            if (git != expr_generic_types_.end()) gt = git->second;
                            else if (vd.init->kind == Expr::NewObj && !vd.init->type_ref.type_args.empty()) gt = vd.init->type_ref;
                        }
                    } else {
                        TypeRef tmp = s->var_type;
                        vdesc = resolve_type_desc(tmp, vd.extra_array_dims);
                        if (vd.init) analyze_expr(vd.init.get(), vdesc, &s->var_type);
                    }
                    if (s->var_final && vd.init && (is_primitive_desc(vdesc) || vdesc == "Ljava/lang/String;")) {
                        ConstValue raw_cv;
                        if (eval_const_expr(vd.init.get(), raw_cv)) {
                            coerce_const_to_desc(raw_cv, vdesc, lcv);
                        }
                    }
                    add_local(vd.name, vdesc, std::move(lcv), std::move(gt));
                }
                return;
            }
            case Stmt::ExprStmt:
                analyze_expr(s->expr.get());
                return;
            case Stmt::If: {
                analyze_expr(s->expr.get(), "Z");
                std::vector<std::pair<std::string, std::string>> true_b, false_b;
                collect_pattern_bindings(s->expr.get(), true, true_b);
                collect_pattern_bindings(s->expr.get(), false, false_b);
                push_scope();
                for (const auto& b : true_b) add_local(b.first, b.second);
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                if (s->else_stmt) {
                    push_scope();
                    for (const auto& b : false_b) add_local(b.first, b.second);
                    analyze_stmt(s->else_stmt.get());
                    pop_scope();
                }
                bool then_abrupt = stmt_completes_abruptly(s->then_stmt.get());
                bool else_abrupt = s->else_stmt && stmt_completes_abruptly(s->else_stmt.get());
                if (then_abrupt && !else_abrupt) {
                    for (const auto& b : false_b) add_local(b.first, b.second);
                } else if (else_abrupt && !then_abrupt) {
                    for (const auto& b : true_b) add_local(b.first, b.second);
                }
                return;
            }
            case Stmt::While: {
                analyze_expr(s->expr.get(), "Z");
                std::vector<std::pair<std::string, std::string>> true_b, false_b;
                collect_pattern_bindings(s->expr.get(), true, true_b);
                collect_pattern_bindings(s->expr.get(), false, false_b);
                push_scope();
                for (const auto& b : true_b) add_local(b.first, b.second);
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                if (!false_b.empty() && !stmt_has_unlabeled_break(s->then_stmt.get())) {
                    for (const auto& b : false_b) add_local(b.first, b.second);
                }
                return;
            }
            case Stmt::DoWhile: {
                analyze_stmt(s->then_stmt.get());
                analyze_expr(s->expr.get(), "Z");
                std::vector<std::pair<std::string, std::string>> false_b;
                collect_pattern_bindings(s->expr.get(), false, false_b);
                if (!false_b.empty() && !stmt_has_unlabeled_break(s->then_stmt.get())) {
                    for (const auto& b : false_b) add_local(b.first, b.second);
                }
                return;
            }
            case Stmt::For: {
                push_scope();
                if (s->init_stmt) analyze_stmt(s->init_stmt.get());
                std::vector<std::pair<std::string, std::string>> true_b, false_b;
                if (s->expr) {
                    analyze_expr(s->expr.get(), "Z");
                    collect_pattern_bindings(s->expr.get(), true, true_b);
                    collect_pattern_bindings(s->expr.get(), false, false_b);
                }
                push_scope();
                for (const auto& b : true_b) add_local(b.first, b.second);
                for (auto& u : s->for_updates) analyze_expr(u.get());
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                pop_scope();
                if (!false_b.empty() && !stmt_has_unlabeled_break(s->then_stmt.get())) {
                    for (const auto& b : false_b) add_local(b.first, b.second);
                }
                return;
            }
            case Stmt::ForEach: {
                push_scope();
                analyze_expr(s->expr.get());
                std::string vdesc;
                TypeRef vgt = s->var_type;
                if (s->var_type.name == "var") {
                    if (!s->expr->type_desc.empty() && s->expr->type_desc[0] == '[') {
                        vdesc = s->expr->type_desc.substr(1);
                    } else {
                        vdesc = "Ljava/lang/Object;";
                        auto git = expr_generic_types_.find(s->expr.get());
                        if (git != expr_generic_types_.end() && !git->second.type_args.empty()) {
                            TypeRef elem = git->second.type_args[0];
                            vdesc = resolve_type_desc(elem);
                            vgt = elem;
                        }
                    }
                    s->var_type.resolved_desc = vdesc;
                } else {
                    vdesc = resolve_type_desc(s->var_type);
                }
                if (!s->vars.empty()) add_local(s->vars[0].name, vdesc, {}, vgt);
                analyze_stmt(s->then_stmt.get());
                pop_scope();
                return;
            }
            case Stmt::Switch: {
                analyze_expr(s->expr.get());
                analyze_switch_groups(s->expr->type_desc, s->switch_groups, s->line, s->col, false);
                return;
            }
            case Stmt::Yield: {
                if (switch_expr_stack_.empty()) {
                    diag_.error(cur_cu_->filename, s->line, s->col > 0 ? s->col : 1,
                                "yield outside of switch expression");
                    return;
                }
                if (s->expr) {
                    auto& ctx = switch_expr_stack_.back();
                    analyze_expr(s->expr.get(), ctx.expected_desc);
                    ctx.yielded_descs.push_back(s->expr->type_desc);
                }
                return;
            }
            case Stmt::Return:
                if (s->expr) analyze_expr(s->expr.get(), cur_return_desc_, has_cur_return_gt_ ? &cur_return_gt_ : nullptr);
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
                if (ClassDecl* cc = cur_class()) cc->uses_assert = true;
                analyze_expr(s->expr.get(), "Z");
                if (s->expr2) analyze_expr(s->expr2.get());
                return;
            case Stmt::Labeled:
                active_labels_.push_back(s->label);
                analyze_stmt(s->then_stmt.get());
                active_labels_.pop_back();
                return;
            case Stmt::LocalClass: {
                if (!s->local_class) return;
                ClassDecl* lc = s->local_class.get();
                std::string parent_in = cur_class()->internal_name;
                int id = ++anon_counters_[parent_in];
                std::string iname = parent_in + "$" + std::to_string(id) + lc->name;
                if (!local_type_scopes_.empty()) {
                    local_type_scopes_.back()[lc->name] = iname;
                }
                bool is_stat = in_static_context_ || lc->kind == ClassDecl::Record ||
                               lc->kind == ClassDecl::Interface || lc->kind == ClassDecl::Enum;
                if (is_stat) lc->access_flags |= ACC_STATIC;
                register_skeleton(*cur_cu_, lc, iname,
                                  is_stat ? "" : parent_in, cur_class()->top_level_internal);
                resolve_class_signatures(lc);
                generate_bridges_for(lc);
                bool saved_static = in_static_context_;
                std::string saved_ret = cur_return_desc_;
                capture_stack_.push_back({static_cast<int>(class_stack_.size()) + 1, {}, false});
                analyze_class_body(lc);
                CaptureCtx cap = std::move(capture_stack_.back());
                capture_stack_.pop_back();
                in_static_context_ = saved_static;
                cur_return_desc_ = saved_ret;
                if (!cap.captured.empty()) {
                    lc->captured_locals = cap.captured;
                    const ClassSummary* old_cs = cp_.find_class(iname);
                    ClassSummary updated = old_cs ? *old_cs : ClassSummary{};
                    for (const auto& cv : lc->captured_locals) {
                        updated.fields.push_back({ACC_FINAL | ACC_SYNTHETIC, "val$" + cv.first, cv.second, {}});
                    }
                    std::string cap_prefix;
                    for (const auto& cv : lc->captured_locals) cap_prefix += cv.second;
                    size_t insert_at = 1;
                    if (lc->captures_outer_this && !lc->outer_internal.empty()) {
                        insert_at += 2 + lc->outer_internal.size();
                    }
                    for (auto& md : lc->methods) {
                        if (md.is_constructor && insert_at <= md.resolved_desc.size()) {
                            std::string old_d = md.resolved_desc;
                            md.resolved_desc.insert(insert_at, cap_prefix);
                            for (auto& ms : updated.methods) {
                                if (ms.name == "<init>" && ms.descriptor == old_d) {
                                    ms.descriptor = md.resolved_desc;
                                    break;
                                }
                            }
                        }
                    }
                    register_cls(std::move(updated));
                }
                return;
            }
        }
    }

    bool analyze_switch_groups(const std::string& sel_desc, std::vector<SwitchGroup>& groups,
                               int line, int col, bool /*is_expr*/) {
        std::string unboxed = is_ref_desc(sel_desc) ? unbox_prim_desc(descriptor_to_internal(sel_desc)) : "";
        bool is_enum = is_ref_desc(sel_desc) && sel_desc != "Ljava/lang/String;" && unboxed.empty();
        std::string enum_cls = is_enum ? descriptor_to_internal(sel_desc) : "";
        auto ord_it = is_enum ? local_enum_ordinals_.find(enum_cls) : local_enum_ordinals_.end();
        bool has_default = false;
        int default_count = 0;
        for (auto& g : groups) {
            if (g.is_default) {
                has_default = true;
                if (++default_count > 1) {
                    diag_.error(cur_cu_->filename, line, col > 0 ? col : 1, "duplicate default label");
                }
            }
            for (auto& lbl : g.case_labels) {
                if (is_enum && lbl->kind == Expr::Ident) {
                    if (cached_find_field(enum_cls, lbl->name).field) {
                        lbl->resolved_owner = enum_cls;
                        lbl->resolved_desc = sel_desc;
                        lbl->type_desc = sel_desc;
                        lbl->is_static_member = true;
                        if (ord_it != local_enum_ordinals_.end()) {
                            auto oit = ord_it->second.find(lbl->name);
                            if (oit != ord_it->second.end()) lbl->enum_ordinal = oit->second;
                        }
                        continue;
                    }
                }
                analyze_expr(lbl.get(), unboxed.empty() ? sel_desc : unboxed);
                ConstValue cv;
                if (eval_const_expr(lbl.get(), cv)) lbl->const_val = cv;
            }
            push_scope();
            for (auto& st : g.stmts) analyze_stmt(st.get());
            pop_scope();
        }
        return has_default;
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
                if (cached_find_field((*it)->internal_name, e->name).field) return "";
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
        if (starts_with(arg, "<lambda")) {
            if (!is_ref_desc(param) || param[0] == '[') return -1;
            std::string p_in = descriptor_to_internal(param);
            if (const ClassSummary* pcs = cp_.find_class(p_in)) {
                if (!(pcs->access_flags & ACC_INTERFACE)) return -1;
            }
            if (arg.size() > 8 && arg[7] == ':') {
                int arity = std::atoi(arg.c_str() + 8);
                std::string sn, sd;
                if (find_sam_method(p_in, sn, sd)) {
                    int sam_n = static_cast<int>(cached_param_descs(sd).size());
                    if (sam_n != arity) return -1;
                }
            }
            return 1;
        }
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
                if (cached_is_subtype(descriptor_to_internal(arg), descriptor_to_internal(param))) return 1;
                // Lenient for erased generics when arg is Object
                if (arg == "Ljava/lang/Object;") return 2;
            }
            return -1;
        }
        // Boxing / unboxing
        if (is_primitive_desc(arg) && is_ref_desc(param)) {
            std::string box = box_type_internal(arg);
            if (!box.empty() && cached_is_subtype(box, descriptor_to_internal(param))) return 2;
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
        bool is_private = false;
        bool is_varargs = false;
        std::string varargs_elem;
        int fixed_count = 0;
    };

    ResolvedCall resolve_overload(const std::string& owner_internal,
                                  const std::string& name,
                                  const std::vector<std::string>& arg_descs,
                                  bool require_static = false,
                                  bool require_instance = false) const {
        const auto& hits = cached_find_methods(owner_internal, name);
        ResolvedCall best;
        int best_phase = 999;
        int best_score = 999999;
        bool best_is_iface = true;
        std::vector<std::string> best_params;

        for (const auto& h : hits) {
            bool is_st = (h.method->access_flags & ACC_STATIC) != 0;
            if (require_static && !is_st) continue;
            if (require_instance && is_st) continue;
            // Skip synthetic bridge methods during overload resolution (prefer the real target)
            if ((h.method->access_flags & ACC_BRIDGE) != 0 && hits.size() > 1) continue;
            const auto& params = cached_param_descs(h.method->descriptor);
            bool is_va = (h.method->access_flags & ACC_VARARGS) != 0 && !params.empty() && !params.back().empty() && params.back()[0] == '[';
            bool is_iface = (h.owner->access_flags & ACC_INTERFACE) != 0;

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
                    // Prefer narrower primitive type on widening (e.g., byte -> short -> int -> long -> float -> double)
                    if (m == 1 && is_primitive_desc(arg_descs[i]) && is_primitive_desc(params[i])) {
                        score += prim_rank(params[i]);
                    }
                    // Prefer more specific types over Object
                    if (params[i] == "Ljava/lang/Object;" && arg_descs[i] != "Ljava/lang/Object;") score += 5;
                }
                if (ok) {
                    bool better = (max_p < best_phase) || (max_p == best_phase && score < best_score);
                    if (!better && max_p == best_phase && score == best_score && !best_params.empty()) {
                        int spec = 0;
                        for (size_t i = 0; i < params.size() && i < best_params.size(); ++i) {
                            if (params[i] != best_params[i] && is_ref_desc(params[i]) && is_ref_desc(best_params[i])) {
                                if (cached_is_subtype(descriptor_to_internal(params[i]), descriptor_to_internal(best_params[i]))) ++spec;
                                else if (cached_is_subtype(descriptor_to_internal(best_params[i]), descriptor_to_internal(params[i]))) --spec;
                            }
                        }
                        if (spec > 0) better = true;
                        else if (spec == 0 && !is_iface && best_is_iface) better = true;
                    }
                    if (better) {
                        best_phase = max_p;
                        best_score = score;
                        best_is_iface = is_iface;
                        best_params = params;
                        best.found = true;
                        best.owner = h.owner->name;
                        best.desc = h.method->descriptor;
                        best.is_static = is_st;
                        best.is_interface = is_iface;
                        best.is_private = (h.method->access_flags & ACC_PRIVATE) != 0;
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
                    best_is_iface = is_iface;
                    best_params = params;
                    best.found = true;
                    best.owner = h.owner->name;
                    best.desc = h.method->descriptor;
                    best.is_static = is_st;
                    best.is_interface = is_iface;
                    best.is_private = (h.method->access_flags & ACC_PRIVATE) != 0;
                    best.is_varargs = true;
                    best.varargs_elem = elem;
                    best.fixed_count = fixed;
                }
            }
        }

        // Fallback if there's an exact-arity candidate (only when not strictly filtering static/instance)
        if (!best.found && !hits.empty() && !require_static && !require_instance) {
            for (const auto& h : hits) {
                if ((h.method->access_flags & ACC_BRIDGE) != 0) continue;
                const auto& params = cached_param_descs(h.method->descriptor);
                if (params.size() == arg_descs.size()) {
                    best.found = true;
                    best.owner = h.owner->name;
                    best.desc = h.method->descriptor;
                    best.is_static = (h.method->access_flags & ACC_STATIC) != 0;
                    best.is_interface = (h.owner->access_flags & ACC_INTERFACE) != 0;
                    best.is_private = (h.method->access_flags & ACC_PRIVATE) != 0;
                    break;
                }
            }
            if (!best.found) {
                for (const auto& h : hits) {
                    if ((h.method->access_flags & ACC_BRIDGE) != 0) continue;
                    best.found = true;
                    best.owner = h.owner->name;
                    best.desc = h.method->descriptor;
                    best.is_static = (h.method->access_flags & ACC_STATIC) != 0;
                    best.is_interface = (h.owner->access_flags & ACC_INTERFACE) != 0;
                    best.is_private = (h.method->access_flags & ACC_PRIVATE) != 0;
                    break;
                }
            }
        }

        return best;
    }

    // Find SAM (Single Abstract Method) of a functional interface (ignoring Object methods & overridden defaults)
    bool find_sam_method(const std::string& iface_internal, std::string& out_name, std::string& out_desc) const {
        std::unordered_set<std::string> visited;
        std::unordered_set<std::string> concrete_sigs;
        std::vector<std::string> q;
        q.push_back(iface_internal);
        for (size_t qi = 0; qi < q.size(); ++qi) {
            if (!visited.insert(q[qi]).second) continue;
            const ClassSummary* cs = cp_.find_class(q[qi]);
            if (!cs) continue;
            for (const auto& m : cs->methods) {
                if (!(m.access_flags & ACC_ABSTRACT) && !(m.access_flags & ACC_STATIC) && !(m.access_flags & ACC_PRIVATE)) {
                    concrete_sigs.insert(m.name + '\0' + m.descriptor);
                }
            }
            for (const auto& sup : cs->interfaces) q.push_back(sup);
        }
        visited.clear();
        for (const auto& cur : q) {
            if (!visited.insert(cur).second) continue;
            const ClassSummary* cs = cp_.find_class(cur);
            if (!cs) continue;
            for (const auto& m : cs->methods) {
                if (!(m.access_flags & ACC_ABSTRACT)) continue;
                if ((m.name == "equals" && m.descriptor == "(Ljava/lang/Object;)Z") ||
                    (m.name == "hashCode" && m.descriptor == "()I") ||
                    (m.name == "toString" && m.descriptor == "()Ljava/lang/String;")) continue;
                if (concrete_sigs.count(m.name + '\0' + m.descriptor)) continue;
                out_name = m.name;
                out_desc = m.descriptor;
                return true;
            }
        }
        return false;
    }

    // Optional generic parameter hints for common JDK functional interfaces & collections
    std::vector<std::string> infer_sam_param_hints(const std::string& iface, const TypeRef* expected_gt) const {
        std::vector<std::string> hints;
        if (!expected_gt || expected_gt->type_args.empty()) return hints;
        auto res_arg = [&](size_t idx) -> std::string {
            if (idx >= expected_gt->type_args.size()) return "";
            TypeRef tmp = expected_gt->type_args[idx];
            if (tmp.wildcard == 1 || tmp.wildcard == 3) return "";
            return resolve_type_desc(tmp);
        };
        if (iface == "java/util/function/Consumer" || iface == "java/util/function/Predicate" ||
            iface == "java/util/function/Function" || iface == "java/util/function/UnaryOperator" ||
            iface == "java/util/function/ToIntFunction" || iface == "java/util/function/ToLongFunction" ||
            iface == "java/util/function/ToDoubleFunction" || iface == "java/lang/Comparable") {
            hints.push_back(res_arg(0));
        } else if (iface == "java/util/Comparator" || iface == "java/util/function/BinaryOperator") {
            std::string a = res_arg(0);
            hints.push_back(a);
            hints.push_back(a);
        } else if (iface == "java/util/function/BiConsumer" || iface == "java/util/function/BiPredicate" ||
                   iface == "java/util/function/BiFunction") {
            hints.push_back(res_arg(0));
            hints.push_back(res_arg(1));
        }
        return hints;
    }

    void lower_lambda(Expr* e, const std::string& expected_desc, const TypeRef* expected_gt = nullptr) {
        std::string iface = is_ref_desc(expected_desc) ? descriptor_to_internal(expected_desc) : "java/lang/Runnable";
        std::string sam_name = "run", sam_desc = "()V";
        find_sam_method(iface, sam_name, sam_desc);

        auto sam_params = parse_method_param_descs(sam_desc);
        std::string sam_ret = parse_method_return_desc(sam_desc);
        auto param_hints = infer_sam_param_hints(iface, expected_gt);

        std::string parent_in = cur_class()->internal_name;
        int id = ++anon_counters_[parent_in];
        std::string syn_name = parent_in + "$$Lambda$" + std::to_string(id);

        auto cls = std::make_unique<ClassDecl>();
        cls->kind = ClassDecl::Class;
        cls->access_flags = ACC_FINAL | ACC_SYNTHETIC | ACC_SUPER;
        cls->name = "$$Lambda$" + std::to_string(id);
        cls->internal_name = syn_name;
        cls->top_level_internal = cur_class()->top_level_internal;
        cls->super_internal = "java/lang/Object";
        cls->iface_internals.push_back(iface);
        cls->line = e->line;

        // Build SAM method (descriptor is always the erased SAM descriptor; narrow via entry checkcast if param is more specific)
        MethodDecl md;
        md.access_flags = ACC_PUBLIC;
        md.name = sam_name;
        md.resolved_desc = sam_desc;
        md.return_type.resolved_desc = sam_ret;
        md.line = e->line;
        md.param_narrow_descs.resize(e->lambda_params.size());
        std::vector<std::string> body_param_descs(e->lambda_params.size());
        for (size_t i = 0; i < e->lambda_params.size(); ++i) {
            ParamDecl p = e->lambda_params[i];
            std::string erased = (i < sam_params.size()) ? sam_params[i] : "Ljava/lang/Object;";
            std::string desired = erased;
            if (!p.type.name.empty() && p.type.name != "var") {
                desired = resolve_type_desc(p.type);
            } else if (!p.type.resolved_desc.empty()) {
                desired = p.type.resolved_desc;
            } else if (i < param_hints.size() && !param_hints[i].empty() && erased == "Ljava/lang/Object;") {
                desired = param_hints[i];
            }
            // Keep JVM slot descriptor = erased (matches SAM signature), record narrow checkcast for body
            p.type.resolved_desc = erased;
            if (desired != erased && is_ref_desc(erased) && is_ref_desc(desired) && desired != "Ljava/lang/Object;") {
                md.param_narrow_descs[i] = desired;
                body_param_descs[i] = desired;
            } else {
                body_param_descs[i] = erased;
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

        // Analyze optional bound receiver (for `expr::inst` method refs) in ENCLOSING scope
        std::string bound_recv_desc;
        if (e->third) {
            analyze_expr(e->third.get());
            bound_recv_desc = e->third->type_desc.empty() ? "Ljava/lang/Object;" : e->third->type_desc;
        }

        // Analyze lambda body with capture tracking
        ClassDecl* raw = cls.get();
        bool saved_static = in_static_context_;
        std::string saved_ret = cur_return_desc_;
        TypeRef saved_ret_gt = cur_return_gt_;
        bool saved_has_ret_gt = has_cur_return_gt_;

        class_stack_.push_back(raw);
        capture_stack_.push_back({static_cast<int>(class_stack_.size()), {}, false});

        cur_return_desc_ = sam_ret;
        has_cur_return_gt_ = false;
        if (expected_gt && !expected_gt->type_args.empty() && sam_ret == "Ljava/lang/Object;") {
            int ret_idx = -1;
            if (iface == "java/util/function/Supplier" || iface == "java/util/function/UnaryOperator" ||
                iface == "java/util/function/BinaryOperator" || iface == "java/util/concurrent/Callable") ret_idx = 0;
            else if (iface == "java/util/function/Function") ret_idx = 1;
            else if (iface == "java/util/function/BiFunction") ret_idx = 2;
            if (ret_idx >= 0 && size_t(ret_idx) < expected_gt->type_args.size()) {
                TypeRef rtr = expected_gt->type_args[size_t(ret_idx)];
                if (rtr.wildcard != 1 && rtr.wildcard != 3) {
                    std::string rtd = resolve_type_desc(rtr);
                    if (!rtd.empty() && rtd != "Ljava/lang/Object;") {
                        cur_return_desc_ = rtd;
                        if (!rtr.type_args.empty()) { cur_return_gt_ = rtr; has_cur_return_gt_ = true; }
                    }
                }
            }
        }
        push_scope();
        if (!bound_recv_desc.empty()) {
            scopes_.back().push_back({"$recv", bound_recv_desc, static_cast<int>(class_stack_.size())});
        }
        for (size_t i = 0; i < raw->methods[0].params.size(); ++i) {
            add_local(raw->methods[0].params[i].name, body_param_descs[i], {}, raw->methods[0].params[i].type);
        }
        analyze_stmt(raw->methods[0].body.get());
        pop_scope();

        CaptureCtx cap = std::move(capture_stack_.back());
        capture_stack_.pop_back();
        class_stack_.pop_back();
        in_static_context_ = saved_static;
        cur_return_desc_ = saved_ret;
        cur_return_gt_ = saved_ret_gt;
        has_cur_return_gt_ = saved_has_ret_gt;

        if (cap.captures_this && !saved_static) {
            raw->captures_outer_this = true;
            raw->outer_internal = parent_in;
            e->captures_this = true;
        }
        if (!bound_recv_desc.empty()) {
            raw->captured_locals.push_back({"$recv", bound_recv_desc});
        }
        for (const auto& cv : cap.captured) {
            raw->captured_locals.push_back(cv);
        }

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
        register_cls(std::move(cs));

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

    void lower_method_ref(Expr* e, const std::string& expected_desc, const TypeRef* expected_gt = nullptr) {
        std::string iface = is_ref_desc(expected_desc) ? descriptor_to_internal(expected_desc) : "java/lang/Runnable";
        std::string sam_name = "run", sam_desc = "()V";
        find_sam_method(iface, sam_name, sam_desc);
        auto sam_params = parse_method_param_descs(sam_desc);

        // Save original MethodRef fields before rewriting to Lambda
        ExprPtr orig_lhs = std::move(e->lhs);
        TypeRef orig_tr = std::move(e->type_ref);
        std::string orig_name = e->name;

        e->kind = Expr::Lambda;
        e->lambda_params.clear();
        for (size_t i = 0; i < sam_params.size(); ++i) {
            ParamDecl p;
            p.name = "$p" + std::to_string(i);
            e->lambda_params.push_back(std::move(p));
        }

        // Case 1: Array constructor `T[]::new` or array method `T[]::clone`
        if (orig_tr.array_dims > 0) {
            if (orig_name == "new") {
                auto na = std::make_unique<Expr>();
                na->kind = Expr::NewArray; na->line = e->line;
                na->type_ref = orig_tr;
                if (!sam_params.empty()) {
                    auto dim = std::make_unique<Expr>();
                    dim->kind = Expr::Ident; dim->line = e->line; dim->name = "$p0";
                    na->args.push_back(std::move(dim));
                }
                e->lambda_expr = std::move(na);
            } else {
                // `T[]::clone` -> `($p0) -> ((T[])$p0).clone()`
                if (!e->lambda_params.empty()) e->lambda_params[0].type = orig_tr;
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = e->line;
                auto recv = std::make_unique<Expr>();
                recv->kind = Expr::Ident; recv->line = e->line; recv->name = "$p0";
                call->lhs = std::move(recv);
                call->name = orig_name;
                for (size_t i = 1; i < sam_params.size(); ++i) {
                    auto arg = std::make_unique<Expr>();
                    arg->kind = Expr::Ident; arg->line = e->line; arg->name = "$p" + std::to_string(i);
                    call->args.push_back(std::move(arg));
                }
                e->lambda_expr = std::move(call);
            }
            lower_lambda(e, expected_desc, expected_gt);
            return;
        }

        // Case 2: Constructor reference `Type::new`
        if (orig_name == "new") {
            auto ne = std::make_unique<Expr>();
            ne->kind = Expr::NewObj; ne->line = e->line;
            if (orig_lhs) ne->type_ref.name = expr_chain_to_name(orig_lhs.get());
            else ne->type_ref = orig_tr;
            for (size_t i = 0; i < sam_params.size(); ++i) {
                auto arg = std::make_unique<Expr>();
                arg->kind = Expr::Ident; arg->line = e->line; arg->name = "$p" + std::to_string(i);
                ne->args.push_back(std::move(arg));
            }
            e->lambda_expr = std::move(ne);
            lower_lambda(e, expected_desc, expected_gt);
            return;
        }

        // Check if `orig_lhs` is a Type name (e.g. `String::length`, `Integer::parseInt`, `String::compareTo`)
        std::string lhs_type_in = try_resolve_as_type_expr(orig_lhs.get());
        if (!lhs_type_in.empty()) {
            // Try static method with all sam_params vs unbound instance method with sam_params[1..]
            auto static_rc = resolve_overload(lhs_type_in, orig_name, sam_params, /*require_static=*/true);
            bool use_unbound = false;
            if (!static_rc.found && !sam_params.empty()) {
                std::vector<std::string> tail(sam_params.begin() + 1, sam_params.end());
                auto inst_rc = resolve_overload(lhs_type_in, orig_name, tail, /*require_static=*/false, /*require_instance=*/true);
                if (inst_rc.found) use_unbound = true;
            }
            if (use_unbound) {
                // Case 3: Unbound instance method ref `Type::inst` -> `((Type)$p0).inst($p1, ...)`
                e->lambda_params[0].type.resolved_desc = "L" + lhs_type_in + ";";
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = e->line;
                auto recv = std::make_unique<Expr>();
                recv->kind = Expr::Ident; recv->line = e->line; recv->name = "$p0";
                call->lhs = std::move(recv);
                call->name = orig_name;
                for (size_t i = 1; i < sam_params.size(); ++i) {
                    auto arg = std::make_unique<Expr>();
                    arg->kind = Expr::Ident; arg->line = e->line; arg->name = "$p" + std::to_string(i);
                    call->args.push_back(std::move(arg));
                }
                e->lambda_expr = std::move(call);
            } else {
                // Case 4: Static method ref `Type::staticMethod`
                auto call = std::make_unique<Expr>();
                call->kind = Expr::MethodCall; call->line = e->line;
                call->lhs = std::move(orig_lhs);
                call->name = orig_name;
                for (size_t i = 0; i < sam_params.size(); ++i) {
                    auto arg = std::make_unique<Expr>();
                    arg->kind = Expr::Ident; arg->line = e->line; arg->name = "$p" + std::to_string(i);
                    call->args.push_back(std::move(arg));
                }
                e->lambda_expr = std::move(call);
            }
            lower_lambda(e, expected_desc, expected_gt);
            return;
        }

        // Case 5: Bound instance method ref `expr::inst` (e.g. `System.out::println`, `this::foo`, `s::concat`, `get()::bar`)
        bool simple_this_or_super = orig_lhs && (orig_lhs->kind == Expr::This || orig_lhs->kind == Expr::Super);
        bool simple_local = false;
        if (orig_lhs && orig_lhs->kind == Expr::Ident) {
            for (auto sit = scopes_.rbegin(); sit != scopes_.rend(); ++sit) {
                for (auto vit = sit->rbegin(); vit != sit->rend(); ++vit) {
                    if (vit->name == orig_lhs->name) { simple_local = true; break; }
                }
                if (simple_local) break;
            }
        }
        auto call = std::make_unique<Expr>();
        call->kind = Expr::MethodCall; call->line = e->line;
        if (simple_this_or_super || simple_local) {
            call->lhs = std::move(orig_lhs);
        } else {
            // Capture receiver expression in `val$$recv` so it is evaluated ONCE at method-ref creation time!
            e->third = std::move(orig_lhs);
            auto recv = std::make_unique<Expr>();
            recv->kind = Expr::Ident; recv->line = e->line; recv->name = "$recv";
            call->lhs = std::move(recv);
        }
        call->name = orig_name;
        for (size_t i = 0; i < sam_params.size(); ++i) {
            auto arg = std::make_unique<Expr>();
            arg->kind = Expr::Ident; arg->line = e->line; arg->name = "$p" + std::to_string(i);
            call->args.push_back(std::move(arg));
        }
        e->lambda_expr = std::move(call);
        lower_lambda(e, expected_desc, expected_gt);
    }

    void mark_captures_this_down_to(int target_depth) {
        for (auto& cap : capture_stack_) {
            if (target_depth < cap.scope_base_depth) cap.captures_this = true;
        }
    }

    void maybe_widen_private(const std::string& owner, const std::string& name, const std::string& desc, bool is_priv) {
        if (!is_priv || class_stack_.empty()) return;
        if (owner != class_stack_.back()->internal_name && local_class_decls_.count(owner)) {
            widened_private_methods_.insert(owner + '\0' + name + '\0' + desc);
        }
    }

    std::string combine_branch_types(const std::string& t1, const std::string& t2,
                                     const std::string& expected_desc,
                                     const Expr* e1 = nullptr, const Expr* e2 = nullptr) const {
        if (t1.empty() || t1 == "V") return t2;
        if (t2.empty() || t2 == "V") return t1;
        if (t1 == t2) return t1;
        if (t1 == "<null>") {
            if (is_primitive_desc(t2)) {
                std::string b = box_type_internal(t2);
                return b.empty() ? "Ljava/lang/Object;" : ("L" + b + ";");
            }
            return t2;
        }
        if (t2 == "<null>") {
            if (is_primitive_desc(t1)) {
                std::string b = box_type_internal(t1);
                return b.empty() ? "Ljava/lang/Object;" : ("L" + b + ";");
            }
            return t1;
        }
        // Boxed + primitive -> unbox and apply numeric/boolean promotion (JLS §15.25.2)
        if (is_primitive_desc(t1) && is_ref_desc(t2)) {
            std::string u2 = unbox_prim_desc(descriptor_to_internal(t2));
            if (!u2.empty()) return combine_branch_types(t1, u2, expected_desc);
            if (!expected_desc.empty() && is_ref_desc(expected_desc)) return expected_desc;
            return "Ljava/lang/Object;";
        }
        if (is_ref_desc(t1) && is_primitive_desc(t2)) {
            std::string u1 = unbox_prim_desc(descriptor_to_internal(t1));
            if (!u1.empty()) return combine_branch_types(u1, t2, expected_desc);
            if (!expected_desc.empty() && is_ref_desc(expected_desc)) return expected_desc;
            return "Ljava/lang/Object;";
        }
        if (is_numeric_prim(t1) && is_numeric_prim(t2)) {
            // Narrow constant conversion (e.g. `cond ? 'a' : 1` -> char, `cond ? (byte)1 : 2` -> byte)
            auto fits = [](const Expr* ex, int64_t lo, int64_t hi) -> bool {
                if (!ex || ex->const_val.kind != ConstValue::INT) return false;
                return ex->const_val.i >= lo && ex->const_val.i <= hi;
            };
            if (t1 == "C" && t2 == "I" && fits(e2, 0, 65535)) return "C";
            if (t2 == "C" && t1 == "I" && fits(e1, 0, 65535)) return "C";
            if (t1 == "B" && t2 == "I" && fits(e2, -128, 127)) return "B";
            if (t2 == "B" && t1 == "I" && fits(e1, -128, 127)) return "B";
            if (t1 == "S" && t2 == "I" && fits(e2, -32768, 32767)) return "S";
            if (t2 == "S" && t1 == "I" && fits(e1, -32768, 32767)) return "S";
            if (t1 == "B" && t2 == "S") return "S";
            if (t2 == "B" && t1 == "S") return "S";
            return binary_promote(t1, t2);
        }
        if (is_ref_desc(t1) && is_ref_desc(t2)) {
            if (t1[0] == 'L' && t2[0] == 'L') {
                std::string i1 = descriptor_to_internal(t1);
                std::string i2 = descriptor_to_internal(t2);
                if (cached_is_subtype(i1, i2)) return t2;
                if (cached_is_subtype(i2, i1)) return t1;
            }
            if (!expected_desc.empty() && is_ref_desc(expected_desc)) return expected_desc;
            return "Ljava/lang/Object;";
        }
        return !expected_desc.empty() ? expected_desc : t1;
    }

    // Lightweight generic return-type propagation for common JDK collections, Class/AnnotatedElement, & same-CU generic classes/methods
    void propagate_generic_return(Expr* call, const std::string& owner, const TypeRef* recv_gt) {
        std::string ret = parse_method_return_desc(call->resolved_desc);
        // `getAnnotation(Meta.class)` / `getDeclaredAnnotation(Meta.class)` / `Meta.class.cast(x)`
        if ((call->name == "getAnnotation" || call->name == "getDeclaredAnnotation") &&
            call->args.size() == 1 && call->args[0]->kind == Expr::ClassLit &&
            is_ref_desc(call->args[0]->type_ref.resolved_desc)) {
            call->type_desc = call->args[0]->type_ref.resolved_desc;
            return;
        }
        // Same-CU generic method `<T> T foo(T x)` return type inference from argument types
        if (auto lit = local_class_decls_.find(owner); lit != local_class_decls_.end()) {
            const ClassDecl* lcd = lit->second;
            for (const auto& md : lcd->methods) {
                if (md.name == call->name && md.resolved_desc == call->resolved_desc && !md.type_params.empty()) {
                    for (const auto& tp : md.type_params) {
                        if (md.return_type.name == tp && md.return_type.array_dims == 0) {
                            for (size_t pi = 0; pi < md.params.size() && pi < call->args.size(); ++pi) {
                                if (md.params[pi].type.name == tp && md.params[pi].type.array_dims == 0 &&
                                    is_ref_desc(call->args[pi]->type_desc) && call->args[pi]->type_desc != "Ljava/lang/Object;") {
                                    call->type_desc = call->args[pi]->type_desc;
                                    auto agit = expr_generic_types_.find(call->args[pi].get());
                                    if (agit != expr_generic_types_.end()) expr_generic_types_[call] = agit->second;
                                    return;
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }
        if ((call->name == "lines") && owner == "java/lang/String") {
            TypeRef st; st.name = "java.util.stream.Stream";
            TypeRef s; s.name = "java.lang.String";
            st.type_args.push_back(std::move(s));
            expr_generic_types_[call] = std::move(st);
            return;
        }
        if (call->name == "results" && owner == "java/util/regex/Matcher") {
            TypeRef st; st.name = "java.util.stream.Stream";
            TypeRef s; s.name = "java.util.regex.MatchResult";
            st.type_args.push_back(std::move(s));
            expr_generic_types_[call] = std::move(st);
            return;
        }
        // Static generic factory calls: List.of / Set.of / Stream.of / Arrays.asList / Optional.of* / Collections.singleton*
        if (!call->args.empty() &&
            ((call->name == "of" && (owner == "java/util/List" || owner == "java/util/Set" ||
                                     owner == "java/util/stream/Stream" || owner == "java/util/Optional")) ||
             (call->name == "ofNullable" && owner == "java/util/Optional") ||
             (call->name == "asList" && owner == "java/util/Arrays") ||
             ((call->name == "singletonList" || call->name == "singleton") && owner == "java/util/Collections"))) {
            std::string common;
            bool ok = true;
            for (const auto& a : call->args) {
                if (!a || a->type_desc.empty() || a->type_desc[0] == '[') { ok = false; break; }
                std::string box = box_type_internal(a->type_desc);
                std::string bd = !box.empty() ? ("L" + box + ";") : a->type_desc;
                if (bd.size() <= 2 || bd.front() != 'L' || bd.back() != ';' ||
                    bd == "Ljava/lang/Object;" || bd == "L<null>;") { ok = false; break; }
                if (common.empty()) common = bd;
                else if (common != bd) { ok = false; break; }
            }
            if (ok && !common.empty()) {
                TypeRef ct;
                ct.name = owner;
                if (owner == "java/util/Arrays") ct.name = "java.util.List";
                else if (owner == "java/util/Collections") ct.name = (call->name == "singleton") ? "java.util.Set" : "java.util.List";
                else for (char& c : ct.name) if (c == '/') c = '.';
                TypeRef et;
                et.name = common.substr(1, common.size() - 2);
                for (char& c : et.name) if (c == '/') c = '.';
                ct.type_args.push_back(std::move(et));
                expr_generic_types_[call] = std::move(ct);
                return;
            }
        }
        if (!recv_gt || recv_gt->type_args.empty()) return;
        if (ret == "Ljava/util/stream/Stream;" &&
            (((call->name == "stream" || call->name == "parallelStream") && cached_is_subtype(owner, "java/util/Collection")) ||
             ((call->name == "filter" || call->name == "sorted" || call->name == "distinct" ||
               call->name == "limit" || call->name == "skip" || call->name == "peek" ||
               call->name == "sequential" || call->name == "parallel" || call->name == "unordered") &&
              cached_is_subtype(owner, "java/util/stream/Stream")))) {
            TypeRef st; st.name = "java.util.stream.Stream";
            st.type_args.push_back(recv_gt->type_args[0]);
            expr_generic_types_[call] = std::move(st);
            return;
        }
        if (ret != "Ljava/lang/Object;" && ret != "Ljava/util/Iterator;" && ret != "Ljava/util/ListIterator;") return;
        auto nth = [&](size_t idx) -> const TypeRef* {
            if (idx >= recv_gt->type_args.size()) return nullptr;
            const TypeRef& a = recv_gt->type_args[idx];
            if (a.wildcard == 1 || a.wildcard == 3) return nullptr;
            return &a;
        };
        const TypeRef* resolved_arg = nullptr;
        bool is_col = cached_is_subtype(owner, "java/lang/Iterable") ||
                      cached_is_subtype(owner, "java/util/Iterator");
        bool is_map = cached_is_subtype(owner, "java/util/Map");
        if ((call->name == "iterator" || call->name == "listIterator") && is_col) {
            TypeRef it_tr;
            it_tr.name = "java.util.Iterator";
            it_tr.type_args = recv_gt->type_args;
            expr_generic_types_[call] = std::move(it_tr);
            return;
        }
        if (ret == "Ljava/lang/Object;") {
            if (is_map && (call->name == "get" || call->name == "getOrDefault" || call->name == "remove" || call->name == "put")) {
                resolved_arg = nth(1);
            } else if (owner == "java/util/Map$Entry") {
                if (call->name == "getKey") resolved_arg = nth(0);
                else if (call->name == "getValue") resolved_arg = nth(1);
            } else if (is_col && (call->name == "get" || call->name == "next" || call->name == "previous" ||
                                  call->name == "remove" || call->name == "peek" || call->name == "poll" ||
                                  call->name == "element" || call->name == "pop" || call->name == "set" ||
                                  call->name == "getFirst" || call->name == "getLast")) {
                resolved_arg = nth(0);
            } else if ((owner == "java/util/Optional" || owner == "java/util/function/Supplier") &&
                       (call->name == "get" || call->name == "orElse" || call->name == "orElseThrow")) {
                resolved_arg = nth(0);
            } else if (owner == "java/util/function/Function" && call->name == "apply") {
                resolved_arg = nth(1);
            } else if (owner == "java/util/function/BiFunction" && call->name == "apply") {
                resolved_arg = nth(2);
            } else if (auto lit = local_class_decls_.find(owner); lit != local_class_decls_.end()) {
                const ClassDecl* lcd = lit->second;
                for (const auto& md : lcd->methods) {
                    if (md.name == call->name && md.resolved_desc == call->resolved_desc) {
                        for (size_t ti = 0; ti < lcd->type_params.size(); ++ti) {
                            if (md.return_type.name == lcd->type_params[ti]) {
                                resolved_arg = nth(ti);
                                break;
                            }
                        }
                        break;
                    }
                }
            }
        }
        if (resolved_arg) {
            TypeRef tmp = *resolved_arg;
            std::string nd = resolve_type_desc(tmp);
            if (!nd.empty() && is_ref_desc(nd) && nd != "Ljava/lang/Object;") {
                call->type_desc = nd;
                if (!resolved_arg->type_args.empty()) expr_generic_types_[call] = *resolved_arg;
            }
        }
    }

    void analyze_expr(Expr* e, const std::string& expected_desc = "", const TypeRef* expected_gt = nullptr) {
        if (!e) return;
        switch (e->kind) {
            case Expr::IntLit:
                e->type_desc = "I"; e->const_val.kind = ConstValue::INT; e->const_val.i = static_cast<int32_t>(e->int_val); return;
            case Expr::LongLit:
                e->type_desc = "J"; e->const_val.kind = ConstValue::LONG; e->const_val.i = e->int_val; return;
            case Expr::FloatLit: {
                float fv = static_cast<float>(e->float_val);
                uint32_t bits = 0; std::memcpy(&bits, &fv, 4);
                e->type_desc = "F"; e->const_val.kind = ConstValue::FLOAT; e->const_val.d = fv; e->const_val.raw_bits = bits; return;
            }
            case Expr::DoubleLit: {
                uint64_t bits = 0; std::memcpy(&bits, &e->float_val, 8);
                e->type_desc = "D"; e->const_val.kind = ConstValue::DOUBLE; e->const_val.d = e->float_val; e->const_val.raw_bits = bits; return;
            }
            case Expr::CharLit:
                e->type_desc = "C"; e->const_val.kind = ConstValue::INT; e->const_val.i = static_cast<uint16_t>(e->int_val); return;
            case Expr::BoolLit:
                e->type_desc = "Z"; e->const_val.kind = ConstValue::INT; e->const_val.i = e->bool_val ? 1 : 0; return;
            case Expr::StringLit:
                e->type_desc = "Ljava/lang/String;"; e->const_val.kind = ConstValue::STRING; e->const_val.s = e->str_val; return;
            case Expr::NullLit: e->type_desc = "<null>"; return;

            case Expr::This: {
                if (!e->name.empty()) {
                    std::string target = resolve_class_name(e->name);
                    e->resolved_owner = target;
                    e->type_desc = "L" + target + ";";
                    for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                        if (class_stack_[idx]->internal_name == target) {
                            mark_captures_this_down_to(idx + 1);
                            break;
                        }
                    }
                } else {
                    if (!capture_stack_.empty()) {
                        // Inside a lambda, `this` refers to the enclosing class's `this`!
                        bool is_lambda = !class_stack_.empty() &&
                                         class_stack_.back()->name.find("$$Lambda$") != std::string::npos;
                        if (is_lambda) {
                            capture_stack_.back().captures_this = true;
                            for (int idx = static_cast<int>(class_stack_.size()) - 2; idx >= 0; --idx) {
                                if (class_stack_[idx]->name.find("$$Lambda$") == std::string::npos) {
                                    mark_captures_this_down_to(idx + 1);
                                    e->resolved_owner = class_stack_[idx]->internal_name;
                                    e->type_desc = "L" + e->resolved_owner + ";";
                                    return;
                                }
                            }
                        }
                    }
                    e->resolved_owner = cur_class()->internal_name;
                    e->type_desc = "L" + cur_class()->internal_name + ";";
                }
                return;
            }
            case Expr::Super: {
                std::string target = cur_class()->super_internal;
                if (!e->name.empty()) {
                    std::string oc = resolve_class_name(e->name);
                    if (const ClassSummary* cs = cp_.find_class(oc)) {
                        if (cs->access_flags & ACC_INTERFACE) {
                            // Java 8 `Iface.super.foo()`
                            target = oc;
                            e->is_interface_owner = true;
                        } else {
                            target = cs->super_name;
                        }
                    }
                    for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                        if (class_stack_[idx]->internal_name == oc ||
                            cached_is_subtype(class_stack_[idx]->internal_name, oc)) {
                            mark_captures_this_down_to(idx + 1);
                            break;
                        }
                    }
                } else if (!capture_stack_.empty()) {
                    bool is_lambda = !class_stack_.empty() &&
                                     class_stack_.back()->name.find("$$Lambda$") != std::string::npos;
                    if (is_lambda) {
                        for (int idx = static_cast<int>(class_stack_.size()) - 2; idx >= 0; --idx) {
                            if (class_stack_[idx]->name.find("$$Lambda$") == std::string::npos) {
                                mark_captures_this_down_to(idx + 1);
                                target = class_stack_[idx]->super_internal;
                                break;
                            }
                        }
                    }
                }
                e->resolved_owner = target;
                e->type_desc = "L" + target + ";";
                return;
            }
            case Expr::Ident: {
                // 1. Local variable
                if (const LocalVar* lv = find_local(e->name)) {
                    e->type_desc = lv->desc;
                    if (lv->const_val.kind != ConstValue::NONE) e->const_val = lv->const_val;
                    if (!lv->generic_type.type_args.empty()) expr_generic_types_[e] = lv->generic_type;
                    return;
                }
                // 2. Field in current or enclosing classes
                for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                    auto hit = cached_find_field(class_stack_[idx]->internal_name, e->name);
                    if (hit.field) {
                        e->resolved_owner = hit.owner->name;
                        e->resolved_desc = hit.field->descriptor;
                        e->is_static_member = (hit.field->access_flags & ACC_STATIC) != 0;
                        e->is_private_member = (hit.field->access_flags & ACC_PRIVATE) != 0;
                        e->type_desc = hit.field->descriptor;
                        if ((hit.field->access_flags & (ACC_STATIC | ACC_FINAL)) == (ACC_STATIC | ACC_FINAL)) {
                            e->const_val = hit.field->const_value;
                        }
                        auto fgit = field_generic_types_.find(hit.owner->name + '\0' + e->name);
                        if (fgit != field_generic_types_.end()) expr_generic_types_[e] = fgit->second;
                        if (!e->is_static_member) {
                            mark_captures_this_down_to(idx + 1);
                        }
                        return;
                    }
                }
                // 3. Static imports
                if (cur_cu_) {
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
                            auto hit = cached_find_field(cls, e->name);
                            if (hit.field) {
                                e->resolved_owner = hit.owner->name;
                                e->resolved_desc = hit.field->descriptor;
                                e->is_static_member = true;
                                e->type_desc = hit.field->descriptor;
                                if (hit.field->access_flags & ACC_FINAL) e->const_val = hit.field->const_value;
                                return;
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
                e->is_type_name = true;
                e->resolved_owner = e->name;
                e->type_desc = "Ljava/lang/Object;";
                return;
            }
            case Expr::FieldAccess: {
                std::string as_type = try_resolve_as_type_expr(e);
                if (!as_type.empty()) {
                    e->is_type_name = true;
                    e->resolved_owner = as_type;
                    e->type_desc = "L" + as_type + ";";
                    return;
                }
                analyze_expr(e->lhs.get());
                if (e->lhs->is_type_name) {
                    std::string owner = e->lhs->resolved_owner;
                    if (cp_.has_class(owner)) {
                        auto hit = cached_find_field(owner, e->name);
                        if (hit.field) {
                            e->resolved_owner = hit.owner->name;
                            e->resolved_desc = hit.field->descriptor;
                            e->is_static_member = true;
                            e->type_desc = hit.field->descriptor;
                            if (hit.field->access_flags & ACC_FINAL) e->const_val = hit.field->const_value;
                            auto fgit = field_generic_types_.find(hit.owner->name + '\0' + e->name);
                            if (fgit != field_generic_types_.end()) expr_generic_types_[e] = fgit->second;
                            return;
                        }
                        if (cp_.has_class(owner + "$" + e->name)) {
                            e->is_type_name = true;
                            e->resolved_owner = owner + "$" + e->name;
                            e->type_desc = "L" + e->resolved_owner + ";";
                            return;
                        }
                    }
                    e->is_type_name = true;
                    e->resolved_owner = owner + "/" + e->name;
                    e->type_desc = "Ljava/lang/Object;";
                    return;
                }
                if (!e->lhs->type_desc.empty() && e->lhs->type_desc[0] == '[' && e->name == "length") {
                    e->type_desc = "I";
                    e->resolved_desc = "I";
                    return;
                }
                std::string owner = descriptor_to_internal(e->lhs->type_desc);
                auto hit = cached_find_field(owner, e->name);
                if (hit.field) {
                    e->resolved_owner = hit.owner->name;
                    e->resolved_desc = hit.field->descriptor;
                    e->is_static_member = (hit.field->access_flags & ACC_STATIC) != 0;
                    e->type_desc = hit.field->descriptor;
                    if (e->is_static_member && (hit.field->access_flags & ACC_FINAL) &&
                        (e->lhs->kind == Expr::Ident || e->lhs->kind == Expr::This)) {
                        e->const_val = hit.field->const_value;
                    }
                    auto fgit = field_generic_types_.find(hit.owner->name + '\0' + e->name);
                    if (fgit != field_generic_types_.end()) expr_generic_types_[e] = fgit->second;
                } else {
                    e->resolved_owner = owner;
                    e->resolved_desc = "Ljava/lang/Object;";
                    e->type_desc = "Ljava/lang/Object;";
                }
                return;
            }
            case Expr::MethodCall: {
                // Defer BOTH Lambda and MethodRef until we know target SAM parameter types!
                // Encode arity when known so overloaded SAM methods (e.g. Supplier vs Function) disambiguate.
                std::vector<std::string> arg_descs;
                arg_descs.reserve(e->args.size());
                for (auto& a : e->args) {
                    if (a->kind == Expr::Lambda) {
                        arg_descs.push_back("<lambda:" + std::to_string(a->lambda_params.size()) + ">");
                    } else if (a->kind == Expr::MethodRef) {
                        if (a->type_ref.array_dims > 0 && (a->name == "new" || a->name == "clone")) {
                            arg_descs.push_back("<lambda:1>");
                        } else if (a->lhs && try_resolve_as_type_expr(a->lhs.get()).empty() && a->name == "clone") {
                            arg_descs.push_back("<lambda:0>");
                        } else {
                            arg_descs.push_back("<lambda>");
                        }
                    } else {
                        analyze_expr(a.get());
                        arg_descs.push_back(a->type_desc.empty() ? "Ljava/lang/Object;" : a->type_desc);
                    }
                }

                // Explicit constructor invocation `this(...)` or `super(...)`
                if (!e->lhs && (e->name == "this" || e->name == "super")) {
                    std::string target = (e->name == "this") ? cur_class()->internal_name : cur_class()->super_internal;
                    std::vector<std::string> call_args = arg_descs;
                    if (e->name == "this" && cur_class()->captures_outer_this && !cur_class()->outer_internal.empty()) {
                        call_args.insert(call_args.begin(), "L" + cur_class()->outer_internal + ";");
                    } else if (e->name == "this" && cur_class()->kind == ClassDecl::Enum) {
                        call_args.insert(call_args.begin(), "I");
                        call_args.insert(call_args.begin(), "Ljava/lang/String;");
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
                    ResolvedCall rc;
                    for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                        auto cand = resolve_overload(class_stack_[idx]->internal_name, e->name, arg_descs);
                        if (cand.found) {
                            rc = cand;
                            if (!rc.is_static) mark_captures_this_down_to(idx + 1);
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
                    e->is_interface_owner = rc.is_interface;
                    e->is_interface_call = rc.is_interface && !rc.is_static && !rc.is_private;
                    e->is_private_member = rc.is_private;
                    maybe_widen_private(e->resolved_owner, e->name, e->resolved_desc, rc.is_private);
                    if (rc.is_private && e->resolved_owner != cur_class()->internal_name && local_class_decls_.count(e->resolved_owner)) {
                        e->is_private_member = false;
                    }
                    e->is_varargs_call = rc.is_varargs;
                    e->varargs_elem_desc = rc.varargs_elem;
                    e->varargs_fixed_count = rc.fixed_count;
                    e->type_desc = parse_method_return_desc(e->resolved_desc);
                    propagate_generic_return(e, e->resolved_owner, nullptr);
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

                auto rc = resolve_overload(owner, e->name, arg_descs, e->lhs->is_type_name, false);
                if (!rc.found && e->lhs->is_type_name) rc = resolve_overload(owner, e->name, arg_descs);
                e->resolved_owner = rc.found ? rc.owner : owner;
                e->resolved_desc = rc.found ? rc.desc : "()V";
                e->is_static_member = e->lhs->is_type_name || rc.is_static;
                bool owner_is_iface = rc.found ? rc.is_interface :
                    (cp_.find_class(owner) && (cp_.find_class(owner)->access_flags & ACC_INTERFACE) != 0);
                e->is_interface_owner = owner_is_iface || (e->lhs->kind == Expr::Super && e->lhs->is_interface_owner);
                e->is_private_member = rc.is_private;
                maybe_widen_private(e->resolved_owner, e->name, e->resolved_desc, rc.is_private);
                if (rc.is_private && e->resolved_owner != cur_class()->internal_name && local_class_decls_.count(e->resolved_owner)) {
                    e->is_private_member = false;
                }
                e->is_super_call = (e->lhs->kind == Expr::Super);
                e->is_interface_call = e->is_interface_owner && !e->is_static_member && !e->is_private_member && !e->is_super_call;
                // Qualified `Outer.super.m(...)` from inside a nested/inner class: synthesize static super-accessor on `Outer`!
                if (e->is_super_call && !e->is_interface_owner && !e->lhs->name.empty() &&
                    !cached_is_subtype(cur_class()->internal_name, e->resolved_owner)) {
                    std::string outer_in = resolve_class_name(e->lhs->name);
                    auto olit = local_class_decls_.find(outer_in);
                    if (olit != local_class_decls_.end()) {
                        ClassDecl* ocls = olit->second;
                        std::string acc_name = "access$super$" + e->name + "$" + std::to_string(++anon_counters_[outer_in]);
                        std::string acc_desc = "(L" + outer_in + ";" + e->resolved_desc.substr(1);
                        MethodDecl acc;
                        acc.access_flags = ACC_STATIC | ACC_SYNTHETIC;
                        acc.is_super_accessor = true;
                        acc.name = acc_name;
                        acc.resolved_desc = acc_desc;
                        acc.bridge_target_desc = e->resolved_desc;
                        acc.super_accessor_owner = e->resolved_owner;
                        acc.super_accessor_target_name = e->name;
                        acc.return_type.resolved_desc = parse_method_return_desc(e->resolved_desc);
                        ocls->methods.push_back(std::move(acc));
                        auto recv_this = std::make_unique<Expr>();
                        recv_this->kind = Expr::This; recv_this->line = e->line;
                        recv_this->name = e->lhs->name;
                        recv_this->resolved_owner = outer_in;
                        recv_this->type_desc = "L" + outer_in + ";";
                        e->args.insert(e->args.begin(), std::move(recv_this));
                        e->lhs.reset();
                        e->resolved_owner = outer_in;
                        e->name = acc_name;
                        e->resolved_desc = acc_desc;
                        e->is_static_member = true;
                        e->is_super_call = false;
                        e->is_interface_call = false;
                        e->is_interface_owner = false;
                        if (e->is_varargs_call) e->varargs_fixed_count++;
                    }
                }
                e->is_varargs_call = rc.is_varargs;
                e->varargs_elem_desc = rc.varargs_elem;
                e->varargs_fixed_count = rc.fixed_count;
                e->type_desc = parse_method_return_desc(e->resolved_desc);

                // Propagate lightweight generic types for receiver & lambda args (e.g. list.get(0), list.forEach(s -> ...))
                const TypeRef* recv_gt = nullptr;
                auto rgit = expr_generic_types_.find(e->lhs.get());
                if (rgit != expr_generic_types_.end()) recv_gt = &rgit->second;
                propagate_generic_return(e, owner, recv_gt);
                finalize_lambda_args(e, recv_gt, owner);
                return;
            }
            case Expr::NewObj: {
                std::string cls_in;
                if (e->third) {
                    analyze_expr(e->third.get());
                    std::string outer_in = descriptor_to_internal(e->third->type_desc);
                    std::string cand = outer_in + "$" + dot_to_slash(e->type_ref.name);
                    if (cp_.has_class(cand)) cls_in = cand;
                    else cls_in = resolve_class_name(e->type_ref.name);
                } else {
                    cls_in = resolve_class_name(e->type_ref.name);
                }
                e->type_ref.resolved_desc = "L" + cls_in + ";";
                // Diamond `<>`: inherit generic type args from expected_gt if empty
                if (e->type_ref.type_args.empty() && expected_gt && !expected_gt->type_args.empty()) {
                    expr_generic_types_[e] = *expected_gt;
                } else if (!e->type_ref.type_args.empty()) {
                    expr_generic_types_[e] = e->type_ref;
                }

                std::vector<std::string> arg_descs;
                for (auto& a : e->args) {
                    if (a->kind == Expr::Lambda) arg_descs.push_back("<lambda:" + std::to_string(a->lambda_params.size()) + ">");
                    else if (a->kind == Expr::MethodRef) arg_descs.push_back("<lambda>");
                    else {
                        analyze_expr(a.get());
                        arg_descs.push_back(a->type_desc.empty() ? "Ljava/lang/Object;" : a->type_desc);
                    }
                }

                if (e->anon_class) {
                    lower_anon_class(e, cls_in, arg_descs);
                    return;
                }

                if (e->third) {
                    arg_descs.insert(arg_descs.begin(), e->third->type_desc);
                } else {
                    const ClassSummary* target_cs = cp_.find_class(cls_in);
                    if (target_cs) {
                        for (const auto& f : target_cs->fields) {
                            if (f.name == "this$0") {
                                arg_descs.insert(arg_descs.begin(), f.descriptor);
                                e->captures_this = true;
                                std::string need_outer = descriptor_to_internal(f.descriptor);
                                for (int idx = static_cast<int>(class_stack_.size()) - 1; idx >= 0; --idx) {
                                    if (class_stack_[idx]->internal_name == need_outer ||
                                        cached_is_subtype(class_stack_[idx]->internal_name, need_outer)) {
                                        mark_captures_this_down_to(idx + 1);
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
                if (auto lcit = local_class_decls_.find(cls_in); lcit != local_class_decls_.end() && !lcit->second->captured_locals.empty()) {
                    size_t ins_pos = (e->third || e->captures_this) ? 1 : 0;
                    for (const auto& cv : lcit->second->captured_locals) {
                        find_local(cv.first);
                        e->captured_vars.push_back(cv.first);
                        e->captured_types.push_back(cv.second);
                        arg_descs.insert(arg_descs.begin() + ptrdiff_t(ins_pos++), cv.second);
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
                if (e->rhs) analyze_expr(e->rhs.get(), desc);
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
                    e->type_desc = t;
                }
                if (e->lhs && e->lhs->const_val.kind != ConstValue::NONE &&
                    e->op != "++pre" && e->op != "++post" && e->op != "--pre" && e->op != "--post") {
                    ConstValue cv;
                    if (eval_const_expr(e, cv)) e->const_val = cv;
                }
                return;
            }
            case Expr::Binary: {
                if (e->op == "=") {
                    analyze_expr(e->lhs.get());
                    const TypeRef* lgt = nullptr;
                    auto it = expr_generic_types_.find(e->lhs.get());
                    if (it != expr_generic_types_.end()) lgt = &it->second;
                    analyze_expr(e->rhs.get(), e->lhs->type_desc, lgt);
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
                // Short-circuit `&&` / `||` pattern matching variable scoping!
                if (e->op == "&&" || e->op == "||") {
                    std::vector<std::pair<std::string, std::string>> pb;
                    collect_pattern_bindings(e->lhs.get(), e->op == "&&", pb);
                    if (!pb.empty()) {
                        push_scope();
                        for (const auto& b : pb) add_local(b.first, b.second);
                        analyze_expr(e->rhs.get(), "Z");
                        pop_scope();
                    } else {
                        analyze_expr(e->rhs.get(), "Z");
                    }
                    e->type_desc = "Z";
                    if (e->lhs->const_val.kind != ConstValue::NONE &&
                        ((e->op == "&&" && !e->lhs->const_val.i) ||
                         (e->op == "||" && e->lhs->const_val.i) ||
                         e->rhs->const_val.kind != ConstValue::NONE)) {
                        ConstValue cv;
                        if (eval_const_expr(e, cv)) e->const_val = cv;
                    }
                    return;
                }
                analyze_expr(e->rhs.get());
                std::string lt = e->lhs->type_desc;
                std::string rt = e->rhs->type_desc;

                if (e->op == "==" || e->op == "!=" || e->op == "<" || e->op == "<=" || e->op == ">" || e->op == ">=") {
                    e->type_desc = "Z";
                    if (e->lhs->const_val.kind != ConstValue::NONE && e->rhs->const_val.kind != ConstValue::NONE) {
                        ConstValue cv;
                        if (eval_const_expr(e, cv)) e->const_val = cv;
                    }
                    return;
                }
                if (e->op == "+" && (lt == "Ljava/lang/String;" || rt == "Ljava/lang/String;")) {
                    e->type_desc = "Ljava/lang/String;";
                    if (e->lhs->const_val.kind != ConstValue::NONE && e->rhs->const_val.kind != ConstValue::NONE) {
                        ConstValue cv;
                        if (eval_const_expr(e, cv)) e->const_val = cv;
                    }
                    return;
                }
                if (is_ref_desc(lt)) { std::string u = unbox_prim_desc(descriptor_to_internal(lt)); if (!u.empty()) lt = u; }
                if (is_ref_desc(rt)) { std::string u = unbox_prim_desc(descriptor_to_internal(rt)); if (!u.empty()) rt = u; }

                if (e->op == "<<" || e->op == ">>" || e->op == ">>>") {
                    e->type_desc = (lt == "J") ? "J" : "I";
                } else if ((e->op == "&" || e->op == "|" || e->op == "^") && lt == "Z" && rt == "Z") {
                    e->type_desc = "Z";
                } else {
                    e->type_desc = binary_promote(lt, rt);
                }
                if (e->lhs->const_val.kind != ConstValue::NONE && e->rhs->const_val.kind != ConstValue::NONE) {
                    ConstValue cv;
                    if (eval_const_expr(e, cv)) e->const_val = cv;
                }
                return;
            }
            case Expr::Ternary: {
                analyze_expr(e->lhs.get(), "Z");
                std::vector<std::pair<std::string, std::string>> tb, fb;
                collect_pattern_bindings(e->lhs.get(), true, tb);
                collect_pattern_bindings(e->lhs.get(), false, fb);
                if (!tb.empty()) { push_scope(); for (const auto& b : tb) add_local(b.first, b.second); }
                analyze_expr(e->rhs.get(), expected_desc, expected_gt);
                if (!tb.empty()) pop_scope();
                if (!fb.empty()) { push_scope(); for (const auto& b : fb) add_local(b.first, b.second); }
                analyze_expr(e->third.get(), expected_desc, expected_gt);
                if (!fb.empty()) pop_scope();
                e->type_desc = combine_branch_types(e->rhs->type_desc, e->third->type_desc, expected_desc,
                                                    e->rhs.get(), e->third.get());
                if (e->lhs->const_val.kind == ConstValue::INT) {
                    const Expr* chosen = e->lhs->const_val.i ? e->rhs.get() : e->third.get();
                    if (chosen && chosen->const_val.kind != ConstValue::NONE) {
                        ConstValue coerced;
                        if (coerce_const_to_desc(chosen->const_val, e->type_desc, coerced)) e->const_val = coerced;
                    }
                }
                return;
            }
            case Expr::SwitchExpr: {
                analyze_expr(e->lhs.get());
                switch_expr_stack_.push_back({expected_desc, {}});
                bool has_default = analyze_switch_groups(e->lhs->type_desc, e->switch_groups, e->line, e->col, true);
                auto ctx = std::move(switch_expr_stack_.back());
                switch_expr_stack_.pop_back();
                e->is_exhaustive_switch = !has_default;
                std::string combined;
                for (const auto& yd : ctx.yielded_descs) {
                    combined = combined.empty() ? yd : combine_branch_types(combined, yd, expected_desc);
                }
                if (combined.empty()) combined = !expected_desc.empty() ? expected_desc : "Ljava/lang/Object;";
                if (combined == "<null>") combined = !expected_desc.empty() && is_ref_desc(expected_desc) ? expected_desc : "Ljava/lang/Object;";
                e->type_desc = combined;
                return;
            }
            case Expr::Cast: {
                std::string td = resolve_type_desc(e->type_ref);
                analyze_expr(e->lhs.get(), td, &e->type_ref);
                e->type_desc = td;
                if (!e->type_ref.type_args.empty()) expr_generic_types_[e] = e->type_ref;
                if (e->lhs && e->lhs->const_val.kind != ConstValue::NONE) {
                    ConstValue cv;
                    if (eval_const_expr(e, cv)) e->const_val = cv;
                }
                return;
            }
            case Expr::InstanceOf: {
                analyze_expr(e->lhs.get());
                resolve_type_desc(e->type_ref);
                // Pattern variable scoping is handled by Stmt::If / Stmt::While / Binary(&&,||) / Ternary!
                e->type_desc = "Z";
                return;
            }
            case Expr::ClassLit: {
                resolve_type_desc(e->type_ref);
                e->type_desc = "Ljava/lang/Class;";
                return;
            }
            case Expr::Lambda: {
                lower_lambda(e, expected_desc, expected_gt);
                return;
            }
            case Expr::MethodRef: {
                lower_method_ref(e, expected_desc, expected_gt);
                return;
            }
        }
    }

    void finalize_lambda_args(Expr* call, const TypeRef* recv_gt = nullptr, const std::string& owner = "") {
        auto params = parse_method_param_descs(call->resolved_desc);
        for (size_t i = 0; i < call->args.size(); ++i) {
            Expr* arg = call->args[i].get();
            if ((arg->kind == Expr::Lambda && arg->synthetic_class_name.empty()) ||
                arg->kind == Expr::MethodRef) {
                std::string pdesc = "Ljava/lang/Object;";
                if (call->is_varargs_call && static_cast<int>(i) >= call->varargs_fixed_count) {
                    pdesc = call->varargs_elem_desc;
                } else if (i < params.size()) {
                    pdesc = params[i];
                }
                // Synthesize functional-interface generic hint when receiver is a parameterized collection (e.g. list.forEach(s -> ...))
                TypeRef synth_gt;
                const TypeRef* arg_gt = nullptr;
                if (recv_gt && !recv_gt->type_args.empty() &&
                    (cached_is_subtype(owner, "java/lang/Iterable") ||
                     cached_is_subtype(owner, "java/util/stream/Stream") ||
                     cached_is_subtype(owner, "java/util/Optional") ||
                     cached_is_subtype(owner, "java/util/Map"))) {
                    synth_gt.type_args = recv_gt->type_args;
                    arg_gt = &synth_gt;
                }
                // Propagate String.transform(Function<String, R>) and collection lambda param types
                if (!arg_gt && !call->resolved_owner.empty()) {
                    auto lit = local_class_decls_.find(call->resolved_owner);
                    if (lit != local_class_decls_.end()) {
                        for (const auto& md : lit->second->methods) {
                            if (md.name == call->name && md.resolved_desc == call->resolved_desc) {
                                size_t pidx = (call->is_varargs_call && static_cast<int>(i) >= call->varargs_fixed_count)
                                    ? size_t(call->varargs_fixed_count) : i;
                                if (pidx < md.params.size() && !md.params[pidx].type.type_args.empty()) {
                                    arg_gt = &md.params[pidx].type;
                                }
                                break;
                            }
                        }
                    }
                }
                if (!arg_gt && owner == "java/lang/String" && call->name == "transform" && i == 0) {
                    TypeRef st; st.name = "java.lang.String";
                    synth_gt.type_args.push_back(st);
                    arg_gt = &synth_gt;
                }
                if (arg->kind == Expr::MethodRef) lower_method_ref(arg, pdesc, arg_gt);
                else lower_lambda(arg, pdesc, arg_gt);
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
        cls->top_level_internal = cur_class()->top_level_internal;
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

        // Resolve super constructor (accounting for non-static inner superclass `this$0`!)
        std::string super_ctor_desc = "()V";
        bool base_takes_outer = false;
        std::string base_outer_desc;
        if (!base_is_iface) {
            std::vector<std::string> sc_args = super_arg_descs;
            if (base_cs) {
                for (const auto& f : base_cs->fields) {
                    if (f.name == "this$0") {
                        base_takes_outer = true;
                        base_outer_desc = f.descriptor;
                        sc_args.insert(sc_args.begin(), base_outer_desc);
                        break;
                    }
                }
            }
            auto rc = resolve_overload(base_in, "<init>", sc_args);
            if (rc.found) super_ctor_desc = rc.desc;
        }

        // Register skeleton & resolve member signatures of anonymous class
        ClassDecl* raw = cls.get();
        ClassSummary skel;
        skel.access_flags = raw->access_flags;
        skel.name = anon_in;
        skel.super_name = raw->super_internal;
        skel.interfaces = raw->iface_internals;
        register_cls(std::move(skel));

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
            register_cls(std::move(cs));
        }
        generate_bridges_for(raw);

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
        size_t sp_start = (base_takes_outer && !sp.empty() && sp[0] == base_outer_desc && raw->captures_outer_this) ? 1 : 0;
        for (size_t i = sp_start; i < sp.size(); ++i) {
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
            // Insert explicit `super([$outer,] $s..., ...)` call
            auto es = std::make_unique<Stmt>();
            es->kind = Stmt::ExprStmt; es->line = e->line;
            auto sc = std::make_unique<Expr>();
            sc->kind = Expr::MethodCall; sc->name = "super"; sc->line = e->line;
            sc->resolved_owner = raw->super_internal;
            sc->resolved_desc = super_ctor_desc;
            sc->is_super_call = true;
            sc->type_desc = "V";
            if (sp_start == 1) {
                auto oe = std::make_unique<Expr>();
                oe->kind = Expr::Ident; oe->name = "$outer";
                oe->type_desc = "L" + raw->outer_internal + ";";
                sc->args.push_back(std::move(oe));
            }
            for (size_t i = sp_start; i < sp.size(); ++i) {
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
