#include "native/aot_compiler.h"
#include "native/aot_bytecode.h"
#include "native/aot_dispatch.h"
#include "native/aot_indy.h"
#include "classpath/class_reader.h"
#include "common/util.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numeric>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

namespace mcj {

namespace {

// Self-contained fallback mcj_rt.h matching the exact locked src/native/runtime/mcj_rt.h ABI.
// Used automatically ONLY when src/native/runtime/mcj_rt.h + .cpp are not yet present on disk.
const char* MCJ_FALLBACK_RT_HEADER = R"MCJRT(
#pragma once
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

struct McjObj;
struct McjString;
struct McjClass;
struct McjClassInfo;
struct McjMonitor;

union McjSlot {
    int64_t j = 0;
    int32_t i;
    float f;
    double d;
    McjObj* r;
};
static_assert(sizeof(McjSlot) == 8, "McjSlot must be 8 bytes");
static_assert(std::is_trivially_copyable_v<McjSlot>, "McjSlot must be trivially copyable");

using McjTrampolineFn = McjSlot (*)(McjObj* self, const McjSlot* args, int32_t argc);

struct McjFieldInfo {
    const char* name;
    const char* desc;
    uint32_t flags;
    size_t offset;
    void* static_addr;
};

struct McjMethodInfo {
    const char* name;
    const char* desc;
    uint32_t flags;
    McjTrampolineFn invoke;
};

struct McjLineEntry {
    uint16_t start_pc;
    uint16_t line;
};

struct McjMethodMeta {
    const char* class_dot_name;
    const char* method_name;
    const char* source_file;
    const McjLineEntry* lines;
    uint32_t line_count;
};

struct McjResourceEntry {
    const char* path;
    const uint8_t* data;
    size_t size;
};

struct McjGcVisitor {
    virtual ~McjGcVisitor() = default;
    virtual void visit(McjObj* obj) { (void)obj; }
};

struct McjClassInfo {
    int32_t cls_id;
    const char* name;
    const char* dot_name;
    uint32_t flags;
    const McjClassInfo* super_class;
    const McjClassInfo* const* interfaces;
    uint32_t interface_count;
    const McjClassInfo* component_type;
    const McjClassInfo* element_type;
    uint8_t array_dims;
    uint8_t prim_kind; // 0=ref,1=Z,2=B,3=C,4=S,5=I,6=J,7=F,8=D,9=V
    size_t instance_size;
    McjObj* (*clone_fn)(const McjObj*);
    McjObj* (*new_instance_fn)();
    const McjFieldInfo* fields;
    uint32_t field_count;
    const McjMethodInfo* methods;
    uint32_t method_count;
    mutable McjClass* java_class_obj;
};

struct McjClinitState {
    std::atomic<int32_t> state{0}; // 0=UNINIT, 1=IN_PROGRESS, 2=DONE, 3=ERROR
    std::atomic<uint64_t> owner_tid{0};
};

inline uint64_t mcj_current_tid() {
    static std::atomic<uint64_t> next_tid{1};
    thread_local uint64_t tid = next_tid.fetch_add(1, std::memory_order_relaxed);
    return tid;
}

template <typename T, typename... Args>
inline T* mcj_alloc(Args&&... args) {
    return new T(std::forward<Args>(args)...);
}

inline void mcj_register_static_root(McjObj** slot) { (void)slot; }

// Stack frame tracking for stack traces + StackOverflowError protection
[[noreturn]] inline void mcj_throw_stack_overflow();
struct McjStackFrame {
    const McjMethodMeta* meta;
    const int32_t* pc_ptr;
    McjStackFrame* prev;
    inline static thread_local McjStackFrame* tls_top = nullptr;
    inline static thread_local int32_t tls_depth = 0;
    explicit McjStackFrame(const McjMethodMeta* m, const int32_t* pc = nullptr)
        : meta(m), pc_ptr(pc), prev(tls_top) {
        if (++tls_depth > 4096) {
            --tls_depth;
            mcj_throw_stack_overflow();
        }
        tls_top = this;
    }
    ~McjStackFrame() { tls_top = prev; --tls_depth; }
};

// Builtin ClassInfo declarations
inline McjClassInfo g_rt_cls_Z{1, "Z", "boolean", 0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 1, 1, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_B{2, "B", "byte",    0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 2, 1, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_C{3, "C", "char",    0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 3, 2, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_S{4, "S", "short",   0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 4, 2, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_I{5, "I", "int",     0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 5, 4, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_J{6, "J", "long",    0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 6, 8, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_F{7, "F", "float",   0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 7, 4, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_D{8, "D", "double",  0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 8, 8, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_V{9, "V", "void",    0x0411, nullptr, nullptr, 0, nullptr, nullptr, 0, 9, 0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};

inline McjClassInfo g_rt_cls_Object{10, "java/lang/Object", "java.lang.Object", 0x0001, nullptr, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Cloneable{11, "java/lang/Cloneable", "java.lang.Cloneable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Serializable{12, "java/io/Serializable", "java.io.Serializable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_arr_ifaces[2] = {&g_rt_cls_Cloneable, &g_rt_cls_Serializable};

inline McjClassInfo g_rt_cls_arr_Z{21, "[Z", "[Z", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_Z, &g_rt_cls_Z, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_B{22, "[B", "[B", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_B, &g_rt_cls_B, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_C{23, "[C", "[C", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_C, &g_rt_cls_C, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_S{24, "[S", "[S", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_S, &g_rt_cls_S, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_I{25, "[I", "[I", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_I, &g_rt_cls_I, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_J{26, "[J", "[J", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_J, &g_rt_cls_J, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_F{27, "[F", "[F", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_F, &g_rt_cls_F, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_arr_D{28, "[D", "[D", 0x0411, &g_rt_cls_Object, g_rt_arr_ifaces, 2, &g_rt_cls_D, &g_rt_cls_D, 1, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};

inline McjClassInfo g_rt_cls_Comparable{30, "java/lang/Comparable", "java.lang.Comparable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_CharSequence{31, "java/lang/CharSequence", "java.lang.CharSequence", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Runnable{32, "java/lang/Runnable", "java.lang.Runnable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_AutoCloseable{33, "java/lang/AutoCloseable", "java.lang.AutoCloseable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Iterable{34, "java/lang/Iterable", "java.lang.Iterable", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Iterator{35, "java/util/Iterator", "java.util.Iterator", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Comparator{36, "java/util/Comparator", "java.util.Comparator", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Class{37, "java/lang/Class", "java.lang.Class", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_str_ifaces[3] = {&g_rt_cls_Serializable, &g_rt_cls_Comparable, &g_rt_cls_CharSequence};
inline McjClassInfo g_rt_cls_String{38, "java/lang/String", "java.lang.String", 0x0011, &g_rt_cls_Object, g_rt_str_ifaces, 3, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_sb_ifaces[1] = {&g_rt_cls_CharSequence};
inline McjClassInfo g_rt_cls_StringBuilder{39, "java/lang/StringBuilder", "java.lang.StringBuilder", 0x0011, &g_rt_cls_Object, g_rt_sb_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_StringBuffer{40, "java/lang/StringBuffer", "java.lang.StringBuffer", 0x0011, &g_rt_cls_Object, g_rt_sb_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_enum_ifaces[2] = {&g_rt_cls_Comparable, &g_rt_cls_Serializable};
inline McjClassInfo g_rt_cls_Enum{41, "java/lang/Enum", "java.lang.Enum", 0x0401, &g_rt_cls_Object, g_rt_enum_ifaces, 2, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Number{42, "java/lang/Number", "java.lang.Number", 0x0401, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Boolean{43, "java/lang/Boolean", "java.lang.Boolean", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Byte{44, "java/lang/Byte", "java.lang.Byte", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Short{45, "java/lang/Short", "java.lang.Short", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Character{46, "java/lang/Character", "java.lang.Character", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Integer{47, "java/lang/Integer", "java.lang.Integer", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Long{48, "java/lang/Long", "java.lang.Long", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Float{49, "java/lang/Float", "java.lang.Float", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Double{50, "java/lang/Double", "java.lang.Double", 0x0011, &g_rt_cls_Number, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_System{51, "java/lang/System", "java.lang.System", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Math{52, "java/lang/Math", "java.lang.Math", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_PrintStream{53, "java/io/PrintStream", "java.io.PrintStream", 0x0001, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_coll_ifaces[1] = {&g_rt_cls_Iterable};
inline McjClassInfo g_rt_cls_Collection{54, "java/util/Collection", "java.util.Collection", 0x0601, &g_rt_cls_Object, g_rt_coll_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_list_ifaces[1] = {&g_rt_cls_Collection};
inline McjClassInfo g_rt_cls_List{55, "java/util/List", "java.util.List", 0x0601, &g_rt_cls_Object, g_rt_list_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_al_ifaces[1] = {&g_rt_cls_List};
inline McjClassInfo g_rt_cls_ArrayList{56, "java/util/ArrayList", "java.util.ArrayList", 0x0001, &g_rt_cls_Object, g_rt_al_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Map{57, "java/util/Map", "java.util.Map", 0x0601, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_hm_ifaces[1] = {&g_rt_cls_Map};
inline McjClassInfo g_rt_cls_HashMap{58, "java/util/HashMap", "java.util.HashMap", 0x0001, &g_rt_cls_Object, g_rt_hm_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Arrays{59, "java/util/Arrays", "java.util.Arrays", 0x0001, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Objects{60, "java/util/Objects", "java.util.Objects", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline const McjClassInfo* g_rt_th_ifaces[1] = {&g_rt_cls_Runnable};
inline McjClassInfo g_rt_cls_Thread{61, "java/lang/Thread", "java.lang.Thread", 0x0001, &g_rt_cls_Object, g_rt_th_ifaces, 1, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Record{62, "java/lang/Record", "java.lang.Record", 0x0401, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_MethodType{63, "java/lang/invoke/MethodType", "java.lang.invoke.MethodType", 0x0011, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_MethodHandle{64, "java/lang/invoke/MethodHandle", "java.lang.invoke.MethodHandle", 0x0401, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};

inline McjClassInfo g_rt_cls_Throwable{100, "java/lang/Throwable", "java.lang.Throwable", 0x0001, &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Error{101, "java/lang/Error", "java.lang.Error", 0x0001, &g_rt_cls_Throwable, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_AssertionError{102, "java/lang/AssertionError", "java.lang.AssertionError", 0x0001, &g_rt_cls_Error, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_LinkageError{103, "java/lang/LinkageError", "java.lang.LinkageError", 0x0001, &g_rt_cls_Error, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_ExceptionInInitializerError{104, "java/lang/ExceptionInInitializerError", "java.lang.ExceptionInInitializerError", 0x0001, &g_rt_cls_LinkageError, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_NoClassDefFoundError{105, "java/lang/NoClassDefFoundError", "java.lang.NoClassDefFoundError", 0x0001, &g_rt_cls_LinkageError, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IncompatibleClassChangeError{106, "java/lang/IncompatibleClassChangeError", "java.lang.IncompatibleClassChangeError", 0x0001, &g_rt_cls_LinkageError, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_AbstractMethodError{107, "java/lang/AbstractMethodError", "java.lang.AbstractMethodError", 0x0001, &g_rt_cls_IncompatibleClassChangeError, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_NoSuchMethodError{108, "java/lang/NoSuchMethodError", "java.lang.NoSuchMethodError", 0x0001, &g_rt_cls_IncompatibleClassChangeError, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_StackOverflowError{109, "java/lang/StackOverflowError", "java.lang.StackOverflowError", 0x0001, &g_rt_cls_Error, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_OutOfMemoryError{110, "java/lang/OutOfMemoryError", "java.lang.OutOfMemoryError", 0x0001, &g_rt_cls_Error, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_Exception{120, "java/lang/Exception", "java.lang.Exception", 0x0001, &g_rt_cls_Throwable, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_CloneNotSupportedException{121, "java/lang/CloneNotSupportedException", "java.lang.CloneNotSupportedException", 0x0001, &g_rt_cls_Exception, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_InterruptedException{122, "java/lang/InterruptedException", "java.lang.InterruptedException", 0x0001, &g_rt_cls_Exception, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IOException{123, "java/io/IOException", "java.io.IOException", 0x0001, &g_rt_cls_Exception, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_RuntimeException{130, "java/lang/RuntimeException", "java.lang.RuntimeException", 0x0001, &g_rt_cls_Exception, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_NullPointerException{131, "java/lang/NullPointerException", "java.lang.NullPointerException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_ArithmeticException{132, "java/lang/ArithmeticException", "java.lang.ArithmeticException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_ClassCastException{133, "java/lang/ClassCastException", "java.lang.ClassCastException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IndexOutOfBoundsException{134, "java/lang/IndexOutOfBoundsException", "java.lang.IndexOutOfBoundsException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_ArrayIndexOutOfBoundsException{135, "java/lang/ArrayIndexOutOfBoundsException", "java.lang.ArrayIndexOutOfBoundsException", 0x0001, &g_rt_cls_IndexOutOfBoundsException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_StringIndexOutOfBoundsException{136, "java/lang/StringIndexOutOfBoundsException", "java.lang.StringIndexOutOfBoundsException", 0x0001, &g_rt_cls_IndexOutOfBoundsException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_ArrayStoreException{137, "java/lang/ArrayStoreException", "java.lang.ArrayStoreException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_NegativeArraySizeException{138, "java/lang/NegativeArraySizeException", "java.lang.NegativeArraySizeException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IllegalArgumentException{139, "java/lang/IllegalArgumentException", "java.lang.IllegalArgumentException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_NumberFormatException{140, "java/lang/NumberFormatException", "java.lang.NumberFormatException", 0x0001, &g_rt_cls_IllegalArgumentException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IllegalStateException{141, "java/lang/IllegalStateException", "java.lang.IllegalStateException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_IllegalMonitorStateException{142, "java/lang/IllegalMonitorStateException", "java.lang.IllegalMonitorStateException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
inline McjClassInfo g_rt_cls_UnsupportedOperationException{143, "java/lang/UnsupportedOperationException", "java.lang.UnsupportedOperationException", 0x0001, &g_rt_cls_RuntimeException, nullptr, 0, nullptr, nullptr, 0, 0, 48, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};

// Monitor
struct McjMonitor {
    std::mutex mtx;
    std::condition_variable cv;
    uint64_t owner = 0;
    int32_t count = 0;
};

struct McjObj {
    const McjClassInfo* klass = &g_rt_cls_Object;
    std::atomic<McjMonitor*> monitor{nullptr};
    uint32_t identity_hash = 0;
    uint32_t gc_bits = 0;

    explicit McjObj(const McjClassInfo* c = &g_rt_cls_Object) : klass(c ? c : &g_rt_cls_Object) {}
    McjObj(const McjObj& o) : klass(o.klass), monitor(nullptr), identity_hash(0), gc_bits(0) {}
    McjObj& operator=(const McjObj& o) { klass = o.klass; return *this; }
    virtual ~McjObj() { delete monitor.load(std::memory_order_relaxed); }

    virtual McjString* j_toString();
    virtual bool j_equals(McjObj* other) { return this == other; }
    virtual int32_t j_hashCode();
    virtual McjObj* j_clone();
    virtual int32_t j_compareTo(McjObj* other);
    virtual int32_t j_compare(McjObj* a, McjObj* b);
    virtual void j_run() {}
    virtual void j_close() {}
    virtual McjObj* j_iterator() { return nullptr; }
    virtual bool j_hasNext() { return false; }
    virtual McjObj* j_next() { return nullptr; }
    virtual int32_t j_charSequenceLength() { return 0; }
    virtual uint16_t j_charSequenceCharAt(int32_t) { return 0; }
    virtual McjObj* j_apply(McjObj*) { return nullptr; }
    virtual McjObj* j_biApply(McjObj*, McjObj*) { return nullptr; }
    virtual bool j_test(McjObj*) { return false; }
    virtual void j_accept(McjObj*) {}
    virtual void j_biAccept(McjObj*, McjObj*) {}
    virtual McjObj* j_get() { return nullptr; }
    virtual void mcj_trace(McjGcVisitor&) {}
};

// Forward declarations of core throwing & string functions
[[noreturn]] inline void mcj_throw(McjObj* ex);
[[noreturn]] inline void mcj_throw_npe(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_arith(const char* msg = "/ by zero");
[[noreturn]] inline void mcj_throw_aioobe(int32_t idx, int32_t len);
[[noreturn]] inline void mcj_throw_neg_array_size(int32_t size);
[[noreturn]] inline void mcj_throw_array_store(const McjClassInfo* from, const McjClassInfo* expected);
[[noreturn]] inline void mcj_throw_class_cast(const McjClassInfo* from, const McjClassInfo* to);
[[noreturn]] inline void mcj_throw_abstract_method(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_no_such_method(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_no_class_def(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_icce(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_illegal_monitor_state(const char* msg = nullptr);
[[noreturn]] inline void mcj_throw_clone_not_supported(const char* msg = nullptr);
inline McjString* mcj_str_from_utf8(const char* s, size_t len);
inline McjString* mcj_str_from_utf8_cstr(const char* s);
inline McjString* mcj_str_literal(const char* mutf8, size_t len);

// Assignability & array class interning
inline bool mcj_is_assignable_from(const McjClassInfo* target, const McjClassInfo* src) {
    if (!target || !src) return false;
    if (target == src) return true;
    if (target == &g_rt_cls_Object && src->prim_kind == 0) return true;
    if (src->array_dims > 0) {
        if (target == &g_rt_cls_Cloneable || target == &g_rt_cls_Serializable) return true;
        if (target->array_dims > 0 && src->component_type && target->component_type) {
            if (src->component_type->prim_kind != 0 || target->component_type->prim_kind != 0) {
                return src->component_type == target->component_type;
            }
            return mcj_is_assignable_from(target->component_type, src->component_type);
        }
        return false;
    }
    if (src->super_class && mcj_is_assignable_from(target, src->super_class)) return true;
    for (uint32_t i = 0; i < src->interface_count; ++i) {
        if (src->interfaces && src->interfaces[i] && mcj_is_assignable_from(target, src->interfaces[i])) {
            return true;
        }
    }
    return false;
}

inline int32_t mcj_instanceof(McjObj* obj, const McjClassInfo* target) {
    return (obj && mcj_is_assignable_from(target, obj->klass)) ? 1 : 0;
}

inline McjObj* mcj_checkcast(McjObj* obj, const McjClassInfo* target) {
    if (obj && !mcj_is_assignable_from(target, obj->klass)) {
        mcj_throw_class_cast(obj->klass, target);
    }
    return obj;
}

template <typename T>
inline T* mcj_check_null(T* p) {
    if (!p) mcj_throw_npe();
    return p;
}

inline std::mutex& mcj_class_registry_mtx() { static std::mutex m; return m; }
inline std::unordered_map<std::string, const McjClassInfo*>& mcj_class_registry() {
    static std::unordered_map<std::string, const McjClassInfo*> reg;
    return reg;
}
inline std::unordered_map<const McjClassInfo*, const McjClassInfo*>& mcj_array_class_cache() {
    static std::unordered_map<const McjClassInfo*, const McjClassInfo*> cache;
    return cache;
}
inline std::atomic<int32_t>& mcj_dyn_cid_counter() { static std::atomic<int32_t> c{900000}; return c; }

inline void mcj_register_class(const McjClassInfo* ci) {
    if (!ci || !ci->name) return;
    std::lock_guard<std::mutex> lk(mcj_class_registry_mtx());
    mcj_class_registry()[ci->name] = ci;
}

inline const McjClassInfo* mcj_array_class(const McjClassInfo* comp) {
    if (!comp) comp = &g_rt_cls_Object;
    if (comp == &g_rt_cls_Z) return &g_rt_cls_arr_Z;
    if (comp == &g_rt_cls_B) return &g_rt_cls_arr_B;
    if (comp == &g_rt_cls_C) return &g_rt_cls_arr_C;
    if (comp == &g_rt_cls_S) return &g_rt_cls_arr_S;
    if (comp == &g_rt_cls_I) return &g_rt_cls_arr_I;
    if (comp == &g_rt_cls_J) return &g_rt_cls_arr_J;
    if (comp == &g_rt_cls_F) return &g_rt_cls_arr_F;
    if (comp == &g_rt_cls_D) return &g_rt_cls_arr_D;

    std::lock_guard<std::mutex> lk(mcj_class_registry_mtx());
    auto it = mcj_array_class_cache().find(comp);
    if (it != mcj_array_class_cache().end()) return it->second;

    std::string iname = "[";
    std::string dname = "[";
    if (comp->array_dims > 0 || comp->prim_kind != 0) {
        iname += comp->name;
        dname += comp->dot_name;
    } else {
        iname += "L"; iname += comp->name; iname += ";";
        dname += "L"; dname += comp->dot_name; dname += ";";
    }
    auto* s_in = new std::string(iname);
    auto* s_dn = new std::string(dname);
    const McjClassInfo* elem = (comp->array_dims > 0 && comp->element_type) ? comp->element_type : comp;
    auto* ci = new McjClassInfo{
        mcj_dyn_cid_counter().fetch_add(1), s_in->c_str(), s_dn->c_str(), 0x0411,
        &g_rt_cls_Object, g_rt_arr_ifaces, 2, comp, elem, uint8_t(comp->array_dims + 1), 0,
        32, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr
    };
    mcj_array_class_cache()[comp] = ci;
    mcj_class_registry()[*s_in] = ci;
    return ci;
}

inline const McjClassInfo* mcj_find_class_info(const char* name) {
    if (!name || !*name) return &g_rt_cls_Object;
    std::string s(name);
    if (s == "Z") return &g_rt_cls_Z;
    if (s == "B") return &g_rt_cls_B;
    if (s == "C") return &g_rt_cls_C;
    if (s == "S") return &g_rt_cls_S;
    if (s == "I") return &g_rt_cls_I;
    if (s == "J") return &g_rt_cls_J;
    if (s == "F") return &g_rt_cls_F;
    if (s == "D") return &g_rt_cls_D;
    if (s == "V") return &g_rt_cls_V;
    if (s[0] == '[') {
        std::string rem = s.substr(1);
        if (rem.size() >= 2 && rem.front() == 'L' && rem.back() == ';') rem = rem.substr(1, rem.size() - 2);
        return mcj_array_class(mcj_find_class_info(rem.c_str()));
    }
    std::lock_guard<std::mutex> lk(mcj_class_registry_mtx());
    auto it = mcj_class_registry().find(s);
    if (it != mcj_class_registry().end()) return it->second;
    std::string dot = s;
    for (char& ch : dot) if (ch == '/') ch = '.';
    auto* s_in = new std::string(s);
    auto* s_dn = new std::string(dot);
    auto* ci = new McjClassInfo{
        mcj_dyn_cid_counter().fetch_add(1), s_in->c_str(), s_dn->c_str(), 0x0001,
        &g_rt_cls_Object, nullptr, 0, nullptr, nullptr, 0, 0, 32,
        nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr
    };
    mcj_class_registry()[*s_in] = ci;
    return ci;
}

// UTF-16 String & interning
struct McjString : McjObj {
    std::u16string chars;
    mutable int32_t cached_hash = 0;
    mutable bool hash_computed = false;

    explicit McjString(std::u16string s = {}) : McjObj(&g_rt_cls_String), chars(std::move(s)) {}
    std::string to_utf8() const {
        std::string out;
        out.reserve(chars.size());
        for (size_t i = 0; i < chars.size(); ++i) {
            uint32_t cp = chars[i];
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < chars.size() &&
                chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (chars[++i] - 0xDC00);
            }
            if (cp < 0x80) out.push_back(char(cp));
            else if (cp < 0x800) {
                out.push_back(char(0xC0 | (cp >> 6)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                out.push_back(char(0xE0 | (cp >> 12)));
                out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(char(0xF0 | (cp >> 18)));
                out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
                out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(char(0x80 | (cp & 0x3F)));
            }
        }
        return out;
    }
    McjString* j_toString() override { return this; }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        if (!o || o->klass != &g_rt_cls_String) return false;
        return chars == static_cast<McjString*>(o)->chars;
    }
    int32_t j_hashCode() override {
        if (!hash_computed) {
            uint32_t h = 0;
            for (char16_t c : chars) h = h * 31u + uint32_t(c);
            cached_hash = static_cast<int32_t>(h);
            hash_computed = true;
        }
        return cached_hash;
    }
    int32_t j_compareTo(McjObj* o) override {
        auto* other = static_cast<McjString*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_String));
        size_t n = std::min(chars.size(), other->chars.size());
        for (size_t i = 0; i < n; ++i) {
            if (chars[i] != other->chars[i]) return int32_t(chars[i]) - int32_t(other->chars[i]);
        }
        return int32_t(chars.size()) - int32_t(other->chars.size());
    }
    int32_t j_charSequenceLength() override { return int32_t(chars.size()); }
    uint16_t j_charSequenceCharAt(int32_t idx) override {
        if (idx < 0 || idx >= int32_t(chars.size())) mcj_throw_aioobe(idx, int32_t(chars.size()));
        return uint16_t(chars[size_t(idx)]);
    }
};

inline std::u16string mcj_decode_mutf8(const char* data, size_t len) {
    std::u16string out;
    out.reserve(len);
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    size_t i = 0;
    while (i < len) {
        uint8_t c = p[i];
        if ((c & 0x80) == 0) {
            out.push_back(char16_t(c));
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            uint16_t ch = uint16_t(((c & 0x1F) << 6) | (p[i + 1] & 0x3F));
            out.push_back(char16_t(ch));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            uint16_t ch = uint16_t(((c & 0x0F) << 12) | ((p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F));
            out.push_back(char16_t(ch));
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
            uint32_t cp = ((uint32_t(c & 0x07) << 18) | (uint32_t(p[i + 1] & 0x3F) << 12) |
                           (uint32_t(p[i + 2] & 0x3F) << 6) | uint32_t(p[i + 3] & 0x3F)) - 0x10000;
            out.push_back(char16_t(0xD800 + (cp >> 10)));
            out.push_back(char16_t(0xDC00 + (cp & 0x3FF)));
            i += 4;
        } else {
            out.push_back(char16_t(c));
            ++i;
        }
    }
    return out;
}

inline McjString* mcj_str_from_utf16(std::u16string s) { return mcj_alloc<McjString>(std::move(s)); }
inline McjString* mcj_str_from_utf8(const char* s, size_t len) {
    return mcj_alloc<McjString>(mcj_decode_mutf8(s ? s : "", s ? len : 0));
}
inline McjString* mcj_str_from_utf8_cstr(const char* s) {
    return mcj_str_from_utf8(s ? s : "", s ? std::strlen(s) : 0);
}
inline McjString* mcj_str_intern(McjString* s) {
    if (!s) return nullptr;
    static std::mutex m;
    static std::unordered_map<std::u16string, McjString*> pool;
    std::lock_guard<std::mutex> lk(m);
    auto it = pool.find(s->chars);
    if (it != pool.end()) return it->second;
    pool.emplace(s->chars, s);
    return s;
}
inline McjString* mcj_str_literal(const char* mutf8, size_t len) {
    return mcj_str_intern(mcj_str_from_utf8(mutf8, len));
}

inline int32_t mcj_identity_hash(McjObj* o) {
    if (!o) return 0;
    if (o->identity_hash == 0) {
        static std::atomic<uint32_t> seq{0x1234567u};
        uint32_t h = seq.fetch_add(0x9e3779b9u, std::memory_order_relaxed) & 0x7fffffffu;
        o->identity_hash = h ? h : 1u;
    }
    return static_cast<int32_t>(o->identity_hash);
}
inline int32_t McjObj::j_hashCode() { return mcj_identity_hash(this); }
inline McjString* McjObj::j_toString() {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "@%x", unsigned(j_hashCode()));
    std::string s = (klass && klass->dot_name) ? klass->dot_name : "java.lang.Object";
    s += buf;
    return mcj_str_from_utf8(s.data(), s.size());
}

// Throwable
struct McjThrowable : McjObj {
    McjString* message = nullptr;
    McjThrowable* cause = nullptr;
    std::vector<McjThrowable*> suppressed;
    std::vector<std::string> trace;

    explicit McjThrowable(const McjClassInfo* ci = &g_rt_cls_Throwable, McjString* msg = nullptr, McjThrowable* c = nullptr)
        : McjObj(ci), message(msg), cause(c) { fill_trace(); }

    void fill_trace() {
        trace.clear();
        for (McjStackFrame* f = McjStackFrame::tls_top; f; f = f->prev) {
            if (!f->meta) continue;
            std::string entry = std::string(f->meta->class_dot_name) + "." + f->meta->method_name + "(";
            if (f->meta->source_file) {
                entry += f->meta->source_file;
                if (f->pc_ptr && f->meta->lines && f->meta->line_count > 0) {
                    int32_t pc = *f->pc_ptr;
                    uint16_t line = 0;
                    for (uint32_t i = 0; i < f->meta->line_count; ++i) {
                        if (int32_t(f->meta->lines[i].start_pc) <= pc) line = f->meta->lines[i].line;
                    }
                    if (line) entry += ":" + std::to_string(line);
                }
            } else {
                entry += "Unknown Source";
            }
            entry += ")";
            trace.push_back(std::move(entry));
        }
    }
    McjString* j_toString() override {
        std::string s = (klass && klass->dot_name) ? klass->dot_name : "java.lang.Throwable";
        if (message) { s += ": "; s += message->to_utf8(); }
        return mcj_str_from_utf8(s.data(), s.size());
    }
};

[[noreturn]] inline void mcj_throw(McjObj* ex) {
    if (!ex) mcj_throw_npe("Cannot throw null exception");
    throw ex;
}
[[noreturn]] inline void mcj_throw_npe(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NullPointerException, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_arith(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_ArithmeticException, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_aioobe(int32_t idx, int32_t len) {
    std::string m = "Index " + std::to_string(idx) + " out of bounds for length " + std::to_string(len);
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_ArrayIndexOutOfBoundsException, mcj_str_from_utf8(m.data(), m.size())));
}
[[noreturn]] inline void mcj_throw_neg_array_size(int32_t size) {
    std::string m = std::to_string(size);
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NegativeArraySizeException, mcj_str_from_utf8(m.data(), m.size())));
}
[[noreturn]] inline void mcj_throw_array_store(const McjClassInfo* from, const McjClassInfo* expected) {
    std::string m = std::string(from && from->dot_name ? from->dot_name : "?") + " cannot be stored in array of " +
                    (expected && expected->dot_name ? expected->dot_name : "?");
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_ArrayStoreException, mcj_str_from_utf8(m.data(), m.size())));
}
[[noreturn]] inline void mcj_throw_class_cast(const McjClassInfo* from, const McjClassInfo* to) {
    std::string m = std::string(from && from->dot_name ? from->dot_name : "?") + " cannot be cast to " +
                    (to && to->dot_name ? to->dot_name : "?");
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_ClassCastException, mcj_str_from_utf8(m.data(), m.size())));
}
[[noreturn]] inline void mcj_throw_abstract_method(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_AbstractMethodError, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_no_such_method(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NoSuchMethodError, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_no_class_def(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NoClassDefFoundError, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_icce(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_IncompatibleClassChangeError, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_illegal_monitor_state(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_IllegalMonitorStateException, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_clone_not_supported(const char* msg) {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_CloneNotSupportedException, msg ? mcj_str_from_utf8_cstr(msg) : nullptr));
}
[[noreturn]] inline void mcj_throw_stack_overflow() {
    throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_StackOverflowError, nullptr));
}

inline int32_t McjObj::j_compareTo(McjObj*) { mcj_throw_class_cast(klass, &g_rt_cls_Comparable); }
inline int32_t McjObj::j_compare(McjObj*, McjObj*) { mcj_throw_class_cast(klass, &g_rt_cls_Comparator); }
inline McjObj* McjObj::j_clone() {
    if (!mcj_is_assignable_from(&g_rt_cls_Cloneable, klass)) mcj_throw_clone_not_supported(klass ? klass->dot_name : nullptr);
    if (klass && klass->clone_fn) return klass->clone_fn(this);
    mcj_throw_clone_not_supported(klass ? klass->dot_name : nullptr);
}

// Monitors
inline McjMonitor* mcj_get_monitor(McjObj* o) {
    McjMonitor* m = o->monitor.load(std::memory_order_acquire);
    if (!m) {
        auto* nm = new McjMonitor();
        if (o->monitor.compare_exchange_strong(m, nm, std::memory_order_acq_rel)) m = nm;
        else delete nm;
    }
    return m;
}
inline void mcj_monitorenter(McjObj* o) {
    if (!o) mcj_throw_npe("monitorenter on null");
    McjMonitor* m = mcj_get_monitor(o);
    uint64_t tid = mcj_current_tid();
    std::unique_lock<std::mutex> lk(m->mtx);
    while (m->owner != 0 && m->owner != tid) m->cv.wait(lk);
    m->owner = tid;
    ++m->count;
}
inline void mcj_monitorexit(McjObj* o) {
    if (!o) mcj_throw_npe("monitorexit on null");
    McjMonitor* m = o->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state("Monitor not held");
    uint64_t tid = mcj_current_tid();
    std::unique_lock<std::mutex> lk(m->mtx);
    if (m->owner != tid || m->count <= 0) mcj_throw_illegal_monitor_state("Monitor not held by current thread");
    if (--m->count == 0) { m->owner = 0; m->cv.notify_one(); }
}
struct McjMonitorGuard {
    McjObj* obj;
    explicit McjMonitorGuard(McjObj* o) : obj(o) { mcj_monitorenter(obj); }
    ~McjMonitorGuard() { if (obj) mcj_monitorexit(obj); }
};

// JVMS 5.5 thread-safe <clinit>
inline void mcj_clinit_exec(McjClinitState* st, const McjClassInfo* cls, void (*body)()) {
    if (st->state.load(std::memory_order_acquire) == 2) return;
    static std::mutex g_cmtx;
    static std::condition_variable g_ccv;
    uint64_t tid = mcj_current_tid();
    {
        std::unique_lock<std::mutex> lk(g_cmtx);
        while (true) {
            int32_t s = st->state.load(std::memory_order_acquire);
            if (s == 2) return;
            if (s == 3) mcj_throw_no_class_def(cls ? cls->dot_name : "clinit failed");
            if (s == 1) {
                if (st->owner_tid.load(std::memory_order_relaxed) == tid) return;
                g_ccv.wait(lk);
                continue;
            }
            st->owner_tid.store(tid, std::memory_order_relaxed);
            st->state.store(1, std::memory_order_release);
            break;
        }
    }
    try {
        if (body) body();
        std::lock_guard<std::mutex> lk(g_cmtx);
        st->state.store(2, std::memory_order_release);
        g_ccv.notify_all();
    } catch (McjObj* ex) {
        {
            std::lock_guard<std::mutex> lk(g_cmtx);
            st->state.store(3, std::memory_order_release);
            g_ccv.notify_all();
        }
        if (!mcj_instanceof(ex, &g_rt_cls_Error)) {
            auto* err = mcj_alloc<McjThrowable>(&g_rt_cls_ExceptionInInitializerError, nullptr,
                mcj_instanceof(ex, &g_rt_cls_Throwable) ? static_cast<McjThrowable*>(ex) : nullptr);
            throw static_cast<McjObj*>(err);
        }
        throw;
    }
}

// Exact JVMS arithmetic & float/double conversions
inline float mcj_bits_to_float(uint32_t u) { float f; std::memcpy(&f, &u, 4); return f; }
inline double mcj_bits_to_double(uint64_t u) { double d; std::memcpy(&d, &u, 8); return d; }

inline int32_t mcj_idiv(int32_t a, int32_t b) {
    if (b == 0) mcj_throw_arith("/ by zero");
    if (a == INT32_MIN && b == -1) return INT32_MIN;
    return a / b;
}
inline int32_t mcj_irem(int32_t a, int32_t b) {
    if (b == 0) mcj_throw_arith("/ by zero");
    if (a == INT32_MIN && b == -1) return 0;
    return a % b;
}
inline int64_t mcj_ldiv(int64_t a, int64_t b) {
    if (b == 0) mcj_throw_arith("/ by zero");
    if (a == INT64_MIN && b == -1LL) return INT64_MIN;
    return a / b;
}
inline int64_t mcj_lrem(int64_t a, int64_t b) {
    if (b == 0) mcj_throw_arith("/ by zero");
    if (a == INT64_MIN && b == -1LL) return 0;
    return a % b;
}
inline int32_t mcj_f2i(float x) {
    if (std::isnan(x)) return 0;
    if (x >= 2147483648.0f) return INT32_MAX;
    if (x <= -2147483648.0f) return INT32_MIN;
    return static_cast<int32_t>(x);
}
inline int64_t mcj_f2l(float x) {
    if (std::isnan(x)) return 0;
    if (x >= 9223372036854775808.0f) return INT64_MAX;
    if (x <= -9223372036854775808.0f) return INT64_MIN;
    return static_cast<int64_t>(x);
}
inline int32_t mcj_d2i(double x) {
    if (std::isnan(x)) return 0;
    if (x >= 2147483647.0) return INT32_MAX;
    if (x <= -2147483648.0) return INT32_MIN;
    return static_cast<int32_t>(x);
}
inline int64_t mcj_d2l(double x) {
    if (std::isnan(x)) return 0;
    if (x >= 9223372036854775808.0) return INT64_MAX;
    if (x <= -9223372036854775808.0) return INT64_MIN;
    return static_cast<int64_t>(x);
}
inline int32_t mcj_fcmpl(float a, float b) {
    if (std::isnan(a) || std::isnan(b)) return -1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}
inline int32_t mcj_fcmpg(float a, float b) {
    if (std::isnan(a) || std::isnan(b)) return 1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}
inline int32_t mcj_dcmpl(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return -1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}
inline int32_t mcj_dcmpg(double a, double b) {
    if (std::isnan(a) || std::isnan(b)) return 1;
    return (a < b) ? -1 : ((a > b) ? 1 : 0);
}
inline float mcj_frem(float a, float b) { return std::fmod(a, b); }
inline double mcj_drem(double a, double b) { return std::fmod(a, b); }

// Typed Arrays
struct McjArrayBase : McjObj {
    int32_t length = 0;
    McjArrayBase(const McjClassInfo* ci, int32_t len) : McjObj(ci), length(len) {}
};
template <typename T>
struct McjPrimArray : McjArrayBase {
    std::vector<T> elems;
    McjPrimArray(const McjClassInfo* ci, int32_t len) : McjArrayBase(ci, len), elems(size_t(len)) {}
    McjObj* j_clone() override {
        auto* c = mcj_alloc<McjPrimArray<T>>(klass, length);
        c->elems = elems;
        return c;
    }
};
using McjBoolArray = McjPrimArray<uint8_t>;
using McjByteArray = McjPrimArray<int8_t>;
using McjCharArray = McjPrimArray<uint16_t>;
using McjShortArray = McjPrimArray<int16_t>;
using McjIntArray = McjPrimArray<int32_t>;
using McjLongArray = McjPrimArray<int64_t>;
using McjFloatArray = McjPrimArray<float>;
using McjDoubleArray = McjPrimArray<double>;

struct McjObjArray : McjArrayBase {
    std::vector<McjObj*> elems;
    McjObjArray(const McjClassInfo* ci, int32_t len) : McjArrayBase(ci, len), elems(size_t(len), nullptr) {}
    McjObj* j_clone() override {
        auto* c = mcj_alloc<McjObjArray>(klass, length);
        c->elems = elems;
        return c;
    }
};

inline McjObj* mcj_new_prim_array(uint8_t atype, int32_t len) {
    if (len < 0) mcj_throw_neg_array_size(len);
    switch (atype) {
        case 4: return mcj_alloc<McjBoolArray>(&g_rt_cls_arr_Z, len);
        case 5: return mcj_alloc<McjCharArray>(&g_rt_cls_arr_C, len);
        case 6: return mcj_alloc<McjFloatArray>(&g_rt_cls_arr_F, len);
        case 7: return mcj_alloc<McjDoubleArray>(&g_rt_cls_arr_D, len);
        case 8: return mcj_alloc<McjByteArray>(&g_rt_cls_arr_B, len);
        case 9: return mcj_alloc<McjShortArray>(&g_rt_cls_arr_S, len);
        case 10: return mcj_alloc<McjIntArray>(&g_rt_cls_arr_I, len);
        case 11: return mcj_alloc<McjLongArray>(&g_rt_cls_arr_J, len);
        default: mcj_throw_icce("Invalid newarray atype");
    }
}
inline McjObj* mcj_new_obj_array(const McjClassInfo* comp, int32_t len) {
    if (len < 0) mcj_throw_neg_array_size(len);
    return mcj_alloc<McjObjArray>(mcj_array_class(comp), len);
}
inline McjObj* mcj_multianewarray_rec(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims) {
    int32_t n = dims[0];
    if (ndims == 1) {
        if (arr_cls == &g_rt_cls_arr_Z) return mcj_new_prim_array(4, n);
        if (arr_cls == &g_rt_cls_arr_C) return mcj_new_prim_array(5, n);
        if (arr_cls == &g_rt_cls_arr_F) return mcj_new_prim_array(6, n);
        if (arr_cls == &g_rt_cls_arr_D) return mcj_new_prim_array(7, n);
        if (arr_cls == &g_rt_cls_arr_B) return mcj_new_prim_array(8, n);
        if (arr_cls == &g_rt_cls_arr_S) return mcj_new_prim_array(9, n);
        if (arr_cls == &g_rt_cls_arr_I) return mcj_new_prim_array(10, n);
        if (arr_cls == &g_rt_cls_arr_J) return mcj_new_prim_array(11, n);
        return mcj_alloc<McjObjArray>(arr_cls, n);
    }
    auto* arr = mcj_alloc<McjObjArray>(arr_cls, n);
    for (int32_t i = 0; i < n; ++i) {
        arr->elems[size_t(i)] = mcj_multianewarray_rec(arr_cls->component_type, dims + 1, ndims - 1);
    }
    return arr;
}
inline McjObj* mcj_multianewarray(const McjClassInfo* arr_cls, const int32_t* dims, int32_t ndims) {
    for (int32_t i = 0; i < ndims; ++i) {
        if (dims[i] < 0) mcj_throw_neg_array_size(dims[i]);
    }
    return mcj_multianewarray_rec(arr_cls, dims, ndims);
}
inline int32_t mcj_array_length(McjObj* o) {
    if (!o) mcj_throw_npe("arraylength on null");
    return static_cast<McjArrayBase*>(o)->length;
}
inline McjObj* mcj_array_clone(McjObj* o) {
    if (!o) mcj_throw_npe("array clone on null");
    return o->j_clone();
}

#define MCJ_ARR_CHECK(arr, idx) do { if (!(arr)) mcj_throw_npe(); auto* __ab = static_cast<McjArrayBase*>(arr); if ((idx) < 0 || (idx) >= __ab->length) mcj_throw_aioobe((idx), __ab->length); } while (0)
inline int32_t mcj_iaload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return static_cast<McjIntArray*>(a)->elems[size_t(i)]; }
inline void mcj_iastore(McjObj* a, int32_t i, int32_t v) { MCJ_ARR_CHECK(a, i); static_cast<McjIntArray*>(a)->elems[size_t(i)] = v; }
inline int64_t mcj_laload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return static_cast<McjLongArray*>(a)->elems[size_t(i)]; }
inline void mcj_lastore(McjObj* a, int32_t i, int64_t v) { MCJ_ARR_CHECK(a, i); static_cast<McjLongArray*>(a)->elems[size_t(i)] = v; }
inline float mcj_faload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return static_cast<McjFloatArray*>(a)->elems[size_t(i)]; }
inline void mcj_fastore(McjObj* a, int32_t i, float v) { MCJ_ARR_CHECK(a, i); static_cast<McjFloatArray*>(a)->elems[size_t(i)] = v; }
inline double mcj_daload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return static_cast<McjDoubleArray*>(a)->elems[size_t(i)]; }
inline void mcj_dastore(McjObj* a, int32_t i, double v) { MCJ_ARR_CHECK(a, i); static_cast<McjDoubleArray*>(a)->elems[size_t(i)] = v; }
inline McjObj* mcj_aaload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return static_cast<McjObjArray*>(a)->elems[size_t(i)]; }
inline void mcj_aastore(McjObj* a, int32_t i, McjObj* v) {
    MCJ_ARR_CHECK(a, i);
    auto* oa = static_cast<McjObjArray*>(a);
    if (v && oa->klass->component_type && !mcj_is_assignable_from(oa->klass->component_type, v->klass)) {
        mcj_throw_array_store(v->klass, oa->klass->component_type);
    }
    oa->elems[size_t(i)] = v;
}
inline int32_t mcj_baload(McjObj* a, int32_t i) {
    MCJ_ARR_CHECK(a, i);
    if (a->klass == &g_rt_cls_arr_Z) return int32_t(static_cast<McjBoolArray*>(a)->elems[size_t(i)]);
    return int32_t(static_cast<McjByteArray*>(a)->elems[size_t(i)]);
}
inline void mcj_bastore(McjObj* a, int32_t i, int32_t v) {
    MCJ_ARR_CHECK(a, i);
    if (a->klass == &g_rt_cls_arr_Z) static_cast<McjBoolArray*>(a)->elems[size_t(i)] = uint8_t(v & 1);
    else static_cast<McjByteArray*>(a)->elems[size_t(i)] = int8_t(v);
}
inline int32_t mcj_caload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return int32_t(static_cast<McjCharArray*>(a)->elems[size_t(i)]); }
inline void mcj_castore(McjObj* a, int32_t i, int32_t v) { MCJ_ARR_CHECK(a, i); static_cast<McjCharArray*>(a)->elems[size_t(i)] = uint16_t(v); }
inline int32_t mcj_saload(McjObj* a, int32_t i) { MCJ_ARR_CHECK(a, i); return int32_t(static_cast<McjShortArray*>(a)->elems[size_t(i)]); }
inline void mcj_sastore(McjObj* a, int32_t i, int32_t v) { MCJ_ARR_CHECK(a, i); static_cast<McjShortArray*>(a)->elems[size_t(i)] = int16_t(v); }
#undef MCJ_ARR_CHECK

// String formatting & concat
inline McjString* mcj_val_str_i(int32_t v) { auto s = std::to_string(v); return mcj_str_from_utf8(s.data(), s.size()); }
inline McjString* mcj_val_str_j(int64_t v) { auto s = std::to_string(v); return mcj_str_from_utf8(s.data(), s.size()); }
inline McjString* mcj_val_str_z(int32_t v) { return mcj_str_literal(v ? "true" : "false", v ? 4 : 5); }
inline McjString* mcj_val_str_c(int32_t v) { std::u16string u(1, char16_t(v)); return mcj_str_from_utf16(std::move(u)); }
inline McjString* mcj_val_str_b(int32_t v) { return mcj_val_str_i(int8_t(v)); }
inline McjString* mcj_val_str_s(int32_t v) { return mcj_val_str_i(int16_t(v)); }
inline std::string mcj_format_java_fp(double v, bool is_float) {
    if (std::isnan(v)) return "NaN";
    if (std::isinf(v)) return v < 0 ? "-Infinity" : "Infinity";
    if (v == 0.0) return std::signbit(v) ? "-0.0" : "0.0";
    if (is_float && std::fabs(float(v)) == std::numeric_limits<float>::denorm_min()) {
        return std::signbit(v) ? "-1.4E-45" : "1.4E-45";
    }
    if (!is_float && std::fabs(v) == std::numeric_limits<double>::denorm_min()) {
        return std::signbit(v) ? "-4.9E-324" : "4.9E-324";
    }
    char buf[64];
    bool neg = std::signbit(v);
    double av = std::fabs(v);
    std::to_chars_result r;
    if (av >= 1e-3 && av < 1e7) {
        r = is_float ? std::to_chars(buf, buf + sizeof(buf), float(av), std::chars_format::fixed)
                     : std::to_chars(buf, buf + sizeof(buf), av, std::chars_format::fixed);
        std::string s(buf, r.ptr);
        if (s.find('.') == std::string::npos) {
            s += ".0";
        } else {
            while (s.size() > 2 && s.back() == '0' && s[s.size() - 2] != '.') s.pop_back();
        }
        return neg ? ("-" + s) : s;
    } else {
        r = is_float ? std::to_chars(buf, buf + sizeof(buf), float(av), std::chars_format::scientific)
                     : std::to_chars(buf, buf + sizeof(buf), av, std::chars_format::scientific);
        std::string s(buf, r.ptr);
        auto ep = s.find('e');
        if (ep != std::string::npos) {
            std::string mant = s.substr(0, ep);
            std::string exp_s = s.substr(ep + 1);
            if (mant.find('.') == std::string::npos) mant += ".0";
            int exp_v = std::atoi(exp_s.c_str());
            s = mant + "E" + std::to_string(exp_v);
        }
        return neg ? ("-" + s) : s;
    }
}
inline McjString* mcj_val_str_f(float v) {
    auto s = mcj_format_java_fp(double(v), true);
    return mcj_str_from_utf8(s.data(), s.size());
}
inline McjString* mcj_val_str_d(double v) {
    auto s = mcj_format_java_fp(v, false);
    return mcj_str_from_utf8(s.data(), s.size());
}
inline McjString* mcj_val_str_r(McjObj* o) {
    if (!o) return mcj_str_literal("null", 4);
    McjString* s = o->j_toString();
    return s ? s : mcj_str_literal("null", 4);
}
inline McjString* mcj_str_concat(McjString* const* parts, int32_t n) {
    size_t total = 0;
    for (int32_t i = 0; i < n; ++i) total += parts[i] ? parts[i]->chars.size() : 4;
    std::u16string out;
    out.reserve(total);
    for (int32_t i = 0; i < n; ++i) {
        if (parts[i]) out.append(parts[i]->chars);
        else out.append(u"null");
    }
    return mcj_str_from_utf16(std::move(out));
}

// Builtin structs & core stdlib functions
struct McjClass : McjObj {
    const McjClassInfo* target = nullptr;
    explicit McjClass(const McjClassInfo* t) : McjObj(&g_rt_cls_Class), target(t) {}
    McjString* j_toString() override {
        std::string p = (target && (target->flags & 0x0200)) ? "interface " :
                        (target && target->prim_kind != 0) ? "" : "class ";
        p += (target && target->dot_name) ? target->dot_name : "?";
        return mcj_str_from_utf8(p.data(), p.size());
    }
};
inline McjClass* mcj_get_class_obj(const McjClassInfo* ci) {
    if (!ci) ci = &g_rt_cls_Object;
    if (!ci->java_class_obj) ci->java_class_obj = mcj_alloc<McjClass>(ci);
    return ci->java_class_obj;
}

struct McjEnumBase : McjObj {
    McjString* enum_name = nullptr;
    int32_t enum_ordinal = 0;
    explicit McjEnumBase(const McjClassInfo* ci = &g_rt_cls_Enum) : McjObj(ci) {}
    McjString* j_toString() override { return enum_name ? enum_name : mcj_str_literal("Enum", 4); }
    int32_t j_compareTo(McjObj* o) override {
        auto* other = static_cast<McjEnumBase*>(mcj_check_null(o));
        return enum_ordinal - other->enum_ordinal;
    }
};

struct McjStringBuilder : McjObj {
    std::u16string buf;
    explicit McjStringBuilder(const McjClassInfo* ci = &g_rt_cls_StringBuilder) : McjObj(ci) {}
    McjString* j_toString() override { return mcj_str_from_utf16(buf); }
    int32_t j_charSequenceLength() override { return int32_t(buf.size()); }
    uint16_t j_charSequenceCharAt(int32_t i) override {
        if (i < 0 || i >= int32_t(buf.size())) mcj_throw_aioobe(i, int32_t(buf.size()));
        return uint16_t(buf[size_t(i)]);
    }
};

struct McjPrintStream : McjObj {
    bool is_err = false;
    explicit McjPrintStream(bool e = false) : McjObj(&g_rt_cls_PrintStream), is_err(e) {}
};
inline McjObj* mcj_sys_out() { static McjPrintStream s(false); return &s; }
inline McjObj* mcj_sys_err() { static McjPrintStream s(true); return &s; }

struct McjBoxBool : McjObj { int32_t v; explicit McjBoxBool(int32_t x) : McjObj(&g_rt_cls_Boolean), v(x ? 1 : 0) {} McjString* j_toString() override { return mcj_val_str_z(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Boolean && static_cast<McjBoxBool*>(o)->v == v; } int32_t j_hashCode() override { return v ? 1231 : 1237; } };
struct McjBoxByte : McjObj { int32_t v; explicit McjBoxByte(int32_t x) : McjObj(&g_rt_cls_Byte), v(int8_t(x)) {} McjString* j_toString() override { return mcj_val_str_i(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Byte && static_cast<McjBoxByte*>(o)->v == v; } int32_t j_hashCode() override { return v; } };
struct McjBoxShort : McjObj { int32_t v; explicit McjBoxShort(int32_t x) : McjObj(&g_rt_cls_Short), v(int16_t(x)) {} McjString* j_toString() override { return mcj_val_str_i(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Short && static_cast<McjBoxShort*>(o)->v == v; } int32_t j_hashCode() override { return v; } };
struct McjBoxChar : McjObj { int32_t v; explicit McjBoxChar(int32_t x) : McjObj(&g_rt_cls_Character), v(uint16_t(x)) {} McjString* j_toString() override { return mcj_val_str_c(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Character && static_cast<McjBoxChar*>(o)->v == v; } int32_t j_hashCode() override { return v; } };
struct McjBoxInt : McjObj { int32_t v; explicit McjBoxInt(int32_t x) : McjObj(&g_rt_cls_Integer), v(x) {} McjString* j_toString() override { return mcj_val_str_i(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Integer && static_cast<McjBoxInt*>(o)->v == v; } int32_t j_hashCode() override { return v; } int32_t j_compareTo(McjObj* o) override { auto b = static_cast<McjBoxInt*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Integer))->v; return (v < b) ? -1 : ((v > b) ? 1 : 0); } };
struct McjBoxLong : McjObj { int64_t v; explicit McjBoxLong(int64_t x) : McjObj(&g_rt_cls_Long), v(x) {} McjString* j_toString() override { return mcj_val_str_j(v); } bool j_equals(McjObj* o) override { return o && o->klass == &g_rt_cls_Long && static_cast<McjBoxLong*>(o)->v == v; } int32_t j_hashCode() override { return int32_t(uint64_t(v) ^ (uint64_t(v) >> 32)); } };
struct McjBoxFloat : McjObj { float v; explicit McjBoxFloat(float x) : McjObj(&g_rt_cls_Float), v(x) {} McjString* j_toString() override { return mcj_val_str_f(v); } };
struct McjBoxDouble : McjObj { double v; explicit McjBoxDouble(double x) : McjObj(&g_rt_cls_Double), v(x) {} McjString* j_toString() override { return mcj_val_str_d(v); } };

struct McjArrayList : McjObj {
    std::vector<McjObj*> items;
    explicit McjArrayList(const McjClassInfo* ci = &g_rt_cls_ArrayList) : McjObj(ci) {}
    McjObj* j_iterator() override;
};
struct McjListIter : McjObj {
    McjArrayList* list;
    size_t idx = 0;
    explicit McjListIter(McjArrayList* l) : McjObj(&g_rt_cls_Iterator), list(l) {}
    bool j_hasNext() override { return list && idx < list->items.size(); }
    McjObj* j_next() override { return list->items[idx++]; }
};
inline McjObj* McjArrayList::j_iterator() { return mcj_alloc<McjListIter>(this); }

struct McjHashMap : McjObj {
    std::vector<std::pair<McjObj*, McjObj*>> entries;
    explicit McjHashMap(const McjClassInfo* ci = &g_rt_cls_HashMap) : McjObj(ci) {}
};

struct McjThread : McjObj {
    McjObj* target = nullptr;
    std::thread th;
    explicit McjThread(const McjClassInfo* ci = &g_rt_cls_Thread) : McjObj(ci) {}
    ~McjThread() override { if (th.joinable()) th.detach(); }
};

struct McjMethodTypeObj : McjObj {
    std::string desc;
    explicit McjMethodTypeObj(std::string d) : McjObj(&g_rt_cls_MethodType), desc(std::move(d)) {}
};
struct McjMethodHandleObj : McjObj {
    uint8_t ref_kind;
    std::string owner, name, desc;
    McjTrampolineFn fn;
    McjMethodHandleObj(uint8_t rk, std::string o, std::string n, std::string d, McjTrampolineFn f)
        : McjObj(&g_rt_cls_MethodHandle), ref_kind(rk), owner(std::move(o)), name(std::move(n)), desc(std::move(d)), fn(f) {}
};
inline McjObj* mcj_make_method_type(const char* d) { return mcj_alloc<McjMethodTypeObj>(d ? d : ""); }
inline McjObj* mcj_make_method_handle(uint8_t rk, const char* o, const char* n, const char* d, McjTrampolineFn f) {
    return mcj_alloc<McjMethodHandleObj>(rk, o ? o : "", n ? n : "", d ? d : "", f);
}

// Allocators
inline McjObj* mcj_new_Boolean() { return mcj_alloc<McjBoxBool>(0); }
inline McjObj* mcj_new_Byte() { return mcj_alloc<McjBoxByte>(0); }
inline McjObj* mcj_new_Short() { return mcj_alloc<McjBoxShort>(0); }
inline McjObj* mcj_new_Character() { return mcj_alloc<McjBoxChar>(0); }
inline McjObj* mcj_new_Integer() { return mcj_alloc<McjBoxInt>(0); }
inline McjObj* mcj_new_Long() { return mcj_alloc<McjBoxLong>(0); }
inline McjObj* mcj_new_Float() { return mcj_alloc<McjBoxFloat>(0.0f); }
inline McjObj* mcj_new_Double() { return mcj_alloc<McjBoxDouble>(0.0); }
inline void mcj_Boolean_init_Z(McjObj* s, int32_t v) { static_cast<McjBoxBool*>(mcj_check_null(s))->v = v ? 1 : 0; }
inline void mcj_Byte_init_B(McjObj* s, int32_t v) { static_cast<McjBoxByte*>(mcj_check_null(s))->v = int8_t(v); }
inline void mcj_Short_init_S(McjObj* s, int32_t v) { static_cast<McjBoxShort*>(mcj_check_null(s))->v = int16_t(v); }
inline void mcj_Character_init_C(McjObj* s, int32_t v) { static_cast<McjBoxChar*>(mcj_check_null(s))->v = uint16_t(v); }
inline void mcj_Integer_init_I(McjObj* s, int32_t v) { static_cast<McjBoxInt*>(mcj_check_null(s))->v = v; }
inline void mcj_Long_init_J(McjObj* s, int64_t v) { static_cast<McjBoxLong*>(mcj_check_null(s))->v = v; }
inline void mcj_Float_init_F(McjObj* s, float v) { static_cast<McjBoxFloat*>(mcj_check_null(s))->v = v; }
inline void mcj_Double_init_D(McjObj* s, double v) { static_cast<McjBoxDouble*>(mcj_check_null(s))->v = v; }

inline McjObj* mcj_new_Object() { return mcj_alloc<McjObj>(&g_rt_cls_Object); }
inline McjObj* mcj_new_String() { return mcj_alloc<McjString>(); }
inline McjObj* mcj_new_StringBuilder() { return mcj_alloc<McjStringBuilder>(&g_rt_cls_StringBuilder); }
inline McjObj* mcj_new_StringBuffer() { return mcj_alloc<McjStringBuilder>(&g_rt_cls_StringBuffer); }
inline McjObj* mcj_new_ArrayList() { return mcj_alloc<McjArrayList>(&g_rt_cls_ArrayList); }
inline McjObj* mcj_new_HashMap() { return mcj_alloc<McjHashMap>(&g_rt_cls_HashMap); }
inline McjObj* mcj_new_Thread() { return mcj_alloc<McjThread>(&g_rt_cls_Thread); }
#define MCJ_EX_ALLOC(N) inline McjObj* mcj_new_##N() { return mcj_alloc<McjThrowable>(&g_rt_cls_##N); }
MCJ_EX_ALLOC(Throwable) MCJ_EX_ALLOC(Error) MCJ_EX_ALLOC(AssertionError) MCJ_EX_ALLOC(LinkageError)
MCJ_EX_ALLOC(ExceptionInInitializerError) MCJ_EX_ALLOC(NoClassDefFoundError) MCJ_EX_ALLOC(IncompatibleClassChangeError)
MCJ_EX_ALLOC(AbstractMethodError) MCJ_EX_ALLOC(NoSuchMethodError) MCJ_EX_ALLOC(StackOverflowError)
MCJ_EX_ALLOC(OutOfMemoryError) MCJ_EX_ALLOC(Exception) MCJ_EX_ALLOC(CloneNotSupportedException)
MCJ_EX_ALLOC(InterruptedException) MCJ_EX_ALLOC(IOException) MCJ_EX_ALLOC(RuntimeException)
MCJ_EX_ALLOC(NullPointerException) MCJ_EX_ALLOC(ArithmeticException) MCJ_EX_ALLOC(ClassCastException)
MCJ_EX_ALLOC(IndexOutOfBoundsException) MCJ_EX_ALLOC(ArrayIndexOutOfBoundsException)
MCJ_EX_ALLOC(StringIndexOutOfBoundsException) MCJ_EX_ALLOC(ArrayStoreException)
MCJ_EX_ALLOC(NegativeArraySizeException) MCJ_EX_ALLOC(IllegalArgumentException)
MCJ_EX_ALLOC(NumberFormatException) MCJ_EX_ALLOC(IllegalStateException)
MCJ_EX_ALLOC(IllegalMonitorStateException) MCJ_EX_ALLOC(UnsupportedOperationException)
#undef MCJ_EX_ALLOC

// Core stdlib methods
inline void mcj_Object_init(McjObj*) {}
inline McjObj* mcj_Object_toString(McjObj* s) { return mcj_check_null(s)->j_toString(); }
inline int32_t mcj_Object_equals(McjObj* s, McjObj* o) { return mcj_check_null(s)->j_equals(o) ? 1 : 0; }
inline int32_t mcj_Object_hashCode(McjObj* s) { return mcj_check_null(s)->j_hashCode(); }
inline McjObj* mcj_Object_getClass(McjObj* s) { return mcj_get_class_obj(mcj_check_null(s)->klass); }
inline McjObj* mcj_Object_clone(McjObj* s) { return mcj_check_null(s)->j_clone(); }
inline void mcj_Object_notify(McjObj* s) {
    McjMonitor* m = mcj_check_null(s)->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state();
    std::lock_guard<std::mutex> lk(m->mtx);
    if (m->owner != mcj_current_tid()) mcj_throw_illegal_monitor_state();
    m->cv.notify_one();
}
inline void mcj_Object_notifyAll(McjObj* s) {
    McjMonitor* m = mcj_check_null(s)->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state();
    std::lock_guard<std::mutex> lk(m->mtx);
    if (m->owner != mcj_current_tid()) mcj_throw_illegal_monitor_state();
    m->cv.notify_all();
}
inline void mcj_Object_wait_J(McjObj* s, int64_t ms) {
    McjMonitor* m = mcj_check_null(s)->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state();
    uint64_t tid = mcj_current_tid();
    std::unique_lock<std::mutex> lk(m->mtx);
    if (m->owner != tid) mcj_throw_illegal_monitor_state();
    int32_t saved = m->count;
    m->count = 0; m->owner = 0; m->cv.notify_all();
    if (ms > 0) m->cv.wait_for(lk, std::chrono::milliseconds(ms));
    else m->cv.wait(lk);
    while (m->owner != 0 && m->owner != tid) m->cv.wait(lk);
    m->owner = tid; m->count = saved;
}
inline void mcj_Object_wait(McjObj* s) { mcj_Object_wait_J(s, 0); }

inline McjObj* mcj_Class_getName(McjObj* s) { auto* c = static_cast<McjClass*>(mcj_check_null(s)); return mcj_str_from_utf8_cstr(c->target->dot_name); }
inline McjObj* mcj_Class_getSimpleName(McjObj* s) {
    auto* c = static_cast<McjClass*>(mcj_check_null(s));
    std::string n = c->target->dot_name ? c->target->dot_name : "";
    auto p = n.rfind('.'); if (p != std::string::npos) n = n.substr(p + 1);
    auto d = n.rfind('$'); if (d != std::string::npos) n = n.substr(d + 1);
    return mcj_str_from_utf8(n.data(), n.size());
}
inline int32_t mcj_Class_isArray(McjObj* s) { return static_cast<McjClass*>(mcj_check_null(s))->target->array_dims > 0 ? 1 : 0; }
inline int32_t mcj_Class_isInterface(McjObj* s) { return (static_cast<McjClass*>(mcj_check_null(s))->target->flags & 0x0200) ? 1 : 0; }
inline int32_t mcj_Class_isPrimitive(McjObj* s) { return static_cast<McjClass*>(mcj_check_null(s))->target->prim_kind != 0 ? 1 : 0; }
inline McjObj* mcj_Class_getComponentType(McjObj* s) { auto* ct = static_cast<McjClass*>(mcj_check_null(s))->target->component_type; return ct ? mcj_get_class_obj(ct) : nullptr; }
inline McjObj* mcj_Class_getSuperclass(McjObj* s) { auto* sc = static_cast<McjClass*>(mcj_check_null(s))->target->super_class; return sc ? mcj_get_class_obj(sc) : nullptr; }
inline int32_t mcj_Class_isInstance(McjObj* s, McjObj* o) { return mcj_instanceof(o, static_cast<McjClass*>(mcj_check_null(s))->target); }
inline int32_t mcj_Class_isAssignableFrom(McjObj* s, McjObj* o) { return mcj_is_assignable_from(static_cast<McjClass*>(mcj_check_null(s))->target, static_cast<McjClass*>(mcj_check_null(o))->target) ? 1 : 0; }
inline int32_t mcj_Class_desiredAssertionStatus(McjObj*) { return 1; }

inline void mcj_Enum_init(McjObj* s, McjObj* n, int32_t ord) { auto* e = static_cast<McjEnumBase*>(mcj_check_null(s)); e->enum_name = static_cast<McjString*>(n); e->enum_ordinal = ord; }
inline McjObj* mcj_Enum_name(McjObj* s) { return static_cast<McjEnumBase*>(mcj_check_null(s))->enum_name; }
inline int32_t mcj_Enum_ordinal(McjObj* s) { return static_cast<McjEnumBase*>(mcj_check_null(s))->enum_ordinal; }
inline int32_t mcj_Enum_compareTo(McjObj* s, McjObj* o) { return mcj_check_null(s)->j_compareTo(o); }

inline void mcj_Throwable_init(McjObj*) {}
inline void mcj_Throwable_init_S(McjObj* s, McjObj* msg) { static_cast<McjThrowable*>(mcj_check_null(s))->message = static_cast<McjString*>(msg); }
inline void mcj_Throwable_init_T(McjObj* s, McjObj* c) { auto* t = static_cast<McjThrowable*>(mcj_check_null(s)); t->cause = static_cast<McjThrowable*>(c); if (c) t->message = c->j_toString(); }
inline void mcj_Throwable_init_ST(McjObj* s, McjObj* msg, McjObj* c) { auto* t = static_cast<McjThrowable*>(mcj_check_null(s)); t->message = static_cast<McjString*>(msg); t->cause = static_cast<McjThrowable*>(c); }
inline McjObj* mcj_Throwable_getMessage(McjObj* s) { return static_cast<McjThrowable*>(mcj_check_null(s))->message; }
inline McjObj* mcj_Throwable_getCause(McjObj* s) { return static_cast<McjThrowable*>(mcj_check_null(s))->cause; }
inline McjObj* mcj_Throwable_initCause(McjObj* s, McjObj* c) { static_cast<McjThrowable*>(mcj_check_null(s))->cause = static_cast<McjThrowable*>(c); return s; }
inline void mcj_Throwable_addSuppressed(McjObj* s, McjObj* sup) { if (sup) static_cast<McjThrowable*>(mcj_check_null(s))->suppressed.push_back(static_cast<McjThrowable*>(sup)); }
inline void mcj_Throwable_printStackTrace(McjObj* s) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(s));
    std::cerr << t->j_toString()->to_utf8() << "\n";
    for (const auto& f : t->trace) std::cerr << "\tat " << f << "\n";
}
inline void mcj_AssertionError_init_O(McjObj* s, McjObj* o) { static_cast<McjThrowable*>(mcj_check_null(s))->message = mcj_val_str_r(o); }
inline void mcj_AssertionError_init_I(McjObj* s, int32_t v) { static_cast<McjThrowable*>(mcj_check_null(s))->message = mcj_val_str_i(v); }
inline void mcj_AssertionError_init_J(McjObj* s, int64_t v) { static_cast<McjThrowable*>(mcj_check_null(s))->message = mcj_val_str_j(v); }
inline void mcj_AssertionError_init_Z(McjObj* s, int32_t v) { static_cast<McjThrowable*>(mcj_check_null(s))->message = mcj_val_str_z(v); }

inline void mcj_String_init(McjObj*) {}
inline void mcj_String_init_S(McjObj* s, McjObj* o) { static_cast<McjString*>(s)->chars = static_cast<McjString*>(mcj_check_null(o))->chars; }
inline void mcj_String_init_C(McjObj* s, McjObj* arr) { auto* ca = static_cast<McjCharArray*>(mcj_check_null(arr)); static_cast<McjString*>(s)->chars.assign(ca->elems.begin(), ca->elems.end()); }
inline void mcj_String_init_CII(McjObj* s, McjObj* arr, int32_t off, int32_t cnt) { auto* ca = static_cast<McjCharArray*>(mcj_check_null(arr)); static_cast<McjString*>(s)->chars.assign(ca->elems.begin() + off, ca->elems.begin() + off + cnt); }
inline int32_t mcj_String_length(McjObj* s) { return int32_t(static_cast<McjString*>(mcj_check_null(s))->chars.size()); }
inline int32_t mcj_String_isEmpty(McjObj* s) { return static_cast<McjString*>(mcj_check_null(s))->chars.empty() ? 1 : 0; }
inline int32_t mcj_String_charAt(McjObj* s, int32_t idx) { return static_cast<McjString*>(mcj_check_null(s))->j_charSequenceCharAt(idx); }
inline McjObj* mcj_String_substring_I(McjObj* s, int32_t b) { auto& c = static_cast<McjString*>(mcj_check_null(s))->chars; return mcj_str_from_utf16(c.substr(size_t(b))); }
inline McjObj* mcj_String_substring_II(McjObj* s, int32_t b, int32_t e) { auto& c = static_cast<McjString*>(mcj_check_null(s))->chars; return mcj_str_from_utf16(c.substr(size_t(b), size_t(e - b))); }
inline int32_t mcj_String_equals(McjObj* s, McjObj* o) { return mcj_check_null(s)->j_equals(o) ? 1 : 0; }
inline int32_t mcj_String_equalsIgnoreCase(McjObj* s, McjObj* o) {
    if (!o || o->klass != &g_rt_cls_String) return 0;
    auto& a = static_cast<McjString*>(mcj_check_null(s))->chars;
    auto& b = static_cast<McjString*>(o)->chars;
    if (a.size() != b.size()) return 0;
    for (size_t i = 0; i < a.size(); ++i) {
        char16_t x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return 1;
}
inline int32_t mcj_String_compareTo(McjObj* s, McjObj* o) { return mcj_check_null(s)->j_compareTo(o); }
inline int32_t mcj_String_hashCode(McjObj* s) { return mcj_check_null(s)->j_hashCode(); }
inline McjObj* mcj_String_toString(McjObj* s) { return mcj_check_null(s); }
inline McjObj* mcj_String_intern(McjObj* s) { return mcj_str_intern(static_cast<McjString*>(mcj_check_null(s))); }
inline int32_t mcj_String_indexOf_I(McjObj* s, int32_t ch) { auto p = static_cast<McjString*>(mcj_check_null(s))->chars.find(char16_t(ch)); return p == std::u16string::npos ? -1 : int32_t(p); }
inline int32_t mcj_String_indexOf_S(McjObj* s, McjObj* sub) { auto p = static_cast<McjString*>(mcj_check_null(s))->chars.find(static_cast<McjString*>(mcj_check_null(sub))->chars); return p == std::u16string::npos ? -1 : int32_t(p); }
inline int32_t mcj_String_startsWith(McjObj* s, McjObj* pfx) { auto& a = static_cast<McjString*>(mcj_check_null(s))->chars; auto& b = static_cast<McjString*>(mcj_check_null(pfx))->chars; return (a.size() >= b.size() && a.compare(0, b.size(), b) == 0) ? 1 : 0; }
inline int32_t mcj_String_endsWith(McjObj* s, McjObj* sfx) { auto& a = static_cast<McjString*>(mcj_check_null(s))->chars; auto& b = static_cast<McjString*>(mcj_check_null(sfx))->chars; return (a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0) ? 1 : 0; }
inline int32_t mcj_String_contains(McjObj* s, McjObj* sub) { return mcj_String_indexOf_S(s, mcj_val_str_r(mcj_check_null(sub))) >= 0 ? 1 : 0; }
inline McjObj* mcj_String_concat(McjObj* s, McjObj* o) { auto a = static_cast<McjString*>(mcj_check_null(s))->chars; a.append(static_cast<McjString*>(mcj_check_null(o))->chars); return mcj_str_from_utf16(std::move(a)); }
inline McjObj* mcj_String_toCharArray(McjObj* s) { auto& c = static_cast<McjString*>(mcj_check_null(s))->chars; auto* a = mcj_alloc<McjCharArray>(&g_rt_cls_arr_C, int32_t(c.size())); for (size_t i = 0; i < c.size(); ++i) a->elems[i] = uint16_t(c[i]); return a; }
inline McjObj* mcj_String_trim(McjObj* s) { auto& c = static_cast<McjString*>(mcj_check_null(s))->chars; size_t b = 0, e = c.size(); while (b < e && c[b] <= ' ') ++b; while (e > b && c[e - 1] <= ' ') --e; return mcj_str_from_utf16(c.substr(b, e - b)); }

inline void mcj_SB_init(McjObj*) {}
inline void mcj_SB_init_I(McjObj* s, int32_t cap) { if (cap < 0) mcj_throw_neg_array_size(cap); static_cast<McjStringBuilder*>(s)->buf.reserve(size_t(cap)); }
inline void mcj_SB_init_S(McjObj* s, McjObj* str) { static_cast<McjStringBuilder*>(s)->buf = mcj_val_str_r(str)->chars; }
inline McjObj* mcj_SB_append_R(McjObj* s, McjObj* o) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_r(o)->chars); return s; }
inline McjObj* mcj_SB_append_I(McjObj* s, int32_t v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_i(v)->chars); return s; }
inline McjObj* mcj_SB_append_J(McjObj* s, int64_t v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_j(v)->chars); return s; }
inline McjObj* mcj_SB_append_F(McjObj* s, float v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_f(v)->chars); return s; }
inline McjObj* mcj_SB_append_D(McjObj* s, double v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_d(v)->chars); return s; }
inline McjObj* mcj_SB_append_Z(McjObj* s, int32_t v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.append(mcj_val_str_z(v)->chars); return s; }
inline McjObj* mcj_SB_append_C(McjObj* s, int32_t v) { static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.push_back(char16_t(v)); return s; }
inline int32_t mcj_SB_length(McjObj* s) { return int32_t(static_cast<McjStringBuilder*>(mcj_check_null(s))->buf.size()); }
inline int32_t mcj_SB_charAt(McjObj* s, int32_t i) { return static_cast<McjStringBuilder*>(mcj_check_null(s))->j_charSequenceCharAt(i); }
inline McjObj* mcj_SB_toString(McjObj* s) { return static_cast<McjStringBuilder*>(mcj_check_null(s))->j_toString(); }

inline std::ostream& mcj_ps_os(McjObj* s) { return static_cast<McjPrintStream*>(mcj_check_null(s))->is_err ? std::cerr : std::cout; }
inline void mcj_PS_println_V(McjObj* s) { mcj_ps_os(s) << '\n'; }
inline void mcj_PS_println_R(McjObj* s, McjObj* o) { mcj_ps_os(s) << mcj_val_str_r(o)->to_utf8() << '\n'; }
inline void mcj_PS_println_I(McjObj* s, int32_t v) { mcj_ps_os(s) << v << '\n'; }
inline void mcj_PS_println_J(McjObj* s, int64_t v) { mcj_ps_os(s) << v << '\n'; }
inline void mcj_PS_println_F(McjObj* s, float v) { mcj_ps_os(s) << mcj_val_str_f(v)->to_utf8() << '\n'; }
inline void mcj_PS_println_D(McjObj* s, double v) { mcj_ps_os(s) << mcj_val_str_d(v)->to_utf8() << '\n'; }
inline void mcj_PS_println_Z(McjObj* s, int32_t v) { mcj_ps_os(s) << (v ? "true" : "false") << '\n'; }
inline void mcj_PS_println_C(McjObj* s, int32_t v) { mcj_ps_os(s) << mcj_val_str_c(v)->to_utf8() << '\n'; }
inline void mcj_PS_print_R(McjObj* s, McjObj* o) { mcj_ps_os(s) << mcj_val_str_r(o)->to_utf8(); }
inline void mcj_PS_print_I(McjObj* s, int32_t v) { mcj_ps_os(s) << v; }
inline void mcj_PS_print_J(McjObj* s, int64_t v) { mcj_ps_os(s) << v; }
inline void mcj_PS_print_F(McjObj* s, float v) { mcj_ps_os(s) << mcj_val_str_f(v)->to_utf8(); }
inline void mcj_PS_print_D(McjObj* s, double v) { mcj_ps_os(s) << mcj_val_str_d(v)->to_utf8(); }
inline void mcj_PS_print_Z(McjObj* s, int32_t v) { mcj_ps_os(s) << (v ? "true" : "false"); }
inline void mcj_PS_print_C(McjObj* s, int32_t v) { mcj_ps_os(s) << mcj_val_str_c(v)->to_utf8(); }

inline McjObj* mcj_box_int(int32_t v) { return mcj_alloc<McjBoxInt>(v); }
inline int32_t mcj_unbox_int(McjObj* o) { return static_cast<McjBoxInt*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Integer))->v; }
inline McjObj* mcj_box_long(int64_t v) { return mcj_alloc<McjBoxLong>(v); }
inline int64_t mcj_unbox_long(McjObj* o) { return static_cast<McjBoxLong*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Long))->v; }
inline McjObj* mcj_box_float(float v) { return mcj_alloc<McjBoxFloat>(v); }
inline float mcj_unbox_float(McjObj* o) { return static_cast<McjBoxFloat*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Float))->v; }
inline McjObj* mcj_box_double(double v) { return mcj_alloc<McjBoxDouble>(v); }
inline double mcj_unbox_double(McjObj* o) { return static_cast<McjBoxDouble*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Double))->v; }
inline McjObj* mcj_box_bool(int32_t v) { static McjBoxBool t(1), f(0); return v ? &t : &f; }
inline int32_t mcj_unbox_bool(McjObj* o) { return static_cast<McjBoxBool*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Boolean))->v; }
inline McjObj* mcj_box_byte(int32_t v) { return mcj_alloc<McjBoxByte>(v); }
inline int32_t mcj_unbox_byte(McjObj* o) { return static_cast<McjBoxByte*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Byte))->v; }
inline McjObj* mcj_box_short(int32_t v) { return mcj_alloc<McjBoxShort>(v); }
inline int32_t mcj_unbox_short(McjObj* o) { return static_cast<McjBoxShort*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Short))->v; }
inline McjObj* mcj_box_char(int32_t v) { return mcj_alloc<McjBoxChar>(v); }
inline int32_t mcj_unbox_char(McjObj* o) { return static_cast<McjBoxChar*>(mcj_checkcast(mcj_check_null(o), &g_rt_cls_Character))->v; }

inline int32_t mcj_Integer_parseInt_R(McjObj* s, int32_t radix) {
    std::string str = static_cast<McjString*>(mcj_check_null(s))->to_utf8();
    try { size_t pos = 0; long long v = std::stoll(str, &pos, radix); if (pos != str.size() || v < INT32_MIN || v > INT32_MAX) throw 0; return int32_t(v); }
    catch (...) { throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NumberFormatException, static_cast<McjString*>(s))); }
}
inline int32_t mcj_Integer_parseInt(McjObj* s) { return mcj_Integer_parseInt_R(s, 10); }
inline int32_t mcj_Integer_compare(int32_t a, int32_t b) { return (a < b) ? -1 : ((a > b) ? 1 : 0); }
inline int32_t mcj_Integer_hashCode_I(int32_t a) { return a; }
inline int32_t mcj_Long_compare(int64_t a, int64_t b) { return (a < b) ? -1 : ((a > b) ? 1 : 0); }
inline int32_t mcj_Float_floatToRawIntBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return int32_t(u); }
inline int32_t mcj_Float_floatToIntBits(float f) { return std::isnan(f) ? 0x7fc00000 : mcj_Float_floatToRawIntBits(f); }
inline float mcj_Float_intBitsToFloat(int32_t b) { return mcj_bits_to_float(uint32_t(b)); }
inline int32_t mcj_Float_isNaN(float f) { return std::isnan(f) ? 1 : 0; }
inline int32_t mcj_Float_isInfinite(float f) { return std::isinf(f) ? 1 : 0; }
inline int32_t mcj_Float_compare(float a, float b) {
    if (a < b) return -1;
    if (a > b) return 1;
    int32_t ba = mcj_Float_floatToIntBits(a), bb = mcj_Float_floatToIntBits(b);
    return (ba == bb) ? 0 : ((ba < bb) ? -1 : 1);
}
inline int64_t mcj_Double_doubleToRawLongBits(double d) { uint64_t u; std::memcpy(&u, &d, 8); return int64_t(u); }
inline int64_t mcj_Double_doubleToLongBits(double d) { return std::isnan(d) ? 0x7ff8000000000000LL : mcj_Double_doubleToRawLongBits(d); }
inline double mcj_Double_longBitsToDouble(int64_t b) { return mcj_bits_to_double(uint64_t(b)); }
inline int32_t mcj_Double_isNaN(double d) { return std::isnan(d) ? 1 : 0; }
inline int32_t mcj_Double_isInfinite(double d) { return std::isinf(d) ? 1 : 0; }
inline int32_t mcj_Double_compare(double a, double b) {
    if (a < b) return -1;
    if (a > b) return 1;
    int64_t ba = mcj_Double_doubleToLongBits(a), bb = mcj_Double_doubleToLongBits(b);
    return (ba == bb) ? 0 : ((ba < bb) ? -1 : 1);
}

inline int64_t mcj_nano_time() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
inline int64_t mcj_current_millis() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
inline void mcj_System_exit(int32_t code) { std::exit(code); }
inline void mcj_System_gc() {}
inline void mcj_System_arraycopy(McjObj* src, int32_t sp, McjObj* dst, int32_t dp, int32_t len) {
    if (!src || !dst) mcj_throw_npe();
    auto* sa = static_cast<McjArrayBase*>(src);
    auto* da = static_cast<McjArrayBase*>(dst);
    if (len < 0 || sp < 0 || dp < 0 || sp + len > sa->length || dp + len > da->length) mcj_throw_aioobe(sp, sa->length);
    if (len == 0) return;
    if (src->klass == &g_rt_cls_arr_Z && dst->klass == &g_rt_cls_arr_Z) { std::memmove(&static_cast<McjBoolArray*>(dst)->elems[dp], &static_cast<McjBoolArray*>(src)->elems[sp], size_t(len)); return; }
    if (src->klass == &g_rt_cls_arr_B && dst->klass == &g_rt_cls_arr_B) { std::memmove(&static_cast<McjByteArray*>(dst)->elems[dp], &static_cast<McjByteArray*>(src)->elems[sp], size_t(len)); return; }
    if (src->klass == &g_rt_cls_arr_C && dst->klass == &g_rt_cls_arr_C) { std::memmove(&static_cast<McjCharArray*>(dst)->elems[dp], &static_cast<McjCharArray*>(src)->elems[sp], size_t(len) * 2); return; }
    if (src->klass == &g_rt_cls_arr_S && dst->klass == &g_rt_cls_arr_S) { std::memmove(&static_cast<McjShortArray*>(dst)->elems[dp], &static_cast<McjShortArray*>(src)->elems[sp], size_t(len) * 2); return; }
    if (src->klass == &g_rt_cls_arr_I && dst->klass == &g_rt_cls_arr_I) { std::memmove(&static_cast<McjIntArray*>(dst)->elems[dp], &static_cast<McjIntArray*>(src)->elems[sp], size_t(len) * 4); return; }
    if (src->klass == &g_rt_cls_arr_J && dst->klass == &g_rt_cls_arr_J) { std::memmove(&static_cast<McjLongArray*>(dst)->elems[dp], &static_cast<McjLongArray*>(src)->elems[sp], size_t(len) * 8); return; }
    if (src->klass == &g_rt_cls_arr_F && dst->klass == &g_rt_cls_arr_F) { std::memmove(&static_cast<McjFloatArray*>(dst)->elems[dp], &static_cast<McjFloatArray*>(src)->elems[sp], size_t(len) * 4); return; }
    if (src->klass == &g_rt_cls_arr_D && dst->klass == &g_rt_cls_arr_D) { std::memmove(&static_cast<McjDoubleArray*>(dst)->elems[dp], &static_cast<McjDoubleArray*>(src)->elems[sp], size_t(len) * 8); return; }
    if (src->klass->array_dims > 0 && dst->klass->array_dims > 0 && src->klass->component_type->prim_kind == 0 && dst->klass->component_type->prim_kind == 0) {
        auto* so = static_cast<McjObjArray*>(src);
        auto* do_ = static_cast<McjObjArray*>(dst);
        std::vector<McjObj*> tmp(so->elems.begin() + sp, so->elems.begin() + sp + len);
        for (int32_t i = 0; i < len; ++i) mcj_aastore(do_, dp + i, tmp[size_t(i)]);
        return;
    }
    mcj_throw_array_store(src->klass, dst->klass);
}

inline int32_t mcj_Math_abs_I(int32_t x) { return x < 0 ? int32_t(0u - uint32_t(x)) : x; }
inline int64_t mcj_Math_abs_J(int64_t x) { return x < 0 ? int64_t(0ULL - uint64_t(x)) : x; }
inline float mcj_Math_abs_F(float x) { return std::fabs(x); }
inline double mcj_Math_abs_D(double x) { return std::fabs(x); }
inline double mcj_Math_sqrt(double x) { return std::sqrt(x); }
inline int32_t mcj_Math_max_I(int32_t a, int32_t b) { return a >= b ? a : b; }
inline int64_t mcj_Math_max_J(int64_t a, int64_t b) { return a >= b ? a : b; }
inline double mcj_Math_max_D(double a, double b) { return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a >= b ? a : b); }
inline int32_t mcj_Math_min_I(int32_t a, int32_t b) { return a <= b ? a : b; }
inline int64_t mcj_Math_min_J(int64_t a, int64_t b) { return a <= b ? a : b; }
inline double mcj_Math_min_D(double a, double b) { return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a <= b ? a : b); }

inline int32_t mcj_Objects_equals(McjObj* a, McjObj* b) { return (a == b || (a && a->j_equals(b))) ? 1 : 0; }
inline int32_t mcj_Objects_hashCode(McjObj* a) { return a ? a->j_hashCode() : 0; }
inline McjObj* mcj_Objects_requireNonNull(McjObj* a) { return mcj_check_null(a); }
inline McjObj* mcj_Objects_requireNonNull_S(McjObj* a, McjObj* msg) { if (!a) throw static_cast<McjObj*>(mcj_alloc<McjThrowable>(&g_rt_cls_NullPointerException, static_cast<McjString*>(msg))); return a; }

inline void mcj_ArrayList_init_I(McjObj* s, int32_t c) { if (c < 0) mcj_throw_neg_array_size(c); static_cast<McjArrayList*>(s)->items.reserve(size_t(c)); }
inline int32_t mcj_ArrayList_add(McjObj* s, McjObj* v) { static_cast<McjArrayList*>(mcj_check_null(s))->items.push_back(v); return 1; }
inline McjObj* mcj_ArrayList_get(McjObj* s, int32_t i) { auto& v = static_cast<McjArrayList*>(mcj_check_null(s))->items; if (i < 0 || i >= int32_t(v.size())) mcj_throw_aioobe(i, int32_t(v.size())); return v[size_t(i)]; }
inline McjObj* mcj_ArrayList_set(McjObj* s, int32_t i, McjObj* x) { auto& v = static_cast<McjArrayList*>(mcj_check_null(s))->items; if (i < 0 || i >= int32_t(v.size())) mcj_throw_aioobe(i, int32_t(v.size())); McjObj* old = v[size_t(i)]; v[size_t(i)] = x; return old; }
inline int32_t mcj_ArrayList_size(McjObj* s) { return int32_t(static_cast<McjArrayList*>(mcj_check_null(s))->items.size()); }
inline int32_t mcj_ArrayList_isEmpty(McjObj* s) { return static_cast<McjArrayList*>(mcj_check_null(s))->items.empty() ? 1 : 0; }
inline McjObj* mcj_Iterable_iterator(McjObj* s) { return mcj_check_null(s)->j_iterator(); }
inline int32_t mcj_Iterator_hasNext(McjObj* s) { return mcj_check_null(s)->j_hasNext() ? 1 : 0; }
inline McjObj* mcj_Iterator_next(McjObj* s) { return mcj_check_null(s)->j_next(); }

inline McjObj* mcj_HashMap_put(McjObj* s, McjObj* k, McjObj* v) {
    auto* m = static_cast<McjHashMap*>(mcj_check_null(s));
    for (auto& kv : m->entries) { if (mcj_Objects_equals(kv.first, k)) { McjObj* old = kv.second; kv.second = v; return old; } }
    m->entries.push_back({k, v});
    return nullptr;
}
inline McjObj* mcj_HashMap_get(McjObj* s, McjObj* k) {
    auto* m = static_cast<McjHashMap*>(mcj_check_null(s));
    for (auto& kv : m->entries) if (mcj_Objects_equals(kv.first, k)) return kv.second;
    return nullptr;
}
inline int32_t mcj_HashMap_size(McjObj* s) { return int32_t(static_cast<McjHashMap*>(mcj_check_null(s))->entries.size()); }
inline int32_t mcj_HashMap_containsKey(McjObj* s, McjObj* k) {
    auto* m = static_cast<McjHashMap*>(mcj_check_null(s));
    for (auto& kv : m->entries) if (mcj_Objects_equals(kv.first, k)) return 1;
    return 0;
}

inline void mcj_Thread_init_R(McjObj* s, McjObj* r) { static_cast<McjThread*>(mcj_check_null(s))->target = r; }
inline void mcj_Thread_start(McjObj* s) {
    auto* t = static_cast<McjThread*>(mcj_check_null(s));
    t->th = std::thread([t]() {
        try { if (t->target) t->target->j_run(); else t->j_run(); }
        catch (McjObj* ex) { std::cerr << "Uncaught thread exception: " << mcj_val_str_r(ex)->to_utf8() << "\n"; }
    });
}
inline void mcj_Thread_join(McjObj* s) { auto* t = static_cast<McjThread*>(mcj_check_null(s)); if (t->th.joinable()) t->th.join(); }
inline void mcj_Thread_sleep(int64_t ms) { if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline void mcj_Runnable_run(McjObj* s) { mcj_check_null(s)->j_run(); }
inline void mcj_AutoCloseable_close(McjObj* s) { mcj_check_null(s)->j_close(); }
inline int32_t mcj_Comparable_compareTo(McjObj* s, McjObj* o) { return mcj_check_null(s)->j_compareTo(o); }
inline int32_t mcj_Comparator_compare(McjObj* s, McjObj* a, McjObj* b) { return mcj_check_null(s)->j_compare(a, b); }
inline int32_t mcj_CharSequence_length(McjObj* s) { return mcj_check_null(s)->j_charSequenceLength(); }
inline int32_t mcj_CharSequence_charAt(McjObj* s, int32_t i) { return mcj_check_null(s)->j_charSequenceCharAt(i); }

inline void mcj_register_resources(const McjResourceEntry*, size_t) {}
inline void mcj_rt_init(int, char**) {
    mcj_register_class(&g_rt_cls_Object);
    mcj_register_class(&g_rt_cls_String);
    mcj_register_class(&g_rt_cls_Throwable);
}
inline void mcj_rt_shutdown() { std::cout.flush(); std::cerr.flush(); }
inline McjObj* mcj_make_main_args(int argc, char** argv) {
    int32_t n = argc > 1 ? argc - 1 : 0;
    auto* arr = static_cast<McjObjArray*>(mcj_new_obj_array(&g_rt_cls_String, n));
    for (int32_t i = 0; i < n; ++i) arr->elems[size_t(i)] = mcj_str_from_utf8_cstr(argv[i + 1]);
    return arr;
}
inline void mcj_print_uncaught_exception(McjObj* ex) {
    std::cerr << "Exception in thread \"main\" " << mcj_val_str_r(ex)->to_utf8() << "\n";
    if (ex && mcj_instanceof(ex, &g_rt_cls_Throwable)) {
        for (const auto& f : static_cast<McjThrowable*>(ex)->trace) std::cerr << "\tat " << f << "\n";
    }
}
)MCJRT";

std::string find_ndk_arm64_tool(const std::string& sdk_dir, const std::string& tool_suffix, bool api_prefixed) {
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
    if (!api_prefixed) {
        fs::path cand = bin_dir / tool_suffix;
        return fs::is_regular_file(cand, ec) ? cand.string() : "";
    }
    for (int api : {26, 28, 30, 34, 35, 24, 21}) {
        fs::path cand = bin_dir / ("aarch64-linux-android" + std::to_string(api) + "-" + tool_suffix);
        if (fs::is_regular_file(cand, ec)) return cand.string();
    }
    return "";
}

std::string locate_runtime_dir() {
    if (const char* env = std::getenv("MCJ_RUNTIME_DIR"); env && *env) {
        std::error_code ec;
        if (fs::is_regular_file(fs::path(env) / "mcj_rt.h", ec)) return env;
    }
    std::vector<fs::path> candidates;
    char exe_buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_buf[n] = '\0';
        fs::path exe_dir = fs::path(exe_buf).parent_path();
        candidates.push_back(exe_dir / "../src/native/runtime");
        candidates.push_back(exe_dir / "../../src/native/runtime");
        candidates.push_back(exe_dir / "../share/mcj/runtime");
    }
    candidates.push_back(fs::current_path() / "src/native/runtime");

    std::error_code ec;
    for (const auto& dir : candidates) {
        if (!fs::is_regular_file(dir / "mcj_rt.h", ec)) continue;
        // Require at least one .cpp to treat it as the full precompiled static library runtime
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            if (e.is_regular_file() && ends_with(e.path().string(), ".cpp")) {
                return fs::weakly_canonical(dir, ec).string();
            }
        }
    }
    return "";
}

bool run_shell_cmd(const std::string& cmd, std::string& out_log) {
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) {
        out_log = "failed to spawn: " + cmd;
        return false;
    }
    char buf[512];
    while (fgets(buf, sizeof(buf), p)) out_log += buf;
    return pclose(p) == 0;
}

// Detect a fast parallel linker on host (mold > lld > gold > default bfd).
std::pair<std::string, std::string> detect_fast_linker_host() {
    static const std::pair<std::string, std::string> cached = []() -> std::pair<std::string, std::string> {
        auto find_exe = [](const char* name) -> bool {
            std::error_code ec;
            if (::access((std::string("/usr/bin/") + name).c_str(), X_OK) == 0) return true;
            if (::access((std::string("/usr/local/bin/") + name).c_str(), X_OK) == 0) return true;
            if (const char* path_env = std::getenv("PATH")) {
                std::string p(path_env);
                size_t start = 0;
                while (start <= p.size()) {
                    size_t colon = p.find(':', start);
                    std::string dir = (colon == std::string::npos) ? p.substr(start) : p.substr(start, colon - start);
                    if (!dir.empty() && ::access((dir + "/" + name).c_str(), X_OK) == 0) return true;
                    if (colon == std::string::npos) break;
                    start = colon + 1;
                }
            }
            return false;
        };
        if (find_exe("mold") || find_exe("ld.mold")) return {" -fuse-ld=mold", "mold"};
        if (find_exe("ld.lld")) return {" -fuse-ld=lld", "lld"};
        if (find_exe("ld.gold")) return {" -fuse-ld=gold", "gold"};
        return {"", "ld"};
    }();
    return cached;
}

uint64_t hash_runtime_headers(const std::string& rt_dir) {
    std::vector<fs::path> hdrs;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(rt_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string p = e.path().string();
        if (ends_with(p, ".h") || ends_with(p, ".def") || ends_with(p, ".hpp")) {
            hdrs.push_back(e.path());
        }
    }
    std::sort(hdrs.begin(), hdrs.end());
    uint64_t h = 14695981039346656037ULL;
    for (const auto& f : hdrs) {
        std::string content;
        read_file_string(f.string(), content);
        h = fnv1a_64(f.filename().string(), h);
        h = fnv1a_64(content, h);
    }
    return h;
}

// Compile & cache src/native/runtime/*.cpp -> libmcj_rt_<target>_O<opt>_gc<gc>_<hash>.a
bool ensure_runtime_static_lib(const std::string& rt_dir,
                               const std::string& cxx,
                               const std::string& ar_tool,
                               const std::string& rt_def_flags,
                               uint64_t rt_hdr_hash,
                               const AotOptions& opts,
                               std::string& lib_path_out,
                               std::string& err_out,
                               bool* was_cached_out = nullptr) {
    std::vector<fs::path> rt_cpps;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(rt_dir, ec)) {
        if (!e.is_regular_file()) continue;
        std::string p = e.path().string();
        if (ends_with(p, ".cpp") && !ends_with(p, "_test.cpp")) {
            rt_cpps.push_back(e.path());
        }
    }
    std::sort(rt_cpps.begin(), rt_cpps.end());

    // Hash all runtime sources + compiler/target/gc/openssl flags for deterministic cache key
    uint64_t h = fnv1a_64(opts.target + "|" + cxx + "|O" + std::to_string(opts.opt_level) +
                          "|gc=" + opts.gc_mode + "|" + rt_def_flags +
                          (opts.shared_lib ? "|pic|" : "|nopic|") + hex64(rt_hdr_hash));
    for (const auto& f : rt_cpps) {
        std::string content;
        read_file_string(f.string(), content);
        h = fnv1a_64(f.filename().string(), h);
        h = fnv1a_64(content, h);
    }

    fs::path cache_dir = fs::path(get_cache_dir()) / "aot-rt";
    fs::create_directories(cache_dir, ec);
    fs::path lib_p = cache_dir / ("libmcj_rt_" + opts.target + "_O" + std::to_string(opts.opt_level) +
                                  "_gc" + opts.gc_mode + "_" + hex64(h) + ".a");
    if (fs::is_regular_file(lib_p, ec) && fs::file_size(lib_p, ec) > 0) {
        lib_path_out = lib_p.string();
        if (was_cached_out) *was_cached_out = true;
        return true;
    }
    if (was_cached_out) *was_cached_out = false;

    fs::path obj_dir = cache_dir / ("obj_" + hex64(h) + "_" + std::to_string(::getpid()));
    fs::create_directories(obj_dir, ec);

    std::string extra_c = (opts.target == "android-arm64")
        ? (opts.shared_lib ? " -fPIC" : " -fPIE")
        : (opts.shared_lib ? " -fPIC" : " -march=native");

    // Sort runtime .cpp files largest-first (LPT) so heavy mcj_rt_util.cpp starts immediately
    std::vector<size_t> order(rt_cpps.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        std::error_code ec1, ec2;
        return fs::file_size(rt_cpps[a], ec1) > fs::file_size(rt_cpps[b], ec2);
    });

    std::vector<std::string> objs(rt_cpps.size());
    std::atomic<bool> failed{false};
    std::mutex err_mtx;
    std::string first_err;

    parallel_for(rt_cpps.size(), [&](size_t k) {
        if (failed.load(std::memory_order_relaxed)) return;
        size_t i = order[k];
        std::string obj = (obj_dir / (rt_cpps[i].stem().string() + ".o")).string();
        objs[i] = obj;
        std::string cmd = "\"" + cxx + "\" -std=c++20 -O" + std::to_string(opts.opt_level) +
                          rt_def_flags + extra_c + " -I\"" + rt_dir + "\" -c \"" + rt_cpps[i].string() + "\" -o \"" + obj + "\"";
        std::string log;
        if (!run_shell_cmd(cmd, log)) {
            failed.store(true, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(err_mtx);
            if (first_err.empty()) first_err = "Failed compiling runtime " + rt_cpps[i].filename().string() + ":\n" + log;
        }
    }, opts.jobs > 0 ? size_t(opts.jobs) : 0);

    if (failed.load()) {
        fs::remove_all(obj_dir, ec);
        err_out = first_err;
        return false;
    }

    fs::path tmp_lib = lib_p.string() + ".tmp." + std::to_string(::getpid());
    std::ostringstream ar_cmd;
    ar_cmd << "\"" << ar_tool << "\" rcs \"" << tmp_lib.string() << "\"";
    for (const auto& o : objs) ar_cmd << " \"" << o << "\"";
    std::string ar_log;
    if (!run_shell_cmd(ar_cmd.str(), ar_log)) {
        fs::remove_all(obj_dir, ec);
        err_out = "Failed archiving libmcj_rt.a:\n" + ar_log;
        return false;
    }
    fs::rename(tmp_lib, lib_p, ec);
    fs::remove_all(obj_dir, ec);
    lib_path_out = lib_p.string();
    return true;
}

// Build & cache precompiled header for mcj_rt.h so generated TUs skip re-parsing runtime/STL headers.
std::string ensure_runtime_pch(const std::string& rt_dir,
                               const std::string& cxx,
                               const std::string& rt_def_flags,
                               const std::string& cc_extra,
                               const std::string& warn_flags,
                               uint64_t rt_hdr_hash,
                               const AotOptions& opts,
                               bool build_if_missing = true) {
    bool is_clang = cxx.find("clang") != std::string::npos;
    uint64_t h = fnv1a_64("pch|" + cxx + "|" + opts.target + "|O" + std::to_string(opts.opt_level) +
                          "|gc=" + opts.gc_mode + "|" + rt_def_flags + "|" + cc_extra + "|" + warn_flags +
                          "|" + hex64(rt_hdr_hash));

    std::error_code ec;
    fs::path cache_dir = fs::path(get_cache_dir()) / "aot-pch";
    fs::create_directories(cache_dir, ec);

    std::string base = "mcj_rt_" + opts.target + "_O" + std::to_string(opts.opt_level) +
                       "_gc" + opts.gc_mode + "_" + hex64(h);
    fs::path pch_h = cache_dir / (base + ".h");
    fs::path pch_bin = cache_dir / (base + (is_clang ? ".h.pch" : ".h.gch"));

    // Fast path: cached PCH already exists
    if (fs::is_regular_file(pch_h, ec) && fs::is_regular_file(pch_bin, ec) && fs::file_size(pch_bin, ec) > 0) {
        return is_clang ? (" -include-pch \"" + pch_bin.string() + "\"")
                        : (" -include \"" + pch_h.string() + "\"");
    }
    if (!build_if_missing) return "";

    // Create wrapper header once using link() so an existing pch_h's mtime is NEVER bumped
    if (!fs::is_regular_file(pch_h, ec)) {
        fs::path tmp_h = cache_dir / (base + ".h.tmp." + std::to_string(::getpid()));
        const char* hdr_body = "#include \"mcj_rt.h\"\n";
        if (write_file_bytes(tmp_h.string(), reinterpret_cast<const uint8_t*>(hdr_body), std::strlen(hdr_body))) {
            if (::link(tmp_h.c_str(), pch_h.c_str()) != 0) {
                // Another process created pch_h first; that's fine
            }
            fs::remove(tmp_h, ec);
        }
    }
    if (!fs::is_regular_file(pch_h, ec)) return "";

    fs::path tmp_bin = cache_dir / (base + ".tmp." + std::to_string(::getpid()) + (is_clang ? ".pch" : ".gch"));
    std::string cmd = "\"" + cxx + "\" -std=c++20 -O" + std::to_string(opts.opt_level) +
                      rt_def_flags + cc_extra + " -I\"" + rt_dir + "\"" + warn_flags +
                      " -x c++-header \"" + pch_h.string() + "\" -o \"" + tmp_bin.string() + "\"";
    std::string log;
    if (!run_shell_cmd(cmd, log)) {
        fs::remove(tmp_bin, ec);
        return ""; // gracefully fall back to non-PCH if host compiler rejects PCH
    }
    fs::rename(tmp_bin, pch_bin, ec);
    if (ec) {
        fs::remove(tmp_bin, ec);
        if (!fs::is_regular_file(pch_bin, ec)) return "";
    }
    return is_clang ? (" -include-pch \"" + pch_bin.string() + "\"")
                    : (" -include \"" + pch_h.string() + "\"");
}

struct GeneratedTu {
    std::string name;
    std::string content;
    std::string obj_path;
    std::string tmp_obj_path; // non-empty only if cache rename failed or --no-obj-cache
    bool cache_hit = false;
    double cc_ms = 0.0;
};

struct ClassMethodSlice {
    const ParsedClass* cls = nullptr;
    bool emit_meta_and_hooks = false;
    std::vector<size_t> method_indices;
};

} // namespace

bool compile_program_to_native(
    const AotProgram& program,
    const AotOptions& opts,
    std::string& err_out) {
    Timer t_total;
    if (program.classes.empty()) {
        err_out = "no classes provided for AOT compilation";
        return false;
    }

    int gc_mode_val = 1;
    if (opts.gc_mode.empty() || opts.gc_mode == "stw") {
        gc_mode_val = 1;
    } else if (opts.gc_mode == "none") {
        gc_mode_val = 0;
    } else {
        err_out = "invalid --gc mode '" + opts.gc_mode + "' (expected 'stw' or 'none')";
        return false;
    }
    std::string gc_flag = " -DMCJ_GC_MODE=" + std::to_string(gc_mode_val);

    // Pass 1: Context, Indy discovery, and Dispatch table construction
    Timer t_gen;
    AotContext ctx(program);
    aot_discover_indy_sites(ctx);
    ctx.build_dispatch_tables();
    std::string main_cls = ctx.resolve_main_class(opts.main_class);

    // Check if full precompiled runtime exists under src/native/runtime/
    std::string rt_dir = locate_runtime_dir();
    bool use_precompiled_rt = !rt_dir.empty();

    // Single-file --emit-cpp mode
    if (opts.emit_cpp_only) {
        std::ostringstream out;
        if (use_precompiled_rt) {
            out << "#include \"mcj_rt.h\"\n\n";
        } else {
            out << MCJ_FALLBACK_RT_HEADER << "\n";
        }
        ctx.emit_common_header(out, /*include_rt_header=*/false, /*emit_pragma_once=*/false);
        out << "\n";
        ctx.emit_dispatch_unit(out);
        for (const auto* c : ctx.topo_order()) {
            for (const auto& m : c->methods) {
                if (ctx.is_method_compiled(*c, m)) aot_emit_method_body(out, ctx, *c, m);
            }
            ctx.emit_class_clinit_and_hooks(out, *c);
        }
        ctx.emit_meta_unit(out, main_cls, !opts.shared_lib, opts.embed_resources, /*emit_per_class_meta=*/true);
        std::string cpp_src = out.str();
        if (!write_file_bytes(opts.output_path, reinterpret_cast<const uint8_t*>(cpp_src.data()), cpp_src.size())) {
            err_out = "failed to write C++ output: " + opts.output_path;
            return false;
        }
        return true;
    }

    // Choose compiler, archiver, OpenSSL, & fast linker
    std::string cxx, ar_tool, cc_extra, ld_extra, ld_name;
    bool has_openssl = false;
    if (opts.target == "android-arm64") {
        std::string sdk = detect_android_sdk();
        cxx = find_ndk_arm64_tool(sdk, "clang++", true);
        ar_tool = find_ndk_arm64_tool(sdk, "llvm-ar", false);
        if (ar_tool.empty()) ar_tool = "ar";
        if (cxx.empty()) {
            err_out = "Android NDK aarch64-linux-android*-clang++ not found under " + sdk + "/ndk";
            return false;
        }
        cc_extra = opts.shared_lib ? " -fPIC" : " -fPIE";
        ld_extra = (opts.shared_lib ? " -shared -fPIC" : " -fPIE -pie") + std::string(use_precompiled_rt ? " -lz" : "");
        ld_name = "lld";
    } else {
        cxx = "g++";
        ar_tool = "ar";
        cc_extra = opts.shared_lib ? " -fPIC" : " -march=native";
        std::error_code ossl_ec;
        has_openssl = use_precompiled_rt && fs::is_regular_file("/usr/include/openssl/evp.h", ossl_ec);
        auto [ld_flag, lname] = detect_fast_linker_host();
        ld_name = lname;
        ld_extra = (opts.shared_lib ? " -shared -fPIC" : " -march=native") +
                   ld_flag + std::string(" -pthread") +
                   std::string(use_precompiled_rt ? " -lz" : "") +
                   std::string(has_openssl ? " -lcrypto" : "");
    }
    std::string rt_def_flags = gc_flag + (has_openssl ? " -DMCJ_HAS_OPENSSL=1" : " -DMCJ_HAS_OPENSSL=0");

    const std::string warn_flags = " -DMCJ_RT_NO_CMATH -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter";
    size_t hw_threads = std::thread::hardware_concurrency();
    if (hw_threads == 0) hw_threads = 4;
    size_t eff_jobs = opts.jobs > 0 ? size_t(opts.jobs) : hw_threads;

    // Decide single-TU vs LOC-budgeted multi-TU sharding
    size_t nclasses = ctx.topo_order().size();
    size_t max_per_tu = opts.max_classes_per_tu > 0 ? size_t(opts.max_classes_per_tu) : 24;
    size_t loc_budget = opts.max_loc_per_tu > 0 ? size_t(opts.max_loc_per_tu) : 0;

    auto est_method_loc = [](const ParsedMethod& m) -> size_t {
        return 16 + m.code.bytecode.size();
    };
    auto est_meta_loc = [](const ParsedClass& c) -> size_t {
        return 28 + 5 * c.methods.size() + 3 * c.fields.size();
    };

    size_t total_cls_loc = 0;
    for (const auto* c : ctx.topo_order()) {
        total_cls_loc += est_meta_loc(*c);
        for (const auto& m : c->methods) {
            if (ctx.is_method_compiled(*c, m)) total_cls_loc += est_method_loc(m);
        }
    }
    size_t est_vdisp_loc = ctx.vdisp_count() * 14 + ctx.indy_lambdas().size() * 30;
    size_t total_est_loc = total_cls_loc + est_vdisp_loc;
    bool multi_tu = (nclasses > max_per_tu) ||
                    (loc_budget > 0 && total_est_loc > loc_budget &&
                     (nclasses > 1 || total_cls_loc > loc_budget));
    // Cap TU count on huge JARs (e.g. d8.jar) to ~4*jobs so process-spawn/PCH-mmap overhead stays tiny
    size_t eff_loc_budget = loc_budget;
    if (eff_loc_budget > 0) {
        size_t max_tus = std::max<size_t>(eff_jobs * 4, 128);
        if (total_est_loc / eff_loc_budget > max_tus) {
            eff_loc_budget = (total_est_loc + max_tus - 1) / max_tus;
        }
    }

    std::string common_h_str;
    std::vector<GeneratedTu> tus;

    if (!multi_tu) {
        std::ostringstream out;
        ctx.emit_common_header(out, /*include_rt_header=*/true, /*emit_pragma_once=*/false);
        out << "\n";
        ctx.emit_dispatch_unit(out);
        for (const auto* c : ctx.topo_order()) {
            for (const auto& m : c->methods) {
                if (ctx.is_method_compiled(*c, m)) aot_emit_method_body(out, ctx, *c, m);
            }
            ctx.emit_class_clinit_and_hooks(out, *c);
        }
        ctx.emit_meta_unit(out, main_cls, !opts.shared_lib, opts.embed_resources, /*emit_per_class_meta=*/true);
        GeneratedTu tu;
        tu.name = "aot_all.cpp";
        tu.content = out.str();
        tus.push_back(std::move(tu));
    } else {
        // Emit shared header once
        {
            std::ostringstream hdr;
            ctx.emit_common_header(hdr, /*include_rt_header=*/true, /*emit_pragma_once=*/true);
            common_h_str = hdr.str();
        }

        // Plan class/method units respecting loc_budget (even sharding giant single classes across TUs!)
        std::vector<std::vector<ClassMethodSlice>> unit_specs;
        std::vector<ClassMethodSlice> cur_unit;
        size_t cur_loc = 0;
        size_t cur_cls_cnt = 0;

        auto flush_unit = [&]() {
            if (!cur_unit.empty()) {
                unit_specs.push_back(std::move(cur_unit));
                cur_unit.clear();
                cur_loc = 0;
                cur_cls_cnt = 0;
            }
        };

        for (const auto* c : ctx.topo_order()) {
            size_t mloc = est_meta_loc(*c);
            if (!cur_unit.empty() &&
                ((eff_loc_budget > 0 && cur_loc + mloc > eff_loc_budget) ||
                 (eff_loc_budget == 0 && cur_cls_cnt >= max_per_tu))) {
                flush_unit();
            }
            cur_unit.push_back({c, /*emit_meta_and_hooks=*/true, {}});
            cur_loc += mloc;
            ++cur_cls_cnt;

            for (size_t mi = 0; mi < c->methods.size(); ++mi) {
                const auto& m = c->methods[mi];
                if (!ctx.is_method_compiled(*c, m)) continue;
                size_t ml = est_method_loc(m);
                if (eff_loc_budget > 0 && cur_loc > 0 && cur_loc + ml > eff_loc_budget) {
                    // Spill remaining methods of giant class into the next TU
                    flush_unit();
                    cur_unit.push_back({c, /*emit_meta_and_hooks=*/false, {}});
                    cur_cls_cnt = 1;
                }
                cur_unit.back().method_indices.push_back(mi);
                cur_loc += ml;
            }
        }
        flush_unit();

        // Plan sharded dispatch TUs (preamble + vdisp chunks)
        struct DispatchRange { bool preamble; size_t begin; size_t end; };
        std::vector<DispatchRange> disp_ranges;
        size_t total_vd = ctx.vdisp_count();
        size_t vd_per_tu = eff_loc_budget > 0 ? std::max<size_t>(64, eff_loc_budget / 14) : std::max<size_t>(total_vd, 1);
        size_t preamble_est = ctx.indy_lambdas().size() * 30;
        if (total_vd == 0) {
            disp_ranges.push_back({true, 0, 0});
        } else if (eff_loc_budget > 0 && preamble_est >= eff_loc_budget / 2) {
            disp_ranges.push_back({true, 0, 0});
            for (size_t b = 0; b < total_vd; b += vd_per_tu) {
                disp_ranges.push_back({false, b, std::min(b + vd_per_tu, total_vd)});
            }
        } else {
            size_t first_end = std::min(vd_per_tu, total_vd);
            disp_ranges.push_back({true, 0, first_end});
            for (size_t b = first_end; b < total_vd; b += vd_per_tu) {
                disp_ranges.push_back({false, b, std::min(b + vd_per_tu, total_vd)});
            }
        }

        size_t n_disp = disp_ranges.size();
        size_t n_units = unit_specs.size();
        tus.resize(1 + n_disp + n_units);

        // Emit all TUs in parallel (meta + dispatch shards + class/method units)
        parallel_for(tus.size(), [&](size_t idx) {
            std::ostringstream out;
            out << "#include \"aot_common.h\"\n\n";
            if (idx == 0) {
                tus[idx].name = "aot_meta.cpp";
                ctx.emit_meta_unit(out, main_cls, !opts.shared_lib, opts.embed_resources, /*emit_per_class_meta=*/false);
            } else if (idx <= n_disp) {
                size_t di = idx - 1;
                tus[idx].name = (n_disp == 1) ? "aot_dispatch.cpp" : ("aot_dispatch_" + std::to_string(di) + ".cpp");
                if (disp_ranges[di].preamble) ctx.emit_dispatch_preamble(out);
                if (disp_ranges[di].begin < disp_ranges[di].end) {
                    ctx.emit_vdisp_range(out, disp_ranges[di].begin, disp_ranges[di].end);
                }
            } else {
                size_t ui = idx - 1 - n_disp;
                tus[idx].name = "aot_unit_" + std::to_string(ui) + ".cpp";
                for (const auto& sl : unit_specs[ui]) {
                    for (size_t mi : sl.method_indices) {
                        aot_emit_method_body(out, ctx, *sl.cls, sl.cls->methods[mi]);
                    }
                    if (sl.emit_meta_and_hooks) {
                        ctx.emit_class_clinit_and_hooks(out, *sl.cls);
                        ctx.emit_class_metadata(out, *sl.cls);
                    }
                }
            }
            tus[idx].content = out.str();
        }, eff_jobs);
    }
    double ms_gen = t_gen.elapsed_ms();

    // Ensure cached libmcj_rt.a and PCH if src/native/runtime/ is available
    std::string rt_lib_path;
    std::string pch_flag;
    uint64_t rt_hdr_hash = 0;
    double ms_rt = 0.0;
    double ms_pch = 0.0;
    if (use_precompiled_rt) {
        rt_hdr_hash = hash_runtime_headers(rt_dir);
    }

    // Check per-TU .o disk cache (128-bit FNV-1a key) before deciding whether to build PCH or write work_dir
    std::error_code ec;
    fs::path obj_cache_root = fs::path(get_cache_dir()) / "aot-obj" /
        (opts.target + "_O" + std::to_string(opts.opt_level) + "_gc" + opts.gc_mode);
    uint64_t common_h1 = fnv1a_64(common_h_str, 14695981039346656037ULL);
    uint64_t common_h2 = fnv1a_64(common_h_str, 0x9e3779b97f4a7c15ULL);
    std::string key_prefix = cxx + "|" + opts.target + "|O" + std::to_string(opts.opt_level) +
                             "|gc=" + opts.gc_mode + "|" + rt_def_flags +
                             (opts.shared_lib ? "|pic|" : "|nopic|") +
                             cc_extra + "|" + hex64(rt_hdr_hash) + "|" + hex64(common_h1) + hex64(common_h2) + "|";

    std::vector<size_t> misses;
    size_t cache_hits = 0;
    if (!opts.no_obj_cache) {
        for (size_t i = 0; i < tus.size(); ++i) {
            uint64_t h1 = fnv1a_64(tus[i].content, fnv1a_64(key_prefix, 14695981039346656037ULL));
            uint64_t h2 = fnv1a_64(tus[i].content, fnv1a_64(key_prefix, 0x9e3779b97f4a7c15ULL));
            std::string key = hex64(h1) + hex64(h2);
            fs::path shard_dir = obj_cache_root / key.substr(0, 2);
            fs::path cached_o = shard_dir / (key + ".o");
            tus[i].obj_path = cached_o.string();
            if (fs::is_regular_file(cached_o, ec) && fs::file_size(cached_o, ec) > 0) {
                tus[i].cache_hit = true;
                ++cache_hits;
            } else {
                misses.push_back(i);
            }
        }
    } else {
        misses.resize(tus.size());
        std::iota(misses.begin(), misses.end(), 0);
    }

    // Build/load libmcj_rt.a and PCH (overlap cold PCH build with cold libmcj_rt.a when eff_jobs >= 2!)
    // Use per-build aot_common.h PCH only for huge multi-MB headers (e.g. d8.jar's 12 MB header);
    // for small/medium builds (<2 MB header), the cached mcj_rt.h PCH is already warm (0 ms build).
    bool use_common_pch = multi_tu && misses.size() >= 32 && common_h_str.size() >= 2 * 1024 * 1024;
    if (use_precompiled_rt) {
        bool want_rt_pch_build = !use_common_pch && !misses.empty() && (!opts.no_obj_cache || misses.size() >= 3);
        bool run_pch_parallel = !use_common_pch && !misses.empty() && eff_jobs >= 2 && want_rt_pch_build;
        std::thread pch_thr;
        if (run_pch_parallel) {
            pch_thr = std::thread([&]() {
                Timer t_p;
                pch_flag = ensure_runtime_pch(rt_dir, cxx, rt_def_flags, cc_extra, warn_flags,
                                              rt_hdr_hash, opts, /*build_if_missing=*/true);
                ms_pch = t_p.elapsed_ms();
            });
        }
        Timer t_rt;
        bool rt_ok = ensure_runtime_static_lib(rt_dir, cxx, ar_tool, rt_def_flags, rt_hdr_hash, opts, rt_lib_path, err_out);
        ms_rt = t_rt.elapsed_ms();
        if (pch_thr.joinable()) pch_thr.join();
        if (!rt_ok) return false;
        if (!use_common_pch && !run_pch_parallel && !misses.empty()) {
            Timer t_p;
            pch_flag = ensure_runtime_pch(rt_dir, cxx, rt_def_flags, cc_extra, warn_flags,
                                          rt_hdr_hash, opts, /*build_if_missing=*/want_rt_pch_build);
            ms_pch = t_p.elapsed_ms();
        }
    }

    // Materialize work_dir only when needed (cache misses or --keep-cpp)
    fs::path work_dir;
    bool created_work_dir = false;
    std::string inc_flag;
    if (!misses.empty() || opts.keep_cpp) {
        uint64_t build_hash = fnv1a_64(opts.output_path + "|" + main_cls + "|" + std::to_string(program.classes.size()) +
                                       "|" + std::to_string(::getpid()));
        work_dir = opts.keep_cpp
            ? fs::path(opts.output_path + ".mcj_cpp")
            : (fs::path(get_cache_dir()) / ("aot-build-" + hex64(build_hash)));
        fs::create_directories(work_dir, ec);
        created_work_dir = true;

        if (use_precompiled_rt) {
            inc_flag = " -I\"" + rt_dir + "\" -I\"" + work_dir.string() + "\"";
        } else {
            std::string fb_rt = (work_dir / "mcj_rt.h").string();
            if (!write_file_bytes(fb_rt, reinterpret_cast<const uint8_t*>(MCJ_FALLBACK_RT_HEADER),
                                  std::strlen(MCJ_FALLBACK_RT_HEADER))) {
                err_out = "failed to write fallback mcj_rt.h";
                return false;
            }
            inc_flag = " -I\"" + work_dir.string() + "\"";
        }

        if (multi_tu) {
            fs::path common_h_p = work_dir / "aot_common.h";
            if (!write_file_bytes(common_h_p.string(),
                                  reinterpret_cast<const uint8_t*>(common_h_str.data()), common_h_str.size())) {
                err_out = "failed to write aot_common.h";
                return false;
            }
            // For large multi-TU builds (e.g. apksigner, d8), precompile aot_common.h (incl. mcj_rt.h)
            // ONCE so every worker TU skips reparsing multi-MB headers!
            if (use_common_pch) {
                Timer t_cpch;
                bool is_clang = cxx.find("clang") != std::string::npos;
                fs::path common_pch_p = work_dir / (is_clang ? "aot_common.h.pch" : "aot_common.h.gch");
                std::string pcmd = "\"" + cxx + "\" -std=c++20 -O" + std::to_string(opts.opt_level) +
                                   rt_def_flags + cc_extra + inc_flag + warn_flags +
                                   " -x c++-header \"" + common_h_p.string() + "\" -o \"" + common_pch_p.string() + "\"";
                std::string plog;
                if (run_shell_cmd(pcmd, plog) && fs::is_regular_file(common_pch_p, ec)) {
                    pch_flag = is_clang ? (" -include-pch \"" + common_pch_p.string() + "\"")
                                        : (" -include \"" + common_h_p.string() + "\"");
                } else if (use_precompiled_rt) {
                    pch_flag = ensure_runtime_pch(rt_dir, cxx, rt_def_flags, cc_extra, warn_flags,
                                                  rt_hdr_hash, opts, /*build_if_missing=*/false);
                }
                ms_pch = t_cpch.elapsed_ms();
            }
        }
        // Write .cpp files for misses (and all TUs if --keep-cpp)
        for (size_t i = 0; i < tus.size(); ++i) {
            if (opts.keep_cpp || !tus[i].cache_hit) {
                std::string p = (work_dir / tus[i].name).string();
                if (!write_file_bytes(p, reinterpret_cast<const uint8_t*>(tus[i].content.data()),
                                      tus[i].content.size())) {
                    err_out = "failed to write " + p;
                    return false;
                }
            }
        }
    }

    // Parallel compile all cache-miss TUs -> .o (sorted largest-first for optimal LPT scheduling!)
    Timer t_cc;
    double straggler_ms = 0.0;
    std::string straggler_name;
    if (!misses.empty()) {
        std::sort(misses.begin(), misses.end(), [&](size_t a, size_t b) {
            return tus[a].content.size() > tus[b].content.size();
        });

        std::atomic<bool> failed{false};
        std::mutex err_mtx;
        std::string first_err;
        pid_t pid = ::getpid();

        parallel_for(misses.size(), [&](size_t k) {
            if (failed.load(std::memory_order_relaxed)) return;
            size_t i = misses[k];
            Timer t_one;
            std::string cpp_path = (work_dir / tus[i].name).string();
            std::string out_obj;
            if (opts.no_obj_cache) {
                out_obj = (work_dir / (tus[i].name + ".o")).string();
                tus[i].obj_path = out_obj;
            } else {
                fs::path cached_p(tus[i].obj_path);
                std::error_code dir_ec;
                fs::create_directories(cached_p.parent_path(), dir_ec);
                out_obj = cached_p.string() + ".tmp." + std::to_string(pid) + "_" + std::to_string(i);
                tus[i].tmp_obj_path = out_obj;
            }

            std::string cmd = "\"" + cxx + "\" -std=c++20 -O" + std::to_string(opts.opt_level) +
                              rt_def_flags + cc_extra + inc_flag + pch_flag + warn_flags +
                              " -c \"" + cpp_path + "\" -o \"" + out_obj + "\"";
            std::string log;
            if (!run_shell_cmd(cmd, log)) {
                std::error_code rm_ec;
                if (!tus[i].tmp_obj_path.empty()) fs::remove(tus[i].tmp_obj_path, rm_ec);
                failed.store(true, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(err_mtx);
                if (first_err.empty()) first_err = "Native TU compilation failed (" + tus[i].name + "):\n" + log;
                return;
            }
            if (!opts.no_obj_cache) {
                std::error_code ren_ec;
                fs::rename(out_obj, tus[i].obj_path, ren_ec);
                if (!ren_ec) {
                    tus[i].tmp_obj_path.clear();
                } else {
                    // Rename failed (e.g. EXDEV); link directly from tmp_obj_path and clean up afterward
                    tus[i].obj_path = out_obj;
                }
            }
            tus[i].cc_ms = t_one.elapsed_ms();
        }, eff_jobs);

        if (failed.load()) {
            for (const auto& tu : tus) {
                if (!tu.tmp_obj_path.empty()) fs::remove(tu.tmp_obj_path, ec);
            }
            if (created_work_dir && !opts.keep_cpp) fs::remove_all(work_dir, ec);
            err_out = first_err;
            return false;
        }
        for (size_t i : misses) {
            if (tus[i].cc_ms > straggler_ms) {
                straggler_ms = tus[i].cc_ms;
                straggler_name = tus[i].name;
            }
        }
    }
    double ms_cc = t_cc.elapsed_ms();

    // Link all .o files + libmcj_rt.a once using fast linker
    fs::path out_p(opts.output_path);
    if (out_p.has_parent_path()) {
        fs::create_directories(out_p.parent_path(), ec);
    }

    Timer t_link;
    std::ostringstream ld_cmd;
    ld_cmd << "\"" << cxx << "\"";
    for (const auto& tu : tus) ld_cmd << " \"" << tu.obj_path << "\"";
    if (use_precompiled_rt) ld_cmd << " \"" << rt_lib_path << "\"";
    ld_cmd << ld_extra << " -o \"" << opts.output_path << "\"";
    std::string ld_out;
    bool ok = run_shell_cmd(ld_cmd.str(), ld_out);
    double ms_link = t_link.elapsed_ms();

    for (const auto& tu : tus) {
        if (!tu.tmp_obj_path.empty()) fs::remove(tu.tmp_obj_path, ec);
    }
    if (created_work_dir && !opts.keep_cpp) fs::remove_all(work_dir, ec);
    if (!ok) {
        err_out = "Native backend linking failed:\n" + ld_out;
        return false;
    }

    if (opts.stats) {
        std::cerr << "[mcj aot] " << nclasses << " class(es)"
                  << " [" << tus.size() << " TU" << (tus.size() == 1 ? "" : "s")
                  << ", cache=" << cache_hits << "/" << tus.size()
                  << ", jobs=" << eff_jobs << "]"
                  << " -> " << opts.output_path << " (" << opts.target
                  << (opts.shared_lib ? " .so" : " elf") << ", gc=" << opts.gc_mode << ")"
                  << " in " << t_total.elapsed_ms() << " ms"
                  << " (ir-gen=" << ms_gen << "ms, rt-lib=" << ms_rt << "ms, pch=" << ms_pch << "ms"
                  << ", tu-cc=" << ms_cc << "ms";
        if (!straggler_name.empty()) {
            std::cerr << " [straggler=" << straggler_name << ":" << straggler_ms << "ms]";
        }
        std::cerr << ", link=" << ms_link << "ms [" << ld_name << "])\n";
    }
    return true;
}

bool compile_classes_to_native(
    const std::vector<std::vector<uint8_t>>& class_buffers,
    const AotOptions& opts,
    std::string& err_out) {
    AotProgram prog;
    prog.classes.reserve(class_buffers.size());
    for (const auto& buf : class_buffers) {
        ParsedClass pc;
        if (!parse_class_full(buf.data(), buf.size(), pc)) {
            err_out = "failed to parse .class buffer for AOT compilation";
            return false;
        }
        prog.classes.push_back(std::move(pc));
    }
    prog.main_class = opts.main_class;
    return compile_program_to_native(prog, opts, err_out);
}

} // namespace mcj
