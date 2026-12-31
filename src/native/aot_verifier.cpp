#include "native/aot_verifier.h"

#include "classpath/class_reader.h"
#include "classpath/classpath.h"
#include "common/util.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mcj {
namespace {

// ===========================================================================
// Transparent string_view hashing/equality (zero-alloc lookups)
// ===========================================================================
struct SvHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return static_cast<size_t>(fnv1a_64(sv));
    }
};

struct SvEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

// ===========================================================================
// Big-endian bytecode / StackMapTable readers
// ===========================================================================
inline uint16_t rd_u2(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}
inline int16_t rd_s2(const uint8_t* p) noexcept {
    return static_cast<int16_t>(rd_u2(p));
}
inline uint32_t rd_u4(const uint8_t* p) noexcept {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8)  | uint32_t(p[3]);
}
inline int32_t rd_s4(const uint8_t* p) noexcept {
    return static_cast<int32_t>(rd_u4(p));
}

// ===========================================================================
// Verification types (JVMS §4.10.1.2 two-word slot representation)
// ===========================================================================
enum class VTag : uint8_t {
    Top               = 0, // ITEM_Top (and high word of Long/Double)
    Int               = 1, // ITEM_Integer (Z, B, C, S, I)
    Float             = 2, // ITEM_Float
    Double            = 3, // ITEM_Double (low word; followed by Top)
    Long              = 4, // ITEM_Long   (low word; followed by Top)
    Null              = 5, // ITEM_Null
    UninitializedThis = 6, // ITEM_UninitializedThis
    Object            = 7, // ITEM_Object (payload = TypeId)
    Uninitialized     = 8, // ITEM_Uninitialized (payload = new instruction pc)
    ReturnAddress     = 9, // v<=50 jsr/ret only (payload = subroutine entry pc)
};

constexpr uint32_t TID_OBJECT        = 0;
constexpr uint32_t TID_STRING        = 1;
constexpr uint32_t TID_CLASS         = 2;
constexpr uint32_t TID_THROWABLE     = 3;
constexpr uint32_t TID_CLONEABLE     = 4;
constexpr uint32_t TID_SERIALIZABLE  = 5;
constexpr uint32_t TID_METHOD_TYPE   = 6;
constexpr uint32_t TID_METHOD_HANDLE = 7;
constexpr uint32_t TID_INVALID       = std::numeric_limits<uint32_t>::max();

struct VType {
    VTag tag = VTag::Top;
    uint32_t payload = 0;

    constexpr bool operator==(const VType& o) const noexcept = default;
    constexpr bool operator!=(const VType& o) const noexcept = default;

    static constexpr VType top() noexcept { return {VTag::Top, 0}; }
    static constexpr VType v_int() noexcept { return {VTag::Int, 0}; }
    static constexpr VType v_float() noexcept { return {VTag::Float, 0}; }
    static constexpr VType v_double() noexcept { return {VTag::Double, 0}; }
    static constexpr VType v_long() noexcept { return {VTag::Long, 0}; }
    static constexpr VType v_null() noexcept { return {VTag::Null, 0}; }
    static constexpr VType uninit_this() noexcept { return {VTag::UninitializedThis, 0}; }
    static constexpr VType obj(uint32_t tid) noexcept { return {VTag::Object, tid}; }
    static constexpr VType uninit(uint32_t pc) noexcept { return {VTag::Uninitialized, pc}; }
    static constexpr VType ret_addr(uint32_t sub_pc) noexcept { return {VTag::ReturnAddress, sub_pc}; }
};

inline constexpr bool is_cat2(VType t) noexcept {
    return t.tag == VTag::Long || t.tag == VTag::Double;
}

inline constexpr bool is_cat1(VType t) noexcept {
    return t.tag != VTag::Top && t.tag != VTag::Long && t.tag != VTag::Double;
}

inline constexpr bool is_cat2_pair(VType lo, VType hi) noexcept {
    return is_cat2(lo) && hi.tag == VTag::Top;
}

inline constexpr bool is_ref(VType t) noexcept {
    return t.tag == VTag::Null || t.tag == VTag::Object ||
           t.tag == VTag::Uninitialized || t.tag == VTag::UninitializedThis;
}

inline constexpr bool is_init_ref(VType t) noexcept {
    return t.tag == VTag::Null || t.tag == VTag::Object;
}

// ===========================================================================
// Builtin type hierarchy (loaded once from mcj_rt_builtins.def)
// ===========================================================================
struct BuiltinHierarchy {
    struct Entry {
        std::string_view super_name;
        bool has_alloc = false; // non-empty alloc_fn => concrete class (never an interface)
    };
    std::unordered_map<std::string_view, Entry, SvHash, SvEq> classes;
    std::unordered_set<std::string_view, SvHash, SvEq> known_ifaces;

    BuiltinHierarchy() {
        classes.reserve(512);
        known_ifaces.reserve(256);
#if __has_include("native/runtime/mcj_rt_builtins.def")
        #define MCJ_BUILTIN_CLASS(iname, cstruct, cisym, sup, allocfn) \
            classes.emplace(std::string_view(iname), Entry{std::string_view(sup), std::string_view(allocfn).size() > 0});
        #define MCJ_BUILTIN_IFACE(iname, iface) \
            known_ifaces.emplace(std::string_view(iface));
        #define MCJ_BUILTIN_METHOD(owner, name, desc, cppfn, flags)
        #define MCJ_BUILTIN_SFIELD(owner, name, desc, expr)
        #define MCJ_BUILTIN_FIELD(owner, name, desc, getter, setter)
        #include "native/runtime/mcj_rt_builtins.def"
        #undef MCJ_BUILTIN_CLASS
        #undef MCJ_BUILTIN_IFACE
        #undef MCJ_BUILTIN_METHOD
        #undef MCJ_BUILTIN_SFIELD
        #undef MCJ_BUILTIN_FIELD
#endif
        // Common JDK interfaces (in case an interface is not referenced in MCJ_BUILTIN_IFACE)
        static constexpr std::string_view kCommonIfaces[] = {
            "java/lang/CharSequence", "java/lang/Comparable", "java/lang/Cloneable",
            "java/io/Serializable", "java/lang/Iterable", "java/lang/Runnable",
            "java/lang/AutoCloseable", "java/io/Closeable", "java/lang/Appendable",
            "java/io/Flushable", "java/lang/Readable", "java/util/Collection",
            "java/util/List", "java/util/Set", "java/util/Map", "java/util/Map$Entry",
            "java/util/Queue", "java/util/Deque", "java/util/Iterator",
            "java/util/ListIterator", "java/util/Comparator", "java/util/Enumeration",
            "java/util/RandomAccess", "java/util/SortedSet", "java/util/NavigableSet",
            "java/util/SortedMap", "java/util/NavigableMap", "java/util/Spliterator",
            "java/util/Formattable", "java/util/function/Supplier",
            "java/util/function/Consumer", "java/util/function/BiConsumer",
            "java/util/function/Function", "java/util/function/BiFunction",
            "java/util/function/Predicate", "java/util/function/BiPredicate",
            "java/util/function/UnaryOperator", "java/util/function/BinaryOperator",
            "java/util/function/IntFunction", "java/util/function/IntConsumer",
            "java/util/function/IntPredicate", "java/util/function/IntSupplier",
            "java/util/function/ToIntFunction", "java/util/function/ToLongFunction",
            "java/util/function/ToDoubleFunction", "java/util/stream/BaseStream",
            "java/util/stream/Stream", "java/util/stream/IntStream",
            "java/util/stream/LongStream", "java/util/stream/DoubleStream",
            "java/util/stream/Collector", "java/util/concurrent/Callable",
            "java/util/concurrent/Executor", "java/util/concurrent/ExecutorService",
            "java/util/concurrent/Future", "java/util/concurrent/CompletionStage",
            "java/util/concurrent/locks/Lock", "java/util/concurrent/locks/Condition",
            "java/util/concurrent/locks/ReadWriteLock", "java/util/regex/MatchResult",
            "java/lang/annotation/Annotation", "java/lang/reflect/AnnotatedElement",
            "java/lang/reflect/Type", "java/lang/reflect/Member",
            "java/lang/reflect/GenericDeclaration", "java/io/DataInput",
            "java/io/DataOutput", "java/io/ObjectInput", "java/io/ObjectOutput",
            "java/io/Externalizable", "java/io/FileFilter", "java/io/FilenameFilter",
            "java/nio/channels/Channel", "java/nio/channels/ReadableByteChannel",
            "java/nio/channels/WritableByteChannel", "java/nio/channels/ByteChannel",
            "java/nio/channels/SeekableByteChannel", "java/nio/file/Path",
            "java/nio/file/Watchable", "java/nio/file/DirectoryStream",
            "java/nio/file/attribute/BasicFileAttributes", "java/security/Principal",
            "java/security/Key", "java/security/PublicKey", "java/security/PrivateKey",
            "java/time/temporal/TemporalAccessor", "java/time/temporal/Temporal",
            "java/time/temporal/TemporalAmount", "java/time/temporal/TemporalAdjuster",
            "java/time/temporal/TemporalField", "java/time/temporal/TemporalUnit",
            "java/time/chrono/ChronoLocalDate", "java/time/chrono/Chronology",
        };
        for (auto sv : kCommonIfaces) known_ifaces.insert(sv);
    }
};

const BuiltinHierarchy& get_builtins() {
    static const BuiltinHierarchy kBuiltins;
    return kBuiltins;
}

// ===========================================================================
// Read-only + lazy-JDK type hierarchy shared across parallel worker threads
// ===========================================================================
class TypeHierarchy {
public:
    explicit TypeHierarchy(const AotProgram& prog) : builtins_(get_builtins()) {
        prog_classes_.reserve(prog.classes.size() * 2 + 16);
        for (const auto& c : prog.classes) {
            if (!c.name.empty()) {
                prog_classes_.emplace(c.name, &c);
            }
        }
    }

    // JVMS §4.10.1.2 reference-type assignability (for initialized class/array names).
    // Returns true if assignable OR conservatively if external metadata is unavailable.
    bool is_assignable(std::string_view sub, std::string_view sup) const {
        if (sub == sup) return true;
        if (sup == "java/lang/Object") return true;

        // Array rules (JVMS §4.10.1.2)
        bool sub_arr = !sub.empty() && sub[0] == '[';
        bool sup_arr = !sup.empty() && sup[0] == '[';
        if (sub_arr || sup_arr) {
            if (!sub_arr) return false;
            if (!sup_arr) {
                return sup == "java/lang/Cloneable" || sup == "java/io/Serializable";
            }
            return is_assignable_array_elem(sub.substr(1), sup.substr(1));
        }

        // Fast positive check: sup is a known interface in prog or builtins.
        // Per JVMS §4.10.1.2, ANY non-array class type is assignable to an interface type.
        if (auto it = prog_classes_.find(sup); it != prog_classes_.end()) {
            if (it->second->access_flags & ACC_INTERFACE) return true;
        } else if (builtins_.known_ifaces.count(sup)) {
            return true;
        }

        // Fast positive superclass walk using prog_classes_ + builtin super edges.
        // Note: mcj_rt_builtins.def skips some intermediate Abstract* classes (e.g.
        // ArrayList -> Object), so a positive hit is always sound, while a miss must
        // fall through to authoritative java.base.jmod checking.
        {
            std::string_view cur = sub;
            for (int depth = 0; depth < 256 && !cur.empty(); ++depth) {
                if (cur == sup) return true;
                if (auto it = prog_classes_.find(cur); it != prog_classes_.end()) {
                    cur = it->second->super_name;
                } else if (auto bit = builtins_.classes.find(cur); bit != builtins_.classes.end()) {
                    cur = bit->second.super_name;
                } else {
                    break;
                }
            }
        }

        // Fast negative check: both sub and sup are in prog_classes_, sup is a class,
        // and sub's chain stayed in prog_classes_ until Object or a builtin.
        // (Wait: a builtin JDK class can never extend a user-defined non-JDK class in prog.)
        if (auto sup_it = prog_classes_.find(sup); sup_it != prog_classes_.end()) {
            // sup is definitely a non-interface class in prog_classes_.
            std::string_view cur = sub;
            bool reached_root = false;
            for (int depth = 0; depth < 256; ++depth) {
                if (cur == sup) return true;
                if (cur.empty() || cur == "java/lang/Object") {
                    reached_root = true;
                    break;
                }
                if (auto it = prog_classes_.find(cur); it != prog_classes_.end()) {
                    cur = it->second->super_name;
                } else if (builtins_.classes.count(cur)) {
                    // Builtin JDK class cannot extend a user class unless sup is also JDK/builtin
                    // (handled by the JDK fallback below if sup starts with java/).
                    if (!starts_with(sup, "java/") && !starts_with(sup, "javax/") &&
                        !starts_with(sup, "jdk/") && !starts_with(sup, "sun/")) {
                        return false;
                    }
                    break;
                } else {
                    break;
                }
            }
            if (reached_root) return false;
        }

        // Fast negative check for sub in prog_classes_ -> builtin concrete class without
        // intermediate gap: avoid triggering java.base.jmod on pure user-class checks.
        // Otherwise lazily load java.base.jmod once (thread-safe).
        ensure_jdk_loaded();

        // Authoritative check on `sup`:
        bool sup_is_final = false;
        bool sup_known = false;
        if (auto it = prog_classes_.find(sup); it != prog_classes_.end()) {
            if (it->second->access_flags & ACC_INTERFACE) return true;
            sup_is_final = (it->second->access_flags & ACC_FINAL) != 0;
            sup_known = true;
        } else if (const ClassSummary* cs = find_jdk(sup)) {
            if (cs->access_flags & ACC_INTERFACE) return true;
            sup_is_final = (cs->access_flags & ACC_FINAL) != 0;
            sup_known = true;
        }

        if (!sup_known) {
            if (!jdk_has_object_) {
                // No JDK available on host: still enforce inequality between known concrete
                // builtin classes with non-empty alloc_fn when sub's chain is known and sup is final,
                // otherwise stay conservative to avoid false positives on Abstract* gaps / interfaces.
                if (is_known_final_builtin(sup)) {
                    // Only sub == sup could be assignable to a final class (already checked above).
                    return false;
                }
            }
            // Unknown external class/interface (e.g. javax.xml, android.*, pruned optional dep).
            return true;
        }

        // Authoritative superclass walk of `sub` using prog_classes_ then jdk_cp_.
        std::string_view cur = sub;
        for (int depth = 0; depth < 256; ++depth) {
            if (cur == sup) return true;
            if (cur.empty() || cur == "java/lang/Object") {
                return false;
            }
            if (auto it = prog_classes_.find(cur); it != prog_classes_.end()) {
                cur = it->second->super_name;
            } else if (const ClassSummary* cs = find_jdk(cur)) {
                cur = cs->super_name;
            } else if (!jdk_has_object_) {
                // No JDK: if sup is a known final builtin or prog class and cur is another known
                // concrete builtin, reject; else conservative.
                if (sup_is_final || is_known_final_builtin(sup)) return false;
                return true;
            } else {
                // Unknown external superclass: could extend `sup` unless `sup` is final.
                return !sup_is_final;
            }
        }
        return false;
    }

    // Lowest common superclass for v<=49 / v50-fallback Kildall frame merging.
    // Returns a string_view into prog/jdk/static literals, or stores into `scratch_out`.
    std::string_view common_superclass(std::string_view a, std::string_view b,
                                       std::string& scratch_out) const {
        if (a == b) return a;
        if (a == "java/lang/Object" || b == "java/lang/Object") return "java/lang/Object";

        bool a_arr = !a.empty() && a[0] == '[';
        bool b_arr = !b.empty() && b[0] == '[';
        if (a_arr || b_arr) {
            if (!a_arr || !b_arr) {
                return "java/lang/Object";
            }
            std::string_view ae = a.substr(1);
            std::string_view be = b.substr(1);
            if (ae == be) return a;
            if (!ae.empty() && !be.empty() &&
                (ae[0] == '[' || (ae[0] == 'L' && ae.back() == ';')) &&
                (be[0] == '[' || (be[0] == 'L' && be.back() == ';'))) {
                std::string_view an = (ae[0] == 'L') ? ae.substr(1, ae.size() - 2) : ae;
                std::string_view bn = (be[0] == 'L') ? be.substr(1, be.size() - 2) : be;
                std::string sub_scratch;
                std::string_view lca = common_superclass(an, bn, sub_scratch);
                scratch_out.clear();
                scratch_out.push_back('[');
                if (!lca.empty() && lca[0] == '[') {
                    scratch_out.append(lca);
                } else {
                    scratch_out.push_back('L');
                    scratch_out.append(lca);
                    scratch_out.push_back(';');
                }
                return scratch_out;
            }
            return "java/lang/Object";
        }

        // Collect ancestor chain of `a` (preferring prog_classes_, then jdk if loaded, else builtins).
        std::vector<std::string_view> chain_a;
        chain_a.reserve(16);
        bool a_unknown = collect_chain(a, chain_a);
        if (a_unknown && !jdk_tried_.load(std::memory_order_acquire)) {
            ensure_jdk_loaded();
            chain_a.clear();
            collect_chain(a, chain_a);
        }

        std::string_view cur = b;
        for (int depth = 0; depth < 256 && !cur.empty(); ++depth) {
            for (std::string_view anc : chain_a) {
                if (anc == cur) return cur;
            }
            if (cur == "java/lang/Object") break;
            auto [next, found] = lookup_super(cur);
            if (!found && !jdk_tried_.load(std::memory_order_acquire)) {
                ensure_jdk_loaded();
                std::tie(next, found) = lookup_super(cur);
            }
            if (!found) break;
            cur = next;
        }
        return "java/lang/Object";
    }

    // Check if `cls_name` is a known non-interface final class (fast, no-JDK helper).
    static bool is_known_final_builtin(std::string_view name) noexcept {
        return name == "java/lang/String" || name == "java/lang/Integer" ||
               name == "java/lang/Long" || name == "java/lang/Float" ||
               name == "java/lang/Double" || name == "java/lang/Boolean" ||
               name == "java/lang/Byte" || name == "java/lang/Short" ||
               name == "java/lang/Character" || name == "java/lang/Void" ||
               name == "java/lang/Class" || name == "java/lang/StringBuilder" ||
               name == "java/lang/StringBuffer" || name == "java/lang/System" ||
               name == "java/lang/Math" || name == "java/lang/StrictMath";
    }

private:
    bool is_assignable_array_elem(std::string_view se, std::string_view pe) const {
        if (se == pe) return true;
        if (se.empty() || pe.empty()) return false;
        if (se[0] == '[' && pe[0] == '[') {
            return is_assignable_array_elem(se.substr(1), pe.substr(1));
        }
        if (se[0] == '[' && pe[0] == 'L' && pe.back() == ';') {
            std::string_view pn = pe.substr(1, pe.size() - 2);
            return pn == "java/lang/Object" || pn == "java/lang/Cloneable" ||
                   pn == "java/io/Serializable";
        }
        if (se[0] == 'L' && se.back() == ';' && pe[0] == 'L' && pe.back() == ';') {
            return is_assignable(se.substr(1, se.size() - 2), pe.substr(1, pe.size() - 2));
        }
        return false;
    }

    void ensure_jdk_loaded() const {
        std::call_once(jdk_once_, [this]() {
            jdk_cp_.add_jdk_stdlib();
            jdk_has_object_ = jdk_cp_.has_class("java/lang/Object");
            jdk_tried_.store(true, std::memory_order_release);
        });
    }

    const ClassSummary* find_jdk(std::string_view name) const {
        if (!jdk_has_object_) return nullptr;
        thread_local std::string key;
        key.assign(name.data(), name.size());
        return jdk_cp_.find_class(key);
    }

    std::pair<std::string_view, bool> lookup_super(std::string_view cur) const {
        if (auto it = prog_classes_.find(cur); it != prog_classes_.end()) {
            return {it->second->super_name, true};
        }
        if (const ClassSummary* cs = find_jdk(cur)) {
            return {cs->super_name, true};
        }
        if (!jdk_has_object_) {
            if (auto bit = builtins_.classes.find(cur); bit != builtins_.classes.end()) {
                return {bit->second.super_name, true};
            }
        }
        return {{}, false};
    }

    bool collect_chain(std::string_view start, std::vector<std::string_view>& out) const {
        std::string_view cur = start;
        for (int depth = 0; depth < 256 && !cur.empty(); ++depth) {
            out.push_back(cur);
            if (cur == "java/lang/Object") return false;
            auto [next, found] = lookup_super(cur);
            if (!found) return true;
            cur = next;
        }
        return false;
    }

    const BuiltinHierarchy& builtins_;
    std::unordered_map<std::string_view, const ParsedClass*, SvHash, SvEq> prog_classes_;
    mutable std::once_flag jdk_once_;
    mutable std::atomic<bool> jdk_tried_{false};
    mutable bool jdk_has_object_ = false;
    mutable Classpath jdk_cp_;
};

// ===========================================================================
// Per-class lock-free type interning & assignability cache
// ===========================================================================
class ClassTypeTable {
public:
    ClassTypeTable(const ParsedClass& cls, const TypeHierarchy& hier)
        : cls_(cls), hier_(hier), cp_to_tid_(cls.cp.size(), TID_INVALID) {
        names_.reserve(64);
        map_.reserve(128);
        assign_cache_.reserve(128);
        auto add_fixed = [&](uint32_t expected, std::string_view sv) {
            uint32_t id = static_cast<uint32_t>(names_.size());
            (void)expected;
            names_.push_back(sv);
            map_.emplace(sv, id);
        };
        add_fixed(TID_OBJECT,        "java/lang/Object");
        add_fixed(TID_STRING,        "java/lang/String");
        add_fixed(TID_CLASS,         "java/lang/Class");
        add_fixed(TID_THROWABLE,     "java/lang/Throwable");
        add_fixed(TID_CLONEABLE,     "java/lang/Cloneable");
        add_fixed(TID_SERIALIZABLE,  "java/io/Serializable");
        add_fixed(TID_METHOD_TYPE,   "java/lang/invoke/MethodType");
        add_fixed(TID_METHOD_HANDLE, "java/lang/invoke/MethodHandle");
        self_tid_ = intern_borrowed(cls.name);
        if (!cls.super_name.empty()) {
            super_tid_ = intern_borrowed(cls.super_name);
        }
    }

    uint32_t self_tid() const noexcept { return self_tid_; }
    uint32_t super_tid() const noexcept { return super_tid_; }

    std::string_view name_of(uint32_t tid) const noexcept {
        return tid < names_.size() ? names_[tid] : std::string_view{};
    }

    // Intern a string_view whose backing storage outlives this ClassTypeTable (e.g. cls.cp).
    uint32_t intern_borrowed(std::string_view sv) {
        auto it = map_.find(sv);
        if (it != map_.end()) return it->second;
        uint32_t id = static_cast<uint32_t>(names_.size());
        names_.push_back(sv);
        map_.emplace(sv, id);
        return id;
    }

    // Intern a string that needs owned storage (e.g. constructed array name).
    uint32_t intern_owned(std::string s) {
        auto it = map_.find(s);
        if (it != map_.end()) return it->second;
        owned_.push_back(std::move(s));
        std::string_view sv = owned_.back();
        uint32_t id = static_cast<uint32_t>(names_.size());
        names_.push_back(sv);
        map_.emplace(sv, id);
        return id;
    }

    // O(1) intern for CP_CLASS constant pool entry; returns TID_INVALID if invalid.
    uint32_t cp_class_tid(uint16_t idx) {
        if (idx == 0 || idx >= cls_.cp.size()) return TID_INVALID;
        uint32_t cached = cp_to_tid_[idx];
        if (cached != TID_INVALID) return cached;
        const CpEntry& e = cls_.cp[idx];
        if (e.tag != CP_CLASS) return TID_INVALID;
        if (e.idx1 == 0 || e.idx1 >= cls_.cp.size()) return TID_INVALID;
        const CpEntry& u = cls_.cp[e.idx1];
        if (u.tag != CP_UTF8 || u.utf8.empty()) return TID_INVALID;
        uint32_t tid = intern_borrowed(u.utf8);
        cp_to_tid_[idx] = tid;
        return tid;
    }

    bool is_assignable_tid(uint32_t sub, uint32_t sup) {
        if (sub == sup || sup == TID_OBJECT) return true;
        uint64_t key = (uint64_t(sub) << 32) | uint64_t(sup);
        auto it = assign_cache_.find(key);
        if (it != assign_cache_.end()) return it->second;
        bool res = hier_.is_assignable(names_[sub], names_[sup]);
        assign_cache_.emplace(key, res);
        return res;
    }

    bool is_vtype_assignable(VType from, VType to) {
        if (to.tag == VTag::Top) return true;
        if (from == to) return true;
        if (from.tag == VTag::Null && to.tag == VTag::Object) return true;
        if (from.tag == VTag::Object && to.tag == VTag::Object) {
            return is_assignable_tid(from.payload, to.payload);
        }
        return false;
    }

    uint32_t common_super_tid(uint32_t a, uint32_t b) {
        if (a == b) return a;
        if (a == TID_OBJECT || b == TID_OBJECT) return TID_OBJECT;
        std::string scratch;
        std::string_view lca = hier_.common_superclass(names_[a], names_[b], scratch);
        if (!scratch.empty() && lca.data() == scratch.data()) {
            return intern_owned(std::move(scratch));
        }
        return intern_owned(std::string(lca));
    }

    std::string format_vtype(VType t) const {
        switch (t.tag) {
            case VTag::Top: return "top";
            case VTag::Int: return "int";
            case VTag::Float: return "float";
            case VTag::Double: return "double";
            case VTag::Long: return "long";
            case VTag::Null: return "null";
            case VTag::UninitializedThis: return "uninitializedThis";
            case VTag::Object: return std::string(name_of(t.payload));
            case VTag::Uninitialized: return "uninitialized@" + std::to_string(t.payload);
            case VTag::ReturnAddress: return "returnAddress@" + std::to_string(t.payload);
        }
        return "?";
    }

    const ParsedClass& cls() const noexcept { return cls_; }

private:
    const ParsedClass& cls_;
    const TypeHierarchy& hier_;
    std::vector<std::string_view> names_;
    std::unordered_map<std::string_view, uint32_t, SvHash, SvEq> map_;
    std::deque<std::string> owned_;
    std::vector<uint32_t> cp_to_tid_;
    std::unordered_map<uint64_t, bool> assign_cache_;
    uint32_t self_tid_ = TID_INVALID;
    uint32_t super_tid_ = TID_INVALID;
};

// ===========================================================================
// Zero-alloc CP helpers & descriptor parsing
// ===========================================================================
inline std::string_view cp_utf8_sv(const ParsedClass& cls, uint16_t idx) noexcept {
    if (idx == 0 || idx >= cls.cp.size()) return {};
    const CpEntry& e = cls.cp[idx];
    if (e.tag != CP_UTF8) return {};
    return e.utf8;
}

struct MemberRefSv {
    uint8_t tag = 0;
    uint32_t owner_tid = TID_INVALID;
    std::string_view name;
    std::string_view desc;
};

inline bool read_member_ref(const ParsedClass& cls, ClassTypeTable& tt, uint16_t idx, MemberRefSv& out) {
    if (idx == 0 || idx >= cls.cp.size()) return false;
    const CpEntry& e = cls.cp[idx];
    if (e.tag != CP_FIELDREF && e.tag != CP_METHODREF && e.tag != CP_INTERFACE_METHODREF) return false;
    uint32_t otid = tt.cp_class_tid(e.idx1);
    if (otid == TID_INVALID) return false;
    if (e.idx2 == 0 || e.idx2 >= cls.cp.size()) return false;
    const CpEntry& nat = cls.cp[e.idx2];
    if (nat.tag != CP_NAME_AND_TYPE) return false;
    std::string_view name = cp_utf8_sv(cls, nat.idx1);
    std::string_view desc = cp_utf8_sv(cls, nat.idx2);
    if (name.empty() || desc.empty()) return false;
    out = {e.tag, otid, name, desc};
    return true;
}

// Parse one field descriptor starting at `desc[pos]`; advances `pos`.
inline bool parse_one_field_desc(std::string_view desc, size_t& pos, ClassTypeTable& tt, VType& out) {
    if (pos >= desc.size()) return false;
    char c = desc[pos++];
    switch (c) {
        case 'B': case 'C': case 'I': case 'S': case 'Z':
            out = VType::v_int(); return true;
        case 'F':
            out = VType::v_float(); return true;
        case 'J':
            out = VType::v_long(); return true;
        case 'D':
            out = VType::v_double(); return true;
        case 'L': {
            size_t start = pos;
            size_t semi = desc.find(';', pos);
            if (semi == std::string_view::npos || semi == start) return false;
            out = VType::obj(tt.intern_borrowed(desc.substr(start, semi - start)));
            pos = semi + 1;
            return true;
        }
        case '[': {
            size_t start = pos - 1;
            size_t dims = 1;
            while (pos < desc.size() && desc[pos] == '[') { ++pos; ++dims; }
            if (dims > 255 || pos >= desc.size()) return false;
            char elem = desc[pos++];
            switch (elem) {
                case 'B': case 'C': case 'D': case 'F':
                case 'I': case 'J': case 'S': case 'Z':
                    break;
                case 'L': {
                    size_t nstart = pos;
                    size_t semi = desc.find(';', pos);
                    if (semi == std::string_view::npos || semi == nstart) return false;
                    pos = semi + 1;
                    break;
                }
                default:
                    return false;
            }
            out = VType::obj(tt.intern_borrowed(desc.substr(start, pos - start)));
            return true;
        }
        default:
            return false;
    }
}

inline bool parse_field_desc(std::string_view desc, ClassTypeTable& tt, VType& out) {
    size_t pos = 0;
    return parse_one_field_desc(desc, pos, tt, out) && pos == desc.size();
}

inline bool parse_method_desc(std::string_view desc, ClassTypeTable& tt,
                              std::vector<VType>& params, VType& ret, bool& is_void,
                              uint32_t& param_words) {
    params.clear();
    param_words = 0;
    is_void = false;
    if (desc.empty() || desc[0] != '(') return false;
    size_t pos = 1;
    while (pos < desc.size() && desc[pos] != ')') {
        VType pt;
        if (!parse_one_field_desc(desc, pos, tt, pt)) return false;
        params.push_back(pt);
        param_words += is_cat2(pt) ? 2u : 1u;
    }
    if (pos >= desc.size() || desc[pos] != ')') return false;
    ++pos;
    if (pos >= desc.size()) return false;
    if (desc[pos] == 'V') {
        is_void = true;
        ret = VType::top();
        return pos + 1 == desc.size();
    }
    return parse_one_field_desc(desc, pos, tt, ret) && pos == desc.size();
}

inline bool is_valid_class_or_array_name(std::string_view name) noexcept {
    if (name.empty()) return false;
    if (name[0] != '[') return true;
    size_t pos = 0;
    while (pos < name.size() && name[pos] == '[') ++pos;
    if (pos > 255 || pos >= name.size()) return false;
    char elem = name[pos++];
    switch (elem) {
        case 'B': case 'C': case 'D': case 'F':
        case 'I': case 'J': case 'S': case 'Z':
            return pos == name.size();
        case 'L': {
            size_t semi = name.find(';', pos);
            return semi != std::string_view::npos && semi > pos && semi + 1 == name.size();
        }
        default:
            return false;
    }
}

// ===========================================================================
// Frame representation
// ===========================================================================
struct Frame {
    std::vector<VType> locals;
    std::vector<VType> stack;
    bool flag_this_uninit = false;
};

struct DecodedSmtFrame {
    uint16_t pc = 0;
    std::vector<VType> locals; // unpadded two-word slots
    std::vector<VType> stack;  // two-word slots
    bool flag_this_uninit = false;
};

// ===========================================================================
// Method verifier
// ===========================================================================
class MethodVerifier {
public:
    MethodVerifier(const ParsedClass& cls, const ParsedMethod& m, ClassTypeTable& tt, std::string& err)
        : cls_(cls), m_(m), code_(m.code), tt_(tt), err_(err) {}

    bool verify() {
        const auto& bc = code_.bytecode;
        const size_t code_len = bc.size();
        if (code_len == 0) return fail(0, "empty bytecode");
        if (code_len >= 65536) return fail(0, "bytecode length >= 65536");

        // Parse own method descriptor
        std::vector<VType> own_params;
        uint32_t own_param_words = 0;
        if (!parse_method_desc(m_.descriptor, tt_, own_params, ret_type_, ret_is_void_, own_param_words)) {
            return fail(0, "invalid method descriptor");
        }
        is_init_ = (m_.name == "<init>");
        is_clinit_ = (m_.name == "<clinit>");
        if (is_init_) {
            if (!ret_is_void_) return fail(0, "<init> must have void return type");
            if (m_.access_flags & ACC_STATIC) return fail(0, "<init> cannot be static");
        }
        if (is_clinit_) {
            if (!ret_is_void_) return fail(0, "<clinit> must have void return type");
            if (own_param_words != 0) return fail(0, "<clinit> must take no parameters");
            if (cls_.major_version >= 51 && !(m_.access_flags & ACC_STATIC)) {
                return fail(0, "<clinit> must be static");
            }
        }

        // Build unpadded initial locals (also the implicit StackMapTable base frame)
        std::vector<VType> init_locals;
        init_locals.reserve(own_param_words + 1);
        bool init_flag_uninit = false;
        if (!(m_.access_flags & ACC_STATIC)) {
            if (is_init_ && cls_.name != "java/lang/Object") {
                init_locals.push_back(VType::uninit_this());
                init_flag_uninit = true;
            } else {
                init_locals.push_back(VType::obj(tt_.self_tid()));
            }
        }
        for (VType pt : own_params) {
            init_locals.push_back(pt);
            if (is_cat2(pt)) init_locals.push_back(VType::top());
        }
        if (init_locals.size() > code_.max_locals) {
            return fail(0, "arguments exceed max_locals (" + std::to_string(init_locals.size()) +
                           " > " + std::to_string(code_.max_locals) + ")");
        }

        // Pass 1: linear instruction boundary scan & structural validation
        if (!scan_instructions()) return false;

        // Validate exception table
        for (const auto& eh : code_.exceptions) {
            if (eh.start_pc >= eh.end_pc || eh.end_pc > code_len) {
                return fail(eh.start_pc, "invalid exception handler range [" +
                                         std::to_string(eh.start_pc) + ", " +
                                         std::to_string(eh.end_pc) + ")");
            }
            if (!is_insn_[eh.start_pc]) {
                return fail(eh.start_pc, "exception handler start_pc is not an instruction boundary");
            }
            if (eh.end_pc < code_len && !is_insn_[eh.end_pc]) {
                return fail(eh.end_pc, "exception handler end_pc is not an instruction boundary");
            }
            if (eh.handler_pc >= code_len || !is_insn_[eh.handler_pc]) {
                return fail(eh.handler_pc, "exception handler handler_pc is not an instruction boundary");
            }
            uint32_t catch_tid = TID_THROWABLE;
            if (eh.catch_type_idx != 0) {
                catch_tid = tt_.cp_class_tid(eh.catch_type_idx);
                if (catch_tid == TID_INVALID) {
                    return fail(eh.handler_pc, "invalid exception handler catch_type CP index");
                }
                std::string_view cn = tt_.name_of(catch_tid);
                if (cn.empty() || cn[0] == '[') {
                    return fail(eh.handler_pc, "exception handler catch_type cannot be an array");
                }
                if (!tt_.is_assignable_tid(catch_tid, TID_THROWABLE)) {
                    return fail(eh.handler_pc, "exception handler catch_type '" + std::string(cn) +
                                               "' is not assignable to java/lang/Throwable");
                }
            }
            handler_catch_tids_.push_back(catch_tid);
            if (eh.start_pc < exc_min_pc_) exc_min_pc_ = eh.start_pc;
            if (eh.end_pc > exc_max_pc_) exc_max_pc_ = eh.end_pc;
        }

        // Choose verification mode per JVMS §4.10:
        // - v51+: strict StackMapTable type checking (never falls back to type inference)
        // - v50: StackMapTable when present, type inference when absent
        // - v<=49: Kildall iterative type inference
        bool use_smt = (cls_.major_version >= 51) ||
                       (cls_.major_version == 50 && !code_.stack_map_table.empty());
        if (use_smt) {
            return verify_stack_map(init_locals, init_flag_uninit);
        }
        return verify_inference(init_locals, init_flag_uninit);
    }

private:
    bool fail(size_t pc, const std::string& reason) {
        err_ = "VerifyError: " + cls_.name + "." + m_.name + m_.descriptor +
               " @ pc=" + std::to_string(pc) + ": " + reason;
        return false;
    }

    // -----------------------------------------------------------------------
    // Pass 1: linear instruction decoding & branch-target boundary checking
    // -----------------------------------------------------------------------
    bool scan_instructions() {
        const uint8_t* bc = code_.bytecode.data();
        const size_t n = code_.bytecode.size();
        is_insn_.assign(n, 0);
        pc_to_insn_.assign(n, -1);
        insn_pcs_.reserve(n / 2 + 4);

        struct PendingTarget { uint16_t src_pc; int64_t dst_pc; };
        std::vector<PendingTarget> pending;
        pending.reserve(16);

        size_t pc = 0;
        while (pc < n) {
            is_insn_[pc] = 1;
            pc_to_insn_[pc] = static_cast<int32_t>(insn_pcs_.size());
            insn_pcs_.push_back(static_cast<uint16_t>(pc));

            uint8_t op = bc[pc];
            size_t len = 0;
            if ((op <= 0x0F) ||
                (op >= 0x1A && op <= 0x35) ||
                (op >= 0x3B && op <= 0x83) ||
                (op >= 0x85 && op <= 0x98) ||
                (op >= 0xAC && op <= 0xB1) ||
                op == 0xBE || op == 0xBF || op == 0xC2 || op == 0xC3) {
                len = 1;
            } else if (op == 0x10 || op == 0x12 ||
                       (op >= 0x15 && op <= 0x19) ||
                       (op >= 0x36 && op <= 0x3A) ||
                       op == 0xA9 || op == 0xBC) {
                len = 2;
                if (op == 0xA9 && cls_.major_version >= 51) {
                    return fail(pc, "ret instruction is disallowed in classfile version >= 51");
                }
            } else if (op == 0x11 || op == 0x13 || op == 0x14 || op == 0x84 ||
                       (op >= 0x99 && op <= 0xA8) ||
                       (op >= 0xB2 && op <= 0xB8) ||
                       op == 0xBB || op == 0xBD || op == 0xC0 || op == 0xC1 ||
                       op == 0xC6 || op == 0xC7) {
                len = 3;
                if (op == 0xA8 && cls_.major_version >= 51) {
                    return fail(pc, "jsr instruction is disallowed in classfile version >= 51");
                }
                if (pc + 3 <= n && ((op >= 0x99 && op <= 0xA8) || op == 0xC6 || op == 0xC7)) {
                    int16_t off = rd_s2(bc + pc + 1);
                    pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + off});
                }
            } else if (op == 0xC5) {
                len = 4;
            } else if (op == 0xB9 || op == 0xBA || op == 0xC8 || op == 0xC9) {
                len = 5;
                if (op == 0xC9 && cls_.major_version >= 51) {
                    return fail(pc, "jsr_w instruction is disallowed in classfile version >= 51");
                }
                if (pc + 5 <= n && (op == 0xC8 || op == 0xC9)) {
                    int32_t off = rd_s4(bc + pc + 1);
                    pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + off});
                }
            } else if (op == 0xAA) { // tableswitch
                size_t pad = (4 - ((pc + 1) & 3)) & 3;
                if (pc + 1 + pad + 12 > n) return fail(pc, "truncated tableswitch");
                for (size_t p_i = 0; p_i < pad; ++p_i) {
                    if (bc[pc + 1 + p_i] != 0) return fail(pc, "non-zero tableswitch padding byte");
                }
                const uint8_t* p = bc + pc + 1 + pad;
                int32_t def_off = rd_s4(p);
                int32_t low = rd_s4(p + 4);
                int32_t high = rd_s4(p + 8);
                if (low > high) return fail(pc, "tableswitch low > high");
                uint64_t count = static_cast<uint64_t>(static_cast<int64_t>(high) - static_cast<int64_t>(low)) + 1;
                if (count > 65536 || count * 4 > n - (pc + 1 + pad + 12)) {
                    return fail(pc, "truncated tableswitch jump table");
                }
                pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + def_off});
                for (uint64_t i = 0; i < count; ++i) {
                    int32_t off = rd_s4(p + 12 + i * 4);
                    pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + off});
                }
                len = 1 + pad + 12 + static_cast<size_t>(count * 4);
            } else if (op == 0xAB) { // lookupswitch
                size_t pad = (4 - ((pc + 1) & 3)) & 3;
                if (pc + 1 + pad + 8 > n) return fail(pc, "truncated lookupswitch");
                for (size_t p_i = 0; p_i < pad; ++p_i) {
                    if (bc[pc + 1 + p_i] != 0) return fail(pc, "non-zero lookupswitch padding byte");
                }
                const uint8_t* p = bc + pc + 1 + pad;
                int32_t def_off = rd_s4(p);
                int32_t npairs = rd_s4(p + 4);
                if (npairs < 0) return fail(pc, "lookupswitch negative npairs");
                uint64_t ucnt = static_cast<uint64_t>(npairs);
                if (ucnt > 65536 || ucnt * 8 > n - (pc + 1 + pad + 8)) {
                    return fail(pc, "truncated lookupswitch pairs");
                }
                pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + def_off});
                int32_t prev_key = 0;
                for (uint64_t i = 0; i < ucnt; ++i) {
                    int32_t key = rd_s4(p + 8 + i * 8);
                    if (i > 0 && key <= prev_key) {
                        return fail(pc, "lookupswitch keys are not strictly sorted");
                    }
                    prev_key = key;
                    int32_t off = rd_s4(p + 12 + i * 8);
                    pending.push_back({static_cast<uint16_t>(pc), static_cast<int64_t>(pc) + off});
                }
                len = 1 + pad + 8 + static_cast<size_t>(ucnt * 8);
            } else if (op == 0xC4) { // wide
                if (pc + 1 >= n) return fail(pc, "truncated wide instruction");
                uint8_t sub = bc[pc + 1];
                if ((sub >= 0x15 && sub <= 0x19) || (sub >= 0x36 && sub <= 0x3A) || sub == 0xA9) {
                    if (sub == 0xA9 && cls_.major_version >= 51) {
                        return fail(pc, "wide ret is disallowed in classfile version >= 51");
                    }
                    len = 4;
                } else if (sub == 0x84) {
                    len = 6;
                } else {
                    return fail(pc, "illegal wide opcode " + std::to_string(sub));
                }
            } else {
                return fail(pc, "illegal opcode " + std::to_string(op));
            }

            if (pc + len > n) return fail(pc, "truncated instruction");
            pc += len;
        }

        // Verify all branch/switch targets land on valid instruction boundaries
        for (const auto& pt : pending) {
            if (pt.dst_pc < 0 || static_cast<size_t>(pt.dst_pc) >= n) {
                return fail(pt.src_pc, "branch target " + std::to_string(pt.dst_pc) + " out of bounds");
            }
            if (!is_insn_[static_cast<size_t>(pt.dst_pc)]) {
                return fail(pt.src_pc, "branch target " + std::to_string(pt.dst_pc) +
                                       " is not an instruction boundary");
            }
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // Decode StackMapTable (JVMS §4.7.4)
    // -----------------------------------------------------------------------
    bool decode_vti(const uint8_t* data, size_t len, size_t& pos, uint16_t frame_pc,
                    std::vector<VType>& out) {
        if (pos >= len) return fail(frame_pc, "truncated StackMapTable verification_type_info");
        uint8_t tag = data[pos++];
        switch (tag) {
            case 0: out.push_back(VType::top()); return true;
            case 1: out.push_back(VType::v_int()); return true;
            case 2: out.push_back(VType::v_float()); return true;
            case 3:
                out.push_back(VType::v_double());
                out.push_back(VType::top());
                return true;
            case 4:
                out.push_back(VType::v_long());
                out.push_back(VType::top());
                return true;
            case 5: out.push_back(VType::v_null()); return true;
            case 6:
                if (!is_init_ || cls_.name == "java/lang/Object") {
                    return fail(frame_pc, "uninitializedThis in non-constructor or Object.<init>");
                }
                out.push_back(VType::uninit_this());
                return true;
            case 7: {
                if (pos + 2 > len) return fail(frame_pc, "truncated StackMapTable Object_variable_info");
                uint16_t cp_idx = rd_u2(data + pos);
                pos += 2;
                uint32_t tid = tt_.cp_class_tid(cp_idx);
                if (tid == TID_INVALID || !is_valid_class_or_array_name(tt_.name_of(tid))) {
                    return fail(frame_pc, "invalid CP_CLASS index " + std::to_string(cp_idx) +
                                          " in StackMapTable");
                }
                out.push_back(VType::obj(tid));
                return true;
            }
            case 8: {
                if (pos + 2 > len) return fail(frame_pc, "truncated StackMapTable Uninitialized_variable_info");
                uint16_t off = rd_u2(data + pos);
                pos += 2;
                if (off >= code_.bytecode.size() || !is_insn_[off] || code_.bytecode[off] != 0xBB) {
                    return fail(frame_pc, "StackMapTable Uninitialized offset " + std::to_string(off) +
                                          " does not point to a 'new' instruction");
                }
                out.push_back(VType::uninit(off));
                return true;
            }
            default:
                return fail(frame_pc, "invalid StackMapTable verification_type_info tag " +
                                      std::to_string(tag));
        }
    }

    static bool has_uninit_this(const std::vector<VType>& locals) noexcept {
        for (VType t : locals) {
            if (t.tag == VTag::UninitializedThis) return true;
        }
        return false;
    }

    bool decode_smt(const std::vector<VType>& init_locals,
                    std::vector<DecodedSmtFrame>& frames,
                    std::vector<int32_t>& pc_to_smt) {
        pc_to_smt.assign(code_.bytecode.size(), -1);
        const auto& smt = code_.stack_map_table;
        if (smt.empty()) return true;
        if (smt.size() < 2) return fail(0, "truncated StackMapTable header");

        const uint8_t* data = smt.data();
        const size_t len = smt.size();
        uint16_t num_entries = rd_u2(data);
        size_t pos = 2;
        frames.reserve(num_entries);

        std::vector<VType> prev_locals = init_locals;
        uint32_t cur_pc = 0;

        for (uint16_t i = 0; i < num_entries; ++i) {
            if (pos >= len) return fail(cur_pc, "truncated StackMapTable frame entry");
            uint8_t ft = data[pos++];
            uint32_t offset_delta = 0;
            std::vector<VType> cur_locals;
            std::vector<VType> cur_stack;

            auto advance_pc = [&](uint32_t delta) -> bool {
                uint32_t next = (i == 0) ? delta : (cur_pc + 1u + delta);
                if (next >= code_.bytecode.size()) {
                    return fail(cur_pc, "StackMapTable frame offset " + std::to_string(next) +
                                        " out of bounds");
                }
                if (!is_insn_[next]) {
                    return fail(next, "StackMapTable frame offset is not an instruction boundary");
                }
                cur_pc = next;
                return true;
            };

            if (ft <= 63) { // same_frame
                offset_delta = ft;
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
            } else if (ft <= 127) { // same_locals_1_stack_item_frame
                offset_delta = static_cast<uint32_t>(ft - 64);
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
                if (!decode_vti(data, len, pos, static_cast<uint16_t>(cur_pc), cur_stack)) return false;
            } else if (ft == 247) { // same_locals_1_stack_item_frame_extended
                if (pos + 2 > len) return fail(cur_pc, "truncated StackMapTable frame 247");
                offset_delta = rd_u2(data + pos); pos += 2;
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
                if (!decode_vti(data, len, pos, static_cast<uint16_t>(cur_pc), cur_stack)) return false;
            } else if (ft >= 248 && ft <= 250) { // chop_frame
                if (pos + 2 > len) return fail(cur_pc, "truncated StackMapTable chop_frame");
                offset_delta = rd_u2(data + pos); pos += 2;
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
                int k = 251 - ft;
                for (int c = 0; c < k; ++c) {
                    if (cur_locals.empty()) {
                        return fail(cur_pc, "StackMapTable chop_frame underflows locals");
                    }
                    if (cur_locals.size() >= 2 &&
                        cur_locals.back().tag == VTag::Top &&
                        is_cat2(cur_locals[cur_locals.size() - 2])) {
                        cur_locals.pop_back();
                        cur_locals.pop_back();
                    } else {
                        cur_locals.pop_back();
                    }
                }
            } else if (ft == 251) { // same_frame_extended
                if (pos + 2 > len) return fail(cur_pc, "truncated StackMapTable frame 251");
                offset_delta = rd_u2(data + pos); pos += 2;
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
            } else if (ft >= 252 && ft <= 254) { // append_frame
                if (pos + 2 > len) return fail(cur_pc, "truncated StackMapTable append_frame");
                offset_delta = rd_u2(data + pos); pos += 2;
                if (!advance_pc(offset_delta)) return false;
                cur_locals = prev_locals;
                int k = ft - 251;
                for (int c = 0; c < k; ++c) {
                    if (!decode_vti(data, len, pos, static_cast<uint16_t>(cur_pc), cur_locals)) return false;
                }
            } else if (ft == 255) { // full_frame
                if (pos + 4 > len) return fail(cur_pc, "truncated StackMapTable full_frame");
                offset_delta = rd_u2(data + pos); pos += 2;
                uint16_t nloc = rd_u2(data + pos); pos += 2;
                if (!advance_pc(offset_delta)) return false;
                cur_locals.reserve(nloc);
                for (uint16_t c = 0; c < nloc; ++c) {
                    if (!decode_vti(data, len, pos, static_cast<uint16_t>(cur_pc), cur_locals)) return false;
                }
                if (pos + 2 > len) return fail(cur_pc, "truncated StackMapTable full_frame stack count");
                uint16_t nstk = rd_u2(data + pos); pos += 2;
                cur_stack.reserve(nstk);
                for (uint16_t c = 0; c < nstk; ++c) {
                    if (!decode_vti(data, len, pos, static_cast<uint16_t>(cur_pc), cur_stack)) return false;
                }
            } else {
                return fail(cur_pc, "reserved StackMapTable frame_type " + std::to_string(ft));
            }

            if (cur_locals.size() > code_.max_locals) {
                return fail(cur_pc, "StackMapTable frame locals exceed max_locals (" +
                                    std::to_string(cur_locals.size()) + " > " +
                                    std::to_string(code_.max_locals) + ")");
            }
            if (cur_stack.size() > code_.max_stack) {
                return fail(cur_pc, "StackMapTable frame stack exceeds max_stack (" +
                                    std::to_string(cur_stack.size()) + " > " +
                                    std::to_string(code_.max_stack) + ")");
            }

            DecodedSmtFrame df;
            df.pc = static_cast<uint16_t>(cur_pc);
            df.locals = cur_locals;
            df.stack = std::move(cur_stack);
            df.flag_this_uninit = is_init_ && has_uninit_this(df.locals);
            pc_to_smt[cur_pc] = static_cast<int32_t>(frames.size());
            frames.push_back(std::move(df));
            prev_locals = std::move(cur_locals);
        }

        if (pos != len) {
            return fail(cur_pc, "trailing bytes in StackMapTable (" +
                                std::to_string(len - pos) + " extra)");
        }
        return true;
    }

    // Check `from` frame is assignable to `to` StackMapTable frame (JVMS §4.10.1.4).
    bool check_frame_assignable(size_t src_pc, const std::vector<VType>& from_locals,
                                const std::vector<VType>& from_stack, bool from_uninit,
                                const DecodedSmtFrame& to, const char* ctx) {
        if (from_stack.size() != to.stack.size()) {
            return fail(src_pc, std::string("inconsistent stack height for ") + ctx +
                                " pc=" + std::to_string(to.pc) + " (got " +
                                std::to_string(from_stack.size()) + ", expected " +
                                std::to_string(to.stack.size()) + ")");
        }
        for (size_t i = 0; i < from_stack.size(); ++i) {
            if (!tt_.is_vtype_assignable(from_stack[i], to.stack[i])) {
                return fail(src_pc, std::string("incompatible stack[") + std::to_string(i) +
                                    "] for " + ctx + " pc=" + std::to_string(to.pc) + " (got " +
                                    tt_.format_vtype(from_stack[i]) + ", expected " +
                                    tt_.format_vtype(to.stack[i]) + ")");
            }
        }
        for (size_t i = 0; i < to.locals.size(); ++i) {
            VType fv = (i < from_locals.size()) ? from_locals[i] : VType::top();
            if (!tt_.is_vtype_assignable(fv, to.locals[i])) {
                return fail(src_pc, std::string("incompatible local[") + std::to_string(i) +
                                    "] for " + ctx + " pc=" + std::to_string(to.pc) + " (got " +
                                    tt_.format_vtype(fv) + ", expected " +
                                    tt_.format_vtype(to.locals[i]) + ")");
            }
        }
        if (from_uninit && !to.flag_this_uninit) {
            return fail(src_pc, std::string("flagThisUninit mismatch for ") + ctx +
                                " pc=" + std::to_string(to.pc));
        }
        return true;
    }

    void load_smt_into(const DecodedSmtFrame& df, Frame& f) const {
        f.locals.assign(code_.max_locals, VType::top());
        for (size_t i = 0; i < df.locals.size(); ++i) {
            f.locals[i] = df.locals[i];
        }
        f.stack = df.stack;
        f.flag_this_uninit = df.flag_this_uninit;
    }

    // -----------------------------------------------------------------------
    // Single-pass instruction transfer helper (shared by SMT & inference modes)
    // -----------------------------------------------------------------------
    struct StepResult {
        bool ok = true;
        bool falls_through = true;
        bool is_jsr = false;
        bool is_ret = false;
        bool locals_mutated = false;
        bool flag_mutated = false;
        int32_t written_local = -1;
        bool written_cat2 = false;
        uint16_t ret_sub_pc = 0;
        uint16_t next_pc = 0;
    };

    bool pop_1(size_t pc, Frame& f, VType& out) {
        if (f.stack.empty()) return fail(pc, "operand stack underflow");
        out = f.stack.back();
        f.stack.pop_back();
        if (out.tag == VTag::Top) return fail(pc, "attempted to pop upper half of category-2 value");
        return true;
    }

    bool pop_2(size_t pc, Frame& f, VTag expected) {
        if (f.stack.size() < 2) return fail(pc, "operand stack underflow (category-2)");
        VType hi = f.stack.back();
        VType lo = f.stack[f.stack.size() - 2];
        f.stack.resize(f.stack.size() - 2);
        if (hi.tag != VTag::Top || lo.tag != expected) {
            return fail(pc, "expected " + std::string(expected == VTag::Long ? "long" : "double") +
                            " on stack, got " + tt_.format_vtype(lo));
        }
        return true;
    }

    bool pop_tag(size_t pc, Frame& f, VTag expected) {
        if (expected == VTag::Long || expected == VTag::Double) {
            return pop_2(pc, f, expected);
        }
        VType v;
        if (!pop_1(pc, f, v)) return false;
        if (v.tag != expected) {
            return fail(pc, "expected " + tt_.format_vtype({expected, 0}) +
                            " on stack, got " + tt_.format_vtype(v));
        }
        return true;
    }

    bool pop_ref(size_t pc, Frame& f, VType& out) {
        if (!pop_1(pc, f, out)) return false;
        if (!is_ref(out)) {
            return fail(pc, "expected reference on stack, got " + tt_.format_vtype(out));
        }
        return true;
    }

    bool pop_vtype(size_t pc, Frame& f, VType expected, const char* what) {
        if (is_cat2(expected)) return pop_2(pc, f, expected.tag);
        VType v;
        if (!pop_1(pc, f, v)) return false;
        if (!tt_.is_vtype_assignable(v, expected)) {
            return fail(pc, std::string(what) + " type mismatch: got " +
                            tt_.format_vtype(v) + ", expected " + tt_.format_vtype(expected));
        }
        return true;
    }

    bool push_1(size_t pc, Frame& f, VType v) {
        if (f.stack.size() + 1 > code_.max_stack) {
            return fail(pc, "operand stack overflow (exceeds max_stack=" +
                            std::to_string(code_.max_stack) + ")");
        }
        f.stack.push_back(v);
        return true;
    }

    bool push_vtype(size_t pc, Frame& f, VType v) {
        if (is_cat2(v)) {
            if (f.stack.size() + 2 > code_.max_stack) {
                return fail(pc, "operand stack overflow (exceeds max_stack=" +
                                std::to_string(code_.max_stack) + ")");
            }
            f.stack.push_back(v);
            f.stack.push_back(VType::top());
            return true;
        }
        return push_1(pc, f, v);
    }

    bool load_local_1(size_t pc, const Frame& f, uint16_t idx, VTag expected, VType& out) {
        if (idx >= code_.max_locals) {
            return fail(pc, "local index " + std::to_string(idx) + " >= max_locals");
        }
        out = f.locals[idx];
        if (out.tag != expected) {
            return fail(pc, "local[" + std::to_string(idx) + "] expected " +
                            tt_.format_vtype({expected, 0}) + ", got " + tt_.format_vtype(out));
        }
        return true;
    }

    bool load_local_ref(size_t pc, const Frame& f, uint16_t idx, VType& out) {
        if (idx >= code_.max_locals) {
            return fail(pc, "local index " + std::to_string(idx) + " >= max_locals");
        }
        out = f.locals[idx];
        if (!is_ref(out)) {
            return fail(pc, "local[" + std::to_string(idx) + "] expected reference, got " +
                            tt_.format_vtype(out));
        }
        return true;
    }

    bool load_local_2(size_t pc, const Frame& f, uint16_t idx, VTag expected) {
        if (static_cast<uint32_t>(idx) + 1 >= code_.max_locals) {
            return fail(pc, "category-2 local index " + std::to_string(idx) + " out of bounds");
        }
        if (f.locals[idx].tag != expected || f.locals[idx + 1].tag != VTag::Top) {
            return fail(pc, "local[" + std::to_string(idx) + "] expected " +
                            tt_.format_vtype({expected, 0}) + ", got (" +
                            tt_.format_vtype(f.locals[idx]) + ", " +
                            tt_.format_vtype(f.locals[idx + 1]) + ")");
        }
        return true;
    }

    bool store_local_1(size_t pc, Frame& f, uint16_t idx, VType v, StepResult& sr) {
        if (idx >= code_.max_locals) {
            return fail(pc, "local index " + std::to_string(idx) + " >= max_locals");
        }
        if (idx > 0 && is_cat2(f.locals[idx - 1])) {
            f.locals[idx - 1] = VType::top();
        }
        f.locals[idx] = v;
        sr.locals_mutated = true;
        sr.written_local = idx;
        sr.written_cat2 = false;
        return true;
    }

    bool store_local_2(size_t pc, Frame& f, uint16_t idx, VType v, StepResult& sr) {
        if (static_cast<uint32_t>(idx) + 1 >= code_.max_locals) {
            return fail(pc, "category-2 local index " + std::to_string(idx) + " out of bounds");
        }
        if (idx > 0 && is_cat2(f.locals[idx - 1])) {
            f.locals[idx - 1] = VType::top();
        }
        f.locals[idx] = v;
        f.locals[idx + 1] = VType::top();
        sr.locals_mutated = true;
        sr.written_local = idx;
        sr.written_cat2 = true;
        return true;
    }

    bool check_array_type(size_t pc, VType arr, std::string_view expected_arr,
                          std::string_view alt_arr = {}) {
        if (arr.tag == VTag::Null) return true;
        if (arr.tag == VTag::Object) {
            std::string_view n = tt_.name_of(arr.payload);
            if (n == expected_arr || (!alt_arr.empty() && n == alt_arr)) return true;
        }
        return fail(pc, "expected array " + std::string(expected_arr) +
                        ", got " + tt_.format_vtype(arr));
    }

    bool check_ldc(size_t pc, uint16_t idx, bool is_wide2, Frame& f) {
        if (idx == 0 || idx >= cls_.cp.size()) {
            return fail(pc, "ldc constant pool index " + std::to_string(idx) + " out of bounds");
        }
        const CpEntry& e = cls_.cp[idx];
        if (!is_wide2) {
            switch (e.tag) {
                case CP_INTEGER: return push_1(pc, f, VType::v_int());
                case CP_FLOAT:   return push_1(pc, f, VType::v_float());
                case CP_STRING:
                    if (!(e.idx1 > 0 && e.idx1 < cls_.cp.size() && cls_.cp[e.idx1].tag == CP_UTF8)) {
                        return fail(pc, "invalid CP_STRING in ldc");
                    }
                    return push_1(pc, f, VType::obj(TID_STRING));
                case CP_CLASS:
                    if (cls_.major_version < 49) return fail(pc, "ldc Class requires classfile >= 49");
                    if (tt_.cp_class_tid(idx) == TID_INVALID) return fail(pc, "invalid CP_CLASS in ldc");
                    return push_1(pc, f, VType::obj(TID_CLASS));
                case CP_METHOD_TYPE: {
                    if (cls_.major_version < 51) return fail(pc, "ldc MethodType requires classfile >= 51");
                    VType mret; bool mvoid = false; uint32_t pw = 0;
                    if (!parse_method_desc(cp_utf8_sv(cls_, e.idx1), tt_, call_params_, mret, mvoid, pw)) {
                        return fail(pc, "invalid CP_METHOD_TYPE descriptor in ldc");
                    }
                    return push_1(pc, f, VType::obj(TID_METHOD_TYPE));
                }
                case CP_METHOD_HANDLE: {
                    if (cls_.major_version < 51) return fail(pc, "ldc MethodHandle requires classfile >= 51");
                    if (e.ref_kind < 1 || e.ref_kind > 9) return fail(pc, "invalid CP_METHOD_HANDLE ref_kind");
                    MemberRefSv mr;
                    if (!read_member_ref(cls_, tt_, e.idx1, mr)) {
                        return fail(pc, "invalid CP_METHOD_HANDLE reference_index");
                    }
                    bool tag_ok = false;
                    if (e.ref_kind <= 4) tag_ok = (mr.tag == CP_FIELDREF);
                    else if (e.ref_kind == 5 || e.ref_kind == 8) tag_ok = (mr.tag == CP_METHODREF);
                    else if (e.ref_kind == 6 || e.ref_kind == 7) {
                        tag_ok = (mr.tag == CP_METHODREF ||
                                  (cls_.major_version >= 52 && mr.tag == CP_INTERFACE_METHODREF));
                    } else if (e.ref_kind == 9) tag_ok = (mr.tag == CP_INTERFACE_METHODREF);
                    if (!tag_ok) return fail(pc, "CP_METHOD_HANDLE ref_kind/tag mismatch");
                    return push_1(pc, f, VType::obj(TID_METHOD_HANDLE));
                }
                case CP_DYNAMIC: {
                    if (cls_.major_version < 55) return fail(pc, "ldc Dynamic requires classfile >= 55");
                    if (e.idx1 >= cls_.bootstrap_methods.size()) {
                        return fail(pc, "ldc CP_DYNAMIC bootstrap method index out of bounds");
                    }
                    if (e.idx2 == 0 || e.idx2 >= cls_.cp.size() || cls_.cp[e.idx2].tag != CP_NAME_AND_TYPE) {
                        return fail(pc, "invalid CP_DYNAMIC NameAndType");
                    }
                    std::string_view desc = cp_utf8_sv(cls_, cls_.cp[e.idx2].idx2);
                    VType vt;
                    if (!parse_field_desc(desc, tt_, vt) || is_cat2(vt)) {
                        return fail(pc, "ldc CP_DYNAMIC must have category-1 field descriptor");
                    }
                    return push_1(pc, f, vt);
                }
                default:
                    return fail(pc, "illegal CP tag " + std::to_string(e.tag) + " for ldc");
            }
        } else {
            switch (e.tag) {
                case CP_LONG:   return push_vtype(pc, f, VType::v_long());
                case CP_DOUBLE: return push_vtype(pc, f, VType::v_double());
                case CP_DYNAMIC: {
                    if (cls_.major_version < 55) return fail(pc, "ldc2_w Dynamic requires classfile >= 55");
                    if (e.idx1 >= cls_.bootstrap_methods.size()) {
                        return fail(pc, "ldc2_w CP_DYNAMIC bootstrap method index out of bounds");
                    }
                    if (e.idx2 == 0 || e.idx2 >= cls_.cp.size() || cls_.cp[e.idx2].tag != CP_NAME_AND_TYPE) {
                        return fail(pc, "invalid CP_DYNAMIC NameAndType");
                    }
                    std::string_view desc = cp_utf8_sv(cls_, cls_.cp[e.idx2].idx2);
                    VType vt;
                    if (!parse_field_desc(desc, tt_, vt) || !is_cat2(vt)) {
                        return fail(pc, "ldc2_w CP_DYNAMIC must have category-2 field descriptor");
                    }
                    return push_vtype(pc, f, vt);
                }
                default:
                    return fail(pc, "illegal CP tag " + std::to_string(e.tag) + " for ldc2_w");
            }
        }
    }

    bool cls_declares_instance_field(std::string_view name, std::string_view desc) const noexcept {
        for (const auto& fd : cls_.fields) {
            if (!(fd.access_flags & ACC_STATIC) && fd.name == name && fd.descriptor == desc) {
                return true;
            }
        }
        return false;
    }

    static bool is_valid_2word(VType lo, VType hi) noexcept {
        return is_cat2_pair(lo, hi) || (is_cat1(lo) && is_cat1(hi));
    }

    void replace_vtype(Frame& f, VType from, VType to, StepResult& sr) noexcept {
        for (auto& lv : f.locals) {
            if (lv == from) { lv = to; sr.locals_mutated = true; }
        }
        for (auto& sv : f.stack) {
            if (sv == from) sv = to;
        }
    }

    StepResult step_insn(uint16_t pc, Frame& f, std::vector<uint16_t>& targets) {
        StepResult sr;
        targets.clear();
        const uint8_t* bc = code_.bytecode.data();
        uint8_t op = bc[pc];
        size_t len = 1;

        switch (op) {
            case 0x00: break; // nop
            case 0x01: sr.ok = push_1(pc, f, VType::v_null()); break; // aconst_null
            case 0x02: case 0x03: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: // iconst_*
                sr.ok = push_1(pc, f, VType::v_int()); break;
            case 0x09: case 0x0A: // lconst_*
                sr.ok = push_vtype(pc, f, VType::v_long()); break;
            case 0x0B: case 0x0C: case 0x0D: // fconst_*
                sr.ok = push_1(pc, f, VType::v_float()); break;
            case 0x0E: case 0x0F: // dconst_*
                sr.ok = push_vtype(pc, f, VType::v_double()); break;
            case 0x10: len = 2; sr.ok = push_1(pc, f, VType::v_int()); break; // bipush
            case 0x11: len = 3; sr.ok = push_1(pc, f, VType::v_int()); break; // sipush
            case 0x12: len = 2; sr.ok = check_ldc(pc, bc[pc + 1], false, f); break;
            case 0x13: len = 3; sr.ok = check_ldc(pc, rd_u2(bc + pc + 1), false, f); break;
            case 0x14: len = 3; sr.ok = check_ldc(pc, rd_u2(bc + pc + 1), true, f); break;

            case 0x15: { len = 2; VType v; sr.ok = load_local_1(pc, f, bc[pc + 1], VTag::Int, v) && push_1(pc, f, v); break; }
            case 0x16: { len = 2; sr.ok = load_local_2(pc, f, bc[pc + 1], VTag::Long) && push_vtype(pc, f, VType::v_long()); break; }
            case 0x17: { len = 2; VType v; sr.ok = load_local_1(pc, f, bc[pc + 1], VTag::Float, v) && push_1(pc, f, v); break; }
            case 0x18: { len = 2; sr.ok = load_local_2(pc, f, bc[pc + 1], VTag::Double) && push_vtype(pc, f, VType::v_double()); break; }
            case 0x19: { len = 2; VType v; sr.ok = load_local_ref(pc, f, bc[pc + 1], v) && push_1(pc, f, v); break; }

            case 0x1A: case 0x1B: case 0x1C: case 0x1D: { VType v; sr.ok = load_local_1(pc, f, op - 0x1A, VTag::Int, v) && push_1(pc, f, v); break; }
            case 0x1E: case 0x1F: case 0x20: case 0x21: { sr.ok = load_local_2(pc, f, op - 0x1E, VTag::Long) && push_vtype(pc, f, VType::v_long()); break; }
            case 0x22: case 0x23: case 0x24: case 0x25: { VType v; sr.ok = load_local_1(pc, f, op - 0x22, VTag::Float, v) && push_1(pc, f, v); break; }
            case 0x26: case 0x27: case 0x28: case 0x29: { sr.ok = load_local_2(pc, f, op - 0x26, VTag::Double) && push_vtype(pc, f, VType::v_double()); break; }
            case 0x2A: case 0x2B: case 0x2C: case 0x2D: { VType v; sr.ok = load_local_ref(pc, f, op - 0x2A, v) && push_1(pc, f, v); break; }

            case 0x2E: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[I") && push_1(pc, f, VType::v_int()); break; }
            case 0x2F: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[J") && push_vtype(pc, f, VType::v_long()); break; }
            case 0x30: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[F") && push_1(pc, f, VType::v_float()); break; }
            case 0x31: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[D") && push_vtype(pc, f, VType::v_double()); break; }
            case 0x32: { // aaload
                VType a;
                if (!pop_tag(pc, f, VTag::Int) || !pop_ref(pc, f, a)) { sr.ok = false; break; }
                if (a.tag == VTag::Null) {
                    sr.ok = push_1(pc, f, VType::v_null());
                } else if (a.tag == VTag::Object) {
                    std::string_view n = tt_.name_of(a.payload);
                    if (n.size() >= 3 && n[0] == '[' && n[1] == 'L' && n.back() == ';') {
                        sr.ok = push_1(pc, f, VType::obj(tt_.intern_borrowed(n.substr(2, n.size() - 3))));
                    } else if (n.size() >= 2 && n[0] == '[' && n[1] == '[') {
                        sr.ok = push_1(pc, f, VType::obj(tt_.intern_borrowed(n.substr(1))));
                    } else {
                        sr.ok = fail(pc, "aaload requires reference array, got " + std::string(n));
                    }
                } else {
                    sr.ok = fail(pc, "aaload requires initialized reference array, got " + tt_.format_vtype(a));
                }
                break;
            }
            case 0x33: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[B", "[Z") && push_1(pc, f, VType::v_int()); break; }
            case 0x34: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[C") && push_1(pc, f, VType::v_int()); break; }
            case 0x35: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[S") && push_1(pc, f, VType::v_int()); break; }

            case 0x36: { len = 2; sr.ok = pop_tag(pc, f, VTag::Int) && store_local_1(pc, f, bc[pc + 1], VType::v_int(), sr); break; }
            case 0x37: { len = 2; sr.ok = pop_tag(pc, f, VTag::Long) && store_local_2(pc, f, bc[pc + 1], VType::v_long(), sr); break; }
            case 0x38: { len = 2; sr.ok = pop_tag(pc, f, VTag::Float) && store_local_1(pc, f, bc[pc + 1], VType::v_float(), sr); break; }
            case 0x39: { len = 2; sr.ok = pop_tag(pc, f, VTag::Double) && store_local_2(pc, f, bc[pc + 1], VType::v_double(), sr); break; }
            case 0x3A: { // astore (accepts ref or v<=50 returnAddress)
                len = 2;
                VType v;
                if (!pop_1(pc, f, v)) { sr.ok = false; break; }
                if (!is_ref(v) && v.tag != VTag::ReturnAddress) {
                    sr.ok = fail(pc, "astore expected reference, got " + tt_.format_vtype(v));
                    break;
                }
                sr.ok = store_local_1(pc, f, bc[pc + 1], v, sr);
                break;
            }
            case 0x3B: case 0x3C: case 0x3D: case 0x3E: { sr.ok = pop_tag(pc, f, VTag::Int) && store_local_1(pc, f, op - 0x3B, VType::v_int(), sr); break; }
            case 0x3F: case 0x40: case 0x41: case 0x42: { sr.ok = pop_tag(pc, f, VTag::Long) && store_local_2(pc, f, op - 0x3F, VType::v_long(), sr); break; }
            case 0x43: case 0x44: case 0x45: case 0x46: { sr.ok = pop_tag(pc, f, VTag::Float) && store_local_1(pc, f, op - 0x43, VType::v_float(), sr); break; }
            case 0x47: case 0x48: case 0x49: case 0x4A: { sr.ok = pop_tag(pc, f, VTag::Double) && store_local_2(pc, f, op - 0x47, VType::v_double(), sr); break; }
            case 0x4B: case 0x4C: case 0x4D: case 0x4E: {
                VType v;
                if (!pop_1(pc, f, v)) { sr.ok = false; break; }
                if (!is_ref(v) && v.tag != VTag::ReturnAddress) {
                    sr.ok = fail(pc, "astore expected reference, got " + tt_.format_vtype(v));
                    break;
                }
                sr.ok = store_local_1(pc, f, op - 0x4B, v, sr);
                break;
            }

            case 0x4F: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[I"); break; }
            case 0x50: { VType a; sr.ok = pop_tag(pc, f, VTag::Long) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[J"); break; }
            case 0x51: { VType a; sr.ok = pop_tag(pc, f, VTag::Float) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[F"); break; }
            case 0x52: { VType a; sr.ok = pop_tag(pc, f, VTag::Double) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[D"); break; }
            case 0x53: { // aastore (covariant per JVMS §4.10.1.9)
                VType val, arr;
                if (!pop_1(pc, f, val)) { sr.ok = false; break; }
                if (!is_init_ref(val)) {
                    sr.ok = fail(pc, "aastore value must be initialized reference or null, got " + tt_.format_vtype(val));
                    break;
                }
                if (!pop_tag(pc, f, VTag::Int) || !pop_ref(pc, f, arr)) { sr.ok = false; break; }
                if (arr.tag == VTag::Null) break;
                if (arr.tag == VTag::Object) {
                    std::string_view n = tt_.name_of(arr.payload);
                    if (n.size() >= 2 && n[0] == '[' && (n[1] == 'L' || n[1] == '[')) break;
                }
                sr.ok = fail(pc, "aastore requires reference array, got " + tt_.format_vtype(arr));
                break;
            }
            case 0x54: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[B", "[Z"); break; }
            case 0x55: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[C"); break; }
            case 0x56: { VType a; sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int) && pop_ref(pc, f, a) && check_array_type(pc, a, "[S"); break; }

            case 0x57: { // pop
                if (f.stack.empty() || !is_cat1(f.stack.back())) {
                    sr.ok = fail(pc, "pop requires category-1 value on stack");
                } else {
                    f.stack.pop_back();
                }
                break;
            }
            case 0x58: { // pop2
                size_t sz = f.stack.size();
                if (sz < 2 || !is_valid_2word(f.stack[sz - 2], f.stack[sz - 1])) {
                    sr.ok = fail(pc, "pop2 requires two category-1 or one category-2 value");
                } else {
                    f.stack.resize(sz - 2);
                }
                break;
            }
            case 0x59: { // dup
                if (f.stack.empty() || !is_cat1(f.stack.back())) {
                    sr.ok = fail(pc, "dup requires category-1 value on stack");
                } else {
                    sr.ok = push_1(pc, f, f.stack.back());
                }
                break;
            }
            case 0x5A: { // dup_x1
                size_t sz = f.stack.size();
                if (sz < 2 || !is_cat1(f.stack[sz - 1]) || !is_cat1(f.stack[sz - 2])) {
                    sr.ok = fail(pc, "dup_x1 requires two category-1 values");
                } else if (sz + 1 > code_.max_stack) {
                    sr.ok = fail(pc, "operand stack overflow on dup_x1");
                } else {
                    VType v1 = f.stack[sz - 1];
                    f.stack.insert(f.stack.end() - 2, v1);
                }
                break;
            }
            case 0x5B: { // dup_x2
                size_t sz = f.stack.size();
                if (sz < 3 || !is_cat1(f.stack[sz - 1]) || !is_valid_2word(f.stack[sz - 3], f.stack[sz - 2])) {
                    sr.ok = fail(pc, "dup_x2 invalid stack operands");
                } else if (sz + 1 > code_.max_stack) {
                    sr.ok = fail(pc, "operand stack overflow on dup_x2");
                } else {
                    VType v1 = f.stack[sz - 1];
                    f.stack.insert(f.stack.end() - 3, v1);
                }
                break;
            }
            case 0x5C: { // dup2
                size_t sz = f.stack.size();
                if (sz < 2 || !is_valid_2word(f.stack[sz - 2], f.stack[sz - 1])) {
                    sr.ok = fail(pc, "dup2 invalid stack operands");
                } else if (sz + 2 > code_.max_stack) {
                    sr.ok = fail(pc, "operand stack overflow on dup2");
                } else {
                    VType lo = f.stack[sz - 2], hi = f.stack[sz - 1];
                    f.stack.push_back(lo);
                    f.stack.push_back(hi);
                }
                break;
            }
            case 0x5D: { // dup2_x1
                size_t sz = f.stack.size();
                if (sz < 3 || !is_valid_2word(f.stack[sz - 2], f.stack[sz - 1]) || !is_cat1(f.stack[sz - 3])) {
                    sr.ok = fail(pc, "dup2_x1 invalid stack operands");
                } else if (sz + 2 > code_.max_stack) {
                    sr.ok = fail(pc, "operand stack overflow on dup2_x1");
                } else {
                    VType lo = f.stack[sz - 2], hi = f.stack[sz - 1];
                    VType ins[2] = {lo, hi};
                    f.stack.insert(f.stack.end() - 3, ins, ins + 2);
                }
                break;
            }
            case 0x5E: { // dup2_x2
                size_t sz = f.stack.size();
                if (sz < 4 || !is_valid_2word(f.stack[sz - 2], f.stack[sz - 1]) ||
                    !is_valid_2word(f.stack[sz - 4], f.stack[sz - 3])) {
                    sr.ok = fail(pc, "dup2_x2 invalid stack operands");
                } else if (sz + 2 > code_.max_stack) {
                    sr.ok = fail(pc, "operand stack overflow on dup2_x2");
                } else {
                    VType lo = f.stack[sz - 2], hi = f.stack[sz - 1];
                    VType ins[2] = {lo, hi};
                    f.stack.insert(f.stack.end() - 4, ins, ins + 2);
                }
                break;
            }
            case 0x5F: { // swap
                size_t sz = f.stack.size();
                if (sz < 2 || !is_cat1(f.stack[sz - 1]) || !is_cat1(f.stack[sz - 2])) {
                    sr.ok = fail(pc, "swap requires two category-1 values");
                } else {
                    std::swap(f.stack[sz - 1], f.stack[sz - 2]);
                }
                break;
            }

            // Arithmetic / bitwise / shifts
            case 0x60: case 0x64: case 0x68: case 0x6C: case 0x70:
            case 0x78: case 0x7A: case 0x7C: case 0x7E: case 0x80: case 0x82: // int binop
                sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int) && push_1(pc, f, VType::v_int()); break;
            case 0x61: case 0x65: case 0x69: case 0x6D: case 0x71:
            case 0x7F: case 0x81: case 0x83: // long binop
                sr.ok = pop_tag(pc, f, VTag::Long) && pop_tag(pc, f, VTag::Long) && push_vtype(pc, f, VType::v_long()); break;
            case 0x79: case 0x7B: case 0x7D: // lshl, lshr, lushr
                sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Long) && push_vtype(pc, f, VType::v_long()); break;
            case 0x62: case 0x66: case 0x6A: case 0x6E: case 0x72: // float binop
                sr.ok = pop_tag(pc, f, VTag::Float) && pop_tag(pc, f, VTag::Float) && push_1(pc, f, VType::v_float()); break;
            case 0x63: case 0x67: case 0x6B: case 0x6F: case 0x73: // double binop
                sr.ok = pop_tag(pc, f, VTag::Double) && pop_tag(pc, f, VTag::Double) && push_vtype(pc, f, VType::v_double()); break;
            case 0x74: sr.ok = pop_tag(pc, f, VTag::Int) && push_1(pc, f, VType::v_int()); break;
            case 0x75: sr.ok = pop_tag(pc, f, VTag::Long) && push_vtype(pc, f, VType::v_long()); break;
            case 0x76: sr.ok = pop_tag(pc, f, VTag::Float) && push_1(pc, f, VType::v_float()); break;
            case 0x77: sr.ok = pop_tag(pc, f, VTag::Double) && push_vtype(pc, f, VType::v_double()); break;
            case 0x84: { // iinc
                len = 3;
                uint16_t idx = bc[pc + 1];
                VType v;
                sr.ok = load_local_1(pc, f, idx, VTag::Int, v);
                break;
            }

            // Conversions
            case 0x85: sr.ok = pop_tag(pc, f, VTag::Int) && push_vtype(pc, f, VType::v_long()); break;
            case 0x86: sr.ok = pop_tag(pc, f, VTag::Int) && push_1(pc, f, VType::v_float()); break;
            case 0x87: sr.ok = pop_tag(pc, f, VTag::Int) && push_vtype(pc, f, VType::v_double()); break;
            case 0x88: sr.ok = pop_tag(pc, f, VTag::Long) && push_1(pc, f, VType::v_int()); break;
            case 0x89: sr.ok = pop_tag(pc, f, VTag::Long) && push_1(pc, f, VType::v_float()); break;
            case 0x8A: sr.ok = pop_tag(pc, f, VTag::Long) && push_vtype(pc, f, VType::v_double()); break;
            case 0x8B: sr.ok = pop_tag(pc, f, VTag::Float) && push_1(pc, f, VType::v_int()); break;
            case 0x8C: sr.ok = pop_tag(pc, f, VTag::Float) && push_vtype(pc, f, VType::v_long()); break;
            case 0x8D: sr.ok = pop_tag(pc, f, VTag::Float) && push_vtype(pc, f, VType::v_double()); break;
            case 0x8E: sr.ok = pop_tag(pc, f, VTag::Double) && push_1(pc, f, VType::v_int()); break;
            case 0x8F: sr.ok = pop_tag(pc, f, VTag::Double) && push_vtype(pc, f, VType::v_long()); break;
            case 0x90: sr.ok = pop_tag(pc, f, VTag::Double) && push_1(pc, f, VType::v_float()); break;
            case 0x91: case 0x92: case 0x93:
                sr.ok = pop_tag(pc, f, VTag::Int) && push_1(pc, f, VType::v_int()); break;

            // Comparisons
            case 0x94: sr.ok = pop_tag(pc, f, VTag::Long) && pop_tag(pc, f, VTag::Long) && push_1(pc, f, VType::v_int()); break;
            case 0x95: case 0x96: sr.ok = pop_tag(pc, f, VTag::Float) && pop_tag(pc, f, VTag::Float) && push_1(pc, f, VType::v_int()); break;
            case 0x97: case 0x98: sr.ok = pop_tag(pc, f, VTag::Double) && pop_tag(pc, f, VTag::Double) && push_1(pc, f, VType::v_int()); break;

            // Conditional & unconditional branches
            case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E:
                len = 3;
                sr.ok = pop_tag(pc, f, VTag::Int);
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1)));
                break;
            case 0x9F: case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4:
                len = 3;
                sr.ok = pop_tag(pc, f, VTag::Int) && pop_tag(pc, f, VTag::Int);
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1)));
                break;
            case 0xA5: case 0xA6: {
                len = 3;
                VType a, b;
                sr.ok = pop_ref(pc, f, a) && pop_ref(pc, f, b);
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1)));
                break;
            }
            case 0xA7: // goto
                len = 3;
                sr.falls_through = false;
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1)));
                break;
            case 0xA8: { // jsr
                len = 3;
                uint16_t sub = static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1));
                sr.ok = push_1(pc, f, VType::ret_addr(sub));
                sr.falls_through = false;
                sr.is_jsr = true;
                targets.push_back(sub);
                break;
            }
            case 0xA9: { // ret
                len = 2;
                VType v;
                if (!load_local_1(pc, f, bc[pc + 1], VTag::ReturnAddress, v)) { sr.ok = false; break; }
                sr.falls_through = false;
                sr.is_ret = true;
                sr.ret_sub_pc = static_cast<uint16_t>(v.payload);
                break;
            }
            case 0xAA: { // tableswitch
                size_t pad = (4 - ((pc + 1) & 3)) & 3;
                const uint8_t* p = bc + pc + 1 + pad;
                int32_t def_off = rd_s4(p);
                int32_t low = rd_s4(p + 4);
                int32_t high = rd_s4(p + 8);
                uint64_t count = static_cast<uint64_t>(static_cast<int64_t>(high) - static_cast<int64_t>(low)) + 1;
                len = 1 + pad + 12 + static_cast<size_t>(count * 4);
                sr.ok = pop_tag(pc, f, VTag::Int);
                sr.falls_through = false;
                targets.reserve(static_cast<size_t>(count + 1));
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + def_off));
                for (uint64_t i = 0; i < count; ++i) {
                    targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s4(p + 12 + i * 4)));
                }
                break;
            }
            case 0xAB: { // lookupswitch
                size_t pad = (4 - ((pc + 1) & 3)) & 3;
                const uint8_t* p = bc + pc + 1 + pad;
                int32_t def_off = rd_s4(p);
                uint64_t count = static_cast<uint64_t>(rd_s4(p + 4));
                len = 1 + pad + 8 + static_cast<size_t>(count * 8);
                sr.ok = pop_tag(pc, f, VTag::Int);
                sr.falls_through = false;
                targets.reserve(static_cast<size_t>(count + 1));
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + def_off));
                for (uint64_t i = 0; i < count; ++i) {
                    targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s4(p + 12 + i * 8)));
                }
                break;
            }

            // Returns
            case 0xAC:
                sr.falls_through = false;
                if (ret_is_void_ || ret_type_.tag != VTag::Int) sr.ok = fail(pc, "ireturn in non-int method");
                else sr.ok = pop_tag(pc, f, VTag::Int);
                break;
            case 0xAD:
                sr.falls_through = false;
                if (ret_is_void_ || ret_type_.tag != VTag::Long) sr.ok = fail(pc, "lreturn in non-long method");
                else sr.ok = pop_tag(pc, f, VTag::Long);
                break;
            case 0xAE:
                sr.falls_through = false;
                if (ret_is_void_ || ret_type_.tag != VTag::Float) sr.ok = fail(pc, "freturn in non-float method");
                else sr.ok = pop_tag(pc, f, VTag::Float);
                break;
            case 0xAF:
                sr.falls_through = false;
                if (ret_is_void_ || ret_type_.tag != VTag::Double) sr.ok = fail(pc, "dreturn in non-double method");
                else sr.ok = pop_tag(pc, f, VType::v_double().tag);
                break;
            case 0xB0:
                sr.falls_through = false;
                if (ret_is_void_ || ret_type_.tag != VTag::Object) {
                    sr.ok = fail(pc, "areturn in non-reference method");
                } else {
                    sr.ok = pop_vtype(pc, f, ret_type_, "areturn");
                }
                break;
            case 0xB1:
                sr.falls_through = false;
                if (!ret_is_void_) {
                    sr.ok = fail(pc, "return in non-void method");
                } else if (is_init_ && f.flag_this_uninit) {
                    sr.ok = fail(pc, "constructor returns without calling super.<init>() or this.<init>()");
                }
                break;

            // Fields
            case 0xB2: case 0xB3: case 0xB4: case 0xB5: {
                len = 3;
                MemberRefSv mr;
                VType ft;
                if (!read_member_ref(cls_, tt_, rd_u2(bc + pc + 1), mr) || mr.tag != CP_FIELDREF ||
                    !parse_field_desc(mr.desc, tt_, ft) ||
                    tt_.name_of(mr.owner_tid).empty() || tt_.name_of(mr.owner_tid)[0] == '[') {
                    sr.ok = fail(pc, "invalid CP_FIELDREF in field instruction");
                    break;
                }
                if (op == 0xB2) { // getstatic
                    sr.ok = push_vtype(pc, f, ft);
                } else if (op == 0xB3) { // putstatic
                    sr.ok = pop_vtype(pc, f, ft, "putstatic");
                } else if (op == 0xB4) { // getfield
                    sr.ok = pop_vtype(pc, f, VType::obj(mr.owner_tid), "getfield receiver") &&
                            push_vtype(pc, f, ft);
                } else { // putfield (allows UninitializedThis for own declared instance fields!)
                    if (!pop_vtype(pc, f, ft, "putfield value")) { sr.ok = false; break; }
                    VType obj;
                    if (!pop_ref(pc, f, obj)) { sr.ok = false; break; }
                    if (obj.tag == VTag::UninitializedThis && mr.owner_tid == tt_.self_tid() &&
                        cls_declares_instance_field(mr.name, mr.desc)) {
                        break;
                    }
                    if (!tt_.is_vtype_assignable(obj, VType::obj(mr.owner_tid))) {
                        sr.ok = fail(pc, "putfield receiver type mismatch: got " +
                                         tt_.format_vtype(obj) + ", expected " +
                                         std::string(tt_.name_of(mr.owner_tid)));
                    }
                }
                break;
            }

            // Invocations
            case 0xB6: case 0xB7: case 0xB8: case 0xB9: {
                len = (op == 0xB9) ? 5 : 3;
                MemberRefSv mr;
                if (!read_member_ref(cls_, tt_, rd_u2(bc + pc + 1), mr)) {
                    sr.ok = fail(pc, "invalid method reference in invoke");
                    break;
                }
                if (op == 0xB6 && mr.tag != CP_METHODREF) {
                    sr.ok = fail(pc, "invokevirtual requires CP_METHODREF");
                    break;
                }
                if ((op == 0xB7 || op == 0xB8) &&
                    !(mr.tag == CP_METHODREF || (cls_.major_version >= 52 && mr.tag == CP_INTERFACE_METHODREF))) {
                    sr.ok = fail(pc, "invalid CP tag for invokespecial/invokestatic");
                    break;
                }
                if (op == 0xB9 && mr.tag != CP_INTERFACE_METHODREF) {
                    sr.ok = fail(pc, "invokeinterface requires CP_INTERFACE_METHODREF");
                    break;
                }
                if (mr.name == "<clinit>" || (mr.name == "<init>" && op != 0xB7)) {
                    sr.ok = fail(pc, "illegal invocation of '" + std::string(mr.name) + "'");
                    break;
                }
                VType mret;
                bool mvoid = false;
                uint32_t pwords = 0;
                if (!parse_method_desc(mr.desc, tt_, call_params_, mret, mvoid, pwords)) {
                    sr.ok = fail(pc, "invalid method descriptor in invoke");
                    break;
                }
                if (op == 0xB9) {
                    uint8_t cnt = bc[pc + 3];
                    uint8_t zero = bc[pc + 4];
                    if (cnt == 0 || cnt != pwords + 1 || zero != 0) {
                        sr.ok = fail(pc, "invalid invokeinterface count/zero bytes");
                        break;
                    }
                }
                // Pop arguments in reverse order
                bool args_ok = true;
                for (size_t i = call_params_.size(); i > 0; --i) {
                    if (!pop_vtype(pc, f, call_params_[i - 1], "invoke argument")) {
                        args_ok = false;
                        break;
                    }
                }
                if (!args_ok) { sr.ok = false; break; }

                if (op == 0xB8) { // invokestatic
                    if (!mvoid) sr.ok = push_vtype(pc, f, mret);
                    break;
                }
                if (op == 0xB7 && mr.name == "<init>") {
                    if (!mvoid) { sr.ok = fail(pc, "<init> must return void"); break; }
                    VType recv;
                    if (!pop_1(pc, f, recv)) { sr.ok = false; break; }
                    if (recv.tag == VTag::UninitializedThis) {
                        if (mr.owner_tid != tt_.self_tid() && mr.owner_tid != tt_.super_tid()) {
                            sr.ok = fail(pc, "invokespecial <init> on uninitializedThis must target current or direct superclass");
                            break;
                        }
                        replace_vtype(f, VType::uninit_this(), VType::obj(tt_.self_tid()), sr);
                        if (f.flag_this_uninit) {
                            f.flag_this_uninit = false;
                            sr.flag_mutated = true;
                        }
                    } else if (recv.tag == VTag::Uninitialized) {
                        uint16_t new_pc = static_cast<uint16_t>(recv.payload);
                        uint32_t new_tid = tt_.cp_class_tid(rd_u2(bc + new_pc + 1));
                        if (new_tid == TID_INVALID || mr.owner_tid != new_tid) {
                            sr.ok = fail(pc, "invokespecial <init> owner does not match 'new' class");
                            break;
                        }
                        replace_vtype(f, recv, VType::obj(new_tid), sr);
                    } else {
                        sr.ok = fail(pc, "invokespecial <init> requires uninitialized object, got " +
                                         tt_.format_vtype(recv));
                    }
                    break;
                }
                // Receiver check for invokevirtual / invokespecial (non-<init>) / invokeinterface
                if (!pop_vtype(pc, f, VType::obj(mr.owner_tid), "invoke receiver")) {
                    sr.ok = false;
                    break;
                }
                if (!mvoid) sr.ok = push_vtype(pc, f, mret);
                break;
            }

            case 0xBA: { // invokedynamic
                len = 5;
                if (cls_.major_version < 51) {
                    sr.ok = fail(pc, "invokedynamic requires classfile >= 51");
                    break;
                }
                if (bc[pc + 3] != 0 || bc[pc + 4] != 0) {
                    sr.ok = fail(pc, "invokedynamic reserved bytes must be zero");
                    break;
                }
                uint16_t idx = rd_u2(bc + pc + 1);
                if (idx == 0 || idx >= cls_.cp.size() || cls_.cp[idx].tag != CP_INVOKE_DYNAMIC) {
                    sr.ok = fail(pc, "invalid CP_INVOKE_DYNAMIC index");
                    break;
                }
                const CpEntry& e = cls_.cp[idx];
                if (e.idx1 >= cls_.bootstrap_methods.size()) {
                    sr.ok = fail(pc, "invokedynamic bootstrap method index out of bounds");
                    break;
                }
                if (e.idx2 == 0 || e.idx2 >= cls_.cp.size() || cls_.cp[e.idx2].tag != CP_NAME_AND_TYPE) {
                    sr.ok = fail(pc, "invalid CP_INVOKE_DYNAMIC NameAndType");
                    break;
                }
                std::string_view desc = cp_utf8_sv(cls_, cls_.cp[e.idx2].idx2);
                VType mret;
                bool mvoid = false;
                uint32_t pwords = 0;
                if (!parse_method_desc(desc, tt_, call_params_, mret, mvoid, pwords)) {
                    sr.ok = fail(pc, "invalid invokedynamic descriptor");
                    break;
                }
                bool args_ok = true;
                for (size_t i = call_params_.size(); i > 0; --i) {
                    if (!pop_vtype(pc, f, call_params_[i - 1], "invokedynamic argument")) {
                        args_ok = false;
                        break;
                    }
                }
                if (!args_ok) { sr.ok = false; break; }
                if (!mvoid) sr.ok = push_vtype(pc, f, mret);
                break;
            }

            case 0xBB: { // new
                len = 3;
                uint32_t tid = tt_.cp_class_tid(rd_u2(bc + pc + 1));
                if (tid == TID_INVALID) { sr.ok = fail(pc, "invalid CP_CLASS in new"); break; }
                std::string_view cn = tt_.name_of(tid);
                if (cn.empty() || cn[0] == '[') {
                    sr.ok = fail(pc, "new cannot instantiate array type '" + std::string(cn) + "'");
                    break;
                }
                VType u = VType::uninit(pc);
                for (VType sv : f.stack) {
                    if (sv == u) {
                        sr.ok = fail(pc, "uninitialized object from same 'new' already on stack");
                        break;
                    }
                }
                if (!sr.ok) break;
                for (VType& lv : f.locals) {
                    if (lv == u) { lv = VType::top(); sr.locals_mutated = true; }
                }
                sr.ok = push_1(pc, f, u);
                break;
            }

            case 0xBC: { // newarray
                len = 2;
                if (!pop_tag(pc, f, VTag::Int)) { sr.ok = false; break; }
                std::string_view an;
                switch (bc[pc + 1]) {
                    case 4:  an = "[Z"; break;
                    case 5:  an = "[C"; break;
                    case 6:  an = "[F"; break;
                    case 7:  an = "[D"; break;
                    case 8:  an = "[B"; break;
                    case 9:  an = "[S"; break;
                    case 10: an = "[I"; break;
                    case 11: an = "[J"; break;
                    default:
                        sr.ok = fail(pc, "invalid newarray atype " + std::to_string(bc[pc + 1]));
                        break;
                }
                if (sr.ok) sr.ok = push_1(pc, f, VType::obj(tt_.intern_borrowed(an)));
                break;
            }

            case 0xBD: { // anewarray
                len = 3;
                if (!pop_tag(pc, f, VTag::Int)) { sr.ok = false; break; }
                uint32_t tid = tt_.cp_class_tid(rd_u2(bc + pc + 1));
                if (tid == TID_INVALID || !is_valid_class_or_array_name(tt_.name_of(tid))) {
                    sr.ok = fail(pc, "invalid CP_CLASS in anewarray");
                    break;
                }
                std::string_view cn = tt_.name_of(tid);
                std::string arr;
                if (cn[0] == '[') {
                    size_t dims = 0;
                    while (dims < cn.size() && cn[dims] == '[') ++dims;
                    if (dims >= 255) { sr.ok = fail(pc, "anewarray exceeds 255 dimensions"); break; }
                    arr.reserve(cn.size() + 1);
                    arr.push_back('[');
                    arr.append(cn);
                } else {
                    arr.reserve(cn.size() + 3);
                    arr.append("[L");
                    arr.append(cn);
                    arr.push_back(';');
                }
                sr.ok = push_1(pc, f, VType::obj(tt_.intern_owned(std::move(arr))));
                break;
            }

            case 0xBE: { // arraylength
                VType a;
                if (!pop_ref(pc, f, a)) { sr.ok = false; break; }
                if (a.tag != VTag::Null && !(a.tag == VTag::Object && !tt_.name_of(a.payload).empty() &&
                                             tt_.name_of(a.payload)[0] == '[')) {
                    sr.ok = fail(pc, "arraylength requires array, got " + tt_.format_vtype(a));
                    break;
                }
                sr.ok = push_1(pc, f, VType::v_int());
                break;
            }

            case 0xBF: { // athrow
                sr.falls_through = false;
                sr.ok = pop_vtype(pc, f, VType::obj(TID_THROWABLE), "athrow");
                break;
            }

            case 0xC0: { // checkcast
                len = 3;
                uint32_t tid = tt_.cp_class_tid(rd_u2(bc + pc + 1));
                if (tid == TID_INVALID || !is_valid_class_or_array_name(tt_.name_of(tid))) {
                    sr.ok = fail(pc, "invalid CP_CLASS in checkcast");
                    break;
                }
                VType v;
                sr.ok = pop_ref(pc, f, v) && push_1(pc, f, VType::obj(tid));
                break;
            }

            case 0xC1: { // instanceof
                len = 3;
                uint32_t tid = tt_.cp_class_tid(rd_u2(bc + pc + 1));
                if (tid == TID_INVALID || !is_valid_class_or_array_name(tt_.name_of(tid))) {
                    sr.ok = fail(pc, "invalid CP_CLASS in instanceof");
                    break;
                }
                VType v;
                sr.ok = pop_ref(pc, f, v) && push_1(pc, f, VType::v_int());
                break;
            }

            case 0xC2: case 0xC3: { // monitorenter / monitorexit
                VType v;
                sr.ok = pop_ref(pc, f, v);
                break;
            }

            case 0xC4: { // wide
                uint8_t sub = bc[pc + 1];
                uint16_t idx = rd_u2(bc + pc + 2);
                len = (sub == 0x84) ? 6 : 4;
                switch (sub) {
                    case 0x15: { VType v; sr.ok = load_local_1(pc, f, idx, VTag::Int, v) && push_1(pc, f, v); break; }
                    case 0x16: sr.ok = load_local_2(pc, f, idx, VTag::Long) && push_vtype(pc, f, VType::v_long()); break;
                    case 0x17: { VType v; sr.ok = load_local_1(pc, f, idx, VTag::Float, v) && push_1(pc, f, v); break; }
                    case 0x18: sr.ok = load_local_2(pc, f, idx, VTag::Double) && push_vtype(pc, f, VType::v_double()); break;
                    case 0x19: { VType v; sr.ok = load_local_ref(pc, f, idx, v) && push_1(pc, f, v); break; }
                    case 0x36: sr.ok = pop_tag(pc, f, VTag::Int) && store_local_1(pc, f, idx, VType::v_int(), sr); break;
                    case 0x37: sr.ok = pop_tag(pc, f, VTag::Long) && store_local_2(pc, f, idx, VType::v_long(), sr); break;
                    case 0x38: sr.ok = pop_tag(pc, f, VTag::Float) && store_local_1(pc, f, idx, VType::v_float(), sr); break;
                    case 0x39: sr.ok = pop_tag(pc, f, VTag::Double) && store_local_2(pc, f, idx, VType::v_double(), sr); break;
                    case 0x3A: {
                        VType v;
                        if (!pop_1(pc, f, v)) { sr.ok = false; break; }
                        if (!is_ref(v) && v.tag != VTag::ReturnAddress) {
                            sr.ok = fail(pc, "wide astore expected reference");
                            break;
                        }
                        sr.ok = store_local_1(pc, f, idx, v, sr);
                        break;
                    }
                    case 0x84: { VType v; sr.ok = load_local_1(pc, f, idx, VTag::Int, v); break; }
                    case 0xA9: {
                        VType v;
                        if (!load_local_1(pc, f, idx, VTag::ReturnAddress, v)) { sr.ok = false; break; }
                        sr.falls_through = false;
                        sr.is_ret = true;
                        sr.ret_sub_pc = static_cast<uint16_t>(v.payload);
                        break;
                    }
                    default:
                        sr.ok = fail(pc, "illegal wide opcode");
                        break;
                }
                break;
            }

            case 0xC5: { // multianewarray
                len = 4;
                uint32_t tid = tt_.cp_class_tid(rd_u2(bc + pc + 1));
                uint8_t dims = bc[pc + 3];
                if (tid == TID_INVALID || !is_valid_class_or_array_name(tt_.name_of(tid))) {
                    sr.ok = fail(pc, "invalid CP_CLASS in multianewarray");
                    break;
                }
                std::string_view cn = tt_.name_of(tid);
                size_t arr_dims = 0;
                while (arr_dims < cn.size() && cn[arr_dims] == '[') ++arr_dims;
                if (dims == 0 || dims > arr_dims || arr_dims > 255) {
                    sr.ok = fail(pc, "multianewarray dimensions (" + std::to_string(dims) +
                                     ") incompatible with type '" + std::string(cn) + "'");
                    break;
                }
                bool ok = true;
                for (uint8_t d = 0; d < dims; ++d) {
                    if (!pop_tag(pc, f, VTag::Int)) { ok = false; break; }
                }
                if (ok) ok = push_1(pc, f, VType::obj(tid));
                sr.ok = ok;
                break;
            }

            case 0xC6: case 0xC7: { // ifnull / ifnonnull
                len = 3;
                VType v;
                sr.ok = pop_ref(pc, f, v);
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s2(bc + pc + 1)));
                break;
            }

            case 0xC8: // goto_w
                len = 5;
                sr.falls_through = false;
                targets.push_back(static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s4(bc + pc + 1)));
                break;

            case 0xC9: { // jsr_w
                len = 5;
                uint16_t sub = static_cast<uint16_t>(static_cast<int32_t>(pc) + rd_s4(bc + pc + 1));
                sr.ok = push_1(pc, f, VType::ret_addr(sub));
                sr.falls_through = false;
                sr.is_jsr = true;
                targets.push_back(sub);
                break;
            }

            default:
                sr.ok = fail(pc, "illegal opcode");
                break;
        }

        sr.next_pc = static_cast<uint16_t>(pc + len);
        return sr;
    }

    // -----------------------------------------------------------------------
    // Mode 1: Single-pass O(N) JVMS §4.10.1 StackMapTable verification
    // -----------------------------------------------------------------------
    bool verify_stack_map(const std::vector<VType>& init_locals, bool init_flag_uninit) {
        std::vector<DecodedSmtFrame> smt_frames;
        std::vector<int32_t> pc_to_smt;
        if (!decode_smt(init_locals, smt_frames, pc_to_smt)) return false;

        // Every exception handler PC must have a StackMapTable frame.
        for (const auto& eh : code_.exceptions) {
            if (pc_to_smt[eh.handler_pc] < 0) {
                return fail(eh.handler_pc, "missing StackMapTable frame for exception handler");
            }
        }

        Frame cur;
        cur.locals.assign(code_.max_locals, VType::top());
        for (size_t i = 0; i < init_locals.size(); ++i) cur.locals[i] = init_locals[i];
        cur.flag_this_uninit = init_flag_uninit;

        bool no_control_flow = false;
        const size_t code_len = code_.bytecode.size();
        std::vector<uint16_t> targets;
        targets.reserve(8);
        std::vector<VType> exc_stack(1);

        // Track per-handler generation of `locals`/`flag_this_uninit` to avoid redundant
        // re-checks of unchanged frames across long try blocks.
        uint32_t locals_gen = 1;
        std::vector<uint32_t> eh_checked_gen(code_.exceptions.size(), 0);

        // If StackMapTable explicitly starts at pc=0, initial frame must be assignable to it.
        if (pc_to_smt[0] >= 0) {
            const auto& df0 = smt_frames[static_cast<size_t>(pc_to_smt[0])];
            if (!check_frame_assignable(0, cur.locals, cur.stack, cur.flag_this_uninit, df0, "frame")) {
                return false;
            }
            load_smt_into(df0, cur);
            ++locals_gen;
        }

        for (size_t ii = 0; ii < insn_pcs_.size(); ++ii) {
            uint16_t pc = insn_pcs_[ii];
            if (ii > 0) {
                int32_t si = pc_to_smt[pc];
                if (no_control_flow) {
                    if (si < 0) {
                        return fail(pc, "expecting StackMapTable frame after unconditional control transfer");
                    }
                    load_smt_into(smt_frames[static_cast<size_t>(si)], cur);
                    no_control_flow = false;
                    ++locals_gen;
                } else if (si >= 0) {
                    const auto& df = smt_frames[static_cast<size_t>(si)];
                    if (!check_frame_assignable(pc, cur.locals, cur.stack, cur.flag_this_uninit, df, "fallthrough")) {
                        return false;
                    }
                    load_smt_into(df, cur);
                    ++locals_gen;
                }
            }

            // Check enclosing exception handlers BEFORE executing the instruction (JVMS §4.10.1.6)
            if (!code_.exceptions.empty() && pc >= exc_min_pc_ && pc < exc_max_pc_) {
                for (size_t ei = 0; ei < code_.exceptions.size(); ++ei) {
                    const auto& eh = code_.exceptions[ei];
                    if (pc >= eh.start_pc && pc < eh.end_pc) {
                        if (eh_checked_gen[ei] != locals_gen) {
                            exc_stack[0] = VType::obj(handler_catch_tids_[ei]);
                            const auto& hdf = smt_frames[static_cast<size_t>(pc_to_smt[eh.handler_pc])];
                            if (!check_frame_assignable(pc, cur.locals, exc_stack, cur.flag_this_uninit,
                                                        hdf, "exception handler")) {
                                return false;
                            }
                            eh_checked_gen[ei] = locals_gen;
                        }
                    }
                }
            }

            StepResult sr = step_insn(pc, cur, targets);
            if (!sr.ok) return false;
            if (sr.locals_mutated || sr.flag_mutated) ++locals_gen;

            // Check all branch/switch targets against their StackMapTable frames
            for (uint16_t tpc : targets) {
                int32_t tsi = pc_to_smt[tpc];
                if (tsi < 0) {
                    return fail(pc, "missing StackMapTable frame at branch target pc=" + std::to_string(tpc));
                }
                const auto& tdf = smt_frames[static_cast<size_t>(tsi)];
                if (!check_frame_assignable(pc, cur.locals, cur.stack, cur.flag_this_uninit, tdf, "branch target")) {
                    return false;
                }
            }

            if (!sr.falls_through) {
                no_control_flow = true;
            } else if (sr.next_pc >= code_len) {
                return fail(pc, "control falls off the end of bytecode");
            }
        }
        return true;
    }

    // -----------------------------------------------------------------------
    // Mode 2: Kildall iterative type inference (v<=49 and v50 without SMT)
    // -----------------------------------------------------------------------
    VType join_vtype(VType a, VType b) {
        if (a == b) return a;
        if (a.tag == VTag::Top || b.tag == VTag::Top) return VType::top();
        if (a.tag == VTag::Null && b.tag == VTag::Object) return b;
        if (b.tag == VTag::Null && a.tag == VTag::Object) return a;
        if (a.tag == VTag::Object && b.tag == VTag::Object) {
            return VType::obj(tt_.common_super_tid(a.payload, b.payload));
        }
        return VType::top();
    }

    bool verify_inference(const std::vector<VType>& init_locals, bool init_flag_uninit) {
        const size_t ninsn = insn_pcs_.size();
        const size_t code_len = code_.bytecode.size();
        std::vector<Frame> in_frames(ninsn);
        std::vector<uint8_t> visited(ninsn, 0);
        std::vector<uint8_t> in_wl(ninsn, 0);
        std::vector<uint32_t> wl;
        wl.reserve(ninsn);

        // Subroutine tracking for jsr/ret (v<=50)
        struct JsrSite { uint16_t jsr_pc; uint16_t ret_pc; };
        std::unordered_map<uint16_t, std::vector<JsrSite>> jsr_callers;
        std::unordered_map<uint16_t, std::vector<uint8_t>> sub_written;
        std::unordered_map<uint16_t, std::vector<uint32_t>> sub_rets;
        std::vector<int32_t> insn_sub(ninsn, -1); // -1 = top-level, -2 = multiple, else sub_pc

        auto enqueue = [&](uint32_t ii) {
            if (!in_wl[ii]) {
                in_wl[ii] = 1;
                wl.push_back(ii);
            }
        };

        auto merge_frame = [&](uint16_t src_pc, uint16_t dst_pc, const std::vector<VType>& sloc,
                               const std::vector<VType>& sstk, bool sflag, int32_t sub_ctx) -> bool {
            uint32_t di = static_cast<uint32_t>(pc_to_insn_[dst_pc]);
            if (!visited[di]) {
                in_frames[di].locals = sloc;
                in_frames[di].stack = sstk;
                in_frames[di].flag_this_uninit = sflag;
                visited[di] = 1;
                insn_sub[di] = sub_ctx;
                enqueue(di);
                return true;
            }
            Frame& df = in_frames[di];
            if (df.stack.size() != sstk.size()) {
                return fail(src_pc, "inconsistent stack height at pc=" + std::to_string(dst_pc) +
                                    " (got " + std::to_string(sstk.size()) + ", expected " +
                                    std::to_string(df.stack.size()) + ")");
            }
            bool changed = false;
            for (size_t i = 0; i < df.stack.size(); ++i) {
                VType joined = join_vtype(df.stack[i], sstk[i]);
                if (joined.tag == VTag::Top && df.stack[i].tag != VTag::Top) {
                    return fail(src_pc, "inconsistent stack types at pc=" + std::to_string(dst_pc) +
                                        " slot " + std::to_string(i) + " (" +
                                        tt_.format_vtype(df.stack[i]) + " vs " +
                                        tt_.format_vtype(sstk[i]) + ")");
                }
                if (joined != df.stack[i]) {
                    df.stack[i] = joined;
                    changed = true;
                }
            }
            for (size_t i = 0; i < df.locals.size(); ++i) {
                VType joined = join_vtype(df.locals[i], sloc[i]);
                if (joined != df.locals[i]) {
                    df.locals[i] = joined;
                    changed = true;
                }
            }
            if (sflag && !df.flag_this_uninit) {
                df.flag_this_uninit = true;
                changed = true;
            }
            if (insn_sub[di] != sub_ctx && sub_ctx >= 0) {
                insn_sub[di] = (insn_sub[di] == -1) ? sub_ctx : -2;
            }
            if (changed) enqueue(di);
            return true;
        };

        in_frames[0].locals.assign(code_.max_locals, VType::top());
        for (size_t i = 0; i < init_locals.size(); ++i) in_frames[0].locals[i] = init_locals[i];
        in_frames[0].flag_this_uninit = init_flag_uninit;
        visited[0] = 1;
        enqueue(0);

        std::vector<uint16_t> targets;
        targets.reserve(8);
        std::vector<VType> exc_stack(1);
        std::vector<VType> ret_locals;

        while (!wl.empty()) {
            uint32_t ii = wl.back();
            wl.pop_back();
            in_wl[ii] = 0;
            uint16_t pc = insn_pcs_[ii];
            int32_t sub_ctx = insn_sub[ii];

            const Frame& pre = in_frames[ii];

            // Propagate to enclosing exception handlers BEFORE executing the instruction
            if (!code_.exceptions.empty() && pc >= exc_min_pc_ && pc < exc_max_pc_) {
                for (size_t ei = 0; ei < code_.exceptions.size(); ++ei) {
                    const auto& eh = code_.exceptions[ei];
                    if (pc >= eh.start_pc && pc < eh.end_pc) {
                        exc_stack[0] = VType::obj(handler_catch_tids_[ei]);
                        // Handler runs in enclosing context (-1 when outside/unclear)
                        if (!merge_frame(pc, eh.handler_pc, pre.locals, exc_stack,
                                         pre.flag_this_uninit, -1)) {
                            return false;
                        }
                    }
                }
            }

            Frame post = pre;
            StepResult sr = step_insn(pc, post, targets);
            if (!sr.ok) return false;

            // Track locals modified inside a jsr subroutine
            if (sub_ctx >= 0 && sr.written_local >= 0) {
                auto& wm = sub_written[static_cast<uint16_t>(sub_ctx)];
                if (wm.size() < code_.max_locals) wm.assign(code_.max_locals, 0);
                bool grew = false;
                if (!wm[static_cast<size_t>(sr.written_local)]) {
                    wm[static_cast<size_t>(sr.written_local)] = 1;
                    grew = true;
                }
                if (sr.written_cat2 && static_cast<size_t>(sr.written_local) + 1 < code_.max_locals &&
                    !wm[static_cast<size_t>(sr.written_local) + 1]) {
                    wm[static_cast<size_t>(sr.written_local) + 1] = 1;
                    grew = true;
                }
                if (grew) {
                    for (uint32_t rii : sub_rets[static_cast<uint16_t>(sub_ctx)]) enqueue(rii);
                }
            }

            if (sr.is_jsr) {
                if (sr.next_pc >= code_len) {
                    return fail(pc, "jsr return address falls off the end of bytecode");
                }
                uint16_t sub_pc = targets[0];
                auto& callers = jsr_callers[sub_pc];
                bool seen = false;
                for (const auto& cs : callers) {
                    if (cs.jsr_pc == pc) { seen = true; break; }
                }
                if (!seen) {
                    callers.push_back({pc, sr.next_pc});
                }
                if (!merge_frame(pc, sub_pc, post.locals, post.stack, post.flag_this_uninit, sub_pc)) {
                    return false;
                }
                // Re-run known `ret` sites for this subroutine when caller state updated
                for (uint32_t rii : sub_rets[sub_pc]) enqueue(rii);
            } else if (sr.is_ret) {
                uint16_t sub_pc = sr.ret_sub_pc;
                auto& rlist = sub_rets[sub_pc];
                if (std::find(rlist.begin(), rlist.end(), ii) == rlist.end()) {
                    rlist.push_back(ii);
                }
                const auto& wm = sub_written[sub_pc];
                for (const auto& cs : jsr_callers[sub_pc]) {
                    uint32_t ji = static_cast<uint32_t>(pc_to_insn_[cs.jsr_pc]);
                    const Frame& caller = in_frames[ji];
                    ret_locals = caller.locals;
                    for (size_t k = 0; k < ret_locals.size() && k < wm.size(); ++k) {
                        if (wm[k]) {
                            if (k > 0 && is_cat2(ret_locals[k - 1])) {
                                ret_locals[k - 1] = VType::top();
                            }
                            ret_locals[k] = post.locals[k];
                        }
                    }
                    bool rflag = post.flag_this_uninit && caller.flag_this_uninit;
                    int32_t caller_sub = insn_sub[ji];
                    if (caller_sub >= 0 && caller_sub != sub_pc) {
                        auto& cwm = sub_written[static_cast<uint16_t>(caller_sub)];
                        if (cwm.size() < code_.max_locals) cwm.assign(code_.max_locals, 0);
                        for (size_t k = 0; k < wm.size() && k < cwm.size(); ++k) cwm[k] |= wm[k];
                    }
                    if (!merge_frame(pc, cs.ret_pc, ret_locals, post.stack, rflag, caller_sub)) {
                        return false;
                    }
                }
            } else {
                for (uint16_t tpc : targets) {
                    if (!merge_frame(pc, tpc, post.locals, post.stack, post.flag_this_uninit, sub_ctx)) {
                        return false;
                    }
                }
                if (sr.falls_through) {
                    if (sr.next_pc >= code_len) {
                        return fail(pc, "control falls off the end of bytecode");
                    }
                    if (!merge_frame(pc, sr.next_pc, post.locals, post.stack, post.flag_this_uninit, sub_ctx)) {
                        return false;
                    }
                }
            }
        }
        return true;
    }

    const ParsedClass& cls_;
    const ParsedMethod& m_;
    const ParsedCode& code_;
    ClassTypeTable& tt_;
    std::string& err_;

    bool is_init_ = false;
    bool is_clinit_ = false;
    bool ret_is_void_ = false;
    VType ret_type_ = VType::top();

    std::vector<uint8_t> is_insn_;
    std::vector<int32_t> pc_to_insn_;
    std::vector<uint16_t> insn_pcs_;
    std::vector<uint32_t> handler_catch_tids_;
    uint16_t exc_min_pc_ = 65535;
    uint16_t exc_max_pc_ = 0;
    std::vector<VType> call_params_;
};

bool should_verify_method(const AotProgram& prog, const ParsedClass& c, const ParsedMethod& m,
                          std::string& key_scratch) {
    if (!m.has_code) return false;
    if (prog.reachable_methods.empty()) return true;
    if (m.name == "<clinit>" && m.descriptor == "()V" && (m.access_flags & ACC_STATIC)) return true;
    key_scratch.clear();
    key_scratch.reserve(c.name.size() + m.name.size() + m.descriptor.size() + 2);
    key_scratch.append(c.name);
    key_scratch.push_back('#');
    key_scratch.append(m.name);
    key_scratch.push_back('#');
    key_scratch.append(m.descriptor);
    return prog.reachable_methods.count(key_scratch) != 0;
}

} // namespace

bool verify_aot_program(const AotProgram& prog, std::string& err_out, size_t definitions) {
    err_out.clear();
    if (prog.classes.empty()) return true;

    TypeHierarchy hier(prog);
    const size_t ncls = std::min(definitions, prog.classes.size());
    std::vector<std::string> errors(ncls);
    std::atomic<size_t> first_fail{std::numeric_limits<size_t>::max()};

    parallel_for(ncls, [&](size_t ci) {
        if (ci > first_fail.load(std::memory_order_relaxed)) return;
        const ParsedClass& cls = prog.classes[ci];
        if (cls.methods.empty()) return;

        // Quick check whether any method in this class will be compiled
        std::string key_scratch;
        bool any = false;
        for (const auto& m : cls.methods) {
            if (should_verify_method(prog, cls, m, key_scratch)) {
                any = true;
                break;
            }
        }
        if (!any) return;

        ClassTypeTable tt(cls, hier);
        std::string err;
        for (const auto& m : cls.methods) {
            if (ci > first_fail.load(std::memory_order_relaxed)) return;
            if (!should_verify_method(prog, cls, m, key_scratch)) continue;
            MethodVerifier mv(cls, m, tt, err);
            if (!mv.verify()) {
                errors[ci] = std::move(err);
                size_t cur = first_fail.load(std::memory_order_relaxed);
                while (ci < cur && !first_fail.compare_exchange_weak(cur, ci, std::memory_order_acq_rel)) {}
                return;
            }
        }
    });

    size_t ff = first_fail.load(std::memory_order_acquire);
    if (ff < ncls) {
        err_out = std::move(errors[ff]);
        return false;
    }
    return true;
}

} // namespace mcj
