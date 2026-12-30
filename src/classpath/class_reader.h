#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mcj {

// JVM access flags (JVMS §4.1, §4.5, §4.6, §4.7.6)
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
constexpr uint16_t ACC_MODULE       = 0x8000;
constexpr uint16_t ACC_MANDATED     = 0x8000;

// JVM Constant Pool tags (JVMS §4.4, Java 8-27)
enum CpTag : uint8_t {
    CP_UTF8                = 1,
    CP_INTEGER             = 3,
    CP_FLOAT               = 4,
    CP_LONG                = 5,
    CP_DOUBLE              = 6,
    CP_CLASS               = 7,
    CP_STRING              = 8,
    CP_FIELDREF            = 9,
    CP_METHODREF           = 10,
    CP_INTERFACE_METHODREF = 11,
    CP_NAME_AND_TYPE       = 12,
    CP_METHOD_HANDLE       = 15,
    CP_METHOD_TYPE         = 16,
    CP_DYNAMIC             = 17,
    CP_INVOKE_DYNAMIC      = 18,
    CP_MODULE              = 19,
    CP_PACKAGE             = 20,
};

// JVM MethodHandle reference kinds (JVMS §5.4.3.5)
enum RefKind : uint8_t {
    REF_GET_FIELD          = 1,
    REF_GET_STATIC         = 2,
    REF_PUT_FIELD          = 3,
    REF_PUT_STATIC         = 4,
    REF_INVOKE_VIRTUAL     = 5,
    REF_INVOKE_STATIC      = 6,
    REF_INVOKE_SPECIAL     = 7,
    REF_NEW_INVOKE_SPECIAL = 8,
    REF_INVOKE_INTERFACE   = 9,
};

struct ConstValue {
    enum Kind : uint8_t { NONE, INT, LONG, FLOAT, DOUBLE, STRING } kind = NONE;
    int64_t i = 0;
    double d = 0.0;
    uint64_t raw_bits = 0; // exact IEEE-754 bits: low 32 bits for FLOAT, 64 bits for DOUBLE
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

// Full parsed classfile representation (used by Class-to-DEX and AOT compilers)
struct CpEntry {
    uint8_t tag = 0;
    int32_t int_val = 0;
    float float_val = 0.0f;
    int64_t long_val = 0;
    double double_val = 0.0;
    uint64_t raw_bits = 0; // exact IEEE-754 bits for FLOAT (low 32) / DOUBLE (64)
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

struct LineNumberEntry {
    uint16_t start_pc = 0;
    uint16_t line_number = 0;
};

struct ParsedCode {
    uint16_t max_stack = 0;
    uint16_t max_locals = 0;
    std::vector<uint8_t> bytecode;
    std::vector<ExceptionHandler> exceptions;
    std::vector<LineNumberEntry> line_numbers;
    std::vector<uint8_t> stack_map_table; // raw StackMapTable attribute bytes (empty if absent)

    // Resolve JVM source line number for a bytecode PC (-1 if unavailable).
    int line_for_pc(size_t pc) const;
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
    std::string signature;
    ConstValue const_value;
    std::vector<ParsedAnnotation> annotations;
};

struct ParsedMethod {
    uint16_t access_flags = 0;
    std::string name;
    std::string descriptor;
    std::string signature;
    bool has_code = false;
    ParsedCode code;
    std::vector<std::string> thrown_exceptions; // internal names from Exceptions attribute
    std::vector<ParsedAnnotation> annotations;
    std::vector<std::vector<ParsedAnnotation>> param_annotations;
    bool has_annotation_default = false;
    ParsedAnnoValue annotation_default;
};

struct BootstrapMethodInfo {
    uint16_t method_ref_idx = 0;
    uint8_t ref_kind = 0;
    bool is_interface = false;
    std::string owner;
    std::string name;
    std::string desc;
    std::vector<uint16_t> args;
};

struct InnerClassInfo {
    std::string inner_class;  // internal name
    std::string outer_class;  // internal name, empty if 0 (local/anonymous)
    std::string inner_name;   // simple name, empty if 0 (anonymous)
    uint16_t access_flags = 0;
};

struct EnclosingMethodInfo {
    bool present = false;
    std::string class_name;   // internal name
    std::string method_name;  // empty if method_index == 0
    std::string method_desc;  // empty if method_index == 0
};

struct RecordComponentInfo {
    std::string name;
    std::string descriptor;
    std::string signature;
    std::vector<ParsedAnnotation> annotations;
};

struct CpMemberRef {
    uint8_t tag = 0; // CP_FIELDREF, CP_METHODREF, or CP_INTERFACE_METHODREF
    std::string owner;
    std::string name;
    std::string desc;
    bool is_interface() const { return tag == CP_INTERFACE_METHODREF; }
    bool valid() const { return !owner.empty() && !name.empty(); }
};

struct CpMethodHandle {
    uint8_t ref_kind = 0; // RefKind 1..9
    uint16_t ref_index = 0;
    uint8_t ref_tag = 0;  // CP_FIELDREF, CP_METHODREF, or CP_INTERFACE_METHODREF
    std::string owner;
    std::string name;
    std::string desc;
    bool is_interface() const { return ref_tag == CP_INTERFACE_METHODREF; }
    bool valid() const { return ref_kind >= 1 && ref_kind <= 9 && !owner.empty(); }
};

struct CpDynamicInfo {
    uint16_t bsm_attr_idx = 0;
    std::string name;
    std::string desc;
    bool valid() const { return !name.empty() && !desc.empty(); }
};

struct ParsedClass {
    uint16_t minor_version = 0;
    uint16_t major_version = 0;
    uint16_t access_flags = 0;
    std::string name;
    std::string super_name;
    std::string source_file;
    std::string signature;
    std::vector<std::string> interfaces;
    std::vector<CpEntry> cp;
    std::vector<ParsedField> fields;
    std::vector<ParsedMethod> methods;
    std::vector<ParsedAnnotation> annotations;
    std::vector<BootstrapMethodInfo> bootstrap_methods;
    std::vector<InnerClassInfo> inner_classes;
    EnclosingMethodInfo enclosing_method;
    std::string nest_host;
    std::vector<std::string> nest_members;
    std::vector<std::string> permitted_subclasses;
    bool is_record = false;
    std::vector<RecordComponentInfo> record_components;

    std::string cp_utf8(uint16_t idx) const;
    std::string cp_class(uint16_t idx) const;
    std::string cp_string(uint16_t idx) const;
    void cp_name_and_type(uint16_t idx, std::string& name, std::string& desc) const;
    void cp_member(uint16_t idx, std::string& owner, std::string& name, std::string& desc) const;
    CpMemberRef cp_member_ref(uint16_t idx) const;
    CpMethodHandle cp_method_handle(uint16_t idx) const;
    std::string cp_method_type(uint16_t idx) const;
    CpDynamicInfo cp_dynamic(uint16_t idx) const;
    CpDynamicInfo cp_invoke_dynamic(uint16_t idx) const;
    std::string cp_module(uint16_t idx) const;
    std::string cp_package(uint16_t idx) const;
    bool cp_is_interface_member(uint16_t idx) const;
};

// Decode JVM Modified UTF-8 (JVMS §4.4.7) into UTF-16 code units.
std::vector<uint16_t> mutf8_to_utf16(std::string_view mutf8);

bool parse_class_summary(const uint8_t* data, size_t len, ClassSummary& out);
bool parse_class_full(const uint8_t* data, size_t len, ParsedClass& out);

} // namespace mcj
