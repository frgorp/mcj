#include "native/aot_compiler.h"
#include "classpath/class_reader.h"
#include "common/util.h"
#include "java/sema.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace mcj {

namespace {

static inline uint16_t rd_u2(const std::vector<uint8_t>& bc, size_t pc) {
    return (uint16_t(bc[pc]) << 8) | bc[pc + 1];
}
static inline int16_t rd_i2(const std::vector<uint8_t>& bc, size_t pc) {
    return static_cast<int16_t>(rd_u2(bc, pc));
}
static inline int32_t rd_i4(const std::vector<uint8_t>& bc, size_t pc) {
    return (int32_t(bc[pc]) << 24) | (int32_t(bc[pc + 1]) << 16) |
           (int32_t(bc[pc + 2]) << 8) | int32_t(bc[pc + 3]);
}

size_t jvm_len(const std::vector<uint8_t>& bc, size_t pc) {
    uint8_t op = bc[pc];
    switch (op) {
        case 0x10: case 0x12: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19:
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3A: case 0xA9: case 0xBC:
            return 2;
        case 0x11: case 0x13: case 0x14: case 0x84:
        case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
        case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
        case 0xA5: case 0xA6: case 0xA7: case 0xA8:
        case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: case 0xB8:
        case 0xBB: case 0xBD: case 0xC0: case 0xC1: case 0xC6: case 0xC7:
            return 3;
        case 0xC5: return 4;
        case 0xB9: case 0xBA: case 0xC8: case 0xC9: return 5;
        case 0xAA: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
            return (p - pc) + 12 + size_t(hi - lo + 1) * 4;
        }
        case 0xAB: {
            size_t p = (pc + 4) & ~size_t(3);
            int32_t np = rd_i4(bc, p + 4);
            return (p - pc) + 8 + size_t(np) * 8;
        }
        case 0xC4: return (bc[pc + 1] == 0x84) ? 6 : 4;
        default: return 1;
    }
}

std::string mangle(std::string_view s) {
    std::string r;
    r.reserve(s.size() + 8);
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c))) r.push_back(c);
        else if (c == '/') r += "_";
        else if (c == '$') r += "_D_";
        else if (c == '<') r += "_L_";
        else if (c == '>') r += "_G_";
        else if (c == '[') r += "_A_";
        else if (c == ';') r += "_S_";
        else if (c == '(') r += "_P_";
        else if (c == ')') r += "_R_";
        else { char b[8]; std::snprintf(b, sizeof(b), "_%02x_", uint8_t(c)); r += b; }
    }
    return r;
}

std::string cpp_str_lit(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 32 || c >= 127) {
            char b[8]; std::snprintf(b, sizeof(b), "\\x%02x", c); out += b;
        } else out.push_back(char(c));
    }
    out += "\"";
    return out;
}

std::string cpp_type(std::string_view desc) {
    if (desc == "V") return "void";
    if (desc == "J") return "int64_t";
    if (desc == "F") return "float";
    if (desc == "D") return "double";
    if (is_ref_desc(desc)) return "McjObj*";
    return "int32_t";
}

char slot_field(std::string_view desc) {
    if (desc == "J") return 'j';
    if (desc == "F") return 'f';
    if (desc == "D") return 'd';
    if (is_ref_desc(desc)) return 'r';
    return 'i';
}

std::string fn_name(const std::string& owner, const std::string& name, const std::string& desc) {
    return "fn_" + mangle(owner) + "__" + mangle(name) + "__" + hex64(fnv1a_64(desc)).substr(0, 10);
}

std::string vdisp_name(const std::string& name, const std::string& desc) {
    return "vdisp__" + mangle(name) + "__" + hex64(fnv1a_64(desc)).substr(0, 10);
}

std::string field_cpp_name(const std::string& owner, const std::string& name) {
    return "f_" + mangle(owner) + "__" + mangle(name);
}

std::string sfield_cpp_name(const std::string& owner, const std::string& name) {
    return "sf_" + mangle(owner) + "__" + mangle(name);
}

std::string clinit_name(const std::string& owner) {
    return "clinit_" + mangle(owner);
}

std::string cls_struct_name(const std::string& owner) {
    return "Cls_" + mangle(owner);
}

std::string cls_id_name(const std::string& owner) {
    return "CID_" + mangle(owner);
}

// Built-in native runtime header embedded directly in generated C++
const char* MCJ_RUNTIME_HEADER = R"MCJRT(
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <iostream>
#include <string>
#include <vector>

struct McjObj {
    int32_t cls_id = 0;
    explicit McjObj(int32_t id = 0) : cls_id(id) {}
    virtual ~McjObj() = default;
    virtual std::string to_std_string() const {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Obj@%p", static_cast<const void*>(this));
        return buf;
    }
    virtual bool mcj_equals(McjObj* other) const { return this == other; }
    virtual int32_t mcj_hash() const { return static_cast<int32_t>(reinterpret_cast<uintptr_t>(this)); }
};

struct McjSlot {
    int32_t i = 0;
    int64_t j = 0;
    float f = 0.0f;
    double d = 0.0;
    McjObj* r = nullptr;
};

enum BuiltinCid : int32_t {
    CID_OBJECT = 1,
    CID_STRING = 2,
    CID_STRINGBUILDER = 3,
    CID_ARRAY_INT = 4,
    CID_ARRAY_LONG = 5,
    CID_ARRAY_FLOAT = 6,
    CID_ARRAY_DOUBLE = 7,
    CID_ARRAY_BYTE = 8,
    CID_ARRAY_CHAR = 9,
    CID_ARRAY_SHORT = 10,
    CID_ARRAY_BOOL = 11,
    CID_ARRAY_OBJ = 12,
    CID_THROWABLE = 13,
    CID_EXCEPTION = 14,
    CID_RUNTIME_EXCEPTION = 15,
    CID_ILLEGAL_STATE = 16,
    CID_ILLEGAL_ARG = 17,
    CID_NPE = 18,
    CID_ASSERTION_ERROR = 19,
    CID_INTEGER = 20,
    CID_LONG = 21,
    CID_FLOAT = 22,
    CID_DOUBLE = 23,
    CID_BOOLEAN = 24,
    CID_CHARACTER = 25,
    CID_ARRAYLIST = 26,
    CID_ITERATOR = 27,
    CID_CLASS = 28,
    CID_ENUM = 29,
    CID_PRINTSTREAM = 30,
    CID_USER_BASE = 100,
};

struct McjString : McjObj {
    std::string val;
    explicit McjString(std::string s = "") : McjObj(CID_STRING), val(std::move(s)) {}
    std::string to_std_string() const override { return val; }
    bool mcj_equals(McjObj* o) const override {
        if (!o || o->cls_id != CID_STRING) return false;
        return val == static_cast<McjString*>(o)->val;
    }
    int32_t mcj_hash() const override {
        int32_t h = 0;
        for (unsigned char c : val) h = 31 * h + c;
        return h;
    }
};

static inline McjString* mcj_str(const char* s) { return new McjString(s ? s : ""); }
static inline McjString* mcj_str(std::string s) { return new McjString(std::move(s)); }
static inline std::string mcj_to_str(McjObj* o) { return o ? o->to_std_string() : "null"; }

struct McjStringBuilder : McjObj {
    std::string buf;
    McjStringBuilder() : McjObj(CID_STRINGBUILDER) {}
    std::string to_std_string() const override { return buf; }
};

template <typename T, int32_t CID>
struct McjArray : McjObj {
    std::vector<T> elems;
    explicit McjArray(int32_t n = 0) : McjObj(CID), elems(n > 0 ? size_t(n) : 0) {}
    int32_t length() const { return static_cast<int32_t>(elems.size()); }
    McjArray* clone_arr() const {
        auto* c = new McjArray(0);
        c->elems = elems;
        return c;
    }
};

using McjIntArray = McjArray<int32_t, CID_ARRAY_INT>;
using McjLongArray = McjArray<int64_t, CID_ARRAY_LONG>;
using McjFloatArray = McjArray<float, CID_ARRAY_FLOAT>;
using McjDoubleArray = McjArray<double, CID_ARRAY_DOUBLE>;
using McjByteArray = McjArray<int8_t, CID_ARRAY_BYTE>;
using McjCharArray = McjArray<uint16_t, CID_ARRAY_CHAR>;
using McjShortArray = McjArray<int16_t, CID_ARRAY_SHORT>;
using McjBoolArray = McjArray<int8_t, CID_ARRAY_BOOL>;
using McjObjArray = McjArray<McjObj*, CID_ARRAY_OBJ>;

struct McjThrowable : McjObj {
    McjString* message = nullptr;
    McjThrowable(int32_t cid = CID_THROWABLE, McjString* msg = nullptr) : McjObj(cid), message(msg) {}
    std::string to_std_string() const override { return message ? message->val : "Throwable"; }
};

struct McjBoxInt : McjObj { int32_t v; explicit McjBoxInt(int32_t x) : McjObj(CID_INTEGER), v(x) {} std::string to_std_string() const override { return std::to_string(v); } };
struct McjBoxLong : McjObj { int64_t v; explicit McjBoxLong(int64_t x) : McjObj(CID_LONG), v(x) {} std::string to_std_string() const override { return std::to_string(v); } };
struct McjBoxFloat : McjObj { float v; explicit McjBoxFloat(float x) : McjObj(CID_FLOAT), v(x) {} std::string to_std_string() const override { return std::to_string(v); } };
struct McjBoxDouble : McjObj { double v; explicit McjBoxDouble(double x) : McjObj(CID_DOUBLE), v(x) {} std::string to_std_string() const override { return std::to_string(v); } };
struct McjBoxBool : McjObj { int32_t v; explicit McjBoxBool(int32_t x) : McjObj(CID_BOOLEAN), v(x) {} std::string to_std_string() const override { return v ? "true" : "false"; } };
struct McjBoxChar : McjObj { int32_t v; explicit McjBoxChar(int32_t x) : McjObj(CID_CHARACTER), v(x) {} std::string to_std_string() const override { return std::string(1, char(v)); } };

struct McjArrayList : McjObj {
    std::vector<McjObj*> items;
    McjArrayList() : McjObj(CID_ARRAYLIST) {}
};

struct McjIterator : McjObj {
    McjArrayList* list = nullptr;
    size_t idx = 0;
    explicit McjIterator(McjArrayList* l) : McjObj(CID_ITERATOR), list(l) {}
};

struct McjClassObj : McjObj {
    int32_t target_cid = 0;
    std::string name;
    McjClassObj(int32_t tid, std::string n) : McjObj(CID_CLASS), target_cid(tid), name(std::move(n)) {}
};

struct McjEnumBase : McjObj {
    McjString* enum_name = nullptr;
    int32_t enum_ordinal = 0;
    explicit McjEnumBase(int32_t cid) : McjObj(cid) {}
    std::string to_std_string() const override { return enum_name ? enum_name->val : "Enum"; }
};

struct McjPrintStream : McjObj {
    bool is_err = false;
    explicit McjPrintStream(bool e = false) : McjObj(CID_PRINTSTREAM), is_err(e) {}
};

static McjPrintStream g_sys_out(false);
static McjPrintStream g_sys_err(true);

static inline int32_t mcj_array_len(McjObj* o) {
    if (!o) return 0;
    switch (o->cls_id) {
        case CID_ARRAY_INT: return static_cast<McjIntArray*>(o)->length();
        case CID_ARRAY_LONG: return static_cast<McjLongArray*>(o)->length();
        case CID_ARRAY_FLOAT: return static_cast<McjFloatArray*>(o)->length();
        case CID_ARRAY_DOUBLE: return static_cast<McjDoubleArray*>(o)->length();
        case CID_ARRAY_BYTE: return static_cast<McjByteArray*>(o)->length();
        case CID_ARRAY_CHAR: return static_cast<McjCharArray*>(o)->length();
        case CID_ARRAY_SHORT: return static_cast<McjShortArray*>(o)->length();
        case CID_ARRAY_BOOL: return static_cast<McjBoolArray*>(o)->length();
        case CID_ARRAY_OBJ: return static_cast<McjObjArray*>(o)->length();
        default: return 0;
    }
}

static inline McjObj* mcj_array_clone(McjObj* o) {
    if (!o) return nullptr;
    switch (o->cls_id) {
        case CID_ARRAY_INT: return static_cast<McjIntArray*>(o)->clone_arr();
        case CID_ARRAY_LONG: return static_cast<McjLongArray*>(o)->clone_arr();
        case CID_ARRAY_FLOAT: return static_cast<McjFloatArray*>(o)->clone_arr();
        case CID_ARRAY_DOUBLE: return static_cast<McjDoubleArray*>(o)->clone_arr();
        case CID_ARRAY_BYTE: return static_cast<McjByteArray*>(o)->clone_arr();
        case CID_ARRAY_CHAR: return static_cast<McjCharArray*>(o)->clone_arr();
        case CID_ARRAY_SHORT: return static_cast<McjShortArray*>(o)->clone_arr();
        case CID_ARRAY_BOOL: return static_cast<McjBoolArray*>(o)->clone_arr();
        case CID_ARRAY_OBJ: return static_cast<McjObjArray*>(o)->clone_arr();
        default: return o;
    }
}

static inline int64_t mcj_nano_time() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}

static inline int64_t mcj_current_millis() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}
)MCJRT";

class AotEmitter {
public:
    explicit AotEmitter(std::vector<ParsedClass> classes) : classes_(std::move(classes)) {
        for (size_t i = 0; i < classes_.size(); ++i) {
            cls_map_[classes_[i].name] = &classes_[i];
            user_cid_[classes_[i].name] = 100 + int32_t(i);
        }
    }

    std::string find_main_class(const std::string& explicit_main) const {
        if (!explicit_main.empty()) return dot_to_slash(explicit_main);
        for (const auto& c : classes_) {
            for (const auto& m : c.methods) {
                if (m.name == "main" && m.descriptor == "([Ljava/lang/String;)V" && (m.access_flags & ACC_STATIC)) {
                    return c.name;
                }
            }
        }
        return "";
    }

    std::string generate_cpp(const std::string& main_cls, bool emit_exe_main) {
        std::ostringstream out;
        out << MCJ_RUNTIME_HEADER << "\n";

        // 1. Assign class IDs & topological order (superclasses before subclasses)
        std::vector<const ParsedClass*> order;
        std::unordered_set<std::string> vis;
        std::function<void(const ParsedClass*)> topo = [&](const ParsedClass* c) {
            if (!c || !vis.insert(c->name).second) return;
            auto it = cls_map_.find(c->super_name);
            if (it != cls_map_.end()) topo(it->second);
            order.push_back(c);
        };
        for (const auto& c : classes_) topo(&c);

        for (const auto* c : order) {
            out << "constexpr int32_t " << cls_id_name(c->name) << " = " << user_cid_[c->name] << ";\n";
        }
        out << "\n";

        // Forward declare class structs & clinit functions
        for (const auto* c : order) {
            out << "struct " << cls_struct_name(c->name) << ";\n";
            out << "static void " << clinit_name(c->name) << "();\n";
        }
        out << "\n";

        // Runtime type-checking helper (mcj_is_instance)
        out << "static bool mcj_is_instance(McjObj* obj, int32_t target_cid) {\n";
        out << "    if (!obj) return false;\n";
        out << "    if (target_cid == CID_OBJECT || obj->cls_id == target_cid) return true;\n";
        out << "    int32_t c = obj->cls_id;\n";
        out << "    if (target_cid == CID_THROWABLE && c >= CID_THROWABLE && c <= CID_ASSERTION_ERROR) return true;\n";
        out << "    if (target_cid == CID_EXCEPTION && c >= CID_EXCEPTION && c <= CID_NPE) return true;\n";
        out << "    if (target_cid == CID_RUNTIME_EXCEPTION && c >= CID_RUNTIME_EXCEPTION && c <= CID_NPE) return true;\n";
        for (const auto* c : order) {
            std::unordered_set<int32_t> supers;
            collect_supertypes(c->name, supers);
            if (!supers.empty()) {
                out << "    if (c == " << cls_id_name(c->name) << ") {\n";
                for (int32_t sid : supers) out << "        if (target_cid == " << sid << ") return true;\n";
                out << "    }\n";
            }
        }
        out << "    return false;\n}\n\n";

        // 2. Emit class struct definitions (single inheritance + instance fields + virtual toString override!)
        for (const auto* c : order) {
            std::string base = "McjObj";
            if (cls_map_.count(c->super_name)) base = cls_struct_name(c->super_name);
            else if (c->super_name == "java/lang/Enum") base = "McjEnumBase";
            else if (is_throwable_name(c->super_name)) base = "McjThrowable";

            out << "struct " << cls_struct_name(c->name) << " : " << base << " {\n";
            for (const auto& f : c->fields) {
                if (f.access_flags & ACC_STATIC) continue;
                out << "    " << cpp_type(f.descriptor) << " " << field_cpp_name(c->name, f.name) << " = {};\n";
            }
            out << "    explicit " << cls_struct_name(c->name) << "(int32_t id = " << cls_id_name(c->name)
                << ") : " << base << "(id) {}\n";
            // Wire Java toString() into C++ virtual to_std_string() so StringBuilder/println calls user overrides!
            for (const auto& m : c->methods) {
                if (m.name == "toString" && m.descriptor == "()Ljava/lang/String;" && !(m.access_flags & ACC_STATIC) && m.has_code) {
                    out << "    std::string to_std_string() const override;\n";
                }
            }
            out << "};\n";

            // Static fields
            for (const auto& f : c->fields) {
                if (!(f.access_flags & ACC_STATIC)) continue;
                out << "static " << cpp_type(f.descriptor) << " " << sfield_cpp_name(c->name, f.name) << " = ";
                if (f.const_value.kind == ConstValue::INT) out << f.const_value.i;
                else if (f.const_value.kind == ConstValue::LONG) out << f.const_value.i << "LL";
                else if (f.const_value.kind == ConstValue::FLOAT) out << f.const_value.d << "f";
                else if (f.const_value.kind == ConstValue::DOUBLE) out << f.const_value.d;
                else if (f.const_value.kind == ConstValue::STRING) out << "mcj_str(" << cpp_str_lit(f.const_value.s) << ")";
                else out << "{}";
                out << ";\n";
            }
            // Class literal object
            out << "static McjClassObj g_cls_" << mangle(c->name) << "(" << cls_id_name(c->name) << ", " << cpp_str_lit(c->name) << ");\n\n";
        }

        // 3. Collect all user methods & virtual dispatch groups
        struct MethodKey {
            std::string name, desc;
            bool operator<(const MethodKey& o) const { return name != o.name ? name < o.name : desc < o.desc; }
        };
        std::map<MethodKey, std::vector<const ParsedClass*>> vgroups;

        for (const auto* c : order) {
            for (const auto& m : c->methods) {
                if (!m.has_code) continue;
                emit_method_proto(out, *c, m);
                out << ";\n";
                if (!(m.access_flags & ACC_STATIC) && m.name != "<init>" && m.name != "<clinit>") {
                    vgroups[{m.name, m.descriptor}].push_back(c);
                }
            }
        }
        out << "\n";

        // Forward declare virtual dispatchers
        for (const auto& kv : vgroups) {
            emit_vdisp_proto(out, kv.first.name, kv.first.desc);
            out << ";\n";
        }
        out << "\n";

        // Emit virtual dispatchers
        for (const auto& kv : vgroups) {
            emit_vdisp_proto(out, kv.first.name, kv.first.desc);
            out << " {\n";
            std::string ret = parse_method_return_desc(kv.first.desc);
            auto params = parse_method_param_descs(kv.first.desc);
            out << "    if (!self) throw new McjThrowable(CID_NPE, mcj_str(\"NullPointerException\"));\n";
            out << "    switch (self->cls_id) {\n";
            // For every concrete user class, resolve which class's implementation it inherits!
            for (const auto* c : order) {
                const ParsedClass* impl = find_method_impl(c->name, kv.first.name, kv.first.desc);
                if (!impl) continue;
                out << "        case " << cls_id_name(c->name) << ": ";
                if (ret != "V") out << "return ";
                out << fn_name(impl->name, kv.first.name, kv.first.desc) << "(self";
                for (size_t i = 0; i < params.size(); ++i) out << ", a" << i;
                out << ");";
                if (ret == "V") out << " return;";
                out << "\n";
            }
            out << "        default:\n";
            // Builtin fallbacks for Object.toString / Object.equals / Object.hashCode / Enum.name / Enum.ordinal
            if (kv.first.name == "toString" && kv.first.desc == "()Ljava/lang/String;") {
                out << "            return mcj_str(self->to_std_string());\n";
            } else if (kv.first.name == "equals" && kv.first.desc == "(Ljava/lang/Object;)Z") {
                out << "            return self->mcj_equals(a0) ? 1 : 0;\n";
            } else if (kv.first.name == "hashCode" && kv.first.desc == "()I") {
                out << "            return self->mcj_hash();\n";
            } else if (ret != "V") {
                out << "            return {};\n";
            } else {
                out << "            return;\n";
            }
            out << "    }\n}\n\n";
        }

        // 4. Emit method bodies + clinit guards + to_std_string bridges
        for (const auto* c : order) {
            bool has_clinit = false;
            for (const auto& m : c->methods) {
                if (!m.has_code) continue;
                if (m.name == "<clinit>") has_clinit = true;
                emit_method_body(out, *c, m, vgroups);
                if (m.name == "toString" && m.descriptor == "()Ljava/lang/String;" && !(m.access_flags & ACC_STATIC)) {
                    out << "std::string " << cls_struct_name(c->name) << "::to_std_string() const {\n"
                        << "    McjObj* s = " << fn_name(c->name, m.name, m.descriptor) << "(const_cast<" << cls_struct_name(c->name) << "*>(this));\n"
                        << "    return mcj_to_str(s);\n}\n\n";
                }
            }
            out << "static void " << clinit_name(c->name) << "() {\n"
                << "    static bool done = false;\n"
                << "    if (done) return;\n"
                << "    done = true;\n";
            if (cls_map_.count(c->super_name)) {
                out << "    " << clinit_name(c->super_name) << "();\n";
            }
            if (has_clinit) {
                out << "    " << fn_name(c->name, "<clinit>", "()V") << "();\n";
            }
            out << "}\n\n";
        }

        // 5. Emit native C++ main() entry point (or exported C entry for shared library)
        if (emit_exe_main && !main_cls.empty()) {
            out << "int main(int argc, char** argv) {\n"
                << "    try {\n"
                << "        " << clinit_name(main_cls) << "();\n"
                << "        auto* args = new McjObjArray(argc > 1 ? argc - 1 : 0);\n"
                << "        for (int i = 1; i < argc; ++i) args->elems[i - 1] = mcj_str(argv[i]);\n"
                << "        " << fn_name(main_cls, "main", "([Ljava/lang/String;)V") << "(args);\n"
                << "        return 0;\n"
                << "    } catch (McjObj* ex) {\n"
                << "        std::cerr << \"Uncaught exception: \" << mcj_to_str(ex) << \"\\n\";\n"
                << "        return 1;\n"
                << "    }\n}\n";
        } else if (!emit_exe_main && !main_cls.empty()) {
            out << "extern \"C\" int mcj_aot_main() {\n"
                << "    try {\n"
                << "        " << clinit_name(main_cls) << "();\n"
                << "        auto* args = new McjObjArray(0);\n"
                << "        " << fn_name(main_cls, "main", "([Ljava/lang/String;)V") << "(args);\n"
                << "        return 0;\n"
                << "    } catch (McjObj* ex) {\n"
                << "        std::cerr << \"Uncaught exception: \" << mcj_to_str(ex) << \"\\n\";\n"
                << "        return 1;\n"
                << "    }\n}\n";
        }

        return out.str();
    }

private:
    std::vector<ParsedClass> classes_;
    std::unordered_map<std::string, const ParsedClass*> cls_map_;
    std::unordered_map<std::string, int32_t> user_cid_;

    static bool is_throwable_name(const std::string& n) {
        return n == "java/lang/Throwable" || n == "java/lang/Exception" ||
               n == "java/lang/RuntimeException" || n == "java/lang/IllegalStateException" ||
               n == "java/lang/IllegalArgumentException" || n == "java/lang/NullPointerException" ||
               n == "java/lang/AssertionError";
    }

    int32_t class_id_for(const std::string& internal_name) const {
        auto it = user_cid_.find(internal_name);
        if (it != user_cid_.end()) return it->second;
        if (internal_name == "java/lang/Object") return 1;
        if (internal_name == "java/lang/String") return 2;
        if (internal_name == "java/lang/StringBuilder") return 3;
        if (internal_name == "java/lang/Throwable") return 13;
        if (internal_name == "java/lang/Exception") return 14;
        if (internal_name == "java/lang/RuntimeException") return 15;
        if (internal_name == "java/lang/IllegalStateException") return 16;
        if (internal_name == "java/lang/IllegalArgumentException") return 17;
        if (internal_name == "java/lang/NullPointerException") return 18;
        if (internal_name == "java/lang/AssertionError") return 19;
        if (internal_name == "java/lang/Integer") return 20;
        if (internal_name == "java/lang/Long") return 21;
        if (internal_name == "java/lang/Float") return 22;
        if (internal_name == "java/lang/Double") return 23;
        if (internal_name == "java/lang/Boolean") return 24;
        if (internal_name == "java/lang/Character") return 25;
        if (internal_name == "java/util/ArrayList" || internal_name == "java/util/List") return 26;
        if (internal_name == "java/lang/Enum") return 29;
        return 1;
    }

    void collect_supertypes(const std::string& name, std::unordered_set<int32_t>& out) const {
        auto it = cls_map_.find(name);
        if (it == cls_map_.end()) return;
        const ParsedClass* c = it->second;
        if (!c->super_name.empty()) {
            out.insert(class_id_for(c->super_name));
            collect_supertypes(c->super_name, out);
        }
        for (const auto& inf : c->interfaces) {
            out.insert(class_id_for(inf));
            collect_supertypes(inf, out);
        }
    }

    const ParsedClass* find_method_impl(const std::string& start_cls, const std::string& name, const std::string& desc) const {
        std::string cur = start_cls;
        while (!cur.empty()) {
            auto it = cls_map_.find(cur);
            if (it == cls_map_.end()) break;
            for (const auto& m : it->second->methods) {
                if (m.name == name && m.descriptor == desc && m.has_code) return it->second;
            }
            cur = it->second->super_name;
        }
        return nullptr;
    }

    std::string find_field_owner(const std::string& start_cls, const std::string& fname, bool is_static) const {
        std::string cur = start_cls;
        while (!cur.empty()) {
            auto it = cls_map_.find(cur);
            if (it == cls_map_.end()) break;
            for (const auto& f : it->second->fields) {
                if (f.name == fname && (((f.access_flags & ACC_STATIC) != 0) == is_static)) return cur;
            }
            cur = it->second->super_name;
        }
        return start_cls;
    }

    void emit_method_proto(std::ostringstream& out, const ParsedClass& c, const ParsedMethod& m) const {
        std::string ret = parse_method_return_desc(m.descriptor);
        auto params = parse_method_param_descs(m.descriptor);
        bool is_static = (m.access_flags & ACC_STATIC) != 0;
        out << "static " << cpp_type(ret) << " " << fn_name(c.name, m.name, m.descriptor) << "(";
        bool first = true;
        if (!is_static) { out << "McjObj* p_this"; first = false; }
        for (size_t i = 0; i < params.size(); ++i) {
            if (!first) out << ", ";
            out << cpp_type(params[i]) << " p_" << i;
            first = false;
        }
        out << ")";
    }

    void emit_vdisp_proto(std::ostringstream& out, const std::string& name, const std::string& desc) const {
        std::string ret = parse_method_return_desc(desc);
        auto params = parse_method_param_descs(desc);
        out << "static " << cpp_type(ret) << " " << vdisp_name(name, desc) << "(McjObj* self";
        for (size_t i = 0; i < params.size(); ++i) out << ", " << cpp_type(params[i]) << " a" << i;
        out << ")";
    }

    template <typename VMap>
    void emit_method_body(std::ostringstream& out, const ParsedClass& cls, const ParsedMethod& m, const VMap& vgroups) {
        emit_method_proto(out, cls, m);
        out << " {\n";

        const auto& bc = m.code.bytecode;
        auto params = parse_method_param_descs(m.descriptor);
        bool is_static = (m.access_flags & ACC_STATIC) != 0;
        bool has_ex = !m.code.exceptions.empty();

        // Simulate stack depth per PC
        std::vector<int> depth(bc.size(), -1);
        std::queue<size_t> q;
        auto enq = [&](size_t pc, int d) {
            if (pc < bc.size() && depth[pc] < 0) { depth[pc] = d; q.push(pc); }
        };
        enq(0, 0);
        for (const auto& ex : m.code.exceptions) enq(ex.handler_pc, 1);

        int max_d = 4;
        while (!q.empty()) {
            size_t pc = q.front(); q.pop();
            int d = depth[pc];
            if (d > max_d) max_d = d;
            uint8_t op = bc[pc];
            size_t len = jvm_len(bc, pc);
            int nd = d;
            bool ft = true;
            std::vector<size_t> tgts;

            switch (op) {
                case 0x00: break;
                case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                case 0x0B: case 0x0C: case 0x0D: case 0x10: case 0x11: case 0x12: case 0x13:
                case 0x15: case 0x17: case 0x19:
                case 0x1A: case 0x1B: case 0x1C: case 0x1D:
                case 0x22: case 0x23: case 0x24: case 0x25:
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0xBB: nd += 1; break;
                case 0x09: case 0x0A: case 0x0E: case 0x0F: case 0x14:
                case 0x16: case 0x18: case 0x1E: case 0x1F: case 0x20: case 0x21:
                case 0x26: case 0x27: case 0x28: case 0x29: nd += 2; break;
                case 0x2E: case 0x30: case 0x32: case 0x33: case 0x34: case 0x35: nd -= 1; break;
                case 0x2F: case 0x31: break;
                case 0x36: case 0x38: case 0x3A:
                case 0x3B: case 0x3C: case 0x3D: case 0x3E:
                case 0x43: case 0x44: case 0x45: case 0x46:
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x57: nd -= 1; break;
                case 0x37: case 0x39: case 0x3F: case 0x40: case 0x41: case 0x42:
                case 0x47: case 0x48: case 0x49: case 0x4A: case 0x58: nd -= 2; break;
                case 0x4F: case 0x51: case 0x53: case 0x54: case 0x55: case 0x56: nd -= 3; break;
                case 0x50: case 0x52: nd -= 4; break;
                case 0x59: case 0x5A: case 0x5B: nd += 1; break;
                case 0x5C: case 0x5D: case 0x5E: nd += 2; break;
                case 0x60: case 0x62: case 0x64: case 0x66: case 0x68: case 0x6A:
                case 0x6C: case 0x6E: case 0x70: case 0x72: case 0x78: case 0x7A:
                case 0x7C: case 0x7E: case 0x80: case 0x82:
                case 0x79: case 0x7B: case 0x7D: case 0x88: case 0x89: case 0x8E: case 0x90:
                case 0x95: case 0x96: nd -= 1; break;
                case 0x61: case 0x63: case 0x65: case 0x67: case 0x69: case 0x6B:
                case 0x6D: case 0x6F: case 0x71: case 0x73: case 0x7F: case 0x81: case 0x83: nd -= 2; break;
                case 0x85: case 0x87: case 0x8C: case 0x8D: nd += 1; break;
                case 0x94: case 0x97: case 0x98: nd -= 3; break;
                case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                case 0xC6: case 0xC7: nd -= 1; tgts.push_back(size_t(int32_t(pc) + rd_i2(bc, pc + 1))); break;
                case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                case 0xA5: case 0xA6: nd -= 2; tgts.push_back(size_t(int32_t(pc) + rd_i2(bc, pc + 1))); break;
                case 0xA7: tgts.push_back(size_t(int32_t(pc) + rd_i2(bc, pc + 1))); ft = false; break;
                case 0xC8: tgts.push_back(size_t(int32_t(pc) + rd_i4(bc, pc + 1))); ft = false; break;
                case 0xAA: {
                    nd -= 1; size_t p = (pc + 4) & ~size_t(3);
                    tgts.push_back(size_t(int32_t(pc) + rd_i4(bc, p)));
                    int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                    for (int32_t k = 0; k <= hi - lo; ++k) tgts.push_back(size_t(int32_t(pc) + rd_i4(bc, p + 12 + k * 4)));
                    ft = false; break;
                }
                case 0xAB: {
                    nd -= 1; size_t p = (pc + 4) & ~size_t(3);
                    tgts.push_back(size_t(int32_t(pc) + rd_i4(bc, p)));
                    int32_t np = rd_i4(bc, p + 4);
                    for (int32_t k = 0; k < np; ++k) tgts.push_back(size_t(int32_t(pc) + rd_i4(bc, p + 8 + k * 8 + 4)));
                    ft = false; break;
                }
                case 0xAC: case 0xAD: case 0xAE: case 0xAF: case 0xB0: case 0xB1: case 0xBF: ft = false; break;
                case 0xB2: { std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc); nd += is_wide_desc(dc) ? 2 : 1; break; }
                case 0xB3: { std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc); nd -= is_wide_desc(dc) ? 2 : 1; break; }
                case 0xB4: { std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc); nd += is_wide_desc(dc) ? 1 : 0; break; }
                case 0xB5: { std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc); nd -= is_wide_desc(dc) ? 3 : 2; break; }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    auto mp = parse_method_param_descs(dc);
                    if (op != 0xB8) nd -= 1;
                    for (const auto& pd : mp) nd -= is_wide_desc(pd) ? 2 : 1;
                    std::string rt = parse_method_return_desc(dc);
                    if (rt != "V") nd += is_wide_desc(rt) ? 2 : 1;
                    break;
                }
                case 0xC2: case 0xC3: nd -= 1; break;
                default: break;
            }
            if (nd > max_d) max_d = nd;
            if (ft && pc + len < bc.size()) enq(pc + len, nd);
            for (size_t t : tgts) enq(t, nd);
        }

        // Declare locals & operand stack slots
        int nloc = std::max<int>(m.code.max_locals, 1);
        out << "    McjSlot L[" << (nloc + 2) << "], S[" << (max_d + 4) << "];\n";
        // Bind incoming params to L[0..]
        int slot = 0;
        if (!is_static) { out << "    L[0].r = p_this;\n"; slot = 1; }
        for (size_t i = 0; i < params.size(); ++i) {
            out << "    L[" << slot << "]." << slot_field(params[i]) << " = p_" << i << ";\n";
            slot += is_wide_desc(params[i]) ? 2 : 1;
        }

        if (has_ex) {
            out << "    int32_t __pc = 0, __entry = 0;\n";
            out << "    while (true) { try {\n";
            out << "    switch (__entry) { case 0: goto L_0;";
            std::set<uint16_t> hset;
            for (const auto& ex : m.code.exceptions) hset.insert(ex.handler_pc);
            for (uint16_t h : hset) out << " case " << h << ": goto L_" << h << ";";
            out << " }\n";
        }

        for (size_t pc = 0; pc < bc.size(); ) {
            size_t len = jvm_len(bc, pc);
            if (depth[pc] < 0) { pc += len; continue; }
            int sp = depth[pc];
            out << "L_" << pc << ":;\n";
            if (has_ex) out << "    __pc = " << pc << ";\n";

            uint8_t op = bc[pc];
            switch (op) {
                case 0x00: break;
                case 0x01: out << "    S[" << sp << "].r = nullptr;\n"; break;
                case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08:
                    out << "    S[" << sp << "].i = " << (int(op) - 0x03) << ";\n"; break;
                case 0x09: out << "    S[" << sp << "].j = 0LL;\n"; break;
                case 0x0A: out << "    S[" << sp << "].j = 1LL;\n"; break;
                case 0x0B: out << "    S[" << sp << "].f = 0.0f;\n"; break;
                case 0x0C: out << "    S[" << sp << "].f = 1.0f;\n"; break;
                case 0x0D: out << "    S[" << sp << "].f = 2.0f;\n"; break;
                case 0x0E: out << "    S[" << sp << "].d = 0.0;\n"; break;
                case 0x0F: out << "    S[" << sp << "].d = 1.0;\n"; break;
                case 0x10: out << "    S[" << sp << "].i = " << int(int8_t(bc[pc + 1])) << ";\n"; break;
                case 0x11: out << "    S[" << sp << "].i = " << rd_i2(bc, pc + 1) << ";\n"; break;
                case 0x12: case 0x13: {
                    uint16_t idx = (op == 0x12) ? bc[pc + 1] : rd_u2(bc, pc + 1);
                    const auto& e = cls.cp[idx];
                    if (e.tag == 3) out << "    S[" << sp << "].i = " << e.int_val << ";\n";
                    else if (e.tag == 4) out << "    S[" << sp << "].f = " << e.float_val << "f;\n";
                    else if (e.tag == 8) out << "    S[" << sp << "].r = mcj_str(" << cpp_str_lit(cls.cp_utf8(e.idx1)) << ");\n";
                    else if (e.tag == 7) {
                        std::string cn = cls.cp_utf8(e.idx1);
                        if (cls_map_.count(cn)) out << "    S[" << sp << "].r = &g_cls_" << mangle(cn) << ";\n";
                        else out << "    S[" << sp << "].r = new McjClassObj(" << class_id_for(cn) << ", " << cpp_str_lit(cn) << ");\n";
                    }
                    break;
                }
                case 0x14: {
                    const auto& e = cls.cp[rd_u2(bc, pc + 1)];
                    if (e.tag == 5) out << "    S[" << sp << "].j = " << e.long_val << "LL;\n";
                    else if (e.tag == 6) out << "    S[" << sp << "].d = " << e.double_val << ";\n";
                    break;
                }
                case 0x15: out << "    S[" << sp << "].i = L[" << int(bc[pc + 1]) << "].i;\n"; break;
                case 0x16: out << "    S[" << sp << "].j = L[" << int(bc[pc + 1]) << "].j;\n"; break;
                case 0x17: out << "    S[" << sp << "].f = L[" << int(bc[pc + 1]) << "].f;\n"; break;
                case 0x18: out << "    S[" << sp << "].d = L[" << int(bc[pc + 1]) << "].d;\n"; break;
                case 0x19: out << "    S[" << sp << "].r = L[" << int(bc[pc + 1]) << "].r;\n"; break;
                case 0x1A: case 0x1B: case 0x1C: case 0x1D: out << "    S[" << sp << "].i = L[" << (op - 0x1A) << "].i;\n"; break;
                case 0x1E: case 0x1F: case 0x20: case 0x21: out << "    S[" << sp << "].j = L[" << (op - 0x1E) << "].j;\n"; break;
                case 0x22: case 0x23: case 0x24: case 0x25: out << "    S[" << sp << "].f = L[" << (op - 0x22) << "].f;\n"; break;
                case 0x26: case 0x27: case 0x28: case 0x29: out << "    S[" << sp << "].d = L[" << (op - 0x26) << "].d;\n"; break;
                case 0x2A: case 0x2B: case 0x2C: case 0x2D: out << "    S[" << sp << "].r = L[" << (op - 0x2A) << "].r;\n"; break;

                case 0x2E: out << "    S[" << (sp - 2) << "].i = static_cast<McjIntArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x2F: out << "    S[" << (sp - 2) << "].j = static_cast<McjLongArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x30: out << "    S[" << (sp - 2) << "].f = static_cast<McjFloatArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x31: out << "    S[" << (sp - 2) << "].d = static_cast<McjDoubleArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x32: out << "    S[" << (sp - 2) << "].r = static_cast<McjObjArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x33: out << "    S[" << (sp - 2) << "].i = static_cast<McjByteArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x34: out << "    S[" << (sp - 2) << "].i = static_cast<McjCharArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;
                case 0x35: out << "    S[" << (sp - 2) << "].i = static_cast<McjShortArray*>(S[" << (sp - 2) << "].r)->elems[S[" << (sp - 1) << "].i];\n"; break;

                case 0x36: out << "    L[" << int(bc[pc + 1]) << "].i = S[" << (sp - 1) << "].i;\n"; break;
                case 0x37: out << "    L[" << int(bc[pc + 1]) << "].j = S[" << (sp - 2) << "].j;\n"; break;
                case 0x38: out << "    L[" << int(bc[pc + 1]) << "].f = S[" << (sp - 1) << "].f;\n"; break;
                case 0x39: out << "    L[" << int(bc[pc + 1]) << "].d = S[" << (sp - 2) << "].d;\n"; break;
                case 0x3A: out << "    L[" << int(bc[pc + 1]) << "].r = S[" << (sp - 1) << "].r;\n"; break;
                case 0x3B: case 0x3C: case 0x3D: case 0x3E: out << "    L[" << (op - 0x3B) << "].i = S[" << (sp - 1) << "].i;\n"; break;
                case 0x3F: case 0x40: case 0x41: case 0x42: out << "    L[" << (op - 0x3F) << "].j = S[" << (sp - 2) << "].j;\n"; break;
                case 0x43: case 0x44: case 0x45: case 0x46: out << "    L[" << (op - 0x43) << "].f = S[" << (sp - 1) << "].f;\n"; break;
                case 0x47: case 0x48: case 0x49: case 0x4A: out << "    L[" << (op - 0x47) << "].d = S[" << (sp - 2) << "].d;\n"; break;
                case 0x4B: case 0x4C: case 0x4D: case 0x4E: out << "    L[" << (op - 0x4B) << "].r = S[" << (sp - 1) << "].r;\n"; break;

                case 0x4F: out << "    static_cast<McjIntArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = S[" << (sp - 1) << "].i;\n"; break;
                case 0x50: out << "    static_cast<McjLongArray*>(S[" << (sp - 4) << "].r)->elems[S[" << (sp - 3) << "].i] = S[" << (sp - 2) << "].j;\n"; break;
                case 0x51: out << "    static_cast<McjFloatArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = S[" << (sp - 1) << "].f;\n"; break;
                case 0x52: out << "    static_cast<McjDoubleArray*>(S[" << (sp - 4) << "].r)->elems[S[" << (sp - 3) << "].i] = S[" << (sp - 2) << "].d;\n"; break;
                case 0x53: out << "    static_cast<McjObjArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = S[" << (sp - 1) << "].r;\n"; break;
                case 0x54: out << "    static_cast<McjByteArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = int8_t(S[" << (sp - 1) << "].i);\n"; break;
                case 0x55: out << "    static_cast<McjCharArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = uint16_t(S[" << (sp - 1) << "].i);\n"; break;
                case 0x56: out << "    static_cast<McjShortArray*>(S[" << (sp - 3) << "].r)->elems[S[" << (sp - 2) << "].i] = int16_t(S[" << (sp - 1) << "].i);\n"; break;

                case 0x57: case 0x58: break;
                case 0x59: out << "    S[" << sp << "] = S[" << (sp - 1) << "];\n"; break;
                case 0x5A: out << "    S[" << sp << "] = S[" << (sp - 1) << "]; S[" << (sp - 1) << "] = S[" << (sp - 2) << "]; S[" << (sp - 2) << "] = S[" << sp << "];\n"; break;
                case 0x5C: out << "    S[" << sp << "] = S[" << (sp - 2) << "]; S[" << (sp + 1) << "] = S[" << (sp - 1) << "];\n"; break;
                case 0x5F: out << "    std::swap(S[" << (sp - 1) << "], S[" << (sp - 2) << "]);\n"; break;

                case 0x60: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) + uint32_t(S[" << (sp - 1) << "].i));\n"; break;
                case 0x64: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) - uint32_t(S[" << (sp - 1) << "].i));\n"; break;
                case 0x68: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) * uint32_t(S[" << (sp - 1) << "].i));\n"; break;
                case 0x6C: out << "    S[" << (sp - 2) << "].i = S[" << (sp - 2) << "].i / S[" << (sp - 1) << "].i;\n"; break;
                case 0x70: out << "    S[" << (sp - 2) << "].i = S[" << (sp - 2) << "].i % S[" << (sp - 1) << "].i;\n"; break;
                case 0x74: out << "    S[" << (sp - 1) << "].i = -S[" << (sp - 1) << "].i;\n"; break;
                case 0x78: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) << (S[" << (sp - 1) << "].i & 31));\n"; break;
                case 0x7A: out << "    S[" << (sp - 2) << "].i = S[" << (sp - 2) << "].i >> (S[" << (sp - 1) << "].i & 31);\n"; break;
                case 0x7C: out << "    S[" << (sp - 2) << "].i = int32_t(uint32_t(S[" << (sp - 2) << "].i) >> (S[" << (sp - 1) << "].i & 31));\n"; break;
                case 0x7E: out << "    S[" << (sp - 2) << "].i &= S[" << (sp - 1) << "].i;\n"; break;
                case 0x80: out << "    S[" << (sp - 2) << "].i |= S[" << (sp - 1) << "].i;\n"; break;
                case 0x82: out << "    S[" << (sp - 2) << "].i ^= S[" << (sp - 1) << "].i;\n"; break;
                case 0x84: out << "    L[" << int(bc[pc + 1]) << "].i += " << int(int8_t(bc[pc + 2])) << ";\n"; break;

                case 0x61: out << "    S[" << (sp - 4) << "].j += S[" << (sp - 2) << "].j;\n"; break;
                case 0x65: out << "    S[" << (sp - 4) << "].j -= S[" << (sp - 2) << "].j;\n"; break;
                case 0x69: out << "    S[" << (sp - 4) << "].j *= S[" << (sp - 2) << "].j;\n"; break;
                case 0x6D: out << "    S[" << (sp - 4) << "].j /= S[" << (sp - 2) << "].j;\n"; break;
                case 0x71: out << "    S[" << (sp - 4) << "].j %= S[" << (sp - 2) << "].j;\n"; break;
                case 0x75: out << "    S[" << (sp - 2) << "].j = -S[" << (sp - 2) << "].j;\n"; break;
                case 0x79: out << "    S[" << (sp - 3) << "].j = int64_t(uint64_t(S[" << (sp - 3) << "].j) << (S[" << (sp - 1) << "].i & 63));\n"; break;
                case 0x7B: out << "    S[" << (sp - 3) << "].j = S[" << (sp - 3) << "].j >> (S[" << (sp - 1) << "].i & 63);\n"; break;
                case 0x7D: out << "    S[" << (sp - 3) << "].j = int64_t(uint64_t(S[" << (sp - 3) << "].j) >> (S[" << (sp - 1) << "].i & 63));\n"; break;
                case 0x7F: out << "    S[" << (sp - 4) << "].j &= S[" << (sp - 2) << "].j;\n"; break;
                case 0x81: out << "    S[" << (sp - 4) << "].j |= S[" << (sp - 2) << "].j;\n"; break;
                case 0x83: out << "    S[" << (sp - 4) << "].j ^= S[" << (sp - 2) << "].j;\n"; break;

                case 0x62: out << "    S[" << (sp - 2) << "].f += S[" << (sp - 1) << "].f;\n"; break;
                case 0x66: out << "    S[" << (sp - 2) << "].f -= S[" << (sp - 1) << "].f;\n"; break;
                case 0x6A: out << "    S[" << (sp - 2) << "].f *= S[" << (sp - 1) << "].f;\n"; break;
                case 0x6E: out << "    S[" << (sp - 2) << "].f /= S[" << (sp - 1) << "].f;\n"; break;
                case 0x72: out << "    S[" << (sp - 2) << "].f = std::fmod(S[" << (sp - 2) << "].f, S[" << (sp - 1) << "].f);\n"; break;
                case 0x76: out << "    S[" << (sp - 1) << "].f = -S[" << (sp - 1) << "].f;\n"; break;

                case 0x63: out << "    S[" << (sp - 4) << "].d += S[" << (sp - 2) << "].d;\n"; break;
                case 0x67: out << "    S[" << (sp - 4) << "].d -= S[" << (sp - 2) << "].d;\n"; break;
                case 0x6B: out << "    S[" << (sp - 4) << "].d *= S[" << (sp - 2) << "].d;\n"; break;
                case 0x6F: out << "    S[" << (sp - 4) << "].d /= S[" << (sp - 2) << "].d;\n"; break;
                case 0x73: out << "    S[" << (sp - 4) << "].d = std::fmod(S[" << (sp - 4) << "].d, S[" << (sp - 2) << "].d);\n"; break;
                case 0x77: out << "    S[" << (sp - 2) << "].d = -S[" << (sp - 2) << "].d;\n"; break;

                case 0x85: out << "    S[" << (sp - 1) << "].j = int64_t(S[" << (sp - 1) << "].i);\n"; break;
                case 0x86: out << "    S[" << (sp - 1) << "].f = float(S[" << (sp - 1) << "].i);\n"; break;
                case 0x87: out << "    S[" << (sp - 1) << "].d = double(S[" << (sp - 1) << "].i);\n"; break;
                case 0x88: out << "    S[" << (sp - 2) << "].i = int32_t(S[" << (sp - 2) << "].j);\n"; break;
                case 0x89: out << "    S[" << (sp - 2) << "].f = float(S[" << (sp - 2) << "].j);\n"; break;
                case 0x8A: out << "    S[" << (sp - 2) << "].d = double(S[" << (sp - 2) << "].j);\n"; break;
                case 0x8B: out << "    S[" << (sp - 1) << "].i = int32_t(S[" << (sp - 1) << "].f);\n"; break;
                case 0x8C: out << "    S[" << (sp - 1) << "].j = int64_t(S[" << (sp - 1) << "].f);\n"; break;
                case 0x8D: out << "    S[" << (sp - 1) << "].d = double(S[" << (sp - 1) << "].f);\n"; break;
                case 0x8E: out << "    S[" << (sp - 2) << "].i = int32_t(S[" << (sp - 2) << "].d);\n"; break;
                case 0x8F: out << "    S[" << (sp - 2) << "].j = int64_t(S[" << (sp - 2) << "].d);\n"; break;
                case 0x90: out << "    S[" << (sp - 2) << "].f = float(S[" << (sp - 2) << "].d);\n"; break;
                case 0x91: out << "    S[" << (sp - 1) << "].i = int8_t(S[" << (sp - 1) << "].i);\n"; break;
                case 0x92: out << "    S[" << (sp - 1) << "].i = uint16_t(S[" << (sp - 1) << "].i);\n"; break;
                case 0x93: out << "    S[" << (sp - 1) << "].i = int16_t(S[" << (sp - 1) << "].i);\n"; break;

                case 0x94: out << "    S[" << (sp - 4) << "].i = (S[" << (sp - 4) << "].j < S[" << (sp - 2) << "].j) ? -1 : ((S[" << (sp - 4) << "].j > S[" << (sp - 2) << "].j) ? 1 : 0);\n"; break;
                case 0x95: case 0x96: out << "    S[" << (sp - 2) << "].i = (S[" << (sp - 2) << "].f < S[" << (sp - 1) << "].f) ? -1 : ((S[" << (sp - 2) << "].f > S[" << (sp - 1) << "].f) ? 1 : 0);\n"; break;
                case 0x97: case 0x98: out << "    S[" << (sp - 4) << "].i = (S[" << (sp - 4) << "].d < S[" << (sp - 2) << "].d) ? -1 : ((S[" << (sp - 4) << "].d > S[" << (sp - 2) << "].d) ? 1 : 0);\n"; break;

                case 0x99: out << "    if (S[" << (sp - 1) << "].i == 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0x9A: out << "    if (S[" << (sp - 1) << "].i != 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0x9B: out << "    if (S[" << (sp - 1) << "].i < 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0x9C: out << "    if (S[" << (sp - 1) << "].i >= 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0x9D: out << "    if (S[" << (sp - 1) << "].i > 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0x9E: out << "    if (S[" << (sp - 1) << "].i <= 0) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;

                case 0x9F: out << "    if (S[" << (sp - 2) << "].i == S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA0: out << "    if (S[" << (sp - 2) << "].i != S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA1: out << "    if (S[" << (sp - 2) << "].i < S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA2: out << "    if (S[" << (sp - 2) << "].i >= S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA3: out << "    if (S[" << (sp - 2) << "].i > S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA4: out << "    if (S[" << (sp - 2) << "].i <= S[" << (sp - 1) << "].i) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA5: out << "    if (S[" << (sp - 2) << "].r == S[" << (sp - 1) << "].r) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA6: out << "    if (S[" << (sp - 2) << "].r != S[" << (sp - 1) << "].r) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xC6: out << "    if (S[" << (sp - 1) << "].r == nullptr) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xC7: out << "    if (S[" << (sp - 1) << "].r != nullptr) goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xA7: out << "    goto L_" << (int32_t(pc) + rd_i2(bc, pc + 1)) << ";\n"; break;
                case 0xC8: out << "    goto L_" << (int32_t(pc) + rd_i4(bc, pc + 1)) << ";\n"; break;

                case 0xAA: {
                    size_t p = (pc + 4) & ~size_t(3);
                    int32_t def = int32_t(pc) + rd_i4(bc, p);
                    int32_t lo = rd_i4(bc, p + 4), hi = rd_i4(bc, p + 8);
                    out << "    switch (S[" << (sp - 1) << "].i) {\n";
                    for (int32_t k = 0; k <= hi - lo; ++k) {
                        out << "        case " << (lo + k) << ": goto L_" << (int32_t(pc) + rd_i4(bc, p + 12 + k * 4)) << ";\n";
                    }
                    out << "        default: goto L_" << def << ";\n    }\n";
                    break;
                }
                case 0xAB: {
                    size_t p = (pc + 4) & ~size_t(3);
                    int32_t def = int32_t(pc) + rd_i4(bc, p);
                    int32_t np = rd_i4(bc, p + 4);
                    out << "    switch (S[" << (sp - 1) << "].i) {\n";
                    for (int32_t k = 0; k < np; ++k) {
                        out << "        case " << rd_i4(bc, p + 8 + k * 8) << ": goto L_" << (int32_t(pc) + rd_i4(bc, p + 8 + k * 8 + 4)) << ";\n";
                    }
                    out << "        default: goto L_" << def << ";\n    }\n";
                    break;
                }

                case 0xAC: out << "    return S[" << (sp - 1) << "].i;\n"; break;
                case 0xAD: out << "    return S[" << (sp - 2) << "].j;\n"; break;
                case 0xAE: out << "    return S[" << (sp - 1) << "].f;\n"; break;
                case 0xAF: out << "    return S[" << (sp - 2) << "].d;\n"; break;
                case 0xB0: out << "    return S[" << (sp - 1) << "].r;\n"; break;
                case 0xB1: out << "    return;\n"; break;

                case 0xB2: { // getstatic
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    if (o == "java/lang/System" && n == "out") out << "    S[" << sp << "].r = &g_sys_out;\n";
                    else if (o == "java/lang/System" && n == "err") out << "    S[" << sp << "].r = &g_sys_err;\n";
                    else if (cls_map_.count(o)) {
                        std::string fo = find_field_owner(o, n, true);
                        out << "    " << clinit_name(fo) << "(); S[" << sp << "]." << slot_field(dc) << " = " << sfield_cpp_name(fo, n) << ";\n";
                    } else {
                        out << "    S[" << sp << "]." << slot_field(dc) << " = {};\n";
                    }
                    break;
                }
                case 0xB3: { // putstatic
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                    if (cls_map_.count(o)) {
                        std::string fo = find_field_owner(o, n, true);
                        out << "    " << sfield_cpp_name(fo, n) << " = S[" << vsp << "]." << slot_field(dc) << ";\n";
                    }
                    break;
                }
                case 0xB4: { // getfield
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    std::string fo = find_field_owner(o, n, false);
                    out << "    S[" << (sp - 1) << "]." << slot_field(dc) << " = static_cast<" << cls_struct_name(fo)
                        << "*>(S[" << (sp - 1) << "].r)->" << field_cpp_name(fo, n) << ";\n";
                    break;
                }
                case 0xB5: { // putfield
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    std::string fo = find_field_owner(o, n, false);
                    int vsp = is_wide_desc(dc) ? (sp - 2) : (sp - 1);
                    int osp = vsp - 1;
                    out << "    static_cast<" << cls_struct_name(fo) << "*>(S[" << osp << "].r)->"
                        << field_cpp_name(fo, n) << " = S[" << vsp << "]." << slot_field(dc) << ";\n";
                    break;
                }
                case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                    std::string o, n, dc; cls.cp_member(rd_u2(bc, pc + 1), o, n, dc);
                    emit_invoke(out, op, sp, o, n, dc, vgroups);
                    break;
                }
                case 0xBB: { // new
                    std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                    if (cls_map_.count(cn)) {
                        out << "    " << clinit_name(cn) << "(); S[" << sp << "].r = new " << cls_struct_name(cn) << "();\n";
                    } else if (cn == "java/lang/StringBuilder") {
                        out << "    S[" << sp << "].r = new McjStringBuilder();\n";
                    } else if (cn == "java/util/ArrayList") {
                        out << "    S[" << sp << "].r = new McjArrayList();\n";
                    } else if (is_throwable_name(cn)) {
                        out << "    S[" << sp << "].r = new McjThrowable(" << class_id_for(cn) << ");\n";
                    } else {
                        out << "    S[" << sp << "].r = new McjObj(" << class_id_for(cn) << ");\n";
                    }
                    break;
                }
                case 0xBC: { // newarray
                    uint8_t at = bc[pc + 1];
                    const char* ty = "McjIntArray";
                    if (at == 4) ty = "McjBoolArray";
                    else if (at == 5) ty = "McjCharArray";
                    else if (at == 6) ty = "McjFloatArray";
                    else if (at == 7) ty = "McjDoubleArray";
                    else if (at == 8) ty = "McjByteArray";
                    else if (at == 9) ty = "McjShortArray";
                    else if (at == 11) ty = "McjLongArray";
                    out << "    S[" << (sp - 1) << "].r = new " << ty << "(S[" << (sp - 1) << "].i);\n";
                    break;
                }
                case 0xBD: out << "    S[" << (sp - 1) << "].r = new McjObjArray(S[" << (sp - 1) << "].i);\n"; break;
                case 0xBE: out << "    S[" << (sp - 1) << "].i = mcj_array_len(S[" << (sp - 1) << "].r);\n"; break;
                case 0xBF: out << "    throw S[" << (sp - 1) << "].r;\n"; break;
                case 0xC0: break; // checkcast (passes through)
                case 0xC1: {
                    std::string cn = cls.cp_class(rd_u2(bc, pc + 1));
                    out << "    S[" << (sp - 1) << "].i = mcj_is_instance(S[" << (sp - 1) << "].r, " << class_id_for(cn) << ") ? 1 : 0;\n";
                    break;
                }
                case 0xC2: case 0xC3: break;
                default: break;
            }
            pc += len;
        }

        if (has_ex) {
            out << "    } catch (McjObj* __ex) {\n";
            for (const auto& ex : m.code.exceptions) {
                out << "        if (__pc >= " << ex.start_pc << " && __pc < " << ex.end_pc;
                if (!ex.catch_type.empty()) {
                    out << " && mcj_is_instance(__ex, " << class_id_for(ex.catch_type) << ")";
                }
                out << ") { S[0].r = __ex; __entry = " << ex.handler_pc << "; continue; }\n";
            }
            out << "        throw;\n    } }\n";
        }
        out << "}\n\n";
    }

    template <typename VMap>
    void emit_invoke(std::ostringstream& out, uint8_t op, int sp,
                     const std::string& o, const std::string& n, const std::string& dc,
                     const VMap& vgroups) {
        auto mp = parse_method_param_descs(dc);
        std::string ret = parse_method_return_desc(dc);
        bool is_static = (op == 0xB8);

        int total_slots = is_static ? 0 : 1;
        for (const auto& pd : mp) total_slots += is_wide_desc(pd) ? 2 : 1;
        int base = sp - total_slots;
        std::vector<int> arg_slots;
        int cur = is_static ? base : base + 1;
        for (const auto& pd : mp) {
            arg_slots.push_back(cur);
            cur += is_wide_desc(pd) ? 2 : 1;
        }

        // Handle built-in stdlib calls directly!
        if (o == "java/lang/Object" && n == "<init>") return;
        if (o == "java/lang/Enum" && n == "<init>") {
            out << "    static_cast<McjEnumBase*>(S[" << base << "].r)->enum_name = static_cast<McjString*>(S[" << arg_slots[0] << "].r);\n";
            out << "    static_cast<McjEnumBase*>(S[" << base << "].r)->enum_ordinal = S[" << arg_slots[1] << "].i;\n";
            return;
        }
        if (o == "java/lang/Enum" && n == "ordinal") {
            out << "    S[" << base << "].i = static_cast<McjEnumBase*>(S[" << base << "].r)->enum_ordinal;\n";
            return;
        }
        if (o == "java/lang/Enum" && n == "name") {
            out << "    S[" << base << "].r = static_cast<McjEnumBase*>(S[" << base << "].r)->enum_name;\n";
            return;
        }
        if (n == "clone" && !o.empty() && o[0] == '[') {
            out << "    S[" << base << "].r = mcj_array_clone(S[" << base << "].r);\n";
            return;
        }
        if (o == "java/lang/StringBuilder") {
            if (n == "<init>") {
                if (mp.size() == 1 && mp[0] == "Ljava/lang/String;") {
                    out << "    static_cast<McjStringBuilder*>(S[" << base << "].r)->buf = mcj_to_str(S[" << arg_slots[0] << "].r);\n";
                }
                return;
            }
            if (n == "append" && mp.size() == 1) {
                std::string p = mp[0];
                out << "    { auto* __sb = static_cast<McjStringBuilder*>(S[" << base << "].r); ";
                if (p == "Ljava/lang/String;" || p == "Ljava/lang/Object;") out << "__sb->buf += mcj_to_str(S[" << arg_slots[0] << "].r);";
                else if (p == "I") out << "__sb->buf += std::to_string(S[" << arg_slots[0] << "].i);";
                else if (p == "J") out << "__sb->buf += std::to_string(S[" << arg_slots[0] << "].j);";
                else if (p == "F") out << "__sb->buf += std::to_string(S[" << arg_slots[0] << "].f);";
                else if (p == "D") out << "__sb->buf += std::to_string(S[" << arg_slots[0] << "].d);";
                else if (p == "Z") out << "__sb->buf += (S[" << arg_slots[0] << "].i ? \"true\" : \"false\");";
                else if (p == "C") out << "__sb->buf.push_back(char(S[" << arg_slots[0] << "].i));";
                out << " S[" << base << "].r = __sb; }\n";
                return;
            }
            if (n == "toString") {
                out << "    S[" << base << "].r = mcj_str(static_cast<McjStringBuilder*>(S[" << base << "].r)->buf);\n";
                return;
            }
        }
        if (o == "java/io/PrintStream" && (n == "println" || n == "print")) {
            std::string nl = (n == "println") ? " << '\\n'" : "";
            out << "    { auto& __os = static_cast<McjPrintStream*>(S[" << base << "].r)->is_err ? std::cerr : std::cout; __os";
            if (mp.size() == 1) {
                std::string p = mp[0];
                if (p == "I") out << " << S[" << arg_slots[0] << "].i";
                else if (p == "J") out << " << S[" << arg_slots[0] << "].j";
                else if (p == "F") out << " << S[" << arg_slots[0] << "].f";
                else if (p == "D") out << " << S[" << arg_slots[0] << "].d";
                else if (p == "Z") out << " << (S[" << arg_slots[0] << "].i ? \"true\" : \"false\")";
                else if (p == "C") out << " << char(S[" << arg_slots[0] << "].i)";
                else out << " << mcj_to_str(S[" << arg_slots[0] << "].r)";
            }
            out << nl << "; }\n";
            return;
        }
        if (o == "java/lang/String") {
            if (n == "equals") { out << "    S[" << base << "].i = (S[" << base << "].r && S[" << base << "].r->mcj_equals(S[" << arg_slots[0] << "].r)) ? 1 : 0;\n"; return; }
            if (n == "length") { out << "    S[" << base << "].i = int32_t(static_cast<McjString*>(S[" << base << "].r)->val.size());\n"; return; }
            if (n == "charAt") { out << "    S[" << base << "].i = uint8_t(static_cast<McjString*>(S[" << base << "].r)->val[S[" << arg_slots[0] << "].i]);\n"; return; }
            if (n == "toString") return;
            if (n == "valueOf" && mp.size() == 1) {
                if (mp[0] == "I") out << "    S[" << base << "].r = mcj_str(std::to_string(S[" << arg_slots[0] << "].i));\n";
                else if (mp[0] == "J") out << "    S[" << base << "].r = mcj_str(std::to_string(S[" << arg_slots[0] << "].j));\n";
                else out << "    S[" << base << "].r = mcj_str(mcj_to_str(S[" << arg_slots[0] << "].r));\n";
                return;
            }
        }
        if (is_throwable_name(o)) {
            if (n == "<init>") {
                if (mp.size() == 1 && mp[0] == "Ljava/lang/String;") {
                    out << "    static_cast<McjThrowable*>(S[" << base << "].r)->message = static_cast<McjString*>(S[" << arg_slots[0] << "].r);\n";
                }
                return;
            }
            if (n == "getMessage") {
                out << "    S[" << base << "].r = static_cast<McjThrowable*>(S[" << base << "].r)->message;\n";
                return;
            }
        }
        if (o == "java/lang/Integer") {
            if (n == "valueOf" && mp.size() == 1 && mp[0] == "I") { out << "    S[" << base << "].r = new McjBoxInt(S[" << arg_slots[0] << "].i);\n"; return; }
            if (n == "intValue") { out << "    S[" << base << "].i = static_cast<McjBoxInt*>(S[" << base << "].r)->v;\n"; return; }
            if (n == "parseInt") { out << "    S[" << base << "].i = std::stoi(mcj_to_str(S[" << arg_slots[0] << "].r));\n"; return; }
        }
        if (o == "java/lang/Long") {
            if (n == "valueOf" && mp.size() == 1 && mp[0] == "J") { out << "    S[" << base << "].r = new McjBoxLong(S[" << arg_slots[0] << "].j);\n"; return; }
            if (n == "longValue") { out << "    S[" << base << "].j = static_cast<McjBoxLong*>(S[" << base << "].r)->v;\n"; return; }
        }
        if (o == "java/lang/Double") {
            if (n == "valueOf" && mp.size() == 1 && mp[0] == "D") { out << "    S[" << base << "].r = new McjBoxDouble(S[" << arg_slots[0] << "].d);\n"; return; }
            if (n == "doubleValue") { out << "    S[" << base << "].d = static_cast<McjBoxDouble*>(S[" << base << "].r)->v;\n"; return; }
        }
        if (o == "java/lang/Boolean") {
            if (n == "valueOf" && mp.size() == 1 && mp[0] == "Z") { out << "    S[" << base << "].r = new McjBoxBool(S[" << arg_slots[0] << "].i);\n"; return; }
            if (n == "booleanValue") { out << "    S[" << base << "].i = static_cast<McjBoxBool*>(S[" << base << "].r)->v;\n"; return; }
        }
        if (o == "java/util/ArrayList" || o == "java/util/List" || o == "java/util/Collection" || o == "java/lang/Iterable") {
            if (n == "<init>") return;
            if (n == "add" && mp.size() == 1) { out << "    static_cast<McjArrayList*>(S[" << base << "].r)->items.push_back(S[" << arg_slots[0] << "].r); S[" << base << "].i = 1;\n"; return; }
            if (n == "get" && mp.size() == 1) { out << "    S[" << base << "].r = static_cast<McjArrayList*>(S[" << base << "].r)->items[S[" << arg_slots[0] << "].i];\n"; return; }
            if (n == "size") { out << "    S[" << base << "].i = int32_t(static_cast<McjArrayList*>(S[" << base << "].r)->items.size());\n"; return; }
            if (n == "iterator") { out << "    S[" << base << "].r = new McjIterator(static_cast<McjArrayList*>(S[" << base << "].r));\n"; return; }
        }
        if (o == "java/util/Iterator") {
            if (n == "hasNext") { out << "    { auto* __it = static_cast<McjIterator*>(S[" << base << "].r); S[" << base << "].i = (__it->idx < __it->list->items.size()) ? 1 : 0; }\n"; return; }
            if (n == "next") { out << "    { auto* __it = static_cast<McjIterator*>(S[" << base << "].r); S[" << base << "].r = __it->list->items[__it->idx++]; }\n"; return; }
        }
        if (o == "java/lang/System") {
            if (n == "nanoTime") { out << "    S[" << base << "].j = mcj_nano_time();\n"; return; }
            if (n == "currentTimeMillis") { out << "    S[" << base << "].j = mcj_current_millis();\n"; return; }
            if (n == "exit") { out << "    std::exit(S[" << arg_slots[0] << "].i);\n"; return; }
        }
        if (o == "java/lang/Math") {
            if (n == "abs" && mp.size() == 1) {
                char sf = slot_field(mp[0]);
                out << "    S[" << base << "]." << sf << " = std::abs(S[" << arg_slots[0] << "]." << sf << ");\n"; return;
            }
            if (n == "sqrt") { out << "    S[" << base << "].d = std::sqrt(S[" << arg_slots[0] << "].d);\n"; return; }
            if (n == "max" && mp.size() == 2) {
                char sf = slot_field(mp[0]);
                out << "    S[" << base << "]." << sf << " = std::max(S[" << arg_slots[0] << "]." << sf << ", S[" << arg_slots[1] << "]." << sf << ");\n"; return;
            }
            if (n == "min" && mp.size() == 2) {
                char sf = slot_field(mp[0]);
                out << "    S[" << base << "]." << sf << " = std::min(S[" << arg_slots[0] << "]." << sf << ", S[" << arg_slots[1] << "]." << sf << ");\n"; return;
            }
        }

        // User-defined method call!
        if (is_static) {
            const ParsedClass* impl = find_method_impl(o, n, dc);
            if (!impl) return;
            out << "    " << clinit_name(impl->name) << "(); ";
            if (ret != "V") out << "S[" << base << "]." << slot_field(ret) << " = ";
            out << fn_name(impl->name, n, dc) << "(";
            for (size_t i = 0; i < mp.size(); ++i) {
                if (i) out << ", ";
                out << "S[" << arg_slots[i] << "]." << slot_field(mp[i]);
            }
            out << ");\n";
        } else if (op == 0xB7) { // invokespecial (<init> or super.foo)
            const ParsedClass* impl = find_method_impl(o, n, dc);
            if (!impl) return;
            out << "    ";
            if (ret != "V") out << "S[" << base << "]." << slot_field(ret) << " = ";
            out << fn_name(impl->name, n, dc) << "(S[" << base << "].r";
            for (size_t i = 0; i < mp.size(); ++i) out << ", S[" << arg_slots[i] << "]." << slot_field(mp[i]);
            out << ");\n";
        } else { // invokevirtual / invokeinterface
            bool in_vdisp = false;
            for (const auto& kv : vgroups) {
                if (kv.first.name == n && kv.first.desc == dc) { in_vdisp = true; break; }
            }
            if (in_vdisp) {
                out << "    ";
                if (ret != "V") out << "S[" << base << "]." << slot_field(ret) << " = ";
                out << vdisp_name(n, dc) << "(S[" << base << "].r";
                for (size_t i = 0; i < mp.size(); ++i) out << ", S[" << arg_slots[i] << "]." << slot_field(mp[i]);
                out << ");\n";
            } else if (n == "toString" && dc == "()Ljava/lang/String;") {
                out << "    S[" << base << "].r = mcj_str(mcj_to_str(S[" << base << "].r));\n";
            } else if (n == "equals" && dc == "(Ljava/lang/Object;)Z") {
                out << "    S[" << base << "].i = (S[" << base << "].r && S[" << base << "].r->mcj_equals(S[" << arg_slots[0] << "].r)) ? 1 : 0;\n";
            }
        }
    }
};

std::string find_ndk_arm64_clangxx(const std::string& sdk_dir) {
    fs::path ndk_root = fs::path(sdk_dir) / "ndk";
    std::error_code ec;
    if (!fs::is_directory(ndk_root, ec)) return "";
    std::vector<std::string> vers;
    for (const auto& e : fs::directory_iterator(ndk_root, ec)) {
        if (e.is_directory()) vers.push_back(e.path().string());
    }
    if (vers.empty()) return "";
    std::sort(vers.begin(), vers.end());
    fs::path bin_dir = fs::path(vers.back()) / "toolchains/llvm/prebuilt/linux-x86_64/bin";
    for (int api : {26, 28, 30, 34, 35, 24, 21}) {
        fs::path cand = bin_dir / ("aarch64-linux-android" + std::to_string(api) + "-clang++");
        if (fs::is_regular_file(cand, ec)) return cand.string();
    }
    return "";
}

} // namespace

bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out) {
    Timer t_total;
    std::vector<ParsedClass> parsed;
    parsed.reserve(class_buffers.size());
    for (const auto& buf : class_buffers) {
        ParsedClass pc;
        if (!parse_class_full(buf.data(), buf.size(), pc)) {
            err_out = "failed to parse .class buffer for AOT compilation";
            return false;
        }
        parsed.push_back(std::move(pc));
    }

    Timer t_gen;
    AotEmitter emitter(std::move(parsed));
    std::string main_cls = emitter.find_main_class(opts.main_class);
    std::string cpp_src = emitter.generate_cpp(main_cls, !opts.shared_lib);
    double ms_gen = t_gen.elapsed_ms();

    if (opts.emit_cpp_only) {
        if (!write_file_bytes(opts.output_path, reinterpret_cast<const uint8_t*>(cpp_src.data()), cpp_src.size())) {
            err_out = "failed to write C++ output: " + opts.output_path;
            return false;
        }
        return true;
    }

    std::string cpp_path = opts.keep_cpp ? (opts.output_path + ".cpp")
                                         : (get_cache_dir() + "/aot-" + hex64(fnv1a_64(cpp_src)) + ".cpp");
    if (!write_file_bytes(cpp_path, reinterpret_cast<const uint8_t*>(cpp_src.data()), cpp_src.size())) {
        err_out = "failed to write temporary C++ file: " + cpp_path;
        return false;
    }

    fs::path out_p(opts.output_path);
    if (out_p.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(out_p.parent_path(), ec);
    }

    std::string cxx;
    std::string extra_flags;
    if (opts.target == "android-arm64") {
        std::string sdk = detect_android_sdk();
        cxx = find_ndk_arm64_clangxx(sdk);
        if (cxx.empty()) {
            err_out = "Android NDK aarch64-linux-android*-clang++ not found under " + sdk + "/ndk";
            return false;
        }
        extra_flags = opts.shared_lib ? " -shared -fPIC" : " -fPIE -pie";
    } else {
        cxx = "g++";
        extra_flags = opts.shared_lib ? " -shared -fPIC" : " -march=native";
    }

    Timer t_cc;
    std::string cmd = "\"" + cxx + "\" -std=c++20 -O" + std::to_string(opts.opt_level) +
                      extra_flags + " -Wno-unused-label -Wno-unused-variable \"" + cpp_path +
                      "\" -o \"" + opts.output_path + "\" 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
    std::string cc_out;
    if (p) {
        char b[512];
        while (fgets(b, sizeof(b), p)) cc_out += b;
        int rc = pclose(p);
        if (!opts.keep_cpp) std::remove(cpp_path.c_str());
        if (rc != 0) {
            err_out = "Native backend compilation failed:\n" + cc_out;
            return false;
        }
    } else {
        err_out = "Failed to invoke native C++ compiler: " + cxx;
        return false;
    }
    double ms_cc = t_cc.elapsed_ms();

    if (opts.stats) {
        std::cerr << "[mcj aot] " << class_buffers.size() << " class(es) -> " << opts.output_path
                  << " (" << opts.target << (opts.shared_lib ? " .so" : " elf") << ") in "
                  << t_total.elapsed_ms() << " ms (ir-gen=" << ms_gen << "ms, native-cc=" << ms_cc << "ms)\n";
    }
    return true;
}

} // namespace mcj
