// Unit tests, negative malformed-bytecode tests, and CLI corpus verifier for
// src/native/aot_verifier.{h,cpp} (JVMS §4.10 Pass 3 compile-time verifier).

#include "classpath/class_reader.h"
#include "classpath/zip_reader.h"
#include "common/util.h"
#include "native/aot_loader.h"
#include "native/aot_types.h"
#include "native/aot_verifier.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace mcj;

namespace {

// ===========================================================================
// Minimal ParsedClass / constant-pool builder for unit tests
// ===========================================================================
struct ClassBuilder {
    ParsedClass cls;

    ClassBuilder(std::string name, std::string super_name = "java/lang/Object",
                 uint16_t major = 52, uint16_t flags = ACC_PUBLIC | ACC_SUPER) {
        cls.major_version = major;
        cls.minor_version = 0;
        cls.access_flags = flags;
        cls.name = std::move(name);
        cls.super_name = std::move(super_name);
        cls.cp.resize(1); // index 0 unused
    }

    uint16_t utf8(std::string s) {
        CpEntry e;
        e.tag = CP_UTF8;
        e.utf8 = std::move(s);
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t cp_int(int32_t v) {
        CpEntry e; e.tag = CP_INTEGER; e.int_val = v;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t cp_long(int64_t v) {
        CpEntry e; e.tag = CP_LONG; e.long_val = v;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        cls.cp.push_back(CpEntry{}); // slot 2
        return idx;
    }

    uint16_t cp_str(std::string s) {
        uint16_t u = utf8(std::move(s));
        CpEntry e; e.tag = CP_STRING; e.idx1 = u;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t cp_class(std::string name) {
        uint16_t u = utf8(std::move(name));
        CpEntry e; e.tag = CP_CLASS; e.idx1 = u;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t nat(std::string name, std::string desc) {
        uint16_t n = utf8(std::move(name));
        uint16_t d = utf8(std::move(desc));
        CpEntry e; e.tag = CP_NAME_AND_TYPE; e.idx1 = n; e.idx2 = d;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t member(uint8_t tag, std::string owner, std::string name, std::string desc) {
        uint16_t c = cp_class(std::move(owner));
        uint16_t nt = nat(std::move(name), std::move(desc));
        CpEntry e; e.tag = tag; e.idx1 = c; e.idx2 = nt;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    uint16_t fieldref(std::string o, std::string n, std::string d) { return member(CP_FIELDREF, o, n, d); }
    uint16_t methodref(std::string o, std::string n, std::string d) { return member(CP_METHODREF, o, n, d); }
    uint16_t imethodref(std::string o, std::string n, std::string d) { return member(CP_INTERFACE_METHODREF, o, n, d); }

    uint16_t cp_dynamic(std::string name, std::string desc) {
        uint16_t nt = nat(std::move(name), std::move(desc));
        uint16_t bsm = static_cast<uint16_t>(cls.bootstrap_methods.size());
        cls.bootstrap_methods.push_back(BootstrapMethodInfo{});
        CpEntry e; e.tag = CP_DYNAMIC; e.idx1 = bsm; e.idx2 = nt;
        uint16_t idx = static_cast<uint16_t>(cls.cp.size());
        cls.cp.push_back(std::move(e));
        return idx;
    }

    void add_field(std::string name, std::string desc, uint16_t flags = 0) {
        ParsedField f; f.access_flags = flags; f.name = std::move(name); f.descriptor = std::move(desc);
        cls.fields.push_back(std::move(f));
    }

    ParsedMethod& add_method(std::string name, std::string desc, uint16_t flags,
                             uint16_t max_stack, uint16_t max_locals,
                             std::vector<uint8_t> bc,
                             std::vector<uint8_t> smt = {},
                             std::vector<ExceptionHandler> excs = {}) {
        ParsedMethod m;
        m.access_flags = flags;
        m.name = std::move(name);
        m.descriptor = std::move(desc);
        m.has_code = true;
        m.code.max_stack = max_stack;
        m.code.max_locals = max_locals;
        m.code.bytecode = std::move(bc);
        m.code.stack_map_table = std::move(smt);
        m.code.exceptions = std::move(excs);
        cls.methods.push_back(std::move(m));
        return cls.methods.back();
    }
};

void put_u2(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}
void put_s4(std::vector<uint8_t>& v, int32_t x) {
    uint32_t u = static_cast<uint32_t>(x);
    v.push_back(static_cast<uint8_t>((u >> 24) & 0xFF));
    v.push_back(static_cast<uint8_t>((u >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(u & 0xFF));
}

int g_pass = 0;
int g_fail = 0;

void expect_ok(const char* name, const AotProgram& prog) {
    std::string err;
    if (verify_aot_program(prog, err)) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "FAIL [expect_ok] %s -> %s\n", name, err.c_str());
    }
}

void expect_err(const char* name, const AotProgram& prog, const char* substr = nullptr) {
    std::string err;
    if (verify_aot_program(prog, err)) {
        ++g_fail;
        std::fprintf(stderr, "FAIL [expect_err] %s -> unexpectedly PASSED\n", name);
        return;
    }
    if (!starts_with(err, "VerifyError: ")) {
        ++g_fail;
        std::fprintf(stderr, "FAIL [expect_err] %s -> bad prefix: %s\n", name, err.c_str());
        return;
    }
    if (substr && err.find(substr) == std::string::npos) {
        ++g_fail;
        std::fprintf(stderr, "FAIL [expect_err] %s -> expected '%s' in: %s\n", name, substr, err.c_str());
        return;
    }
    ++g_pass;
}

AotProgram single(ParsedClass c) {
    AotProgram p;
    p.classes.push_back(std::move(c));
    return p;
}

int run_unit_tests() {
    // -----------------------------------------------------------------------
    // NEGATIVE TESTS (must all fail with VerifyError)
    // -----------------------------------------------------------------------
    { // 1. int-as-ref via areturn
        ClassBuilder cb("T");
        cb.add_method("f", "()Ljava/lang/Object;", ACC_STATIC, 1, 0, {0x03, 0xB0}); // iconst_0; areturn
        expect_err("neg_int_as_ref_areturn", single(cb.cls), "areturn");
    }
    { // 2. int-as-ref via aload after istore
        ClassBuilder cb("T");
        cb.add_method("f", "()Ljava/lang/Object;", ACC_STATIC, 1, 1, {0x03, 0x3B, 0x2A, 0xB0});
        expect_err("neg_int_as_ref_aload", single(cb.cls), "expected reference");
    }
    { // 3. ref-as-int via iadd
        ClassBuilder cb("T");
        cb.add_method("f", "(Ljava/lang/Object;)I", ACC_STATIC, 2, 1, {0x2A, 0x04, 0x60, 0xAC});
        expect_err("neg_ref_as_int_iadd", single(cb.cls), "expected int");
    }
    { // 4. int-as-ref invokevirtual receiver
        ClassBuilder cb("T");
        uint16_t mr = cb.methodref("java/lang/Object", "hashCode", "()I");
        std::vector<uint8_t> bc = {0x04, 0xB6}; put_u2(bc, mr); bc.push_back(0xAC);
        cb.add_method("f", "()I", ACC_STATIC, 1, 0, bc);
        expect_err("neg_int_as_ref_recv", single(cb.cls), "receiver");
    }
    { // 5. stack underflow
        ClassBuilder cb("T");
        cb.add_method("f", "()I", ACC_STATIC, 2, 0, {0x04, 0x60, 0xAC});
        expect_err("neg_stack_underflow_iadd", single(cb.cls), "underflow");
    }
    { // 6. stack overflow
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0x03, 0x04, 0x57, 0x57, 0xB1});
        expect_err("neg_stack_overflow", single(cb.cls), "overflow");
    }
    { // 7. cat-2 stack overflow
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0x09, 0x58, 0xB1});
        expect_err("neg_cat2_stack_overflow", single(cb.cls), "overflow");
    }
    { // 8. args exceed max_locals
        ClassBuilder cb("T");
        cb.add_method("f", "(J)V", ACC_STATIC, 0, 1, {0xB1});
        expect_err("neg_args_max_locals", single(cb.cls), "max_locals");
    }
    { // 9. local index >= max_locals
        ClassBuilder cb("T");
        cb.add_method("f", "()I", ACC_STATIC, 1, 1, {0x1B, 0xAC}); // iload_1
        expect_err("neg_local_oob", single(cb.cls), "max_locals");
    }
    { // 10. long split-slot read (upper half)
        ClassBuilder cb("T");
        cb.add_method("f", "(J)I", ACC_STATIC, 2, 2, {0x1B, 0xAC}); // iload_1
        expect_err("neg_long_split_read_hi", single(cb.cls), "expected int");
    }
    { // 11. long split-slot overwrite upper half then lload
        ClassBuilder cb("T");
        cb.add_method("f", "(J)J", ACC_STATIC, 2, 2, {0x03, 0x3C, 0x1E, 0xAD}); // iconst_0; istore_1; lload_0; lreturn
        expect_err("neg_long_split_overwrite", single(cb.cls), "expected long");
    }
    { // 12. pop on cat-2 long
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, {0x09, 0x57, 0xB1});
        expect_err("neg_pop_cat2", single(cb.cls), "category-1");
    }
    { // 13. swap on cat-2 long
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, {0x09, 0x5F, 0x58, 0xB1});
        expect_err("neg_swap_cat2", single(cb.cls), "category-1");
    }
    { // 14. missing StackMapTable on v51+ with branch target
        ClassBuilder cb("T", "java/lang/Object", 51);
        // 0: iload_0; 1: ifeq +3 (->4); 4: return
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1, {0x1A, 0x99, 0x00, 0x03, 0xB1});
        expect_err("neg_missing_smt_branch", single(cb.cls), "missing StackMapTable");
    }
    { // 15. missing StackMapTable on v51+ after unconditional goto
        ClassBuilder cb("T", "java/lang/Object", 52);
        // 0: goto +3 (->3); 3: return
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xA7, 0x00, 0x03, 0xB1});
        expect_err("neg_missing_smt_after_goto", single(cb.cls), "missing StackMapTable");
    }
    { // 16. missing StackMapTable on v51+ with exception handler
        ClassBuilder cb("T", "java/lang/Object", 52);
        ExceptionHandler eh{0, 1, 1, 0, ""};
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0xB1, 0x57, 0xB1}, {}, {eh});
        expect_err("neg_missing_smt_handler", single(cb.cls), "exception handler");
    }
    { // 17. bad SMT: truncated header
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xB1}, {0x00});
        expect_err("neg_smt_truncated", single(cb.cls), "truncated");
    }
    { // 18. bad SMT: reserved frame type 200
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xB1}, {0x00, 0x01, 200});
        expect_err("neg_smt_reserved_tag", single(cb.cls), "reserved");
    }
    { // 19. bad SMT: trailing bytes
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xB1}, {0x00, 0x00, 0xFF});
        expect_err("neg_smt_trailing", single(cb.cls), "trailing");
    }
    { // 20. bad SMT: mid-instruction frame offset
        ClassBuilder cb("T");
        // 0: bipush 1; 2: return. Frame at pc=1.
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0x10, 0x01, 0x57, 0xB1}, {0x00, 0x01, 0x01});
        expect_err("neg_smt_mid_insn", single(cb.cls), "instruction boundary");
    }
    { // 21. bad SMT: incompatible stack type at join
        ClassBuilder cb("T");
        // 0: iconst_1; 1: goto 4; 4: areturn. SMT at 4: same_locals_1_stack(Object)
        uint16_t oc = cb.cp_class("java/lang/Object");
        std::vector<uint8_t> smt = {0x00, 0x01, static_cast<uint8_t>(64 + 4), 7};
        put_u2(smt, oc);
        cb.add_method("f", "()Ljava/lang/Object;", ACC_STATIC, 1, 0, {0x04, 0xA7, 0x00, 0x03, 0xB0}, smt);
        expect_err("neg_smt_stack_mismatch", single(cb.cls), "incompatible stack");
    }
    { // 22. bad SMT: chop_frame underflow
        ClassBuilder cb("T");
        // 0 locals, chop 1 at pc=0
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xB1}, {0x00, 0x01, 250, 0x00, 0x00});
        expect_err("neg_smt_chop_underflow", single(cb.cls), "underflows");
    }
    { // 23. bad SMT: Uninitialized offset not pointing to `new`
        ClassBuilder cb("T");
        // 0: nop; 1: return. full_frame at pc=1 with 1 local = Uninitialized(0)
        cb.add_method("f", "()V", ACC_STATIC, 0, 1, {0x00, 0xB1},
                      {0x00, 0x01, 255, 0x00, 0x01, 0x00, 0x01, 8, 0x00, 0x00, 0x00, 0x00});
        expect_err("neg_smt_uninit_not_new", single(cb.cls), "'new'");
    }
    { // 24. uninitialized `this`: return without super.<init>()
        ClassBuilder cb("T");
        cb.add_method("<init>", "()V", ACC_PUBLIC, 0, 1, {0xB1});
        expect_err("neg_uninit_this_return", single(cb.cls), "super.<init>()");
    }
    { // 25. uninitialized `this`: getfield before super.<init>()
        ClassBuilder cb("T");
        cb.add_field("x", "I");
        uint16_t fr = cb.fieldref("T", "x", "I");
        uint16_t sr = cb.methodref("java/lang/Object", "<init>", "()V");
        std::vector<uint8_t> bc = {0x2A, 0xB4}; put_u2(bc, fr);
        bc.push_back(0x57); bc.push_back(0x2A); bc.push_back(0xB7); put_u2(bc, sr); bc.push_back(0xB1);
        cb.add_method("<init>", "()V", ACC_PUBLIC, 2, 1, bc);
        expect_err("neg_uninit_this_getfield", single(cb.cls), "getfield");
    }
    { // 26. uninitialized `this`: putfield on superclass field before super.<init>()
        ClassBuilder cb("Sub", "Base");
        uint16_t fr = cb.fieldref("Base", "x", "I");
        uint16_t sr = cb.methodref("Base", "<init>", "()V");
        std::vector<uint8_t> bc = {0x2A, 0x04, 0xB5}; put_u2(bc, fr);
        bc.push_back(0x2A); bc.push_back(0xB7); put_u2(bc, sr); bc.push_back(0xB1);
        cb.add_method("<init>", "()V", ACC_PUBLIC, 2, 1, bc);
        expect_err("neg_uninit_this_putfield_super", single(cb.cls), "putfield");
    }
    { // 27. new + wrong <init> owner
        ClassBuilder cb("T");
        uint16_t sc = cb.cp_class("java/lang/String");
        uint16_t oi = cb.methodref("java/lang/Object", "<init>", "()V");
        std::vector<uint8_t> bc = {0xBB}; put_u2(bc, sc);
        bc.push_back(0x59); bc.push_back(0xB7); put_u2(bc, oi); bc.push_back(0x57); bc.push_back(0xB1);
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, bc);
        expect_err("neg_new_wrong_init", single(cb.cls), "does not match 'new'");
    }
    { // 28. double <init> on initialized this
        ClassBuilder cb("T");
        uint16_t oi = cb.methodref("java/lang/Object", "<init>", "()V");
        std::vector<uint8_t> bc = {0x2A, 0xB7}; put_u2(bc, oi);
        bc.push_back(0x2A); bc.push_back(0xB7); put_u2(bc, oi); bc.push_back(0xB1);
        cb.add_method("<init>", "()V", ACC_PUBLIC, 1, 1, bc);
        expect_err("neg_double_init", single(cb.cls), "uninitialized");
    }
    { // 29. jump into middle of instruction
        ClassBuilder cb("T");
        // 0: goto +4 (->4, inside bipush 1 at 3..4); 3: bipush 1; 5: return
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0xA7, 0x00, 0x04, 0x10, 0x01, 0xB1});
        expect_err("neg_jump_mid_insn", single(cb.cls), "instruction boundary");
    }
    { // 30. jump out of bounds
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {0xA7, 0x00, 0x10});
        expect_err("neg_jump_oob", single(cb.cls), "out of bounds");
    }
    { // 31. fall off end of bytecode
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0x00});
        expect_err("neg_fall_off_end", single(cb.cls), "falls off");
    }
    { // 32. incompatible invokevirtual receiver (String vs Integer)
        ClassBuilder cb("T");
        uint16_t mr = cb.methodref("java/lang/Integer", "intValue", "()I");
        std::vector<uint8_t> bc = {0x2A, 0xB6}; put_u2(bc, mr); bc.push_back(0xAC);
        cb.add_method("f", "(Ljava/lang/String;)I", ACC_STATIC, 1, 1, bc);
        expect_err("neg_invoke_bad_recv_jdk", single(cb.cls), "receiver");
    }
    { // 33. incompatible invokevirtual receiver (unrelated user classes A vs B)
        AotProgram prog;
        ClassBuilder a("A"); prog.classes.push_back(a.cls);
        ClassBuilder b("B"); prog.classes.push_back(b.cls);
        ClassBuilder cb("T");
        uint16_t mr = cb.methodref("B", "foo", "()V");
        std::vector<uint8_t> bc = {0x2A, 0xB6}; put_u2(bc, mr); bc.push_back(0xB1);
        cb.add_method("f", "(LA;)V", ACC_STATIC, 1, 1, bc);
        prog.classes.push_back(cb.cls);
        expect_err("neg_invoke_bad_recv_user", prog, "receiver");
    }
    { // 34. exception handler catch_type not Throwable
        ClassBuilder cb("T");
        uint16_t sc = cb.cp_class("java/lang/String");
        ExceptionHandler eh{0, 1, 1, sc, "java/lang/String"};
        std::vector<uint8_t> smt = {0x00, 0x01, static_cast<uint8_t>(64 + 1), 7}; put_u2(smt, sc);
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0xB1, 0x57, 0xB1}, smt, {eh});
        expect_err("neg_handler_not_throwable", single(cb.cls), "Throwable");
    }
    { // 35. bad exception handler SMT frame (expects String, catches Exception)
        ClassBuilder cb("T");
        uint16_t ec = cb.cp_class("java/lang/Exception");
        uint16_t sc = cb.cp_class("java/lang/String");
        ExceptionHandler eh{0, 1, 1, ec, "java/lang/Exception"};
        std::vector<uint8_t> smt = {0x00, 0x01, static_cast<uint8_t>(64 + 1), 7}; put_u2(smt, sc);
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, {0xB1, 0x57, 0xB1}, smt, {eh});
        expect_err("neg_handler_bad_smt_type", single(cb.cls), "exception handler");
    }
    { // 36. jsr disallowed on v51+
        ClassBuilder cb("T", "java/lang/Object", 51);
        cb.add_method("f", "()V", ACC_STATIC, 1, 1, {0xA8, 0x00, 0x04, 0xB1, 0x4B, 0xA9, 0x00});
        expect_err("neg_jsr_v51", single(cb.cls), "jsr");
    }
    { // 37. aaload on int[] rejected
        ClassBuilder cb("T");
        cb.add_method("f", "([I)Ljava/lang/Object;", ACC_STATIC, 2, 1, {0x2A, 0x03, 0x32, 0xB0});
        expect_err("neg_aaload_int_arr", single(cb.cls), "aaload");
    }
    { // 38. athrow of String rejected
        ClassBuilder cb("T");
        cb.add_method("f", "(Ljava/lang/String;)V", ACC_STATIC, 1, 1, {0x2A, 0xBF});
        expect_err("neg_athrow_string", single(cb.cls), "athrow");
    }
    { // 39. v49 int+ref merge on stack rejected
        ClassBuilder cb("T", "java/lang/Object", 49);
        // 0: iload_0; 1: ifeq 6; 4: iconst_1; 5: areturn (wait: 5: goto 7; 8: aconst_null; 9: pop; 10: return)
        // 0: iload_0; 1: ifeq 8 (+7); 4: iconst_1; 5: goto 9 (+4); 8: aconst_null; 9: pop; 10: return
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1,
                      {0x1A, 0x99, 0x00, 0x07, 0x04, 0xA7, 0x00, 0x04, 0x01, 0x57, 0xB1});
        expect_err("neg_v49_stack_merge_int_ref", single(cb.cls), "inconsistent stack types");
    }
    { // 40. v49 int+ref merge in local then aload rejected
        ClassBuilder cb("T", "java/lang/Object", 49);
        // 0: iload_0; 1: ifeq 9 (+8); 4: iconst_1; 5: istore_1; 6: goto 11 (+5); 9: aconst_null; 10: astore_1; 11: aload_1; 12: pop; 13: return
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 2,
                      {0x1A, 0x99, 0x00, 0x08, 0x04, 0x3C, 0xA7, 0x00, 0x05, 0x01, 0x4C, 0x2B, 0x57, 0xB1});
        expect_err("neg_v49_local_merge_top_aload", single(cb.cls), "expected reference");
    }
    { // 41. v49 stack height mismatch at merge
        ClassBuilder cb("T", "java/lang/Object", 49);
        // 0: iload_0; 1: ifeq 5 (+4); 4: iconst_1; 5: return
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1, {0x1A, 0x99, 0x00, 0x04, 0x04, 0xB1});
        expect_err("neg_v49_stack_height", single(cb.cls), "inconsistent stack height");
    }
    { // 42. multianewarray dims > array dims
        ClassBuilder cb("T");
        uint16_t ac = cb.cp_class("[I");
        std::vector<uint8_t> bc = {0x04, 0x04, 0xC5}; put_u2(bc, ac); bc.push_back(2); bc.push_back(0x57); bc.push_back(0xB1);
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, bc);
        expect_err("neg_multianewarray_dims", single(cb.cls), "multianewarray");
    }
    { // 43. new on array type rejected
        ClassBuilder cb("T");
        uint16_t ac = cb.cp_class("[I");
        std::vector<uint8_t> bc = {0xBB}; put_u2(bc, ac); bc.push_back(0x57); bc.push_back(0xB1);
        cb.add_method("f", "()V", ACC_STATIC, 1, 0, bc);
        expect_err("neg_new_array", single(cb.cls), "array type");
    }
    { // 44. ldc on CP_LONG rejected; ldc2_w on CP_INTEGER rejected
        ClassBuilder cb("T");
        uint16_t li = cb.cp_long(42);
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, {0x12, static_cast<uint8_t>(li), 0x58, 0xB1});
        expect_err("neg_ldc_long", single(cb.cls), "illegal CP tag");

        ClassBuilder cb2("T2");
        uint16_t ii = cb2.cp_int(7);
        std::vector<uint8_t> bc = {0x14}; put_u2(bc, ii); bc.push_back(0x57); bc.push_back(0xB1);
        cb2.add_method("f", "()V", ACC_STATIC, 2, 0, bc);
        expect_err("neg_ldc2w_int", single(cb2.cls), "illegal CP tag");
    }
    { // 45. invokeinterface bad count byte
        ClassBuilder cb("T");
        uint16_t imr = cb.imethodref("java/lang/Runnable", "run", "()V");
        std::vector<uint8_t> bc = {0x2A, 0xB9}; put_u2(bc, imr); bc.push_back(2); bc.push_back(0); bc.push_back(0xB1);
        cb.add_method("f", "(Ljava/lang/Runnable;)V", ACC_STATIC, 1, 1, bc);
        expect_err("neg_invokeinterface_count", single(cb.cls), "invokeinterface");
    }
    { // 46. reachable_methods skips unreachable bad method, still checks <clinit>
        ClassBuilder cb("T");
        cb.add_method("good", "()V", ACC_STATIC, 0, 0, {0xB1});
        cb.add_method("bad", "()Ljava/lang/Object;", ACC_STATIC, 1, 0, {0x03, 0xB0});
        AotProgram prog = single(cb.cls);
        prog.reachable_methods.insert("T#good#()V");
        expect_ok("pos_reachable_skips_dead_bad", prog);

        prog.classes[0].methods.push_back(ParsedMethod{});
        auto& cl = prog.classes[0].methods.back();
        cl.access_flags = ACC_STATIC;
        cl.name = "<clinit>";
        cl.descriptor = "()V";
        cl.has_code = true;
        cl.code.max_stack = 0;
        cl.code.max_locals = 0;
        cl.code.bytecode = {0x03, 0x57, 0xB1}; // stack overflow
        expect_err("neg_reachable_checks_clinit", prog, "overflow");
    }

    // -----------------------------------------------------------------------
    // POSITIVE TESTS (must all pass)
    // -----------------------------------------------------------------------
    { // 1. Valid v52 SMT with append_frame (long), chop_frame (1 entry = 2 slots!), same_frame
        ClassBuilder cb("T");
        // 0: iload_0; 1: ifeq 9 (+8); 4: lconst_1; 5: lstore_1; 6: goto 11 (+5);
        // 9: lconst_0; 10: lstore_1; 11: lload_1; 12: pop2; 13: goto 16 (+3); 16: return
        // pc=9: same_frame (delta=9) -> [Int]
        // pc=11: append_frame 1 (delta=11-9-1=1), ITEM_Long(4) -> [Int, Long, Top]
        // pc=16: chop_frame 1 (delta=16-11-1=4) -> [Int] (pops both Long and Top!)
        std::vector<uint8_t> smt = {
            0x00, 0x03,
            9,
            252, 0x00, 0x01, 4,
            250, 0x00, 0x04
        };
        cb.add_method("f", "(I)V", ACC_STATIC, 2, 3,
                      {0x1A, 0x99, 0x00, 0x08, 0x0A, 0x40, 0xA7, 0x00, 0x05,
                       0x09, 0x40, 0x1F, 0x58, 0xA7, 0x00, 0x03, 0xB1}, smt);
        expect_ok("pos_smt_append_chop_long", single(cb.cls));
    }
    { // 2. Valid putfield on uninitializedThis for own declared instance field
        ClassBuilder cb("T");
        cb.add_field("this$0", "Ljava/lang/Object;", ACC_FINAL | ACC_SYNTHETIC);
        uint16_t fr = cb.fieldref("T", "this$0", "Ljava/lang/Object;");
        uint16_t sr = cb.methodref("java/lang/Object", "<init>", "()V");
        std::vector<uint8_t> bc = {0x2A, 0x2B, 0xB5}; put_u2(bc, fr);
        bc.push_back(0x2A); bc.push_back(0xB7); put_u2(bc, sr); bc.push_back(0xB1);
        cb.add_method("<init>", "(Ljava/lang/Object;)V", ACC_PUBLIC, 2, 2, bc);
        expect_ok("pos_putfield_uninit_this_own", single(cb.cls));
    }
    { // 3. Valid java/lang/Object.<init>
        ClassBuilder cb("java/lang/Object", "");
        cb.add_method("<init>", "()V", ACC_PUBLIC, 0, 1, {0xB1});
        expect_ok("pos_object_init", single(cb.cls));
    }
    { // 4. Valid dup* / pop2 / swap (cat-1 and cat-2 forms)
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 6, 0, {
            0x03, 0x59, 0x5F, 0x5A, 0x57, 0x58,       // dup, swap, dup_x1, pop, pop2(cat1+cat1)
            0x09, 0x03, 0x5B, 0x57, 0x58, 0x57,       // dup_x2(form2: long+int)
            0x09, 0x5C, 0x58, 0x58,                   // dup2(form2: long)
            0x03, 0x09, 0x5D, 0x58, 0x57, 0x58,       // dup2_x1(form2)
            0x09, 0x0E, 0x5E, 0x58, 0x58, 0x58,       // dup2_x2(form4)
            0xB1
        });
        expect_ok("pos_stack_ops_cat1_cat2", single(cb.cls));
    }
    { // 5. Valid baload/bastore on boolean[] and covariant aastore
        ClassBuilder cb("T");
        cb.add_method("f", "([Z[Ljava/lang/String;Ljava/lang/Integer;)I", ACC_STATIC, 3, 3, {
            0x2A, 0x03, 0x04, 0x54, // bastore on boolean[]
            0x2B, 0x03, 0x2C, 0x53, // aastore Integer into String[] (covariant in Pass 3!)
            0x2A, 0x03, 0x33, 0xAC  // baload on boolean[]
        });
        expect_ok("pos_bool_arr_and_covariant_aastore", single(cb.cls));
    }
    { // 6. JVMS §4.10.1.2: ANY non-array class is assignable to an interface
        AotProgram prog;
        ClassBuilder iface("MyIface", "java/lang/Object", 52, ACC_PUBLIC | ACC_INTERFACE | ACC_ABSTRACT);
        prog.classes.push_back(iface.cls);
        ClassBuilder cb("T");
        cb.add_method("f", "(Ljava/lang/String;)LMyIface;", ACC_STATIC, 1, 1, {0x2A, 0xB0});
        prog.classes.push_back(cb.cls);
        expect_ok("pos_jvms_iface_assignability", prog);
    }
    { // 7. Unknown external ref is conservative vs ref, strict vs int
        ClassBuilder cb("T");
        uint16_t mr = cb.methodref("com/ext/Unknown", "go", "()V");
        std::vector<uint8_t> bc = {0x2A, 0xB6}; put_u2(bc, mr); bc.push_back(0xB1);
        cb.add_method("f", "(Ljava/lang/String;)V", ACC_STATIC, 1, 1, bc);
        expect_ok("pos_unknown_external_ref", single(cb.cls));

        ClassBuilder cb2("T2");
        uint16_t mr2 = cb2.methodref("com/ext/Unknown", "go", "()V");
        std::vector<uint8_t> bc2 = {0x04, 0xB6}; put_u2(bc2, mr2); bc2.push_back(0xB1);
        cb2.add_method("f", "()V", ACC_STATIC, 1, 0, bc2);
        expect_err("neg_int_to_unknown_external_ref", single(cb2.cls), "receiver");
    }
    { // 8. v50 without StackMapTable falls back to inference
        ClassBuilder cb("T", "java/lang/Object", 50);
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1, {0x1A, 0x99, 0x00, 0x03, 0xB1});
        expect_ok("pos_v50_fallback", single(cb.cls));
    }
    { // 9. v49 valid jsr/ret (2 callers with polymorphic local[1]: int vs Object!)
        ClassBuilder cb("T", "java/lang/Object", 49);
        // 0: iload_0; 1: ifeq 11 (+10)
        // 4: iconst_1; 5: istore_1; 6: jsr 17 (+11); 9: iload_1; 10: ireturn
        // 11: aconst_null; 12: astore_1; 13: jsr 17 (+4); 16: iconst_0; 17: ireturn -- wait adjust offsets:
        // 11: aconst_null; 12: astore_1; 13: jsr 18 (+5); 16: iconst_0; 17: ireturn
        // 18: astore_2; 19: ret 2
        cb.add_method("f", "(I)I", ACC_STATIC, 1, 3, {
            0x1A, 0x99, 0x00, 0x0A,       // 0..3
            0x04, 0x3C,                   // 4..5: iconst_1; istore_1
            0xA8, 0x00, 0x0C,             // 6..8: jsr 18
            0x1B, 0xAC,                   // 9..10: iload_1; ireturn
            0x01, 0x4C,                   // 11..12: aconst_null; astore_1
            0xA8, 0x00, 0x05,             // 13..15: jsr 18
            0x03, 0xAC,                   // 16..17: iconst_0; ireturn
            0x4D, 0xA9, 0x02              // 18..20: astore_2; ret 2
        });
        expect_ok("pos_v49_jsr_ret_polymorphic", single(cb.cls));
    }
    { // 10. v55 condy (ldc cat-1 and ldc2_w cat-2) + v52 invokestatic InterfaceMethodref
        ClassBuilder cb("T", "java/lang/Object", 55);
        uint16_t d1 = cb.cp_dynamic("k", "Ljava/lang/String;");
        uint16_t d2 = cb.cp_dynamic("k2", "J");
        uint16_t imr = cb.imethodref("java/util/Comparator", "naturalOrder", "()Ljava/util/Comparator;");
        std::vector<uint8_t> bc = {0x13}; put_u2(bc, d1); bc.push_back(0x57);
        bc.push_back(0x14); put_u2(bc, d2); bc.push_back(0x58);
        bc.push_back(0xB8); put_u2(bc, imr); bc.push_back(0x57);
        bc.push_back(0xB1);
        cb.add_method("f", "()V", ACC_STATIC, 2, 0, bc);
        expect_ok("pos_v55_condy_and_v52_istatic_iface", single(cb.cls));
    }
    { // 11. wide iload/istore/iinc (slot 300)
        ClassBuilder cb("T");
        std::vector<uint8_t> bc = {0x04, 0xC4, 0x36}; put_u2(bc, 300);
        bc.push_back(0xC4); bc.push_back(0x84); put_u2(bc, 300); put_u2(bc, 5);
        bc.push_back(0xC4); bc.push_back(0x15); put_u2(bc, 300);
        bc.push_back(0xAC);
        cb.add_method("f", "()I", ACC_STATIC, 1, 301, bc);
        expect_ok("pos_wide_300", single(cb.cls));
    }
    { // 12. SMT loop back-edge to pc=0
        ClassBuilder cb("T");
        // 0: iload_0; 1: ifne 0 (-1 -> 0xFFFF); 4: return
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1,
                      {0x1A, 0x9A, 0xFF, 0xFF, 0xB1},
                      {0x00, 0x01, 0x00}); // same_frame at pc=0
        expect_ok("pos_smt_loop_pc0", single(cb.cls));
    }
    { // 13. Valid tableswitch & lookupswitch
        ClassBuilder cb("T");
        // 0: iload_0; 1: tableswitch (pad 2 -> 4): def=16, low=0, high=1, t0=16, t1=16 (end 24); 24: return
        std::vector<uint8_t> bc = {0x1A, 0xAA, 0, 0};
        put_s4(bc, 23); put_s4(bc, 0); put_s4(bc, 1); put_s4(bc, 23); put_s4(bc, 23);
        bc.push_back(0xB1); // pc=24
        cb.add_method("f", "(I)V", ACC_STATIC, 1, 1, bc, {0x00, 0x01, 24});
        expect_ok("pos_tableswitch", single(cb.cls));

        ClassBuilder cb2("T2");
        // 0: iload_0; 1: lookupswitch (pad 2 -> 4): def=+19(20), npairs=1, k=42, off=+19(20) (end 20); 20: return
        std::vector<uint8_t> bc2 = {0x1A, 0xAB, 0, 0};
        put_s4(bc2, 19); put_s4(bc2, 1); put_s4(bc2, 42); put_s4(bc2, 19);
        bc2.push_back(0xB1); // pc=20
        cb2.add_method("f", "(I)V", ACC_STATIC, 1, 1, bc2, {0x00, 0x01, 20});
        expect_ok("pos_lookupswitch", single(cb2.cls));
    }
    { // 14. Valid array -> Object/Cloneable/Serializable and int[][] -> Object[]
        ClassBuilder cb("T");
        cb.add_method("f", "([I)Ljava/io/Serializable;", ACC_STATIC, 1, 1, {0x2A, 0xB0});
        cb.add_method("g", "([[I)[Ljava/lang/Object;", ACC_STATIC, 1, 1, {0x2A, 0xB0});
        expect_ok("pos_array_assignability", single(cb.cls));
    }
    { // 15. Empty string ldc
        ClassBuilder cb("T");
        uint16_t s = cb.cp_str("");
        cb.add_method("f", "()Ljava/lang/String;", ACC_STATIC, 1, 0, {0x12, static_cast<uint8_t>(s), 0xB0});
        expect_ok("pos_ldc_empty_string", single(cb.cls));
    }
    { // 16. v49 common superclass merge (SubA + SubB -> Base)
        AotProgram prog;
        ClassBuilder base("Base"); prog.classes.push_back(base.cls);
        ClassBuilder sa("SubA", "Base"); prog.classes.push_back(sa.cls);
        ClassBuilder sb("SubB", "Base"); prog.classes.push_back(sb.cls);
        ClassBuilder cb("T", "java/lang/Object", 49);
        // 0: iload_0; 1: ifeq 8 (+7); 4: aload_1; 5: goto 9 (+4); 8: aload_2; 9: areturn
        cb.add_method("f", "(ILSubA;LSubB;)LBase;", ACC_STATIC, 1, 3,
                      {0x1A, 0x99, 0x00, 0x07, 0x2B, 0xA7, 0x00, 0x04, 0x2C, 0xB0});
        prog.classes.push_back(cb.cls);
        expect_ok("pos_v49_common_superclass", prog);
    }
    { // 17. Additional negative checks: empty bytecode, array getfield, nonzero switch pad, bad invoke arg, bad condy bsm
        ClassBuilder cb("T");
        cb.add_method("f", "()V", ACC_STATIC, 0, 0, {});
        expect_err("neg_empty_bytecode", single(cb.cls), "empty bytecode");

        ClassBuilder cb2("T2");
        uint16_t fr = cb2.fieldref("[I", "length", "I");
        std::vector<uint8_t> bc2 = {0x2A, 0xB4}; put_u2(bc2, fr); bc2.push_back(0xAC);
        cb2.add_method("f", "([I)I", ACC_STATIC, 1, 1, bc2);
        expect_err("neg_getfield_array_owner", single(cb2.cls), "CP_FIELDREF");

        ClassBuilder cb3("T3");
        std::vector<uint8_t> bc3 = {0x1A, 0xAA, 1, 0}; // non-zero pad!
        put_s4(bc3, 23); put_s4(bc3, 0); put_s4(bc3, 1); put_s4(bc3, 23); put_s4(bc3, 23);
        bc3.push_back(0xB1);
        cb3.add_method("f", "(I)V", ACC_STATIC, 1, 1, bc3, {0x00, 0x01, 24});
        expect_err("neg_tableswitch_nonzero_pad", single(cb3.cls), "padding");

        ClassBuilder cb4("T4");
        uint16_t mr = cb4.methodref("java/lang/String", "charAt", "(I)C");
        std::vector<uint8_t> bc4 = {0x2A, 0x2A, 0xB6}; put_u2(bc4, mr); bc4.push_back(0xAC);
        cb4.add_method("f", "(Ljava/lang/String;)C", ACC_STATIC, 2, 1, bc4);
        expect_err("neg_invoke_bad_arg", single(cb4.cls), "argument");

        ClassBuilder cb5("T5", "java/lang/Object", 55);
        uint16_t nt = cb5.nat("k", "I");
        CpEntry de; de.tag = CP_DYNAMIC; de.idx1 = 99; de.idx2 = nt;
        uint16_t di = static_cast<uint16_t>(cb5.cls.cp.size());
        cb5.cls.cp.push_back(de);
        std::vector<uint8_t> bc5 = {0x13}; put_u2(bc5, di); bc5.push_back(0xAC);
        cb5.add_method("f", "()I", ACC_STATIC, 1, 0, bc5);
        expect_err("neg_condy_bad_bsm", single(cb5.cls), "bootstrap");
    }
    { // 18. SMT same_locals_1_stack_item_frame_extended (247), same_frame_extended (251), full_frame (255) with Uninitialized
        ClassBuilder cb("T");
        // 0: new Object; 3: dup; 4: iload_0; 5: ifeq 10 (+5); 8: goto 10 (+2);
        // 10: invokespecial Object.<init>; 13: astore_1; 14: goto 17 (+3); 17: aload_1; 18: ifnonnull 22 (+4); 21: return; 22: return
        // Wait: at pc=10, stack is [Uninitialized(0), Uninitialized(0)], locals is [Int]
        uint16_t oc = cb.cp_class("java/lang/Object");
        uint16_t oi = cb.methodref("java/lang/Object", "<init>", "()V");
        std::vector<uint8_t> bc = {0xBB}; put_u2(bc, oc); // 0..2
        bc.push_back(0x59); // 3: dup
        bc.push_back(0x1A); // 4: iload_0
        bc.push_back(0x99); put_u2(bc, 6); // 5..7: ifeq 11
        bc.push_back(0xA7); put_u2(bc, 3); // 8..10: goto 11
        bc.push_back(0xB7); put_u2(bc, oi); // 11..13: invokespecial
        bc.push_back(0xA7); put_u2(bc, 3); // 14..16: goto 17
        bc.push_back(0xB0); // 17: areturn
        std::vector<uint8_t> smt = {
            0x00, 0x02,
            255, 0x00, 11, 0x00, 1, 1, 0x00, 2, 8, 0x00, 0x00, 8, 0x00, 0x00, // pc=11: [Int], [uninit@0, uninit@0]
            247, 0x00, 5, 7 // pc=17 (11+1+5): [Int], [Object]
        };
        put_u2(smt, oc);
        cb.add_method("f", "(I)Ljava/lang/Object;", ACC_STATIC, 3, 1, bc, smt);
        expect_ok("pos_smt_full_uninit_and_247", single(cb.cls));
    }

    std::printf("unit tests: %d/%d passed (%d failed)\n", g_pass, g_pass + g_fail, g_fail);
    return g_fail == 0 ? 0 : 1;
}

size_t count_compiled_methods(const AotProgram& prog) {
    size_t n = 0;
    for (const auto& c : prog.classes) {
        for (const auto& m : c.methods) {
            if (!m.has_code) continue;
            if (prog.reachable_methods.empty() ||
                (m.name == "<clinit>" && m.descriptor == "()V" && (m.access_flags & ACC_STATIC)) ||
                prog.reachable_methods.count(c.name + "#" + m.name + "#" + m.descriptor)) {
                ++n;
            }
        }
    }
    return n;
}

bool load_raw_archive(const std::string& path, AotProgram& prog, std::string& err) {
    ZipArchive zr;
    if (!zr.open_file(path)) { err = "failed to open archive: " + path; return false; }
    std::vector<size_t> idxs;
    const auto& ents = zr.entries();
    for (size_t i = 0; i < ents.size(); ++i) {
        const auto& e = ents[i];
        if (ends_with(e.name, ".class") && e.name.find("META-INF/versions/") == std::string::npos &&
            !ends_with(e.name, "module-info.class")) {
            idxs.push_back(i);
        }
    }
    prog.classes.resize(idxs.size());
    std::vector<uint8_t> ok(idxs.size(), 0);
    parallel_for(idxs.size(), [&](size_t i) {
        std::vector<uint8_t> buf;
        if (zr.extract_entry(ents[idxs[i]], buf) && parse_class_full(buf.data(), buf.size(), prog.classes[i])) {
            ok[i] = 1;
        }
    });
    std::vector<ParsedClass> kept;
    kept.reserve(idxs.size());
    for (size_t i = 0; i < idxs.size(); ++i) {
        if (ok[i]) kept.push_back(std::move(prog.classes[i]));
    }
    prog.classes = std::move(kept);
    return true;
}

int verify_one(const std::string& label, const std::vector<std::string>& inputs,
               const std::vector<std::string>& cp, const std::string& main_cls,
               bool all_classes, bool raw_archive, bool quiet) {
    AotProgram prog;
    std::string err;
    Timer t_load;
    bool loaded = false;
    if (raw_archive && inputs.size() == 1) {
        loaded = load_raw_archive(inputs[0], prog, err);
    } else {
        AotLoadOptions opts;
        opts.inputs = inputs;
        opts.classpath = cp;
        opts.main_class = main_cls;
        opts.all_classes = all_classes;
        opts.tree_shake = !all_classes;
        opts.shake_methods = !all_classes;
        opts.embed_resources = false;
        loaded = load_aot_program(opts, prog, err);
    }
    double load_ms = t_load.elapsed_ms();
    if (!loaded) {
        std::fprintf(stderr, "LOAD_FAIL %s: %s\n", label.c_str(), err.c_str());
        return 2;
    }
    Timer t_ver;
    bool ok = verify_aot_program(prog, err);
    double ver_ms = t_ver.elapsed_ms();
    size_t nmethods = count_compiled_methods(prog);
    if (!ok) {
        std::printf("FAIL %-45s cls=%5zu methods=%5zu load=%7.2fms verify=%7.2fms | %s\n",
                    label.c_str(), prog.classes.size(), nmethods, load_ms, ver_ms, err.c_str());
        return 1;
    }
    if (!quiet) {
        std::printf("PASS %-45s cls=%5zu methods=%5zu load=%7.2fms verify=%7.2fms\n",
                    label.c_str(), prog.classes.size(), nmethods, load_ms, ver_ms);
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 1) return run_unit_tests();

    std::string mode = argv[1];
    if (mode == "--unit") return run_unit_tests();

    if (mode == "--verify") {
        std::vector<std::string> inputs, cp;
        std::string main_cls, label;
        bool all_classes = false, raw_archive = false, quiet = false;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--all") all_classes = true;
            else if (a == "--raw-archive") raw_archive = true;
            else if (a == "--quiet") quiet = true;
            else if (a == "--main" && i + 1 < argc) main_cls = argv[++i];
            else if (a == "--cp" && i + 1 < argc) cp.push_back(argv[++i]);
            else if (a == "--label" && i + 1 < argc) label = argv[++i];
            else inputs.push_back(a);
        }
        if (label.empty() && !inputs.empty()) label = fs::path(inputs[0]).filename().string();
        return verify_one(label, inputs, cp, main_cls, all_classes, raw_archive, quiet);
    }

    if (mode == "--batch" && argc >= 3) {
        // Each TSV line: label \t input_paths_colon_sep \t cp_colon_sep \t main_cls \t all(0|1)
        std::ifstream in(argv[2]);
        if (!in) { std::fprintf(stderr, "cannot open batch file: %s\n", argv[2]); return 2; }
        bool quiet = (argc >= 4 && std::string(argv[3]) == "--quiet");
        std::string line;
        int pass = 0, fail = 0, load_fail = 0;
        size_t total_cls = 0, total_methods = 0;
        double total_ver_ms = 0.0;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            auto cols = split_string(line, '\t');
            if (cols.size() < 2) continue;
            std::string label = cols[0];
            auto inputs = split_string(cols[1], ';');
            std::vector<std::string> cp;
            if (cols.size() >= 3 && !cols[2].empty()) cp = split_string(cols[2], ';');
            std::string main_cls = (cols.size() >= 4) ? cols[3] : "";
            bool all_c = (cols.size() >= 5 && cols[4] == "1");
            AotLoadOptions opts;
            opts.inputs = inputs;
            opts.classpath = cp;
            opts.main_class = main_cls;
            opts.all_classes = all_c;
            opts.tree_shake = !all_c;
            opts.shake_methods = !all_c;
            opts.embed_resources = false;
            AotProgram prog;
            std::string err;
            if (!load_aot_program(opts, prog, err)) {
                ++load_fail;
                std::printf("LOAD_FAIL %s: %s\n", label.c_str(), err.c_str());
                continue;
            }
            Timer tv;
            bool ok = verify_aot_program(prog, err);
            double vms = tv.elapsed_ms();
            total_ver_ms += vms;
            total_cls += prog.classes.size();
            total_methods += count_compiled_methods(prog);
            if (ok) {
                ++pass;
                if (!quiet) std::printf("PASS %s (cls=%zu verify=%.2fms)\n", label.c_str(), prog.classes.size(), vms);
            } else {
                ++fail;
                std::printf("FAIL %s | %s\n", label.c_str(), err.c_str());
            }
        }
        std::printf("BATCH: %d/%d passed (%d fail, %d load_fail) | cls=%zu methods=%zu total_verify=%.2fms\n",
                    pass, pass + fail + load_fail, fail, load_fail, total_cls, total_methods, total_ver_ms);
        return (fail == 0 && load_fail == 0) ? 0 : 1;
    }

    std::fprintf(stderr, "Usage: %s [--unit | --verify ... | --batch <tsv> [--quiet]]\n", argv[0]);
    return 2;
}
