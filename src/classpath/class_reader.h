#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

// JVM access flags
constexpr uint16_t ACC_PUBLIC       = 0x0001;
constexpr uint16_t ACC_PRIVATE      = 0x0002;
constexpr uint16_t ACC_PROTECTED    = 0x0004;
constexpr uint16_t ACC_STATIC       = 0x0008;
constexpr uint16_t ACC_FINAL        = 0x0010;
constexpr uint16_t ACC_SUPER        = 0x0020;
constexpr uint16_t ACC_SYNCHRONIZED = 0x0020;
constexpr uint16_t ACC_VOLATILE     = 0x0040;
constexpr uint16_t ACC_BRIDGE       = 0x0040;
constexpr uint16_t ACC_TRANSIENT    = 0x0080;
constexpr uint16_t ACC_VARARGS      = 0x0080;
constexpr uint16_t ACC_NATIVE       = 0x0100;
constexpr uint16_t ACC_INTERFACE    = 0x0200;
constexpr uint16_t ACC_ABSTRACT     = 0x0400;
constexpr uint16_t ACC_STRICT       = 0x0800;
constexpr uint16_t ACC_SYNTHETIC    = 0x1000;
constexpr uint16_t ACC_ANNOTATION   = 0x2000;
constexpr uint16_t ACC_ENUM         = 0x4000;

struct ConstValue {
    enum Kind : uint8_t { NONE, INT, LONG, FLOAT, DOUBLE, STRING } kind = NONE;
    int64_t i = 0;
    double d = 0.0;
    std::string s;
};

struct FieldSummary {
    uint16_t access_flags = 0;
    std::string name;
    std::string descriptor;
    ConstValue const_value;
};

struct MethodSummary {
    uint16_t access_flags = 0;
    std::string name;
    std::string descriptor;
};

struct ClassSummary {
    uint16_t access_flags = 0;
    std::string name;       // internal name e.g. "android/app/Activity"
    std::string super_name; // e.g. "android/view/ContextThemeWrapper" (empty for Object)
    std::vector<std::string> interfaces;
    std::vector<FieldSummary> fields;
    std::vector<MethodSummary> methods;
    std::vector<std::string> inner_classes; // internal names of nested classes
};

// Full parsed classfile representation (used by Class-to-DEX compiler)
struct CpEntry {
    uint8_t tag = 0;
    int32_t int_val = 0;
    float float_val = 0.0f;
    int64_t long_val = 0;
    double double_val = 0.0;
    std::string utf8;
    uint16_t idx1 = 0;
    uint16_t idx2 = 0;
    uint8_t ref_kind = 0;
};

struct ExceptionHandler {
    uint16_t start_pc = 0;
    uint16_t end_pc = 0;
    uint16_t handler_pc = 0;
    uint16_t catch_type_idx = 0; // 0 = catch-all (finally)
    std::string catch_type;      // resolved internal name, empty if 0
};

struct ParsedCode {
    uint16_t max_stack = 0;
    uint16_t max_locals = 0;
    std::vector<uint8_t> bytecode;
    std::vector<ExceptionHandler> exceptions;
};

struct ParsedAnnoValue;

struct ParsedAnnotation {
    std::string type_desc; // e.g. "Lkotlin/Metadata;"
    uint8_t visibility = 1; // 0 = BUILD (RuntimeInvisible), 1 = RUNTIME (RuntimeVisible)
    std::vector<std::pair<std::string, ParsedAnnoValue>> elements;
};

struct ParsedAnnoValue {
    enum Kind : uint8_t {
        BYTE, SHORT, CHAR, INT, LONG, FLOAT, DOUBLE, BOOLEAN,
        STRING, CLASS, ENUM, ANNOTATION, ARRAY
    } kind = INT;
    int64_t i = 0;
    double d = 0.0;
    std::string s1; // string value, class desc, or enum type desc
    std::string s2; // enum const name
    std::vector<ParsedAnnotation> nested; // size 1 when kind == ANNOTATION
    std::vector<ParsedAnnoValue> array;
};

struct ParsedField {
    uint16_t access_flags = 0;
    std::string name;
    std::string descriptor;
    ConstValue const_value;
    std::vector<ParsedAnnotation> annotations;
};

struct ParsedMethod {
    uint16_t access_flags = 0;
    std::string name;
    std::string descriptor;
    bool has_code = false;
    ParsedCode code;
    std::vector<ParsedAnnotation> annotations;
    std::vector<std::vector<ParsedAnnotation>> param_annotations;
};

struct BootstrapMethodInfo {
    uint16_t method_ref_idx = 0;
    uint8_t ref_kind = 0;
    std::string owner;
    std::string name;
    std::string desc;
    std::vector<uint16_t> args;
};

struct ParsedClass {
    uint16_t minor_version = 0;
    uint16_t major_version = 0;
    uint16_t access_flags = 0;
    std::string name;
    std::string super_name;
    std::string source_file;
    std::vector<std::string> interfaces;
    std::vector<CpEntry> cp;
    std::vector<ParsedField> fields;
    std::vector<ParsedMethod> methods;
    std::vector<ParsedAnnotation> annotations;
    std::vector<BootstrapMethodInfo> bootstrap_methods;

    std::string cp_utf8(uint16_t idx) const;
    std::string cp_class(uint16_t idx) const;
    void cp_member(uint16_t idx, std::string& owner, std::string& name, std::string& desc) const;
};

bool parse_class_summary(const uint8_t* data, size_t len, ClassSummary& out);
bool parse_class_full(const uint8_t* data, size_t len, ParsedClass& out);

} // namespace mcj
