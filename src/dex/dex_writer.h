#pragma once

#include "classpath/class_reader.h"
#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

struct DexTryItem {
    uint32_t start_addr = 0; // in 16-bit code units
    uint16_t insn_count = 0;
    struct CatchPair {
        std::string type_desc; // e.g. "Ljava/lang/Exception;", empty = catch-all
        uint32_t handler_addr = 0;
    };
    std::vector<CatchPair> catches;
    bool has_catch_all = false;
    uint32_t catch_all_addr = 0;
};

struct DexCode {
    uint16_t registers_size = 0;
    uint16_t ins_size = 0;
    uint16_t outs_size = 0;
    std::vector<uint16_t> insns;
    std::vector<DexTryItem> tries;
};

struct DexFieldDef {
    uint32_t access_flags = 0;
    std::string name;
    std::string type_desc; // JVM descriptor e.g. "I", "Ljava/lang/String;"
    ConstValue const_value;
    std::vector<ParsedAnnotation> annotations;
    bool requires_v037 = false; // interface default/static/private methods or interface invoke-static/direct/super
};

struct DexMethodDef {
    uint32_t access_flags = 0;
    std::string name;
    std::string return_desc;
    std::vector<std::string> param_descs;
    bool has_code = false;
    DexCode code;
    std::vector<ParsedAnnotation> annotations;
    std::vector<std::vector<ParsedAnnotation>> param_annotations;
};

struct DexClassDef {
    uint32_t access_flags = 0;
    std::string class_desc; // e.g. "Lcom/example/Hello;"
    std::string super_desc; // e.g. "Ljava/lang/Object;" (empty if Object)
    std::string source_file;
    std::vector<std::string> interface_descs;
    std::vector<DexFieldDef> static_fields;
    std::vector<DexFieldDef> instance_fields;
    std::vector<DexMethodDef> direct_methods;  // static, private, <init>, <clinit>
    std::vector<DexMethodDef> virtual_methods;
    std::vector<ParsedAnnotation> annotations;
    bool requires_v037 = false; // interface default/static/private methods or interface invoke-static/direct/super
};

// Reference pools accumulated during bytecode translation
struct DexProtoKey {
    std::string return_desc;
    std::vector<std::string> param_descs;
    bool operator==(const DexProtoKey& o) const = default;
};

struct DexFieldKey {
    std::string class_desc;
    std::string name;
    std::string type_desc;
    bool operator==(const DexFieldKey& o) const = default;
};

struct DexMethodKey {
    std::string class_desc;
    std::string name;
    DexProtoKey proto;
    bool operator==(const DexMethodKey& o) const = default;
};

// Symbolic patch in a DexCode instruction stream (resolved once final sorted DEX IDs are assigned!)
struct DexIdPatch {
    enum Kind { STRING, TYPE, FIELD, METHOD } kind = STRING;
    size_t insn_unit_index = 0; // index into code.insns where 16-bit ID goes
    bool is_u32 = false;        // true for const-string/jumbo
    std::string s1;             // string / type_desc / class_desc
    std::string s2;             // member name
    std::string s3;             // field type_desc OR method descriptor "(...)R"
};

struct DexClassBuild {
    DexClassDef def;
    // Patches per direct_methods[i] and virtual_methods[i]
    std::vector<std::vector<DexIdPatch>> direct_patches;
    std::vector<std::vector<DexIdPatch>> virtual_patches;
};

class DexBuilder {
public:
    void add_class(DexClassBuild cls);
    void set_min_version(int ver) { min_version_ = ver; }
    // Returns empty vector if any 16-bit-indexed table exceeds max_refs (clamped to <= 65535).
    std::vector<uint8_t> build(uint32_t max_refs = 65535);
    // Borrow a shard instead of copying its class records. Only instruction IDs are
    // patched, in place. On success, optional code_item offsets follow input class
    // order, direct then virtual methods per class (zero for methods without code).
    std::vector<uint8_t> build_classes(std::vector<DexClassBuild>& classes,
                                       uint32_t max_refs = 65535,
                                       std::vector<uint32_t>* code_offsets = nullptr);

private:
    std::vector<DexClassBuild> classes_;
    int min_version_ = 35;
};

} // namespace mcj
