#include "mcj_rt.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#if defined(__linux__) || defined(__ANDROID__)
#include <cerrno>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
#include <unordered_set>
extern bool mcj_plugin_services(McjObj* cl, const std::string& path, std::string& text);
#endif

// ===========================================================================
// Internal Helpers & Concrete Container Structs
// ===========================================================================
namespace {

[[gnu::always_inline]] inline const void* obj_vptr(const McjObj* o) noexcept {
    const void* vp = nullptr;
    std::memcpy(&vp, static_cast<const void*>(o), sizeof(vp));
    return vp;
}

// TLS inline-tail McjByteArray allocation for map/shard backing tables up to
// kMcjGcMaxSmall - 64 B (bypasses mcj_alloc_array_stw's 64 B tiny threshold).
[[gnu::always_inline]] inline McjByteArray* mcj_alloc_flat_bytes(int32_t len_i) {
#if MCJ_GC_MODE != 0
    constexpr size_t kArrTailOff = 64u;
    static_assert(sizeof(McjByteArray) <= kArrTailOff, "McjByteArray exceeds 64 B tail offset");
    if (len_i > 0 && static_cast<size_t>(len_i) <= kMcjGcMaxSmall - kArrTailOff) [[likely]] {
        const size_t n = static_cast<size_t>(len_i);
        const uint32_t sc = mcj_gc_size_class(kArrTailOff + n);
        McjGcDeferGuard defer_guard;
        if (void* mem = mcj_gc_try_alloc_tls_sc(sc)) [[likely]] {
            auto* tail = reinterpret_cast<int8_t*>(static_cast<uint8_t*>(mem) + kArrTailOff);
            std::memset(tail, 0, n);
            auto* obj = ::new (mem) McjByteArray(&MCJ_CLS_ARR_B, len_i, tail);
            obj->gc_bits_set_init(MCJ_GC_MANAGED);
            mcj_gc_publish_small_sc(obj, sc, false);
            return obj;
        }
    }
#endif
    return mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, len_i);
}

template <typename T, typename... Args>
const void* mcj_init_vptr(Args&&... args) {
    static_assert(std::is_polymorphic_v<T> && std::is_base_of_v<McjObj, T>,
                  "mcj_init_vptr requires a polymorphic McjObj subclass");
    alignas(T) unsigned char storage[sizeof(T)];
    T* p = ::new (static_cast<void*>(storage)) T(std::forward<Args>(args)...);
    // Single inheritance under the Itanium ABI places McjObj's primary vptr at offset 0.
    if (static_cast<const void*>(static_cast<const McjObj*>(p)) != static_cast<const void*>(p)) {
        std::abort();
    }
    const void* vp = obj_vptr(p);
    p->~T();
    return vp;
}

const void* const kVptrObj = mcj_init_vptr<McjObj>(&MCJ_CLS_java_lang_Object);

static std::u16string obj_to_u16_util(McjObj* o) {
    if (!o) return u"null";
    if (o->klass->cls_id == MCJ_CID_STRING) return static_cast<McjString*>(o)->data;
    if (o->klass->cls_id == MCJ_CID_STRINGBUILDER || o->klass->cls_id == MCJ_CID_STRINGBUFFER) {
        return static_cast<McjStringBuilder*>(o)->buf;
    }
    McjString* s = o->j_toString();
    return s ? s->data : u"null";
}

static inline int32_t cmp_objs(McjObj* a, McjObj* b, McjObj* comparator) {
    if (comparator) return comparator->j_compare(a, b);
    mcj_check_null(a);
    return a->j_compareTo(b);
}

static inline bool java_eq(McjObj* a, McjObj* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return a->j_equals(b);
}

// Chunked 3-way red-black tree for promoted MapMode::TREE (> kTreeSmallMax entries).
// Replaces std::map to eliminate per-node malloc/free, cmp_ptr indirection, and redundant
// binary-predicate comparisons, and allows linear chunk scanning during STW GC marking.
struct RbTreeMap {
    struct Node {
        Node* left = nullptr;
        Node* right = nullptr;
        Node* parent = nullptr;
        McjObj* key = nullptr;
        McjObj* val = nullptr;
        bool red = false;
    };
    using iterator = Node*;
    static constexpr uint32_t kChunkCap = 128u;
    struct Chunk {
        Chunk* next = nullptr;
        uint32_t used = 0u;
        Node nodes[kChunkCap];
    };

    Node* root = nullptr;
    Chunk* chunks = nullptr;
    Node* free_list = nullptr;
    McjObj* cmp = nullptr;
    size_t sz = 0u;

    explicit RbTreeMap(McjObj* comparator) noexcept : cmp(comparator) {}
    ~RbTreeMap() { clear(); }
    RbTreeMap(const RbTreeMap&) = delete;
    RbTreeMap& operator=(const RbTreeMap&) = delete;

    size_t size() const noexcept { return sz; }
    bool empty() const noexcept { return sz == 0u; }

    static inline Node* minimum(Node* p) noexcept {
        if (p) { while (p->left) p = p->left; }
        return p;
    }
    static inline Node* maximum(Node* p) noexcept {
        if (p) { while (p->right) p = p->right; }
        return p;
    }
    static inline Node* successor(Node* t) noexcept {
        if (!t) return nullptr;
        if (t->right) return minimum(t->right);
        Node* p = t->parent;
        Node* ch = t;
        while (p && ch == p->right) { ch = p; p = p->parent; }
        return p;
    }
    static inline Node* predecessor(Node* t) noexcept {
        if (!t) return nullptr;
        if (t->left) return maximum(t->left);
        Node* p = t->parent;
        Node* ch = t;
        while (p && ch == p->left) { ch = p; p = p->parent; }
        return p;
    }
    Node* begin() const noexcept { return minimum(root); }
    Node* last() const noexcept { return maximum(root); }

    static inline bool color_of(const Node* n) noexcept { return n && n->red; }
    static inline void set_color(Node* n, bool red) noexcept { if (n) n->red = red; }
    static inline Node* parent_of(const Node* n) noexcept { return n ? n->parent : nullptr; }
    static inline Node* left_of(const Node* n) noexcept { return n ? n->left : nullptr; }
    static inline Node* right_of(const Node* n) noexcept { return n ? n->right : nullptr; }

    void rotate_left(Node* p) noexcept {
        if (!p) return;
        Node* r = p->right;
        p->right = r->left;
        if (r->left) r->left->parent = p;
        r->parent = p->parent;
        if (!p->parent) root = r;
        else if (p->parent->left == p) p->parent->left = r;
        else p->parent->right = r;
        r->left = p;
        p->parent = r;
    }
    void rotate_right(Node* p) noexcept {
        if (!p) return;
        Node* l = p->left;
        p->left = l->right;
        if (l->right) l->right->parent = p;
        l->parent = p->parent;
        if (!p->parent) root = l;
        else if (p->parent->right == p) p->parent->right = l;
        else p->parent->left = l;
        l->right = p;
        p->parent = l;
    }
    void fix_after_insertion(Node* x) noexcept {
        x->red = true;
        while (x && x != root && x->parent->red) {
            if (parent_of(x) == left_of(parent_of(parent_of(x)))) {
                Node* y = right_of(parent_of(parent_of(x)));
                if (color_of(y)) {
                    set_color(parent_of(x), false);
                    set_color(y, false);
                    set_color(parent_of(parent_of(x)), true);
                    x = parent_of(parent_of(x));
                } else {
                    if (x == right_of(parent_of(x))) {
                        x = parent_of(x);
                        rotate_left(x);
                    }
                    set_color(parent_of(x), false);
                    set_color(parent_of(parent_of(x)), true);
                    rotate_right(parent_of(parent_of(x)));
                }
            } else {
                Node* y = left_of(parent_of(parent_of(x)));
                if (color_of(y)) {
                    set_color(parent_of(x), false);
                    set_color(y, false);
                    set_color(parent_of(parent_of(x)), true);
                    x = parent_of(parent_of(x));
                } else {
                    if (x == left_of(parent_of(x))) {
                        x = parent_of(x);
                        rotate_right(x);
                    }
                    set_color(parent_of(x), false);
                    set_color(parent_of(parent_of(x)), true);
                    rotate_left(parent_of(parent_of(x)));
                }
            }
        }
        root->red = false;
    }
    void fix_after_deletion(Node* x) noexcept {
        while (x != root && !color_of(x)) {
            if (x == left_of(parent_of(x))) {
                Node* sib = right_of(parent_of(x));
                if (color_of(sib)) {
                    set_color(sib, false);
                    set_color(parent_of(x), true);
                    rotate_left(parent_of(x));
                    sib = right_of(parent_of(x));
                }
                if (!color_of(left_of(sib)) && !color_of(right_of(sib))) {
                    set_color(sib, true);
                    x = parent_of(x);
                } else {
                    if (!color_of(right_of(sib))) {
                        set_color(left_of(sib), false);
                        set_color(sib, true);
                        rotate_right(sib);
                        sib = right_of(parent_of(x));
                    }
                    set_color(sib, color_of(parent_of(x)));
                    set_color(parent_of(x), false);
                    set_color(right_of(sib), false);
                    rotate_left(parent_of(x));
                    x = root;
                }
            } else {
                Node* sib = left_of(parent_of(x));
                if (color_of(sib)) {
                    set_color(sib, false);
                    set_color(parent_of(x), true);
                    rotate_right(parent_of(x));
                    sib = left_of(parent_of(x));
                }
                if (!color_of(right_of(sib)) && !color_of(left_of(sib))) {
                    set_color(sib, true);
                    x = parent_of(x);
                } else {
                    if (!color_of(left_of(sib))) {
                        set_color(right_of(sib), false);
                        set_color(sib, true);
                        rotate_left(sib);
                        sib = left_of(parent_of(x));
                    }
                    set_color(sib, color_of(parent_of(x)));
                    set_color(parent_of(x), false);
                    set_color(left_of(sib), false);
                    rotate_right(parent_of(x));
                    x = root;
                }
            }
        }
        set_color(x, false);
    }

    // Caller guarantees k != nullptr when cmp == nullptr, and keeps owner & k GC-pinned.
    [[gnu::noinline]] Node* find(McjObj* k, const uint32_t& mod_count) const {
        McjObj* const cptr = cmp;
        while (true) {
            const uint32_t mc = mod_count;
            Node* p = root;
            bool restarted = false;
            if (!cptr) {
                while (p) {
                    const int32_t c = k->j_compareTo(p->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (c < 0) p = p->left;
                    else if (c > 0) p = p->right;
                    else return p;
                }
            } else {
                while (p) {
                    const int32_t c = cptr->j_compare(k, p->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (c < 0) p = p->left;
                    else if (c > 0) p = p->right;
                    else return p;
                }
            }
            if (!restarted) return nullptr;
        }
    }

    template <bool Upper>
    Node* bound(McjObj* k, const uint32_t& mod_count) const {
        McjObj* const cptr = cmp;
        while (true) {
            const uint32_t mc = mod_count;
            Node* p = root;
            Node* res = nullptr;
            bool restarted = false;
            if (!cptr) {
                while (p) {
                    const int32_t c = k->j_compareTo(p->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (Upper ? (c < 0) : (c <= 0)) { res = p; p = p->left; }
                    else p = p->right;
                }
            } else {
                while (p) {
                    const int32_t c = cptr->j_compare(k, p->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (Upper ? (c < 0) : (c <= 0)) { res = p; p = p->left; }
                    else p = p->right;
                }
            }
            if (!restarted) return res;
        }
    }
    Node* lower_bound(McjObj* k, const uint32_t& mod_count) const { return bound<false>(k, mod_count); }
    Node* upper_bound(McjObj* k, const uint32_t& mod_count) const { return bound<true>(k, mod_count); }

    [[gnu::noinline]] Node* link_new_node(Node* parent, int32_t cmp_res, McjObj* k, McjObj* v,
                                          uint32_t& mod_count) {
        Chunk* fresh_chunk = (!free_list && (!chunks || chunks->used == kChunkCap)) ? new Chunk() : nullptr;
        McjGcDeferGuard _gd;
        Node* e = nullptr;
        if (free_list) {
            e = free_list;
            free_list = e->left;
        } else {
            if (fresh_chunk) {
                fresh_chunk->next = chunks;
                chunks = fresh_chunk;
            }
            e = &chunks->nodes[chunks->used];
            e->key = k;
            e->val = v;
            ++chunks->used;
        }
        e->left = nullptr;
        e->right = nullptr;
        e->parent = parent;
        e->key = k;
        e->val = v;
        e->red = false;
        if (!parent) {
            root = e;
        } else {
            if (cmp_res < 0) parent->left = e;
            else parent->right = e;
            fix_after_insertion(e);
        }
        ++sz;
        ++mod_count;
        return e;
    }

    // Returns {existing_node, false} or {new_node, true}. Restarts if compareTo mutates mod_count.
    // Caller guarantees k != nullptr when cmp == nullptr, and keeps owner, k, v GC-pinned.
    [[gnu::noinline]] std::pair<Node*, bool> insert(McjObj* k, McjObj* v, uint32_t& mod_count) {
        McjObj* const cptr = cmp;
        while (true) {
            const uint32_t mc = mod_count;
            Node* t = root;
            if (!t) return {link_new_node(nullptr, 0, k, v, mod_count), true};
            Node* p = nullptr;
            int32_t c = 0;
            bool restarted = false;
            if (!cptr) {
                do {
                    p = t;
                    c = k->j_compareTo(t->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (c < 0) t = t->left;
                    else if (c > 0) t = t->right;
                    else return {t, false};
                } while (t);
            } else {
                do {
                    p = t;
                    c = cptr->j_compare(k, t->key);
                    if (mod_count != mc) [[unlikely]] { restarted = true; break; }
                    if (c < 0) t = t->left;
                    else if (c > 0) t = t->right;
                    else return {t, false};
                } while (t);
            }
            if (!restarted) return {link_new_node(p, c, k, v, mod_count), true};
        }
    }

    // Caller must hold McjGcDeferGuard. If p has two children, its key/val are replaced by its
    // successor s (matching OpenJDK TreeMap.deleteEntry); if *next_it_opt == s, it is updated to p.
    [[gnu::noinline]] void erase(Node* p, Node** next_it_opt = nullptr) noexcept {
        --sz;
        if (p->left && p->right) {
            Node* s = successor(p);
            p->key = s->key;
            p->val = s->val;
            if (next_it_opt && *next_it_opt == s) *next_it_opt = p;
            p = s;
        }
        Node* rep = p->left ? p->left : p->right;
        if (rep) {
            rep->parent = p->parent;
            if (!p->parent) root = rep;
            else if (p == p->parent->left) p->parent->left = rep;
            else p->parent->right = rep;
            p->left = p->right = p->parent = nullptr;
            if (!p->red) fix_after_deletion(rep);
        } else if (!p->parent) {
            root = nullptr;
        } else {
            if (!p->red) fix_after_deletion(p);
            if (p->parent) {
                if (p == p->parent->left) p->parent->left = nullptr;
                else if (p == p->parent->right) p->parent->right = nullptr;
                p->parent = nullptr;
            }
        }
        p->key = nullptr;
        p->val = nullptr;
        p->left = free_list;
        p->right = nullptr;
        p->parent = nullptr;
        free_list = p;
    }

    void clear() noexcept {
        Chunk* c = chunks;
        root = nullptr;
        chunks = nullptr;
        free_list = nullptr;
        sz = 0u;
        while (c) {
            Chunk* nxt = c->next;
            delete c;
            c = nxt;
        }
    }

    void trace(McjGcVisitor& v) const {
        for (const Chunk* c = chunks; c; c = c->next) {
            const uint32_t u = c->used;
            for (uint32_t i = 0u; i < u; ++i) {
                if (c->nodes[i].key) v.visit(c->nodes[i].key);
                if (c->nodes[i].val) v.visit(c->nodes[i].val);
            }
        }
    }
};
using TreeMapStd = RbTreeMap;

// Forward declarations for Map / Set / PriorityQueue / LBQ interop
thread_local int tl_col_rec_depth = 0;
struct ColDepthGuard {
    ColDepthGuard() {
        if (++tl_col_rec_depth > 256) {
            --tl_col_rec_depth;
            mcj_throw_stack_overflow();
        }
    }
    ~ColDepthGuard() { --tl_col_rec_depth; }
};

struct McjPriorityQueueObj : McjObj {
    std::vector<McjObj*> heap;
    McjObj* comparator = nullptr;
    uint32_t mod_count = 0;
    explicit McjPriorityQueueObj(const McjClassInfo* k = &MCJ_CLS_java_util_PriorityQueue) : McjObj(k) {}
    void mcj_trace(McjGcVisitor& v) override {
        if (comparator) v.visit(comparator);
        for (McjObj* e : heap) {
            if (e) v.visit(e);
        }
    }
    McjObj* j_iterator() override;
    McjString* j_toString() override;
};

} // namespace
bool McjMapEntryObj::j_equals(McjObj* other) {
    if (other == this) return true;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_Map_Entry)) return false;
    if (auto* e = dynamic_cast<McjMapEntryObj*>(other)) {
        return java_eq(key, e->key) && java_eq(value, e->value);
    }
    return java_eq(key, rt_MapEntry_getKey(other)) && java_eq(value, rt_MapEntry_getValue(other));
}
int32_t McjMapEntryObj::j_hashCode() {
    return (key ? key->j_hashCode() : 0) ^ (value ? value->j_hashCode() : 0);
}
McjString* McjMapEntryObj::j_toString() {
    return mcj_str_from_utf8(mcj_obj_to_utf8(key) + "=" + mcj_obj_to_utf8(value));
}
namespace {

// Trivial-payload iterator (no std::vector or std::list::iterator -> zero GC destructor cost).
struct McjFastIter : McjObj {
    enum class Kind : uint8_t { LIST, FLAT_KEYS, FLAT_VALS, FLAT_ENTRIES, TREE_KEYS, TREE_VALS, TREE_ENTRIES };
    McjObj* container = nullptr; // McjListBase* or McjMapBase*
    uint32_t cursor = 0;
    int32_t last_ret = -1;
    uint32_t expected_mod = 0;
    Kind kind = Kind::LIST;
    bool unmod = false;
    bool reversed = false;

    McjFastIter(McjObj* c, Kind k, uint32_t mod, bool u = false,
                const McjClassInfo* cls = &MCJ_CLS_java_util_Iterator, bool rev = false) noexcept
        : McjObj(cls), container(c), expected_mod(mod), kind(k), unmod(u), reversed(rev) {}

    bool j_hasNext() override;
    [[gnu::noinline]] McjObj* j_next_slow();
    McjObj* j_next() override;
    void mcj_trace(McjGcVisitor& v) override { if (container) v.visit(container); }
};

// Trivially destructible, GC-managed growable McjObj* buffer backed by McjObjArray
// (inline slab tail up to 1016 pointers = 8128 B -> zero malloc/free/dtor_bits).
// Because McjObjArray is traced directly by gc_trace_obj(), GcObjBuf is safe both as a field
// of a GC object (calling trace(v) in mcj_trace) and as a local stack variable (keeping arr_
// rooted with McjGcKeep across calls/allocations). Unused slots [len_, cap_) stay null.
struct GcObjBuf {
    McjObj** ptr_ = nullptr;
    McjObjArray* arr_ = nullptr;
    uint32_t cap_ = 0;
    uint32_t len_ = 0;

    GcObjBuf() noexcept = default;
    GcObjBuf(const GcObjBuf&) noexcept = default;
    GcObjBuf& operator=(const GcObjBuf&) noexcept = default;
    ~GcObjBuf() noexcept = default;

    McjObjArray* array() const noexcept { return arr_; }
    bool empty() const noexcept { return len_ == 0u; }
    size_t size() const noexcept { return static_cast<size_t>(len_); }
    size_t capacity() const noexcept { return static_cast<size_t>(cap_); }
    McjObj** data() noexcept { return ptr_; }
    McjObj* const* data() const noexcept { return ptr_; }
    McjObj** begin() noexcept { return ptr_; }
    McjObj** end() noexcept { return ptr_ + len_; }
    McjObj* const* begin() const noexcept { return ptr_; }
    McjObj* const* end() const noexcept { return ptr_ + len_; }
    McjObj*& front() noexcept { return ptr_[0]; }
    McjObj* const& front() const noexcept { return ptr_[0]; }
    McjObj*& operator[](size_t i) noexcept { return ptr_[i]; }
    McjObj* const& operator[](size_t i) const noexcept { return ptr_[i]; }

    void trace(McjGcVisitor& v) const noexcept {
        if (arr_) v.visit(arr_);
    }

    void clear() noexcept {
        McjGcDeferGuard _gd;
        if (ptr_ && len_ > 0u) std::memset(ptr_, 0, static_cast<size_t>(len_) * sizeof(McjObj*));
        len_ = 0u;
    }

    // Callers must keep the owning GC object pinned (and avoid wrapping in an outer
    // McjGcDeferGuard when possible so GC can run on refill).
    void reserve_exact(size_t n) {
        if (n <= static_cast<size_t>(cap_)) return;
        if (n > static_cast<size_t>(INT32_MAX)) mcj_throw_oom("array size overflow");
        McjGcKeep _kold(arr_);
        auto* na = mcj_alloc<McjObjArray>(&MCJ_CLS_ARR_OBJECT, static_cast<int32_t>(n));
        McjObj** np = na->elems.data();
        McjGcDeferGuard _gd;
        if (len_ > 0u && ptr_) {
            std::memcpy(np, ptr_, static_cast<size_t>(len_) * sizeof(McjObj*));
        }
        ptr_ = np;
        arr_ = na;
        cap_ = static_cast<uint32_t>(n);
    }

    void push_back_unchecked(McjObj* e) noexcept {
        ptr_[len_++] = e;
    }

    void push_back(McjObj* e) {
        if (len_ == cap_) [[unlikely]] {
            size_t nc = cap_ == 0u ? 8u : static_cast<size_t>(cap_) * 2u;
            if (nc > static_cast<size_t>(INT32_MAX)) nc = static_cast<size_t>(cap_) + 1u;
            McjGcKeep _ke(e);
            reserve_exact(nc);
        }
        ptr_[len_++] = e;
    }

    // Caller must pin the owner of `src` if `src` resides inside a GC-managed object.
    // `src` must not alias `this->ptr_` (use clone_from() to copy another GcObjBuf).
    void assign_span(McjObj* const* src, size_t n) {
        if (n == 0u) {
            clear();
            return;
        }
        reserve_exact(n);
        McjGcDeferGuard _gd;
        if (n < static_cast<size_t>(len_)) {
            std::memset(ptr_ + n, 0, (static_cast<size_t>(len_) - n) * sizeof(McjObj*));
        }
        if (ptr_ != src) std::memmove(ptr_, src, n * sizeof(McjObj*));
        len_ = static_cast<uint32_t>(n);
    }

    // Caller must pin the owner of `src` (handles ring-buffer McjListVec without linearizing).
    void assign_list(const McjListVec& src, size_t off, size_t n) {
        if (n == 0u) {
            clear();
            return;
        }
        reserve_exact(n);
        McjGcDeferGuard _gd;
        if (n < static_cast<size_t>(len_)) {
            std::memset(ptr_ + n, 0, (static_cast<size_t>(len_) - n) * sizeof(McjObj*));
        }
        for (size_t i = 0; i < n; ++i) ptr_[i] = src[off + i];
        len_ = static_cast<uint32_t>(n);
    }

    // Caller must pin the owner of `src` if `src` resides inside a GC-managed object.
    // `src` must not alias `this->ptr_` (reserve_exact may reallocate and drop the old array).
    void append_span(McjObj* const* src, size_t n) {
        if (n == 0u) return;
        if (n > static_cast<size_t>(INT32_MAX) - static_cast<size_t>(len_)) mcj_throw_oom("array size overflow");
        size_t need = static_cast<size_t>(len_) + n;
        if (need > static_cast<size_t>(cap_)) {
            size_t nc = cap_ == 0u ? 8u : static_cast<size_t>(cap_) * 2u;
            while (nc < need) {
                if (nc > static_cast<size_t>(INT32_MAX) / 2u) { nc = need; break; }
                nc <<= 1;
            }
            reserve_exact(nc);
        }
        McjGcDeferGuard _gd;
        std::memmove(ptr_ + len_, src, n * sizeof(McjObj*));
        len_ += static_cast<uint32_t>(n);
    }

    void clone_from(const GcObjBuf& other) {
        if (this == &other) return;
        if (other.len_ == 0u) {
            clear();
            return;
        }
        McjGcKeep _ko(other.arr_);
        reserve_exact(other.len_);
        McjGcDeferGuard _gd;
        if (other.len_ < len_) {
            std::memset(ptr_ + other.len_, 0, static_cast<size_t>(len_ - other.len_) * sizeof(McjObj*));
        }
        if (ptr_ != other.ptr_) std::memcpy(ptr_, other.ptr_, static_cast<size_t>(other.len_) * sizeof(McjObj*));
        len_ = other.len_;
    }
};
static_assert(std::is_trivially_destructible_v<GcObjBuf>, "GcObjBuf must be trivially destructible");

struct McjVecIterator : McjObj {
    GcObjBuf snapshot;
    GcObjBuf value_keys;
    McjListBase* live_list = nullptr;
    McjObj* dyn_list = nullptr;
    McjTrampolineFn dyn_size = nullptr;
    McjTrampolineFn dyn_get = nullptr;
    McjMapBase* live_map = nullptr;
    TreeMapStd::iterator map_it{};
    TreeMapStd::iterator last_map_it{};
    McjObj* last_map_key = nullptr;
    McjPriorityQueueObj* live_pq = nullptr;
    size_t cursor = 0;
    int32_t last_ret = -1;
    uint32_t expected_mod = 0;
    bool is_map_keys = false;
    bool is_map_entries = false;
    bool is_map_values = false;
    bool use_map_it = false;
    bool map_it_at_end = false;
    bool has_last_map_it = false;
    bool map_unmod = false;
    bool check_map_mod = false;
    bool is_empty_singleton = false;

    McjVecIterator() noexcept : McjObj(&MCJ_CLS_java_util_ListIterator) {}
    explicit McjVecIterator(const GcObjBuf& shared_snapshot, size_t start = 0) noexcept
        : McjObj(&MCJ_CLS_java_util_ListIterator), snapshot(shared_snapshot), cursor(start) {}

    bool j_hasNext() override;
    McjObj* j_next() override;
    void mcj_trace(McjGcVisitor& v) override {
        if (live_list) v.visit(live_list);
        if (dyn_list) v.visit(dyn_list);
        if (live_map) v.visit(live_map);
        if (last_map_key) v.visit(last_map_key);
        if (live_pq) v.visit(live_pq);
        snapshot.trace(v);
        value_keys.trace(v);
    }
};
static_assert(std::is_trivially_destructible_v<TreeMapStd::iterator>,
              "map iterator must be trivially destructible for McjVecIterator McjGcTrivialPayload");

static McjObj* make_empty_iterator() {
    static McjVecIterator* const inst = []() {
        auto* p = new McjVecIterator();
        p->is_empty_singleton = true;
        mcj_gc_pin_object(p);
        return p;
    }();
    return inst;
}

struct McjIterEnumerationObj final : McjObj {
    using McjGcTrivialPayload = std::true_type;
    McjObj* iter = nullptr;
    explicit McjIterEnumerationObj(McjObj* it) noexcept
        : McjObj(&MCJ_CLS_java_util_Enumeration), iter(it) {}
    bool j_hasNext() override { return iter && iter->j_hasNext(); }
    McjObj* j_next() override {
        if (!iter) mcj_throw_nsee();
        return iter->j_next();
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (iter) v.visit(iter);
    }
};

static McjObj* make_empty_enumeration() {
    static McjIterEnumerationObj* const inst = []() {
        auto* p = new McjIterEnumerationObj(nullptr);
        mcj_gc_pin_object(p);
        return p;
    }();
    return inst;
}

// Compact 40 B trivial-payload Iterator/ListIterator for singleton lists.
struct McjSingletonIterObj final : McjObj {
    McjObj* elem = nullptr;
    int32_t cursor = 0; // 0 = before elem, 1 = after elem
    McjSingletonIterObj(McjObj* e, int32_t c = 0) noexcept
        : McjObj(&MCJ_CLS_java_util_ListIterator), elem(e), cursor(c) {}
    bool j_hasNext() override { return cursor == 0; }
    McjObj* j_next() override {
        if (cursor != 0) [[unlikely]] mcj_throw_nsee();
        cursor = 1;
        return elem;
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (elem) v.visit(elem);
    }
};

// Compact 32 B immutable singleton List for Collections.singletonList / List.of(1).
// Uses dedicated MCJ_CID_SINGLETON_LIST so is_builtin_list_cid() is false and callers never cast to McjListBase*.
struct McjSingletonListObj final : McjObj {
    McjObj* elem = nullptr;
    explicit McjSingletonListObj(McjObj* e) noexcept;
    McjObj* j_iterator() override;
    bool j_equals(McjObj* other) override;
    int32_t j_hashCode() override;
    McjString* j_toString() override;
    void mcj_trace(McjGcVisitor& v) override {
        if (elem) v.visit(elem);
    }
};

static const McjClassInfo* const kIfSingletonList[] = {
    &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_RandomAccess, &MCJ_CLS_java_io_Serializable
};
static const McjClassInfo kClsSingletonList = {
    MCJ_CID_SINGLETON_LIST,
    "java/util/Collections$SingletonList",
    "java.util.Collections$SingletonList",
    MCJ_ACC_PRIVATE | MCJ_ACC_STATIC | MCJ_ACC_FINAL,
    &MCJ_CLS_java_util_AbstractList,
    kIfSingletonList, 3,
    nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjSingletonListObj),
    nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
inline McjSingletonListObj::McjSingletonListObj(McjObj* e) noexcept
    : McjObj(&kClsSingletonList), elem(e) {}

static_assert(sizeof(McjSingletonListObj) <= 32u, "McjSingletonListObj must fit in 32 B");
static_assert(sizeof(McjSingletonIterObj) <= 40u, "McjSingletonIterObj must fit in 40 B");
static_assert(sizeof(McjFastIter) <= 48u && alignof(McjFastIter) <= 16u,
              "McjFastIter must fit in 48 B with <= 16 B alignment for stack iterators");
static_assert(sizeof(McjSingletonIterObj) <= 48u && alignof(McjSingletonIterObj) <= 16u,
              "McjSingletonIterObj must fit in 48 B stack iterator buffer");
#if MCJ_GC_MODE != 0
static_assert(sizeof(McjFastIter) == 48u, "McjFastIter must stay 48 B in GC=1");
static_assert(sizeof(McjSingletonListObj) == 32u, "McjSingletonListObj must stay 32 B in GC=1");
static_assert(sizeof(McjSingletonIterObj) == 40u, "McjSingletonIterObj must stay 40 B in GC=1");
#endif

const void* const kVptrMapEntry = mcj_init_vptr<McjMapEntryObj>();
const void* const kVptrFastIter = mcj_init_vptr<McjFastIter>(nullptr, McjFastIter::Kind::LIST, 0u);
const void* const kVptrVecIterator = mcj_init_vptr<McjVecIterator>();
const void* const kVptrSingletonIter = mcj_init_vptr<McjSingletonIterObj>(nullptr, 0);

static inline McjSingletonIterObj* as_singleton_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrSingletonIter ? static_cast<McjSingletonIterObj*>(o) : nullptr;
}

static inline McjFastIter* as_fast_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrFastIter ? static_cast<McjFastIter*>(o) : nullptr;
}

static inline McjVecIterator* as_vec_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrVecIterator ? static_cast<McjVecIterator*>(o) : nullptr;
}

[[gnu::noinline]] static McjMapEntryObj* as_map_entry_slow(McjObj* o, const void* vp) {
    if (vp == kVptrObj) return nullptr;
    const int32_t id = o->klass->cls_id;
    if (id < MCJ_CID_USER_BASE && id != MCJ_CID_MAP_SIMPLE_ENTRY && id != MCJ_CID_SIMPLE_IMMUTABLE_ENTRY) {
        return nullptr;
    }
    return dynamic_cast<McjMapEntryObj*>(o);
}

static inline McjMapEntryObj* as_map_entry(McjObj* o) {
    if (!o) return nullptr;
    const void* vp = obj_vptr(o);
    if (vp == kVptrMapEntry) [[likely]] return static_cast<McjMapEntryObj*>(o);
    return as_map_entry_slow(o, vp);
}

static inline bool is_builtin_list_cid(int32_t id) noexcept {
    return id == MCJ_CID_ARRAYLIST || id == MCJ_CID_LINKEDLIST || id == MCJ_CID_ARRAYDEQUE ||
           id == MCJ_CID_ABSTRACT_LIST || id == MCJ_CID_VECTOR || id == MCJ_CID_STACK ||
           id == MCJ_CID_CONCURRENT_LINKED_QUEUE || id == MCJ_CID_CONCURRENT_LINKED_DEQUE ||
           id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST;
}

static inline bool is_builtin_set_cid(int32_t id) noexcept {
    return id == MCJ_CID_HASHSET || id == MCJ_CID_LINKEDHASHSET || id == MCJ_CID_TREESET ||
           id == MCJ_CID_ENUM_SET || id == MCJ_CID_ABSTRACT_SET ||
           id == MCJ_CID_CONCURRENT_SKIP_LIST_SET || id == MCJ_CID_CHM_KEY_SET_VIEW ||
           id == MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet.cls_id;
}

[[gnu::noinline]] static bool is_list_like_slow(McjObj* o) {
    if (obj_vptr(o) == kVptrObj) return false;
    return dynamic_cast<McjListBase*>(o) != nullptr;
}

static inline bool is_list_like(McjObj* o) {
    if (!o) return false;
    const McjClassInfo* k = o->klass;
    int32_t id = k->cls_id;
    if (is_builtin_list_cid(id)) return true;
    if (id < MCJ_CID_USER_BASE) return false;
    if (k->hooks) return k->hooks->base_kind == MCJ_BASE_LIST;
    return is_list_like_slow(o);
}

static inline McjListBase* as_list_base(McjObj* o) {
    return is_list_like(o) ? static_cast<McjListBase*>(o) : nullptr;
}

static bool is_pq(McjObj* o) {
    return o && (o->klass->cls_id == MCJ_CID_PRIORITYQUEUE ||
                 o->klass->cls_id == MCJ_CID_PRIORITY_BLOCKING_QUEUE);
}

static McjTrampolineFn find_user_method_rec_uncached(const McjClassInfo* ci, const char* name, const char* desc, int depth = 0) {
    if (!ci || depth > 16) return nullptr;
    for (const McjClassInfo* c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->method_count; ++i) {
            const auto& m = c->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) return m.invoke;
        }
    }
    for (const McjClassInfo* c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->interface_count; ++i) {
            if (auto fn = find_user_method_rec_uncached(c->interfaces[i], name, desc, depth + 1)) return fn;
        }
    }
    return nullptr;
}

struct UserMethodCacheEntry {
    const McjClassInfo* ci;
    const char* name;
    const char* desc;
    McjTrampolineFn fn;
};
constexpr size_t kUserMethodCacheMask = 255u;
thread_local UserMethodCacheEntry tl_user_method_cache[kUserMethodCacheMask + 1u];

static McjTrampolineFn find_user_method_rec(const McjClassInfo* ci, const char* name, const char* desc) {
    if (!ci) return nullptr;
    size_t h = (reinterpret_cast<uintptr_t>(ci) >> 4) ^
               (reinterpret_cast<uintptr_t>(name) * 2654435761u) ^
               (reinterpret_cast<uintptr_t>(desc) >> 3);
    auto& e = tl_user_method_cache[h & kUserMethodCacheMask];
    if (__builtin_expect(e.ci == ci && e.name == name && e.desc == desc, 1)) return e.fn;
    McjTrampolineFn fn = find_user_method_rec_uncached(ci, name, desc, 0);
    e.ci = ci;
    e.name = name;
    e.desc = desc;
    e.fn = fn;
    return fn;
}

struct SiteMethodCacheEntry {
    const McjClassInfo* ci;
    McjTrampolineFn fn;
};
constexpr size_t kSiteMethodCacheMask = 31u;
static inline size_t site_method_cache_idx(const McjClassInfo* ci) noexcept {
    uintptr_t u = reinterpret_cast<uintptr_t>(ci);
    return ((u >> 4) ^ (u >> 9)) & kSiteMethodCacheMask;
}
thread_local SiteMethodCacheEntry tl_col_size_cache[kSiteMethodCacheMask + 1u];
thread_local SiteMethodCacheEntry tl_list_get_cache[kSiteMethodCacheMask + 1u];

static bool is_abstract_sequential_list_user(McjObj* o) {
    if (!o || !o->klass || o->klass->cls_id < MCJ_CID_USER_BASE) return false;
    for (const McjClassInfo* p = o->klass->super_class; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_LINKEDLIST) return false;
        if (p->cls_id == MCJ_CID_ABSTRACT_SEQUENTIAL_LIST) return true;
    }
    return false;
}

static McjTrampolineFn find_seq_list_iter(McjObj* o) {
    if (!is_abstract_sequential_list_user(o)) return nullptr;
    return find_user_method_rec(o->klass, "listIterator", "(I)Ljava/util/ListIterator;");
}

[[noreturn]] static void throw_list_uoe(const char* op, McjObj* self) {
    std::string msg(op);
    if (self && self->klass && self->klass->dot_name && self->klass->dot_name[0]) {
        msg += ": ";
        msg += self->klass->dot_name;
    }
    mcj_throw_uoe(msg.c_str());
}

[[noreturn]] static void throw_ioobe_index(int32_t idx) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "Index: %d", idx);
    mcj_throw_ioobe(buf);
}

static bool is_abstract_list_user(McjObj* o) {
    if (!o || !o->klass || o->klass->cls_id < MCJ_CID_USER_BASE) return false;
    for (const McjClassInfo* p = o->klass->super_class; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_ARRAYLIST || p->cls_id == MCJ_CID_LINKEDLIST ||
            p->cls_id == MCJ_CID_VECTOR || p->cls_id == MCJ_CID_STACK ||
            p->cls_id == MCJ_CID_ARRAYDEQUE || p->cls_id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST ||
            p->cls_id == MCJ_CID_CONCURRENT_LINKED_QUEUE || p->cls_id == MCJ_CID_CONCURRENT_LINKED_DEQUE) {
            return false;
        }
        if (p->cls_id == MCJ_CID_ABSTRACT_LIST || p->cls_id == MCJ_CID_ABSTRACT_SEQUENTIAL_LIST) {
            return true;
        }
    }
    return false;
}
inline McjListBase* as_concrete_list(McjObj* o) {
    if (!o) return nullptr;
    const McjClassInfo* k = o->klass;
    int32_t id = k->cls_id;
    if (is_builtin_list_cid(id)) return static_cast<McjListBase*>(o);
    if (id < MCJ_CID_USER_BASE) return nullptr;
    if (k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) return nullptr;
    if (is_abstract_list_user(o)) return nullptr;
    if (k->hooks) return static_cast<McjListBase*>(o);
    return is_list_like_slow(o) ? static_cast<McjListBase*>(o) : nullptr;
}

struct ListLockGuard {
    McjObj* obj = nullptr;
    explicit ListLockGuard(McjListBase* l) {
        McjListBase* r = l && l->is_subview ? l->sub.root : l;
        if (r && r->synchronized_ops) {
            obj = r;
            mcj_monitorenter(obj);
        }
    }
    ~ListLockGuard() {
        if (obj) mcj_monitorexit(obj);
    }
    ListLockGuard(const ListLockGuard&) = delete;
    ListLockGuard& operator=(const ListLockGuard&) = delete;
};

// Forward-declare LBQ internal hook from mcj_rt_concurrent.cpp
} // namespace

#ifdef MCJ_PROXY
McjTrampolineFn mcj_proxy_lookup(const McjClassInfo* ci, const char* name, const char* desc) {
    return find_user_method_rec(ci, name, desc);
}
#endif

#ifdef MCJ_PLUGIN_HOST
extern "C" McjTrampolineFn mcjc_plugin_lookup(McjObj* recv, const char* name, const char* desc) {
    if (!recv) mcj_throw_npe();
    // Class metadata and LLVM string literals live for the lifetime of the
    // loaded DSOs. Unlike the pointer-only runtime helper cache, the same
    // signature can come from different TUs or DSOs. Hash stable signature
    // bytes and compare the full key, including on cached misses.
    static thread_local UserMethodCacheEntry cache[64];
    const auto* ci = recv->klass;
    const size_t hash = (reinterpret_cast<uintptr_t>(ci) >> 4) ^
                        (static_cast<unsigned char>(name[0]) * 31u) ^
                        (static_cast<unsigned char>(name[1]) * 7u) ^ static_cast<unsigned char>(desc[1]);
    auto& e = cache[hash & 63u];
    if (e.ci == ci && (e.name == name || !std::strcmp(e.name, name)) &&
        (e.desc == desc || !std::strcmp(e.desc, desc))) return e.fn;
    e = {ci, name, desc, find_user_method_rec_uncached(ci, name, desc)};
    return e.fn;
}
#endif

namespace mcj_rt_internal {
bool is_lbq(McjObj* o);
int32_t lbq_size(McjObj* o);
bool lbq_offer(McjObj* o, McjObj* e);
bool lbq_offer_first(McjObj* o, McjObj* e);
McjObj* lbq_poll(McjObj* o);
McjObj* lbq_poll_last(McjObj* o);
McjObj* lbq_peek(McjObj* o);
McjObj* lbq_peek_last(McjObj* o);
bool lbq_contains(McjObj* o, McjObj* e);
bool lbq_remove(McjObj* o, McjObj* e);
void lbq_clear(McjObj* o);
} // namespace mcj_rt_internal

// Map implementation modes: HASH, LINKED, TREE, IDENTITY
enum class MapMode : uint8_t { HASH, LINKED, TREE, IDENTITY };
static_assert(static_cast<uint8_t>(MapMode::HASH) == 0u && static_cast<uint8_t>(MapMode::LINKED) == 1u,
              "MapMode::HASH/LINKED must remain 0/1 for range checks");

static McjObj* const kCachedBoolTrue = mcj_bool_true();
[[gnu::always_inline]] static inline McjObj* cached_bool_true() noexcept {
    return kCachedBoolTrue;
}

struct McjMapImpl {
    // Flat open-addressing slot for HASH, IDENTITY, and LINKED (zero per-entry malloc).
    // For LINKED, flat_table packs FlatSlot[cap] followed immediately by LinkNode[cap]
    // (total cap * 32 B) so probe stride and alignment stay identical to HASH/IDENTITY.
    struct FlatSlot {
        McjObj* key;
        McjObj* val;
        uint32_t hash;
        uint8_t state; // 0 = EMPTY, 1 = FULL, 2 = TOMBSTONE
    };
    struct LinkNode {
        int32_t prev;
        int32_t next;
    };
    // Compact sorted KV entry for small MapMode::TREE (<= kTreeSmallMax), backed by flat_table
    // (16 B/entry, zero malloc/dtor). Keeps is_flat() == false so open-addressing paths never
    // read TreeSlot as FlatSlot.
    struct TreeSlot {
        McjObj* key;
        McjObj* val;
    };
    static constexpr uint32_t kTreeSmallMax = 64u;
    static_assert(sizeof(FlatSlot) % alignof(LinkNode) == 0,
                  "FlatSlot size must preserve LinkNode alignment");
    static_assert(alignof(TreeSlot) <= alignof(FlatSlot),
                  "TreeSlot alignment must not exceed FlatSlot alignment");
    static constexpr uint32_t kFlatEnd = UINT32_MAX;

    // Hot fields packed into the first cache line for fast HASH/IDENTITY probes.
    FlatSlot* flat_slots = nullptr;
    McjByteArray* flat_table = nullptr; // GC-managed backing for flat_slots (zero malloc/free/dtor for cap<=256)
    uint32_t flat_cap = 0;   // power of 2 (0 when empty; starts at 8)
    uint32_t flat_len = 0;   // FULL slots
    uint32_t flat_used = 0;  // FULL + TOMBSTONE slots
    uint32_t mod_count = 0;
    MapMode mode = MapMode::HASH;
    bool allow_null_key = true;
    bool allow_null_val = true;
    bool access_order = false;
    bool unmodifiable = false;
    bool synchronized_ops = false;
    bool is_concurrent = false;

    // Compact 8-byte recursive futex lock (used as MapMutex on Linux/Android, shrinking
    // McjMapImpl to 80 B / McjMapBase to 112 B and removing pthread_mutex PLT calls and
    // zero-spin futex waits on uncontended/briefly-contended map and CHM shard writes).
    struct IdentLock {
        static constexpr uint32_t kWaiterBit = 0x80000000u;
        static constexpr uint32_t kTidMask = 0x7fffffffu;
        uint32_t owner; // 0 = unlocked; [30:0] = thread id; bit 31 = waiters may be sleeping
        uint32_t depth; // extra recursive depth (0 = held once); only touched by owner
        constexpr IdentLock() noexcept : owner(0u), depth(0u) {}
#if defined(__linux__) || defined(__ANDROID__)
        [[gnu::always_inline]] static uint32_t thread_id() noexcept {
            static std::atomic<uint32_t> next_id{1u};
            static constinit thread_local uint32_t tl_id = 0u;
            uint32_t id = tl_id;
            if (id == 0u) [[unlikely]] {
                id = next_id.fetch_add(1u, std::memory_order_relaxed);
                if (id == 0u || id > kTidMask) [[unlikely]] std::abort();
                tl_id = id;
            }
            return id;
        }
        [[gnu::noinline]] static void lock_slow(uint32_t* state, uint32_t tid) noexcept {
            for (int spin = 0; spin < 32; ++spin) {
                uint32_t cur = __atomic_load_n(state, __ATOMIC_RELAXED);
                if (cur == 0u) {
                    if (__atomic_compare_exchange_n(state, &cur, tid, false,
                                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                        return;
                    }
                }
                McjMapImpl::cpu_relax();
            }
            const int saved_errno = errno;
            for (;;) {
                uint32_t cur = __atomic_load_n(state, __ATOMIC_RELAXED);
                if (cur == 0u) {
                    // Preserve kWaiterBit so any other sleeping waiters are still woken.
                    if (__atomic_compare_exchange_n(state, &cur, tid | kWaiterBit, false,
                                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                        errno = saved_errno;
                        return;
                    }
                    continue;
                }
                if ((cur & kWaiterBit) == 0u) {
                    if (!__atomic_compare_exchange_n(state, &cur, cur | kWaiterBit, false,
                                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                        continue;
                    }
                    cur |= kWaiterBit;
                }
                (void)syscall(SYS_futex, state, FUTEX_WAIT_PRIVATE, static_cast<int>(cur),
                              nullptr, nullptr, 0);
            }
        }
        [[gnu::noinline]] static void wake_slow(uint32_t* state) noexcept {
            const int saved_errno = errno;
            (void)syscall(SYS_futex, state, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
            errno = saved_errno;
        }
        [[gnu::always_inline]] void lock() noexcept {
            const uint32_t tid = thread_id();
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(&owner, &expected, tid, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) [[likely]] {
                return;
            }
            if ((expected & kTidMask) == tid) [[likely]] {
                ++depth;
                return;
            }
            lock_slow(&owner, tid);
        }
        [[gnu::always_inline]] void unlock() noexcept {
            if (depth != 0u) [[unlikely]] {
                --depth;
                return;
            }
            const uint32_t old = __atomic_exchange_n(&owner, 0u, __ATOMIC_RELEASE);
            if ((old & kWaiterBit) != 0u) [[unlikely]] wake_slow(&owner);
        }
#endif
    };
    static_assert(sizeof(IdentLock) == sizeof(McjObj*), "IdentLock must match pointer size");
#if defined(__linux__) || defined(__ANDROID__)
    using MapMutex = IdentLock;
    static_assert(std::is_trivially_destructible_v<IdentLock> &&
                  std::is_nothrow_default_constructible_v<IdentLock>,
                  "IdentLock must be trivially destructible and nothrow default-constructible");
#else
    using MapMutex = std::recursive_mutex;
#endif

    static constexpr size_t kChmShards = 16u;
    // Pack lock-free reader metadata into cache line 0 and isolate mu on cache line 1
    // so concurrent get() probes touch one line instead of two without false sharing.
    struct alignas(64) ChmShard {
        uint64_t seq = 0; // seqlock (even = stable, odd = writing)
        McjByteArray* table = nullptr; // GC-managed backing (published with atomic release)
        FlatSlot* slots = nullptr;
        uint32_t cap = 0;
        std::atomic<uint32_t> len{0}; // updated under mu; read relaxed by size()/empty()
        uint32_t used = 0;
        uint32_t mod_count = 0;
        alignas(64) mutable MapMutex mu;
    };
    static_assert(sizeof(ChmShard) == 128u, "ChmShard must stay 128 B (2 cache lines)");

    union {
        const McjClassInfo* enum_elem_type;           // MapMode::TREE (EnumSet) only
        uint64_t flat_seq;                            // MapMode::IDENTITY seqlock (even = stable, odd = writing)
        struct { int32_t head; int32_t tail; } linked; // MapMode::LINKED only (-1 = empty)
        ChmShard* chm_shards;                         // MapMode::HASH (is_sharded()) only; owned by compute_state
    };
    union {
        McjObj* comparator; // MapMode::TREE only
        McjObj* defaults;   // Properties (MapMode::HASH) only
    };
    mutable MapMutex mu;
    [[gnu::always_inline]] void lock_ident() const noexcept(noexcept(mu.lock())) { mu.lock(); }
    [[gnu::always_inline]] void unlock_ident() const noexcept(noexcept(mu.unlock())) { mu.unlock(); }
    [[gnu::always_inline]] void lock_sync() const noexcept(noexcept(mu.lock())) { mu.lock(); }
    [[gnu::always_inline]] void unlock_sync() const noexcept(noexcept(mu.unlock())) { mu.unlock(); }

    // Per-key-hash compute serialization for ConcurrentHashMap/ConcurrentSkipListMap
    // so mu is NEVER held across user remapping callbacks (preventing get()-vs-compute()
    // lock-order deadlocks and eliminating whole-map stalls while keeping per-key atomicity).
    struct ComputeState {
        struct Entry {
            uint32_t hash;
            std::thread::id owner;
            int32_t depth;
        };
        std::mutex mu;
        std::condition_variable cv;
        uint32_t waiters = 0; // gates cv.notify_all() on active waiters
        std::vector<Entry> active;
        std::atomic<ChmShard*> shards{nullptr};
        ~ComputeState() { delete[] shards.load(std::memory_order_relaxed); }
    };
    std::unique_ptr<ComputeState> compute_state;

    // Promoted ordered storage (allocated lazily ONLY for MapMode::TREE with > kTreeSmallMax entries).
    struct TreeData {
        RbTreeMap entries;
        explicit TreeData(McjObj* cmp) noexcept : entries(cmp) {}
    };
    std::unique_ptr<TreeData> tree;

    explicit McjMapImpl(MapMode m) noexcept(std::is_nothrow_default_constructible_v<MapMutex>)
        : mode(m) {
        if (m == MapMode::LINKED) { linked.head = -1; linked.tail = -1; }
        else flat_seq = 0u;
        if (m == MapMode::TREE) comparator = nullptr;
        else defaults = nullptr;
    }
    ~McjMapImpl() = default;

    static inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
        asm volatile("yield" ::: "memory");
#else
        std::this_thread::yield();
#endif
    }
    struct SeqWriteGuard {
        uint64_t* seq;
        uint64_t s;
        explicit SeqWriteGuard(uint64_t* p) noexcept
            : seq(p), s(p ? __atomic_load_n(p, __ATOMIC_RELAXED) : 0u) {
            if (seq) {
                __atomic_store_n(seq, s + 1u, __ATOMIC_RELAXED);
                std::atomic_thread_fence(std::memory_order_acq_rel);
            }
        }
        ~SeqWriteGuard() noexcept {
            if (seq) __atomic_store_n(seq, s + 2u, __ATOMIC_RELEASE);
        }
        SeqWriteGuard(const SeqWriteGuard&) = delete;
        SeqWriteGuard& operator=(const SeqWriteGuard&) = delete;
    };
    static inline void slot_store(FlatSlot& dst, McjObj* k, McjObj* v, uint32_t h, uint8_t st) noexcept {
        __atomic_store_n(&dst.key, k, __ATOMIC_RELAXED);
        __atomic_store_n(&dst.val, v, __ATOMIC_RELAXED);
        __atomic_store_n(&dst.hash, h, __ATOMIC_RELAXED);
        __atomic_store_n(&dst.state, st, __ATOMIC_RELAXED);
    }
    static inline void slot_tombstone(FlatSlot& dst) noexcept {
        __atomic_store_n(&dst.state, uint8_t(2u), __ATOMIC_RELAXED);
        __atomic_store_n(&dst.key, static_cast<McjObj*>(nullptr), __ATOMIC_RELAXED);
        __atomic_store_n(&dst.val, static_cast<McjObj*>(nullptr), __ATOMIC_RELAXED);
    }
    static inline void slots_zero_atomic(FlatSlot* tbl, uint32_t cap) noexcept {
        for (uint32_t i = 0; i < cap; ++i) {
            __atomic_store_n(&tbl[i].state, uint8_t(0u), __ATOMIC_RELAXED);
            __atomic_store_n(&tbl[i].key, static_cast<McjObj*>(nullptr), __ATOMIC_RELAXED);
            __atomic_store_n(&tbl[i].val, static_cast<McjObj*>(nullptr), __ATOMIC_RELAXED);
            __atomic_store_n(&tbl[i].hash, uint32_t(0u), __ATOMIC_RELAXED);
        }
    }
    inline uint64_t* ident_seq_ptr() noexcept {
        return mode == MapMode::IDENTITY ? &flat_seq : nullptr;
    }
    inline bool is_sharded() const noexcept {
        return is_concurrent && mode == MapMode::HASH;
    }
    static inline size_t shard_idx(uint32_t h) noexcept {
        // h already folds raw_h ^ (raw_h >> 16), so bits [15:12] ^ [7:4] mix all 4 upper/mid nibbles.
        return ((h >> 12) ^ (h >> 4)) & (kChmShards - 1u);
    }
    [[gnu::always_inline]] inline ChmShard* load_shards() const noexcept {
        return __atomic_load_n(&chm_shards, __ATOMIC_ACQUIRE);
    }
    [[gnu::noinline, gnu::cold]] ChmShard* ensure_shards_slow() {
        std::lock_guard<std::mutex> lk(compute_state->mu);
        ChmShard* shs = __atomic_load_n(&chm_shards, __ATOMIC_RELAXED);
        if (!shs) {
            shs = new ChmShard[kChmShards]();
            compute_state->shards.store(shs, std::memory_order_release);
            __atomic_store_n(&chm_shards, shs, __ATOMIC_RELEASE);
        }
        return shs;
    }
    [[gnu::always_inline]] inline ChmShard* ensure_shards() {
        ChmShard* shs = load_shards();
        return shs ? shs : ensure_shards_slow();
    }
    static inline uint32_t slot_byte_off(const FlatSlot* tbl, const FlatSlot* sl) noexcept {
        return static_cast<uint32_t>(
            reinterpret_cast<const uint8_t*>(sl) - reinterpret_cast<const uint8_t*>(tbl));
    }
    struct LockfreeGetResult {
        McjObj* val;
        bool ok;
        bool found;
    };
    template <bool TrackMiss>
    [[gnu::always_inline]] inline LockfreeGetResult try_get_identity_lockfree_h(
        McjObj* k, uint32_t h, uint64_t* seq_out = nullptr, uint32_t* ins_off_out = nullptr) const noexcept {
        for (int attempt = 0; attempt < 8; ++attempt) {
            uint64_t s1 = __atomic_load_n(&flat_seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) [[unlikely]] { cpu_relax(); continue; }
            McjByteArray* tb = __atomic_load_n(&flat_table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                    if constexpr (TrackMiss) {
                        *seq_out = s1;
                        *ins_off_out = UINT32_MAX;
                    }
                    return {nullptr, true, false};
                }
                continue;
            }
            // Pin tb without touching its header cache line (tb->length / tb->elems.data()):
            // flat_slots and flat_cap sit in McjMapImpl's hot lines; validate seq == s1
            // before dereferencing so (tb, tbl, cap) are guaranteed consistent and live.
            McjGcKeep _ktb(tb);
            const FlatSlot* tbl = __atomic_load_n(&flat_slots, __ATOMIC_RELAXED);
            uint32_t cap = __atomic_load_n(&flat_cap, __ATOMIC_RELAXED);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) != s1) [[unlikely]] continue;
            bool found = false;
            McjObj* val = nullptr;
            const FlatSlot* first_tomb = nullptr;
            const FlatSlot* stop_sl = nullptr;
            if (tbl && cap > 0u) [[likely]] {
                const FlatSlot* end = tbl + cap;
                const FlatSlot* sl = tbl + (h & (cap - 1u));
                for (uint32_t probe = 0; probe < cap; ++probe) {
                    uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                    if (st == 0u) {
                        if constexpr (TrackMiss) stop_sl = sl;
                        break;
                    }
                    if (st == 1u) {
                        if (__atomic_load_n(&sl->key, __ATOMIC_RELAXED) == k) {
                            val = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                            found = true;
                            break;
                        }
                    } else if constexpr (TrackMiss) {
                        if (st == 2u && !first_tomb) first_tomb = sl;
                    }
                    if (++sl == end) [[unlikely]] sl = tbl;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                if constexpr (TrackMiss) {
                    *seq_out = s1;
                    const FlatSlot* dst = first_tomb ? first_tomb : stop_sl;
                    *ins_off_out = dst ? slot_byte_off(tbl, dst) : UINT32_MAX;
                }
                return {val, true, found};
            }
        }
        return {nullptr, false, false};
    }
    // Single-attempt lock-free identity probe: 0 = miss, 1 = hit (val_out set), 2 = retry.
    // Caller must keep the owning McjMapBase pinned; k is only compared by pointer address.
    [[gnu::always_inline]] uint8_t try_identity_lookup_once(McjObj* k, McjObj*& val_out) const noexcept {
        const uint64_t s1 = __atomic_load_n(&flat_seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u) [[unlikely]] return 0u;
        if (!(s1 & 1u)) [[likely]] {
            McjByteArray* tb = __atomic_load_n(&flat_table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] return 0u;
            } else {
                McjGcKeep _ktb(tb);
                const FlatSlot* tbl = __atomic_load_n(&flat_slots, __ATOMIC_RELAXED);
                const uint32_t cap = __atomic_load_n(&flat_cap, __ATOMIC_RELAXED);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1 && tbl && cap != 0u) [[likely]] {
                    const uint32_t h = compute_identity_flat_hash(k);
                    const FlatSlot* end = tbl + cap;
                    const FlatSlot* sl = tbl + (h & (cap - 1u));
                    for (uint32_t probe = 0u; probe < cap; ++probe) {
                        const uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                        if (st == 0u) {
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] return 0u;
                            break;
                        }
                        if (st == 1u && __atomic_load_n(&sl->key, __ATOMIC_RELAXED) == k) {
                            McjObj* v = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                                val_out = v;
                                return 1u;
                            }
                            break;
                        }
                        if (++sl == end) [[unlikely]] sl = tbl;
                    }
                }
            }
        }
        return 2u;
    }
    LockfreeGetResult try_get_identity_lockfree(McjObj* k) const noexcept {
        return try_get_identity_lockfree_h<false>(k, compute_identity_flat_hash(k));
    }
    template <bool TrackMiss>
    [[gnu::always_inline]] static inline bool sharded_try_get_lockfree(const ChmShard& sh, McjObj* k, uint32_t h,
                                  bool& found_out, McjObj*& val_out,
                                  uint64_t* seq_out = nullptr, uint32_t* ins_off_out = nullptr) {
        for (int attempt = 0; attempt < 8; ++attempt) {
            uint64_t s1 = __atomic_load_n(&sh.seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) [[unlikely]] { cpu_relax(); continue; }
            McjByteArray* tb = __atomic_load_n(&sh.table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                    found_out = false;
                    val_out = nullptr;
                    if constexpr (TrackMiss) {
                        *seq_out = s1;
                        *ins_off_out = UINT32_MAX;
                    }
                    return true;
                }
                continue;
            }
            McjGcKeep _ktb(tb);
            const FlatSlot* tbl = __atomic_load_n(&sh.slots, __ATOMIC_RELAXED);
            uint32_t cap = __atomic_load_n(&sh.cap, __ATOMIC_RELAXED);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) != s1) [[unlikely]] continue;
            if (!tbl || cap == 0u) [[unlikely]] {
                found_out = false;
                val_out = nullptr;
                if constexpr (TrackMiss) {
                    *seq_out = s1;
                    *ins_off_out = UINT32_MAX;
                }
                return true;
            }
            const FlatSlot* end = tbl + cap;
            const FlatSlot* sl = tbl + (h & (cap - 1u));
            bool found = false;
            bool retry = false;
            McjObj* val = nullptr;
            const FlatSlot* first_tomb = nullptr;
            const FlatSlot* stop_sl = nullptr;
            for (uint32_t probe = 0; probe < cap; ++probe) {
                uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                if (st == 0u) {
                    if constexpr (TrackMiss) stop_sl = sl;
                    break;
                }
                if (st == 1u) {
                    if (__atomic_load_n(&sl->hash, __ATOMIC_RELAXED) == h) {
                        McjObj* sk = __atomic_load_n(&sl->key, __ATOMIC_RELAXED);
                        McjObj* sv = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                        if (sk == k) {
                            found = true;
                            val = sv;
                            break;
                        }
                        if (sk) {
                            McjGcKeep _ksk(sk), _ksv(sv);
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) != s1) [[unlikely]] { retry = true; break; }
                            if (sk->klass->cls_id == MCJ_CID_STRING) {
                                if (k->klass->cls_id == MCJ_CID_STRING &&
                                    static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data) {
                                    found_out = true;
                                    val_out = sv;
                                    return true;
                                }
                            } else {
                                if (sk->j_equals(k)) {
                                    found_out = true;
                                    val_out = sv;
                                    return true;
                                }
                                if (__atomic_load_n(&sh.seq, __ATOMIC_ACQUIRE) != s1) [[unlikely]] { retry = true; break; }
                            }
                        }
                    }
                } else if constexpr (TrackMiss) {
                    if (st == 2u && !first_tomb) first_tomb = sl;
                }
                if (++sl == end) [[unlikely]] sl = tbl;
            }
            if (retry) [[unlikely]] continue;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                found_out = found;
                val_out = val;
                if constexpr (TrackMiss) {
                    *seq_out = s1;
                    const FlatSlot* dst = first_tomb ? first_tomb : stop_sl;
                    *ins_off_out = dst ? slot_byte_off(tbl, dst) : UINT32_MAX;
                }
                return true;
            }
        }
        return false;
    }
    [[gnu::noinline]] void shard_rehash(ChmShard& sh, uint32_t new_cap) {
        if (new_cap < 8u) new_cap = 8u;
        if (new_cap > static_cast<uint32_t>(INT32_MAX / sizeof(FlatSlot))) mcj_throw_oom();
        int32_t alloc_bytes = static_cast<int32_t>(new_cap * sizeof(FlatSlot));
        McjGcKeep _ko(owner_obj());
        McjByteArray* ntb = mcj_alloc_flat_bytes(alloc_bytes);
        auto* nt = reinterpret_cast<FlatSlot*>(ntb->elems.data());
        uint32_t mask = new_cap - 1u;
        FlatSlot* old = sh.slots;
        uint32_t old_cap = sh.cap;
        uint32_t copied = 0;
        if (old) {
            for (uint32_t i = 0; i < old_cap; ++i) {
                if (old[i].state == 1u) {
                    uint32_t idx = old[i].hash & mask;
                    while (nt[idx].state == 1u) idx = (idx + 1u) & mask;
                    nt[idx] = old[i];
                    ++copied;
                }
            }
        }
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            __atomic_store_n(&sh.table, ntb, __ATOMIC_RELEASE);
            __atomic_store_n(&sh.slots, nt, __ATOMIC_RELAXED);
            __atomic_store_n(&sh.cap, new_cap, __ATOMIC_RELAXED);
            sh.len.store(copied, std::memory_order_relaxed);
            sh.used = copied;
            ++sh.mod_count;
        }
    }
    [[gnu::noinline, gnu::cold]] McjObj* shard_insert_grow(ChmShard& sh, McjObj* k, McjObj* v, uint32_t h) {
        McjGcKeep _kk(k), _kv(v);
        uint32_t cap = sh.cap;
        uint32_t cur_len = sh.len.load(std::memory_order_relaxed);
        uint32_t next_cap = (cap == 0u) ? 8u : ((cur_len * 2u < cap) ? cap : (cap << 1));
        shard_rehash(sh, next_cap);
        FlatSlot* tbl = sh.slots;
        uint32_t mask = sh.cap - 1u;
        uint32_t dst = h & mask;
        while (tbl[dst].state == 1u) dst = (dst + 1u) & mask;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            slot_store(tbl[dst], k, v, h, 1u);
            sh.len.store(sh.len.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
            ++sh.used;
            ++sh.mod_count;
        }
        return nullptr;
    }
    static uint32_t shard_find_idx_locked(const ChmShard& sh, McjObj* k, uint32_t h) {
    restart:
        FlatSlot* tbl = sh.slots;
        uint32_t cap = sh.cap;
        if (!tbl || sh.len.load(std::memory_order_relaxed) == 0u) return cap;
        uint32_t mask = cap - 1u;
        uint32_t idx = h & mask;
        uint32_t mc = sh.mod_count;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = tbl[idx].state;
            if (st == 0u) return cap;
            if (st == 1u && tbl[idx].hash == h) {
                McjObj* sk = tbl[idx].key;
                if (sk == k) return idx;
                if (sk && k) {
                    if (sk->klass->cls_id == MCJ_CID_STRING) {
                        if (k->klass->cls_id == MCJ_CID_STRING &&
                            static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data) {
                            return idx;
                        }
                    } else {
                        bool eq = sk->j_equals(k);
                        if (sh.slots != tbl || sh.mod_count != mc) [[unlikely]] goto restart;
                        if (eq) return idx;
                    }
                }
            }
            idx = (idx + 1u) & mask;
        }
        return cap;
    }
    // Sharded maps (ConcurrentHashMap) reject null keys and values, so return value != nullptr iff found.
    [[gnu::noinline]] static McjObj* sharded_get_val_slow(const ChmShard& sh, McjObj* k, uint32_t h) {
        std::lock_guard<MapMutex> lk(sh.mu);
        uint32_t idx = shard_find_idx_locked(sh, k, h);
        return (idx < sh.cap) ? sh.slots[idx].val : nullptr;
    }
    [[gnu::noinline]] static McjObj* sharded_get_val_retry(const ChmShard& sh, McjObj* k, uint32_t h) {
        bool f = false;
        McjObj* v = nullptr;
        if (sharded_try_get_lockfree<false>(sh, k, h, f, v)) [[likely]] return v;
        return sharded_get_val_slow(sh, k, h);
    }
    // Fast equality check for an already-fetched non-identical (sk, sv) slot under seqlock s1.
    // Exactly 6 integer ABI args (sh, k, h, sk, sv, s1); falls back to full retry on mismatch/race.
    [[gnu::noinline]] static McjObj* sharded_get_val_eq_slot(const ChmShard& sh, McjObj* k, uint32_t h,
                                                             McjObj* sk, McjObj* sv, uint64_t s1) {
        if (sk) [[likely]] {
            McjGcKeep _ksk(sk), _ksv(sv);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                if (sk->klass->cls_id == MCJ_CID_STRING) {
                    if (k->klass->cls_id == MCJ_CID_STRING &&
                        static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data) [[likely]] {
                        return sv;
                    }
                } else if (sk->j_equals(k)) [[likely]] {
                    return sv;
                }
            }
        }
        return sharded_get_val_retry(sh, k, h);
    }
    // Single-attempt identity-only lock-free probe (no equals/memcmp/EH frame/retry loop).
    [[gnu::noinline]] static McjObj* sharded_get_val_h(const ChmShard& sh, McjObj* k, uint32_t h) {
        const uint64_t s1 = __atomic_load_n(&sh.seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u) [[unlikely]] return nullptr;
        if (!(s1 & 1u)) [[likely]] {
            McjByteArray* tb = __atomic_load_n(&sh.table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] return nullptr;
            } else {
                McjObj* eq_sk = nullptr;
                McjObj* eq_sv = nullptr;
                {
                    McjGcKeep _ktb(tb);
                    const FlatSlot* tbl = __atomic_load_n(&sh.slots, __ATOMIC_RELAXED);
                    const uint32_t cap = __atomic_load_n(&sh.cap, __ATOMIC_RELAXED);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1 && tbl && cap != 0u) [[likely]] {
                        const FlatSlot* end = tbl + cap;
                        const FlatSlot* sl = tbl + (h & (cap - 1u));
                        for (uint32_t probe = 0; probe < cap; ++probe) {
                            const uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                            if (st == 0u) {
                                std::atomic_thread_fence(std::memory_order_acquire);
                                if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] return nullptr;
                                break;
                            }
                            if (st == 1u) {
                                McjObj* sk = __atomic_load_n(&sl->key, __ATOMIC_RELAXED);
                                if (sk == k) [[likely]] {
                                    McjObj* sv = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                                    std::atomic_thread_fence(std::memory_order_acquire);
                                    if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] return sv;
                                    break;
                                }
                                if (__atomic_load_n(&sl->hash, __ATOMIC_RELAXED) == h) {
                                    eq_sk = sk;
                                    eq_sv = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                                    break;
                                }
                            }
                            if (++sl == end) [[unlikely]] sl = tbl;
                        }
                    }
                }
                if (eq_sk) return sharded_get_val_eq_slot(sh, k, h, eq_sk, eq_sv, s1);
            }
        }
        return sharded_get_val_retry(sh, k, h);
    }
    [[gnu::noinline]] static McjObj* sharded_get_val_obj(const ChmShard* shs, McjObj* k) {
        uint32_t h = static_cast<uint32_t>(k->j_hashCode());
        h ^= h >> 16;
        return sharded_get_val_h(shs[shard_idx(h)], k, h);
    }
    inline McjObj* sharded_get_val(McjObj* k) const {
        if (!k) [[unlikely]] mcj_throw_npe();
        const ChmShard* shs = load_shards();
        if (!shs) [[unlikely]] return nullptr;
        if (k->klass->cls_id == MCJ_CID_STRING) {
            auto* s = static_cast<McjString*>(k);
            if (s->data.hash_ready()) [[likely]] {
                uint32_t h = static_cast<uint32_t>(__atomic_load_n(&s->cached_hash, __ATOMIC_RELAXED));
                h ^= h >> 16;
                return sharded_get_val_h(shs[shard_idx(h)], k, h);
            }
        }
        return sharded_get_val_obj(shs, k);
    }
    inline McjObj* sharded_get_val(McjObj* k, bool* found) const {
        McjObj* v = sharded_get_val(k);
        if (found) *found = (v != nullptr);
        return v;
    }
    // Caller must hold sh.mu and guarantee k != nullptr, v != nullptr.
    [[gnu::noinline]] McjObj* sharded_put_reprobe_locked(ChmShard& sh, McjObj* k, McjObj* v, uint32_t h,
                                                         bool only_if_absent) {
    restart:
        FlatSlot* tbl = sh.slots;
        const uint32_t cap = sh.cap;
        if (cap == 0u) [[unlikely]] return shard_insert_grow(sh, k, v, h);
        FlatSlot* end = tbl + cap;
        FlatSlot* sl = tbl + (h & (cap - 1u));
        const uint32_t mc = sh.mod_count;
        FlatSlot* first_tomb = nullptr;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            const uint8_t st = sl->state;
            if (st == 0u) break;
            if (st == 2u) [[unlikely]] {
                if (!first_tomb) first_tomb = sl;
            } else if (sl->hash == h) {
                McjObj* sk = sl->key;
                bool match = (sk == k);
                if (!match && sk) {
                    if (sk->klass->cls_id == MCJ_CID_STRING) {
                        match = (k->klass->cls_id == MCJ_CID_STRING &&
                                 static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data);
                    } else {
                        match = sk->j_equals(k);
                        if (sh.slots != tbl || sh.mod_count != mc) [[unlikely]] goto restart;
                    }
                }
                if (match) {
                    McjObj* old = sl->val;
                    if ((only_if_absent && old != nullptr) || old == v) return old;
                    {
                        McjGcDeferGuard _gd;
                        SeqWriteGuard _sw(&sh.seq);
                        __atomic_store_n(&sl->val, v, __ATOMIC_RELAXED);
                    }
                    return old;
                }
            }
            if (++sl == end) [[unlikely]] sl = tbl;
        }
        FlatSlot* dst = first_tomb ? first_tomb : sl;
        const bool was_empty = (dst->state == 0u);
        const uint32_t cur_len = sh.len.load(std::memory_order_relaxed);
        if (cur_len >= cap - (cap >> 2) ||
            (was_empty && static_cast<uint64_t>(sh.used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) [[unlikely]] {
            return shard_insert_grow(sh, k, v, h);
        }
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            slot_store(*dst, k, v, h, 1u);
            sh.len.store(cur_len + 1u, std::memory_order_relaxed);
            sh.used += static_cast<uint32_t>(was_empty);
            ++sh.mod_count;
        }
        return nullptr;
    }
    [[gnu::noinline]] McjObj* sharded_put_locked(ChmShard& sh, McjObj* k, McjObj* v, uint32_t h,
                                                 bool only_if_absent) {
        std::lock_guard<MapMutex> lk(sh.mu);
        return sharded_put_reprobe_locked(sh, k, v, h, only_if_absent);
    }
    // Packed into 6 integer ABI args (this, sh, k, v, h|(ins_off<<32), probe_seq) for zero stack spills.
    [[gnu::noinline]] McjObj* sharded_put_if_absent_locked(ChmShard& sh, McjObj* k, McjObj* v,
                                                           uint64_t h_off, uint64_t probe_seq) {
        const uint32_t h = static_cast<uint32_t>(h_off);
        const uint32_t ins_off = static_cast<uint32_t>(h_off >> 32);
        std::lock_guard<MapMutex> lk(sh.mu);
        const uint32_t cap = sh.cap;
        if ((probe_seq & 1u) == 0u &&
            ins_off < cap * static_cast<uint32_t>(sizeof(FlatSlot)) &&
            __atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == probe_seq) [[likely]] {
            auto* dst = reinterpret_cast<FlatSlot*>(reinterpret_cast<uint8_t*>(sh.slots) + ins_off);
            const bool was_empty = (dst->state == 0u);
            const uint32_t cur_len = sh.len.load(std::memory_order_relaxed);
            if (cur_len >= cap - (cap >> 2) ||
                (was_empty && static_cast<uint64_t>(sh.used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) [[unlikely]] {
                return shard_insert_grow(sh, k, v, h);
            }
            {
                McjGcDeferGuard _gd;
                SeqWriteGuard _sw(&sh.seq);
                slot_store(*dst, k, v, h, 1u);
                sh.len.store(cur_len + 1u, std::memory_order_relaxed);
                sh.used += static_cast<uint32_t>(was_empty);
                ++sh.mod_count;
            }
            return nullptr;
        }
        return sharded_put_reprobe_locked(sh, k, v, h, true);
    }
    [[gnu::noinline]] McjObj* sharded_put_if_absent_slow(ChmShard& sh, McjObj* k, McjObj* v, uint32_t h) {
        bool f = false;
        McjObj* existing = nullptr;
        uint64_t seq = 0;
        uint32_t ins_off = UINT32_MAX;
        if (sharded_try_get_lockfree<true>(sh, k, h, f, existing, &seq, &ins_off)) [[likely]] {
            if (f && existing != nullptr) return existing;
            if (!f && ins_off != UINT32_MAX) {
                return sharded_put_if_absent_locked(sh, k, v, (static_cast<uint64_t>(ins_off) << 32) | h, seq);
            }
        }
        return sharded_put_locked(sh, k, v, h, true);
    }
    [[gnu::noinline, gnu::cold]] McjObj* sharded_put_if_absent_init(McjObj* k, McjObj* v, uint32_t h) {
        ChmShard* shs = ensure_shards_slow();
        return sharded_put_locked(shs[shard_idx(h)], k, v, h, true);
    }
    [[gnu::noinline]] McjObj* sharded_put_if_absent_h(ChmShard& sh, McjObj* k, McjObj* v, uint32_t h) {
        const uint64_t s1 = __atomic_load_n(&sh.seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u) [[unlikely]] return sharded_put_locked(sh, k, v, h, true);
        if (!(s1 & 1u)) [[likely]] {
            McjByteArray* tb = __atomic_load_n(&sh.table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                return sharded_put_locked(sh, k, v, h, true);
            }
            uint32_t ins_off = UINT32_MAX;
            bool miss_ok = false;
            {
                McjGcKeep _ktb(tb);
                const FlatSlot* tbl = __atomic_load_n(&sh.slots, __ATOMIC_RELAXED);
                const uint32_t cap = __atomic_load_n(&sh.cap, __ATOMIC_RELAXED);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1 && tbl && cap != 0u) [[likely]] {
                    const FlatSlot* end = tbl + cap;
                    const FlatSlot* sl = tbl + (h & (cap - 1u));
                    const FlatSlot* first_tomb = nullptr;
                    for (uint32_t probe = 0; probe < cap; ++probe) {
                        const uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                        if (st == 0u) {
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                                ins_off = slot_byte_off(tbl, first_tomb ? first_tomb : sl);
                                miss_ok = true;
                            }
                            break;
                        }
                        if (st == 1u) {
                            if (__atomic_load_n(&sl->hash, __ATOMIC_RELAXED) == h) {
                                if (__atomic_load_n(&sl->key, __ATOMIC_RELAXED) == k) [[likely]] {
                                    McjObj* sv = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                                    std::atomic_thread_fence(std::memory_order_acquire);
                                    if (__atomic_load_n(&sh.seq, __ATOMIC_RELAXED) == s1 && sv != nullptr) [[likely]] {
                                        return sv;
                                    }
                                }
                                break;
                            }
                        } else if (st == 2u && !first_tomb) {
                            first_tomb = sl;
                        }
                        if (++sl == end) [[unlikely]] sl = tbl;
                    }
                }
            }
            if (miss_ok) {
                return sharded_put_if_absent_locked(sh, k, v, (static_cast<uint64_t>(ins_off) << 32) | h, s1);
            }
        }
        return sharded_put_if_absent_slow(sh, k, v, h);
    }
    [[gnu::noinline]] McjObj* sharded_put_if_absent_obj(McjObj* k, McjObj* v) {
        uint32_t h = static_cast<uint32_t>(k->j_hashCode());
        h ^= h >> 16;
        ChmShard* shs = load_shards();
        if (!shs) [[unlikely]] return sharded_put_if_absent_init(k, v, h);
        return sharded_put_if_absent_h(shs[shard_idx(h)], k, v, h);
    }
    [[gnu::noinline]] McjObj* sharded_put_if_absent(McjObj* k, McjObj* v) {
        if (k->klass->cls_id == MCJ_CID_STRING) {
            auto* s = static_cast<McjString*>(k);
            if (s->data.hash_ready()) [[likely]] {
                uint32_t h = static_cast<uint32_t>(__atomic_load_n(&s->cached_hash, __ATOMIC_RELAXED));
                h ^= h >> 16;
                ChmShard* shs = load_shards();
                if (!shs) [[unlikely]] return sharded_put_if_absent_init(k, v, h);
                return sharded_put_if_absent_h(shs[shard_idx(h)], k, v, h);
            }
        }
        return sharded_put_if_absent_obj(k, v);
    }
    // Caller guarantees k != nullptr && v != nullptr (ConcurrentHashMap rejects null keys/values).
    McjObj* sharded_put(McjObj* k, McjObj* v, bool only_if_absent) {
        if (only_if_absent) return sharded_put_if_absent(k, v);
        const uint32_t h = hash_key_nonident_nonnull(k);
        ChmShard* shs = ensure_shards();
        return sharded_put_locked(shs[shard_idx(h)], k, v, h, false);
    }
    bool sharded_set_existing(McjObj* k, McjObj* new_val, McjObj** old_out, bool check_null_val) {
        if (!k) mcj_throw_npe();
        if (check_null_val && !new_val) mcj_throw_npe();
        uint32_t h = hash_key_nonident_nonnull(k);
        ChmShard* shs = load_shards();
        if (!shs) return false;
        ChmShard& sh = shs[shard_idx(h)];
        std::lock_guard<MapMutex> lk(sh.mu);
        uint32_t idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap) return false;
        if (old_out) *old_out = sh.slots[idx].val;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            __atomic_store_n(&sh.slots[idx].val, new_val, __ATOMIC_RELAXED);
        }
        return true;
    }
    bool sharded_replace_if_eq(McjObj* k, McjObj* old_v, McjObj* new_v) {
        if (!k || !old_v || !new_v) mcj_throw_npe();
        uint32_t h = hash_key_nonident_nonnull(k);
        ChmShard* shs = load_shards();
        if (!shs) return false;
        ChmShard& sh = shs[shard_idx(h)];
        std::lock_guard<MapMutex> lk(sh.mu);
        uint32_t idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap || !java_eq(sh.slots[idx].val, old_v)) return false;
        idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap) return false;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            __atomic_store_n(&sh.slots[idx].val, new_v, __ATOMIC_RELAXED);
        }
        return true;
    }
    McjObj* sharded_remove_key(McjObj* k, bool* existed) {
        uint32_t h = hash_key_nonident_nonnull(k);
        ChmShard* shs = load_shards();
        if (!shs) {
            if (existed) *existed = false;
            return nullptr;
        }
        ChmShard& sh = shs[shard_idx(h)];
        std::lock_guard<MapMutex> lk(sh.mu);
        uint32_t idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap) {
            if (existed) *existed = false;
            return nullptr;
        }
        McjObj* old = sh.slots[idx].val;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            slot_tombstone(sh.slots[idx]);
            sh.len.store(sh.len.load(std::memory_order_relaxed) - 1u, std::memory_order_relaxed);
            ++sh.mod_count;
        }
        if (existed) *existed = true;
        return old;
    }
    bool sharded_remove_if_eq(McjObj* k, McjObj* v) {
        if (!v) return false;
        uint32_t h = hash_key_nonident_nonnull(k);
        ChmShard* shs = load_shards();
        if (!shs) return false;
        ChmShard& sh = shs[shard_idx(h)];
        std::lock_guard<MapMutex> lk(sh.mu);
        uint32_t idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap || !java_eq(sh.slots[idx].val, v)) return false;
        idx = shard_find_idx_locked(sh, k, h);
        if (idx >= sh.cap) return false;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&sh.seq);
            slot_tombstone(sh.slots[idx]);
            sh.len.store(sh.len.load(std::memory_order_relaxed) - 1u, std::memory_order_relaxed);
            ++sh.mod_count;
        }
        return true;
    }

    inline const McjObj* owner_obj() const noexcept {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
        return reinterpret_cast<const McjObj*>(
            reinterpret_cast<const uint8_t*>(this) - offsetof(McjMapBase, impl_storage));
#pragma GCC diagnostic pop
    }
    inline bool is_flat() const noexcept {
        return mode == MapMode::HASH || mode == MapMode::IDENTITY || mode == MapMode::LINKED;
    }
    inline bool is_linked() const noexcept { return mode == MapMode::LINKED; }
    inline bool is_tree() const noexcept { return mode == MapMode::TREE; }
    inline bool is_tree_small() const noexcept { return mode == MapMode::TREE && !tree; }
    inline TreeSlot* tree_slots() noexcept { return reinterpret_cast<TreeSlot*>(flat_slots); }
    inline const TreeSlot* tree_slots() const noexcept { return reinterpret_cast<const TreeSlot*>(flat_slots); }
    static inline LinkNode* links_of(FlatSlot* tbl, uint32_t cap) noexcept {
        return reinterpret_cast<LinkNode*>(tbl + cap);
    }
    static inline const LinkNode* links_of(const FlatSlot* tbl, uint32_t cap) noexcept {
        return reinterpret_cast<const LinkNode*>(tbl + cap);
    }
    static inline void linked_append_to(LinkNode* lnk, int32_t& head, int32_t& tail, int32_t idx) noexcept {
        lnk[idx].prev = tail;
        lnk[idx].next = -1;
        if (tail >= 0) lnk[tail].next = idx;
        else head = idx;
        tail = idx;
    }
    inline void linked_unlink(LinkNode* lnk, int32_t idx) noexcept {
        int32_t p = lnk[idx].prev;
        int32_t n = lnk[idx].next;
        if (p >= 0) lnk[p].next = n;
        else linked.head = n;
        if (n >= 0) lnk[n].prev = p;
        else linked.tail = p;
        lnk[idx].prev = -1;
        lnk[idx].next = -1;
    }
    inline void linked_move_to_tail(uint32_t uidx) noexcept {
        int32_t idx = static_cast<int32_t>(uidx);
        if (linked.tail == idx) return;
        McjGcDeferGuard _gd;
        LinkNode* lnk = links_of(flat_slots, flat_cap);
        linked_unlink(lnk, idx);
        linked_append_to(lnk, linked.head, linked.tail, idx);
        ++mod_count;
    }
    inline size_t size() const noexcept {
        if (is_sharded()) {
            ChmShard* shs = load_shards();
            if (!shs) return 0u;
            size_t total = 0u;
            for (size_t i = 0u; i < kChmShards; ++i) {
                total += shs[i].len.load(std::memory_order_relaxed);
            }
            return total;
        }
        if (is_tree() && tree) return tree->entries.size();
        return static_cast<size_t>(flat_len);
    }
    inline bool empty() const noexcept {
        if (is_sharded()) {
            ChmShard* shs = load_shards();
            if (!shs) return true;
            for (size_t i = 0u; i < kChmShards; ++i) {
                if (shs[i].len.load(std::memory_order_relaxed) != 0u) return false;
            }
            return true;
        }
        return size() == 0u;
    }

    static inline uint32_t compute_identity_flat_hash(McjObj* k) noexcept {
        // Internal slot hash only (never exposed via System.identityHashCode).
        uint64_t x = reinterpret_cast<uintptr_t>(k);
        x ^= x >> 32;
        return static_cast<uint32_t>((x * 0x9e3779b97f4a7c15ULL) >> 32);
    }

    [[gnu::always_inline]] static inline uint32_t hash_key_nonident_nonnull(McjObj* k) {
        uint32_t h;
        if (k->klass->cls_id == MCJ_CID_STRING) {
            auto* s = static_cast<McjString*>(k);
            if (s->data.hash_ready()) [[likely]] {
                h = static_cast<uint32_t>(__atomic_load_n(&s->cached_hash, __ATOMIC_RELAXED));
            } else {
                h = static_cast<uint32_t>(s->j_hashCode());
            }
        } else {
            h = static_cast<uint32_t>(k->j_hashCode());
        }
        return h ^ (h >> 16);
    }

    static inline uint32_t hash_key_nonident(McjObj* k) {
        if (!k) return 0u;
        return hash_key_nonident_nonnull(k);
    }

    inline uint32_t compute_flat_hash(McjObj* k) const {
        if (mode == MapMode::IDENTITY) return compute_identity_flat_hash(k);
        return hash_key_nonident(k);
    }

    [[gnu::noinline]] void flat_rehash(uint32_t new_cap) {
        const bool is_lnk = (mode == MapMode::LINKED);
        const uint32_t min_cap = is_lnk ? 4u : 8u;
        if (new_cap < min_cap) new_cap = min_cap;
        const size_t stride = is_lnk ? (sizeof(FlatSlot) + sizeof(LinkNode)) : sizeof(FlatSlot);
        if (new_cap > static_cast<uint32_t>(INT32_MAX / stride)) mcj_throw_oom();
        int32_t alloc_bytes = static_cast<int32_t>(static_cast<size_t>(new_cap) * stride);
        McjGcKeep _ko(owner_obj());
        McjByteArray* ntb = mcj_alloc_flat_bytes(alloc_bytes);
        auto* nt = reinterpret_cast<FlatSlot*>(ntb->elems.data());
        uint32_t mask = new_cap - 1u;
        FlatSlot* old = flat_slots;
        uint32_t old_cap = flat_cap;
        uint32_t copied = 0;
        int32_t new_head = -1;
        int32_t new_tail = -1;
        if (old && flat_len > 0u) {
            if (is_lnk) {
                const LinkNode* olnk = links_of(old, old_cap);
                LinkNode* nlnk = links_of(nt, new_cap);
                for (int32_t cur = linked.head; cur >= 0; cur = olnk[cur].next) {
                    uint32_t idx = old[cur].hash & mask;
                    while (nt[idx].state == 1u) idx = (idx + 1u) & mask;
                    nt[idx] = old[cur];
                    linked_append_to(nlnk, new_head, new_tail, static_cast<int32_t>(idx));
                    ++copied;
                }
            } else {
                FlatSlot* const nend = nt + new_cap;
                const FlatSlot* const oend = old + old_cap;
                for (const FlatSlot* sl = old; sl != oend; ++sl) {
                    if (old_cap >= 64u && sl + 4 < oend && sl[4].state == 1u) {
                        __builtin_prefetch(nt + (sl[4].hash & mask), 1, 1);
                    }
                    if (sl->state == 1u) {
                        FlatSlot* dst = nt + (sl->hash & mask);
                        while (dst->state != 0u) {
                            if (++dst == nend) [[unlikely]] dst = nt;
                        }
                        *dst = *sl;
                        ++copied;
                    }
                }
            }
        }
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(ident_seq_ptr());
            __atomic_store_n(&flat_table, ntb, __ATOMIC_RELEASE);
            __atomic_store_n(&flat_slots, nt, __ATOMIC_RELAXED);
            __atomic_store_n(&flat_cap, new_cap, __ATOMIC_RELAXED);
            __atomic_store_n(&flat_len, copied, __ATOMIC_RELAXED);
            flat_used = copied;
            if (is_lnk) {
                linked.head = new_head;
                linked.tail = new_tail;
            }
            ++mod_count;
        }
    }

    void reserve(int32_t expected) {
        if (is_sharded() || !is_flat() || expected <= 0 || expected > 65536) return;
        uint32_t want = static_cast<uint32_t>(expected);
        uint32_t cap = 8u;
        while (cap < want) cap <<= 1;
        if (cap <= flat_cap) return;
        flat_rehash(cap);
    }

    [[gnu::noinline, gnu::cold]] FlatSlot* flat_find_slot_null() const noexcept {
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (!tbl || flat_len == 0u) return nullptr;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = tbl[probe].state;
            if (st == 0u) return nullptr;
            if (st == 1u && tbl[probe].key == nullptr) return &tbl[probe];
        }
        return nullptr;
    }

    // Returns matching FlatSlot* or nullptr (avoids index divide/multiply by sizeof(FlatSlot);
    // safe against re-entrant equals). Caller guarantees k != nullptr.
    FlatSlot* flat_find_slot_nonident_nonnull(McjObj* k, uint32_t h) const {
    restart:
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (!tbl || flat_len == 0u) [[unlikely]] return nullptr;
        const uint32_t mc = mod_count;
        FlatSlot* end = tbl + cap;
        FlatSlot* sl = tbl + (h & (cap - 1u));
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = sl->state;
            if (st == 0u) return nullptr;
            if (st == 1u && sl->hash == h) {
                McjObj* sk = sl->key;
                if (sk == k) return sl;
                if (sk) {
                    if (sk->klass->cls_id == MCJ_CID_STRING) {
                        if (k->klass->cls_id == MCJ_CID_STRING &&
                            static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data) {
                            return sl;
                        }
                    } else {
                        bool eq = sk->j_equals(k);
                        if (flat_slots != tbl || mod_count != mc) [[unlikely]] goto restart;
                        if (eq) return sl;
                    }
                }
            }
            if (++sl == end) [[unlikely]] sl = tbl;
        }
        return nullptr;
    }

    // Returns slot index in [0, flat_cap) or flat_cap if not found (safe against re-entrant equals).
    uint32_t flat_find_idx_nonident(McjObj* k, uint32_t h) const {
        const FlatSlot* sl = k ? flat_find_slot_nonident_nonnull(k, h) : flat_find_slot_null();
        return sl ? static_cast<uint32_t>(sl - flat_slots) : flat_cap;
    }

    uint32_t flat_find_idx_with_hash(McjObj* k, uint32_t h) const {
        if (mode != MapMode::IDENTITY) return flat_find_idx_nonident(k, h);
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (!tbl || flat_len == 0u) return cap;
        FlatSlot* end = tbl + cap;
        FlatSlot* sl = tbl + (h & (cap - 1u));
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = sl->state;
            if (st == 0u) return cap;
            if (st == 1u && sl->key == k) return static_cast<uint32_t>(sl - tbl);
            if (++sl == end) [[unlikely]] sl = tbl;
        }
        return cap;
    }

    uint32_t flat_next_full(uint32_t start) const noexcept {
        if (!flat_slots) return 0u;
        while (start < flat_cap && flat_slots[start].state != 1u) ++start;
        return start;
    }

    uint32_t flat_begin() const noexcept {
        if (!flat_slots || flat_len == 0u) return kFlatEnd;
        if (is_linked()) return linked.head >= 0 ? static_cast<uint32_t>(linked.head) : kFlatEnd;
        uint32_t i = flat_next_full(0u);
        return i < flat_cap ? i : kFlatEnd;
    }

    uint32_t flat_rbegin() const noexcept {
        if (!flat_slots || flat_len == 0u) return kFlatEnd;
        if (is_linked()) return linked.tail >= 0 ? static_cast<uint32_t>(linked.tail) : kFlatEnd;
        for (uint32_t i = flat_cap; i > 0u; --i) {
            if (flat_slots[i - 1u].state == 1u) return i - 1u;
        }
        return kFlatEnd;
    }

    uint32_t flat_advance(uint32_t idx) const noexcept {
        if (is_linked()) {
            int32_t nxt = links_of(flat_slots, flat_cap)[idx].next;
            return nxt >= 0 ? static_cast<uint32_t>(nxt) : kFlatEnd;
        }
        uint32_t i = flat_next_full(idx + 1u);
        return i < flat_cap ? i : kFlatEnd;
    }

    uint32_t flat_retreat(uint32_t idx) const noexcept {
        if (is_linked()) {
            int32_t prv = links_of(flat_slots, flat_cap)[idx].prev;
            return prv >= 0 ? static_cast<uint32_t>(prv) : kFlatEnd;
        }
        for (uint32_t i = idx; i > 0u; --i) {
            if (flat_slots[i - 1u].state == 1u) return i - 1u;
        }
        return kFlatEnd;
    }

    bool flat_remove_slot(uint32_t idx) {
        if (unmodifiable) mcj_throw_uoe();
        if (!flat_slots || idx >= flat_cap || flat_slots[idx].state != 1u) return false;
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(ident_seq_ptr());
            if (is_linked()) linked_unlink(links_of(flat_slots, flat_cap), static_cast<int32_t>(idx));
            slot_tombstone(flat_slots[idx]);
            __atomic_store_n(&flat_len, flat_len - 1u, __ATOMIC_RELAXED);
            ++mod_count;
        }
        return true;
    }

    // Small MapMode::TREE binary search helpers (re-entrancy & GC safe).
    // Returns 1 if found at pos_out, 0 if not found (insert at pos_out), -1 if promoted to tree.
    int tree_find_small(McjObj* k, uint32_t& pos_out) const {
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        while (true) {
            if (tree) return -1;
            if (!flat_slots || flat_len == 0u) { pos_out = 0u; return 0; }
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            const TreeSlot* ts = tree_slots();
            const uint32_t mc = mod_count;
            uint32_t lo = 0u, hi = flat_len;
            bool restarted = false;
            while (lo < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                McjObj* mk = ts[mid].key;
                int32_t c = cmp_objs(mk, k, comparator);
                if (tree) return -1;
                if (flat_table != tb || mod_count != mc) { restarted = true; break; }
                if (c < 0) {
                    lo = mid + 1u;
                } else if (c > 0) {
                    hi = mid;
                } else {
                    pos_out = mid;
                    return 1;
                }
            }
            if (!restarted) {
                pos_out = lo;
                return 0;
            }
        }
    }

    // Returns lower_bound (upper=false) or upper_bound (upper=true) in small tree, or kFlatEnd if promoted.
    uint32_t tree_bound_small(McjObj* k, bool upper) const {
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        while (true) {
            if (tree) return kFlatEnd;
            if (!flat_slots || flat_len == 0u) return 0u;
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            const TreeSlot* ts = tree_slots();
            const uint32_t mc = mod_count;
            uint32_t lo = 0u, hi = flat_len;
            bool restarted = false;
            while (lo < hi) {
                uint32_t mid = lo + ((hi - lo) >> 1);
                McjObj* mk = ts[mid].key;
                int32_t c = cmp_objs(mk, k, comparator);
                if (tree) return kFlatEnd;
                if (flat_table != tb || mod_count != mc) { restarted = true; break; }
                if (upper ? (c <= 0) : (c < 0)) lo = mid + 1u;
                else hi = mid;
            }
            if (!restarted) return lo;
        }
    }

    // Promotes small sorted array to TreeData. Returns false if re-entrantly mutated (caller retries).
    bool tree_promote() {
        McjGcKeep _ko(owner_obj());
        if (tree) return true;
        McjByteArray* tb = flat_table;
        McjGcKeep _kt(tb);
        const TreeSlot* ts = tree_slots();
        const uint32_t len = flat_len;
        const uint32_t mc = mod_count;
        auto fresh = std::make_unique<TreeData>(comparator);
        uint32_t fresh_mc = 0u;
        for (uint32_t i = 0; i < len; ++i) {
            (void)fresh->entries.insert(ts[i].key, ts[i].val, fresh_mc);
            if (tree || flat_table != tb || mod_count != mc) return false;
        }
        {
            McjGcDeferGuard _gd;
            tree = std::move(fresh);
            flat_table = nullptr;
            flat_slots = nullptr;
            flat_cap = 0u;
            flat_len = 0u;
            flat_used = 0u;
            ++mod_count;
        }
#if MCJ_GC_MODE != 0
        mcj_gc_mark_needs_dtor(const_cast<McjObj*>(owner_obj()));
#endif
        return true;
    }

    void tree_copy_small_from(const McjMapImpl& src) {
        McjGcKeep _ko(owner_obj()), _kso(src.owner_obj()), _kst(src.flat_table);
        uint32_t cap = src.flat_cap;
        uint32_t len = src.flat_len;
        if (cap == 0u || len == 0u || !src.flat_slots) return;
        McjByteArray* ntb = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B,
                                                    static_cast<int32_t>(static_cast<size_t>(cap) * sizeof(TreeSlot)));
        McjGcDeferGuard _gd;
        std::memcpy(ntb->elems.data(), src.flat_slots, static_cast<size_t>(len) * sizeof(TreeSlot));
        flat_table = ntb;
        flat_slots = reinterpret_cast<FlatSlot*>(ntb->elems.data());
        flat_cap = cap;
        flat_len = len;
        flat_used = 0u;
        ++mod_count;
    }

    bool tree_remove_at(uint32_t idx) {
        if (unmodifiable) mcj_throw_uoe();
        if (!flat_slots || idx >= flat_len) return false;
        McjGcDeferGuard _gd;
        TreeSlot* ts = tree_slots();
        uint32_t tail = flat_len - idx - 1u;
        if (tail > 0u) std::memmove(ts + idx, ts + idx + 1u, static_cast<size_t>(tail) * sizeof(TreeSlot));
        ts[flat_len - 1u] = {nullptr, nullptr};
        --flat_len;
        ++mod_count;
        return true;
    }

    // kind: 0=ceiling (>=), 1=higher (>), 2=floor (<=), 3=lower (<)
    bool tree_nav(McjObj* k, int kind, McjObj** k_out, McjObj** v_out) const {
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        const bool upper = (kind == 1 || kind == 2);
        const bool prev = (kind == 2 || kind == 3);
        while (true) {
            if (tree) {
                auto* n = upper ? tree->entries.upper_bound(k, mod_count) : tree->entries.lower_bound(k, mod_count);
                if (prev) n = n ? RbTreeMap::predecessor(n) : tree->entries.last();
                if (!n) return false;
                if (k_out) *k_out = n->key;
                if (v_out) *v_out = n->val;
                return true;
            }
            if (!flat_slots || flat_len == 0u) return false;
            uint32_t idx = tree_bound_small(k, upper);
            if (idx == kFlatEnd || tree) continue;
            if (prev) {
                if (idx == 0u) return false;
                --idx;
            } else if (idx >= flat_len) {
                return false;
            }
            const TreeSlot* ts = tree_slots();
            if (k_out) *k_out = ts[idx].key;
            if (v_out) *v_out = ts[idx].val;
            return true;
        }
    }

    bool tree_first(McjObj** k_out, McjObj** v_out) const noexcept {
        if (tree) {
            auto* n = tree->entries.begin();
            if (!n) return false;
            if (k_out) *k_out = n->key;
            if (v_out) *v_out = n->val;
            return true;
        }
        if (!flat_slots || flat_len == 0u) return false;
        const TreeSlot* ts = tree_slots();
        if (k_out) *k_out = ts[0].key;
        if (v_out) *v_out = ts[0].val;
        return true;
    }

    bool tree_last(McjObj** k_out, McjObj** v_out) const noexcept {
        if (tree) {
            auto* n = tree->entries.last();
            if (!n) return false;
            if (k_out) *k_out = n->key;
            if (v_out) *v_out = n->val;
            return true;
        }
        if (!flat_slots || flat_len == 0u) return false;
        const TreeSlot* ts = tree_slots();
        if (k_out) *k_out = ts[flat_len - 1u].key;
        if (v_out) *v_out = ts[flat_len - 1u].val;
        return true;
    }

    template <typename Fn>
    void tree_for_each_range(bool has_from, McjObj* from, bool has_to, McjObj* to, Fn&& fn,
                             bool from_inc = true, bool to_inc = false) const {
        if (has_from && !comparator && !from) mcj_throw_npe();
        if (has_to && !comparator && !to) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kf(from), _kto(to);
        if (has_from && has_to) {
            int32_t c = cmp_objs(from, to, comparator);
            if (c > 0) mcj_throw_iae("fromKey > toKey");
            if (c == 0 && !(from_inc && to_inc)) return;
        }
        while (true) {
            if (tree) {
                const uint32_t mc = mod_count;
                auto* it = has_from ? (from_inc ? tree->entries.lower_bound(from, mod_count)
                                                : tree->entries.upper_bound(from, mod_count))
                                    : tree->entries.begin();
                if (mod_count != mc) mcj_throw_cme();
                auto* end = has_to ? (to_inc ? tree->entries.upper_bound(to, mod_count)
                                             : tree->entries.lower_bound(to, mod_count))
                                   : nullptr;
                if (mod_count != mc) mcj_throw_cme();
                for (; it != end; ) {
                    auto* nxt = RbTreeMap::successor(it);
                    fn(it->key, it->val);
                    if (!tree || mod_count != mc) mcj_throw_cme();
                    it = nxt;
                }
                return;
            }
            if (!flat_slots || flat_len == 0u) return;
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            const uint32_t mc = mod_count;
            uint32_t lo = has_from ? tree_bound_small(from, !from_inc) : 0u;
            if (lo == kFlatEnd || tree || flat_table != tb || mod_count != mc) continue;
            uint32_t hi = has_to ? tree_bound_small(to, to_inc) : flat_len;
            if (hi == kFlatEnd || tree || flat_table != tb || mod_count != mc) continue;
            if (lo >= hi) return;
            const TreeSlot* ts = tree_slots();
            for (uint32_t i = lo; i < hi; ++i) {
                fn(ts[i].key, ts[i].val);
                if (tree || flat_table != tb || mod_count != mc) mcj_throw_cme();
            }
            return;
        }
    }

    bool contains_key(McjObj* k) {
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) {
            bool f = false;
            (void)sharded_get_val(k, &f);
            return f;
        }
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return false;
            uint32_t h = compute_flat_hash(k);
            return flat_find_idx_with_hash(k, h) < flat_cap;
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        if (tree) return tree->entries.find(k, mod_count) != nullptr;
        uint32_t pos = 0u;
        int r = tree_find_small(k, pos);
        if (r >= 0) return r == 1;
        return tree && tree->entries.find(k, mod_count) != nullptr;
    }

    McjObj* get_flat_hash_nonempty(McjObj* k, bool* found = nullptr) const {
        const FlatSlot* sl = k ? flat_find_slot_nonident_nonnull(k, hash_key_nonident_nonnull(k))
                               : flat_find_slot_null();
        if (sl) {
            if (found) *found = true;
            return sl->val;
        }
        if (found) *found = false;
        return nullptr;
    }

    McjObj* get_val(McjObj* k, bool* found = nullptr) {
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_get_val(k, found);
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) {
                if (found) *found = false;
                return nullptr;
            }
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx < flat_cap) {
                if (found) *found = true;
                return flat_slots[idx].val;
            }
            if (found) *found = false;
            return nullptr;
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        if (!tree) {
            uint32_t pos = 0u;
            int r = tree_find_small(k, pos);
            if (r >= 0) {
                if (r == 1) {
                    if (found) *found = true;
                    return tree_slots()[pos].val;
                }
                if (found) *found = false;
                return nullptr;
            }
            if (!tree) {
                if (found) *found = false;
                return nullptr;
            }
        }
        auto* n = tree->entries.find(k, mod_count);
        if (!n) {
            if (found) *found = false;
            return nullptr;
        }
        if (found) *found = true;
        return n->val;
    }

    McjObj* get_val_access(McjObj* k, bool* found = nullptr) {
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_get_val(k, found);
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) {
                if (found) *found = false;
                return nullptr;
            }
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx < flat_cap) {
                if (found) *found = true;
                McjObj* v = flat_slots[idx].val;
                if (is_linked() && access_order) linked_move_to_tail(idx);
                return v;
            }
            if (found) *found = false;
            return nullptr;
        }
        return get_val(k, found);
    }

    bool set_existing(McjObj* k, McjObj* new_val, McjObj** old_out = nullptr,
                      bool check_null_val = false, bool record_access = false) {
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_set_existing(k, new_val, old_out, check_null_val);
        if (is_flat()) {
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap) return false;
            if (check_null_val && !allow_null_val && !new_val) mcj_throw_npe();
            if (old_out) *old_out = flat_slots[idx].val;
            {
                McjGcDeferGuard _gd;
                SeqWriteGuard _sw(ident_seq_ptr());
                __atomic_store_n(&flat_slots[idx].val, new_val, __ATOMIC_RELAXED);
            }
            if (record_access && is_linked() && access_order) linked_move_to_tail(idx);
            return true;
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k), _kv(new_val);
        if (!tree) {
            uint32_t pos = 0u;
            int r = tree_find_small(k, pos);
            if (r >= 0) {
                if (r == 0) return false;
                if (check_null_val && !allow_null_val && !new_val) mcj_throw_npe();
                if (old_out) *old_out = tree_slots()[pos].val;
                tree_slots()[pos].val = new_val;
                return true;
            }
            if (!tree) return false;
        }
        auto* n = tree->entries.find(k, mod_count);
        if (!n) return false;
        if (check_null_val && !allow_null_val && !new_val) mcj_throw_npe();
        if (old_out) *old_out = n->val;
        n->val = new_val;
        return true;
    }

    bool replace_if_eq(McjObj* k, McjObj* old_v, McjObj* new_v, bool record_access = false) {
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_replace_if_eq(k, old_v, new_v);
        if (is_flat()) {
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap || !java_eq(flat_slots[idx].val, old_v)) return false;
            if (!allow_null_val && !new_v) mcj_throw_npe();
            idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap) return false;
            {
                McjGcDeferGuard _gd;
                SeqWriteGuard _sw(ident_seq_ptr());
                __atomic_store_n(&flat_slots[idx].val, new_v, __ATOMIC_RELAXED);
            }
            if (record_access && is_linked() && access_order) linked_move_to_tail(idx);
            return true;
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k), _kov(old_v), _knv(new_v);
        if (!tree) {
            uint32_t pos = 0u;
            int r = tree_find_small(k, pos);
            if (r >= 0) {
                if (r == 0 || !java_eq(tree_slots()[pos].val, old_v)) return false;
                if (!allow_null_val && !new_v) mcj_throw_npe();
                r = tree_find_small(k, pos);
                if (r == 1) {
                    tree_slots()[pos].val = new_v;
                    return true;
                }
                if (r == 0) return false;
            }
            if (!tree) return false;
        }
        auto* n = tree->entries.find(k, mod_count);
        if (!n || !java_eq(n->val, old_v)) return false;
        if (!allow_null_val && !new_v) mcj_throw_npe();
        n = tree->entries.find(k, mod_count);
        if (!n) return false;
        n->val = new_v;
        return true;
    }

    [[gnu::noinline, gnu::cold]] McjObj* flat_insert_grow_identity(McjObj* k, McjObj* v, uint32_t h, bool* existed) {
        McjGcKeep _kk(k), _kv(v);
        uint32_t cap = flat_cap;
        uint32_t next_cap = (cap == 0u) ? 8u : ((flat_len * 2u < cap) ? cap : (cap << 1));
        flat_rehash(next_cap);
        FlatSlot* tbl = flat_slots;
        FlatSlot* end = tbl + flat_cap;
        FlatSlot* dst = tbl + (h & (flat_cap - 1u));
        while (dst->state == 1u) {
            if (++dst == end) [[unlikely]] dst = tbl;
        }
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&flat_seq);
            slot_store(*dst, k, v, h, 1u);
            __atomic_store_n(&flat_len, flat_len + 1u, __ATOMIC_RELAXED);
            ++flat_used;
            ++mod_count;
        }
        if (existed) *existed = false;
        return nullptr;
    }

    // Fast first-element initialization for an empty IdentityHashMap (caller holds ident_lock,
    // and pins owner/k/v): allocates cap=8 (192 B, exact 256 B class) via inline TLS fast path
    // with compile-time-constant zeroing and publishes in a single SeqWriteGuard.
    [[gnu::always_inline]] void flat_init_identity_one(McjObj* k, McjObj* v, uint32_t h) {
#if MCJ_GC_MODE != 0
        constexpr uint32_t kInitCap = 8u;
        constexpr size_t kArrTailOff = 64u;
        constexpr int32_t kInitBytes = static_cast<int32_t>(kInitCap * sizeof(FlatSlot));
        constexpr uint32_t kInitSc = mcj_gc_size_class(kArrTailOff + static_cast<size_t>(kInitBytes));
        static_assert(kArrTailOff + static_cast<size_t>(kInitBytes) <= kMcjGcMaxSmall,
                      "initial identity table must fit in small GC class");
        {
            McjGcDeferGuard _gd;
            if (void* mem = mcj_gc_try_alloc_tls_sc(kInitSc)) [[likely]] {
                auto* tail = reinterpret_cast<int8_t*>(static_cast<uint8_t*>(mem) + kArrTailOff);
                std::memset(tail, 0, static_cast<size_t>(kInitBytes));
                auto* ntb = ::new (mem) McjByteArray(&MCJ_CLS_ARR_B, kInitBytes, tail);
                auto* nt = reinterpret_cast<FlatSlot*>(tail);
                slot_store(nt[h & (kInitCap - 1u)], k, v, h, 1u);
                ntb->gc_bits_set_init(MCJ_GC_MANAGED);
                mcj_gc_publish_small_sc(ntb, kInitSc, false);
                SeqWriteGuard _sw(&flat_seq);
                __atomic_store_n(&flat_table, ntb, __ATOMIC_RELEASE);
                __atomic_store_n(&flat_slots, nt, __ATOMIC_RELAXED);
                __atomic_store_n(&flat_cap, kInitCap, __ATOMIC_RELAXED);
                __atomic_store_n(&flat_len, 1u, __ATOMIC_RELAXED);
                flat_used = 1u;
                ++mod_count;
                return;
            }
        }
#endif
        (void)flat_insert_grow_identity(k, v, h, nullptr);
    }

    McjObj* put_identity_h(McjObj* k, McjObj* v, uint32_t h, bool* existed, bool only_if_absent_or_null) {
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (cap == 0u) [[unlikely]] {
            flat_init_identity_one(k, v, h);
            if (existed) *existed = false;
            return nullptr;
        }
        FlatSlot* end = tbl + cap;
        FlatSlot* sl = tbl + (h & (cap - 1u));
        FlatSlot* first_tomb = nullptr;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = sl->state;
            if (st == 0u) break;
            if (st == 2u) [[unlikely]] {
                if (!first_tomb) first_tomb = sl;
            } else if (sl->key == k) {
                McjObj* old = sl->val;
                if (existed) *existed = true;
                if (old == v || (only_if_absent_or_null && old != nullptr)) return old;
                {
                    McjGcDeferGuard _gd;
                    SeqWriteGuard _sw(&flat_seq);
                    __atomic_store_n(&sl->val, v, __ATOMIC_RELAXED);
                }
                return old;
            }
            if (++sl == end) [[unlikely]] sl = tbl;
        }
        FlatSlot* dst = first_tomb ? first_tomb : sl;
        const bool was_empty = (dst->state == 0u);
        if (flat_len >= cap - (cap >> 2) ||
            (was_empty && static_cast<uint64_t>(flat_used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) [[unlikely]] {
            return flat_insert_grow_identity(k, v, h, existed);
        }
        {
            McjGcDeferGuard _gd;
            SeqWriteGuard _sw(&flat_seq);
            slot_store(*dst, k, v, h, 1u);
            __atomic_store_n(&flat_len, flat_len + 1u, __ATOMIC_RELAXED);
            flat_used += static_cast<uint32_t>(was_empty);
            ++mod_count;
        }
        if (existed) *existed = false;
        return nullptr;
    }
    inline McjObj* put_identity(McjObj* k, McjObj* v, bool* existed, bool only_if_absent_or_null) {
        return put_identity_h(k, v, compute_identity_flat_hash(k), existed, only_if_absent_or_null);
    }

    struct IdentLockGuard {
        const McjMapImpl* imp;
        explicit IdentLockGuard(const McjMapImpl* p) noexcept : imp(p) { imp->lock_ident(); }
        ~IdentLockGuard() noexcept { imp->unlock_ident(); }
        IdentLockGuard(const IdentLockGuard&) = delete;
        IdentLockGuard& operator=(const IdentLockGuard&) = delete;
    };
    [[gnu::noinline]] int32_t add_identity_set_empty(McjObj* e, uint32_t h) {
        McjObj* v = cached_bool_true();
        IdentLockGuard lk(this);
        if (flat_cap == 0u) [[likely]] {
            flat_init_identity_one(e, v, h);
            return 1;
        }
        return (put_identity_h(e, v, h, nullptr, false) != nullptr) ? 0 : 1;
    }
    // Odd seq signals no validated miss slot; otherwise ins_off is a byte offset into flat_slots.
    [[gnu::noinline]] int32_t add_identity_set_slow(McjObj* e, uint32_t h, uint64_t seq, uint32_t ins_off) {
        McjObj* v = cached_bool_true();
        IdentLockGuard lk(this);
        const uint32_t cap = flat_cap;
        if ((seq & 1u) == 0u &&
            ins_off < cap * static_cast<uint32_t>(sizeof(FlatSlot)) &&
            __atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == seq) [[likely]] {
            auto* dst = reinterpret_cast<FlatSlot*>(reinterpret_cast<uint8_t*>(flat_slots) + ins_off);
            const bool was_empty = (dst->state == 0u);
            if (flat_len >= cap - (cap >> 2) ||
                (was_empty && static_cast<uint64_t>(flat_used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) [[unlikely]] {
                (void)flat_insert_grow_identity(e, v, h, nullptr);
                return 1;
            }
            {
                McjGcDeferGuard _gd;
                SeqWriteGuard _sw(&flat_seq);
                slot_store(*dst, e, v, h, 1u);
                __atomic_store_n(&flat_len, flat_len + 1u, __ATOMIC_RELAXED);
                flat_used += static_cast<uint32_t>(was_empty);
                ++mod_count;
            }
            return 1;
        }
        if (cap == 0u) [[unlikely]] {
            flat_init_identity_one(e, v, h);
            return 1;
        }
        return (put_identity_h(e, v, h, nullptr, false) != nullptr) ? 0 : 1;
    }
    [[gnu::noinline]] int32_t add_identity_set_retry(McjObj* e, uint32_t h) {
        uint64_t seq = 0;
        uint32_t ins_off = UINT32_MAX;
        auto r = try_get_identity_lockfree_h<true>(e, h, &seq, &ins_off);
        if (r.ok) [[likely]] {
            if (r.found && r.val != nullptr) return 0;
            if (!r.found && ins_off != UINT32_MAX) return add_identity_set_slow(e, h, seq, ins_off);
        }
        return add_identity_set_slow(e, h, 1u, UINT32_MAX);
    }
    // Single-attempt lock-free probe + validated-seq miss-slot reuse for IdentityHashMap-backed
    // sets (caller pins backing McjMapBase and e, and verifies !unmodifiable). Tombstones and
    // seqlock races outline to add_identity_set_retry so the hot loop avoids tracking first_tomb.
    [[gnu::always_inline]] inline int32_t add_identity_set_locked(McjObj* e) {
        const uint32_t h = compute_identity_flat_hash(e);
        const uint64_t s1 = __atomic_load_n(&flat_seq, __ATOMIC_ACQUIRE);
        if (s1 == 0u) return add_identity_set_empty(e, h);
        if (!(s1 & 1u)) [[likely]] {
            McjByteArray* tb = __atomic_load_n(&flat_table, __ATOMIC_RELAXED);
            if (!tb) [[unlikely]] {
                return add_identity_set_empty(e, h);
            }
            uint32_t ins_off = UINT32_MAX;
            bool miss_ok = false;
            bool overwrite_null = false;
            {
                McjGcKeep _ktb(tb);
                const FlatSlot* tbl = __atomic_load_n(&flat_slots, __ATOMIC_RELAXED);
                const uint32_t cap = __atomic_load_n(&flat_cap, __ATOMIC_RELAXED);
                std::atomic_thread_fence(std::memory_order_acquire);
                if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1 && tbl && cap != 0u) [[likely]] {
                    const FlatSlot* end = tbl + cap;
                    const FlatSlot* sl = tbl + (h & (cap - 1u));
                    for (uint32_t probe = 0u; probe < cap; ++probe) {
                        const uint8_t st = __atomic_load_n(&sl->state, __ATOMIC_RELAXED);
                        if (st == 0u) {
                            std::atomic_thread_fence(std::memory_order_acquire);
                            if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                                ins_off = slot_byte_off(tbl, sl);
                                miss_ok = true;
                            }
                            break;
                        }
                        if (st == 1u) {
                            if (__atomic_load_n(&sl->key, __ATOMIC_RELAXED) == e) {
                                McjObj* v = __atomic_load_n(&sl->val, __ATOMIC_RELAXED);
                                std::atomic_thread_fence(std::memory_order_acquire);
                                if (__atomic_load_n(&flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] {
                                    if (v != nullptr) [[likely]] return 0;
                                    overwrite_null = true;
                                }
                                break;
                            }
                        } else {
                            break;
                        }
                        if (++sl == end) [[unlikely]] sl = tbl;
                    }
                }
            }
            if (miss_ok) return add_identity_set_slow(e, h, s1, ins_off);
            if (overwrite_null) return add_identity_set_slow(e, h, 1u, UINT32_MAX);
        }
        return add_identity_set_retry(e, h);
    }

    template <bool IsLinked>
    [[gnu::noinline, gnu::cold]] McjObj* flat_insert_grow(McjObj* k, McjObj* v, uint32_t h, bool* existed) {
        McjGcKeep _kk(k), _kv(v);
        uint32_t cap = flat_cap;
        uint32_t next_cap = (cap == 0u) ? (IsLinked ? 4u : 8u) : ((flat_len * 2u < cap) ? cap : (cap << 1));
        flat_rehash(next_cap);
        FlatSlot* tbl = flat_slots;
        FlatSlot* end = tbl + flat_cap;
        FlatSlot* dst = tbl + (h & (flat_cap - 1u));
        while (dst->state == 1u) {
            if (++dst == end) [[unlikely]] dst = tbl;
        }
        {
            McjGcDeferGuard _gd;
            dst->key = k;
            dst->val = v;
            dst->hash = h;
            dst->state = 1u;
            if constexpr (IsLinked) {
                linked_append_to(links_of(tbl, flat_cap), linked.head, linked.tail,
                                 static_cast<int32_t>(dst - tbl));
            }
            ++flat_len;
            ++flat_used;
            ++mod_count;
        }
        if (existed) *existed = false;
        return nullptr;
    }

    template <bool IsLinked>
    [[gnu::noinline, gnu::cold]] McjObj* put_flat_null_key(McjObj* v, bool* existed, bool only_if_absent_or_null) {
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (cap == 0u) return flat_insert_grow<IsLinked>(nullptr, v, 0u, existed);
        FlatSlot* first_tomb = nullptr;
        uint32_t probe = 0;
        for (; probe < cap; ++probe) {
            uint8_t st = tbl[probe].state;
            if (st == 0u) break;
            if (st == 2u) {
                if (!first_tomb) first_tomb = &tbl[probe];
            } else if (tbl[probe].key == nullptr) {
                McjObj* old = tbl[probe].val;
                if (existed) *existed = true;
                if (!(only_if_absent_or_null && old != nullptr)) tbl[probe].val = v;
                if constexpr (IsLinked) {
                    if (access_order) linked_move_to_tail(probe);
                }
                return old;
            }
        }
        FlatSlot* dst = first_tomb ? first_tomb : &tbl[probe];
        bool was_empty = (dst->state == 0u);
        if (flat_len >= cap - (cap >> 2) ||
            (was_empty && static_cast<uint64_t>(flat_used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) {
            return flat_insert_grow<IsLinked>(nullptr, v, 0u, existed);
        }
        {
            McjGcDeferGuard _gd;
            dst->key = nullptr;
            dst->val = v;
            dst->hash = 0u;
            dst->state = 1u;
            if constexpr (IsLinked) {
                linked_append_to(links_of(tbl, flat_cap), linked.head, linked.tail,
                                 static_cast<int32_t>(dst - tbl));
            }
            ++flat_len;
            if (was_empty) ++flat_used;
            ++mod_count;
        }
        if (existed) *existed = false;
        return nullptr;
    }

    template <bool IsLinked>
    McjObj* put_flat_impl(McjObj* k, McjObj* v, bool* existed, bool only_if_absent_or_null) {
        if (!k) [[unlikely]] return put_flat_null_key<IsLinked>(v, existed, only_if_absent_or_null);
        const uint32_t h = hash_key_nonident_nonnull(k);
    restart:
        FlatSlot* tbl = flat_slots;
        uint32_t cap = flat_cap;
        if (cap == 0u) [[unlikely]] return flat_insert_grow<IsLinked>(k, v, h, existed);
        // Probe first so updating an existing key never triggers a rehash
        // or increments mod_count (except accessOrder=true reordering).
        FlatSlot* end = tbl + cap;
        FlatSlot* sl = tbl + (h & (cap - 1u));
        uint32_t mc = mod_count;
        FlatSlot* first_tomb = nullptr;
        for (uint32_t probe = 0; probe < cap; ++probe) {
            uint8_t st = sl->state;
            if (st == 0u) break;
            if (st == 2u) [[unlikely]] {
                if (!first_tomb) first_tomb = sl;
            } else if (sl->hash == h) {
                McjObj* sk = sl->key;
                bool match = (sk == k);
                if (!match && sk) {
                    if (sk->klass->cls_id == MCJ_CID_STRING) {
                        match = (k->klass->cls_id == MCJ_CID_STRING &&
                                 static_cast<const McjString*>(sk)->data == static_cast<const McjString*>(k)->data);
                    } else {
                        match = sk->j_equals(k);
                        if (flat_slots != tbl || mod_count != mc) [[unlikely]] goto restart;
                    }
                }
                if (match) {
                    McjObj* old = sl->val;
                    if (existed) *existed = true;
                    if (!(only_if_absent_or_null && old != nullptr)) sl->val = v;
                    if constexpr (IsLinked) {
                        if (access_order) [[unlikely]] linked_move_to_tail(static_cast<uint32_t>(sl - tbl));
                    }
                    return old;
                }
            }
            if (++sl == end) [[unlikely]] sl = tbl;
        }
        FlatSlot* dst = first_tomb ? first_tomb : sl;
        bool was_empty = (dst->state == 0u);
        if (flat_len >= cap - (cap >> 2) ||
            (was_empty && static_cast<uint64_t>(flat_used + 1u) * 8u > static_cast<uint64_t>(cap) * 7u)) [[unlikely]] {
            return flat_insert_grow<IsLinked>(k, v, h, existed);
        }
        {
            McjGcDeferGuard _gd;
            dst->key = k;
            dst->val = v;
            dst->hash = h;
            dst->state = 1u;
            if constexpr (IsLinked) {
                linked_append_to(links_of(tbl, flat_cap), linked.head, linked.tail,
                                 static_cast<int32_t>(dst - tbl));
            }
            ++flat_len;
            if (was_empty) ++flat_used;
            ++mod_count;
        }
        if (existed) *existed = false;
        return nullptr;
    }

    [[gnu::noinline]] McjObj* put_tree(McjObj* k, McjObj* v, bool* existed, bool only_if_absent_or_null) {
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj());
        while (true) {
            if (!tree) {
                if (flat_len == 0u) {
                    // Validate key comparability/nullability against itself (JDK-5045147).
                    (void)cmp_objs(k, k, comparator);
                    if (tree || flat_len > 0u) continue;
                }
                uint32_t pos = 0u;
                int r = (flat_len == 0u) ? 0 : tree_find_small(k, pos);
                if (r < 0) continue;
                if (r == 1) {
                    McjObj* old = tree_slots()[pos].val;
                    if (existed) *existed = true;
                    if (only_if_absent_or_null && old != nullptr) return old;
                    tree_slots()[pos].val = v;
                    return old;
                }
                if (flat_len < kTreeSmallMax) {
                    if (flat_len == flat_cap) {
                        uint32_t new_cap = flat_cap == 0u ? 4u : std::min<uint32_t>(flat_cap * 2u, kTreeSmallMax);
                        McjByteArray* ntb = mcj_alloc<McjByteArray>(
                            &MCJ_CLS_ARR_B,
                            static_cast<int32_t>(static_cast<size_t>(new_cap) * sizeof(TreeSlot)));
                        McjGcDeferGuard _gd;
                        auto* nts = reinterpret_cast<TreeSlot*>(ntb->elems.data());
                        const TreeSlot* ts = tree_slots();
                        if (pos > 0u) std::memcpy(nts, ts, static_cast<size_t>(pos) * sizeof(TreeSlot));
                        nts[pos] = {k, v};
                        uint32_t tail = flat_len - pos;
                        if (tail > 0u) std::memcpy(nts + pos + 1u, ts + pos, static_cast<size_t>(tail) * sizeof(TreeSlot));
                        flat_table = ntb;
                        flat_slots = reinterpret_cast<FlatSlot*>(nts);
                        flat_cap = new_cap;
                        ++flat_len;
                        ++mod_count;
                    } else {
                        McjGcDeferGuard _gd;
                        TreeSlot* ts = tree_slots();
                        uint32_t tail = flat_len - pos;
                        if (tail > 0u) std::memmove(ts + pos + 1u, ts + pos, static_cast<size_t>(tail) * sizeof(TreeSlot));
                        ts[pos] = {k, v};
                        ++flat_len;
                        ++mod_count;
                    }
                    if (existed) *existed = false;
                    return nullptr;
                }
                if (!tree_promote()) continue;
            }
            if (tree->entries.empty()) {
                (void)cmp_objs(k, k, comparator);
            }
            auto [node, inserted] = tree->entries.insert(k, v, mod_count);
            if (!inserted) {
                McjObj* old = node->val;
                if (existed) *existed = true;
                if (only_if_absent_or_null && old != nullptr) return old;
                node->val = v;
                return old;
            }
            if (existed) *existed = false;
            return nullptr;
        }
    }

    McjObj* put(McjObj* k, McjObj* v, bool* existed = nullptr, bool only_if_absent_or_null = false) {
        McjGcKeep _kk(k), _kv(v);
        if (unmodifiable) [[unlikely]] mcj_throw_uoe();
        if (!allow_null_key && !k) [[unlikely]] mcj_throw_npe();
        if (!allow_null_val && !v) [[unlikely]] mcj_throw_npe();
        if (is_sharded()) {
            McjObj* prev = sharded_put(k, v, only_if_absent_or_null);
            if (existed) *existed = (prev != nullptr);
            return prev;
        }
        if (mode == MapMode::IDENTITY) return put_identity(k, v, existed, only_if_absent_or_null);
        if (mode == MapMode::HASH) return put_flat_impl<false>(k, v, existed, only_if_absent_or_null);
        if (mode == MapMode::LINKED) return put_flat_impl<true>(k, v, existed, only_if_absent_or_null);
        return put_tree(k, v, existed, only_if_absent_or_null);
    }

    McjObj* remove_tree_iter(RbTreeMap::Node* node, RbTreeMap::Node** next_it_opt = nullptr) {
        if (unmodifiable) mcj_throw_uoe();
        McjObj* old = node->val;
        // Erase directly by node without invoking comparator (safe for non-asymmetric comparators).
        { McjGcDeferGuard _gd; tree->entries.erase(node, next_it_opt); }
        ++mod_count;
        return old;
    }

    McjObj* remove_key(McjObj* k, bool* existed = nullptr) {
        if (unmodifiable) mcj_throw_uoe();
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_remove_key(k, existed);
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) {
                if (existed) *existed = false;
                return nullptr;
            }
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap) {
                if (existed) *existed = false;
                return nullptr;
            }
            McjObj* old = flat_slots[idx].val;
            flat_remove_slot(idx);
            if (existed) *existed = true;
            return old;
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k);
        if (!tree) {
            uint32_t pos = 0u;
            int r = tree_find_small(k, pos);
            if (r >= 0) {
                if (r == 0) {
                    if (existed) *existed = false;
                    return nullptr;
                }
                McjObj* old = tree_slots()[pos].val;
                tree_remove_at(pos);
                if (existed) *existed = true;
                return old;
            }
            if (!tree) {
                if (existed) *existed = false;
                return nullptr;
            }
        }
        auto* n = tree->entries.find(k, mod_count);
        if (!n) {
            if (existed) *existed = false;
            return nullptr;
        }
        if (existed) *existed = true;
        return remove_tree_iter(n);
    }

    bool remove_if_eq(McjObj* k, McjObj* v) {
        if (unmodifiable) mcj_throw_uoe();
        if (!allow_null_key && !k) mcj_throw_npe();
        if (is_sharded()) return sharded_remove_if_eq(k, v);
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return false;
            uint32_t h = compute_flat_hash(k);
            uint32_t idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap || !java_eq(flat_slots[idx].val, v)) return false;
            idx = flat_find_idx_with_hash(k, h);
            if (idx >= flat_cap) return false;
            return flat_remove_slot(idx);
        }
        if (!comparator && !k) mcj_throw_npe();
        McjGcKeep _ko(owner_obj()), _kk(k), _kv(v);
        if (!tree) {
            uint32_t pos = 0u;
            int r = tree_find_small(k, pos);
            if (r >= 0) {
                if (r == 0 || !java_eq(tree_slots()[pos].val, v)) return false;
                r = tree_find_small(k, pos);
                if (r == 1) return tree_remove_at(pos);
                if (r == 0) return false;
            }
            if (!tree) return false;
        }
        auto* n = tree->entries.find(k, mod_count);
        if (!n || !java_eq(n->val, v)) return false;
        n = tree->entries.find(k, mod_count);
        if (!n) return false;
        remove_tree_iter(n);
        return true;
    }

    void clear() {
        if (unmodifiable) mcj_throw_uoe();
        if (is_sharded()) {
            ChmShard* shs = load_shards();
            if (!shs) return;
            for (size_t si = 0; si < kChmShards; ++si) {
                ChmShard& sh = shs[si];
                std::lock_guard<MapMutex> lk(sh.mu);
                if ((sh.len.load(std::memory_order_relaxed) > 0u || sh.used > 0u) && sh.slots && sh.cap > 0u) {
                    McjGcDeferGuard _gd;
                    SeqWriteGuard _sw(&sh.seq);
                    slots_zero_atomic(sh.slots, sh.cap);
                    sh.len.store(0u, std::memory_order_relaxed);
                    sh.used = 0u;
                    ++sh.mod_count;
                }
            }
            return;
        }
        if (is_flat()) {
            if (flat_len > 0u || flat_used > 0u) {
                if (flat_slots && flat_cap > 0u) {
                    McjGcDeferGuard _gd;
                    if (mode == MapMode::IDENTITY) {
                        SeqWriteGuard _sw(&flat_seq);
                        slots_zero_atomic(flat_slots, flat_cap);
                        __atomic_store_n(&flat_len, 0u, __ATOMIC_RELAXED);
                    } else {
                        std::memset(flat_slots, 0, static_cast<size_t>(flat_cap) * sizeof(FlatSlot));
                        if (is_linked()) {
                            linked.head = -1;
                            linked.tail = -1;
                        }
                        flat_len = 0u;
                    }
                    flat_used = 0u;
                    ++mod_count;
                }
            }
            return;
        }
        if (tree) {
            if (!tree->entries.empty()) {
                { McjGcDeferGuard _gd; tree->entries.clear(); }
                ++mod_count;
            }
        } else if (flat_len > 0u) {
            McjGcDeferGuard _gd;
            if (flat_slots) std::memset(flat_slots, 0, static_cast<size_t>(flat_len) * sizeof(TreeSlot));
            flat_len = 0u;
            ++mod_count;
        }
    }

    // Snapshot helper: caller MUST NOT hold McjGcDeferGuard (acquires each shard lock before
    // deferring GC so a waiting thread never blocks STW safepoints on a shard mutex).
    template <typename Fn>
    void for_each_kv_snapshot(Fn&& fn) const {
        if (is_sharded()) {
            ChmShard* shs = load_shards();
            if (!shs) return;
            for (size_t si = 0; si < kChmShards; ++si) {
                std::lock_guard<MapMutex> lk(shs[si].mu);
                McjGcDeferGuard _gd;
                const FlatSlot* tbl = shs[si].slots;
                uint32_t cap = shs[si].cap;
                if (!tbl || shs[si].len.load(std::memory_order_relaxed) == 0u) continue;
                for (uint32_t i = 0; i < cap; ++i) {
                    if (tbl[i].state == 1u) fn(tbl[i].key, tbl[i].val);
                }
            }
            return;
        }
        McjGcDeferGuard _gd;
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return;
            if (is_linked()) {
                const LinkNode* lnk = links_of(flat_slots, flat_cap);
                for (int32_t cur = linked.head; cur >= 0; cur = lnk[cur].next) {
                    fn(flat_slots[cur].key, flat_slots[cur].val);
                }
                return;
            }
            for (uint32_t i = 0; i < flat_cap; ++i) {
                if (flat_slots[i].state == 1u) fn(flat_slots[i].key, flat_slots[i].val);
            }
            return;
        }
        if (tree) {
            for (auto* it = tree->entries.begin(); it; it = RbTreeMap::successor(it)) fn(it->key, it->val);
        } else if (flat_slots && flat_len > 0u) {
            const TreeSlot* ts = tree_slots();
            for (uint32_t i = 0; i < flat_len; ++i) fn(ts[i].key, ts[i].val);
        }
    }

    template <typename Fn>
    void for_each_kv(Fn&& fn) const {
        if (is_sharded()) {
            size_t est = size();
            if (est == 0u) return;
            McjGcKeep _ko(owner_obj());
            GcObjBuf snap;
            snap.reserve_exact(est * 2u);
            for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                snap.push_back(k);
                snap.push_back(v);
            });
            McjGcKeep _ksnap(snap.array());
            for (size_t i = 0; i + 1 < snap.size(); i += 2) {
                fn(snap[i], snap[i + 1]);
            }
            return;
        }
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return;
            McjGcKeep _ko(owner_obj());
            if (is_linked()) {
                McjGcKeep _kt(flat_table);
                FlatSlot* const tbl = flat_slots;
                const uint32_t mc = mod_count;
                const LinkNode* lnk = links_of(tbl, flat_cap);
                for (int32_t cur = linked.head; cur >= 0; ) {
                    int32_t nxt = lnk[cur].next;
                    fn(tbl[cur].key, tbl[cur].val);
                    if (flat_slots != tbl || mod_count != mc) mcj_throw_cme();
                    cur = nxt;
                }
                return;
            }
            for (uint32_t i = 0; i < flat_cap; ++i) {
                if (flat_slots[i].state == 1u) fn(flat_slots[i].key, flat_slots[i].val);
            }
            return;
        }
        if (tree) {
            McjGcKeep _ko(owner_obj());
            const uint32_t mc = mod_count;
            for (auto* it = tree->entries.begin(); it; ) {
                auto* nxt = RbTreeMap::successor(it);
                fn(it->key, it->val);
                if (!tree || mod_count != mc) mcj_throw_cme();
                it = nxt;
            }
        } else if (flat_slots && flat_len > 0u) {
            McjGcKeep _ko(owner_obj());
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            const TreeSlot* ts = tree_slots();
            const uint32_t len = flat_len;
            const uint32_t mc = mod_count;
            for (uint32_t i = 0; i < len; ++i) {
                fn(ts[i].key, ts[i].val);
                if (tree || flat_table != tb || mod_count != mc) mcj_throw_cme();
            }
        }
    }

    template <typename Fn>
    bool any_kv(Fn&& fn) const {
        if (is_sharded()) {
            size_t est = size();
            if (est == 0u) return false;
            McjGcKeep _ko(owner_obj());
            GcObjBuf snap;
            snap.reserve_exact(est * 2u);
            for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                snap.push_back(k);
                snap.push_back(v);
            });
            McjGcKeep _ksnap(snap.array());
            for (size_t i = 0; i + 1 < snap.size(); i += 2) {
                if (fn(snap[i], snap[i + 1])) return true;
            }
            return false;
        }
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return false;
            McjGcKeep _ko(owner_obj());
            if (is_linked()) {
                McjGcKeep _kt(flat_table);
                FlatSlot* const tbl = flat_slots;
                const uint32_t mc = mod_count;
                const LinkNode* lnk = links_of(tbl, flat_cap);
                for (int32_t cur = linked.head; cur >= 0; ) {
                    int32_t nxt = lnk[cur].next;
                    bool hit = fn(tbl[cur].key, tbl[cur].val);
                    if (flat_slots != tbl || mod_count != mc) mcj_throw_cme();
                    if (hit) return true;
                    cur = nxt;
                }
                return false;
            }
            for (uint32_t i = 0; i < flat_cap; ++i) {
                if (flat_slots[i].state == 1u && fn(flat_slots[i].key, flat_slots[i].val)) return true;
            }
            return false;
        }
        if (tree) {
            McjGcKeep _ko(owner_obj());
            const uint32_t mc = mod_count;
            for (auto* it = tree->entries.begin(); it; ) {
                auto* nxt = RbTreeMap::successor(it);
                bool hit = fn(it->key, it->val);
                if (!tree || mod_count != mc) mcj_throw_cme();
                if (hit) return true;
                it = nxt;
            }
        } else if (flat_slots && flat_len > 0u) {
            McjGcKeep _ko(owner_obj());
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            const TreeSlot* ts = tree_slots();
            const uint32_t len = flat_len;
            const uint32_t mc = mod_count;
            for (uint32_t i = 0; i < len; ++i) {
                bool hit = fn(ts[i].key, ts[i].val);
                if (tree || flat_table != tb || mod_count != mc) mcj_throw_cme();
                if (hit) return true;
            }
        }
        return false;
    }

    template <typename Fn>
    void for_each_kv_mut(Fn&& fn) {
        if (is_flat()) {
            if (!flat_slots || flat_len == 0u) return;
            McjGcKeep _ko(owner_obj());
            if (is_linked()) {
                McjGcKeep _kt(flat_table);
                FlatSlot* const tbl = flat_slots;
                const uint32_t mc = mod_count;
                const LinkNode* lnk = links_of(tbl, flat_cap);
                for (int32_t cur = linked.head; cur >= 0; ) {
                    int32_t nxt = lnk[cur].next;
                    McjObj* key = tbl[cur].key;
                    McjObj* orig_v = tbl[cur].val;
                    McjGcKeep _kk(key), _kv(orig_v);
                    McjObj* new_v = orig_v;
                    fn(key, new_v);
                    if (flat_slots != tbl || mod_count != mc) mcj_throw_cme();
                    tbl[cur].val = new_v;
                    cur = nxt;
                }
                return;
            }
            if (mode == MapMode::IDENTITY) {
                McjGcKeep _kt(flat_table);
                FlatSlot* const tbl = flat_slots;
                const uint32_t cap = flat_cap;
                const uint32_t mc = mod_count;
                for (uint32_t i = 0; i < cap; ++i) {
                    if (tbl[i].state == 1u) {
                        McjObj* key = tbl[i].key;
                        McjObj* new_v = tbl[i].val;
                        McjGcKeep _kk(key), _kv(new_v);
                        fn(key, new_v);
                        if (flat_slots != tbl || mod_count != mc) mcj_throw_cme();
                        McjGcDeferGuard _gd;
                        SeqWriteGuard _sw(&flat_seq);
                        __atomic_store_n(&tbl[i].val, new_v, __ATOMIC_RELAXED);
                    }
                }
                return;
            }
            for (uint32_t i = 0; i < flat_cap; ++i) {
                if (flat_slots[i].state == 1u) fn(flat_slots[i].key, flat_slots[i].val);
            }
            return;
        }
        if (tree) {
            McjGcKeep _ko(owner_obj());
            const uint32_t mc = mod_count;
            for (auto* it = tree->entries.begin(); it; ) {
                auto* nxt = RbTreeMap::successor(it);
                McjObj* key = it->key;
                McjObj* orig_v = it->val;
                McjGcKeep _kk(key), _kv(orig_v);
                McjObj* new_v = orig_v;
                fn(key, new_v);
                if (!tree || mod_count != mc) mcj_throw_cme();
                it->val = new_v;
                it = nxt;
            }
        } else if (flat_slots && flat_len > 0u) {
            McjGcKeep _ko(owner_obj());
            McjByteArray* tb = flat_table;
            McjGcKeep _kt(tb);
            TreeSlot* ts = tree_slots();
            const uint32_t len = flat_len;
            const uint32_t mc = mod_count;
            for (uint32_t i = 0; i < len; ++i) {
                McjObj* key = ts[i].key;
                McjObj* orig_v = ts[i].val;
                McjGcKeep _kk(key), _kv(orig_v);
                McjObj* new_v = orig_v;
                fn(key, new_v);
                if (tree || flat_table != tb || mod_count != mc) mcj_throw_cme();
                ts[i].val = new_v;
            }
        }
    }

    void trace(McjGcVisitor& v) const {
        if (mode == MapMode::TREE) {
            if (comparator) v.visit(comparator);
        } else if (defaults) {
            v.visit(defaults);
        }
        if (is_sharded()) {
            ChmShard* shs = __atomic_load_n(&chm_shards, __ATOMIC_RELAXED);
            if (!shs) return;
            for (size_t si = 0; si < kChmShards; ++si) {
                const ChmShard& sh = shs[si];
                if (sh.table) v.visit(sh.table);
                if (!sh.slots || sh.len.load(std::memory_order_relaxed) == 0u) continue;
                const FlatSlot* tbl = sh.slots;
                uint32_t cap = sh.cap;
                for (uint32_t i = 0; i < cap; ++i) {
                    if (tbl[i].state == 1u) {
                        if (tbl[i].key) v.visit(tbl[i].key);
                        if (tbl[i].val) v.visit(tbl[i].val);
                    }
                }
            }
            return;
        }
        if (is_flat()) {
            if (flat_table) v.visit(flat_table);
            if (!flat_slots || flat_len == 0u) return;
            const FlatSlot* tbl = flat_slots;
            uint32_t cap = flat_cap;
            for (uint32_t i = 0; i < cap; ++i) {
                if (tbl[i].state == 1u) {
                    if (tbl[i].key) v.visit(tbl[i].key);
                    if (tbl[i].val) v.visit(tbl[i].val);
                }
            }
            return;
        }
        if (tree) {
            tree->entries.trace(v);
        } else {
            if (flat_table) v.visit(flat_table);
            if (flat_slots && flat_len > 0u) {
                const TreeSlot* ts = tree_slots();
                for (uint32_t i = 0; i < flat_len; ++i) {
                    if (ts[i].key) v.visit(ts[i].key);
                    if (ts[i].val) v.visit(ts[i].val);
                }
            }
        }
    }
};

#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjFastIter> : std::true_type {};
template <> struct McjGcTrivialPayload<McjVecIterator> : std::true_type {};
template <> struct McjGcTrivialPayload<McjSingletonIterObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjSingletonListObj> : std::true_type {};
#endif

namespace {
struct MapSyncLock {
    const McjMapImpl* imp = nullptr;
    bool locked = false;
    explicit MapSyncLock(const McjMapImpl* p, bool take = true) : imp(p) {
        if (take && p) lock();
    }
    [[gnu::always_inline]] void lock() {
        if (!locked && imp) {
            imp->lock_sync();
            locked = true;
        }
    }
    [[gnu::always_inline]] void unlock() {
        if (locked && imp) {
            locked = false;
            imp->unlock_sync();
        }
    }
    ~MapSyncLock() { unlock(); }
    MapSyncLock(const MapSyncLock&) = delete;
    MapSyncLock& operator=(const MapSyncLock&) = delete;
};

// Leaf TLS allocation fast path for trivially-destructible small GC objects (no atomic lock-or
// on the unpublished object, no EH pad). Callers must pin pointer args on the slow fallback.
template <typename T, bool CtorNoThrow = false, typename... Args>
[[gnu::always_inline]] inline T* mcj_try_alloc_leaf(Args&&... args) noexcept {
#if MCJ_GC_MODE == 0
    return mcj_alloc<T>(std::forward<Args>(args)...);
#else
    static_assert(McjGcTrivialPayload<T>::value, "requires McjGcTrivialPayload");
    static_assert(!McjGcDynamicDtor<T>::value, "cannot use with dynamic dtor");
    static_assert(std::is_nothrow_constructible_v<T, Args...> || CtorNoThrow,
                  "requires non-throwing constructor");
    constexpr size_t kSz = sizeof(T);
    static_assert(kSz <= kMcjGcMaxSmall && alignof(T) <= 16u, "exceeds small GC class");
    constexpr uint32_t kSc = mcj_gc_size_class(kSz);
    static_assert(kMcjGcClassSizes[kSc] % alignof(T) == 0u, "size class breaks alignment");
    McjGcDeferGuard defer_guard;
    void* mem = mcj_gc_try_alloc_tls_sc(kSc);
    if (!mem) [[unlikely]] return nullptr;
    auto* obj = ::new (mem) T(std::forward<Args>(args)...);
    obj->gc_bits_set_init(MCJ_GC_MANAGED);
    mcj_gc_publish_small_sc(obj, kSc, false);
    return obj;
#endif
}
[[gnu::noinline]] McjFastIter* mcj_alloc_fast_iter_slow(McjObj* c, McjFastIter::Kind k, uint32_t mod,
                                                        bool u, const McjClassInfo* cls, bool rev) {
    McjGcKeep _kc(c);
    return mcj_alloc<McjFastIter>(c, k, mod, u, cls, rev);
}
[[gnu::always_inline]] inline McjFastIter* mcj_alloc_fast_iter(
    McjObj* c, McjFastIter::Kind k, uint32_t mod, bool u = false,
    const McjClassInfo* cls = &MCJ_CLS_java_util_Iterator, bool rev = false) {
    if (auto* it = mcj_try_alloc_leaf<McjFastIter>(c, k, mod, u, cls, rev)) [[likely]] return it;
    return mcj_alloc_fast_iter_slow(c, k, mod, u, cls, rev);
}
[[gnu::noinline]] McjSingletonIterObj* mcj_alloc_singleton_iter_slow(McjObj* e, int32_t cursor) {
    McjGcKeep _ke(e);
    return mcj_alloc<McjSingletonIterObj>(e, cursor);
}
[[gnu::always_inline]] inline McjSingletonIterObj* mcj_alloc_singleton_iter(McjObj* e, int32_t cursor = 0) {
    if (auto* it = mcj_try_alloc_leaf<McjSingletonIterObj>(e, cursor)) [[likely]] return it;
    return mcj_alloc_singleton_iter_slow(e, cursor);
}
[[gnu::noinline]] McjSingletonListObj* mcj_alloc_singleton_list_slow(McjObj* e) {
    McjGcKeep _ke(e);
    return mcj_alloc<McjSingletonListObj>(e);
}
[[gnu::always_inline]] inline McjSingletonListObj* mcj_alloc_singleton_list(McjObj* e) {
    if (auto* sl = mcj_try_alloc_leaf<McjSingletonListObj>(e)) [[likely]] return sl;
    return mcj_alloc_singleton_list_slow(e);
}
McjObj* McjSingletonListObj::j_iterator() { return mcj_alloc_singleton_iter(elem, 0); }
bool McjSingletonListObj::j_equals(McjObj* other) {
    if (this == other) return true;
    if (!other) return false;
    if (other->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        McjGcKeep _kt(this), _ko(other);
        return java_eq(elem, static_cast<McjSingletonListObj*>(other)->elem);
    }
    if (!mcj_instanceof(other, &MCJ_CLS_java_util_List)) return false;
    McjGcKeep _kt(this), _ko(other);
    ColDepthGuard dg;
    if (rt_Collection_size(other) != 1) return false;
    McjObj* it = other->j_iterator();
    McjGcKeep _kit(it);
    return it->j_hasNext() && java_eq(elem, it->j_next()) && !it->j_hasNext();
}
int32_t McjSingletonListObj::j_hashCode() {
    McjGcKeep _kt(this);
    ColDepthGuard dg;
    return static_cast<int32_t>(31u + (elem ? static_cast<uint32_t>(elem->j_hashCode()) : 0u));
}
McjString* McjSingletonListObj::j_toString() {
    McjGcKeep _kt(this);
    ColDepthGuard dg;
    std::string out = "[";
    out += (elem == this) ? "(this Collection)" : mcj_obj_to_utf8(elem);
    out += "]";
    return mcj_str_from_utf8(out);
}
[[gnu::noinline]] McjVecIterator* mcj_alloc_vec_iter_slow() {
    return mcj_alloc<McjVecIterator>();
}
[[gnu::always_inline]] inline McjVecIterator* mcj_alloc_vec_iter() {
    if (auto* it = mcj_try_alloc_leaf<McjVecIterator>()) [[likely]] return it;
    return mcj_alloc_vec_iter_slow();
}
[[gnu::noinline]] McjSetBase* mcj_alloc_set_slow(const McjClassInfo* cls, McjMapBase* m) {
    McjGcKeep _km(m);
    return mcj_alloc<McjSetBase>(cls, m);
}
[[gnu::always_inline]] inline McjSetBase* mcj_alloc_set_fast(const McjClassInfo* cls, McjMapBase* m) {
    // McjSetBase(cls, existing) is inline `: McjObj(k), backing(existing) {}` (non-throwing).
    if (auto* s = mcj_try_alloc_leaf<McjSetBase, true>(cls, m)) [[likely]] return s;
    return mcj_alloc_set_slow(cls, m);
}
template <typename V>
[[gnu::noinline]] V* mcj_alloc_map_view_slow(McjMapBase* m) {
    McjGcKeep _km(m);
    return mcj_alloc<V>(m);
}
template <typename V>
[[gnu::always_inline]] inline V* mcj_alloc_map_view_fast(McjMapBase* m) {
    if (auto* v = mcj_try_alloc_leaf<V>(m)) [[likely]] return v;
    return mcj_alloc_map_view_slow<V>(m);
}
// Lock-free seqlock empty-check & small-table snapshot for IdentityHashMap iterators.
// Returns make_empty_iterator() when empty, a populated McjVecIterator when cap <= 64 and
// no concurrent write raced, or nullptr (writing est_out when known) to fall back to locking.
template <bool NeedVals>
[[gnu::noinline]] McjObj* try_iter_identity_lockfree(
    McjMapBase* backing, bool attach_live_keys, bool map_unmod, size_t* est_out) {
    const McjMapImpl* imp = backing->impl;
    const uint64_t s1 = __atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE);
    if (s1 == 0u) [[unlikely]] return make_empty_iterator();
    if (s1 & 1u) [[unlikely]] return nullptr;
    const uint32_t len = __atomic_load_n(&imp->flat_len, __ATOMIC_RELAXED);
    if (len == 0u) {
        std::atomic_thread_fence(std::memory_order_acquire);
        if (__atomic_load_n(&imp->flat_seq, __ATOMIC_RELAXED) == s1) [[likely]] return make_empty_iterator();
        return nullptr;
    }
    constexpr uint32_t kMaxCap = 64u;
    McjObj* tmp_k[kMaxCap];
    McjObj* tmp_v[NeedVals ? kMaxCap : 1u];
    uint32_t count = 0u;
    {
        McjByteArray* tb = __atomic_load_n(&imp->flat_table, __ATOMIC_RELAXED);
        if (!tb) return nullptr;
        McjGcKeep _ktb(tb);
        const auto* tbl = __atomic_load_n(&imp->flat_slots, __ATOMIC_RELAXED);
        const uint32_t cap = __atomic_load_n(&imp->flat_cap, __ATOMIC_RELAXED);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (__atomic_load_n(&imp->flat_seq, __ATOMIC_RELAXED) != s1 || !tbl || cap == 0u) return nullptr;
        if (cap > kMaxCap) {
            *est_out = static_cast<size_t>(len);
            return nullptr;
        }
        for (uint32_t i = 0u; i < cap; ++i) {
            if (__atomic_load_n(&tbl[i].state, __ATOMIC_RELAXED) == 1u) {
                if (count >= kMaxCap) return nullptr;
                tmp_k[count] = __atomic_load_n(&tbl[i].key, __ATOMIC_RELAXED);
                if constexpr (NeedVals) tmp_v[count] = __atomic_load_n(&tbl[i].val, __ATOMIC_RELAXED);
                ++count;
            }
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (__atomic_load_n(&imp->flat_seq, __ATOMIC_RELAXED) != s1 || count != len) return nullptr;
    }
    McjGcKeep _kb(backing);
    auto* it = mcj_alloc_vec_iter();
    McjGcKeep _kit(it);
    if constexpr (NeedVals) {
        it->snapshot.assign_span(tmp_v, count);
        it->value_keys.assign_span(tmp_k, count);
        it->live_map = backing;
        it->is_map_values = true;
    } else {
        it->snapshot.assign_span(tmp_k, count);
        if (attach_live_keys) {
            it->live_map = backing;
            it->is_map_keys = true;
        }
        it->map_unmod = map_unmod;
    }
    it->check_map_mod = false;
    asm volatile("" :: "m"(tmp_k) : "memory");
    if constexpr (NeedVals) asm volatile("" :: "m"(tmp_v) : "memory");
    return it;
}
inline int32_t list_off_raw(McjListBase* l) {
    while (l && l->is_subview && l->sub.size < 0) l = l->sub.parent ? l->sub.parent : l->sub.root;
    return (l && l->is_subview) ? l->sub.offset : 0;
}
inline int32_t list_len_raw(McjListBase* l) {
    while (l && l->is_subview && l->sub.size < 0) l = l->sub.parent ? l->sub.parent : l->sub.root;
    if (!l) return 0;
    return l->is_subview ? l->sub.size : static_cast<int32_t>(l->items.size());
}
bool McjFastIter::j_hasNext() {
    if (kind == Kind::LIST) [[likely]] {
        auto* l = static_cast<McjListBase*>(container);
        if (!l->is_subview) [[likely]] return cursor < static_cast<uint32_t>(l->items.size());
        int32_t n = list_len_raw(l);
        return n > 0 && cursor < static_cast<uint32_t>(n);
    }
    if (kind >= Kind::TREE_KEYS) return cursor != McjMapImpl::kFlatEnd;
    return cursor < static_cast<McjMapBase*>(container)->impl->flat_cap;
}
[[gnu::noinline]] McjObj* McjFastIter::j_next_slow() {
    if (kind == Kind::LIST) {
        auto* l = static_cast<McjListBase*>(container);
        if (!l->is_subview) {
            if (l->mod_count != expected_mod) mcj_throw_cme();
            mcj_throw_nsee();
        }
        McjListBase* root = l->sub.root;
        if (root->mod_count != expected_mod) [[unlikely]] mcj_throw_cme();
        int32_t n = list_len_raw(l);
        if (n <= 0 || cursor >= static_cast<uint32_t>(n)) [[unlikely]] mcj_throw_nsee();
        int32_t off = list_off_raw(l);
        last_ret = static_cast<int32_t>(cursor++);
        return root->items[static_cast<size_t>(off + last_ret)];
    }
    auto* m = static_cast<McjMapBase*>(container);
    auto* impl = m->impl;
    if (impl->mod_count != expected_mod) [[unlikely]] mcj_throw_cme();
    if (kind >= Kind::TREE_KEYS) [[unlikely]] {
        if (cursor == McjMapImpl::kFlatEnd || impl->tree || !impl->flat_slots || cursor >= impl->flat_len) {
            mcj_throw_nsee();
        }
        uint32_t idx = cursor;
        const auto* ts = impl->tree_slots();
        McjObj* k = ts[idx].key;
        McjObj* v = ts[idx].val;
        last_ret = static_cast<int32_t>(idx);
        cursor = reversed
            ? (idx > 0u ? idx - 1u : McjMapImpl::kFlatEnd)
            : (idx + 1u < impl->flat_len ? idx + 1u : McjMapImpl::kFlatEnd);
        if (kind == Kind::TREE_KEYS) return k;
        if (kind == Kind::TREE_VALS) return v;
        return mcj_alloc<McjMapEntryObj>(k, v, m);
    }
    const uint32_t cap = impl->flat_cap;
    const auto* slots = impl->flat_slots;
    const uint32_t idx = cursor;
    if (idx >= cap || !slots) [[unlikely]] mcj_throw_nsee();
    last_ret = static_cast<int32_t>(idx);
    if (reversed) [[unlikely]] {
        cursor = impl->flat_retreat(idx);
    } else if (impl->is_linked()) {
        int32_t nxt = McjMapImpl::links_of(slots, cap)[idx].next;
        cursor = nxt >= 0 ? static_cast<uint32_t>(nxt) : McjMapImpl::kFlatEnd;
    } else {
        uint32_t i = idx + 1u;
        while (i < cap && slots[i].state != 1u) ++i;
        cursor = i < cap ? i : McjMapImpl::kFlatEnd;
    }
    if (kind == Kind::FLAT_KEYS) return slots[idx].key;
    if (kind == Kind::FLAT_VALS) return slots[idx].val;
    return mcj_alloc<McjMapEntryObj>(slots[idx].key, slots[idx].val, m);
}
McjObj* McjFastIter::j_next() {
    if (kind == Kind::LIST) [[likely]] {
        auto* l = static_cast<McjListBase*>(container);
        if (!l->is_subview) [[likely]] {
            const uint32_t c = cursor;
            if (l->mod_count != expected_mod || c >= l->items.len_) [[unlikely]] return j_next_slow();
            cursor = c + 1u;
            last_ret = static_cast<int32_t>(c);
            return l->items[c];
        }
        return j_next_slow();
    }
    if ((kind == Kind::FLAT_KEYS || kind == Kind::FLAT_VALS) && !reversed) [[likely]] {
        auto* impl = static_cast<McjMapBase*>(container)->impl;
        const uint32_t cap = impl->flat_cap;
        const uint32_t idx = cursor;
        if (impl->mod_count != expected_mod || idx >= cap) [[unlikely]] return j_next_slow();
        const auto* slots = impl->flat_slots;
        const auto& cur = slots[idx];
        McjObj* res = (kind == Kind::FLAT_KEYS) ? cur.key : cur.val;
        last_ret = static_cast<int32_t>(idx);
        if (impl->is_linked()) {
            int32_t nxt = McjMapImpl::links_of(slots, cap)[idx].next;
            cursor = nxt >= 0 ? static_cast<uint32_t>(nxt) : McjMapImpl::kFlatEnd;
        } else {
            uint32_t i = idx + 1u;
            while (i < cap && slots[i].state != 1u) ++i;
            cursor = i < cap ? i : McjMapImpl::kFlatEnd;
        }
        return res;
    }
    return j_next_slow();
}
bool McjVecIterator_hasNext_impl(McjVecIterator* it) {
    if (it->use_map_it) return !it->map_it_at_end;
    if (it->dyn_list) {
        int32_t sz = it->dyn_size(it->dyn_list, nullptr, 0).i;
        return sz > 0 && it->cursor < static_cast<size_t>(sz);
    }
    if (it->live_list) return it->cursor < static_cast<size_t>(list_len_raw(it->live_list));
    return it->cursor < it->snapshot.size();
}
McjObj* McjVecIterator_next_impl(McjVecIterator* it) {
    if (it->use_map_it) {
        auto* impl = it->live_map->impl;
        if (it->check_map_mod && impl->mod_count != it->expected_mod) mcj_throw_cme();
        if (it->map_it_at_end || !impl->tree || !it->map_it) mcj_throw_nsee();
        auto* cur = it->map_it;
        McjObj* k = cur->key;
        McjObj* v = cur->val;
        it->map_it = RbTreeMap::successor(cur);
        it->map_it_at_end = (it->map_it == nullptr);
        it->last_map_it = cur;
        it->has_last_map_it = true;
        it->last_map_key = k;
        it->last_ret = 1;
        if (it->is_map_keys) return k;
        if (it->is_map_values) return v;
        return mcj_alloc<McjMapEntryObj>(k, v, it->live_map);
    }
    if (it->dyn_list) {
        int32_t sz = it->dyn_size(it->dyn_list, nullptr, 0).i;
        if (sz <= 0 || it->cursor >= static_cast<size_t>(sz)) mcj_throw_nsee();
        McjSlot a{}; a.i = static_cast<int32_t>(it->cursor);
        McjObj* v = it->dyn_get(it->dyn_list, &a, 1).r;
        it->last_ret = static_cast<int32_t>(it->cursor++);
        return v;
    }
    if (it->live_list) {
        McjListBase* root = it->live_list->is_subview ? it->live_list->sub.root : it->live_list;
        if (root->mod_count != it->expected_mod) mcj_throw_cme();
        size_t sz = static_cast<size_t>(list_len_raw(it->live_list));
        if (it->cursor >= sz) mcj_throw_nsee();
        size_t off = static_cast<size_t>(list_off_raw(it->live_list));
        it->last_ret = static_cast<int32_t>(it->cursor);
        return root->items[off + it->cursor++];
    }
    if (it->check_map_mod && it->live_map && it->live_map->impl->mod_count != it->expected_mod) {
        mcj_throw_cme();
    }
    if (it->live_pq && it->live_pq->mod_count != it->expected_mod) {
        mcj_throw_cme();
    }
    if (it->cursor >= it->snapshot.size()) mcj_throw_nsee();
    it->last_ret = static_cast<int32_t>(it->cursor);
    return it->snapshot[it->cursor++];
}
bool McjVecIterator::j_hasNext() { return McjVecIterator_hasNext_impl(this); }
McjObj* McjVecIterator::j_next() { return McjVecIterator_next_impl(this); }

struct McjMapKeySetObj : McjSetBase {
    bool reversed_view = false;
    explicit McjMapKeySetObj(McjMapBase* m, const McjClassInfo* k = &MCJ_CLS_java_util_Set, bool rev = false) noexcept
        : McjSetBase(k, m), reversed_view(rev) {}
    McjObj* j_iterator() override {
        if (backing == mcj_collections_empty_map() ||
            (backing->klass->cls_id == MCJ_CID_HASHTABLE && backing->impl->empty())) {
            return make_empty_iterator();
        }
        McjMapImpl* imp = backing->impl;
        if (!synchronized_ops && !imp->synchronized_ops && !imp->is_sharded()) {
            if (imp->is_flat() && (!reversed_view || imp->is_linked())) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::FLAT_KEYS,
                                               imp->mod_count, unmodifiable,
                                               &MCJ_CLS_java_util_Iterator, reversed_view);
                it->cursor = reversed_view ? imp->flat_rbegin() : imp->flat_begin();
                return it;
            }
            if (imp->is_tree_small()) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::TREE_KEYS,
                                               imp->mod_count, unmodifiable,
                                               &MCJ_CLS_java_util_Iterator, reversed_view);
                uint32_t len = imp->flat_len;
                it->cursor = len > 0u ? (reversed_view ? len - 1u : 0u) : McjMapImpl::kFlatEnd;
                return it;
            }
            if (!reversed_view) {
                auto* it = mcj_alloc<McjVecIterator>();
                it->live_map = backing;
                if (backing->impl->tree) {
                    it->map_it = backing->impl->tree->entries.begin();
                    it->map_it_at_end = (it->map_it == nullptr);
                    it->use_map_it = true;
                }
                it->is_map_keys = true;
                it->map_unmod = unmodifiable;
                it->check_map_mod = true;
                it->expected_mod = backing->impl->mod_count;
                return it;
            }
        }
        if (imp->mode == MapMode::IDENTITY && __atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) {
            return make_empty_iterator();
        }
        McjGcKeep _kself(this), _kb(backing);
        size_t est = 0;
        if (imp->mode == MapMode::IDENTITY && !reversed_view) {
            if (McjObj* fast = try_iter_identity_lockfree<false>(backing, true, unmodifiable, &est)) return fast;
        }
        if (est == 0u) {
            MapSyncLock lk(imp, false);
            if (imp->synchronized_ops) lk.lock();
            est = imp->size();
        }
        if (est == 0u) return make_empty_iterator();
        auto* it = mcj_alloc_vec_iter();
        McjGcKeep _kit(it);
        it->snapshot.reserve_exact(est);
        uint32_t mod = 0;
        {
            MapSyncLock lk(imp, false);
            if (imp->synchronized_ops) lk.lock();
            size_t n = imp->size();
            if (n == 0u) return make_empty_iterator();
            if (n > it->snapshot.capacity()) it->snapshot.reserve_exact(n);
            imp->for_each_kv_snapshot([&](McjObj* k, McjObj*) { it->snapshot.push_back(k); });
            if (reversed_view && it->snapshot.size() > 1u) {
                McjGcDeferGuard _gd;
                std::reverse(it->snapshot.begin(), it->snapshot.end());
            }
            mod = backing->impl->mod_count;
        }
        it->live_map = backing;
        it->is_map_keys = true;
        it->map_unmod = unmodifiable;
        it->check_map_mod = false;
        it->expected_mod = mod;
        return it;
    }
};

struct McjMapEntrySetObj : McjSetBase {
    explicit McjMapEntrySetObj(McjMapBase* m) noexcept : McjSetBase(&MCJ_CLS_java_util_Set, m) {}
    int32_t j_hashCode() override {
        McjGcKeep _kself(this), _kb(backing);
        ColDepthGuard dg;
        MapSyncLock lk(backing->impl, false);
        if (synchronized_ops || backing->impl->synchronized_ops) lk.lock();
        uint32_t h = 0;
        backing->impl->for_each_kv([&](McjObj* k, McjObj* v) {
            uint32_t kh = k ? static_cast<uint32_t>(k->j_hashCode()) : 0u;
            uint32_t vh = v ? static_cast<uint32_t>(v->j_hashCode()) : 0u;
            h += (kh ^ vh);
        });
        return static_cast<int32_t>(h);
    }
    McjObj* j_iterator() override {
        if (backing == mcj_collections_empty_map() ||
            (backing->klass->cls_id == MCJ_CID_HASHTABLE && backing->impl->empty())) {
            return make_empty_iterator();
        }
        McjMapImpl* imp = backing->impl;
        if (!synchronized_ops && !imp->synchronized_ops && !imp->is_sharded()) {
            if (imp->is_flat()) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::FLAT_ENTRIES, imp->mod_count, unmodifiable);
                it->cursor = imp->flat_begin();
                return it;
            }
            if (imp->is_tree_small()) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::TREE_ENTRIES, imp->mod_count, unmodifiable);
                it->cursor = imp->flat_len > 0u ? 0u : McjMapImpl::kFlatEnd;
                return it;
            }
            auto* it = mcj_alloc<McjVecIterator>();
            it->live_map = backing;
            if (backing->impl->tree) {
                it->map_it = backing->impl->tree->entries.begin();
                it->map_it_at_end = (it->map_it == nullptr);
                it->use_map_it = true;
            }
            it->is_map_entries = true;
            it->map_unmod = unmodifiable;
            it->check_map_mod = true;
            it->expected_mod = backing->impl->mod_count;
            return it;
        }
        if (imp->mode == MapMode::IDENTITY && __atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) {
            return make_empty_iterator();
        }
        McjGcKeep _kself(this), _kb(backing);
        size_t est = 0;
        {
            MapSyncLock lk(imp, false);
            if (imp->synchronized_ops) lk.lock();
            est = imp->size();
        }
        if (est == 0u) return make_empty_iterator();
        GcObjBuf kvs;
        kvs.reserve_exact(est * 2u);
        uint32_t mod = 0;
        {
            MapSyncLock lk(backing->impl, false);
            if (backing->impl->synchronized_ops) lk.lock();
            size_t n = backing->impl->size();
            if (n == 0u) return make_empty_iterator();
            if (n * 2u > kvs.capacity()) kvs.reserve_exact(n * 2u);
            backing->impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                kvs.push_back(k);
                kvs.push_back(v);
            });
            mod = backing->impl->mod_count;
        }
        McjGcKeep _kkvs(kvs.array());
        if (kvs.size() < 2u) return make_empty_iterator();
        auto* it = mcj_alloc_vec_iter();
        McjGcKeep _kit(it);
        it->snapshot.reserve_exact(kvs.size() / 2u);
        for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
            McjObj* e = mcj_alloc<McjMapEntryObj>(kvs[i], kvs[i + 1], backing);
            it->snapshot.push_back_unchecked(e);
        }
        it->live_map = backing;
        it->is_map_entries = true;
        it->map_unmod = unmodifiable;
        it->check_map_mod = false;
        it->expected_mod = mod;
        return it;
    }
    McjString* j_toString() override {
        McjGcKeep _kself(this), _kb(backing);
        std::string out = "[";
        bool first = true;
        backing->impl->for_each_kv([&](McjObj* k, McjObj* v) {
            if (!first) out += ", ";
            first = false;
            out += (k == backing) ? "(this Map)" : mcj_obj_to_utf8(k);
            out += "=";
            out += (v == backing) ? "(this Map)" : mcj_obj_to_utf8(v);
        });
        out += "]";
        return mcj_str_from_utf8(out);
    }
};

struct McjMapValuesObj : McjObj {
    McjMapBase* backing = nullptr;
    explicit McjMapValuesObj(McjMapBase* m) noexcept : McjObj(&MCJ_CLS_java_util_Collection), backing(m) {}
    McjObj* j_iterator() override {
        if (backing == mcj_collections_empty_map() ||
            (backing->klass->cls_id == MCJ_CID_HASHTABLE && backing->impl->empty())) {
            return make_empty_iterator();
        }
        McjMapImpl* imp = backing->impl;
        if (!imp->synchronized_ops && !imp->is_sharded()) {
            if (imp->is_flat()) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::FLAT_VALS, imp->mod_count);
                it->cursor = imp->flat_begin();
                return it;
            }
            if (imp->is_tree_small()) {
                auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::TREE_VALS, imp->mod_count);
                it->cursor = imp->flat_len > 0u ? 0u : McjMapImpl::kFlatEnd;
                return it;
            }
            auto* it = mcj_alloc<McjVecIterator>();
            it->live_map = backing;
            if (backing->impl->tree) {
                it->map_it = backing->impl->tree->entries.begin();
                it->map_it_at_end = (it->map_it == nullptr);
                it->use_map_it = true;
            }
            it->is_map_values = true;
            it->check_map_mod = true;
            it->expected_mod = backing->impl->mod_count;
            return it;
        }
        if (imp->mode == MapMode::IDENTITY && __atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) {
            return make_empty_iterator();
        }
        McjGcKeep _kself(this), _kb(backing);
        size_t est = 0;
        if (imp->mode == MapMode::IDENTITY) {
            if (McjObj* fast = try_iter_identity_lockfree<true>(backing, false, false, &est)) return fast;
        }
        if (est == 0u) {
            MapSyncLock lk(imp, false);
            if (imp->synchronized_ops) lk.lock();
            est = imp->size();
        }
        if (est == 0u) return make_empty_iterator();
        auto* it = mcj_alloc_vec_iter();
        McjGcKeep _kit(it);
        it->snapshot.reserve_exact(est);
        it->value_keys.reserve_exact(est);
        uint32_t mod = 0;
        {
            MapSyncLock lk(backing->impl, false);
            if (backing->impl->synchronized_ops) lk.lock();
            size_t n = backing->impl->size();
            if (n == 0u) return make_empty_iterator();
            if (n > it->snapshot.capacity()) it->snapshot.reserve_exact(n);
            if (n > it->value_keys.capacity()) it->value_keys.reserve_exact(n);
            backing->impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                it->snapshot.push_back(v);
                it->value_keys.push_back(k);
            });
            mod = backing->impl->mod_count;
        }
        it->live_map = backing;
        it->is_map_values = true;
        it->check_map_mod = false;
        it->expected_mod = mod;
        return it;
    }
    McjString* j_toString() override {
        McjGcKeep _kself(this), _kb(backing);
        std::string out = "[";
        bool first = true;
        backing->impl->for_each_kv([&](McjObj*, McjObj* v) {
            if (!first) out += ", ";
            first = false;
            out += (v == backing) ? "(this Map)" : mcj_obj_to_utf8(v);
        });
        out += "]";
        return mcj_str_from_utf8(out);
    }
    void mcj_trace(McjGcVisitor& v) override { if (backing) v.visit(backing); }
};

struct McjLifoQueueObj : McjObj {
    McjObj* deque = nullptr;
    explicit McjLifoQueueObj(McjObj* d) : McjObj(&MCJ_CLS_java_util_Queue), deque(d) {}
    McjObj* j_iterator() override { return deque->j_iterator(); }
    McjString* j_toString() override { return deque->j_toString(); }
    void mcj_trace(McjGcVisitor& v) override { if (deque) v.visit(deque); }
};

const void* const kVptrSetBase = mcj_init_vptr<McjSetBase>(&MCJ_CLS_java_util_HashSet, nullptr);
const void* const kVptrMapKeySet = mcj_init_vptr<McjMapKeySetObj>(nullptr);
const void* const kVptrMapEntrySet = mcj_init_vptr<McjMapEntrySetObj>(nullptr);
const void* const kVptrMapValues = mcj_init_vptr<McjMapValuesObj>(nullptr);
const void* const kVptrLifoQueue = mcj_init_vptr<McjLifoQueueObj>(nullptr);

static inline McjLifoQueueObj* as_lifo_queue(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrLifoQueue ? static_cast<McjLifoQueueObj*>(o) : nullptr;
}
static inline McjMapValuesObj* as_map_values(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrMapValues ? static_cast<McjMapValuesObj*>(o) : nullptr;
}
static inline McjMapKeySetObj* as_map_key_set(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrMapKeySet ? static_cast<McjMapKeySetObj*>(o) : nullptr;
}
static inline McjMapEntrySetObj* as_map_entry_set(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrMapEntrySet ? static_cast<McjMapEntrySetObj*>(o) : nullptr;
}

[[gnu::noinline]] static bool is_set_like_slow(McjObj* o) {
    if (obj_vptr(o) == kVptrObj) return false;
    return dynamic_cast<McjSetBase*>(o) != nullptr;
}

static inline bool is_set_like(McjObj* o) {
    if (!o) return false;
    const McjClassInfo* k = o->klass;
    int32_t id = k->cls_id;
    if (is_builtin_set_cid(id)) return true;
    if (id == MCJ_CID_SET || id == MCJ_CLS_java_util_SequencedSet.cls_id) {
        const void* vp = obj_vptr(o);
        if (vp == kVptrMapKeySet || vp == kVptrMapEntrySet || vp == kVptrSetBase) return true;
        return is_set_like_slow(o);
    }
    if (id < MCJ_CID_USER_BASE) return false;
    if (k->hooks) return k->hooks->base_kind == MCJ_BASE_SET;
    return is_set_like_slow(o);
}

static inline McjSetBase* as_set_base(McjObj* o) {
    return is_set_like(o) ? static_cast<McjSetBase*>(o) : nullptr;
}

[[gnu::noinline]] static McjMapBase* as_map_base_slow(McjObj* o) {
    if (obj_vptr(o) == kVptrObj) return nullptr;
    return dynamic_cast<McjMapBase*>(o);
}

static inline McjMapBase* as_map_base(McjObj* o) {
    if (!o) return nullptr;
    const McjClassInfo* k = o->klass;
    if (k->cls_id < MCJ_CID_USER_BASE) [[likely]] return static_cast<McjMapBase*>(o);
    if (k->hooks) return k->hooks->base_kind == MCJ_BASE_MAP ? static_cast<McjMapBase*>(o) : nullptr;
    return as_map_base_slow(o);
}

// Returns the overridden entrySet() trampoline for a user Map subclass, or nullptr for
// plain builtin maps and subclasses that inherit entrySet().
// Note: rt_Map_entrySet itself must stay raw for McjMapBase receivers because invokespecial
// (super.entrySet()) calls it directly.
static inline McjTrampolineFn map_entry_set_override(const McjObj* o) {
    const McjClassInfo* k = o->klass;
    if (k->cls_id < MCJ_CID_USER_BASE) [[likely]] return nullptr;
    return find_user_method_rec(k, "entrySet", "()Ljava/util/Set;");
}

static inline int32_t map_dyn_size(McjObj* o) {
    if (o->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(o->klass, "size", "()I")) return fn(o, nullptr, 0).i;
    }
    return rt_Map_size(o);
}
static inline McjObj* map_dyn_get(McjObj* o, McjObj* k) {
    if (o->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(o->klass, "get", "(Ljava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[1]; a[0].r = k; return fn(o, a, 1).r;
        }
    }
    return rt_Map_get(o, k);
}
static inline bool map_dyn_contains_key(McjObj* o, McjObj* k) {
    if (o->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(o->klass, "containsKey", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = k; return fn(o, a, 1).i != 0;
        }
    }
    return rt_Map_containsKey(o, k) != 0;
}

inline void check_sublist_comod(McjListBase* l) {
    while (l && l->is_subview && l->sub.size < 0) l = l->sub.parent ? l->sub.parent : l->sub.root;
    if (l && l->is_subview && l->sub.root->mod_count != l->sub.expected_mod) {
        mcj_throw_cme();
    }
}
inline McjListBase* list_root(McjListBase* l) { return l->is_subview ? l->sub.root : l; }
inline int32_t list_off(McjListBase* l) { return list_off_raw(l); }
inline int32_t list_len(McjListBase* l) {
    if (l->is_subview) { check_sublist_comod(l); return list_len_raw(l); }
    return static_cast<int32_t>(l->items.size());
}
inline void list_bump_mod(McjListBase* l, int32_t size_delta) {
    for (McjListBase* cur = l; cur && cur->is_subview; cur = cur->sub.parent) {
        cur->sub.size += size_delta;
    }
    McjListBase* r = list_root(l);
    ++r->mod_count;
    for (McjListBase* cur = l; cur && cur->is_subview; cur = cur->sub.parent) {
        cur->sub.expected_mod = r->mod_count;
    }
}
inline bool find_abstract_list_ops(McjObj* o, McjTrampolineFn& sz_fn, McjTrampolineFn& get_fn) {
    sz_fn = nullptr; get_fn = nullptr;
    if (!o || !o->klass || o->klass->cls_id < MCJ_CID_USER_BASE) return false;
    if (!mcj_instanceof(o, &MCJ_CLS_java_util_AbstractList)) return false;
    for (const McjClassInfo* c = o->klass; c && c->cls_id >= MCJ_CID_USER_BASE; c = c->super_class) {
        for (uint32_t i = 0; i < c->method_count; ++i) {
            const auto& m = c->methods[i];
            if (!sz_fn && m.invoke && std::strcmp(m.name, "size") == 0 && std::strcmp(m.desc, "()I") == 0) sz_fn = m.invoke;
            if (!get_fn && m.invoke && std::strcmp(m.name, "get") == 0 && std::strcmp(m.desc, "(I)Ljava/lang/Object;") == 0) get_fn = m.invoke;
        }
    }
    return sz_fn != nullptr && get_fn != nullptr;
}
} // namespace

// ===========================================================================
// 1. McjListBase, McjMapBase, McjSetBase & PriorityQueue Virtuals
// ===========================================================================
McjString* McjListBase::j_toString() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_toString) return static_cast<McjString*>(klass->hooks->j_toString(this));
    if (is_abstract_list_user(this)) {
        ColDepthGuard dg;
        std::string out = "[";
        McjObj* it = j_iterator();
        McjGcKeep _kit(it);
        bool first = true;
        while (it->j_hasNext()) {
            if (!first) out += ", ";
            first = false;
            McjObj* e = it->j_next();
            out += (e == this) ? "(this Collection)" : mcj_obj_to_utf8(e);
        }
        out += "]";
        return mcj_str_from_utf8(out);
    }
    ListLockGuard lg(this);
    std::string out = "[";
    int32_t n = list_len(this);
    int32_t off = list_off(this);
    McjListBase* r = list_root(this);
    for (int32_t i = 0; i < n; ++i) {
        if (i) out += ", ";
        McjObj* e = r->items[static_cast<size_t>(off + i)];
        out += (e == this) ? "(this Collection)" : mcj_obj_to_utf8(e);
    }
    out += "]";
    return mcj_str_from_utf8(out);
}

bool McjListBase::j_equals(McjObj* other) {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_equals) return klass->hooks->j_equals(this, other) != 0;
    if (this == other) return true;
    ColDepthGuard dg;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_List)) return false;
    int32_t n = rt_Collection_size(this);
    if (rt_Collection_size(other) != n) return false;
    McjObj* it1 = j_iterator();
    McjObj* it2 = other->j_iterator();
    while (it1->j_hasNext() && it2->j_hasNext()) {
        if (!java_eq(it1->j_next(), it2->j_next())) return false;
    }
    return !it1->j_hasNext() && !it2->j_hasNext();
}
int32_t McjListBase::j_hashCode() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_hashCode) return klass->hooks->j_hashCode(this);
    ColDepthGuard dg;
    McjTrampolineFn sz_fn = nullptr, get_fn = nullptr;
    if (find_abstract_list_ops(this, sz_fn, get_fn)) {
        int32_t n = sz_fn(this, nullptr, 0).i;
        uint32_t h = 1;
        for (int32_t i = 0; i < n; ++i) {
            McjSlot arg{}; arg.i = i;
            McjObj* e = get_fn(this, &arg, 1).r;
            h = 31u * h + (e ? static_cast<uint32_t>(e->j_hashCode()) : 0u);
        }
        return static_cast<int32_t>(h);
    }
    if (is_abstract_list_user(this)) {
        uint32_t h = 1;
        McjObj* it = j_iterator();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            h = 31u * h + (e ? static_cast<uint32_t>(e->j_hashCode()) : 0u);
        }
        return static_cast<int32_t>(h);
    }
    int32_t n = list_len(this);
    McjListBase* r = list_root(this);
    int32_t off = list_off(this);
    uint32_t h = 1;
    for (int32_t i = 0; i < n; ++i) {
        McjObj* e = r->items[static_cast<size_t>(off + i)];
        h = 31u * h + (e ? static_cast<uint32_t>(e->j_hashCode()) : 0u);
    }
    return static_cast<int32_t>(h);
}
[[gnu::noinline]] static McjObj* list_iterator_slow(McjListBase* self) {
    McjGcKeep _mcj_kthis(self);
    if (self->klass && self->klass->hooks && self->klass->hooks->j_iterator) return self->klass->hooks->j_iterator(self);
    if (self == mcj_collections_empty_list()) return make_empty_iterator();
    if (auto li_fn = find_seq_list_iter(self)) {
        McjSlot a{}; a.i = 0;
        return li_fn(self, &a, 1).r;
    }
    McjTrampolineFn sz_fn = nullptr, get_fn = nullptr;
    if (find_abstract_list_ops(self, sz_fn, get_fn)) {
        auto* it = mcj_alloc<McjVecIterator>();
        it->dyn_list = self;
        it->dyn_size = sz_fn;
        it->dyn_get = get_fn;
        return it;
    }
    if (!self->is_subview && (self->synchronized_ops || self->klass->cls_id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST)) {
        ListLockGuard lg(self);
        int32_t n = list_len(self);
        if (n == 0) return make_empty_iterator();
        auto* it = mcj_alloc<McjVecIterator>();
        McjGcKeep _kit(it);
        McjListBase* r = list_root(self);
        int32_t off = list_off(self);
        it->snapshot.assign_list(r->items, static_cast<size_t>(off), static_cast<size_t>(n));
        return it;
    }
    McjListBase* r = list_root(self);
    return mcj_alloc_fast_iter(self, McjFastIter::Kind::LIST, r->mod_count);
}
McjObj* McjListBase::j_iterator() {
    if (!is_subview && !synchronized_ops &&
        (klass == &MCJ_CLS_java_util_ArrayList || klass == &MCJ_CLS_java_util_ArrayDeque ||
         klass == &MCJ_CLS_java_util_LinkedList)) [[likely]] {
        return mcj_alloc_fast_iter(this, McjFastIter::Kind::LIST, mod_count);
    }
    return list_iterator_slow(this);
}
McjObj* McjListBase::j_clone() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_clone) return klass->hooks->j_clone(this);
    const bool has_tail = (klass && klass->hooks && klass->instance_size > sizeof(McjListBase));
    auto* c = has_tail
        ? static_cast<McjListBase*>(mcjc_new_subobj(klass, MCJ_BASE_LIST, klass->instance_size))
        : mcj_alloc<McjListBase>(klass);
    McjGcKeep _kc(c);
    int32_t n = list_len(this);
    McjListBase* r = list_root(this);
    McjGcKeep _kr(r);
    int32_t off = list_off(this);
    c->items.assign_slice(r->items, static_cast<size_t>(off), static_cast<size_t>(n));
    c->synchronized_ops = synchronized_ops;
    if (has_tail) {
        const size_t tail_off = (sizeof(McjListBase) + 7u) & ~size_t(7u);
        if (klass->instance_size > tail_off) {
            McjGcDeferGuard _gd;
            std::memcpy(reinterpret_cast<uint8_t*>(c) + tail_off,
                        reinterpret_cast<const uint8_t*>(this) + tail_off,
                        klass->instance_size - tail_off);
        }
    }
    return c;
}
void McjListBase::mcj_trace(McjGcVisitor& v) {
    if (is_subview) [[unlikely]] {
        if (sub.root) v.visit(sub.root);
        if (sub.parent && sub.parent != sub.root) v.visit(sub.parent);
        return;
    }
    if (!items.has_heap()) {
        for (uint32_t i = 0; i < items.len_; ++i) {
            if (items.inline_[i]) v.visit(items.inline_[i]);
        }
        return;
    }
#if MCJ_GC_MODE != 0
    if (items.backing_) v.visit(items.backing_);
#endif
    uint32_t n = items.len_;
    if (n == 0u) return;
    uint32_t h = items.head_;
    uint32_t c = items.cap_;
    uint32_t first = c - h;
    if (first > n) first = n;
    for (uint32_t i = 0; i < first; ++i) {
        if (items.buf_[h + i]) v.visit(items.buf_[h + i]);
    }
    for (uint32_t i = first; i < n; ++i) {
        if (items.buf_[i - first]) v.visit(items.buf_[i - first]);
    }
}

McjObj* McjPriorityQueueObj::j_iterator() {
    McjGcKeep _mcj_kthis(this);
    auto* it = mcj_alloc<McjVecIterator>();
    McjGcKeep _kit(it);
    it->snapshot.assign_span(heap.data(), heap.size());
    it->live_pq = this;
    it->expected_mod = mod_count;
    return it;
}
McjString* McjPriorityQueueObj::j_toString() {
    McjGcKeep _mcj_kthis(this);
    std::string out = "[";
    for (size_t i = 0; i < heap.size(); ++i) {
        if (i) out += ", ";
        out += mcj_obj_to_utf8(heap[i]);
    }
    out += "]";
    return mcj_str_from_utf8(out);
}


#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjMapKeySetObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjMapEntrySetObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjMapValuesObj> : std::true_type {};
#endif

[[gnu::noinline]] static void map_base_init_slow(McjMapBase* self, const McjClassInfo* k) {
    MapMode m = MapMode::HASH;
    bool no_null_k = false, no_null_v = false, sync = false, conc = false;
    for (const McjClassInfo* p = k; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_CONCURRENT_SKIP_LIST_MAP) {
            m = MapMode::TREE; no_null_k = true; no_null_v = true; sync = true; conc = true; break;
        }
        if (p->cls_id == MCJ_CID_LINKEDHASHMAP) { m = MapMode::LINKED; break; }
        if (p->cls_id == MCJ_CID_TREEMAP) { m = MapMode::TREE; break; }
        if (p->cls_id == MCJ_CID_IDENTITYHASHMAP) { m = MapMode::IDENTITY; sync = true; break; }
        if (p->cls_id == MCJ_CID_CONCURRENT_HASHMAP) {
            // 16-stripe sharded flat table with per-shard seqlock reads; no coarse impl->mu.
            no_null_k = true; no_null_v = true; conc = true; break;
        }
        if (p->cls_id == MCJ_CID_HASHTABLE || p->cls_id == MCJ_CID_PROPERTIES) {
            no_null_k = true; no_null_v = true; sync = true; break;
        }
        if (p->cls_id == MCJ_CID_ENUM_MAP) { no_null_k = true; break; }
    }
    std::unique_ptr<McjMapImpl::ComputeState> cs;
    if (conc) cs = std::make_unique<McjMapImpl::ComputeState>();
    auto* imp = ::new (self->impl_storage) McjMapImpl(m);
    imp->allow_null_key = !no_null_k;
    imp->allow_null_val = !no_null_v;
    imp->synchronized_ops = sync;
    imp->is_concurrent = conc;
    imp->compute_state = std::move(cs);
    self->impl = imp;
}

McjMapBase::McjMapBase(const McjClassInfo* k) : McjObj(k) {
    static_assert(sizeof(McjMapImpl) <= McjMapBase::kInlineImplSize,
                  "McjMapImpl exceeds McjMapBase::kInlineImplSize");
    static_assert(alignof(McjMapImpl) <= 8u, "McjMapImpl alignment exceeds impl_storage");
    MapMode m;
    bool sync = false;
    if (k == &MCJ_CLS_java_util_IdentityHashMap) {
        // Serialize IdentityHashMap for JLS §17.4 memory safety: it never invokes user
        // hashCode/equals (no re-entrancy or deadlock risk), and callers can concurrently add to
        // Collections.newSetFromMap(new IdentityHashMap<>()) without external synchronization.
        m = MapMode::IDENTITY;
        sync = true;
    } else if (k == &MCJ_CLS_java_util_HashMap) {
        m = MapMode::HASH;
    } else if (k == &MCJ_CLS_java_util_LinkedHashMap) {
        m = MapMode::LINKED;
    } else if (k == &MCJ_CLS_java_util_TreeMap) {
        m = MapMode::TREE;
    } else {
        map_base_init_slow(this, k);
        return;
    }
    auto* imp = ::new (impl_storage) McjMapImpl(m);
    imp->synchronized_ops = sync;
    impl = imp;
}

#if MCJ_GC_MODE != 0
[[gnu::noinline]] static McjMapBase* mcj_alloc_map_slow(const McjClassInfo* cls) {
    return mcj_alloc<McjMapBase>(cls);
}
#endif

// Leaf TLS allocation fast path for the four standard non-concurrent map classes
// (HashMap, IdentityHashMap, LinkedHashMap, TreeMap): avoids atomic lock-or on the
// freshly allocated unpublished object, EH padding, and dynamic gc_needs_dtor checks.
template <const McjClassInfo* Cls>
[[gnu::always_inline]] static inline McjMapBase* mcj_alloc_map_fast() {
#if MCJ_GC_MODE == 0
    return mcj_alloc<McjMapBase>(Cls);
#else
    if constexpr (std::is_nothrow_default_constructible_v<McjMapImpl::MapMutex> &&
                  std::is_trivially_destructible_v<McjMapImpl::MapMutex>) {
        constexpr size_t kSz = sizeof(McjMapBase);
        static_assert(kSz <= kMcjGcMaxSmall, "McjMapBase exceeds max small GC class");
        constexpr uint32_t kSc = mcj_gc_size_class(kSz);
        static_assert(kMcjGcClassSizes[kSc] % alignof(McjMapBase) == 0u,
                      "size class must preserve McjMapBase alignment");
        {
            McjGcDeferGuard defer_guard;
            if (void* mem = mcj_gc_try_alloc_tls_sc(kSc)) [[likely]] {
                auto* obj = ::new (mem) McjMapBase(Cls);
                obj->gc_bits_set_init(MCJ_GC_MANAGED);
                mcj_gc_publish_small_sc(obj, kSc, false);
                return obj;
            }
        }
    }
    return mcj_alloc_map_slow(Cls);
#endif
}
McjMapBase::~McjMapBase() {
    if (impl) {
        if (impl == reinterpret_cast<McjMapImpl*>(impl_storage)) {
            impl->~McjMapImpl();
        } else {
            delete impl;
        }
        impl = nullptr;
    }
}
bool McjMapBase::gc_needs_dtor() const noexcept {
    if (!impl) return false;
    if constexpr (!std::is_trivially_destructible_v<McjMapImpl::MapMutex>) {
        return true;
    }
    return impl->tree != nullptr || impl->compute_state != nullptr;
}
McjString* McjMapBase::j_toString() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_toString) return static_cast<McjString*>(klass->hooks->j_toString(this));
    MapSyncLock lk(impl, false);
    if (impl->synchronized_ops) lk.lock();
    std::string out = "{";
    bool first = true;
    impl->for_each_kv([&](McjObj* k, McjObj* v) {
        if (!first) out += ", ";
        first = false;
        out += (k == this) ? "(this Map)" : mcj_obj_to_utf8(k);
        out += "=";
        out += (v == this) ? "(this Map)" : mcj_obj_to_utf8(v);
    });
    out += "}";
    return mcj_str_from_utf8(out);
}

bool McjMapBase::j_equals(McjObj* other) {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_equals) return klass->hooks->j_equals(this, other) != 0;
    if (this == other) return true;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_Map)) return false;
    if (map_entry_set_override(this)) return rt_AbstractMap_equals(this, other) != 0;
    ColDepthGuard dg;
    auto* om = as_map_base(other);
    if (!om || map_entry_set_override(other)) {
        McjGcKeep _ko(other);
        try {
            if (impl->synchronized_ops || impl->is_sharded()) {
                size_t est = 0;
                {
                    MapSyncLock lk(impl, false);
                    if (impl->synchronized_ops) lk.lock();
                    est = impl->size();
                }
                GcObjBuf snap;
                if (est > 0u) snap.reserve_exact(est * 2u);
                {
                    MapSyncLock lk(impl, false);
                    if (impl->synchronized_ops) lk.lock();
                    size_t n = impl->size();
                    if (n * 2u > snap.capacity()) snap.reserve_exact(n * 2u);
                    impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                        snap.push_back(k);
                        snap.push_back(v);
                    });
                }
                McjGcKeep _ksnap(snap.array());
                if (static_cast<int64_t>(snap.size() / 2u) != static_cast<int64_t>(map_dyn_size(other))) return false;
                for (size_t i = 0; i + 1 < snap.size(); i += 2) {
                    McjObj* k = snap[i];
                    McjObj* v = snap[i + 1];
                    if (!v ? (map_dyn_get(other, k) != nullptr || !map_dyn_contains_key(other, k))
                           : !java_eq(v, map_dyn_get(other, k))) {
                        return false;
                    }
                }
                return true;
            }
            if (static_cast<int64_t>(impl->size()) != static_cast<int64_t>(map_dyn_size(other))) return false;
            return !impl->any_kv([&](McjObj* k, McjObj* v) {
                McjGcKeep _kk(k), _kv(v);
                if (!v) return map_dyn_get(other, k) != nullptr || !map_dyn_contains_key(other, k);
                return !java_eq(v, map_dyn_get(other, k));
            });
        } catch (McjObj* ex) {
            if (mcj_instanceof(ex, &MCJ_CLS_java_lang_ClassCastException) ||
                mcj_instanceof(ex, &MCJ_CLS_java_lang_NullPointerException)) return false;
            throw;
        }
    }
    if (impl->synchronized_ops || impl->is_sharded() || om->impl->synchronized_ops || om->impl->is_sharded()) {
        size_t est = 0;
        {
            MapSyncLock lk(impl, false);
            if (impl->synchronized_ops) lk.lock();
            est = impl->size();
        }
        GcObjBuf snap;
        if (est > 0u) snap.reserve_exact(est * 2u);
        size_t my_sz = 0;
        {
            MapSyncLock lk(impl, false);
            if (impl->synchronized_ops) lk.lock();
            size_t n = impl->size();
            if (n * 2u > snap.capacity()) snap.reserve_exact(n * 2u);
            impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                snap.push_back(k);
                snap.push_back(v);
            });
            my_sz = snap.size() / 2u;
        }
        McjGcKeep _ksnap(snap.array());
        MapSyncLock olk(om->impl, false);
        if (om->impl->synchronized_ops) olk.lock();
        if (my_sz != om->impl->size()) return false;
        for (size_t i = 0; i + 1 < snap.size(); i += 2) {
            bool found = false;
            McjObj* ov = om->impl->get_val(snap[i], &found);
            if (!found || !java_eq(snap[i + 1], ov)) return false;
        }
        return true;
    }
    if (impl->size() != om->impl->size()) return false;
    return !impl->any_kv([&](McjObj* k, McjObj* v) {
        bool found = false;
        McjObj* ov = om->impl->get_val(k, &found);
        return !found || !java_eq(v, ov);
    });
}
int32_t McjMapBase::j_hashCode() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_hashCode) return klass->hooks->j_hashCode(this);
    ColDepthGuard dg;
    MapSyncLock lk(impl, false);
    if (impl->synchronized_ops) lk.lock();
    uint32_t h = 0;
    impl->for_each_kv([&](McjObj* k, McjObj* v) {
        uint32_t kh = k ? static_cast<uint32_t>(k->j_hashCode()) : 0u;
        uint32_t vh = v ? static_cast<uint32_t>(v->j_hashCode()) : 0u;
        h += (kh ^ vh);
    });
    return static_cast<int32_t>(h);
}
McjObj* McjMapBase::j_clone() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_clone) return klass->hooks->j_clone(this);
    const bool has_tail = (klass && klass->hooks && klass->instance_size > sizeof(McjMapBase));
    auto* c = has_tail
        ? static_cast<McjMapBase*>(mcjc_new_subobj(klass, MCJ_BASE_MAP, klass->instance_size))
        : mcj_alloc<McjMapBase>(klass);
    McjGcKeep _mcj_kc(c);
    MapSyncLock lk(impl, false);
    if (impl->synchronized_ops) lk.lock();
    if (impl->mode == MapMode::TREE) c->impl->comparator = impl->comparator;
    else c->impl->defaults = impl->defaults;
    c->impl->access_order = impl->access_order;
    if (impl->mode == MapMode::TREE) c->impl->enum_elem_type = impl->enum_elem_type;
    if (!impl->is_sharded() && impl->is_tree_small() && impl->flat_len > 0u) {
        c->impl->tree_copy_small_from(*impl);
    } else {
        if (!impl->is_sharded() && impl->is_flat() && impl->flat_len > 0u) {
            uint64_t want = (static_cast<uint64_t>(impl->flat_len) * 4u) / 3u + 1u;
            c->impl->reserve(static_cast<int32_t>(std::min<uint64_t>(want, 65536u)));
        }
        impl->for_each_kv([&](McjObj* k, McjObj* v) { c->impl->put(k, v); });
    }
    if (has_tail) {
        const size_t tail_off = (sizeof(McjMapBase) + 7u) & ~size_t(7u);
        if (klass->instance_size > tail_off) {
            std::memcpy(reinterpret_cast<uint8_t*>(c) + tail_off,
                        reinterpret_cast<const uint8_t*>(this) + tail_off,
                        klass->instance_size - tail_off);
        }
    }
    return c;
}
void McjMapBase::mcj_trace(McjGcVisitor& v) {
    if (impl) impl->trace(v);
}

static bool is_cow_set(const McjClassInfo* k) {
    for (const McjClassInfo* p = k; p; p = p->super_class) {
        if (p == &MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet) return true;
    }
    return false;
}

McjSetBase::McjSetBase(const McjClassInfo* k) : McjObj(k) {
    if (k == &MCJ_CLS_java_util_HashSet) {
        backing = mcj_alloc_map_fast<&MCJ_CLS_java_util_HashMap>();
        return;
    }
    if (k == &MCJ_CLS_java_util_LinkedHashSet) {
        backing = mcj_alloc_map_fast<&MCJ_CLS_java_util_LinkedHashMap>();
        return;
    }
    if (k == &MCJ_CLS_java_util_TreeSet) {
        backing = mcj_alloc_map_fast<&MCJ_CLS_java_util_TreeMap>();
        return;
    }
    const McjClassInfo* mcls = &MCJ_CLS_java_util_HashMap;
    bool sync = false;
    for (const McjClassInfo* p = k; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_LINKEDHASHSET) { mcls = &MCJ_CLS_java_util_LinkedHashMap; break; }
        if (p->cls_id == MCJ_CID_TREESET) { mcls = &MCJ_CLS_java_util_TreeMap; break; }
        if (p == &MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet) {
            mcls = &MCJ_CLS_java_util_LinkedHashMap;
            sync = true;
            break;
        }
    }
    backing = mcj_alloc<McjMapBase>(mcls);
    if (sync) {
        synchronized_ops = true;
        backing->impl->synchronized_ops = true;
    }
}
McjString* McjSetBase::j_toString() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_toString) return static_cast<McjString*>(klass->hooks->j_toString(this));
    MapSyncLock lk(backing->impl, false);
    if (synchronized_ops || backing->impl->synchronized_ops) lk.lock();
    std::string out = "[";
    bool first = true;
    backing->impl->for_each_kv([&](McjObj* k, McjObj*) {
        if (!first) out += ", ";
        first = false;
        out += (k == this) ? "(this Collection)" : mcj_obj_to_utf8(k);
    });
    out += "]";
    return mcj_str_from_utf8(out);
}

bool McjSetBase::j_equals(McjObj* other) {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_equals) return klass->hooks->j_equals(this, other) != 0;
    if (this == other) return true;
    ColDepthGuard dg;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_Set)) return false;
    size_t my_sz = 0;
    {
        MapSyncLock lk(backing->impl, false);
        if (synchronized_ops || backing->impl->synchronized_ops) lk.lock();
        my_sz = backing->impl->size();
    }
    if (rt_Collection_size(other) != static_cast<int32_t>(my_sz)) return false;
    McjObj* it = j_iterator();
    while (it->j_hasNext()) {
        if (!rt_Collection_contains(other, it->j_next())) return false;
    }
    return true;
}
int32_t McjSetBase::j_hashCode() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_hashCode) return klass->hooks->j_hashCode(this);
    ColDepthGuard dg;
    MapSyncLock lk(backing->impl, false);
    if (synchronized_ops || backing->impl->synchronized_ops) lk.lock();
    uint32_t h = 0;
    backing->impl->for_each_kv([&](McjObj* k, McjObj*) {
        h += k ? static_cast<uint32_t>(k->j_hashCode()) : 0u;
    });
    return static_cast<int32_t>(h);
}
McjObj* McjSetBase::j_iterator() {
    if (klass && klass->hooks && klass->hooks->j_iterator) [[unlikely]] {
        McjGcKeep _mcj_kthis(this);
        return klass->hooks->j_iterator(this);
    }
    if (this == mcj_collections_empty_set()) return make_empty_iterator();
    McjMapImpl* imp = backing->impl;
    if (!synchronized_ops && !imp->synchronized_ops && !imp->is_sharded()) {
        if (imp->is_flat()) {
            auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::FLAT_KEYS, imp->mod_count, unmodifiable);
            it->cursor = imp->flat_begin();
            return it;
        }
        if (imp->is_tree_small()) {
            auto* it = mcj_alloc_fast_iter(backing, McjFastIter::Kind::TREE_KEYS, imp->mod_count, unmodifiable);
            it->cursor = imp->flat_len > 0u ? 0u : McjMapImpl::kFlatEnd;
            return it;
        }
        McjGcKeep _mcj_kthis(this);
        auto* it = mcj_alloc_vec_iter();
        it->live_map = backing;
        if (imp->tree) {
            it->map_it = imp->tree->entries.begin();
            it->map_it_at_end = (it->map_it == nullptr);
            it->use_map_it = true;
        }
        it->is_map_keys = true;
        it->map_unmod = unmodifiable;
        it->check_map_mod = true;
        it->expected_mod = imp->mod_count;
        return it;
    }
    if (imp->mode == MapMode::IDENTITY && __atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) {
        return make_empty_iterator();
    }
    McjGcKeep _mcj_kthis(this), _mcj_kb(backing);
    size_t est = 0;
    if (imp->mode == MapMode::IDENTITY) {
        const bool cow = (klass != &MCJ_CLS_java_util_Set) && is_cow_set(klass);
        if (McjObj* fast = try_iter_identity_lockfree<false>(backing, !cow && !unmodifiable, cow, &est)) {
            return fast;
        }
    }
    if (est == 0u) {
        MapSyncLock lk(imp, false);
        if (imp->synchronized_ops) lk.lock();
        est = imp->size();
    }
    if (est == 0u) return make_empty_iterator();
    auto* it = mcj_alloc_vec_iter();
    McjGcKeep _kit(it);
    it->snapshot.reserve_exact(est);
    uint32_t mod = 0;
    {
        MapSyncLock lk(backing->impl, false);
        if (backing->impl->synchronized_ops) lk.lock();
        size_t n = backing->impl->size();
        if (n == 0u) return make_empty_iterator();
        if (n > it->snapshot.capacity()) it->snapshot.reserve_exact(n);
        backing->impl->for_each_kv_snapshot([&](McjObj* k, McjObj*) { it->snapshot.push_back(k); });
        mod = backing->impl->mod_count;
    }
    if (is_cow_set(klass)) {
        it->map_unmod = true;
    } else if (!unmodifiable) {
        it->live_map = backing;
        it->is_map_keys = true;
        it->check_map_mod = false;
        it->expected_mod = mod;
    }
    return it;
}
McjObj* McjSetBase::j_clone() {
    McjGcKeep _mcj_kthis(this);
    if (klass && klass->hooks && klass->hooks->j_clone) return klass->hooks->j_clone(this);
    auto* c = mcj_alloc<McjSetBase>(klass, static_cast<McjMapBase*>(backing->j_clone()));
    c->synchronized_ops = synchronized_ops;
    return c;
}
void McjSetBase::mcj_trace(McjGcVisitor& v) { if (backing) v.visit(backing); }

// Static singleton getters declared in mcj_rt.h
McjObj* mcj_collections_empty_list() {
    static McjListBase* const inst = []() {
        auto* p = new McjListBase(&MCJ_CLS_java_util_AbstractList);
        p->unmodifiable = true;
        mcj_gc_pin_object(p);
        return p;
    }();
    return inst;
}
McjObj* mcj_collections_empty_set() {
    static McjSetBase* const inst = []() {
        auto* p = new McjSetBase(&MCJ_CLS_java_util_AbstractSet);
        p->unmodifiable = true;
        mcj_gc_pin_object(p);
        return p;
    }();
    return inst;
}
McjObj* mcj_collections_empty_map() {
    static McjMapBase* const inst = []() {
        auto* p = new McjMapBase(&MCJ_CLS_java_util_AbstractMap);
        p->impl->unmodifiable = true;
        mcj_gc_pin_object(p);
        return p;
    }();
    return inst;
}

// Internal factories
McjObj* mcj_new_ArrayList() { return mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList); }
McjObj* mcj_new_LinkedList() { return mcj_alloc<McjListBase>(&MCJ_CLS_java_util_LinkedList); }
McjObj* mcj_new_ArrayDeque() { return mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayDeque); }
McjObj* mcj_new_Vector() {
    auto* v = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_Vector);
    v->synchronized_ops = true;
    return v;
}
McjObj* mcj_new_Stack() {
    auto* v = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_Stack);
    v->synchronized_ops = true;
    return v;
}
McjObj* mcj_new_PriorityQueue() { return mcj_alloc<McjPriorityQueueObj>(); }
McjObj* mcj_new_HashMap() { return mcj_alloc_map_fast<&MCJ_CLS_java_util_HashMap>(); }
McjObj* mcj_new_LinkedHashMap() { return mcj_alloc_map_fast<&MCJ_CLS_java_util_LinkedHashMap>(); }
McjObj* mcj_new_TreeMap() { return mcj_alloc_map_fast<&MCJ_CLS_java_util_TreeMap>(); }
McjObj* mcj_new_Hashtable() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_Hashtable); }
McjObj* mcj_new_EnumMap() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_EnumMap); }
void rt_EnumMap_init_Cls(McjObj* self, McjObj* key_type) {
    mcj_check_null(self);
    mcj_check_null(key_type);
}
McjObj* rt_Hashtable_keys(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    if (m->impl->empty()) return make_empty_enumeration();
    McjObj* ks = rt_Map_keySet(self);
    McjGcKeep _kks(ks);
    return mcj_wrap_enumeration(ks->j_iterator());
}
McjObj* rt_Hashtable_elements(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    if (m->impl->empty()) return make_empty_enumeration();
    McjObj* vs = rt_Map_values(self);
    McjGcKeep _kvs(vs);
    return mcj_wrap_enumeration(vs->j_iterator());
}
McjObj* mcj_new_Properties() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_Properties); }
McjObj* mcj_new_IdentityHashMap() { return mcj_alloc_map_fast<&MCJ_CLS_java_util_IdentityHashMap>(); }
McjObj* mcj_new_WeakHashMap() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_WeakHashMap); }
McjObj* mcj_new_ConcurrentHashMap() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_concurrent_ConcurrentHashMap); }
McjObj* mcj_new_ConcurrentLinkedQueue() {
    auto* q = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue);
    q->synchronized_ops = true;
    return q;
}
McjObj* mcj_new_CopyOnWriteArrayList() {
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_concurrent_CopyOnWriteArrayList);
    l->synchronized_ops = true;
    return l;
}
McjObj* mcj_new_CopyOnWriteArraySet() {
    return mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet);
}
McjObj* mcj_new_HashSet() {
    return mcj_alloc_set_fast(&MCJ_CLS_java_util_HashSet, mcj_alloc_map_fast<&MCJ_CLS_java_util_HashMap>());
}
McjObj* mcj_new_LinkedHashSet() {
    return mcj_alloc_set_fast(&MCJ_CLS_java_util_LinkedHashSet, mcj_alloc_map_fast<&MCJ_CLS_java_util_LinkedHashMap>());
}
McjObj* mcj_new_TreeSet() { return mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_TreeSet); }
McjObj* mcj_new_SimpleEntry() { return mcj_alloc<McjMapEntryObj>(); }

namespace mcj_rt_internal {
McjObj* create_properties_from_map(const std::unordered_map<std::string, std::string>& m) {
    auto* p = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_Properties);
    McjGcKeep _kp(p);
    auto put_kv = [&](const std::string& ks, const std::string& vs) {
        McjString* k = mcj_str_from_utf8(ks);
        McjGcKeep _kk(k);
        McjString* v = mcj_str_from_utf8(vs);
        p->impl->put(k, v);
    };
    for (const auto& kv : m) put_kv(kv.first, kv.second);
    // jdk.internal.util.StaticProperty.<clinit> throws InternalError if java.home or user.dir is null.
    if (m.find("java.home") == m.end()) put_kv("java.home", "");
    if (m.find("user.dir") == m.end()) put_kv("user.dir", ".");
    return p;
}
McjObj* create_string_map_from_env(const std::unordered_map<std::string, std::string>& m) {
    auto* hm = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_HashMap);
    for (const auto& kv : m) hm->impl->put(mcj_str_from_utf8(kv.first), mcj_str_from_utf8(kv.second));
    hm->impl->unmodifiable = true;
    return hm;
}
} // namespace mcj_rt_internal

// ===========================================================================
// 2. Iterators, Collections, Lists, Deques, Queues, Sets
// ===========================================================================
static McjObj* map_iter_stack_impl(McjMapBase* m, McjFastIter::Kind flat_k,
                                   McjFastIter::Kind tree_k, bool unmod,
                                   bool reversed, void* buf) {
    if (m == mcj_collections_empty_map() ||
        (m->klass->cls_id == MCJ_CID_HASHTABLE && m->impl->empty())) {
        return make_empty_iterator();
    }
    McjMapImpl* imp = m->impl;
    if (!imp->synchronized_ops && !imp->is_sharded()) {
        if (imp->is_flat() && (!reversed || imp->is_linked())) {
            McjFastIter* it = buf
                ? ::new (buf) McjFastIter(m, flat_k, imp->mod_count, unmod,
                                          &MCJ_CLS_java_util_Iterator, reversed)
                : mcj_alloc_fast_iter(m, flat_k, imp->mod_count, unmod,
                                      &MCJ_CLS_java_util_Iterator, reversed);
            it->cursor = reversed ? imp->flat_rbegin() : imp->flat_begin();
            return it;
        }
        if (imp->is_tree_small()) {
            McjFastIter* it = buf
                ? ::new (buf) McjFastIter(m, tree_k, imp->mod_count, unmod,
                                          &MCJ_CLS_java_util_Iterator, reversed)
                : mcj_alloc_fast_iter(m, tree_k, imp->mod_count, unmod,
                                      &MCJ_CLS_java_util_Iterator, reversed);
            uint32_t len = imp->flat_len;
            it->cursor = len > 0u ? (reversed ? len - 1u : 0u) : McjMapImpl::kFlatEnd;
            return it;
        }
    }
    return nullptr;
}
McjObj* rt_Iterable_iterator(McjObj* self) { return mcj_check_null(self)->j_iterator(); }
McjObj* rt_Iterable_iterator_stack(McjObj* self, void* buf) {
    mcj_check_null(self);
    int32_t id = self->klass->cls_id;
    if (id < MCJ_CID_USER_BASE && buf) {
        if (id == MCJ_CID_ARRAYLIST || id == MCJ_CID_LINKEDLIST || id == MCJ_CID_ARRAYDEQUE) [[likely]] {
            auto* l = static_cast<McjListBase*>(self);
            if (!l->is_subview && !l->synchronized_ops) [[likely]] {
                return ::new (buf) McjFastIter(l, McjFastIter::Kind::LIST, l->mod_count);
            }
        }
        if (id == MCJ_CID_SINGLETON_LIST) {
            return ::new (buf) McjSingletonIterObj(static_cast<McjSingletonListObj*>(self)->elem, 0);
        }
        if (is_builtin_list_cid(id)) {
            auto* l = static_cast<McjListBase*>(self);
            if (l == mcj_collections_empty_list()) return make_empty_iterator();
            if (id != MCJ_CID_COPY_ON_WRITE_ARRAYLIST && !l->synchronized_ops) {
                McjListBase* r = list_root(l);
                if (!r->synchronized_ops) {
                    return ::new (buf) McjFastIter(l, McjFastIter::Kind::LIST, r->mod_count);
                }
            }
        } else if (auto* mks = as_map_key_set(self)) {
            if (!mks->synchronized_ops) {
                if (McjObj* it = map_iter_stack_impl(mks->backing, McjFastIter::Kind::FLAT_KEYS,
                                                     McjFastIter::Kind::TREE_KEYS,
                                                     mks->unmodifiable, mks->reversed_view, buf)) {
                    return it;
                }
            }
        } else if (auto* mes = as_map_entry_set(self)) {
            if (!mes->synchronized_ops) {
                if (McjObj* it = map_iter_stack_impl(mes->backing, McjFastIter::Kind::FLAT_ENTRIES,
                                                     McjFastIter::Kind::TREE_ENTRIES,
                                                     mes->unmodifiable, false, buf)) {
                    return it;
                }
            }
        } else if (auto* mv = as_map_values(self)) {
            if (McjObj* it = map_iter_stack_impl(mv->backing, McjFastIter::Kind::FLAT_VALS,
                                                 McjFastIter::Kind::TREE_VALS, false, false, buf)) {
                return it;
            }
        } else if (is_builtin_set_cid(id) &&
                   id != MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet.cls_id) {
            auto* s = static_cast<McjSetBase*>(self);
            if (s == mcj_collections_empty_set()) return make_empty_iterator();
            if (!s->synchronized_ops && s->backing) {
                if (McjObj* it = map_iter_stack_impl(s->backing, McjFastIter::Kind::FLAT_KEYS,
                                                     McjFastIter::Kind::TREE_KEYS,
                                                     s->unmodifiable, false, buf)) {
                    return it;
                }
            }
        }
    }
    return self->j_iterator();
}
void rt_Iterable_forEach(McjObj* self, McjObj* consumer) {
    mcj_check_null(self);
    mcj_check_null(consumer);
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) consumer->j_accept(it->j_next());
}
int32_t rt_Iterator_hasNext(McjObj* self) {
    mcj_check_null(self);
    if (auto* fi = as_fast_iter(self)) [[likely]] return fi->McjFastIter::j_hasNext() ? 1 : 0;
    if (auto* si = as_singleton_iter(self)) return si->cursor == 0 ? 1 : 0;
    return self->j_hasNext() ? 1 : 0;
}
McjObj* rt_Iterator_next(McjObj* self) {
    mcj_check_null(self);
    if (auto* fi = as_fast_iter(self)) [[likely]] return fi->McjFastIter::j_next();
    if (auto* si = as_singleton_iter(self)) return si->McjSingletonIterObj::j_next();
    return self->j_next();
}
void rt_Iterator_remove(McjObj* self) {
    mcj_check_null(self);
    if (as_singleton_iter(self)) mcj_throw_uoe();
    if (auto* fi = as_fast_iter(self)) {
        if (fi->last_ret < 0) mcj_throw_ise();
        if (fi->kind == McjFastIter::Kind::LIST) {
            auto* l = static_cast<McjListBase*>(fi->container);
            if (l->unmodifiable) mcj_throw_uoe();
            McjListBase* r = list_root(l);
            if (r->mod_count != fi->expected_mod) mcj_throw_cme();
            int32_t off = list_off(l);
            { McjGcDeferGuard _gd; r->items.erase_at(static_cast<size_t>(off + fi->last_ret)); }
            list_bump_mod(l, -1);
            fi->expected_mod = r->mod_count;
            fi->cursor = static_cast<uint32_t>(fi->last_ret);
            fi->last_ret = -1;
            return;
        }
        auto* m = static_cast<McjMapBase*>(fi->container);
        if (fi->unmod || m->impl->unmodifiable) mcj_throw_uoe();
        if (m->impl->mod_count != fi->expected_mod) mcj_throw_cme();
        if (fi->kind == McjFastIter::Kind::TREE_KEYS || fi->kind == McjFastIter::Kind::TREE_VALS ||
            fi->kind == McjFastIter::Kind::TREE_ENTRIES) {
            if (m->impl->tree || !m->impl->tree_remove_at(static_cast<uint32_t>(fi->last_ret))) mcj_throw_cme();
            if (!fi->reversed && fi->cursor != McjMapImpl::kFlatEnd) --fi->cursor;
        } else {
            m->impl->flat_remove_slot(static_cast<uint32_t>(fi->last_ret));
        }
        fi->expected_mod = m->impl->mod_count;
        fi->last_ret = -1;
        return;
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "remove", "()V")) {
            fn(self, nullptr, 0);
            return;
        }
        mcj_throw_uoe();
    }
    if (it->map_unmod && !it->live_map) mcj_throw_uoe();
    if (it->last_ret < 0) mcj_throw_ise();
    if (it->dyn_list) {
        auto rem_fn = find_user_method_rec(it->dyn_list->klass, "remove", "(I)Ljava/lang/Object;");
        if (!rem_fn) mcj_throw_uoe();
        McjSlot a{}; a.i = it->last_ret;
        rem_fn(it->dyn_list, &a, 1);
        if (static_cast<size_t>(it->last_ret) < it->cursor) --it->cursor;
        it->last_ret = -1;
        return;
    }
    if (it->live_list) {
        if (it->live_list->unmodifiable) mcj_throw_uoe();
        McjListBase* r = list_root(it->live_list);
        if (r->mod_count != it->expected_mod) mcj_throw_cme();
        int32_t off = list_off(it->live_list);
        { McjGcDeferGuard _gd; r->items.erase_at(static_cast<size_t>(off + it->last_ret)); }
        list_bump_mod(it->live_list, -1);
        it->expected_mod = r->mod_count;
        it->cursor = static_cast<size_t>(it->last_ret);
        it->last_ret = -1;
        return;
    }
    if (it->live_pq) {
        if (it->live_pq->mod_count != it->expected_mod) mcj_throw_cme();
        McjObj* target = it->snapshot[static_cast<size_t>(it->last_ret)];
        McjGcKeep _kpq(it->live_pq), _kt(target);
        auto& h = it->live_pq->heap;
        for (size_t i = 0; i < h.size(); ++i) {
            if (h[i] == target || java_eq(h[i], target)) {
                { McjGcDeferGuard _gd; h.erase(h.begin() + static_cast<ptrdiff_t>(i)); }
                std::make_heap(h.begin(), h.end(),
                               [cmp = it->live_pq->comparator](McjObj* a, McjObj* b) { return cmp_objs(a, b, cmp) > 0; });
                ++it->live_pq->mod_count;
                break;
            }
        }
        it->expected_mod = it->live_pq->mod_count;
        it->last_ret = -1;
        return;
    }
    if (it->live_map && (it->is_map_keys || it->is_map_entries || it->is_map_values)) {
        McjGcKeep _mcj_km(it->live_map);
        auto& impl = it->live_map->impl;
        MapSyncLock lk(impl, false);
        if (impl->synchronized_ops) lk.lock();
        if (it->map_unmod || impl->unmodifiable) mcj_throw_uoe();
        if (it->check_map_mod && impl->mod_count != it->expected_mod) mcj_throw_cme();
        if (it->use_map_it && it->has_last_map_it && impl->mod_count == it->expected_mod) {
            if (!impl->tree) mcj_throw_cme();
            impl->remove_tree_iter(it->last_map_it, &it->map_it);
        } else {
            McjObj* k = nullptr;
            if (it->use_map_it) {
                k = it->last_map_key;
            } else if (it->is_map_values) {
                k = it->value_keys[static_cast<size_t>(it->last_ret)];
            } else {
                McjObj* item = it->snapshot[static_cast<size_t>(it->last_ret)];
                k = it->is_map_entries ? static_cast<McjMapEntryObj*>(item)->key : item;
            }
            bool existed = false;
            impl->remove_key(k, &existed);
            if (!existed && impl->mode == MapMode::TREE) {
                if (impl->tree) {
                    for (auto* tit = impl->tree->entries.begin(); tit; tit = RbTreeMap::successor(tit)) {
                        if (tit->key == k) {
                            impl->remove_tree_iter(tit);
                            break;
                        }
                    }
                } else if (impl->flat_slots) {
                    const auto* ts = impl->tree_slots();
                    for (uint32_t i = 0; i < impl->flat_len; ++i) {
                        if (ts[i].key == k) {
                            impl->tree_remove_at(i);
                            break;
                        }
                    }
                }
            }
        }
        it->expected_mod = impl->mod_count;
        it->has_last_map_it = false;
        it->last_map_it = {};
        it->last_map_key = nullptr;
        it->last_ret = -1;
        return;
    }
    mcj_throw_uoe();
}
int32_t rt_ListIterator_hasPrevious(McjObj* self) {
    mcj_check_null(self);
    if (auto* si = as_singleton_iter(self)) return si->cursor > 0 ? 1 : 0;
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.hasPrevious");
        return fi->cursor > 0u ? 1 : 0;
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "hasPrevious", "()Z")) return fn(self, nullptr, 0).i != 0 ? 1 : 0;
        mcj_throw_uoe("ListIterator.hasPrevious");
    }
    return it->cursor > 0 ? 1 : 0;
}
McjObj* rt_ListIterator_previous(McjObj* self) {
    mcj_check_null(self);
    if (auto* si = as_singleton_iter(self)) {
        if (si->cursor == 0) mcj_throw_nsee();
        si->cursor = 0;
        return si->elem;
    }
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.previous");
        auto* l = static_cast<McjListBase*>(fi->container);
        McjListBase* r = list_root(l);
        if (r->mod_count != fi->expected_mod) mcj_throw_cme();
        if (fi->cursor == 0u) mcj_throw_nsee();
        --fi->cursor;
        fi->last_ret = static_cast<int32_t>(fi->cursor);
        return r->items[static_cast<size_t>(list_off(l)) + fi->cursor];
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "previous", "()Ljava/lang/Object;")) return fn(self, nullptr, 0).r;
        mcj_throw_uoe("ListIterator.previous");
    }
    if (it->cursor == 0) mcj_throw_nsee();
    --it->cursor;
    it->last_ret = static_cast<int32_t>(it->cursor);
    if (it->dyn_list) {
        McjSlot a{}; a.i = static_cast<int32_t>(it->cursor);
        return it->dyn_get(it->dyn_list, &a, 1).r;
    }
    if (it->live_list) {
        return list_root(it->live_list)->items[static_cast<size_t>(list_off(it->live_list)) + it->cursor];
    }
    return it->snapshot[it->cursor];
}
int32_t rt_ListIterator_nextIndex(McjObj* self) {
    mcj_check_null(self);
    if (auto* si = as_singleton_iter(self)) return si->cursor;
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.nextIndex");
        return static_cast<int32_t>(fi->cursor);
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "nextIndex", "()I")) return fn(self, nullptr, 0).i;
        mcj_throw_uoe("ListIterator.nextIndex");
    }
    return static_cast<int32_t>(it->cursor);
}
int32_t rt_ListIterator_previousIndex(McjObj* self) {
    mcj_check_null(self);
    if (auto* si = as_singleton_iter(self)) return si->cursor - 1;
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.previousIndex");
        return static_cast<int32_t>(fi->cursor) - 1;
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "previousIndex", "()I")) return fn(self, nullptr, 0).i;
        mcj_throw_uoe("ListIterator.previousIndex");
    }
    return static_cast<int32_t>(it->cursor) - 1;
}
void rt_ListIterator_set(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    if (as_singleton_iter(self)) mcj_throw_uoe();
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.set");
        auto* l = static_cast<McjListBase*>(fi->container);
        if (l->unmodifiable) mcj_throw_uoe();
        if (fi->last_ret < 0) mcj_throw_ise();
        list_root(l)->items[static_cast<size_t>(list_off(l) + fi->last_ret)] = e;
        return;
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "set", "(Ljava/lang/Object;)V")) {
            McjSlot a[1]; a[0].r = e; fn(self, a, 1); return;
        }
        mcj_throw_uoe("ListIterator.set");
    }
    if (it->dyn_list) {
        if (it->map_unmod && !it->live_map) mcj_throw_uoe();
    if (it->last_ret < 0) mcj_throw_ise();
        auto set_fn = find_user_method_rec(it->dyn_list->klass, "set", "(ILjava/lang/Object;)Ljava/lang/Object;");
        if (!set_fn) mcj_throw_uoe();
        McjSlot a[2]{}; a[0].i = it->last_ret; a[1].r = e;
        set_fn(it->dyn_list, a, 2);
        return;
    }
    if (!it->live_list || it->live_list->unmodifiable) mcj_throw_uoe();
    if (it->map_unmod && !it->live_map) mcj_throw_uoe();
    if (it->last_ret < 0) mcj_throw_ise();
    list_root(it->live_list)->items[static_cast<size_t>(list_off(it->live_list) + it->last_ret)] = e;
}
void rt_ListIterator_add(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    if (as_singleton_iter(self)) mcj_throw_uoe();
    if (auto* fi = as_fast_iter(self)) {
        if (fi->kind != McjFastIter::Kind::LIST) mcj_throw_uoe("ListIterator.add");
        auto* l = static_cast<McjListBase*>(fi->container);
        if (l->unmodifiable) mcj_throw_uoe();
        if (l->klass && l->klass->cls_id >= MCJ_CID_USER_BASE) {
            if (auto add_fn = find_user_method_rec(l->klass, "add", "(ILjava/lang/Object;)V")) {
                McjSlot args[2]{};
                args[0].i = static_cast<int32_t>(fi->cursor);
                args[1].r = e;
                add_fn(l, args, 2);
                ++fi->cursor;
                fi->expected_mod = list_root(l)->mod_count;
                fi->last_ret = -1;
                return;
            }
        }
        McjGcKeep _kfi(fi), _kl(l);
        McjListBase* r = list_root(l);
        r->items.insert_at(static_cast<size_t>(list_off(l)) + fi->cursor, e);
        ++fi->cursor;
        list_bump_mod(l, 1);
        fi->expected_mod = r->mod_count;
        fi->last_ret = -1;
        return;
    }
    auto* it = as_vec_iter(self);
    if (!it) {
        if (auto fn = find_user_method_rec(self->klass, "add", "(Ljava/lang/Object;)V")) {
            McjSlot a[1]; a[0].r = e; fn(self, a, 1); return;
        }
        mcj_throw_uoe("ListIterator.add");
    }
    if (it->dyn_list) {
        auto add_fn = find_user_method_rec(it->dyn_list->klass, "add", "(ILjava/lang/Object;)V");
        if (!add_fn) mcj_throw_uoe();
        McjSlot a[2]{}; a[0].i = static_cast<int32_t>(it->cursor); a[1].r = e;
        add_fn(it->dyn_list, a, 2);
        ++it->cursor;
        it->last_ret = -1;
        return;
    }
    if (!it->live_list || it->live_list->unmodifiable) mcj_throw_uoe();
    McjListBase* l = it->live_list;
    if (l->klass && l->klass->cls_id >= MCJ_CID_USER_BASE) {
        McjTrampolineFn add_fn = nullptr;
        for (const McjClassInfo* c = l->klass; c && c->cls_id >= MCJ_CID_USER_BASE; c = c->super_class) {
            for (uint32_t i = 0; i < c->method_count; ++i) {
                const auto& m = c->methods[i];
                if (m.invoke && std::strcmp(m.name, "add") == 0 && std::strcmp(m.desc, "(ILjava/lang/Object;)V") == 0) {
                    add_fn = m.invoke;
                    break;
                }
            }
            if (add_fn) break;
        }
        if (add_fn) {
            McjSlot args[2]{};
            args[0].i = static_cast<int32_t>(it->cursor);
            args[1].r = e;
            // Invoke BEFORE advancing cursor so throwing add() does not corrupt iterator state (JDK-6533203).
            add_fn(l, args, 2);
            ++it->cursor;
            it->expected_mod = list_root(l)->mod_count;
            it->last_ret = -1;
            return;
        }
    }
    McjGcKeep _kit(it), _kl(l);
    McjListBase* r = list_root(l);
    r->items.insert_at(static_cast<size_t>(list_off(l)) + it->cursor, e);
    ++it->cursor;
    list_bump_mod(l, 1);
    it->expected_mod = r->mod_count;
    it->last_ret = -1;
}

static auto pq_cmp_fn(McjPriorityQueueObj* pq) {
    return [cmp = pq->comparator](McjObj* a, McjObj* b) {
        // std::push_heap creates a max-heap; Java PriorityQueue is a min-heap
        return cmp_objs(a, b, cmp) > 0;
    };
}

void rt_List_init(McjObj* self) { mcj_check_null(self); }
void rt_List_init_I(McjObj* self, int32_t cap) {
    mcj_check_null(self);
    if (is_pq(self)) {
        if (cap < 1) mcj_throw_iae("initialCapacity < 1");
        { McjGcDeferGuard _gd; static_cast<McjPriorityQueueObj*>(self)->heap.reserve(static_cast<size_t>(cap)); }
        return;
    }
    if (cap < 0) mcj_throw_iae("Illegal Capacity");
    // Defer small initial capacities on ArrayList/ArrayDeque/LinkedList (which do not expose
    // capacity()) so instances that stay within McjListVec::kInlineCap avoid eager backing alloc.
    const int32_t cid = self->klass->cls_id;
    if (cap > 16 || (cid != MCJ_CID_ARRAYLIST && cid != MCJ_CID_ARRAYDEQUE && cid != MCJ_CID_LINKEDLIST)) {
        static_cast<McjListBase*>(self)->items.reserve(static_cast<size_t>(cap));
    }
}
void rt_List_init_Col(McjObj* self, McjObj* col) {
    mcj_check_null(self);
    mcj_check_null(col);
    rt_Collection_addAll(self, col);
}
void rt_PriorityQueue_init_Cmp(McjObj* self, McjObj* cmp) {
    static_cast<McjPriorityQueueObj*>(mcj_check_null(self))->comparator = cmp;
}
void rt_PriorityQueue_init_ICmp(McjObj* self, int32_t cap, McjObj* cmp) {
    if (cap < 1) mcj_throw_iae("initialCapacity < 1");
    auto* pq = static_cast<McjPriorityQueueObj*>(mcj_check_null(self));
    { McjGcDeferGuard _gd; pq->heap.reserve(static_cast<size_t>(cap)); }
    pq->comparator = cmp;
}

[[gnu::noinline]] static int32_t rt_Collection_size_slow(McjObj* self) {
    int32_t scid = self->klass->cls_id;
    if (scid == MCJ_CID_SINGLETON_LIST) return 1;
    if (is_builtin_list_cid(scid)) {
        auto* l = static_cast<McjListBase*>(self);
        ListLockGuard lg(l);
        return list_len(l);
    }
    if (is_builtin_set_cid(scid)) {
        auto* s = static_cast<McjSetBase*>(self);
        if (!s->synchronized_ops && !s->backing->impl->synchronized_ops) {
            return static_cast<int32_t>(s->backing->impl->size());
        }
        MapSyncLock lk(s->backing->impl);
        return static_cast<int32_t>(s->backing->impl->size());
    }
    if (auto* lq = as_lifo_queue(self)) return rt_Collection_size(lq->deque);
    if (auto* mv = as_map_values(self)) {
        MapSyncLock lk(mv->backing->impl, false);
        if (mv->backing->impl->synchronized_ops) lk.lock();
        return static_cast<int32_t>(mv->backing->impl->size());
    }
    if (scid >= MCJ_CID_USER_BASE) {
        const McjClassInfo* k = self->klass;
        auto& ce = tl_col_size_cache[site_method_cache_idx(k)];
        McjTrampolineFn fn = (ce.ci == k) ? ce.fn : (ce.fn = find_user_method_rec(k, "size", "()I"), ce.ci = k, ce.fn);
        if (fn) return fn(self, nullptr, 0).i;
    }
    if (is_list_like(self)) {
        auto* l = static_cast<McjListBase*>(self);
        ListLockGuard lg(l);
        return list_len(l);
    }
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        MapSyncLock lk(s->backing->impl, false);
        if (s->synchronized_ops || s->backing->impl->synchronized_ops) lk.lock();
        return static_cast<int32_t>(s->backing->impl->size());
    }
    if (is_pq(self)) return static_cast<int32_t>(static_cast<McjPriorityQueueObj*>(self)->heap.size());
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_size(self);
    int32_t cnt = 0;
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) { (void)it->j_next(); ++cnt; }
    return cnt;
}
int32_t rt_Collection_size(McjObj* self) {
    if (!self) [[unlikely]] mcj_throw_npe();
    const McjClassInfo* k = self->klass;
    int32_t scid = k->cls_id;
    if (is_builtin_list_cid(scid)) [[likely]] {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops) [[likely]] return static_cast<int32_t>(l->items.size());
        return rt_Collection_size_slow(self);
    }
    if (scid == MCJ_CID_SINGLETON_LIST) return 1;
    if (scid >= MCJ_CID_USER_BASE) {
        const auto& ce = tl_col_size_cache[site_method_cache_idx(k)];
        if (ce.ci == k && ce.fn) [[likely]] return ce.fn(self, nullptr, 0).i;
        return rt_Collection_size_slow(self);
    }
    if (scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET) {
        auto* s = static_cast<McjSetBase*>(self);
        const McjMapImpl* imp = s->backing->impl;
        if (!s->synchronized_ops && !imp->synchronized_ops && !imp->is_concurrent && imp->is_flat()) [[likely]] {
            return static_cast<int32_t>(imp->flat_len);
        }
    }
    return rt_Collection_size_slow(self);
}
int32_t rt_Collection_isEmpty(McjObj* self) {
    mcj_check_null(self);
    if (self->klass && self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(self->klass, "isEmpty", "()Z")) return fn(self, nullptr, 0).i != 0 ? 1 : 0;
    }
    return rt_Collection_size(self) == 0 ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Collection_contains_identity_retry(McjMapBase* backing, McjMapImpl* imp, McjObj* o) {
    McjGcKeep _kb(backing), _ko(o);
    if (auto r = imp->try_get_identity_lockfree(o); r.ok) [[likely]] return r.found ? 1 : 0;
    MapSyncLock lk(imp);
    return imp->contains_key(o) ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Collection_contains_identity(McjMapBase* backing, McjMapImpl* imp, McjObj* o) {
    McjGcKeep _kb(backing);
    McjObj* v = nullptr;
    const uint8_t st = imp->try_identity_lookup_once(o, v);
    if (st <= 1u) [[likely]] return static_cast<int32_t>(st);
    return rt_Collection_contains_identity_retry(backing, imp, o);
}
[[gnu::noinline]] static int32_t rt_Collection_contains_set_unsync(McjMapBase* backing, McjMapImpl* imp, McjObj* o) {
    McjGcKeep _kb(backing);
    return imp->contains_key(o) ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Collection_contains_chm(McjMapBase* backing, const McjMapImpl* imp, McjObj* o) {
    McjGcKeep _kb(backing);
    return imp->sharded_get_val(o) != nullptr ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Collection_contains_slow(McjObj* self, McjObj* o) {
    McjGcKeep _mcj_kself(self);
    int32_t scid = self->klass->cls_id;
    if (scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET || scid == MCJ_CID_ENUM_SET ||
        scid == MCJ_CID_CHM_KEY_SET_VIEW) {
        auto* s = static_cast<McjSetBase*>(self);
        McjGcKeep _mcj_kb(s->backing);
        McjMapImpl* imp = s->backing->impl;
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            return imp->contains_key(o) ? 1 : 0;
        }
        MapSyncLock lk(imp);
        return imp->contains_key(o) ? 1 : 0;
    }
    if (scid == MCJ_CID_ARRAYLIST) {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops) {
            for (McjObj* item : l->items) if (java_eq(item, o)) return 1;
            return 0;
        }
    }
    if (scid == MCJ_CID_SINGLETON_LIST) {
        return java_eq(static_cast<McjSingletonListObj*>(self)->elem, o) ? 1 : 0;
    }
    if (auto* lq = as_lifo_queue(self)) return rt_Collection_contains(lq->deque, o);
    if (auto* mv = as_map_values(self)) return rt_Map_containsValue(mv->backing, o);
    if (auto* mes = as_map_entry_set(self)) {
        if (!o || !mcj_instanceof(o, &MCJ_CLS_java_util_Map_Entry)) return 0;
        McjObj* ek = nullptr;
        McjObj* ev = nullptr;
        if (auto* e = as_map_entry(o)) {
            ek = e->key;
            ev = e->value;
        } else {
            ek = rt_MapEntry_getKey(o);
            ev = rt_MapEntry_getValue(o);
        }
        MapSyncLock lk(mes->backing->impl, false);
        if (mes->backing->impl->synchronized_ops) lk.lock();
        bool found = false;
        McjObj* mv_val = mes->backing->impl->get_val(ek, &found);
        return (found && java_eq(mv_val, ev)) ? 1 : 0;
    }
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        McjMapImpl* imp = s->backing->impl;
        if (imp->mode == MapMode::IDENTITY) {
            McjGcKeep _kb(s->backing);
            McjObj* v = nullptr;
            const uint8_t st = imp->try_identity_lookup_once(o, v);
            if (st <= 1u) [[likely]] return static_cast<int32_t>(st);
            McjGcKeep _ko(o);
            if (auto r = imp->try_get_identity_lockfree(o); r.ok) [[likely]] return r.found ? 1 : 0;
        }
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            return imp->contains_key(o) ? 1 : 0;
        }
        MapSyncLock lk(imp);
        return imp->contains_key(o) ? 1 : 0;
    }
    if (auto* l = as_concrete_list(self)) {
        if (self->klass && self->klass->cls_id >= MCJ_CID_USER_BASE) {
            if (auto fn = find_user_method_rec(self->klass, "contains", "(Ljava/lang/Object;)Z")) {
                McjSlot a[1]; a[0].r = o; return fn(self, a, 1).i != 0 ? 1 : 0;
            }
        }
        ListLockGuard lg(l);
        int32_t n = list_len(l);
        int32_t off = list_off(l);
        McjListBase* r = list_root(l);
        for (int32_t i = 0; i < n; ++i) if (java_eq(r->items[static_cast<size_t>(off + i)], o)) return 1;
        return 0;
    }
    if (is_pq(self)) {
        if (!o) return 0;
        for (McjObj* e : static_cast<McjPriorityQueueObj*>(self)->heap) if (java_eq(e, o)) return 1;
        return 0;
    }
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_contains(self, o) ? 1 : 0;
    if (self->klass && self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(self->klass, "contains", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = o; return fn(self, a, 1).i != 0 ? 1 : 0;
        }
    }
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) if (java_eq(it->j_next(), o)) return 1;
    return 0;
}
int32_t rt_Collection_contains(McjObj* self, McjObj* o) {
    if (!self) [[unlikely]] mcj_throw_npe();
    const int32_t scid = self->klass->cls_id;
    if (scid == MCJ_CID_SET) {
        const void* vp = obj_vptr(self);
        if (vp == kVptrSetBase) [[likely]] {
            auto* s = static_cast<McjSetBase*>(self);
            McjMapBase* backing = s->backing;
            McjMapImpl* imp = backing->impl;
            if (imp->mode == MapMode::IDENTITY) [[likely]] {
                if (__atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) return 0;
                return rt_Collection_contains_identity(backing, imp, o);
            }
            if (!s->synchronized_ops && !imp->synchronized_ops) {
                if (imp->is_flat() && !imp->is_concurrent) {
                    if (imp->flat_len == 0u) return 0;
                    return rt_Collection_contains_set_unsync(backing, imp, o);
                }
                if (imp->is_sharded()) {
                    if (!o) [[unlikely]] mcj_throw_npe();
                    if (!imp->load_shards()) return 0;
                    return rt_Collection_contains_chm(backing, imp, o);
                }
            }
        } else if (vp == kVptrMapKeySet) {
            return rt_Map_containsKey(static_cast<McjMapKeySetObj*>(self)->backing, o);
        }
    } else if (scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET || scid == MCJ_CID_ENUM_SET) {
        auto* s = static_cast<McjSetBase*>(self);
        McjMapImpl* imp = s->backing->impl;
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            if (imp->is_flat() && !imp->is_concurrent && imp->flat_len == 0u) return 0;
            return rt_Collection_contains_set_unsync(s->backing, imp, o);
        }
    } else if (scid == MCJ_CID_CHM_KEY_SET_VIEW) {
        auto* s = static_cast<McjSetBase*>(self);
        McjMapImpl* imp = s->backing->impl;
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            if (!o) [[unlikely]] mcj_throw_npe();
            if (!imp->load_shards()) return 0;
            return rt_Collection_contains_chm(s->backing, imp, o);
        }
    } else if (scid == MCJ_CID_ARRAYLIST) {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops && l->items.empty()) return 0;
    } else if (scid == MCJ_CID_SINGLETON_LIST) {
        McjObj* e = static_cast<McjSingletonListObj*>(self)->elem;
        if (e == o) return 1;
        if (!e || !o) return 0;
    }
    return rt_Collection_contains_slow(self, o);
}
int32_t rt_Collection_containsAll(McjObj* self, McjObj* col) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(col);
    if (col->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        return rt_Collection_contains(self, static_cast<McjSingletonListObj*>(col)->elem);
    }
    if (auto* l = as_concrete_list(col)) {
        ListLockGuard lg(l);
        int32_t off = list_off(l);
        int32_t n = list_len(l);
        McjListBase* r = list_root(l);
        for (int32_t i = 0; i < n; ++i) {
            if (!rt_Collection_contains(self, r->items[static_cast<size_t>(off + i)])) return 0;
        }
        return 1;
    }
    if (auto* s = as_set_base(col)) {
        if (!as_map_entry_set(col) && s->backing && s->backing->impl &&
            !s->synchronized_ops && !s->backing->impl->synchronized_ops && !s->backing->impl->is_sharded()) {
            return s->backing->impl->any_kv([&](McjObj* k, McjObj*) {
                return !rt_Collection_contains(self, k);
            }) ? 0 : 1;
        }
    }
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) {
        if (!rt_Collection_contains(self, it->j_next())) return 0;
    }
    return 1;
}
[[gnu::noinline]] static int32_t rt_Collection_add_set_sync_other(McjMapImpl* imp, McjObj* e) {
    MapSyncLock lk(imp);
    return (imp->put(e, cached_bool_true()) != nullptr) ? 0 : 1;
}
[[gnu::noinline]] static int32_t rt_Collection_add_set_sync(McjMapBase* backing, McjMapImpl* imp, McjObj* e) {
    McjGcKeep _kb(backing), _ke(e);
    if (imp->mode == MapMode::IDENTITY && !imp->unmodifiable) [[likely]] {
        return imp->add_identity_set_locked(e);
    }
    return rt_Collection_add_set_sync_other(imp, e);
}
[[gnu::noinline]] static int32_t rt_Collection_add_set_unsync(McjSetBase* s, McjMapImpl* imp, McjObj* e) {
    McjGcKeep _ks(s), _kb(s->backing), _ke(e);
    McjObj* const t = cached_bool_true();
    if (!imp->unmodifiable) [[likely]] {
        if (imp->mode == MapMode::HASH) {
            if (!imp->is_concurrent) [[likely]] {
                if (!imp->allow_null_key && !e) [[unlikely]] mcj_throw_npe();
                return (imp->put_flat_impl<false>(e, t, nullptr, false) != nullptr) ? 0 : 1;
            }
            if (!e) [[unlikely]] mcj_throw_npe();
            if (s->klass->cls_id == MCJ_CID_CHM_KEY_SET_VIEW) [[likely]] {
                return (imp->sharded_put_if_absent(e, t) != nullptr) ? 0 : 1;
            }
            if (imp->sharded_get_val(e) == t) return 0;
            return (imp->sharded_put(e, t, false) != nullptr) ? 0 : 1;
        }
        if (imp->mode == MapMode::LINKED) {
            if (!imp->allow_null_key && !e) [[unlikely]] mcj_throw_npe();
            return (imp->put_flat_impl<true>(e, t, nullptr, false) != nullptr) ? 0 : 1;
        }
    }
    return (imp->put(e, t) != nullptr) ? 0 : 1;
}
[[gnu::noinline]] static int32_t rt_Collection_add_set(McjSetBase* s, McjObj* e) {
    if (s->unmodifiable) [[unlikely]] mcj_throw_uoe();
    McjMapImpl* imp = s->backing->impl;
    if (s->synchronized_ops || imp->synchronized_ops) {
        return rt_Collection_add_set_sync(s->backing, imp, e);
    }
    return rt_Collection_add_set_unsync(s, imp, e);
}
[[gnu::noinline]] static int32_t rt_Collection_add_slow(McjObj* self, McjObj* e) {
    int32_t scid = self->klass->cls_id;
    if (scid == MCJ_CID_ARRAYLIST || scid == MCJ_CID_ARRAYDEQUE || scid == MCJ_CID_LINKEDLIST) {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops) [[likely]] {
            if (l->unmodifiable) [[unlikely]] mcj_throw_uoe();
            if (scid == MCJ_CID_ARRAYDEQUE && !e) [[unlikely]] mcj_throw_npe();
            l->items.push_back(e);
            ++l->mod_count;
            return 1;
        }
    }
    if (auto* lq = as_lifo_queue(self)) {
        rt_Deque_addFirst(lq->deque, e);
        return 1;
    }
    if (as_map_values(self) || as_map_key_set(self) || as_map_entry_set(self)) {
        mcj_throw_uoe();
    }
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        McjObj* volatile _ks = s;
        McjObj* volatile _kb = s->backing;
        if (s->unmodifiable) mcj_throw_uoe();
        McjMapImpl* imp = s->backing->impl;
        if (imp->is_sharded() && !imp->unmodifiable && !s->synchronized_ops && !imp->synchronized_ops && e != nullptr) {
            McjGcKeep _ke(e);
            bool f = false;
            McjObj* old = imp->sharded_get_val(e, &f);
            if (f && (scid == MCJ_CID_CHM_KEY_SET_VIEW || old == mcj_bool_true())) {
                (void)_ks; (void)_kb;
                return 0;
            }
        }
        if (imp->mode == MapMode::IDENTITY && !imp->unmodifiable &&
            (s->synchronized_ops || imp->synchronized_ops)) {
            McjGcKeep _ke(e);
            if (auto r = imp->try_get_identity_lockfree(e); r.ok && r.found && r.val != nullptr) {
                (void)_ks; (void)_kb;
                return 0;
            }
        }
        int32_t res;
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            res = (imp->put(e, mcj_bool_true()) != nullptr) ? 0 : 1;
        } else {
            MapSyncLock lk(imp);
            res = (imp->put(e, mcj_bool_true()) != nullptr) ? 0 : 1;
        }
        (void)_ks; (void)_kb;
        return res;
    }
    if (is_pq(self)) {
        mcj_check_null(e);
        auto* pq = static_cast<McjPriorityQueueObj*>(self);
        { McjGcDeferGuard _gd; pq->heap.push_back(e); }
        std::push_heap(pq->heap.begin(), pq->heap.end(), pq_cmp_fn(pq));
        ++pq->mod_count;
        return 1;
    }
    if (mcj_rt_internal::is_lbq(self)) {
        if (!mcj_rt_internal::lbq_offer(self, e)) mcj_throw_ise("Queue full");
        return 1;
    }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "add", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = e; return fn(self, a, 1).i != 0 ? 1 : 0;
        }
        if (is_abstract_list_user(self)) {
            int32_t sz = rt_Collection_size(self);
            rt_List_add_I(self, sz, e);
            return 1;
        }
        throw_list_uoe("Collection.add not implemented", self);
    }
    if (l->unmodifiable) mcj_throw_uoe();
    if (l->klass->cls_id == MCJ_CID_ARRAYDEQUE && !e) mcj_throw_npe();
    ListLockGuard lg(l);
    if (!l->is_subview) [[likely]] {
        l->items.push_back(e);
        ++l->mod_count;
        return 1;
    }
    McjGcKeep _kl(l);
    int32_t n = list_len(l);
    McjListBase* r = list_root(l);
    int32_t off = list_off(l);
    r->items.insert_at(static_cast<size_t>(off + n), e);
    list_bump_mod(l, 1);
    return 1;
}
int32_t rt_Collection_add(McjObj* self, McjObj* e) {
    if (!self) [[unlikely]] mcj_throw_npe();
    int32_t scid = self->klass->cls_id;
    if (scid == MCJ_CID_ARRAYLIST || scid == MCJ_CID_ARRAYDEQUE || scid == MCJ_CID_LINKEDLIST) [[likely]] {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops && !l->unmodifiable &&
            (scid != MCJ_CID_ARRAYDEQUE || e != nullptr)) [[likely]] {
            uint32_t len = l->items.len_;
            McjObj** buf = l->items.buf_;
            if (!buf) {
                if (len < McjListVec::kInlineCap) [[likely]] {
                    l->items.inline_[len] = e;
                    l->items.len_ = len + 1u;
                    ++l->mod_count;
                    return 1;
                }
            } else if (len < l->items.cap_) [[likely]] {
                buf[(l->items.head_ + len) & (l->items.cap_ - 1u)] = e;
                l->items.len_ = len + 1u;
                ++l->mod_count;
                return 1;
            }
        }
        return rt_Collection_add_slow(self, e);
    }
    if (scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET || scid == MCJ_CID_ENUM_SET) {
        return rt_Collection_add_set(static_cast<McjSetBase*>(self), e);
    }
    if ((scid == MCJ_CID_CHM_KEY_SET_VIEW || scid == MCJ_CID_SET) && obj_vptr(self) == kVptrSetBase) {
        return rt_Collection_add_set(static_cast<McjSetBase*>(self), e);
    }
    return rt_Collection_add_slow(self, e);
}
int32_t rt_Collection_addAll(McjObj* self, McjObj* col) {
    mcj_check_null(self);
    mcj_check_null(col);
    int32_t scid = self->klass->cls_id;
    int32_t ccid = col->klass->cls_id;
    if (scid == MCJ_CID_SINGLETON_LIST) {
        if (rt_Collection_size(col) == 0) return 0;
        mcj_throw_uoe();
    }
    if (ccid == MCJ_CID_SINGLETON_LIST) {
        return rt_Collection_add(self, static_cast<McjSingletonListObj*>(col)->elem);
    }
    if ((scid == MCJ_CID_ARRAYLIST || scid == MCJ_CID_ARRAYDEQUE || scid == MCJ_CID_LINKEDLIST) &&
        is_builtin_list_cid(ccid) && self != col) {
        auto* dst = static_cast<McjListBase*>(self);
        auto* src = static_cast<McjListBase*>(col);
        if (!dst->is_subview && !dst->synchronized_ops && !src->synchronized_ops && list_root(src) != dst) {
            if (dst->unmodifiable) mcj_throw_uoe();
            int32_t n = list_len(src);
            if (n == 0) return 0;
            int32_t off = list_off(src);
            McjListBase* sr = list_root(src);
            if (scid == MCJ_CID_ARRAYDEQUE) {
                for (int32_t i = 0; i < n; ++i) {
                    if (!sr->items[static_cast<size_t>(off + i)]) mcj_throw_npe();
                }
            }
            McjGcKeep _kdst(dst), _ksr(sr);
            dst->items.reserve(dst->items.size() + static_cast<size_t>(n));
            for (int32_t i = 0; i < n; ++i) dst->items.push_back(sr->items[static_cast<size_t>(off + i)]);
            ++dst->mod_count;
            return 1;
        }
    }
    if ((scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET) &&
        is_builtin_list_cid(ccid)) {
        auto* dst = static_cast<McjSetBase*>(self);
        auto* src = static_cast<McjListBase*>(col);
        if (!dst->unmodifiable && !src->synchronized_ops) {
            McjGcKeep _kd(dst), _ks(src);
            int32_t n = list_len(src);
            if (n == 0) return 0;
            int32_t off = list_off(src);
            McjListBase* sr = list_root(src);
            MapSyncLock lk(dst->backing->impl, false);
            if (dst->synchronized_ops || dst->backing->impl->synchronized_ops) lk.lock();
            bool modified = false;
            for (int32_t i = 0; i < n; ++i) {
                if (dst->backing->impl->put(sr->items[static_cast<size_t>(off + i)], mcj_bool_true()) == nullptr) {
                    modified = true;
                }
            }
            return modified ? 1 : 0;
        }
    }
    if ((scid == MCJ_CID_HASHSET || scid == MCJ_CID_LINKEDHASHSET) &&
        (ccid == MCJ_CID_HASHSET || ccid == MCJ_CID_LINKEDHASHSET) && self != col) {
        auto* dst = static_cast<McjSetBase*>(self);
        auto* src = static_cast<McjSetBase*>(col);
        if (!dst->unmodifiable && dst->backing != src->backing &&
            !dst->synchronized_ops && !dst->backing->impl->synchronized_ops && !dst->backing->impl->is_sharded() &&
            !src->synchronized_ops && !src->backing->impl->synchronized_ops && !src->backing->impl->is_sharded() &&
            src->backing->impl->is_flat()) {
            McjGcKeep _kd(dst), _ks(src);
            auto* si = src->backing->impl;
            if (!si->flat_slots || si->flat_len == 0u) return 0;
            if (dst->backing->impl->is_flat() && !dst->backing->impl->unmodifiable && dst->backing->impl->flat_len == 0u) {
                uint64_t want = (static_cast<uint64_t>(si->flat_len) * 4u + 2u) / 3u;
                dst->backing->impl->reserve(static_cast<int32_t>(std::min<uint64_t>(want, 65536u)));
            }
            auto* stbl = si->flat_slots;
            uint32_t scap = si->flat_cap;
            uint32_t smc = si->mod_count;
            bool modified = false;
            bool mutated = false;
            for (uint32_t i = si->flat_begin(); i < scap; ) {
                if (si->flat_slots != stbl || si->mod_count != smc) { mutated = true; break; }
                uint32_t next_i = si->flat_advance(i);
                McjObj* key = stbl[i].key;
                if (dst->backing->impl->put(key, mcj_bool_true()) == nullptr) {
                    modified = true;
                }
                i = next_i;
            }
            if (!mutated) return modified ? 1 : 0;
        }
    }
    // Snapshot into a GC-traced list to safely handle list.addAll(list)
    McjGcKeep _kself(self), _kcol(col);
    auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjGcKeep _ksnap(snap);
    McjObj* it = col->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) snap->items.push_back(it->j_next());
    bool modified = false;
    for (McjObj* e : snap->items) {
        if (rt_Collection_add(self, e)) modified = true;
    }
    return modified ? 1 : 0;
}
int32_t rt_Collection_remove_Obj(McjObj* self, McjObj* o) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    if (self == mcj_collections_empty_list() || self == mcj_collections_empty_set()) return 0;
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (java_eq(static_cast<McjSingletonListObj*>(self)->elem, o)) mcj_throw_uoe();
        return 0;
    }
    if (auto* lq = as_lifo_queue(self)) return rt_Collection_remove_Obj(lq->deque, o);
    if (auto* mv = as_map_values(self)) {
        if (mv->backing->impl->unmodifiable) mcj_throw_uoe();
        MapSyncLock lk(mv->backing->impl, false);
        if (mv->backing->impl->synchronized_ops) lk.lock();
        McjObj* found_k = nullptr;
        bool has_k = mv->backing->impl->any_kv([&](McjObj* k, McjObj* v) {
            if (java_eq(v, o)) { found_k = k; return true; }
            return false;
        });
        if (has_k) {
            mv->backing->impl->remove_key(found_k);
            return 1;
        }
        return 0;
    }
    if (auto* mes = as_map_entry_set(self)) {
        if (mes->unmodifiable || mes->backing->impl->unmodifiable) mcj_throw_uoe();
        auto* e = as_map_entry(o);
        if (!e) return 0;
        MapSyncLock lk(mes->backing->impl, false);
        if (mes->backing->impl->synchronized_ops) lk.lock();
        return mes->backing->impl->remove_if_eq(e->key, e->value) ? 1 : 0;
    }
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        if (s->unmodifiable) mcj_throw_uoe();
        McjMapImpl* imp = s->backing->impl;
        bool existed = false;
        if (!s->synchronized_ops && !imp->synchronized_ops) [[likely]] {
            imp->remove_key(o, &existed);
        } else {
            MapSyncLock lk(imp);
            imp->remove_key(o, &existed);
        }
        return existed ? 1 : 0;
    }
    if (is_pq(self)) {
        if (!o) return 0;
        auto* pq = static_cast<McjPriorityQueueObj*>(self);
        for (size_t i = 0; i < pq->heap.size(); ++i) {
            if (java_eq(pq->heap[i], o)) {
                { McjGcDeferGuard _gd; pq->heap.erase(pq->heap.begin() + static_cast<ptrdiff_t>(i)); }
                std::make_heap(pq->heap.begin(), pq->heap.end(), pq_cmp_fn(pq));
                return 1;
            }
        }
        return 0;
    }
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_remove(self, o) ? 1 : 0;
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "remove", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = o; return fn(self, a, 1).i != 0 ? 1 : 0;
        }
        McjObj* it = self->j_iterator();
        while (it->j_hasNext()) {
            if (java_eq(it->j_next(), o)) { rt_Iterator_remove(it); return 1; }
        }
        return 0;
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    McjGcKeep _kr(r), _ko(o);
    for (int32_t i = 0; i < n; ++i) {
        size_t pos = static_cast<size_t>(off + i);
        if (java_eq(r->items[pos], o)) {
            { McjGcDeferGuard _gd; r->items.erase_at(pos); }
            list_bump_mod(l, -1);
            return 1;
        }
    }
    return 0;
}
int32_t rt_Collection_removeAll(McjObj* self, McjObj* col) {
    McjGcKeep _mcj_kself(self), _mcj_kcol(col);
    mcj_check_null(self);
    mcj_check_null(col);
    bool mod = false;
    bool cow = is_cow_set(self->klass) || self->klass->cls_id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST;
    McjObj* it = self->j_iterator();
    McjGcKeep _mcj_kit(it);
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        if (rt_Collection_contains(col, e)) {
            if (cow) {
                if (rt_Collection_remove_Obj(self, e)) mod = true;
            } else {
                rt_Iterator_remove(it);
                mod = true;
            }
        }
    }
    return mod ? 1 : 0;
}
int32_t rt_Collection_retainAll(McjObj* self, McjObj* col) {
    McjGcKeep _mcj_kself(self), _mcj_kcol(col);
    mcj_check_null(self);
    mcj_check_null(col);
    bool mod = false;
    bool cow = is_cow_set(self->klass) || self->klass->cls_id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST;
    McjObj* it = self->j_iterator();
    McjGcKeep _mcj_kit(it);
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        if (!rt_Collection_contains(col, e)) {
            if (cow) {
                if (rt_Collection_remove_Obj(self, e)) mod = true;
            } else {
                rt_Iterator_remove(it);
                mod = true;
            }
        }
    }
    return mod ? 1 : 0;
}
int32_t rt_Collection_removeIf(McjObj* self, McjObj* pred) {
    McjGcKeep _mcj_kself(self), _mcj_kpred(pred);
    mcj_check_null(self);
    mcj_check_null(pred);
    bool mod = false;
    bool cow = is_cow_set(self->klass) || self->klass->cls_id == MCJ_CID_COPY_ON_WRITE_ARRAYLIST;
    McjObj* it = self->j_iterator();
    McjGcKeep _mcj_kit(it);
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        if (pred->j_test(e)) {
            if (cow) {
                if (rt_Collection_remove_Obj(self, e)) mod = true;
            } else {
                rt_Iterator_remove(it);
                mod = true;
            }
        }
    }
    return mod ? 1 : 0;
}
void rt_Collection_clear(McjObj* self) {
    mcj_check_null(self);
    if (self == mcj_collections_empty_list() || self == mcj_collections_empty_set()) return;
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    if (auto* lq = as_lifo_queue(self)) { rt_Collection_clear(lq->deque); return; }
    if (auto* mv = as_map_values(self)) {
        MapSyncLock lk(mv->backing->impl, false);
        if (mv->backing->impl->synchronized_ops) lk.lock();
        mv->backing->impl->clear();
        return;
    }
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        if (s->unmodifiable) mcj_throw_uoe();
        MapSyncLock lk(s->backing->impl, false);
        if (s->synchronized_ops || s->backing->impl->synchronized_ops) lk.lock();
        s->backing->impl->clear();
        return;
    }
    if (is_pq(self)) { McjGcDeferGuard _gd; static_cast<McjPriorityQueueObj*>(self)->heap.clear(); return; }
    if (mcj_rt_internal::is_lbq(self)) { mcj_rt_internal::lbq_clear(self); return; }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "clear", "()V")) { fn(self, nullptr, 0); return; }
        McjObj* it = self->j_iterator();
        while (it->j_hasNext()) { (void)it->j_next(); rt_Iterator_remove(it); }
        return;
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    if (l->is_subview && l->sub.size >= 0) {
        int32_t n = list_len(l); // validates ConcurrentModificationException even when empty
        McjListBase* r = list_root(l);
        if (n > 0) {
            int32_t off = list_off(l);
            { McjGcDeferGuard _gd; r->items.erase(r->items.begin() + off, r->items.begin() + off + n); }
        }
        if (n > 0 || (r->klass && r->klass->cls_id == MCJ_CID_ARRAYLIST)) {
            list_bump_mod(l, -n);
        }
        return;
    }
    { McjGcDeferGuard _gd; l->items.clear(); }
    ++l->mod_count;
}
McjObj* rt_Collection_toArray(McjObj* self) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        McjObj* elem = static_cast<McjSingletonListObj*>(self)->elem;
        McjGcKeep _ke(elem);
        auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 1);
        arr->elems[0] = elem;
        return arr;
    }
    if (is_builtin_list_cid(self->klass->cls_id)) {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->synchronized_ops) {
            McjGcKeep _kl(l);
            int32_t n = list_len(l);
            int32_t off = list_off(l);
            McjListBase* r = list_root(l);
            auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
            for (int32_t i = 0; i < n; ++i) arr->elems[static_cast<size_t>(i)] = r->items[static_cast<size_t>(off + i)];
            return arr;
        }
    }
    McjGcKeep _kself(self);
    auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjGcKeep _ks(snap);
    McjObj* it = self->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) snap->items.push_back(it->j_next());
    int32_t n = static_cast<int32_t>(snap->items.size());
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
    for (int32_t i = 0; i < n; ++i) arr->elems[static_cast<size_t>(i)] = snap->items[static_cast<size_t>(i)];
    return arr;
}
McjObj* rt_Collection_toArray_T(McjObj* self, McjObj* arr_obj) {
    mcj_check_null(self);
    auto* target = static_cast<McjObjArray*>(mcj_check_null(arr_obj));
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        McjObj* elem = static_cast<McjSingletonListObj*>(self)->elem;
        McjGcKeep _ke(elem), _kt(target);
        McjObjArray* out = (target->length >= 1) ? target : mcj_alloc<McjObjArray>(target->klass, 1);
        mcj_aastore(out, 0, elem);
        if (out->length > 1) out->elems[1] = nullptr;
        return out;
    }
    McjGcKeep _kself(self), _kt(target);
    auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjGcKeep _ksnap(snap);
    McjObj* it = self->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) snap->items.push_back(it->j_next());
    int32_t sz = static_cast<int32_t>(snap->items.size());
    McjObjArray* out = (target->length >= sz)
        ? target
        : mcj_alloc<McjObjArray>(target->klass, sz);
    for (int32_t i = 0; i < sz; ++i) {
        mcj_aastore(out, i, snap->items[static_cast<size_t>(i)]);
    }
    if (out->length > sz) out->elems[static_cast<size_t>(sz)] = nullptr;
    return out;
}

[[gnu::noinline]] static McjObj* rt_List_get_fallback(McjObj* self, int32_t idx) {
    const McjClassInfo* k = self->klass;
    auto* l = as_concrete_list(self);
    if (!l) {
        McjTrampolineFn fn = find_user_method_rec(k, "get", "(I)Ljava/lang/Object;");
        if (k && k->cls_id >= MCJ_CID_USER_BASE && k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) {
            auto& ce = tl_list_get_cache[site_method_cache_idx(k)];
            ce.ci = k;
            ce.fn = fn;
        }
        if (fn) {
            McjSlot a[1]; a[0].i = idx; return fn(self, a, 1).r;
        }
        if (auto li_fn = find_seq_list_iter(self)) {
            try {
                McjSlot a[1]; a[0].i = idx;
                McjObj* it = mcj_check_null(li_fn(self, a, 1).r);
                McjGcKeep _kit(it);
                return it->j_next();
            } catch (McjObj* ex) {
                if (mcj_instanceof(ex, &MCJ_CLS_java_util_NoSuchElementException)) throw_ioobe_index(idx);
                throw;
            }
        }
        throw_list_uoe("List.get", self);
    }
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (idx < 0 || idx >= n) mcj_throw_ioobe("Index out of bounds");
    return list_root(l)->items[static_cast<size_t>(list_off(l) + idx)];
}
[[gnu::noinline]] static McjObj* rt_List_get_slow(McjObj* self, int32_t idx) {
    const McjClassInfo* k = self->klass;
    if (k->cls_id >= MCJ_CID_USER_BASE && k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) [[likely]] {
        const auto& ce = tl_list_get_cache[site_method_cache_idx(k)];
        if (ce.ci == k && ce.fn) [[likely]] {
            McjSlot a[1];
            a[0].i = idx;
            return ce.fn(self, a, 1).r;
        }
    }
    return rt_List_get_fallback(self, idx);
}
McjObj* rt_List_get(McjObj* self, int32_t idx) {
    if (!self) [[unlikely]] mcj_throw_npe();
    if (is_builtin_list_cid(self->klass->cls_id)) [[likely]] {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops &&
            static_cast<uint32_t>(idx) < static_cast<uint32_t>(l->items.size())) [[likely]] {
            return l->items[static_cast<size_t>(idx)];
        }
    }
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (idx != 0) throw_ioobe_index(idx);
        return static_cast<McjSingletonListObj*>(self)->elem;
    }
    return rt_List_get_slow(self, idx);
}
McjObj* rt_List_set(McjObj* self, int32_t idx, McjObj* e) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "set", "(ILjava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].i = idx; a[1].r = e; return fn(self, a, 2).r;
        }
        if (auto li_fn = find_seq_list_iter(self)) {
            try {
                McjGcKeep _ke(e);
                McjSlot a[1]; a[0].i = idx;
                McjObj* it = mcj_check_null(li_fn(self, a, 1).r);
                McjGcKeep _kit(it);
                McjObj* old = it->j_next();
                McjGcKeep _kold(old);
                rt_ListIterator_set(it, e);
                return old;
            } catch (McjObj* ex) {
                if (mcj_instanceof(ex, &MCJ_CLS_java_util_NoSuchElementException)) throw_ioobe_index(idx);
                throw;
            }
        }
        throw_list_uoe("List.set", self);
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (idx < 0 || idx >= n) mcj_throw_ioobe("Index out of bounds");
    McjListBase* r = list_root(l);
    size_t pos = static_cast<size_t>(list_off(l) + idx);
    McjObj* old = r->items[pos];
    r->items[pos] = e;
    return old;
}
void rt_List_add_I(McjObj* self, int32_t idx, McjObj* e) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "add", "(ILjava/lang/Object;)V")) {
            McjSlot a[2]; a[0].i = idx; a[1].r = e; fn(self, a, 2); return;
        }
        if (auto li_fn = find_seq_list_iter(self)) {
            try {
                McjGcKeep _ke(e);
                McjSlot a[1]; a[0].i = idx;
                McjObj* it = mcj_check_null(li_fn(self, a, 1).r);
                McjGcKeep _kit(it);
                rt_ListIterator_add(it, e);
                return;
            } catch (McjObj* ex) {
                if (mcj_instanceof(ex, &MCJ_CLS_java_util_NoSuchElementException)) throw_ioobe_index(idx);
                throw;
            }
        }
        throw_list_uoe("List.add(int, Object)", self);
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (idx < 0 || idx > n) mcj_throw_ioobe("Index out of bounds");
    McjGcKeep _kl(l);
    McjListBase* r = list_root(l);
    r->items.insert_at(static_cast<size_t>(list_off(l) + idx), e);
    list_bump_mod(l, 1);
}
int32_t rt_List_addAll_I(McjObj* self, int32_t idx, McjObj* col) {
    mcj_check_null(self);
    mcj_check_null(col);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (idx < 0 || idx > 1) mcj_throw_ioobe("Index out of bounds");
        if (rt_Collection_size(col) == 0) return 0;
        mcj_throw_uoe();
    }
    McjGcKeep _kself(self), _kcol(col);
    auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjGcKeep _ksnap(snap);
    McjObj* it = col->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) snap->items.push_back(it->j_next());
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "addAll", "(ILjava/util/Collection;)Z")) {
            McjSlot a[2]; a[0].i = idx; a[1].r = col; return fn(self, a, 2).i != 0 ? 1 : 0;
        }
        if (auto li_fn = find_seq_list_iter(self)) {
            try {
                McjSlot a[1]; a[0].i = idx;
                McjObj* lit = mcj_check_null(li_fn(self, a, 1).r);
                McjGcKeep _klit(lit);
                bool modified = false;
                for (McjObj* e : snap->items) {
                    rt_ListIterator_add(lit, e);
                    modified = true;
                }
                return modified ? 1 : 0;
            } catch (McjObj* ex) {
                if (mcj_instanceof(ex, &MCJ_CLS_java_util_NoSuchElementException)) throw_ioobe_index(idx);
                throw;
            }
        }
        if (snap->items.empty()) return 0;
        int32_t pos = idx;
        for (McjObj* e : snap->items) rt_List_add_I(self, pos++, e);
        return 1;
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (idx < 0 || idx > n) mcj_throw_ioobe("Index out of bounds");
    if (snap->items.empty()) return 0;
    McjGcKeep _kl(l);
    McjListBase* r = list_root(l);
    r->items.insert(r->items.begin() + list_off(l) + idx, snap->items.begin(), snap->items.end());
    list_bump_mod(l, static_cast<int32_t>(snap->items.size()));
    return 1;
}
McjObj* rt_List_remove_I(McjObj* self, int32_t idx) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "remove", "(I)Ljava/lang/Object;")) {
            McjSlot a[1]; a[0].i = idx; return fn(self, a, 1).r;
        }
        if (auto li_fn = find_seq_list_iter(self)) {
            try {
                McjSlot a[1]; a[0].i = idx;
                McjObj* it = mcj_check_null(li_fn(self, a, 1).r);
                McjGcKeep _kit(it);
                McjObj* old = it->j_next();
                McjGcKeep _kold(old);
                rt_Iterator_remove(it);
                return old;
            } catch (McjObj* ex) {
                if (mcj_instanceof(ex, &MCJ_CLS_java_util_NoSuchElementException)) throw_ioobe_index(idx);
                throw;
            }
        }
        throw_list_uoe("List.remove(int)", self);
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (idx < 0 || idx >= n) mcj_throw_ioobe("Index out of bounds");
    McjListBase* r = list_root(l);
    int32_t pos = list_off(l) + idx;
    McjObj* old = r->items[static_cast<size_t>(pos)];
    { McjGcDeferGuard _gd; r->items.erase_at(static_cast<size_t>(pos)); }
    list_bump_mod(l, -1);
    return old;
}
int32_t rt_List_indexOf(McjObj* self, McjObj* o) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        return java_eq(static_cast<McjSingletonListObj*>(self)->elem, o) ? 0 : -1;
    }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "indexOf", "(Ljava/lang/Object;)I")) {
            McjSlot a[1]; a[0].r = o; return fn(self, a, 1).i;
        }
        int32_t i = 0;
        McjObj* it = self->j_iterator();
        while (it->j_hasNext()) { if (java_eq(it->j_next(), o)) return i; ++i; }
        return -1;
    }
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    McjListBase* r = list_root(l);
    int32_t off = list_off(l);
    for (int32_t i = 0; i < n; ++i) if (java_eq(r->items[static_cast<size_t>(off + i)], o)) return i;
    return -1;
}
int32_t rt_List_lastIndexOf(McjObj* self, McjObj* o) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        return java_eq(static_cast<McjSingletonListObj*>(self)->elem, o) ? 0 : -1;
    }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "lastIndexOf", "(Ljava/lang/Object;)I")) {
            McjSlot a[1]; a[0].r = o; return fn(self, a, 1).i;
        }
        int32_t i = 0, last = -1;
        McjObj* it = self->j_iterator();
        while (it->j_hasNext()) { if (java_eq(it->j_next(), o)) last = i; ++i; }
        return last;
    }
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    McjListBase* r = list_root(l);
    int32_t off = list_off(l);
    for (int32_t i = n - 1; i >= 0; --i) {
        if (java_eq(r->items[static_cast<size_t>(off + i)], o)) return i;
    }
    return -1;
}
McjObj* rt_List_subList(McjObj* self, int32_t from, int32_t to) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (from < 0 || to > 1) mcj_throw_ioobe("subList range out of bounds");
        if (from > to) mcj_throw_iae("fromIndex > toIndex");
        return (from == to) ? mcj_collections_empty_list() : self;
    }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "subList", "(II)Ljava/util/List;")) {
            McjSlot a[2]; a[0].i = from; a[1].i = to; return fn(self, a, 2).r;
        }
        throw_list_uoe("List.subList", self);
    }
    ListLockGuard lg(l);
    int32_t n = list_len_raw(l);
    if (from < 0 || to > n || from > to) mcj_throw_ioobe("subList range out of bounds");
    McjGcKeep _kl(l);
    auto* sub = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    sub->unmodifiable = l->unmodifiable;
    sub->init_subview(list_root(l), l, list_off_raw(l) + from, to - from,
                      (l->is_subview && l->sub.size >= 0) ? l->sub.expected_mod : list_root(l)->mod_count);
    return sub;
}
McjObj* rt_List_listIterator(McjObj* self) { return rt_List_listIterator_I(self, 0); }
McjObj* rt_List_listIterator_I(McjObj* self, int32_t idx) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (idx < 0 || idx > 1) mcj_throw_ioobe("Index out of bounds");
        return mcj_alloc_singleton_iter(static_cast<McjSingletonListObj*>(self)->elem, idx);
    }
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "listIterator", "(I)Ljava/util/ListIterator;")) {
            McjSlot a[1]; a[0].i = idx; return fn(self, a, 1).r;
        }
        if (idx == 0) {
            if (auto fn = find_user_method_rec(self->klass, "listIterator", "()Ljava/util/ListIterator;")) {
                return fn(self, nullptr, 0).r;
            }
        }
        McjTrampolineFn sz_fn = find_user_method_rec(self->klass, "size", "()I");
        McjTrampolineFn get_fn = find_user_method_rec(self->klass, "get", "(I)Ljava/lang/Object;");
        if (sz_fn && get_fn) {
            int32_t n = sz_fn(self, nullptr, 0).i;
            if (idx < 0 || idx > n) mcj_throw_ioobe("Index out of bounds");
            auto* it = mcj_alloc<McjVecIterator>();
            it->dyn_list = self;
            it->dyn_size = sz_fn;
            it->dyn_get = get_fn;
            it->cursor = static_cast<size_t>(idx);
            return it;
        }
        auto* it = mcj_alloc<McjVecIterator>();
        McjGcKeep _kself(self), _kit(it);
        McjObj* it0 = self->j_iterator();
        McjGcKeep _kit0(it0);
        while (it0->j_hasNext()) it->snapshot.push_back(it0->j_next());
        if (idx < 0 || idx > static_cast<int32_t>(it->snapshot.size())) mcj_throw_ioobe("Index out of bounds");
        it->cursor = static_cast<size_t>(idx);
        return it;
    }
    if (self == mcj_collections_empty_list() && idx == 0) return make_empty_iterator();
    ListLockGuard lg(l);
    if (idx < 0 || idx > list_len(l)) mcj_throw_ioobe("Index out of bounds");
    if (l->is_subview || !l->synchronized_ops) {
        auto* fi = mcj_alloc_fast_iter(l, McjFastIter::Kind::LIST, list_root(l)->mod_count, false, &MCJ_CLS_java_util_ListIterator);
        fi->cursor = static_cast<uint32_t>(idx);
        return fi;
    }
    if (l->items.empty()) return make_empty_iterator();
    McjGcKeep _kl(l);
    auto* it = mcj_alloc<McjVecIterator>();
    McjGcKeep _kit(it);
    it->snapshot.assign_list(l->items, 0u, l->items.size());
    it->cursor = static_cast<size_t>(idx);
    return it;
}
static McjObj* list_iter_stack_impl(McjObj* self, int32_t idx, bool zero_arg, void* buf) {
    mcj_check_null(self);
    int32_t id = self->klass->cls_id;
    if (id >= MCJ_CID_USER_BASE) {
        if (zero_arg) {
            if (auto fn = find_user_method_rec(self->klass, "listIterator", "()Ljava/util/ListIterator;")) {
                return fn(self, nullptr, 0).r;
            }
        }
        if (auto fn = find_user_method_rec(self->klass, "listIterator", "(I)Ljava/util/ListIterator;")) {
            McjSlot a[1]{};
            a[0].i = idx;
            return fn(self, a, 1).r;
        }
        return rt_List_listIterator_I(self, idx);
    }
    if (buf) {
        if (id == MCJ_CID_SINGLETON_LIST) {
            if (idx < 0 || idx > 1) mcj_throw_ioobe("Index out of bounds");
            return ::new (buf) McjSingletonIterObj(static_cast<McjSingletonListObj*>(self)->elem, idx);
        }
        if (is_builtin_list_cid(id)) {
            if (self == mcj_collections_empty_list() && idx == 0) return make_empty_iterator();
            auto* l = static_cast<McjListBase*>(self);
            if (!l->synchronized_ops) {
                McjListBase* r = list_root(l);
                if (!r->synchronized_ops) {
                    int32_t n = list_len(l);
                    if (idx < 0 || idx > n) mcj_throw_ioobe("Index out of bounds");
                    auto* fi = ::new (buf) McjFastIter(l, McjFastIter::Kind::LIST, r->mod_count, false,
                                                       &MCJ_CLS_java_util_ListIterator);
                    fi->cursor = static_cast<uint32_t>(idx);
                    return fi;
                }
            }
        }
    }
    return rt_List_listIterator_I(self, idx);
}
McjObj* rt_List_listIterator_stack(McjObj* self, void* buf) {
    return list_iter_stack_impl(self, 0, true, buf);
}
McjObj* rt_List_listIterator_I_stack(McjObj* self, int32_t idx, void* buf) {
    return list_iter_stack_impl(self, idx, false, buf);
}
void rt_List_sort(McjObj* self, McjObj* cmp) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) return;
    auto* l = as_concrete_list(self);
    if (!l) {
        if (auto fn = find_user_method_rec(self->klass, "sort", "(Ljava/util/Comparator;)V")) {
            McjSlot a[1]; a[0].r = cmp; fn(self, a, 1); return;
        }
        auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
        McjGcKeep _ksnap(snap), _kc(cmp);
        McjObj* it = self->j_iterator();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) snap->items.push_back(it->j_next());
#if MCJ_GC_MODE != 0
        McjListBase* keep_list = nullptr;
        if (snap->items.size() > 1u) {
            keep_list = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
            keep_list->items.assign_slice(snap->items, 0u, snap->items.size());
        }
        McjGcKeep _kk(keep_list);
#endif
        std::stable_sort(snap->items.begin(), snap->items.end(), [cmp](McjObj* a, McjObj* b) { return cmp_objs(a, b, cmp) < 0; });
        for (size_t i = 0; i < snap->items.size(); ++i) rt_List_set(self, static_cast<int32_t>(i), snap->items[i]);
        return;
    }
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    McjGcKeep _kr(r), _kc(cmp);
#if MCJ_GC_MODE != 0
    McjListBase* keep_list = nullptr;
    if (n > 1) {
        keep_list = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
        keep_list->items.assign_slice(r->items, static_cast<size_t>(off), static_cast<size_t>(n));
    }
    McjGcKeep _kk(keep_list);
#endif
    std::stable_sort(r->items.begin() + off, r->items.begin() + off + n,
                     [cmp](McjObj* a, McjObj* b) { return cmp_objs(a, b, cmp) < 0; });
    // Per JDK-8340572, sorting the root list increments modCount; sorting a subList does not.
    if (!l->is_subview) ++l->mod_count;
}
void rt_List_ensureCapacity(McjObj* self, int32_t cap) {
    if (cap > 0) static_cast<McjListBase*>(mcj_check_null(self))->items.reserve(static_cast<size_t>(cap));
}
void rt_List_trimToSize(McjObj* self) { static_cast<McjListBase*>(mcj_check_null(self))->items.shrink_to_fit(); }

static McjObj* make_unmod_list(std::initializer_list<McjObj*> init) {
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    McjGcKeep _kl(l);
    for (McjObj* e : init) { mcj_check_null(e); l->items.push_back(e); }
    l->unmodifiable = true;
    return l;
}
McjObj* rt_List_of_0() {
    static McjListBase* inst = nullptr;
    if (!inst) {
        inst = new McjListBase(&MCJ_CLS_java_util_AbstractList);
        inst->unmodifiable = true;
        mcj_gc_pin_object(inst);
    }
    return inst;
}
McjObj* rt_List_of_1(McjObj* a) {
    mcj_check_null(a);
    return mcj_alloc_singleton_list(a);
}
McjObj* rt_List_of_2(McjObj* a, McjObj* b) { return make_unmod_list({a, b}); }
McjObj* rt_List_of_3(McjObj* a, McjObj* b, McjObj* c) { return make_unmod_list({a, b, c}); }
McjObj* rt_List_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(arr_obj));
    McjGcKeep _ka(arr);
    for (McjObj* e : arr->elems) mcj_check_null(e);
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    McjGcKeep _kl(l);
    l->items.assign(arr->elems.begin(), arr->elems.end());
    l->unmodifiable = true;
    return l;
}
McjObj* rt_List_copyOf(McjObj* col) {
    mcj_check_null(col);
    if (col->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        mcj_check_null(static_cast<McjSingletonListObj*>(col)->elem);
        return col;
    }
    McjGcKeep _kc(col);
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    McjGcKeep _kl(l);
    McjObj* it = col->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) { McjObj* e = it->j_next(); mcj_check_null(e); l->items.push_back(e); }
    l->unmodifiable = true;
    return l;
}
static McjObj* make_unmod_set(std::initializer_list<McjObj*> init) {
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_AbstractSet);
    for (McjObj* e : init) {
        mcj_check_null(e);
        if (s->backing->impl->put(e, mcj_bool_true()) != nullptr) mcj_throw_iae("duplicate element");
    }
    s->unmodifiable = true;
    return s;
}
McjObj* rt_Set_of_0() {
    static McjSetBase* inst = nullptr;
    if (!inst) {
        inst = new McjSetBase(&MCJ_CLS_java_util_AbstractSet);
        inst->unmodifiable = true;
        mcj_gc_pin_object(inst);
    }
    return inst;
}
McjObj* rt_Set_of_1(McjObj* a) { return make_unmod_set({a}); }
McjObj* rt_Set_of_2(McjObj* a, McjObj* b) { return make_unmod_set({a, b}); }
McjObj* rt_Set_of_3(McjObj* a, McjObj* b, McjObj* c) { return make_unmod_set({a, b, c}); }
McjObj* rt_Set_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(arr_obj));
    McjGcKeep _karr(arr);
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_HashSet);
    for (McjObj* e : arr->elems) {
        mcj_check_null(e);
        if (s->backing->impl->put(e, mcj_bool_true()) != nullptr) mcj_throw_iae("duplicate element");
    }
    s->unmodifiable = true;
    return s;
}
McjObj* rt_Set_copyOf(McjObj* col) {
    mcj_check_null(col);
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_HashSet);
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) { McjObj* e = it->j_next(); mcj_check_null(e); s->backing->impl->put(e, mcj_bool_true()); }
    s->unmodifiable = true;
    return s;
}

// Deque / Queue / Stack / Vector
void rt_Deque_addFirst(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    int32_t scid = self->klass->cls_id;
    McjListBase* l = nullptr;
    if (is_builtin_list_cid(scid)) {
        l = static_cast<McjListBase*>(self);
    } else {
        if (mcj_rt_internal::is_lbq(self)) {
            if (!mcj_rt_internal::lbq_offer_first(self, e)) mcj_throw_ise("Deque full");
            return;
        }
        l = as_list_base(self);
        if (!l) mcj_throw_uoe("Deque.addFirst not implemented");
    }
    if (scid == MCJ_CID_ARRAYDEQUE && !e) [[unlikely]] mcj_throw_npe();
    ListLockGuard lg(l);
    l->items.push_front(e);
    ++l->mod_count;
}
void rt_Deque_addLast(McjObj* self, McjObj* e) { rt_Collection_add(self, e); }
int32_t rt_Deque_offer(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    if (auto* lq = as_lifo_queue(self)) return rt_Deque_offerFirst(lq->deque, e);
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_offer(self, e) ? 1 : 0;
    return rt_Collection_add(self, e);
}
int32_t rt_Deque_offerFirst(McjObj* self, McjObj* e) {
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_offer_first(self, e) ? 1 : 0;
    rt_Deque_addFirst(self, e);
    return 1;
}
int32_t rt_Deque_offerLast(McjObj* self, McjObj* e) {
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_offer(self, e) ? 1 : 0;
    return rt_Collection_add(self, e);
}
McjObj* rt_Deque_pollFirst(McjObj* self) {
    mcj_check_null(self);
    int32_t scid = self->klass->cls_id;
    McjListBase* l = nullptr;
    if (is_builtin_list_cid(scid)) [[likely]] {
        l = static_cast<McjListBase*>(self);
    } else {
        if (auto* lq = as_lifo_queue(self)) return rt_Deque_pollFirst(lq->deque);
        if (is_pq(self)) {
            auto* pq = static_cast<McjPriorityQueueObj*>(self);
            if (pq->heap.empty()) return nullptr;
            std::pop_heap(pq->heap.begin(), pq->heap.end(), pq_cmp_fn(pq));
            McjObj* top = pq->heap.back();
            { McjGcDeferGuard _gd; pq->heap.pop_back(); }
            return top;
        }
        if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_poll(self);
        l = as_list_base(self);
        if (!l) mcj_throw_abstract_method("poll()Ljava/lang/Object;");
    }
    ListLockGuard lg(l);
    if (l->items.empty()) return nullptr;
    McjObj* v = l->items.front();
    { McjGcDeferGuard _gd; l->items.pop_front(); }
    ++l->mod_count;
    return v;
}
McjObj* rt_Deque_poll(McjObj* self) { return rt_Deque_pollFirst(self); }
McjObj* rt_Deque_pollLast(McjObj* self) {
    mcj_check_null(self);
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_poll_last(self);
    auto* l = static_cast<McjListBase*>(self);
    ListLockGuard lg(l);
    if (l->items.empty()) return nullptr;
    McjObj* v = l->items.back();
    { McjGcDeferGuard _gd; l->items.pop_back(); }
    ++l->mod_count;
    return v;
}
McjObj* rt_Deque_removeFirst(McjObj* self) {
    if (rt_Collection_isEmpty(self)) mcj_throw_nsee();
    return rt_Deque_pollFirst(self);
}
McjObj* rt_Deque_removeLast(McjObj* self) {
    if (rt_Collection_isEmpty(self)) mcj_throw_nsee();
    return rt_Deque_pollLast(self);
}
McjObj* rt_Deque_getFirst(McjObj* self) {
    if (rt_Collection_isEmpty(self)) mcj_throw_nsee();
    return rt_Deque_peekFirst(self);
}
McjObj* rt_Deque_getLast(McjObj* self) {
    auto* l = static_cast<McjListBase*>(mcj_check_null(self));
    ListLockGuard lg(l);
    if (l->items.empty()) mcj_throw_nsee();
    return l->items.back();
}
McjObj* rt_Deque_peekFirst(McjObj* self) {
    mcj_check_null(self);
    int32_t scid = self->klass->cls_id;
    if (is_builtin_list_cid(scid)) [[likely]] {
        auto* l = static_cast<McjListBase*>(self);
        ListLockGuard lg(l);
        return l->items.empty() ? nullptr : l->items.front();
    }
    if (auto* lq = as_lifo_queue(self)) return rt_Deque_peekFirst(lq->deque);
    if (is_pq(self)) {
        auto* pq = static_cast<McjPriorityQueueObj*>(self);
        return pq->heap.empty() ? nullptr : pq->heap.front();
    }
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_peek(self);
    auto* l = as_list_base(self);
    if (!l) mcj_throw_abstract_method("peek()Ljava/lang/Object;");
    ListLockGuard lg(l);
    return l->items.empty() ? nullptr : l->items.front();
}
McjObj* rt_Deque_peek(McjObj* self) { return rt_Deque_peekFirst(self); }
McjObj* rt_Deque_peekLast(McjObj* self) {
    mcj_check_null(self);
    if (mcj_rt_internal::is_lbq(self)) return mcj_rt_internal::lbq_peek_last(self);
    auto* l = static_cast<McjListBase*>(self);
    ListLockGuard lg(l);
    return l->items.empty() ? nullptr : l->items.back();
}
McjObj* rt_Deque_element(McjObj* self) { return rt_Deque_getFirst(self); }
McjObj* rt_Deque_remove_noarg(McjObj* self) { return rt_Deque_removeFirst(self); }
void rt_Deque_push(McjObj* self, McjObj* e) { rt_Deque_addFirst(self, e); }
McjObj* rt_Deque_pop(McjObj* self) { return rt_Deque_removeFirst(self); }

McjObj* rt_Stack_push(McjObj* self, McjObj* e) {
    rt_Collection_add(self, e);
    return e;
}
McjObj* rt_Stack_pop(McjObj* self) {
    auto* l = static_cast<McjListBase*>(mcj_check_null(self));
    if (l->items.empty()) mcj_throw_nsee("EmptyStackException");
    McjObj* v = l->items.back();
    { McjGcDeferGuard _gd; l->items.pop_back(); }
    ++l->mod_count;
    return v;
}
McjObj* rt_Stack_peek(McjObj* self) {
    auto* l = static_cast<McjListBase*>(mcj_check_null(self));
    if (l->items.empty()) mcj_throw_nsee("EmptyStackException");
    return l->items.back();
}
int32_t rt_Stack_empty(McjObj* self) { return rt_Collection_isEmpty(self); }
int32_t rt_Stack_search(McjObj* self, McjObj* o) {
    int32_t i = rt_List_lastIndexOf(self, o);
    if (i >= 0) return rt_Collection_size(self) - i;
    return -1;
}
void rt_Vector_addElement(McjObj* self, McjObj* o) { rt_Collection_add(self, o); }
McjObj* rt_Vector_elementAt(McjObj* self, int32_t idx) { return rt_List_get(self, idx); }

// ===========================================================================
// 3. Maps & Sets & Properties
// ===========================================================================
void rt_Map_init(McjObj* self) { mcj_check_null(self); }
void rt_Map_init_I(McjObj* self, int32_t cap) {
    mcj_check_null(self);
    if (cap < 0) mcj_throw_iae("Illegal initial capacity");
    if (auto* m = as_map_base(self)) {
        // Keep LinkedHashMap table allocation lazy on initial-capacity ctors (matching
        // prior OrderedData behavior) so empty new LinkedHashMap<>(cap) instances stay 0 B.
        if (!m->impl->is_linked()) m->impl->reserve(cap);
    }
}
void rt_Map_init_IF(McjObj* self, int32_t cap, float lf) {
    mcj_check_null(self);
    if (cap < 0 || lf <= 0.0f || std::isnan(lf)) mcj_throw_iae("Illegal map arg");
    if (cap > 0) {
        if (auto* m = as_map_base(self)) {
            if (!m->impl->is_linked() && !m->impl->is_sharded()) m->impl->reserve(cap);
        }
    }
}
void rt_Map_init_IFZ(McjObj* self, int32_t cap, float lf, int32_t access_order) {
    rt_Map_init_IF(self, cap, lf);
    static_cast<McjMapBase*>(self)->impl->access_order = (access_order != 0);
}
void rt_Map_init_IFI(McjObj* self, int32_t cap, float lf, int32_t concurrency_level) {
    rt_Map_init_IF(self, cap, lf);
    if (concurrency_level <= 0) mcj_throw_iae("Illegal concurrency level");
}
static void map_put_all(McjObj* self, McjObj* other, bool evict, bool raw_src = false);
void rt_Map_init_Map(McjObj* self, McjObj* m) {
    mcj_check_null(self);
    mcj_check_null(m);
    map_put_all(self, m, false);
}
void rt_TreeMap_init_Cmp(McjObj* self, McjObj* cmp) {
    static_cast<McjMapBase*>(mcj_check_null(self))->impl->comparator = cmp;
}
void rt_TreeMap_init_SortedMap(McjObj* self, McjObj* sm) {
    auto* dst = static_cast<McjMapBase*>(mcj_check_null(self));
    mcj_check_null(sm);
    McjGcKeep _kd(dst), _ks(sm);
    McjObj* cmp = nullptr;
    if (sm->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(sm->klass, "comparator", "()Ljava/util/Comparator;")) {
            cmp = fn(sm, nullptr, 0).r;
        } else if (auto* src = as_map_base(sm)) {
            cmp = (src->impl->mode == MapMode::TREE) ? src->impl->comparator : nullptr;
        }
    } else if (auto* src = as_map_base(sm)) {
        cmp = (src->impl->mode == MapMode::TREE) ? src->impl->comparator : nullptr;
    }
    dst->impl->comparator = cmp;
    map_put_all(self, sm, false);
}

namespace {
inline McjSlot dyn_map_call0(McjObj* o, const char* name, const char* desc) {
    auto fn = find_user_method_rec(o->klass, name, desc);
    if (!fn) mcj_throw_uoe((std::string(o->klass ? o->klass->name : "?") + "." + name + desc + " not retained").c_str());
    return fn(o, nullptr, 0);
}
inline McjSlot dyn_map_call1(McjObj* o, const char* name, const char* desc, McjObj* a0) {
    auto fn = find_user_method_rec(o->klass, name, desc);
    if (!fn) mcj_throw_uoe((std::string(o->klass ? o->klass->name : "?") + "." + name + desc + " not retained").c_str());
    McjSlot args[1]; args[0].r = a0;
    return fn(o, args, 1);
}
inline McjSlot dyn_map_call2(McjObj* o, const char* name, const char* desc, McjObj* a0, McjObj* a1) {
    auto fn = find_user_method_rec(o->klass, name, desc);
    if (!fn) mcj_throw_uoe((std::string(o->klass ? o->klass->name : "?") + "." + name + desc + " not retained").c_str());
    McjSlot args[2]; args[0].r = a0; args[1].r = a1;
    return fn(o, args, 2);
}
} // namespace

namespace {
struct ConcurrentKeyGuard {
    McjMapImpl::ComputeState* cs = nullptr;
    uint32_t kh = 0;
    bool active = false;
    ConcurrentKeyGuard(McjMapImpl* imp, McjObj* k) {
        if (!imp->is_concurrent || !imp->compute_state) return;
        cs = imp->compute_state.get();
        if (imp->mode == MapMode::IDENTITY) {
            kh = k ? static_cast<uint32_t>(rt_System_identityHashCode(k)) : 0u;
        } else {
            kh = k ? static_cast<uint32_t>(k->j_hashCode()) : 0u;
        }
        std::thread::id me = std::this_thread::get_id();
        std::unique_lock<std::mutex> lk(cs->mu);
        while (true) {
            bool blocked = false;
            for (auto& e : cs->active) {
                if (e.hash == kh) {
                    if (e.owner == me) {
                        ++e.depth;
                        active = true;
                        return;
                    }
                    blocked = true;
                    break;
                }
            }
            if (!blocked) {
                cs->active.push_back({kh, me, 1});
                active = true;
                return;
            }
            ++cs->waiters;
            cs->cv.wait(lk);
            --cs->waiters;
        }
    }
    ~ConcurrentKeyGuard() {
        if (!active) return;
        std::thread::id me = std::this_thread::get_id();
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(cs->mu);
            for (size_t i = 0; i < cs->active.size(); ++i) {
                if (cs->active[i].hash == kh && cs->active[i].owner == me) {
                    if (--cs->active[i].depth <= 0) {
                        cs->active[i] = cs->active.back();
                        cs->active.pop_back();
                        notify = (cs->waiters > 0u);
                    }
                    break;
                }
            }
        }
        if (notify) cs->cv.notify_all();
    }
    ConcurrentKeyGuard(const ConcurrentKeyGuard&) = delete;
    ConcurrentKeyGuard& operator=(const ConcurrentKeyGuard&) = delete;
};
} // namespace

#define MCJ_MAP_LOCK(m) McjGcKeep __mcj_keep_m(m); MapSyncLock __lk((m)->impl, false); if ((m)->impl->synchronized_ops) __lk.lock()

int32_t rt_Map_size(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "size", "()I")) return fn(self, nullptr, 0).i;
        return rt_Collection_size(rt_Map_entrySet(self));
    }
    McjMapImpl* imp = m->impl;
    if (!imp->synchronized_ops) [[likely]] return static_cast<int32_t>(imp->size());
    MCJ_MAP_LOCK(m);
    return static_cast<int32_t>(imp->size());
}
int32_t rt_Map_isEmpty(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "isEmpty", "()Z")) return fn(self, nullptr, 0).i != 0 ? 1 : 0;
        return rt_Map_size(self) == 0 ? 1 : 0;
    }
    McjMapImpl* imp = m->impl;
    if (!imp->synchronized_ops) [[likely]] return imp->size() == 0u ? 1 : 0;
    MCJ_MAP_LOCK(m);
    return imp->size() == 0u ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_slow(McjObj* self, McjMapBase* m, McjObj* k) {
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "containsKey", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = k; return fn(self, a, 1).i != 0 ? 1 : 0;
        }
        McjObj* it = rt_Map_entrySet(self)->j_iterator();
        while (it->j_hasNext()) {
            if (java_eq(k, rt_MapEntry_getKey(it->j_next()))) return 1;
        }
        return 0;
    }
    MCJ_MAP_LOCK(m);
    return m->impl->contains_key(k) ? 1 : 0;
}
[[gnu::noinline]] static McjObj* rt_Map_get_flat_str_probe(McjMapBase* m, McjString* ks, uint32_t h) {
    McjGcKeep _km(m), _kk(ks);
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    const uint32_t cap = imp->flat_cap;
    const auto* end = tbl + cap;
    const auto* sl = tbl + (h & (cap - 1u));
    for (uint32_t probe = 0; probe < cap; ++probe) {
        uint8_t st = sl->state;
        if (st == 0u) return nullptr;
        if (st == 1u && sl->hash == h) {
            McjObj* sk = sl->key;
            if (sk == ks) return sl->val;
            if (sk) {
                if (sk->klass->cls_id == MCJ_CID_STRING) [[likely]] {
                    if (static_cast<const McjString*>(sk)->data == ks->data) return sl->val;
                } else {
                    const auto* hit = imp->flat_find_slot_nonident_nonnull(ks, h);
                    return hit ? hit->val : nullptr;
                }
            }
        }
        if (++sl == end) [[unlikely]] sl = tbl;
    }
    return nullptr;
}
[[gnu::noinline]] static McjObj* rt_Map_get_flat_str(McjMapBase* m, McjString* ks, uint32_t h) {
    {
        McjGcKeep _km(m);
        const McjMapImpl* imp = m->impl;
        const auto* sl = imp->flat_slots + (h & (imp->flat_cap - 1u));
        uint8_t st = sl->state;
        if (st == 0u) return nullptr;
        if (st == 1u && sl->hash == h && sl->key == ks) return sl->val;
    }
    return rt_Map_get_flat_str_probe(m, ks, h);
}
[[gnu::noinline]] static McjObj* rt_Map_get_flat_obj(McjMapBase* m, McjObj* k) {
    McjGcKeep _km(m), _kk(k);
    uint32_t h = static_cast<uint32_t>(k->j_hashCode());
    h ^= h >> 16;
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    if (!tbl || imp->flat_len == 0u) [[unlikely]] return nullptr;
    const auto* sl = tbl + (h & (imp->flat_cap - 1u));
    uint8_t st = sl->state;
    if (st == 0u) return nullptr;
    if (st == 1u && sl->hash == h && sl->key == k) return sl->val;
    const auto* hit = imp->flat_find_slot_nonident_nonnull(k, h);
    return hit ? hit->val : nullptr;
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_flat_str_probe(McjMapBase* m, McjString* ks, uint32_t h) {
    McjGcKeep _km(m), _kk(ks);
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    const uint32_t cap = imp->flat_cap;
    const auto* end = tbl + cap;
    const auto* sl = tbl + (h & (cap - 1u));
    for (uint32_t probe = 0; probe < cap; ++probe) {
        uint8_t st = sl->state;
        if (st == 0u) return 0;
        if (st == 1u && sl->hash == h) {
            McjObj* sk = sl->key;
            if (sk == ks) return 1;
            if (sk) {
                if (sk->klass->cls_id == MCJ_CID_STRING) [[likely]] {
                    if (static_cast<const McjString*>(sk)->data == ks->data) return 1;
                } else {
                    return imp->flat_find_slot_nonident_nonnull(ks, h) != nullptr ? 1 : 0;
                }
            }
        }
        if (++sl == end) [[unlikely]] sl = tbl;
    }
    return 0;
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_flat_str(McjMapBase* m, McjString* ks, uint32_t h) {
    {
        McjGcKeep _km(m);
        const McjMapImpl* imp = m->impl;
        const auto* sl = imp->flat_slots + (h & (imp->flat_cap - 1u));
        uint8_t st = sl->state;
        if (st == 0u) return 0;
        if (st == 1u && sl->hash == h && sl->key == ks) return 1;
    }
    return rt_Map_containsKey_flat_str_probe(m, ks, h);
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_flat_obj(McjMapBase* m, McjObj* k) {
    McjGcKeep _km(m), _kk(k);
    uint32_t h = static_cast<uint32_t>(k->j_hashCode());
    h ^= h >> 16;
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    if (!tbl || imp->flat_len == 0u) [[unlikely]] return 0;
    const auto* sl = tbl + (h & (imp->flat_cap - 1u));
    uint8_t st = sl->state;
    if (st == 0u) return 0;
    if (st == 1u && sl->hash == h && sl->key == k) return 1;
    return imp->flat_find_slot_nonident_nonnull(k, h) != nullptr ? 1 : 0;
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_other(McjObj* self, McjObj* k) {
    auto* m = as_map_base(self);
    if (!m) [[unlikely]] return rt_Map_containsKey_slow(self, nullptr, k);
    McjMapImpl* imp = m->impl;
    if (imp->mode == MapMode::IDENTITY) {
        McjGcKeep _km(m), _kk(k);
        if (auto r = imp->try_get_identity_lockfree(k); r.ok) [[likely]] return r.found ? 1 : 0;
        return rt_Map_containsKey_slow(self, m, k);
    }
    if (!imp->synchronized_ops) [[likely]] {
        if (imp->mode == MapMode::HASH && imp->is_concurrent) {
            McjGcKeep _km(m);
            return imp->sharded_get_val(k) != nullptr ? 1 : 0;
        }
        if (static_cast<uint8_t>(imp->mode) > 1u) {
            McjGcKeep _km(m);
            if (imp->mode == MapMode::TREE && imp->tree) {
                if (!imp->comparator && !k) [[unlikely]] mcj_throw_npe();
                McjGcKeep _kk(k);
                return imp->tree->entries.find(k, imp->mod_count) != nullptr ? 1 : 0;
            }
            return imp->contains_key(k) ? 1 : 0;
        }
        if (!imp->allow_null_key && !k) [[unlikely]] mcj_throw_npe();
        if (imp->flat_len == 0u) return 0;
        McjGcKeep _km(m);
        return (k ? imp->flat_find_slot_nonident_nonnull(k, McjMapImpl::hash_key_nonident_nonnull(k))
                  : imp->flat_find_slot_null()) != nullptr
                   ? 1
                   : 0;
    }
    return rt_Map_containsKey_slow(self, m, k);
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_identity_retry(McjMapBase* m, McjObj* k) {
    McjGcKeep _km(m), _kk(k);
    if (auto r = m->impl->try_get_identity_lockfree(k); r.ok) [[likely]] return r.found ? 1 : 0;
    return rt_Map_containsKey_slow(m, m, k);
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_identity(McjMapBase* m, const McjMapImpl* imp, McjObj* k) {
    McjGcKeep _km(m);
    McjObj* v = nullptr;
    const uint8_t st = imp->try_identity_lookup_once(k, v);
    if (st <= 1u) [[likely]] return static_cast<int32_t>(st);
    return rt_Map_containsKey_identity_retry(m, k);
}
[[gnu::noinline]] static int32_t rt_Map_containsKey_chm(McjMapBase* m, const McjMapImpl* imp, McjObj* k) {
    McjGcKeep _km(m);
    return imp->sharded_get_val(k) != nullptr ? 1 : 0;
}
int32_t rt_Map_containsKey(McjObj* self, McjObj* k) {
    if (!self) [[unlikely]] mcj_throw_npe();
    if (self->klass->cls_id < MCJ_CID_USER_BASE) [[likely]] {
        auto* m = static_cast<McjMapBase*>(self);
        const McjMapImpl* imp = m->impl;
        const uint8_t mode = static_cast<uint8_t>(imp->mode);
        if (mode <= 1u && !imp->synchronized_ops && !imp->is_concurrent) [[likely]] {
            if (k != nullptr) [[likely]] {
                if (imp->flat_len == 0u) return 0;
                if (k->klass->cls_id == MCJ_CID_STRING) {
                    auto* ks = static_cast<McjString*>(k);
                    if (ks->data.hash_ready()) [[likely]] {
                        uint32_t h = static_cast<uint32_t>(__atomic_load_n(&ks->cached_hash, __ATOMIC_RELAXED));
                        h ^= h >> 16;
                        return rt_Map_containsKey_flat_str(m, ks, h);
                    }
                }
                return rt_Map_containsKey_flat_obj(m, k);
            }
        } else if (imp->mode == MapMode::IDENTITY) {
            if (__atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) return 0;
            return rt_Map_containsKey_identity(m, imp, k);
        } else if (mode == 0u && imp->is_concurrent && !imp->synchronized_ops) {
            if (!k) [[unlikely]] mcj_throw_npe();
            if (!imp->load_shards()) return 0;
            return rt_Map_containsKey_chm(m, imp, k);
        }
    }
    return rt_Map_containsKey_other(self, k);
}
int32_t rt_Map_containsValue(McjObj* self, McjObj* v) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "containsValue", "(Ljava/lang/Object;)Z")) {
            McjSlot a[1]; a[0].r = v; return fn(self, a, 1).i != 0 ? 1 : 0;
        }
        McjObj* it = rt_Map_entrySet(self)->j_iterator();
        while (it->j_hasNext()) {
            if (java_eq(rt_MapEntry_getValue(it->j_next()), v)) return 1;
        }
        return 0;
    }
    MCJ_MAP_LOCK(m);
    if (!m->impl->allow_null_val && !v) mcj_throw_npe();
    return m->impl->any_kv([&](McjObj*, McjObj* val) { return java_eq(val, v); }) ? 1 : 0;
}
[[gnu::noinline]] static McjObj* rt_Map_get_slow(McjObj* self, McjMapBase* m, McjObj* k) {
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "get", "(Ljava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[1]; a[0].r = k; return fn(self, a, 1).r;
        }
        McjObj* it = rt_Map_entrySet(self)->j_iterator();
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            if (java_eq(k, rt_MapEntry_getKey(e))) return rt_MapEntry_getValue(e);
        }
        return nullptr;
    }
    MCJ_MAP_LOCK(m);
    return m->impl->get_val_access(k);
}
[[gnu::noinline]] static McjObj* rt_Map_get_other(McjObj* self, McjObj* k) {
    auto* m = as_map_base(self);
    if (!m) [[unlikely]] return rt_Map_get_slow(self, nullptr, k);
    McjMapImpl* imp = m->impl;
    if (imp->mode == MapMode::IDENTITY) {
        McjGcKeep _km(m), _kk(k);
        if (auto r = imp->try_get_identity_lockfree(k); r.ok) [[likely]] return r.val;
        return rt_Map_get_slow(self, m, k);
    }
    if (!imp->synchronized_ops) [[likely]] {
        if (imp->mode == MapMode::HASH && imp->is_concurrent) {
            McjGcKeep _km(m);
            return imp->sharded_get_val(k);
        }
        if (static_cast<uint8_t>(imp->mode) > 1u || imp->access_order) {
            McjGcKeep _km(m);
            if (imp->mode == MapMode::TREE && imp->tree) {
                if (!imp->comparator && !k) [[unlikely]] mcj_throw_npe();
                McjGcKeep _kk(k);
                auto* n = imp->tree->entries.find(k, imp->mod_count);
                return n ? n->val : nullptr;
            }
            return imp->get_val_access(k);
        }
        if (!imp->allow_null_key && !k) [[unlikely]] mcj_throw_npe();
        if (imp->flat_len == 0u) return nullptr;
        McjGcKeep _km(m);
        return imp->get_flat_hash_nonempty(k);
    }
    return rt_Map_get_slow(self, m, k);
}
[[gnu::noinline]] static McjObj* rt_Map_get_identity_retry(McjMapBase* m, McjObj* k) {
    McjGcKeep _km(m), _kk(k);
    if (auto r = m->impl->try_get_identity_lockfree(k); r.ok) [[likely]] return r.val;
    return rt_Map_get_slow(m, m, k);
}
[[gnu::noinline]] static McjObj* rt_Map_get_identity(McjMapBase* m, const McjMapImpl* imp, McjObj* k) {
    McjGcKeep _km(m);
    McjObj* v = nullptr;
    const uint8_t st = imp->try_identity_lookup_once(k, v);
    if (st == 1u) return v;
    if (st == 0u) [[likely]] return nullptr;
    return rt_Map_get_identity_retry(m, k);
}
[[gnu::noinline]] static McjObj* rt_Map_get_chm(McjMapBase* m, const McjMapImpl* imp, McjObj* k) {
    McjGcKeep _km(m);
    return imp->sharded_get_val(k);
}
McjObj* rt_Map_get(McjObj* self, McjObj* k) {
    if (!self) [[unlikely]] mcj_throw_npe();
    if (self->klass->cls_id < MCJ_CID_USER_BASE) [[likely]] {
        auto* m = static_cast<McjMapBase*>(self);
        const McjMapImpl* imp = m->impl;
        const uint8_t mode = static_cast<uint8_t>(imp->mode);
        if (mode <= 1u && !imp->synchronized_ops && !imp->is_concurrent && !imp->access_order) [[likely]] {
            if (k != nullptr) [[likely]] {
                if (imp->flat_len == 0u) return nullptr;
                if (k->klass->cls_id == MCJ_CID_STRING) {
                    auto* ks = static_cast<McjString*>(k);
                    if (ks->data.hash_ready()) [[likely]] {
                        uint32_t h = static_cast<uint32_t>(__atomic_load_n(&ks->cached_hash, __ATOMIC_RELAXED));
                        h ^= h >> 16;
                        return rt_Map_get_flat_str(m, ks, h);
                    }
                }
                return rt_Map_get_flat_obj(m, k);
            }
        } else if (imp->mode == MapMode::IDENTITY) {
            if (__atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) return nullptr;
            return rt_Map_get_identity(m, imp, k);
        } else if (mode == 0u && imp->is_concurrent && !imp->synchronized_ops) {
            if (!k) [[unlikely]] mcj_throw_npe();
            if (!imp->load_shards()) return nullptr;
            return rt_Map_get_chm(m, imp, k);
        }
    }
    return rt_Map_get_other(self, k);
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_slow(McjObj* self, McjMapBase* m, McjObj* k, McjObj* def) {
    McjGcKeep _kd(def);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "getOrDefault", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = def; return fn(self, a, 2).r;
        }
        McjGcKeep _ks(self), _kk(k);
        McjObj* v = rt_Map_get(self, k);
        return (v != nullptr || rt_Map_containsKey(self, k)) ? v : def;
    }
    MCJ_MAP_LOCK(m);
    bool found = false;
    McjObj* v = m->impl->get_val_access(k, &found);
    return found ? v : def;
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_flat_str_probe(McjMapBase* m, McjString* ks, uint32_t h,
                                                                    McjObj* def) {
    McjGcKeep _km(m), _kk(ks), _kd(def);
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    const uint32_t cap = imp->flat_cap;
    const auto* end = tbl + cap;
    const auto* sl = tbl + (h & (cap - 1u));
    for (uint32_t probe = 0; probe < cap; ++probe) {
        uint8_t st = sl->state;
        if (st == 0u) return def;
        if (st == 1u && sl->hash == h) {
            McjObj* sk = sl->key;
            if (sk == ks) return sl->val;
            if (sk) {
                if (sk->klass->cls_id == MCJ_CID_STRING) [[likely]] {
                    if (static_cast<const McjString*>(sk)->data == ks->data) return sl->val;
                } else {
                    const auto* hit = imp->flat_find_slot_nonident_nonnull(ks, h);
                    return hit ? hit->val : def;
                }
            }
        }
        if (++sl == end) [[unlikely]] sl = tbl;
    }
    return def;
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_flat_str(McjMapBase* m, McjString* ks, uint32_t h, McjObj* def) {
    {
        McjGcKeep _km(m);
        const McjMapImpl* imp = m->impl;
        const auto* sl = imp->flat_slots + (h & (imp->flat_cap - 1u));
        uint8_t st = sl->state;
        if (st == 0u) return def;
        if (st == 1u && sl->hash == h && sl->key == ks) return sl->val;
    }
    return rt_Map_getOrDefault_flat_str_probe(m, ks, h, def);
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_flat_obj(McjMapBase* m, McjObj* k, McjObj* def) {
    McjGcKeep _km(m), _kk(k), _kd(def);
    uint32_t h = static_cast<uint32_t>(k->j_hashCode());
    h ^= h >> 16;
    const McjMapImpl* imp = m->impl;
    const auto* tbl = imp->flat_slots;
    if (!tbl || imp->flat_len == 0u) [[unlikely]] return def;
    const auto* sl = tbl + (h & (imp->flat_cap - 1u));
    uint8_t st = sl->state;
    if (st == 0u) return def;
    if (st == 1u && sl->hash == h && sl->key == k) return sl->val;
    const auto* hit = imp->flat_find_slot_nonident_nonnull(k, h);
    return hit ? hit->val : def;
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_other(McjObj* self, McjObj* k, McjObj* def) {
    auto* m = as_map_base(self);
    if (!m) [[unlikely]] return rt_Map_getOrDefault_slow(self, nullptr, k, def);
    McjMapImpl* imp = m->impl;
    if (imp->mode == MapMode::IDENTITY) {
        McjGcKeep _km(m), _kk(k), _kd(def);
        if (auto r = imp->try_get_identity_lockfree(k); r.ok) [[likely]] return r.found ? r.val : def;
        return rt_Map_getOrDefault_slow(self, m, k, def);
    }
    if (!imp->synchronized_ops) [[likely]] {
        if (imp->mode == MapMode::HASH && imp->is_concurrent) {
            McjGcKeep _km(m), _kd(def);
            McjObj* v = imp->sharded_get_val(k);
            return v ? v : def;
        }
        if (static_cast<uint8_t>(imp->mode) > 1u || imp->access_order) {
            McjGcKeep _km(m), _kd(def);
            if (imp->mode == MapMode::TREE && imp->tree) {
                if (!imp->comparator && !k) [[unlikely]] mcj_throw_npe();
                McjGcKeep _kk(k);
                auto* n = imp->tree->entries.find(k, imp->mod_count);
                return n ? n->val : def;
            }
            bool found = false;
            McjObj* v = imp->get_val_access(k, &found);
            return found ? v : def;
        }
        if (!imp->allow_null_key && !k) [[unlikely]] mcj_throw_npe();
        if (imp->flat_len == 0u) return def;
        McjGcKeep _km(m), _kd(def);
        bool found = false;
        McjObj* v = imp->get_flat_hash_nonempty(k, &found);
        return found ? v : def;
    }
    return rt_Map_getOrDefault_slow(self, m, k, def);
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_identity_retry(McjMapBase* m, McjObj* k, McjObj* def) {
    McjGcKeep _km(m), _kk(k), _kd(def);
    if (auto r = m->impl->try_get_identity_lockfree(k); r.ok) [[likely]] return r.found ? r.val : def;
    return rt_Map_getOrDefault_slow(m, m, k, def);
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_identity(McjMapBase* m, const McjMapImpl* imp, McjObj* k, McjObj* def) {
    McjGcKeep _km(m);
    McjObj* v = nullptr;
    const uint8_t st = imp->try_identity_lookup_once(k, v);
    if (st == 1u) return v;
    if (st == 0u) [[likely]] return def;
    return rt_Map_getOrDefault_identity_retry(m, k, def);
}
[[gnu::noinline]] static McjObj* rt_Map_getOrDefault_chm(McjMapBase* m, const McjMapImpl* imp, McjObj* k, McjObj* def) {
    McjGcKeep _km(m), _kd(def);
    McjObj* v = imp->sharded_get_val(k);
    return v ? v : def;
}
McjObj* rt_Map_getOrDefault(McjObj* self, McjObj* k, McjObj* def) {
    if (!self) [[unlikely]] mcj_throw_npe();
    if (self->klass->cls_id < MCJ_CID_USER_BASE) [[likely]] {
        auto* m = static_cast<McjMapBase*>(self);
        const McjMapImpl* imp = m->impl;
        const uint8_t mode = static_cast<uint8_t>(imp->mode);
        if (mode <= 1u && !imp->synchronized_ops && !imp->is_concurrent && !imp->access_order) [[likely]] {
            if (k != nullptr) [[likely]] {
                if (imp->flat_len == 0u) return def;
                if (k->klass->cls_id == MCJ_CID_STRING) {
                    auto* ks = static_cast<McjString*>(k);
                    if (ks->data.hash_ready()) [[likely]] {
                        uint32_t h = static_cast<uint32_t>(__atomic_load_n(&ks->cached_hash, __ATOMIC_RELAXED));
                        h ^= h >> 16;
                        return rt_Map_getOrDefault_flat_str(m, ks, h, def);
                    }
                }
                return rt_Map_getOrDefault_flat_obj(m, k, def);
            }
        } else if (imp->mode == MapMode::IDENTITY) {
            if (__atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) == 0u) return def;
            return rt_Map_getOrDefault_identity(m, imp, k, def);
        } else if (mode == 0u && imp->is_concurrent && !imp->synchronized_ops) {
            if (!k) [[unlikely]] mcj_throw_npe();
            if (!imp->load_shards()) return def;
            return rt_Map_getOrDefault_chm(m, imp, k, def);
        }
    }
    return rt_Map_getOrDefault_other(self, k, def);
}
static inline void linked_maybe_remove_eldest(McjMapBase* m, McjObj* old) {
    if (m->klass == &MCJ_CLS_java_util_LinkedHashMap ||
        !m->klass || !m->klass->hooks || !m->klass->hooks->j_removeEldestEntry) {
        return;
    }
    if (!m->impl || m->impl->linked.head < 0 || !m->impl->flat_slots) return;
    int32_t hidx = m->impl->linked.head;
    McjObj* fk = m->impl->flat_slots[hidx].key;
    McjObj* fv = m->impl->flat_slots[hidx].val;
    McjGcKeep _mcj_km(m), _mcj_kold(old), _mcj_kfk(fk), _mcj_kfv(fv);
    uint32_t mod_before = m->impl->mod_count;
    auto* eldest = mcj_alloc<McjMapEntryObj>(fk, fv, m);
    if (m->j_removeEldestEntry(eldest)) {
        if (m->impl->mod_count == mod_before && m->impl->linked.head == hidx) {
            m->impl->flat_remove_slot(static_cast<uint32_t>(hidx));
        } else {
            m->impl->remove_key(fk);
        }
    }
}
[[gnu::noinline]] static McjObj* rt_Map_put_slow(McjObj* self, McjMapBase* m, McjObj* k, McjObj* v) {
    if (!m) return dyn_map_call2(self, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", k, v).r;
    McjMapImpl* imp = m->impl;
    McjGcKeep _km(m);
    if (!imp->synchronized_ops) {
        if (imp->mode != MapMode::LINKED) return imp->put(k, v);
        bool existed = false;
        McjObj* old = imp->put(k, v, &existed);
        if (!existed) linked_maybe_remove_eldest(m, old);
        return old;
    }
    if (imp->mode == MapMode::IDENTITY && !imp->unmodifiable) [[likely]] {
        McjMapImpl::IdentLockGuard lk(imp);
        McjGcKeep _kk(k), _kv(v);
        return imp->put_identity(k, v, nullptr, false);
    }
    MapSyncLock lk(imp);
    if (imp->mode != MapMode::LINKED) [[likely]] {
        return imp->put(k, v);
    }
    bool existed = false;
    McjObj* old = imp->put(k, v, &existed);
    if (!existed) linked_maybe_remove_eldest(m, old);
    return old;
}
McjObj* rt_Map_put(McjObj* self, McjObj* k, McjObj* v) {
    if (!self) [[unlikely]] mcj_throw_npe();
    auto* m = as_map_base(self);
    if (m) [[likely]] {
        McjMapImpl* imp = m->impl;
        if (!imp->synchronized_ops && imp->mode == MapMode::HASH && !imp->unmodifiable) [[likely]] {
            McjGcKeep _km(m), _kk(k), _kv(v);
            if (imp->is_concurrent) {
                if (!k || !v) [[unlikely]] mcj_throw_npe();
                return imp->sharded_put(k, v, false);
            }
            if (!imp->allow_null_key && !k) [[unlikely]] mcj_throw_npe();
            if (!imp->allow_null_val && !v) [[unlikely]] mcj_throw_npe();
            return imp->put_flat_impl<false>(k, v, nullptr, false);
        }
    }
    return rt_Map_put_slow(self, m, k, v);
}
[[gnu::noinline]] static McjObj* rt_Map_putIfAbsent_slow(McjObj* self, McjMapBase* m, McjObj* k, McjObj* v) {
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "putIfAbsent", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = v; return fn(self, a, 2).r;
        }
        McjObj* cur = rt_Map_get(self, k);
        if (cur == nullptr) cur = rt_Map_put(self, k, v);
        return cur;
    }
    if (m->impl->mode == MapMode::IDENTITY && !m->impl->unmodifiable &&
        m->impl->synchronized_ops && (m->impl->allow_null_val || v != nullptr)) {
        McjGcKeep _km(m), _kk(k), _kv(v);
        if (auto r = m->impl->try_get_identity_lockfree(k); r.ok && r.found && r.val != nullptr) return r.val;
    }
    MCJ_MAP_LOCK(m);
    return m->impl->put(k, v, nullptr, /*only_if_absent_or_null=*/true);
}
McjObj* rt_Map_putIfAbsent(McjObj* self, McjObj* k, McjObj* v) {
    if (!self) [[unlikely]] mcj_throw_npe();
    auto* m = as_map_base(self);
    if (m) [[likely]] {
        McjMapImpl* imp = m->impl;
        if (!imp->synchronized_ops && imp->mode == MapMode::HASH && !imp->unmodifiable) [[likely]] {
            McjGcKeep _km(m), _kk(k), _kv(v);
            if (imp->is_concurrent) {
                if (!k || !v) [[unlikely]] mcj_throw_npe();
                return imp->sharded_put(k, v, /*only_if_absent=*/true);
            }
            if (!imp->allow_null_key && !k) [[unlikely]] mcj_throw_npe();
            if (!imp->allow_null_val && !v) [[unlikely]] mcj_throw_npe();
            return imp->put_flat_impl<false>(k, v, nullptr, /*only_if_absent_or_null=*/true);
        }
    }
    return rt_Map_putIfAbsent_slow(self, m, k, v);
}
static void map_put_all(McjObj* self, McjObj* other, bool evict, bool raw_src) {
    mcj_check_null(self);
    mcj_check_null(other);
    auto* m = as_map_base(self);
    auto* om = as_map_base(other);
    McjTrampolineFn other_es_fn = (om && !raw_src) ? map_entry_set_override(other) : nullptr;
    if (m && om && !other_es_fn) {
        if (m == om) {
            MCJ_MAP_LOCK(m);
            std::vector<std::pair<McjObj*, McjObj*>> snap;
            snap.reserve(om->impl->size());
            om->impl->for_each_kv([&](McjObj* k, McjObj* v) { snap.emplace_back(k, v); });
            for (const auto& kv : snap) {
                bool existed = false;
                McjObj* old = m->impl->put(kv.first, kv.second, &existed);
                if (evict && !existed && m->impl->is_linked()) linked_maybe_remove_eldest(m, old);
            }
        } else if (om->impl->synchronized_ops || om->impl->is_sharded()) {
            // Snapshot source into a GC-traced buffer before locking dst (avoids lock-order deadlock & UAF on flat_rehash).
            McjGcKeep _ko(om);
            size_t est = 0;
            {
                MapSyncLock olk(om->impl, false);
                if (om->impl->synchronized_ops) olk.lock();
                est = om->impl->size();
            }
            GcObjBuf snap;
            if (est > 0u) snap.reserve_exact(est * 2u);
            {
                MapSyncLock olk(om->impl, false);
                if (om->impl->synchronized_ops) olk.lock();
                size_t n = om->impl->size();
                if (n * 2u > snap.capacity()) snap.reserve_exact(n * 2u);
                om->impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                    snap.push_back(k);
                    snap.push_back(v);
                });
            }
            McjGcKeep _ksnap(snap.array());
            MCJ_MAP_LOCK(m);
            if (!m->impl->unmodifiable && !m->impl->is_sharded() && m->impl->is_flat() &&
                m->impl->flat_len == 0u && (!evict || !m->impl->is_linked())) {
                size_t n = snap.size() >> 1;
                if (n > 0u) {
                    uint64_t want = (static_cast<uint64_t>(n) * 4u + 2u) / 3u;
                    m->impl->reserve(static_cast<int32_t>(std::min<uint64_t>(want, 65536u)));
                }
            }
            for (size_t i = 0; i + 1 < snap.size(); i += 2) {
                bool existed = false;
                McjObj* old = m->impl->put(snap[i], snap[i + 1], &existed);
                if (evict && !existed && m->impl->is_linked()) linked_maybe_remove_eldest(m, old);
            }
        } else {
            MCJ_MAP_LOCK(m);
            McjGcKeep _ko(om);
            if (!m->impl->unmodifiable && !m->impl->is_sharded() && m->impl->is_flat() &&
                m->impl->flat_len == 0u && (!evict || !m->impl->is_linked())) {
                size_t n = om->impl->size();
                if (n > 0u) {
                    uint64_t want = (static_cast<uint64_t>(n) * 4u + 2u) / 3u;
                    m->impl->reserve(static_cast<int32_t>(std::min<uint64_t>(want, 65536u)));
                }
            }
            om->impl->for_each_kv([&](McjObj* k, McjObj* v) {
                bool existed = false;
                McjObj* old = m->impl->put(k, v, &existed);
                if (evict && !existed && m->impl->is_linked()) linked_maybe_remove_eldest(m, old);
            });
        }
        return;
    }
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "putAll", "(Ljava/util/Map;)V")) {
            McjSlot a[1]; a[0].r = other; fn(self, a, 1); return;
        }
    }
    McjGcKeep _ks(self), _ko(other);
    McjObj* es = other_es_fn ? other_es_fn(other, nullptr, 0).r : rt_Map_entrySet(other);
    if (!es) mcj_throw_npe();
    McjGcKeep _kes(es);
    McjObj* it = es->j_iterator();
    if (!it) mcj_throw_npe();
    McjGcKeep _kit(it);
    auto put_kv = [&](McjObj* k, McjObj* v) {
        McjGcKeep _kk(k), _kv(v);
        if (m && !evict) {
            MCJ_MAP_LOCK(m);
            m->impl->put(k, v);
        } else {
            rt_Map_put(self, k, v);
        }
    };
    if (self == other) {
        // Snapshot when an overriding entrySet() may return a live view of self (e.g. super.entrySet()).
        GcObjBuf snap;
        while (true) {
            McjGcKeep _ksnap(snap.array());
            if (!it->j_hasNext()) break;
            McjObj* e = it->j_next();
            McjGcKeep _ke(e);
            McjObj* k = rt_MapEntry_getKey(e);
            McjGcKeep _kk(k);
            McjObj* v = rt_MapEntry_getValue(e);
            McjGcKeep _kv(v);
            snap.push_back(k);
            snap.push_back(v);
        }
        McjGcKeep _ksnap(snap.array());
        for (size_t i = 0; i + 1 < snap.size(); i += 2) {
            put_kv(snap[i], snap[i + 1]);
        }
        return;
    }
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        McjGcKeep _ke(e);
        McjObj* k = rt_MapEntry_getKey(e);
        McjGcKeep _kk(k);
        McjObj* v = rt_MapEntry_getValue(e);
        put_kv(k, v);
    }
}
void rt_Map_putAll(McjObj* self, McjObj* other) { map_put_all(self, other, true); }
extern "C" void mcj_map_put_all_noevict(McjObj* self, McjObj* other) { map_put_all(self, other, false, /*raw_src=*/true); }
McjObj* rt_Map_remove(McjObj* self, McjObj* k) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) return dyn_map_call1(self, "remove", "(Ljava/lang/Object;)Ljava/lang/Object;", k).r;
    McjMapImpl* imp = m->impl;
    if (!imp->synchronized_ops) [[likely]] {
        McjGcKeep _km(m);
        return imp->remove_key(k);
    }
    MCJ_MAP_LOCK(m);
    return imp->remove_key(k);
}
int32_t rt_Map_remove_KV(McjObj* self, McjObj* k, McjObj* v) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "remove", "(Ljava/lang/Object;Ljava/lang/Object;)Z")) {
            McjSlot a[2]; a[0].r = k; a[1].r = v; return fn(self, a, 2).i != 0 ? 1 : 0;
        }
        McjObj* cur = rt_Map_get(self, k);
        if (!java_eq(cur, v) || (cur == nullptr && !rt_Map_containsKey(self, k))) return 0;
        rt_Map_remove(self, k);
        return 1;
    }
    MCJ_MAP_LOCK(m);
    return m->impl->remove_if_eq(k, v) ? 1 : 0;
}
McjObj* rt_Map_replace_KV(McjObj* self, McjObj* k, McjObj* v) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "replace", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = v; return fn(self, a, 2).r;
        }
        McjObj* cur = rt_Map_get(self, k);
        if (cur != nullptr || rt_Map_containsKey(self, k)) cur = rt_Map_put(self, k, v);
        return cur;
    }
    MCJ_MAP_LOCK(m);
    McjObj* old = nullptr;
    if (!m->impl->set_existing(k, v, &old, /*check_null_val=*/true, /*record_access=*/true)) return nullptr;
    return old;
}
int32_t rt_Map_replace_KVV(McjObj* self, McjObj* k, McjObj* old_v, McjObj* new_v) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "replace", "(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;)Z")) {
            McjSlot a[3]; a[0].r = k; a[1].r = old_v; a[2].r = new_v; return fn(self, a, 3).i != 0 ? 1 : 0;
        }
        McjObj* cur = rt_Map_get(self, k);
        if (!java_eq(cur, old_v) || (cur == nullptr && !rt_Map_containsKey(self, k))) return 0;
        rt_Map_put(self, k, new_v);
        return 1;
    }
    MCJ_MAP_LOCK(m);
    return m->impl->replace_if_eq(k, old_v, new_v, /*record_access=*/true) ? 1 : 0;
}
McjObj* rt_Map_computeIfAbsent(McjObj* self, McjObj* k, McjObj* fn) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(fn);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "computeIfAbsent", "(Ljava/lang/Object;Ljava/util/function/Function;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = fn; return ufn(self, a, 2).r;
        }
        McjObj* v = rt_Map_get(self, k);
        if (v != nullptr) return v;
        McjObj* nv = fn->j_apply(k);
        if (nv != nullptr) rt_Map_put(self, k, nv);
        return nv;
    }
    if (m->impl->is_sharded() && !m->impl->unmodifiable && !m->impl->synchronized_ops) {
        if (!k) [[unlikely]] mcj_throw_npe();
        McjGcKeep _kk(k);
        if (McjObj* cur = m->impl->sharded_get_val(k); cur != nullptr) return cur;
        ConcurrentKeyGuard kg(m->impl, k);
        if (McjObj* cur = m->impl->sharded_get_val(k); cur != nullptr) return cur;
        McjObj* nv = fn->j_apply(k);
        if (nv != nullptr) {
            McjGcKeep _knv(nv);
            if (McjObj* prev = m->impl->sharded_put(k, nv, /*only_if_absent=*/true); prev != nullptr) {
                return prev;
            }
        }
        return nv;
    }
    if (m->impl->is_concurrent) {
        if (!m->impl->allow_null_key && !k) mcj_throw_npe();
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            McjObj* cur = m->impl->get_val(k);
            if (cur != nullptr) return cur;
        }
        ConcurrentKeyGuard kg(m->impl, k);
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            McjObj* cur = m->impl->get_val(k);
            if (cur != nullptr) return cur;
        }
        McjObj* nv = fn->j_apply(k);
        if (nv != nullptr) {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            McjObj* prev = m->impl->put(k, nv, nullptr, /*only_if_absent_or_null=*/true);
            if (prev != nullptr) return prev;
        }
        return nv;
    }
    MCJ_MAP_LOCK(m);
    McjObj* cur = m->impl->get_val(k);
    if (cur != nullptr) return cur;
    McjObj* nv = fn->j_apply(k);
    if (nv != nullptr) m->impl->put(k, nv);
    return nv;
}
McjObj* rt_Map_merge(McjObj* self, McjObj* k, McjObj* v, McjObj* fn) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(v);
    mcj_check_null(fn);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "merge", "(Ljava/lang/Object;Ljava/lang/Object;Ljava/util/function/BiFunction;)Ljava/lang/Object;")) {
            McjSlot a[3]; a[0].r = k; a[1].r = v; a[2].r = fn; return ufn(self, a, 3).r;
        }
        McjObj* old = rt_Map_get(self, k);
        McjObj* nv = old ? fn->j_biApply(old, v) : v;
        if (!nv) rt_Map_remove(self, k);
        else rt_Map_put(self, k, nv);
        return nv;
    }
    if (m->impl->is_concurrent) {
        if (!m->impl->allow_null_key && !k) mcj_throw_npe();
        ConcurrentKeyGuard kg(m->impl, k);
        McjObj* old = nullptr;
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            old = m->impl->put(k, v, nullptr, /*only_if_absent_or_null=*/true);
            if (!old) return v;
        }
        McjObj* nv = fn->j_biApply(old, v);
        MapSyncLock lk(m->impl, false);
        if (m->impl->synchronized_ops) lk.lock();
        if (!nv) m->impl->remove_key(k);
        else m->impl->put(k, nv);
        return nv;
    }
    MCJ_MAP_LOCK(m);
    McjObj* old = m->impl->put(k, v, nullptr, /*only_if_absent_or_null=*/true);
    if (!old) return v;
    McjObj* nv = fn->j_biApply(old, v);
    if (!nv) m->impl->remove_key(k);
    else m->impl->put(k, nv);
    return nv;
}
void rt_Map_forEach(McjObj* self, McjObj* bi_consumer) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(bi_consumer);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "forEach", "(Ljava/util/function/BiConsumer;)V")) {
            McjSlot a[1]; a[0].r = bi_consumer; ufn(self, a, 1); return;
        }
        McjObj* it = rt_Map_entrySet(self)->j_iterator();
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            bi_consumer->j_biAccept(rt_MapEntry_getKey(e), rt_MapEntry_getValue(e));
        }
        return;
    }
    if (m->impl->is_concurrent) {
        size_t est = 0;
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            est = m->impl->size();
        }
        GcObjBuf snap;
        if (est > 0u) snap.reserve_exact(est * 2u);
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            size_t n = m->impl->size();
            if (n * 2u > snap.capacity()) snap.reserve_exact(n * 2u);
            m->impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                snap.push_back(k);
                snap.push_back(v);
            });
        }
        McjGcKeep _ksnap(snap.array());
        for (size_t i = 0; i + 1 < snap.size(); i += 2) {
            bi_consumer->j_biAccept(snap[i], snap[i + 1]);
        }
        return;
    }
    MCJ_MAP_LOCK(m);
    m->impl->for_each_kv([&](McjObj* k, McjObj* v) { bi_consumer->j_biAccept(k, v); });
}
void rt_Map_clear(McjObj* self) {
    mcj_check_null(self);
    if (self == mcj_collections_empty_map()) return;
    auto* m = as_map_base(self);
    if (!m) { dyn_map_call0(self, "clear", "()V"); return; }
    MCJ_MAP_LOCK(m);
    m->impl->clear();
}
McjObj* rt_Map_keySet(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "keySet", "()Ljava/util/Set;")) {
            return fn(self, nullptr, 0).r;
        }
        McjGcKeep _ks(self);
        McjObj* es = rt_Map_entrySet(self);
        McjGcKeep _kes(es);
        McjObj* out = mcj_new_LinkedHashSet();
        McjGcKeep _ko(out);
        McjObj* it = es->j_iterator();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            rt_Collection_add(out, rt_MapEntry_getKey(e));
        }
        return out;
    }
    if (m == mcj_collections_empty_map()) return mcj_collections_empty_set();
    return mcj_alloc_map_view_fast<McjMapKeySetObj>(m);
}
McjObj* rt_Map_values(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto fn = find_user_method_rec(self->klass, "values", "()Ljava/util/Collection;")) {
            return fn(self, nullptr, 0).r;
        }
        McjGcKeep _ks(self);
        McjObj* es = rt_Map_entrySet(self);
        McjGcKeep _kes(es);
        McjObj* out = mcj_new_ArrayList();
        McjGcKeep _ko(out);
        McjObj* it = es->j_iterator();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            rt_Collection_add(out, rt_MapEntry_getValue(e));
        }
        return out;
    }
    return mcj_alloc_map_view_fast<McjMapValuesObj>(m);
}
McjObj* rt_Map_entrySet(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) return dyn_map_call0(self, "entrySet", "()Ljava/util/Set;").r;
    if (m == mcj_collections_empty_map()) return mcj_collections_empty_set();
    return mcj_alloc_map_view_fast<McjMapEntrySetObj>(m);
}
static McjObj* map_view_iter_stack(McjObj* self, const char* mname, const char* mdesc,
                                   McjObj* (*view_fn)(McjObj*), McjFastIter::Kind flat_k,
                                   McjFastIter::Kind tree_k, void* buf) {
    mcj_check_null(self);
    if (self->klass->cls_id >= MCJ_CID_USER_BASE) {
        McjGcKeep _ks(self);
        McjObj* view = nullptr;
        if (auto fn = find_user_method_rec(self->klass, mname, mdesc)) {
            view = fn(self, nullptr, 0).r;
        } else {
            view = view_fn(self);
        }
        McjGcKeep _kv(view);
        return mcj_check_null(view)->j_iterator();
    }
    if (auto* m = as_map_base(self)) {
        if (McjObj* it = map_iter_stack_impl(m, flat_k, tree_k, false, false, buf)) {
            return it;
        }
    }
    McjGcKeep _ks(self);
    McjObj* view = view_fn(self);
    McjGcKeep _kv(view);
    return mcj_check_null(view)->j_iterator();
}
McjObj* rt_Map_key_iterator_stack(McjObj* self, void* buf) {
    return map_view_iter_stack(self, "keySet", "()Ljava/util/Set;", rt_Map_keySet,
                               McjFastIter::Kind::FLAT_KEYS, McjFastIter::Kind::TREE_KEYS, buf);
}
McjObj* rt_Map_value_iterator_stack(McjObj* self, void* buf) {
    return map_view_iter_stack(self, "values", "()Ljava/util/Collection;", rt_Map_values,
                               McjFastIter::Kind::FLAT_VALS, McjFastIter::Kind::TREE_VALS, buf);
}
McjObj* rt_Map_entry_iterator_stack(McjObj* self, void* buf) {
    return map_view_iter_stack(self, "entrySet", "()Ljava/util/Set;", rt_Map_entrySet,
                               McjFastIter::Kind::FLAT_ENTRIES, McjFastIter::Kind::TREE_ENTRIES, buf);
}
McjObj* rt_Map_firstKey(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) mcj_throw_nsee();
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        if (!m->impl->tree_first(&k, nullptr)) mcj_throw_nsee();
        return k;
    }
    uint32_t i = m->impl->flat_begin();
    if (i >= m->impl->flat_cap) mcj_throw_nsee();
    return m->impl->flat_slots[i].key;
}
McjObj* rt_Map_lastKey(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) mcj_throw_nsee();
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        if (!m->impl->tree_last(&k, nullptr)) mcj_throw_nsee();
        return k;
    }
    uint32_t i = m->impl->flat_rbegin();
    if (i >= m->impl->flat_cap) mcj_throw_nsee();
    return m->impl->flat_slots[i].key;
}
McjObj* rt_Map_ceilingKey(McjObj* self, McjObj* k) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->mode == MapMode::TREE) {
        McjObj* out = nullptr;
        return m->impl->tree_nav(k, 0, &out, nullptr) ? out : nullptr;
    }
    McjObj* res = nullptr;
    m->impl->any_kv([&](McjObj* kk, McjObj*) {
        if (cmp_objs(kk, k, m->impl->comparator) >= 0) { res = kk; return true; }
        return false;
    });
    return res;
}
McjObj* rt_Map_higherKey(McjObj* self, McjObj* k) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->mode == MapMode::TREE) {
        McjObj* out = nullptr;
        return m->impl->tree_nav(k, 1, &out, nullptr) ? out : nullptr;
    }
    McjObj* res = nullptr;
    m->impl->any_kv([&](McjObj* kk, McjObj*) {
        if (cmp_objs(kk, k, m->impl->comparator) > 0) { res = kk; return true; }
        return false;
    });
    return res;
}
McjObj* rt_Map_floorKey(McjObj* self, McjObj* k) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->mode == MapMode::TREE) {
        McjObj* out = nullptr;
        return m->impl->tree_nav(k, 2, &out, nullptr) ? out : nullptr;
    }
    McjObj* best = nullptr;
    m->impl->any_kv([&](McjObj* kk, McjObj*) {
        if (cmp_objs(kk, k, m->impl->comparator) <= 0) { best = kk; return false; }
        return true;
    });
    return best;
}
McjObj* rt_Map_lowerKey(McjObj* self, McjObj* k) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->mode == MapMode::TREE) {
        McjObj* out = nullptr;
        return m->impl->tree_nav(k, 3, &out, nullptr) ? out : nullptr;
    }
    McjObj* best = nullptr;
    m->impl->any_kv([&](McjObj* kk, McjObj*) {
        if (cmp_objs(kk, k, m->impl->comparator) < 0) { best = kk; return false; }
        return true;
    });
    return best;
}
McjObj* rt_Map_firstEntry(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) return nullptr;
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        McjObj* v = nullptr;
        if (!m->impl->tree_first(&k, &v)) return nullptr;
        return mcj_alloc<McjMapEntryObj>(k, v, m);
    }
    uint32_t i = m->impl->flat_begin();
    if (i >= m->impl->flat_cap) return nullptr;
    return mcj_alloc<McjMapEntryObj>(m->impl->flat_slots[i].key, m->impl->flat_slots[i].val, m);
}
McjObj* rt_Map_lastEntry(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) return nullptr;
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        McjObj* v = nullptr;
        if (!m->impl->tree_last(&k, &v)) return nullptr;
        return mcj_alloc<McjMapEntryObj>(k, v, m);
    }
    uint32_t i = m->impl->flat_rbegin();
    if (i >= m->impl->flat_cap) return nullptr;
    return mcj_alloc<McjMapEntryObj>(m->impl->flat_slots[i].key, m->impl->flat_slots[i].val, m);
}
McjObj* rt_Map_pollFirstEntry(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) return nullptr;
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        McjObj* v = nullptr;
        if (m->impl->tree) {
            auto* n = m->impl->tree->entries.begin();
            if (!n) return nullptr;
            k = n->key;
            v = n->val;
            McjGcKeep _mcj_kk(k), _mcj_kv(v);
            m->impl->remove_tree_iter(n);
            return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
        }
        if (!m->impl->flat_slots || m->impl->flat_len == 0u) return nullptr;
        k = m->impl->tree_slots()[0].key;
        v = m->impl->tree_slots()[0].val;
        McjGcKeep _mcj_kk(k), _mcj_kv(v);
        m->impl->tree_remove_at(0u);
        return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
    }
    uint32_t i = m->impl->flat_begin();
    if (i >= m->impl->flat_cap) return nullptr;
    McjObj* k = m->impl->flat_slots[i].key;
    McjObj* v = m->impl->flat_slots[i].val;
    McjGcKeep _mcj_kk(k), _mcj_kv(v);
    m->impl->flat_remove_slot(i);
    return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
}
McjObj* rt_Map_pollLastEntry(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    MCJ_MAP_LOCK(m);
    if (m->impl->empty()) return nullptr;
    if (!m->impl->is_flat()) {
        McjObj* k = nullptr;
        McjObj* v = nullptr;
        if (m->impl->tree) {
            auto* n = m->impl->tree->entries.last();
            if (!n) return nullptr;
            k = n->key;
            v = n->val;
            McjGcKeep _mcj_kk(k), _mcj_kv(v);
            m->impl->remove_tree_iter(n);
            return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
        }
        if (!m->impl->flat_slots || m->impl->flat_len == 0u) return nullptr;
        uint32_t last = m->impl->flat_len - 1u;
        k = m->impl->tree_slots()[last].key;
        v = m->impl->tree_slots()[last].val;
        McjGcKeep _mcj_kk(k), _mcj_kv(v);
        m->impl->tree_remove_at(last);
        return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
    }
    uint32_t i = m->impl->flat_rbegin();
    if (i >= m->impl->flat_cap) return nullptr;
    McjObj* k = m->impl->flat_slots[i].key;
    McjObj* v = m->impl->flat_slots[i].val;
    McjGcKeep _mcj_kk(k), _mcj_kv(v);
    m->impl->flat_remove_slot(i);
    return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
}
static McjObj* map_nav_entry(McjObj* self, McjObj* k, int tree_op) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    McjGcKeep _km(m), _kk(k);
    MCJ_MAP_LOCK(m);
    if (m->impl->mode == MapMode::TREE) {
        McjObj* fk = nullptr;
        McjObj* fv = nullptr;
        if (!m->impl->tree_nav(k, tree_op, &fk, &fv)) return nullptr;
        McjGcKeep _kfk(fk), _kfv(fv);
        return mcj_alloc<McjMapEntryObj>(fk, fv, m);
    }
    bool found = false;
    McjObj* bk = nullptr;
    McjObj* bv = nullptr;
    m->impl->any_kv([&](McjObj* kk, McjObj* vv) {
        int32_t c = cmp_objs(kk, k, m->impl->comparator);
        if (tree_op == 0) { if (c >= 0) { found = true; bk = kk; bv = vv; return true; } return false; }
        if (tree_op == 1) { if (c > 0) { found = true; bk = kk; bv = vv; return true; } return false; }
        if (tree_op == 2) { if (c <= 0) { found = true; bk = kk; bv = vv; return false; } return true; }
        if (c < 0) { found = true; bk = kk; bv = vv; return false; }
        return true;
    });
    if (!found) return nullptr;
    McjGcKeep _kbk(bk), _kbv(bv);
    return mcj_alloc<McjMapEntryObj>(bk, bv, m);
}
McjObj* rt_Map_ceilingEntry(McjObj* self, McjObj* k) { return map_nav_entry(self, k, 0); }
McjObj* rt_Map_higherEntry(McjObj* self, McjObj* k) { return map_nav_entry(self, k, 1); }
McjObj* rt_Map_floorEntry(McjObj* self, McjObj* k) { return map_nav_entry(self, k, 2); }
McjObj* rt_Map_lowerEntry(McjObj* self, McjObj* k) { return map_nav_entry(self, k, 3); }
McjObj* rt_Map_descendingMap(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    McjGcKeep _km(m);
    MCJ_MAP_LOCK(m);
    auto* out = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_TreeMap);
    McjGcKeep _kout(out);
    out->impl->comparator = m->impl->comparator
        ? rt_Comparator_reversed(m->impl->comparator)
        : rt_Comparator_reverseOrder();
    m->impl->for_each_kv([&](McjObj* k, McjObj* v) { out->impl->put(k, v); });
    return out;
}
McjObj* rt_Map_navigableKeySet(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    McjGcKeep _km(m);
    return mcj_alloc<McjMapKeySetObj>(m, &MCJ_CLS_java_util_TreeSet);
}
McjObj* rt_Map_descendingKeySet(McjObj* self) {
    McjObj* dm = rt_Map_descendingMap(self);
    McjGcKeep _kdm(dm);
    return rt_Map_navigableKeySet(dm);
}
#undef MCJ_MAP_LOCK

McjObj* rt_Map_of_0() {
    static McjMapBase* inst = nullptr;
    if (!inst) {
        inst = new McjMapBase(&MCJ_CLS_java_util_AbstractMap);
        inst->impl->unmodifiable = true;
        mcj_gc_pin_object(inst);
    }
    return inst;
}
McjObj* rt_Map_of_1(McjObj* k1, McjObj* v1) {
    mcj_check_null(k1); mcj_check_null(v1);
    auto* m = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_HashMap);
    m->impl->put(k1, v1);
    m->impl->unmodifiable = true;
    return m;
}
McjObj* rt_Map_of_2(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2) {
    mcj_check_null(k1); mcj_check_null(v1); mcj_check_null(k2); mcj_check_null(v2);
    if (java_eq(k1, k2)) mcj_throw_iae("duplicate key");
    auto* m = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_HashMap);
    m->impl->put(k1, v1);
    m->impl->put(k2, v2);
    m->impl->unmodifiable = true;
    return m;
}
McjObj* rt_Map_entry(McjObj* k, McjObj* v) {
    mcj_check_null(k); mcj_check_null(v);
    return mcj_alloc<McjMapEntryObj>(k, v, nullptr);
}
void rt_SimpleEntry_init(McjObj* self, McjObj* k, McjObj* v) {
    auto* e = static_cast<McjMapEntryObj*>(mcj_check_null(self));
    e->key = k; e->value = v;
}
McjObj* rt_MapEntry_getKey(McjObj* self) {
    mcj_check_null(self);
    if (auto* e = as_map_entry(self)) return e->key;
    return dyn_map_call0(self, "getKey", "()Ljava/lang/Object;").r;
}
McjObj* rt_MapEntry_getValue(McjObj* self) {
    mcj_check_null(self);
    if (auto* e = as_map_entry(self)) return e->value;
    return dyn_map_call0(self, "getValue", "()Ljava/lang/Object;").r;
}
McjObj* rt_MapEntry_setValue(McjObj* self, McjObj* v) {
    mcj_check_null(self);
    if (auto* e = as_map_entry(self)) {
        McjObj* old = e->value;
        e->value = v;
        if (e->owner) rt_Map_put(e->owner, e->key, v);
        return old;
    }
    return dyn_map_call1(self, "setValue", "(Ljava/lang/Object;)Ljava/lang/Object;", v).r;
}

// Properties
void rt_Properties_init(McjObj* self) { mcj_check_null(self); }
void rt_Properties_init_Props(McjObj* self, McjObj* defaults) {
    static_cast<McjMapBase*>(mcj_check_null(self))->impl->defaults = defaults;
}
McjObj* rt_Properties_getProperty(McjObj* self, McjObj* k) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    McjObj* v = rt_Map_get(m, k);
    if (v && v->klass->cls_id == MCJ_CID_STRING) return v;
    if (!v && m->impl->defaults) return rt_Properties_getProperty(m->impl->defaults, k);
    return nullptr;
}
McjObj* rt_Properties_getProperty_def(McjObj* self, McjObj* k, McjObj* def) {
    McjObj* v = rt_Properties_getProperty(self, k);
    return v ? v : def;
}
McjObj* rt_Properties_setProperty(McjObj* self, McjObj* k, McjObj* v) { return rt_Map_put(self, k, v); }
McjObj* rt_Properties_stringPropertyNames(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_LinkedHashSet);
    m->impl->for_each_kv([&](McjObj* k, McjObj* v) {
        if (k && k->klass->cls_id == MCJ_CID_STRING &&
            v && v->klass->cls_id == MCJ_CID_STRING) {
            s->backing->impl->put(k, mcj_bool_true());
        }
    });
    return s;
}
static int prop_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}
static std::u16string prop_unescape(const std::string& s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char uc = static_cast<unsigned char>(s[i]);
        if (uc == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            ++i;
            switch (n) {
                case 't': out.push_back(u'\t'); break;
                case 'r': out.push_back(u'\r'); break;
                case 'n': out.push_back(u'\n'); break;
                case 'f': out.push_back(u'\f'); break;
                case 'u': {
                    if (i + 4 <= s.size()) {
                        int d0 = prop_hex_digit(s[i]), d1 = prop_hex_digit(s[i + 1]),
                            d2 = prop_hex_digit(s[i + 2]), d3 = prop_hex_digit(s[i + 3]);
                        if (d0 >= 0 && d1 >= 0 && d2 >= 0 && d3 >= 0) {
                            out.push_back(static_cast<char16_t>((d0 << 12) | (d1 << 8) | (d2 << 4) | d3));
                            i += 4;
                            break;
                        }
                    }
                    out.push_back(u'u');
                    break;
                }
                default: out.push_back(static_cast<char16_t>(static_cast<unsigned char>(n))); break;
            }
        } else if (uc >= 0xC2 && uc <= 0xDF && i + 1 < s.size() &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80) {
            uint32_t cp = ((uc & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 2;
        } else if (uc >= 0xE0 && uc <= 0xEF && i + 2 < s.size() &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80) {
            uint32_t cp = ((uc & 0x0Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            out.push_back(static_cast<char16_t>(cp));
            i += 3;
        } else if (uc >= 0xF0 && uc <= 0xF4 && i + 3 < s.size() &&
                   (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 2]) & 0xC0) == 0x80 &&
                   (static_cast<unsigned char>(s[i + 3]) & 0xC0) == 0x80) {
            uint32_t cp = ((uc & 0x07u) << 18) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u | (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u | (cp & 0x3FFu)));
            i += 4;
        } else {
            out.push_back(static_cast<char16_t>(uc));
            ++i;
        }
    }
    return out;
}
static bool prop_has_odd_trailing_backslashes(const std::string& line) {
    size_t n = 0;
    for (size_t i = line.size(); i > 0 && line[i - 1] == '\\'; --i) ++n;
    return (n & 1u) != 0;
}
static void parse_properties_text(McjObj* self, const std::string& text) {
    McjGcKeep _ks(self);
    std::istringstream iss(text);
    std::string raw;
    std::string logical;
    bool continuing = false;
    while (std::getline(iss, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        size_t i = 0;
        while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\f')) ++i;
        if (!continuing) {
            if (i >= raw.size() || raw[i] == '#' || raw[i] == '!') continue;
            logical = raw.substr(i);
        } else {
            logical.append(raw, i, std::string::npos);
        }
        if (prop_has_odd_trailing_backslashes(logical)) {
            logical.pop_back();
            continuing = true;
            continue;
        }
        continuing = false;
        size_t k = 0;
        bool esc = false;
        while (k < logical.size()) {
            char c = logical[k];
            if (esc) { esc = false; ++k; continue; }
            if (c == '\\') { esc = true; ++k; continue; }
            if (c == '=' || c == ':' || c == ' ' || c == '\t' || c == '\f') break;
            ++k;
        }
        std::string key_raw = logical.substr(0, k);
        while (k < logical.size() && (logical[k] == ' ' || logical[k] == '\t' || logical[k] == '\f')) ++k;
        if (k < logical.size() && (logical[k] == '=' || logical[k] == ':')) ++k;
        while (k < logical.size() && (logical[k] == ' ' || logical[k] == '\t' || logical[k] == '\f')) ++k;
        std::string val_raw = logical.substr(k);
        McjObj* ks = mcj_str_from_u16(prop_unescape(key_raw));
        McjGcKeep _kk(ks);
        McjObj* vs = mcj_str_from_u16(prop_unescape(val_raw));
        rt_Map_put(self, ks, vs);
    }
}
void rt_Properties_load_IS(McjObj* self, McjObj* is) {
    mcj_check_null(self); mcj_check_null(is);
    auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
    std::string text(reinterpret_cast<const char*>(bytes->elems.data()), bytes->elems.size());
    parse_properties_text(self, text);
}
void rt_Properties_load_Rdr(McjObj* self, McjObj* rdr) {
    mcj_check_null(self); mcj_check_null(rdr);
    std::u16string u;
    int32_t c;
    while ((c = rt_Reader_read(rdr)) != -1) u.push_back(static_cast<char16_t>(c));
    parse_properties_text(self, mcj_str_from_u16(std::move(u))->to_utf8());
}
void rt_Properties_store_OS(McjObj* self, McjObj* os, McjObj* comments) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    mcj_check_null(os);
    std::ostringstream oss;
    if (comments) oss << "#" << static_cast<McjString*>(comments)->to_utf8() << "\n";
    m->impl->for_each_kv([&](McjObj* k, McjObj* v) {
        oss << mcj_obj_to_utf8(k) << "=" << mcj_obj_to_utf8(v) << "\n";
    });
    std::string out = oss.str();
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(out.size()));
    std::memcpy(arr->elems.data(), out.data(), out.size());
    rt_OutputStream_write_B(os, arr);
    rt_OutputStream_flush(os);
}

// Sets
void rt_Set_init(McjObj* self) { mcj_check_null(self); }
void rt_Set_init_I(McjObj* self, int32_t cap) {
    mcj_check_null(self);
    if (cap < 0) mcj_throw_iae("Illegal capacity");
    if (auto* s = as_set_base(self)) {
        if (s->backing && s->backing->impl) s->backing->impl->reserve(cap);
    }
}
void rt_Set_init_Col(McjObj* self, McjObj* col) { mcj_check_null(self); mcj_check_null(col); rt_Collection_addAll(self, col); }
void rt_TreeSet_init_Cmp(McjObj* self, McjObj* cmp) { static_cast<McjSetBase*>(mcj_check_null(self))->backing->impl->comparator = cmp; }
void rt_TreeSet_init_SortedSet(McjObj* self, McjObj* ss) {
    auto* dst = static_cast<McjSetBase*>(mcj_check_null(self));
    mcj_check_null(ss);
    if (auto* src = as_set_base(ss)) {
        dst->backing->impl->comparator = (src->backing->impl->mode == MapMode::TREE)
            ? src->backing->impl->comparator : nullptr;
    } else if (auto fn = find_user_method_rec(ss->klass, "comparator", "()Ljava/util/Comparator;")) {
        dst->backing->impl->comparator = fn(ss, nullptr, 0).r;
    }
    rt_Collection_addAll(self, ss);
}
McjObj* rt_SortedSet_first(McjObj* self) { return rt_Map_firstKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing); }
McjObj* rt_SortedSet_last(McjObj* self) { return rt_Map_lastKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing); }
McjObj* rt_NavSet_floor(McjObj* self, McjObj* e) { return rt_Map_floorKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing, e); }
McjObj* rt_NavSet_ceiling(McjObj* self, McjObj* e) { return rt_Map_ceilingKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing, e); }
McjObj* rt_NavSet_lower(McjObj* self, McjObj* e) { return rt_Map_lowerKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing, e); }
McjObj* rt_NavSet_higher(McjObj* self, McjObj* e) { return rt_Map_higherKey(static_cast<McjSetBase*>(mcj_check_null(self))->backing, e); }
McjObj* rt_NavSet_pollFirst(McjObj* self) {
    McjObj* e = rt_Map_pollFirstEntry(static_cast<McjSetBase*>(mcj_check_null(self))->backing);
    return e ? rt_MapEntry_getKey(e) : nullptr;
}
McjObj* rt_NavSet_pollLast(McjObj* self) {
    McjObj* e = rt_Map_pollLastEntry(static_cast<McjSetBase*>(mcj_check_null(self))->backing);
    return e ? rt_MapEntry_getKey(e) : nullptr;
}
McjObj* rt_Collection_descendingIterator(McjObj* self) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    if (is_set_like(self)) {
        auto* s = static_cast<McjSetBase*>(self);
        if (!s->synchronized_ops && !s->backing->impl->synchronized_ops && !s->backing->impl->is_sharded() &&
            s->backing->impl->is_tree_small()) {
            auto* fi = mcj_alloc_fast_iter(s->backing, McjFastIter::Kind::TREE_KEYS,
                                           s->backing->impl->mod_count, s->unmodifiable,
                                           &MCJ_CLS_java_util_Iterator, true);
            uint32_t len = s->backing->impl->flat_len;
            fi->cursor = len > 0u ? len - 1u : McjMapImpl::kFlatEnd;
            return fi;
        }
        auto* vit = mcj_alloc<McjVecIterator>();
        McjGcKeep _kvit(vit);
        uint32_t mod = 0;
        {
            MapSyncLock lk(s->backing->impl, false);
            if (s->synchronized_ops || s->backing->impl->synchronized_ops) lk.lock();
            size_t n = s->backing->impl->size();
            if (n > 0u) vit->snapshot.reserve_exact(n);
            if (s->backing->impl->is_sharded()) {
                s->backing->impl->for_each_kv_snapshot([&](McjObj* k, McjObj*) { vit->snapshot.push_back(k); });
            } else {
                McjGcDeferGuard _gd;
                if (s->backing->impl->is_flat()) {
                    for (uint32_t i = s->backing->impl->flat_rbegin(); i < s->backing->impl->flat_cap;
                         i = s->backing->impl->flat_retreat(i)) {
                        vit->snapshot.push_back_unchecked(s->backing->impl->flat_slots[i].key);
                    }
                } else if (s->backing->impl->tree) {
                    for (auto* it = s->backing->impl->tree->entries.last(); it; it = RbTreeMap::predecessor(it)) {
                        vit->snapshot.push_back_unchecked(it->key);
                    }
                } else if (s->backing->impl->is_tree() && s->backing->impl->flat_slots) {
                    const auto* ts = s->backing->impl->tree_slots();
                    for (uint32_t i = s->backing->impl->flat_len; i > 0u; --i) {
                        vit->snapshot.push_back_unchecked(ts[i - 1u].key);
                    }
                }
            }
            mod = s->backing->impl->mod_count;
        }
        if (!s->unmodifiable) {
            vit->live_map = s->backing;
            vit->is_map_keys = true;
            vit->check_map_mod = !(s->synchronized_ops || s->backing->impl->synchronized_ops || s->backing->impl->is_sharded());
            vit->expected_mod = mod;
        }
        return vit;
    }
    auto* vit = mcj_alloc<McjVecIterator>();
    McjGcKeep _kvit(vit);
    McjObj* it = self->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) vit->snapshot.push_back(it->j_next());
    if (vit->snapshot.size() > 1u) {
        McjGcDeferGuard _gd;
        std::reverse(vit->snapshot.begin(), vit->snapshot.end());
    }
    return vit;
}

// ===========================================================================
// 4. Comparator & Collections
// ===========================================================================
struct McjFnComparator : McjObj {
    enum class Kind { NATURAL, REVERSE_NATURAL, REVERSED, THEN_CMP, KEY_FN, KEY_FN_CMP, INT_KEY_FN, ENTRY_BY_KEY };
    Kind kind;
    McjObj* a = nullptr;
    McjObj* b = nullptr;
    McjFnComparator(Kind k, McjObj* x = nullptr, McjObj* y = nullptr)
        : McjObj(&MCJ_CLS_java_util_Comparator), kind(k), a(x), b(y) {}
    int32_t j_compare(McjObj* x, McjObj* y) override {
        switch (kind) {
            case Kind::NATURAL: mcj_check_null(x); return x->j_compareTo(y);
            case Kind::REVERSE_NATURAL: mcj_check_null(y); return y->j_compareTo(x);
            case Kind::REVERSED: return a->j_compare(y, x);
            case Kind::THEN_CMP: { int32_t r = a->j_compare(x, y); return r != 0 ? r : b->j_compare(x, y); }
            case Kind::KEY_FN: { McjObj* kx = a->j_apply(x); McjObj* ky = a->j_apply(y); mcj_check_null(kx); return kx->j_compareTo(ky); }
            case Kind::KEY_FN_CMP: { return b->j_compare(a->j_apply(x), a->j_apply(y)); }
            case Kind::INT_KEY_FN: {
                int32_t kx = rt_Number_intValue(mcj_check_null(a->j_apply(x)));
                int32_t ky = rt_Number_intValue(mcj_check_null(a->j_apply(y)));
                return (kx < ky) ? -1 : ((kx > ky) ? 1 : 0);
            }
            case Kind::ENTRY_BY_KEY: {
                McjObj* kx = rt_MapEntry_getKey(mcj_check_null(x));
                McjObj* ky = rt_MapEntry_getKey(mcj_check_null(y));
                mcj_check_null(kx);
                return kx->j_compareTo(ky);
            }
        }
        return 0;
    }
    void mcj_trace(McjGcVisitor& v) override { if (a) v.visit(a); if (b) v.visit(b); }
};
#if MCJ_GC_MODE != 0
static_assert(std::is_trivially_destructible_v<McjFnComparator::Kind>,
              "McjFnComparator payload must be trivially destructible");
template <> struct McjGcTrivialPayload<McjFnComparator> : std::true_type {};
#endif

int32_t rt_Comparator_compare(McjObj* self, McjObj* a, McjObj* b) { return mcj_check_null(self)->j_compare(a, b); }
McjObj* rt_Comparator_reversed(McjObj* self) { return mcj_alloc<McjFnComparator>(McjFnComparator::Kind::REVERSED, mcj_check_null(self)); }
McjObj* rt_Comparator_thenComparing(McjObj* self, McjObj* other) { return mcj_alloc<McjFnComparator>(McjFnComparator::Kind::THEN_CMP, mcj_check_null(self), mcj_check_null(other)); }
McjObj* rt_Comparator_naturalOrder() {
    static McjFnComparator nat(McjFnComparator::Kind::NATURAL);
    return &nat;
}
McjObj* rt_Comparator_reverseOrder() {
    static McjFnComparator rev(McjFnComparator::Kind::REVERSE_NATURAL);
    return &rev;
}
McjObj* rt_Comparator_comparing(McjObj* key_fn) { return mcj_alloc<McjFnComparator>(McjFnComparator::Kind::KEY_FN, mcj_check_null(key_fn)); }
McjObj* rt_Comparator_comparing_Cmp(McjObj* key_fn, McjObj* key_cmp) {
    return mcj_alloc<McjFnComparator>(McjFnComparator::Kind::KEY_FN_CMP, mcj_check_null(key_fn), mcj_check_null(key_cmp));
}
McjObj* rt_Comparator_comparingInt(McjObj* key_fn) {
    return mcj_alloc<McjFnComparator>(McjFnComparator::Kind::INT_KEY_FN, mcj_check_null(key_fn));
}
McjObj* rt_Comparator_thenComparing_Fn(McjObj* self, McjObj* key_fn) {
    return rt_Comparator_thenComparing(self, rt_Comparator_comparing(key_fn));
}
McjObj* rt_Comparator_thenComparing_FnCmp(McjObj* self, McjObj* key_fn, McjObj* key_cmp) {
    return rt_Comparator_thenComparing(self, rt_Comparator_comparing_Cmp(key_fn, key_cmp));
}
McjObj* rt_Comparator_thenComparingInt(McjObj* self, McjObj* key_fn) {
    return rt_Comparator_thenComparing(self, rt_Comparator_comparingInt(key_fn));
}
McjObj* rt_MapEntry_comparingByKey() {
    static McjFnComparator cmp(McjFnComparator::Kind::ENTRY_BY_KEY);
    return &cmp;
}

void rt_Collections_sort(McjObj* list) { rt_List_sort(list, nullptr); }
void rt_Collections_sort_Cmp(McjObj* list, McjObj* cmp) { rt_List_sort(list, cmp); }
void rt_Collections_reverse(McjObj* list) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) return;
    auto* l = static_cast<McjListBase*>(list);
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (n <= 1) return;
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    std::reverse(r->items.begin() + off, r->items.begin() + off + n);
}
void rt_Collections_shuffle(McjObj* list) {
    static McjRandom* rnd = nullptr;
    if (!rnd) { rnd = new McjRandom(); mcj_gc_pin_object(rnd); }
    rt_Collections_shuffle_Rnd(list, rnd);
}
void rt_Collections_shuffle_Rnd(McjObj* list, McjObj* rnd) {
    mcj_check_null(list);
    mcj_check_null(rnd);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) return;
    auto* l = static_cast<McjListBase*>(list);
    if (l->unmodifiable) mcj_throw_uoe();
    McjGcKeep _kl(l), _krnd(rnd);
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    McjGcKeep _kr(r);
    // Exact OpenJDK Fisher-Yates backward shuffle
    for (int32_t i = n; i > 1; --i) {
        int32_t j = rt_Random_nextInt_I(rnd, i);
        std::swap(r->items[static_cast<size_t>(off + i - 1)],
                  r->items[static_cast<size_t>(off + j)]);
    }
}
void rt_Collections_swap(McjObj* list, int32_t i, int32_t j) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        if (i != 0 || j != 0) mcj_throw_ioobe();
        mcj_throw_uoe();
    }
    auto* l = static_cast<McjListBase*>(list);
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (i < 0 || i >= n || j < 0 || j >= n) mcj_throw_ioobe();
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    std::swap(r->items[static_cast<size_t>(off + i)],
              r->items[static_cast<size_t>(off + j)]);
}
void rt_Collections_rotate(McjObj* list, int32_t dist) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) return;
    auto* l = static_cast<McjListBase*>(list);
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (n <= 1) return;
    dist = dist % n;
    if (dist < 0) dist += n;
    if (dist == 0) return;
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    std::rotate(r->items.begin() + off, r->items.begin() + off + (n - dist),
                r->items.begin() + off + n);
}
void rt_Collections_fill(McjObj* list, McjObj* val) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    auto* l = static_cast<McjListBase*>(list);
    if (l->unmodifiable) mcj_throw_uoe();
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    if (n <= 0) return;
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    std::fill(r->items.begin() + off, r->items.begin() + off + n, val);
}
void rt_Collections_copy(McjObj* dest, McjObj* src) {
    mcj_check_null(dest);
    mcj_check_null(src);
    if (dest->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        int32_t sn = rt_Collection_size(src);
        if (sn > 1) mcj_throw_ioobe("Source does not fit in dest");
        if (sn == 0) return;
        mcj_throw_uoe();
    }
    if (src->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        McjGcKeep _kd(dest), _ks(src);
        if (rt_Collection_size(dest) < 1) mcj_throw_ioobe("Source does not fit in dest");
        rt_List_set(dest, 0, static_cast<McjSingletonListObj*>(src)->elem);
        return;
    }
    auto* d = static_cast<McjListBase*>(dest);
    auto* s = static_cast<McjListBase*>(src);
    if (d->unmodifiable) mcj_throw_uoe();
    McjListBase* dr = list_root(d);
    McjListBase* sr = list_root(s);
    const bool dr_first = std::less<McjListBase*>()(dr, sr);
    ListLockGuard lg1((dr == sr || dr_first) ? dr : sr);
    ListLockGuard lg2((dr == sr) ? nullptr : (dr_first ? sr : dr));
    int32_t sn = list_len(s);
    int32_t dn = list_len(d);
    if (sn > dn) mcj_throw_ioobe("Source does not fit in dest");
    int32_t doff = list_off(d);
    int32_t soff = list_off(s);
    for (int32_t i = 0; i < sn; ++i) {
        dr->items[static_cast<size_t>(doff + i)] = sr->items[static_cast<size_t>(soff + i)];
    }
}
McjObj* rt_Collections_min_Cmp(McjObj* col, McjObj* cmp) {
    mcj_check_null(col);
    McjObj* it = col->j_iterator();
    if (!it->j_hasNext()) mcj_throw_nsee();
    McjObj* best = it->j_next();
    while (it->j_hasNext()) {
        McjObj* next = it->j_next();
        if (cmp_objs(next, best, cmp) < 0) best = next;
    }
    return best;
}
McjObj* rt_Collections_min(McjObj* col) { return rt_Collections_min_Cmp(col, nullptr); }
McjObj* rt_Collections_max_Cmp(McjObj* col, McjObj* cmp) {
    mcj_check_null(col);
    McjObj* it = col->j_iterator();
    if (!it->j_hasNext()) mcj_throw_nsee();
    McjObj* best = it->j_next();
    while (it->j_hasNext()) {
        McjObj* next = it->j_next();
        if (cmp_objs(next, best, cmp) > 0) best = next;
    }
    return best;
}
McjObj* rt_Collections_max(McjObj* col) { return rt_Collections_max_Cmp(col, nullptr); }
int32_t rt_Collections_binarySearch_Cmp(McjObj* list, McjObj* key, McjObj* cmp) {
    mcj_check_null(list);
    if (auto* l = as_concrete_list(list)) {
        ListLockGuard lg(l);
        McjListBase* r = list_root(l);
        int32_t off = list_off(l);
        int32_t lo = 0, hi = list_len(l) - 1;
        while (lo <= hi) {
            int32_t mid = static_cast<int32_t>(static_cast<uint32_t>(lo + hi) >> 1);
            int32_t c = cmp_objs(r->items[static_cast<size_t>(off + mid)], key, cmp);
            if (c < 0) lo = mid + 1;
            else if (c > 0) hi = mid - 1;
            else return mid;
        }
        return -(lo + 1);
    }
    int32_t lo = 0, hi = rt_Collection_size(list) - 1;
    while (lo <= hi) {
        int32_t mid = static_cast<int32_t>(static_cast<uint32_t>(lo + hi) >> 1);
        int32_t c = cmp_objs(rt_List_get(list, mid), key, cmp);
        if (c < 0) lo = mid + 1;
        else if (c > 0) hi = mid - 1;
        else return mid;
    }
    return -(lo + 1);
}
int32_t rt_Collections_binarySearch(McjObj* list, McjObj* key) { return rt_Collections_binarySearch_Cmp(list, key, nullptr); }
int32_t rt_Collections_frequency(McjObj* col, McjObj* o) {
    mcj_check_null(col);
    int32_t count = 0;
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) if (java_eq(it->j_next(), o)) ++count;
    return count;
}
int32_t rt_Collections_disjoint(McjObj* c1, McjObj* c2) {
    mcj_check_null(c1); mcj_check_null(c2);
    McjObj* it = c1->j_iterator();
    while (it->j_hasNext()) if (rt_Collection_contains(c2, it->j_next())) return 0;
    return 1;
}
int32_t rt_Collections_addAll(McjObj* col, McjObj* elems) {
    mcj_check_null(col);
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(elems));
    McjGcKeep _karr(arr);
    bool mod = false;
    for (McjObj* e : arr->elems) if (rt_Collection_add(col, e)) mod = true;
    return mod ? 1 : 0;
}
McjObj* rt_Collections_nCopies(int32_t n, McjObj* o) {
    if (n < 0) mcj_throw_iae("List length < 0");
    McjGcKeep _ko(o);
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    l->items.assign(static_cast<size_t>(n), o);
    l->unmodifiable = true;
    return l;
}
McjObj* rt_Collections_emptyList() { return mcj_collections_empty_list(); }
McjObj* rt_Collections_emptySet() { return mcj_collections_empty_set(); }
McjObj* rt_Collections_emptyMap() { return mcj_collections_empty_map(); }
McjObj* rt_Collections_emptyIterator() { return make_empty_iterator(); }
McjObj* rt_Collections_emptyListIterator() { return make_empty_iterator(); }
McjObj* rt_Collections_emptyEnumeration() { return make_empty_enumeration(); }
McjObj* mcj_wrap_enumeration(McjObj* iter) {
    if (!iter || iter == make_empty_iterator()) return make_empty_enumeration();
    if (iter->klass == &MCJ_CLS_java_util_Enumeration) return iter;
    McjGcKeep _ki(iter);
    return mcj_alloc<McjIterEnumerationObj>(iter);
}
int32_t rt_Enumeration_hasMoreElements(McjObj* self) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_Enumeration) {
        auto* en = static_cast<McjIterEnumerationObj*>(self);
        return (en->iter && rt_Iterator_hasNext(en->iter)) ? 1 : 0;
    }
    if (self->klass == &MCJ_CLS_java_util_StringTokenizer) {
        return rt_StringTokenizer_hasMoreTokens(self);
    }
    return rt_Iterator_hasNext(self);
}
McjObj* rt_Enumeration_nextElement(McjObj* self) {
    mcj_check_null(self);
    if (self->klass == &MCJ_CLS_java_util_Enumeration) {
        auto* en = static_cast<McjIterEnumerationObj*>(self);
        if (!en->iter) mcj_throw_nsee();
        return rt_Iterator_next(en->iter);
    }
    if (self->klass == &MCJ_CLS_java_util_StringTokenizer) {
        return rt_StringTokenizer_nextToken(self);
    }
    return rt_Iterator_next(self);
}
McjObj* rt_Collections_singleton(McjObj* o) {
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_AbstractSet);
    s->backing->impl->put(o, mcj_bool_true());
    s->unmodifiable = true;
    return s;
}
McjObj* rt_Collections_singletonList(McjObj* o) {
    return mcj_alloc_singleton_list(o);
}
McjObj* rt_Collections_singletonMap(McjObj* k, McjObj* v) {
    auto* m = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_AbstractMap);
    m->impl->put(k, v);
    m->impl->unmodifiable = true;
    return m;
}
McjObj* rt_Collections_unmodifiableList(McjObj* list) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) return list;
    if (auto* l = as_concrete_list(list)) {
        McjGcKeep _kl(list);
        auto* c = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
        c->unmodifiable = true;
        c->init_subview(list_root(l), l, 0, -1, 0u); // live full view over sub.parent/sub.root (O(1), zero-copy)
        return c;
    }
    McjGcKeep _klist(list);
    auto* c = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    McjGcKeep _kc(c);
    McjObj* it = list->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) c->items.push_back(it->j_next());
    c->unmodifiable = true;
    return c;
}
McjObj* rt_Collections_unmodifiableSet(McjObj* set) {
    mcj_check_null(set);
    McjGcKeep _ks(set);
    if (auto* mes = as_map_entry_set(set)) {
        auto* c = mcj_alloc<McjMapEntrySetObj>(mes->backing);
        c->unmodifiable = true;
        return c;
    }
    if (auto* mks = as_map_key_set(set)) {
        auto* c = mcj_alloc<McjMapKeySetObj>(mks->backing, &MCJ_CLS_java_util_Set, mks->reversed_view);
        c->unmodifiable = true;
        return c;
    }
    if (auto* s = as_set_base(set)) {
        auto* c = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_AbstractSet, s->backing);
        c->unmodifiable = true;
        return c;
    }
    auto* c = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_AbstractSet);
    McjGcKeep _kc(c);
    McjObj* it = set->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) c->backing->impl->put(it->j_next(), mcj_bool_true());
    c->unmodifiable = true;
    return c;
}
McjObj* rt_Collections_unmodifiableMap(McjObj* map) {
    mcj_check_null(map);
    McjGcKeep _km(map);
    if (auto* m = as_map_base(map); m && !map_entry_set_override(map)) {
        auto* c = static_cast<McjMapBase*>(m->j_clone());
        c->klass = &MCJ_CLS_java_util_AbstractMap;
        c->impl->unmodifiable = true;
        return c;
    }
    auto* c = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_AbstractMap);
    McjGcKeep _kc(c);
    rt_Map_putAll(c, map);
    c->impl->unmodifiable = true;
    return c;
}
McjObj* rt_Collections_unmodifiableCollection(McjObj* col) {
    mcj_check_null(col);
    if (col->klass->cls_id == MCJ_CID_SINGLETON_LIST) return col;
    if (is_set_like(col)) return rt_Collections_unmodifiableSet(col);
    if (as_concrete_list(col)) return rt_Collections_unmodifiableList(col);
    McjGcKeep _kcol(col);
    auto* c = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_AbstractList);
    McjGcKeep _kc(c);
    McjObj* it = col->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) c->items.push_back(it->j_next());
    c->unmodifiable = true;
    return c;
}
McjObj* rt_Collections_enumeration(McjObj* col) {
    McjGcKeep _kc(mcj_check_null(col));
    return mcj_wrap_enumeration(col->j_iterator());
}
McjObj* rt_Collections_unmodifiableSortedSet(McjObj* set) {
    mcj_check_null(set);
    McjGcKeep _ks(set);
    if (auto* s = dynamic_cast<McjSetBase*>(set)) {
        auto* c = mcj_alloc<McjSetBase>(s->klass, s->backing);
        c->unmodifiable = true;
        return c;
    }
    return rt_Collections_unmodifiableSet(set);
}
McjObj* rt_Collections_unmodifiableSortedMap(McjObj* map) {
    mcj_check_null(map);
    McjGcKeep _km(map);
    if (auto* m = as_map_base(map)) {
        auto* c = static_cast<McjMapBase*>(m->j_clone());
        c->impl->unmodifiable = true;
        return c;
    }
    return rt_Collections_unmodifiableMap(map);
}
McjObj* rt_Collections_synchronizedList(McjObj* list) {
    mcj_check_null(list);
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) return list;
    static_cast<McjListBase*>(list)->synchronized_ops = true;
    return list;
}
McjObj* rt_Collections_synchronizedSet(McjObj* set) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(set));
    s->synchronized_ops = true;
    s->backing->impl->synchronized_ops = true;
    return s;
}
McjObj* rt_Collections_synchronizedMap(McjObj* map) {
    mcj_check_null(map);
    if (auto* m = as_map_base(map)) m->impl->synchronized_ops = true;
    return map;
}
McjObj* rt_Collections_synchronizedCollection(McjObj* col) {
    mcj_check_null(col);
    if (is_set_like(col)) return rt_Collections_synchronizedSet(col);
    if (is_list_like(col)) return rt_Collections_synchronizedList(col);
    return col;
}
McjObj* rt_Collections_reverseOrder() { return rt_Comparator_reverseOrder(); }
McjObj* rt_Collections_reverseOrder_Cmp(McjObj* cmp) { return cmp ? rt_Comparator_reversed(cmp) : rt_Comparator_reverseOrder(); }

// ===========================================================================
// 5. Optional, Random (exact Java 48-bit LCG), BitSet, Tokenizer, Joiner, UUID, Base64, Date, Locale, Scanner
// ===========================================================================
struct McjOptionalObj : McjObj {
    McjObj* val = nullptr;
    explicit McjOptionalObj(McjObj* v = nullptr) : McjObj(&MCJ_CLS_java_util_Optional), val(v) {}
    bool j_equals(McjObj* o) override {
        return o && o->klass->cls_id == MCJ_CID_OPTIONAL && java_eq(val, static_cast<McjOptionalObj*>(o)->val);
    }
    int32_t j_hashCode() override { return val ? val->j_hashCode() : 0; }
    McjString* j_toString() override {
        return val ? mcj_str_from_utf8("Optional[" + mcj_obj_to_utf8(val) + "]") : mcj_str_from_utf8("Optional.empty");
    }
    void mcj_trace(McjGcVisitor& v) override { if (val) v.visit(val); }
};
#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjOptionalObj> : std::true_type {};
#endif
McjObj* rt_Optional_empty() {
    static McjOptionalObj* emp = nullptr;
    if (!emp) { emp = new McjOptionalObj(nullptr); mcj_gc_pin_object(emp); }
    return emp;
}
McjObj* rt_Optional_of(McjObj* v) { return mcj_alloc<McjOptionalObj>(mcj_check_null(v)); }
McjObj* rt_Optional_ofNullable(McjObj* v) { return v ? mcj_alloc<McjOptionalObj>(v) : rt_Optional_empty(); }
int32_t rt_Optional_isPresent(McjObj* self) { return static_cast<McjOptionalObj*>(mcj_check_null(self))->val != nullptr ? 1 : 0; }
int32_t rt_Optional_isEmpty(McjObj* self) { return static_cast<McjOptionalObj*>(mcj_check_null(self))->val == nullptr ? 1 : 0; }
McjObj* rt_Optional_get(McjObj* self) {
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    if (!v) mcj_throw_nsee("No value present");
    return v;
}
McjObj* rt_Optional_orElse(McjObj* self, McjObj* other) {
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    return v ? v : other;
}
McjObj* rt_Optional_orElseGet(McjObj* self, McjObj* supplier) {
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    return v ? v : mcj_check_null(supplier)->j_get();
}
McjObj* rt_Optional_orElseThrow(McjObj* self) { return rt_Optional_get(self); }
void rt_Optional_ifPresent(McjObj* self, McjObj* consumer) {
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    if (v) mcj_check_null(consumer)->j_accept(v);
}
McjObj* rt_Optional_filter(McjObj* self, McjObj* pred) {
    mcj_check_null(pred);
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    if (!v) return self;
    return pred->j_test(v) ? self : rt_Optional_empty();
}
McjObj* rt_Optional_map(McjObj* self, McjObj* fn) {
    mcj_check_null(fn);
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    if (!v) return rt_Optional_empty();
    return rt_Optional_ofNullable(fn->j_apply(v));
}
McjObj* rt_Optional_flatMap(McjObj* self, McjObj* fn) {
    mcj_check_null(fn);
    McjObj* v = static_cast<McjOptionalObj*>(mcj_check_null(self))->val;
    if (!v) return rt_Optional_empty();
    return mcj_check_null(fn->j_apply(v));
}

// Random — EXACT OpenJDK 48-bit LCG
static constexpr int64_t kRndMultiplier = 0x5DEECE66DLL;
static constexpr int64_t kRndAddend = 0xBLL;
static constexpr int64_t kRndMask = (1LL << 48) - 1;
static std::atomic<uint64_t> g_seed_uniquifier{8682522807148012ULL};

McjRandom::McjRandom(const McjClassInfo* k) : McjObj(k) {
    uint64_t u = g_seed_uniquifier.fetch_add(1181783497276652981ULL, std::memory_order_relaxed);
    rnd_set_seed(static_cast<int64_t>(u ^ static_cast<uint64_t>(rt_System_nanoTime())));
}
void McjRandom::rnd_set_seed(int64_t s) {
    seed.store((s ^ kRndMultiplier) & kRndMask, std::memory_order_release);
    have_next_next_gaussian = false;
}
int32_t McjRandom::rnd_next(int32_t bits) {
    if (klass && klass->hooks && klass->hooks->rnd_next) return klass->hooks->rnd_next(this, bits);
    int64_t old_s = seed.load(std::memory_order_acquire);
    int64_t next_s;
    do {
        uint64_t prod = static_cast<uint64_t>(old_s) * static_cast<uint64_t>(kRndMultiplier) +
                        static_cast<uint64_t>(kRndAddend);
        next_s = static_cast<int64_t>(prod & static_cast<uint64_t>(kRndMask));
    } while (!seed.compare_exchange_weak(old_s, next_s, std::memory_order_acq_rel));
    return static_cast<int32_t>(static_cast<uint64_t>(next_s) >> (48 - bits));
}
McjObj* mcj_new_Random() { return mcj_alloc<McjRandom>(); }
void rt_Random_init(McjObj* self) { mcj_check_null(self); }
void rt_Random_init_J(McjObj* self, int64_t s) { static_cast<McjRandom*>(mcj_check_null(self))->rnd_set_seed(s); }
void rt_Random_setSeed(McjObj* self, int64_t s) { static_cast<McjRandom*>(mcj_check_null(self))->rnd_set_seed(s); }
int32_t rt_Random_nextInt(McjObj* self) { return static_cast<McjRandom*>(mcj_check_null(self))->rnd_next(32); }
int32_t rt_Random_nextInt_I(McjObj* self, int32_t bound) {
    if (bound <= 0) mcj_throw_iae("bound must be positive");
    auto* r = static_cast<McjRandom*>(mcj_check_null(self));
    int32_t bits = r->rnd_next(31);
    int32_t m = bound - 1;
    if ((bound & m) == 0) {
        return static_cast<int32_t>((static_cast<int64_t>(bound) * static_cast<int64_t>(bits)) >> 31);
    }
    int32_t u = bits;
    int32_t val;
    while (static_cast<int32_t>(static_cast<uint32_t>(u - (val = u % bound)) + static_cast<uint32_t>(m)) < 0) {
        u = r->rnd_next(31);
    }
    return val;
}
int64_t rt_Random_nextLong(McjObj* self) {
    auto* r = static_cast<McjRandom*>(mcj_check_null(self));
    uint64_t hi = static_cast<uint64_t>(static_cast<int64_t>(r->rnd_next(32))) << 32;
    uint64_t lo = static_cast<uint64_t>(static_cast<int64_t>(r->rnd_next(32)));
    return static_cast<int64_t>(hi + lo);
}
int32_t rt_Random_nextBoolean(McjObj* self) { return static_cast<McjRandom*>(mcj_check_null(self))->rnd_next(1) != 0 ? 1 : 0; }
float rt_Random_nextFloat(McjObj* self) { return static_cast<McjRandom*>(mcj_check_null(self))->rnd_next(24) / float(1 << 24); }
double rt_Random_nextDouble(McjObj* self) {
    auto* r = static_cast<McjRandom*>(mcj_check_null(self));
    int64_t hi = static_cast<int64_t>(r->rnd_next(26)) << 27;
    int64_t lo = static_cast<int64_t>(r->rnd_next(27));
    return static_cast<double>(hi + lo) * (1.0 / double(1LL << 53));
}
double rt_Random_nextGaussian(McjObj* self) {
    auto* r = static_cast<McjRandom*>(mcj_check_null(self));
    if (r->have_next_next_gaussian) {
        r->have_next_next_gaussian = false;
        return r->next_next_gaussian;
    }
    double v1, v2, s;
    do {
        v1 = 2.0 * rt_Random_nextDouble(r) - 1.0;
        v2 = 2.0 * rt_Random_nextDouble(r) - 1.0;
        s = v1 * v1 + v2 * v2;
    } while (s >= 1.0 || s == 0.0);
    double mult = std::sqrt(-2.0 * std::log(s) / s);
    r->next_next_gaussian = v2 * mult;
    r->have_next_next_gaussian = true;
    return v1 * mult;
}
void rt_Random_nextBytes(McjObj* self, McjObj* bytes_obj) {
    auto* r = static_cast<McjRandom*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    for (int32_t i = 0; i < arr->length; ) {
        int32_t rnd = r->rnd_next(32);
        int32_t n = std::min(arr->length - i, 4);
        while (n-- > 0) {
            arr->elems[static_cast<size_t>(i++)] = static_cast<int8_t>(rnd);
            rnd >>= 8;
        }
    }
}

// BitSet (256-bit inline SBO; avoids heap alloc and GC dtor for common small sets)
struct McjBitSetObj : McjObj {
    static constexpr size_t kInlineWords = 4;
    uint64_t inline_words[kInlineWords]{};
    uint64_t* heap_words = nullptr;
    uint32_t len = 0;
    uint32_t cap = kInlineWords;

    McjBitSetObj() noexcept : McjObj(&MCJ_CLS_java_util_BitSet) {}
    ~McjBitSetObj() override {
        if (heap_words) {
            std::free(heap_words);
            heap_words = nullptr;
        }
    }
    bool gc_needs_dtor() const noexcept { return heap_words != nullptr; }
    uint64_t* data() noexcept { return heap_words ? heap_words : inline_words; }
    const uint64_t* data() const noexcept { return heap_words ? heap_words : inline_words; }
    size_t word_count() const noexcept { return len; }
    bool empty() const noexcept { return len == 0; }
    uint64_t& operator[](size_t i) noexcept { return data()[i]; }
    uint64_t operator[](size_t i) const noexcept { return data()[i]; }

    void grow_to(size_t need_cap) {
        if (need_cap <= cap) return;
        if (need_cap > (size_t(1) << 29)) mcj_throw_oom();
        size_t nc = std::max<size_t>(static_cast<size_t>(cap) * 2u, need_cap);
        auto* nb = static_cast<uint64_t*>(std::calloc(nc, sizeof(uint64_t)));
        if (!nb) mcj_throw_oom();
        if (len > 0) std::memcpy(nb, data(), static_cast<size_t>(len) * sizeof(uint64_t));
        uint64_t* old = heap_words;
        heap_words = nb;
        cap = static_cast<uint32_t>(nc);
        if (old) {
            std::free(old);
        } else {
#if MCJ_GC_MODE != 0
            mcj_gc_mark_needs_dtor(this);
#endif
        }
    }
    void resize_words(size_t n) {
        if (n > len) {
            grow_to(n);
            std::memset(data() + len, 0, (n - len) * sizeof(uint64_t));
        }
        len = static_cast<uint32_t>(n);
    }
    void ensure_word(size_t w) { if (w >= len) resize_words(w + 1); }
    void clear_words() noexcept { len = 0; }
    void trim() noexcept {
        uint64_t* d = data();
        while (len > 0 && d[len - 1] == 0) --len;
    }
    bool j_equals(McjObj* o) override {
        if (!o || o->klass->cls_id != MCJ_CID_BITSET) return false;
        auto* b = static_cast<McjBitSetObj*>(o);
        trim(); b->trim();
        return len == b->len && (len == 0 || std::memcmp(data(), b->data(), static_cast<size_t>(len) * sizeof(uint64_t)) == 0);
    }
    int32_t j_hashCode() override {
        uint64_t h = 1234;
        const uint64_t* d = data();
        for (size_t i = len; i-- > 0; ) h ^= d[i] * (i + 1);
        return static_cast<int32_t>((h >> 32) ^ h);
    }
    McjString* j_toString() override {
        std::string out = "{";
        bool first = true;
        const uint64_t* d = data();
        for (size_t w = 0; w < len; ++w) {
            uint64_t x = d[w];
            while (x) {
                int b = __builtin_ctzll(x);
                if (!first) out += ", ";
                first = false;
                out += std::to_string(w * 64 + static_cast<size_t>(b));
                x &= x - 1;
            }
        }
        out += "}";
        return mcj_str_from_utf8(out);
    }
    McjObj* j_clone() override {
        McjGcKeep _kthis(this);
        auto* c = mcj_alloc<McjBitSetObj>();
        if (len > 0) {
            c->resize_words(len);
            std::memcpy(c->data(), data(), static_cast<size_t>(len) * sizeof(uint64_t));
        }
        return c;
    }
};
#if MCJ_GC_MODE != 0
template <> struct McjGcDynamicDtor<McjBitSetObj> : std::true_type {};
#endif
McjObj* mcj_new_BitSet() { return mcj_alloc<McjBitSetObj>(); }
void rt_BitSet_init(McjObj* self) { mcj_check_null(self); }
void rt_BitSet_init_I(McjObj* self, int32_t nbits) {
    mcj_check_null(self);
    if (nbits < 0) mcj_throw_neg_array_size(nbits);
    static_cast<McjBitSetObj*>(self)->grow_to((static_cast<size_t>(nbits) + 63) / 64);
}
void rt_BitSet_set_I(McjObj* self, int32_t idx) {
    if (idx < 0) mcj_throw_ioobe("bitIndex < 0");
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(idx) >> 6;
    bs->ensure_word(w);
    (*bs)[w] |= (1ULL << (idx & 63));
}
void rt_BitSet_clear_I(McjObj* self, int32_t idx) {
    if (idx < 0) mcj_throw_ioobe("bitIndex < 0");
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(idx) >> 6;
    if (w < bs->word_count()) { (*bs)[w] &= ~(1ULL << (idx & 63)); bs->trim(); }
}
void rt_BitSet_set_IZ(McjObj* self, int32_t idx, int32_t val) { if (val) rt_BitSet_set_I(self, idx); else rt_BitSet_clear_I(self, idx); }
void rt_BitSet_set_II(McjObj* self, int32_t from, int32_t to) {
    if (from < 0 || to < 0 || from > to) mcj_throw_ioobe();
    for (int32_t i = from; i < to; ++i) rt_BitSet_set_I(self, i);
}
void rt_BitSet_clear(McjObj* self) { static_cast<McjBitSetObj*>(mcj_check_null(self))->clear_words(); }
void rt_BitSet_clear_II(McjObj* self, int32_t from, int32_t to) {
    if (from < 0 || to < 0 || from > to) mcj_throw_ioobe();
    for (int32_t i = from; i < to; ++i) rt_BitSet_clear_I(self, i);
}
void rt_BitSet_flip_I(McjObj* self, int32_t idx) {
    if (idx < 0) mcj_throw_ioobe("bitIndex < 0");
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(idx) >> 6;
    bs->ensure_word(w);
    (*bs)[w] ^= (1ULL << (idx & 63));
    bs->trim();
}
void rt_BitSet_flip_II(McjObj* self, int32_t from, int32_t to) {
    if (from < 0 || to < 0 || from > to) mcj_throw_ioobe();
    for (int32_t i = from; i < to; ++i) rt_BitSet_flip_I(self, i);
}
int32_t rt_BitSet_get_I(McjObj* self, int32_t idx) {
    if (idx < 0) mcj_throw_ioobe("bitIndex < 0");
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(idx) >> 6;
    return (w < bs->word_count() && ((*bs)[w] & (1ULL << (idx & 63)))) ? 1 : 0;
}
int32_t rt_BitSet_length(McjObj* self) {
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    bs->trim();
    if (bs->empty()) return 0;
    return static_cast<int32_t>((bs->word_count() - 1) * 64 + (64 - static_cast<size_t>(__builtin_clzll((*bs)[bs->word_count() - 1]))));
}
int32_t rt_BitSet_cardinality(McjObj* self) {
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    int32_t c = 0;
    const uint64_t* d = bs->data();
    for (size_t i = 0; i < bs->word_count(); ++i) c += __builtin_popcountll(d[i]);
    return c;
}
int32_t rt_BitSet_isEmpty(McjObj* self) { return rt_BitSet_length(self) == 0 ? 1 : 0; }
int32_t rt_BitSet_size(McjObj* self) { return static_cast<int32_t>(std::max<size_t>(1, static_cast<McjBitSetObj*>(mcj_check_null(self))->word_count()) * 64); }
int32_t rt_BitSet_nextSetBit(McjObj* self, int32_t from) {
    if (from < 0) mcj_throw_ioobe();
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(from) >> 6;
    const size_t n = bs->word_count();
    if (w >= n) return -1;
    const uint64_t* d = bs->data();
    uint64_t x = d[w] & (~0ULL << (from & 63));
    while (true) {
        if (x != 0) return static_cast<int32_t>(w * 64 + static_cast<size_t>(__builtin_ctzll(x)));
        if (++w >= n) return -1;
        x = d[w];
    }
}
int32_t rt_BitSet_nextClearBit(McjObj* self, int32_t from) {
    if (from < 0) mcj_throw_ioobe();
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    size_t w = static_cast<size_t>(from) >> 6;
    const size_t n = bs->word_count();
    if (w >= n) return from;
    const uint64_t* d = bs->data();
    uint64_t x = ~d[w] & (~0ULL << (from & 63));
    while (true) {
        if (x != 0) return static_cast<int32_t>(w * 64 + static_cast<size_t>(__builtin_ctzll(x)));
        if (++w >= n) return static_cast<int32_t>(n * 64);
        x = ~d[w];
    }
}
void rt_BitSet_and(McjObj* self, McjObj* other) {
    if (self == other) return;
    auto* a = static_cast<McjBitSetObj*>(mcj_check_null(self));
    auto* b = static_cast<McjBitSetObj*>(mcj_check_null(other));
    if (a->word_count() > b->word_count()) a->resize_words(b->word_count());
    uint64_t* ad = a->data();
    const uint64_t* bd = b->data();
    for (size_t i = 0; i < a->word_count(); ++i) ad[i] &= bd[i];
    a->trim();
}
void rt_BitSet_or(McjObj* self, McjObj* other) {
    if (self == other) return;
    auto* a = static_cast<McjBitSetObj*>(mcj_check_null(self));
    auto* b = static_cast<McjBitSetObj*>(mcj_check_null(other));
    if (b->word_count() > a->word_count()) a->resize_words(b->word_count());
    uint64_t* ad = a->data();
    const uint64_t* bd = b->data();
    for (size_t i = 0; i < b->word_count(); ++i) ad[i] |= bd[i];
    a->trim();
}
void rt_BitSet_xor(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjBitSetObj*>(mcj_check_null(self));
    if (self == other) { a->clear_words(); return; }
    auto* b = static_cast<McjBitSetObj*>(mcj_check_null(other));
    if (b->word_count() > a->word_count()) a->resize_words(b->word_count());
    uint64_t* ad = a->data();
    const uint64_t* bd = b->data();
    for (size_t i = 0; i < b->word_count(); ++i) ad[i] ^= bd[i];
    a->trim();
}
void rt_BitSet_andNot(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjBitSetObj*>(mcj_check_null(self));
    auto* b = static_cast<McjBitSetObj*>(mcj_check_null(other));
    size_t n = std::min(a->word_count(), b->word_count());
    uint64_t* ad = a->data();
    const uint64_t* bd = b->data();
    for (size_t i = 0; i < n; ++i) ad[i] &= ~bd[i];
    a->trim();
}
int32_t rt_BitSet_intersects(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjBitSetObj*>(mcj_check_null(self));
    auto* b = static_cast<McjBitSetObj*>(mcj_check_null(other));
    size_t n = std::min(a->word_count(), b->word_count());
    const uint64_t* ad = a->data();
    const uint64_t* bd = b->data();
    for (size_t i = 0; i < n; ++i) if (ad[i] & bd[i]) return 1;
    return 0;
}
McjObj* rt_BitSet_valueOf_B(McjObj* bytes_obj) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes_obj));
    McjGcKeep _ka(arr);
    auto* bs = mcj_alloc<McjBitSetObj>();
    for (int32_t i = 0; i < arr->length; ++i) {
        size_t w = static_cast<size_t>(i) >> 3;
        bs->ensure_word(w);
        (*bs)[w] |= (static_cast<uint64_t>(static_cast<uint8_t>(arr->elems[static_cast<size_t>(i)])) << ((i & 7) * 8));
    }
    bs->trim();
    return bs;
}
McjObj* rt_BitSet_toByteArray(McjObj* self) {
    McjGcKeep _ks(self);
    int32_t nbits = rt_BitSet_length(self);
    int32_t nbytes = (nbits + 7) / 8;
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, nbytes);
    const uint64_t* d = static_cast<McjBitSetObj*>(self)->data();
    for (int32_t i = 0; i < nbytes; ++i) {
        arr->elems[static_cast<size_t>(i)] = static_cast<int8_t>((d[static_cast<size_t>(i) >> 3] >> ((i & 7) * 8)) & 0xFF);
    }
    return arr;
}

// StringTokenizer
struct McjStringTokenizerObj : McjObj {
    std::u16string str;
    std::u16string delim = u" \t\n\r\f";
    bool ret_delims = false;
    size_t pos = 0;
    McjStringTokenizerObj() : McjObj(&MCJ_CLS_java_util_StringTokenizer) {}
    bool is_delim(char16_t c) const { return delim.find(c) != std::u16string::npos; }
    size_t skip_delims(size_t p) const {
        if (!ret_delims) while (p < str.size() && is_delim(str[p])) ++p;
        return p;
    }
    size_t scan_token(size_t p) const {
        if (ret_delims && p < str.size() && is_delim(str[p])) return p + 1;
        while (p < str.size() && !is_delim(str[p])) ++p;
        return p;
    }
};
McjObj* mcj_new_StringTokenizer() { return mcj_alloc<McjStringTokenizerObj>(); }
void rt_StringTokenizer_init_SSZ(McjObj* self, McjObj* s, McjObj* d, int32_t rd) {
    auto* st = static_cast<McjStringTokenizerObj*>(mcj_check_null(self));
    st->str = static_cast<McjString*>(mcj_check_null(s))->data;
    st->delim = d ? static_cast<McjString*>(d)->data : u"";
    st->ret_delims = (rd != 0);
    st->pos = 0;
}
void rt_StringTokenizer_init_SS(McjObj* self, McjObj* s, McjObj* d) { rt_StringTokenizer_init_SSZ(self, s, d, 0); }
void rt_StringTokenizer_init_S(McjObj* self, McjObj* s) {
    rt_StringTokenizer_init_SSZ(self, s, mcj_str_from_utf8(" \t\n\r\f"), 0);
}
int32_t rt_StringTokenizer_hasMoreTokens(McjObj* self) {
    auto* st = static_cast<McjStringTokenizerObj*>(mcj_check_null(self));
    return st->skip_delims(st->pos) < st->str.size() ? 1 : 0;
}
McjObj* rt_StringTokenizer_nextToken(McjObj* self) {
    auto* st = static_cast<McjStringTokenizerObj*>(mcj_check_null(self));
    size_t start = st->skip_delims(st->pos);
    if (start >= st->str.size()) mcj_throw_nsee();
    size_t end = st->scan_token(start);
    st->pos = end;
    return mcj_str_from_u16(st->str.substr(start, end - start));
}
McjObj* rt_StringTokenizer_nextToken_S(McjObj* self, McjObj* d) {
    auto* st = static_cast<McjStringTokenizerObj*>(mcj_check_null(self));
    st->delim = d ? static_cast<McjString*>(d)->data : u"";
    return rt_StringTokenizer_nextToken(self);
}
int32_t rt_StringTokenizer_countTokens(McjObj* self) {
    auto* st = static_cast<McjStringTokenizerObj*>(mcj_check_null(self));
    int32_t count = 0;
    size_t p = st->pos;
    while (p < st->str.size()) {
        p = st->skip_delims(p);
        if (p >= st->str.size()) break;
        p = st->scan_token(p);
        ++count;
    }
    return count;
}

// StringJoiner
struct McjStringJoinerObj : McjObj {
    std::u16string delim, prefix, suffix, buf, empty_val;
    bool has_value = false;
    bool has_custom_empty = false;
    McjStringJoinerObj() : McjObj(&MCJ_CLS_java_util_StringJoiner) {}
    McjString* j_toString() override {
        if (!has_value) return mcj_str_from_u16(has_custom_empty ? empty_val : (prefix + suffix));
        return mcj_str_from_u16(prefix + buf + suffix);
    }
};
McjObj* mcj_new_StringJoiner() { return mcj_alloc<McjStringJoinerObj>(); }
void rt_StringJoiner_init_CS(McjObj* self, McjObj* d) {
    mcj_check_null(d);
    auto* sj = static_cast<McjStringJoinerObj*>(mcj_check_null(self));
    sj->delim = obj_to_u16_util(d);
}
void rt_StringJoiner_init_CS3(McjObj* self, McjObj* d, McjObj* p, McjObj* s) {
    mcj_check_null(d); mcj_check_null(p); mcj_check_null(s);
    auto* sj = static_cast<McjStringJoinerObj*>(mcj_check_null(self));
    sj->delim = obj_to_u16_util(d);
    sj->prefix = obj_to_u16_util(p);
    sj->suffix = obj_to_u16_util(s);
}
McjObj* rt_StringJoiner_add(McjObj* self, McjObj* elem) {
    auto* sj = static_cast<McjStringJoinerObj*>(mcj_check_null(self));
    if (sj->has_value) sj->buf += sj->delim;
    sj->buf += obj_to_u16_util(elem);
    sj->has_value = true;
    return sj;
}
McjObj* rt_StringJoiner_merge(McjObj* self, McjObj* other) {
    auto* sj = static_cast<McjStringJoinerObj*>(mcj_check_null(self));
    auto* o = static_cast<McjStringJoinerObj*>(mcj_check_null(other));
    if (o->has_value) {
        if (sj->has_value) sj->buf += sj->delim;
        sj->buf += o->buf;
        sj->has_value = true;
    }
    return sj;
}
McjObj* rt_StringJoiner_setEmptyValue(McjObj* self, McjObj* ev) {
    auto* sj = static_cast<McjStringJoinerObj*>(mcj_check_null(self));
    mcj_check_null(ev);
    sj->empty_val = obj_to_u16_util(ev);
    sj->has_custom_empty = true;
    return sj;
}
int32_t rt_StringJoiner_length(McjObj* self) { return static_cast<McjStringJoinerObj*>(mcj_check_null(self))->j_toString()->length(); }
McjObj* rt_StringJoiner_toString(McjObj* self) { return static_cast<McjStringJoinerObj*>(mcj_check_null(self))->j_toString(); }

// UUID
struct McjUUIDObj : McjObj {
    uint64_t msb = 0, lsb = 0;
    McjUUIDObj(uint64_t m = 0, uint64_t l = 0) : McjObj(&MCJ_CLS_java_util_UUID), msb(m), lsb(l) {}
    McjString* j_toString() override {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
                      uint32_t(msb >> 32), uint32_t((msb >> 16) & 0xFFFF), uint32_t(msb & 0xFFFF),
                      uint32_t(lsb >> 48), static_cast<unsigned long long>(lsb & 0xFFFFFFFFFFFFULL));
        return mcj_str_from_utf8(buf);
    }
    bool j_equals(McjObj* o) override {
        return o && o->klass->cls_id == MCJ_CID_UUID &&
               msb == static_cast<McjUUIDObj*>(o)->msb && lsb == static_cast<McjUUIDObj*>(o)->lsb;
    }
    int32_t j_hashCode() override {
        uint64_t h = msb ^ lsb;
        return static_cast<int32_t>((h >> 32) ^ h);
    }
    int32_t j_compareTo(McjObj* o) override {
        auto* u = static_cast<McjUUIDObj*>(mcj_check_null(o));
        int64_t sm = static_cast<int64_t>(msb), um = static_cast<int64_t>(u->msb);
        if (sm != um) return sm < um ? -1 : 1;
        int64_t sl = static_cast<int64_t>(lsb), ul = static_cast<int64_t>(u->lsb);
        return sl < ul ? -1 : (sl > ul ? 1 : 0);
    }
};
McjObj* mcj_new_UUID() { return mcj_alloc<McjUUIDObj>(); }
void rt_UUID_init(McjObj* self, int64_t m, int64_t l) {
    auto* u = static_cast<McjUUIDObj*>(mcj_check_null(self));
    u->msb = static_cast<uint64_t>(m); u->lsb = static_cast<uint64_t>(l);
}
McjObj* rt_UUID_randomUUID() {
    static std::mutex mu;
    static std::mt19937_64 rng(std::random_device{}());
    uint64_t m, l;
    { std::lock_guard<std::mutex> lk(mu); m = rng(); l = rng(); }
    m = (m & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
    l = (l & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
    return mcj_alloc<McjUUIDObj>(m, l);
}
McjObj* rt_UUID_fromString(McjObj* name) {
    mcj_check_null(name);
    std::string s = static_cast<McjString*>(name)->to_utf8();
    unsigned int p1, p2, p3, p4;
    unsigned long long p5;
    if (s.size() != 36 || std::sscanf(s.c_str(), "%8x-%4x-%4x-%4x-%12llx", &p1, &p2, &p3, &p4, &p5) != 5) {
        mcj_throw_iae(("Invalid UUID string: " + s).c_str());
    }
    uint64_t m = (uint64_t(p1) << 32) | (uint64_t(p2) << 16) | uint64_t(p3);
    uint64_t l = (uint64_t(p4) << 48) | uint64_t(p5);
    return mcj_alloc<McjUUIDObj>(m, l);
}
int64_t rt_UUID_getMostSignificantBits(McjObj* self) { return static_cast<int64_t>(static_cast<McjUUIDObj*>(mcj_check_null(self))->msb); }
int64_t rt_UUID_getLeastSignificantBits(McjObj* self) { return static_cast<int64_t>(static_cast<McjUUIDObj*>(mcj_check_null(self))->lsb); }
int32_t rt_UUID_version(McjObj* self) { return static_cast<int32_t>((static_cast<McjUUIDObj*>(mcj_check_null(self))->msb >> 12) & 0xF); }
int32_t rt_UUID_variant(McjObj* self) {
    uint64_t l = static_cast<McjUUIDObj*>(mcj_check_null(self))->lsb;
    if ((l & 0x8000000000000000ULL) == 0) return 0;
    if ((l & 0xC000000000000000ULL) == 0x8000000000000000ULL) return 2;
    return static_cast<int32_t>((l >> 61) & 7);
}

// Base64
struct McjB64Encoder : McjObj {
    bool url = false;
    bool mime = false;
    bool pad = true;
    int32_t line_len = 0;
    std::string line_sep = "\r\n";
    McjB64Encoder(bool u, bool m, bool p, int32_t ll = -1, std::string sep = "\r\n")
        : McjObj(&MCJ_CLS_java_util_Base64_Encoder), url(u), mime(m), pad(p),
          line_len(ll >= 0 ? ll : (m ? 76 : 0)), line_sep(std::move(sep)) {}
};
struct McjB64Decoder : McjObj {
    bool url = false;
    bool mime = false;
    McjB64Decoder(bool u, bool m) : McjObj(&MCJ_CLS_java_util_Base64_Decoder), url(u), mime(m) {}
};
McjObj* rt_Base64_getEncoder() { static McjB64Encoder e(false, false, true); return &e; }
McjObj* rt_Base64_getUrlEncoder() { static McjB64Encoder e(true, false, true); return &e; }
McjObj* rt_Base64_getMimeEncoder() { static McjB64Encoder e(false, true, true, 76, "\r\n"); return &e; }
McjObj* rt_Base64_getDecoder() { static McjB64Decoder d(false, false); return &d; }
McjObj* rt_Base64_getUrlDecoder() { static McjB64Decoder d(true, false); return &d; }
McjObj* rt_Base64_getMimeDecoder() { static McjB64Decoder d(false, true); return &d; }
McjObj* rt_Base64Encoder_withoutPadding(McjObj* self) {
    auto* e = static_cast<McjB64Encoder*>(mcj_check_null(self));
    return mcj_alloc<McjB64Encoder>(e->url, e->mime, false, e->line_len, e->line_sep);
}
static std::string b64_encode_str(const uint8_t* data, size_t len, bool url, bool /*mime*/, bool pad,
                                  int32_t line_len = 0, const std::string& line_sep = "\r\n") {
    const char* tab = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                          : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4 + (line_len > 0 ? (len / 50) * line_sep.size() : 0));
    int32_t col = 0;
    size_t total_chars = pad ? (((len + 2) / 3) * 4) : ((len / 3) * 4 + (len % 3 ? len % 3 + 1 : 0));
    size_t emitted = 0;
    auto push = [&](char c) {
        out.push_back(c);
        ++emitted;
        if (line_len > 0 && ++col == line_len && emitted < total_chars) {
            out += line_sep;
            col = 0;
        }
    };
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = uint32_t(data[i]) << 16;
        if (i + 1 < len) v |= uint32_t(data[i + 1]) << 8;
        if (i + 2 < len) v |= uint32_t(data[i + 2]);
        push(tab[(v >> 18) & 63]);
        push(tab[(v >> 12) & 63]);
        if (i + 1 < len) push(tab[(v >> 6) & 63]);
        else if (pad) push('=');
        if (i + 2 < len) push(tab[v & 63]);
        else if (pad) push('=');
    }
    return out;
}
struct McjB64OutputStream : McjOutputStream {
    McjOutputStream* out = nullptr;
    bool url = false;
    bool pad = true;
    int32_t line_len = 0;
    std::string line_sep;
    std::vector<uint8_t> buf;
    bool closed = false;
    McjB64OutputStream(McjOutputStream* o, const McjB64Encoder* e)
        : McjOutputStream(&MCJ_CLS_java_io_OutputStream), out(o), url(e->url), pad(e->pad),
          line_len(e->line_len), line_sep(e->line_sep) {}
    void os_write(int32_t b) override {
        if (closed) mcj_throw_ioe("Stream is closed");
        buf.push_back(static_cast<uint8_t>(b & 0xFF));
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (closed) mcj_throw_ioe("Stream is closed");
        mcj_check_null(b);
        if (off < 0 || len < 0 || off > b->length - len) mcj_throw_ioobe();
        const auto* p = reinterpret_cast<const uint8_t*>(b->elems.data()) + off;
        buf.insert(buf.end(), p, p + len);
    }
    void os_flush() override { out->os_flush(); }
    void os_close() override {
        if (closed) return;
        closed = true;
        std::string enc = b64_encode_str(buf.data(), buf.size(), url, line_len > 0, pad, line_len, line_sep);
        if (!enc.empty()) {
            auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(enc.size()));
            std::memcpy(arr->elems.data(), enc.data(), enc.size());
            out->os_write_buf(arr, 0, arr->length);
        }
        out->os_flush();
        out->os_close();
    }
    void mcj_trace(McjGcVisitor& v) override { if (out) v.visit(out); }
};
McjObj* rt_Base64Encoder_encodeToString(McjObj* self, McjObj* src) {
    auto* e = static_cast<McjB64Encoder*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(src));
    return mcj_str_from_utf8(b64_encode_str(reinterpret_cast<const uint8_t*>(arr->elems.data()), arr->elems.size(),
                                            e->url, e->mime, e->pad, e->line_len, e->line_sep));
}
McjObj* rt_Base64Encoder_encode(McjObj* self, McjObj* src) {
    auto* e = static_cast<McjB64Encoder*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(src));
    std::string s = b64_encode_str(reinterpret_cast<const uint8_t*>(arr->elems.data()), arr->elems.size(),
                                   e->url, e->mime, e->pad, e->line_len, e->line_sep);
    auto* out = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(s.size()));
    std::memcpy(out->elems.data(), s.data(), s.size());
    return out;
}
McjObj* rt_Base64Encoder_wrap(McjObj* self, McjObj* os) {
    auto* e = static_cast<McjB64Encoder*>(mcj_check_null(self));
    auto* o = static_cast<McjOutputStream*>(mcj_check_null(os));
    return mcj_alloc<McjB64OutputStream>(o, e);
}
static std::vector<int8_t> b64_decode_bytes(const uint8_t* data, size_t len, bool url, bool mime) {
    auto val_of = [url](uint8_t c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (!url && c == '+') return 62;
        if (!url && c == '/') return 63;
        if (url && c == '-') return 62;
        if (url && c == '_') return 63;
        return -1;
    };
    std::vector<int8_t> out;
    uint32_t buf = 0;
    int bits = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = data[i];
        if (c == '=') break;
        int v = val_of(c);
        if (v < 0) {
            if (mime) continue;
            mcj_throw_iae("Illegal base64 character");
        }
        buf = (buf << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<int8_t>((buf >> bits) & 0xFF));
        }
    }
    return out;
}
McjObj* rt_Base64Decoder_decode_B(McjObj* self, McjObj* src) {
    auto* d = static_cast<McjB64Decoder*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(src));
    auto v = b64_decode_bytes(reinterpret_cast<const uint8_t*>(arr->elems.data()), arr->elems.size(), d->url, d->mime);
    auto* out = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(v.size()));
    out->elems = std::move(v);
    return out;
}
McjObj* rt_Base64Decoder_decode_S(McjObj* self, McjObj* src) {
    auto* d = static_cast<McjB64Decoder*>(mcj_check_null(self));
    std::string s = static_cast<McjString*>(mcj_check_null(src))->to_utf8();
    auto v = b64_decode_bytes(reinterpret_cast<const uint8_t*>(s.data()), s.size(), d->url, d->mime);
    auto* out = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(v.size()));
    out->elems = std::move(v);
    return out;
}

// Date & Locale & Scanner
struct McjDateObj : McjObj {
    int64_t time = 0;
    explicit McjDateObj(int64_t t = 0) : McjObj(&MCJ_CLS_java_util_Date), time(t) {}
    bool j_equals(McjObj* o) override { return o && o->klass->cls_id == MCJ_CID_DATE && static_cast<McjDateObj*>(o)->time == time; }
    int32_t j_hashCode() override { return static_cast<int32_t>(time ^ (time >> 32)); }
    int32_t j_compareTo(McjObj* o) override {
        int64_t ot = static_cast<McjDateObj*>(mcj_check_null(o))->time;
        return time < ot ? -1 : (time > ot ? 1 : 0);
    }
};
McjObj* mcj_new_Date() { return mcj_alloc<McjDateObj>(rt_System_currentTimeMillis()); }
void rt_Date_init(McjObj* self) { static_cast<McjDateObj*>(mcj_check_null(self))->time = rt_System_currentTimeMillis(); }
void rt_Date_init_J(McjObj* self, int64_t t) { static_cast<McjDateObj*>(mcj_check_null(self))->time = t; }
int64_t rt_Date_getTime(McjObj* self) { return static_cast<McjDateObj*>(mcj_check_null(self))->time; }
void rt_Date_setTime(McjObj* self, int64_t t) { static_cast<McjDateObj*>(mcj_check_null(self))->time = t; }
int32_t rt_Date_before(McjObj* self, McjObj* when) { return rt_Date_getTime(self) < rt_Date_getTime(when) ? 1 : 0; }
int32_t rt_Date_after(McjObj* self, McjObj* when) { return rt_Date_getTime(self) > rt_Date_getTime(when) ? 1 : 0; }

struct McjLocaleObj : McjObj {
    std::string lang, script, country, variant;
    McjLocaleObj(std::string l = "en", std::string c = "US", std::string v = "", std::string s = "")
        : McjObj(&MCJ_CLS_java_util_Locale),
          lang(std::move(l)), script(std::move(s)), country(std::move(c)), variant(std::move(v)) {}
    static std::string norm_lang(std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    }
    static std::string norm_country(std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        return s;
    }
    static std::string norm_script(std::string s) {
        if (s.empty()) return s;
        s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
        for (size_t i = 1; i < s.size(); ++i) s[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
        return s;
    }
    bool j_equals(McjObj* o) override {
        if (o == this) return true;
        if (!o || o->klass != &MCJ_CLS_java_util_Locale) return false;
        auto* other = static_cast<McjLocaleObj*>(o);
        return lang == other->lang && script == other->script &&
               country == other->country && variant == other->variant;
    }
    int32_t j_hashCode() override {
        auto hstr = [](const std::string& s) -> uint32_t {
            uint32_t h = 0;
            for (unsigned char c : s) h = 31u * h + c;
            return h;
        };
        uint32_t h = hstr(lang);
        h = 31u * h + hstr(script);
        h = 31u * h + hstr(country);
        h = 31u * h + hstr(variant);
        return static_cast<int32_t>(h);
    }
    McjString* j_toString() override {
        if (lang.empty() && country.empty()) {
            return mcj_str_literal("", 0);
        }
        std::string out = lang;
        if (!country.empty() || !variant.empty() || !script.empty()) {
            out.push_back('_');
            out += country;
        }
        if (!variant.empty() || !script.empty()) {
            out.push_back('_');
            out += variant;
        }
        if (!script.empty()) {
            if (!variant.empty()) out.push_back('_');
            out += "#";
            out += script;
        }
        return mcj_str_from_utf8(out);
    }
};
McjObj* mcj_new_Locale() { return mcj_alloc<McjLocaleObj>(); }
McjObj* mcj_locale_root() { static McjLocaleObj r("", ""); return &r; }
McjObj* mcj_locale_us() { static McjLocaleObj u("en", "US"); return &u; }
McjObj* mcj_locale_english() { static McjLocaleObj e("en", ""); return &e; }
void rt_Locale_init_S(McjObj* self, McjObj* l) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(self));
    loc->lang = McjLocaleObj::norm_lang(mcj_obj_to_utf8(mcj_check_null(l)));
    loc->script.clear();
    loc->country.clear();
    loc->variant.clear();
}
void rt_Locale_init_SS(McjObj* self, McjObj* l, McjObj* c) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(self));
    loc->lang = McjLocaleObj::norm_lang(mcj_obj_to_utf8(mcj_check_null(l)));
    loc->script.clear();
    loc->country = McjLocaleObj::norm_country(mcj_obj_to_utf8(mcj_check_null(c)));
    loc->variant.clear();
}
void rt_Locale_init_SSS(McjObj* self, McjObj* l, McjObj* c, McjObj* v) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(self));
    loc->lang = McjLocaleObj::norm_lang(mcj_obj_to_utf8(mcj_check_null(l)));
    loc->script.clear();
    loc->country = McjLocaleObj::norm_country(mcj_obj_to_utf8(mcj_check_null(c)));
    loc->variant = mcj_obj_to_utf8(mcj_check_null(v));
}
McjObj* rt_Locale_getDefault() { return mcj_locale_us(); }
McjObj* rt_Locale_getLanguage(McjObj* self) { return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->lang); }
McjObj* rt_Locale_getCountry(McjObj* self) { return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->country); }
McjObj* rt_Locale_getAvailableLocales() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_util_Locale, 3);
    arr->elems[0] = mcj_locale_root();
    arr->elems[1] = mcj_locale_english();
    arr->elems[2] = mcj_locale_us();
    return arr;
}
McjObj* rt_Locale_getDisplayLanguage(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->lang);
}
McjObj* rt_Locale_getDisplayCountry(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->country);
}
McjObj* rt_Locale_getDisplayName_L(McjObj* self, McjObj* in_locale) {
    mcj_check_null(self);
    mcj_check_null(in_locale);
    return rt_Locale_getDisplayName(self);
}
McjObj* rt_Locale_getScript(McjObj* self) { return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->script); }
McjObj* rt_Locale_getVariant(McjObj* self) { return mcj_str_from_utf8(static_cast<McjLocaleObj*>(mcj_check_null(self))->variant); }
McjObj* rt_Locale_stripExtensions(McjObj* self) { return mcj_check_null(self); }
McjObj* rt_Locale_toLanguageTag(McjObj* self) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(self));
    std::string out = loc->lang;
    if (out.empty()) out = "und";
    else if (out == "iw") out = "he";
    else if (out == "ji") out = "yi";
    else if (out == "in") out = "id";
    if (!loc->script.empty()) { out.push_back('-'); out += loc->script; }
    if (!loc->country.empty()) { out.push_back('-'); out += loc->country; }
    if (!loc->variant.empty()) {
        if (loc->variant == "POSIX") out += "-u-va-posix";
        else { out.push_back('-'); out += loc->variant; }
    }
    return mcj_str_from_utf8(out);
}
static McjObj* make_locale_parts(std::string lang, std::string script, std::string country, std::string variant) {
    lang = McjLocaleObj::norm_lang(lang);
    script = McjLocaleObj::norm_script(script);
    country = McjLocaleObj::norm_country(country);
    if (lang.empty() && script.empty() && country.empty() && variant.empty()) return mcj_locale_root();
    if (lang == "en" && script.empty() && variant.empty()) {
        if (country == "US") return mcj_locale_us();
        if (country.empty()) return mcj_locale_english();
    }
    return mcj_alloc<McjLocaleObj>(std::move(lang), std::move(country), std::move(variant), std::move(script));
}
McjObj* rt_Locale_getInstance_5(McjObj* l, McjObj* s, McjObj* c, McjObj* v, McjObj* /*ext*/) {
    mcj_check_null(l);
    mcj_check_null(s);
    mcj_check_null(c);
    mcj_check_null(v);
    return make_locale_parts(mcj_obj_to_utf8(l), mcj_obj_to_utf8(s), mcj_obj_to_utf8(c), mcj_obj_to_utf8(v));
}
McjObj* rt_Locale_getInstance_SSS(McjObj* l, McjObj* c, McjObj* v) {
    mcj_check_null(l);
    mcj_check_null(c);
    mcj_check_null(v);
    return make_locale_parts(mcj_obj_to_utf8(l), "", mcj_obj_to_utf8(c), mcj_obj_to_utf8(v));
}
McjObj* rt_Locale_of_S(McjObj* l) {
    mcj_check_null(l);
    return make_locale_parts(mcj_obj_to_utf8(l), "", "", "");
}
McjObj* rt_Locale_of_SS(McjObj* l, McjObj* c) {
    mcj_check_null(l);
    mcj_check_null(c);
    return make_locale_parts(mcj_obj_to_utf8(l), "", mcj_obj_to_utf8(c), "");
}
McjObj* rt_Locale_of_SSS(McjObj* l, McjObj* c, McjObj* v) {
    mcj_check_null(l);
    mcj_check_null(c);
    mcj_check_null(v);
    return make_locale_parts(mcj_obj_to_utf8(l), "", mcj_obj_to_utf8(c), mcj_obj_to_utf8(v));
}

struct McjLocaleBuilderObj : McjObj {
    std::string lang, script, country, variant;
    McjLocaleBuilderObj() : McjObj(&MCJ_CLS_java_util_Locale_Builder) {}
};
McjObj* mcj_new_LocaleBuilder() { return mcj_alloc<McjLocaleBuilderObj>(); }
void rt_LocaleBuilder_init(McjObj* self) { mcj_check_null(self); }
McjObj* rt_LocaleBuilder_setLocale(McjObj* self, McjObj* locale) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(locale));
    b->lang = loc->lang;
    b->script = loc->script;
    b->country = loc->country;
    b->variant = loc->variant;
    return b;
}
McjObj* rt_LocaleBuilder_setLanguage(McjObj* self, McjObj* lang) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    b->lang = lang ? McjLocaleObj::norm_lang(mcj_obj_to_utf8(lang)) : std::string();
    return b;
}
McjObj* rt_LocaleBuilder_setRegion(McjObj* self, McjObj* region) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    b->country = region ? McjLocaleObj::norm_country(mcj_obj_to_utf8(region)) : std::string();
    return b;
}
McjObj* rt_LocaleBuilder_setScript(McjObj* self, McjObj* script) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    b->script = script ? McjLocaleObj::norm_script(mcj_obj_to_utf8(script)) : std::string();
    return b;
}
McjObj* rt_LocaleBuilder_setVariant(McjObj* self, McjObj* variant) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    b->variant = variant ? mcj_obj_to_utf8(variant) : std::string();
    return b;
}
McjObj* rt_LocaleBuilder_clear(McjObj* self) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    b->lang.clear();
    b->script.clear();
    b->country.clear();
    b->variant.clear();
    return b;
}
McjObj* rt_LocaleBuilder_clearExtensions(McjObj* self) { return mcj_check_null(self); }
McjObj* rt_LocaleBuilder_build(McjObj* self) {
    auto* b = static_cast<McjLocaleBuilderObj*>(mcj_check_null(self));
    return make_locale_parts(b->lang, b->script, b->country, b->variant);
}

namespace {
struct DfsOptStr {
    bool present = true;
    std::u16string val;
    DfsOptStr() = default;
    explicit DfsOptStr(std::u16string v) : present(true), val(std::move(v)) {}
    bool operator==(const DfsOptStr& o) const {
        if (present != o.present) return false;
        return !present || val == o.val;
    }
    McjObj* to_java() const { return present ? mcj_str_from_u16(val) : nullptr; }
    void from_java(McjObj* s) {
        if (!s) { present = false; val.clear(); }
        else {
            auto* ms = static_cast<McjString*>(s);
            present = true;
            val.assign(ms->data.data(), ms->data.size());
        }
    }
};
} // namespace

struct McjDecimalFormatSymbolsObj : McjObj {
    McjLocaleObj* locale = nullptr;
    McjObj* currency = nullptr;
    char16_t zero_digit = u'0';
    char16_t grouping_sep = u',';
    char16_t decimal_sep = u'.';
    char16_t per_mill = u'\u2030';
    char16_t percent = u'%';
    char16_t digit = u'#';
    char16_t pattern_sep = u';';
    char16_t minus_sign = u'-';
    char16_t exponential = u'E';
    char16_t monetary_decimal_sep = u'.';
    char16_t monetary_grouping_sep = u',';
    std::u16string per_mill_text{u"\u2030"};
    std::u16string percent_text{u"%"};
    std::u16string minus_sign_text{u"-"};
    DfsOptStr infinity{u"\u221E"};
    DfsOptStr nan{u"NaN"};
    DfsOptStr currency_symbol{u"\u00A4"};
    DfsOptStr intl_currency_symbol{u"XXX"};
    std::u16string exponent_sep{u"E"};

    McjDecimalFormatSymbolsObj() : McjObj(&MCJ_CLS_java_text_DecimalFormatSymbols) {}
    void init_from_locale(McjLocaleObj* loc) {
        locale = loc ? loc : static_cast<McjLocaleObj*>(mcj_locale_us());
        currency = nullptr;
        zero_digit = u'0';
        grouping_sep = u',';
        decimal_sep = u'.';
        per_mill = u'\u2030';
        percent = u'%';
        digit = u'#';
        pattern_sep = u';';
        minus_sign = u'-';
        exponential = u'E';
        per_mill_text.assign(1, per_mill);
        percent_text.assign(1, percent);
        minus_sign_text.assign(1, minus_sign);
        infinity = DfsOptStr(u"\u221E");
        nan = DfsOptStr(u"NaN");
        currency_symbol = DfsOptStr(u"\u00A4");
        intl_currency_symbol = DfsOptStr(u"XXX");
        exponent_sep = u"E";

        const std::string& l = locale->lang;
        const std::string& c = locale->country;
        if (l == "fr" || l == "cs" || l == "sk" || l == "ru" || l == "uk" ||
            l == "bg" || l == "pl" || l == "fi" || l == "sv" || l == "nb" ||
            l == "nn" || l == "et" || l == "lv" || l == "lt" || l == "hu") {
            decimal_sep = u',';
            grouping_sep = (l == "fr") ? u'\u202F' : u'\u00A0';
        } else if (l == "de" || l == "es" || l == "it" || l == "pt" || l == "nl" ||
                   l == "da" || l == "tr" || l == "vi" || l == "id" || l == "ro" ||
                   l == "el" || l == "hr" || l == "sl" || l == "sr") {
            if (l == "es" && (c == "US" || c == "MX")) {
                decimal_sep = u'.';
                grouping_sep = u',';
            } else {
                decimal_sep = u',';
                grouping_sep = u'.';
            }
        }
        monetary_decimal_sep = decimal_sep;
        monetary_grouping_sep = grouping_sep;

        if (c == "US") {
            currency_symbol = DfsOptStr(u"$");
            intl_currency_symbol = DfsOptStr(u"USD");
        } else if (c == "GB") {
            currency_symbol = DfsOptStr(u"\u00A3");
            intl_currency_symbol = DfsOptStr(u"GBP");
        } else if (c == "JP") {
            currency_symbol = DfsOptStr(u"\u00A5");
            intl_currency_symbol = DfsOptStr(u"JPY");
        } else if (c == "CA") {
            currency_symbol = DfsOptStr(u"$");
            intl_currency_symbol = DfsOptStr(u"CAD");
        } else if (c == "CN") {
            currency_symbol = DfsOptStr(u"\u00A5");
            intl_currency_symbol = DfsOptStr(u"CNY");
        } else if (c == "DE" || c == "FR" || c == "ES" || c == "IT" || c == "NL" ||
                   c == "BE" || c == "AT" || c == "PT" || c == "FI" || c == "IE" ||
                   c == "GR" || c == "LU" || c == "SK" || c == "SI" || c == "EE" ||
                   c == "LV" || c == "LT" || c == "HR") {
            currency_symbol = DfsOptStr(u"\u20AC");
            intl_currency_symbol = DfsOptStr(u"EUR");
        }
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (locale) v.visit(locale);
        if (currency) v.visit(currency);
    }
    McjObj* j_clone() override {
        McjGcKeep _ks(this);
        auto* cp = mcj_alloc<McjDecimalFormatSymbolsObj>();
        cp->locale = locale;
        cp->currency = currency;
        cp->zero_digit = zero_digit;
        cp->grouping_sep = grouping_sep;
        cp->decimal_sep = decimal_sep;
        cp->per_mill = per_mill;
        cp->percent = percent;
        cp->digit = digit;
        cp->pattern_sep = pattern_sep;
        cp->minus_sign = minus_sign;
        cp->exponential = exponential;
        cp->monetary_decimal_sep = monetary_decimal_sep;
        cp->monetary_grouping_sep = monetary_grouping_sep;
        cp->per_mill_text = per_mill_text;
        cp->percent_text = percent_text;
        cp->minus_sign_text = minus_sign_text;
        cp->infinity = infinity;
        cp->nan = nan;
        cp->currency_symbol = currency_symbol;
        cp->intl_currency_symbol = intl_currency_symbol;
        cp->exponent_sep = exponent_sep;
        return cp;
    }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        if (!o || o->klass != &MCJ_CLS_java_text_DecimalFormatSymbols) return false;
        auto* d = static_cast<McjDecimalFormatSymbolsObj*>(o);
        return zero_digit == d->zero_digit && grouping_sep == d->grouping_sep &&
               decimal_sep == d->decimal_sep && per_mill == d->per_mill &&
               percent == d->percent && digit == d->digit &&
               pattern_sep == d->pattern_sep && minus_sign == d->minus_sign &&
               exponential == d->exponential &&
               monetary_decimal_sep == d->monetary_decimal_sep &&
               monetary_grouping_sep == d->monetary_grouping_sep &&
               per_mill_text == d->per_mill_text &&
               percent_text == d->percent_text &&
               minus_sign_text == d->minus_sign_text &&
               infinity == d->infinity && nan == d->nan &&
               currency_symbol == d->currency_symbol &&
               intl_currency_symbol == d->intl_currency_symbol &&
               exponent_sep == d->exponent_sep;
    }
    int32_t j_hashCode() override {
        uint32_t h = zero_digit;
        h = h * 37u + grouping_sep;
        h = h * 37u + decimal_sep;
        h = h * 37u + percent;
        h = h * 37u + minus_sign;
        h = h * 37u + static_cast<uint32_t>(std::hash<std::u16string>{}(exponent_sep));
        if (currency_symbol.present) {
            h = h * 37u + static_cast<uint32_t>(std::hash<std::u16string>{}(currency_symbol.val));
        }
        return static_cast<int32_t>(h);
    }
};

McjObj* mcj_new_DecimalFormatSymbols() { return mcj_alloc<McjDecimalFormatSymbolsObj>(); }
void rt_DFS_init(McjObj* self) {
    static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))
        ->init_from_locale(static_cast<McjLocaleObj*>(mcj_locale_us()));
}
void rt_DFS_init_L(McjObj* self, McjObj* locale) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(locale));
    d->init_from_locale(loc);
}
McjObj* rt_DFS_getInstance() {
    auto* d = mcj_alloc<McjDecimalFormatSymbolsObj>();
    d->init_from_locale(static_cast<McjLocaleObj*>(mcj_locale_us()));
    return d;
}
McjObj* rt_DFS_getInstance_L(McjObj* locale) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(locale));
    McjGcKeep _kl(loc);
    auto* d = mcj_alloc<McjDecimalFormatSymbolsObj>();
    d->init_from_locale(loc);
    return d;
}
McjObj* rt_DFS_getLocale(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->locale; }
int32_t rt_DFS_getZeroDigit(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->zero_digit; }
void rt_DFS_setZeroDigit(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->zero_digit = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getGroupingSeparator(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->grouping_sep; }
void rt_DFS_setGroupingSeparator(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->grouping_sep = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getDecimalSeparator(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->decimal_sep; }
void rt_DFS_setDecimalSeparator(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->decimal_sep = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getPerMill(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->per_mill; }
void rt_DFS_setPerMill(McjObj* self, int32_t c) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    d->per_mill = static_cast<char16_t>(c & 0xFFFF);
    d->per_mill_text.assign(1, d->per_mill);
}
int32_t rt_DFS_getPercent(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->percent; }
void rt_DFS_setPercent(McjObj* self, int32_t c) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    d->percent = static_cast<char16_t>(c & 0xFFFF);
    d->percent_text.assign(1, d->percent);
}
int32_t rt_DFS_getDigit(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->digit; }
void rt_DFS_setDigit(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->digit = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getPatternSeparator(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->pattern_sep; }
void rt_DFS_setPatternSeparator(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->pattern_sep = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getMinusSign(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->minus_sign; }
void rt_DFS_setMinusSign(McjObj* self, int32_t c) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    d->minus_sign = static_cast<char16_t>(c & 0xFFFF);
    d->minus_sign_text.assign(1, d->minus_sign);
}
int32_t rt_DFS_getExponentialSymbol(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->exponential; }
void rt_DFS_setExponentialSymbol(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->exponential = static_cast<char16_t>(c & 0xFFFF); }
McjObj* rt_DFS_getPerMillText(McjObj* self) { return mcj_str_from_u16(static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->per_mill_text); }
void rt_DFS_setPerMillText(McjObj* self, McjObj* s) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    if (ms->data.empty()) mcj_throw_iae("perMillText must not be empty");
    d->per_mill_text.assign(ms->data.data(), ms->data.size());
    d->per_mill = d->per_mill_text[0];
}
McjObj* rt_DFS_getPercentText(McjObj* self) { return mcj_str_from_u16(static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->percent_text); }
void rt_DFS_setPercentText(McjObj* self, McjObj* s) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    if (ms->data.empty()) mcj_throw_iae("percentText must not be empty");
    d->percent_text.assign(ms->data.data(), ms->data.size());
    d->percent = d->percent_text[0];
}
McjObj* rt_DFS_getMinusSignText(McjObj* self) { return mcj_str_from_u16(static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->minus_sign_text); }
void rt_DFS_setMinusSignText(McjObj* self, McjObj* s) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    if (ms->data.empty()) mcj_throw_iae("minusSignText must not be empty");
    d->minus_sign_text.assign(ms->data.data(), ms->data.size());
    d->minus_sign = d->minus_sign_text[0];
}
McjObj* rt_DFS_getCurrency(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->currency; }
void rt_DFS_setCurrency(McjObj* self, McjObj* cur) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    d->currency = mcj_check_null(cur);
}
int32_t rt_DFS_getMonetaryDecimalSeparator(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->monetary_decimal_sep; }
void rt_DFS_setMonetaryDecimalSeparator(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->monetary_decimal_sep = static_cast<char16_t>(c & 0xFFFF); }
int32_t rt_DFS_getMonetaryGroupingSeparator(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->monetary_grouping_sep; }
void rt_DFS_setMonetaryGroupingSeparator(McjObj* self, int32_t c) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->monetary_grouping_sep = static_cast<char16_t>(c & 0xFFFF); }
McjObj* rt_DFS_getInfinity(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->infinity.to_java(); }
void rt_DFS_setInfinity(McjObj* self, McjObj* s) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->infinity.from_java(s); }
McjObj* rt_DFS_getNaN(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->nan.to_java(); }
void rt_DFS_setNaN(McjObj* self, McjObj* s) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->nan.from_java(s); }
McjObj* rt_DFS_getCurrencySymbol(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->currency_symbol.to_java(); }
void rt_DFS_setCurrencySymbol(McjObj* self, McjObj* s) { static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->currency_symbol.from_java(s); }
McjObj* rt_DFS_getInternationalCurrencySymbol(McjObj* self) { return static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->intl_currency_symbol.to_java(); }
void rt_DFS_setInternationalCurrencySymbol(McjObj* self, McjObj* s) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    d->intl_currency_symbol.from_java(s);
    d->currency = nullptr;
}
McjObj* rt_DFS_getExponentSeparator(McjObj* self) { return mcj_str_from_u16(static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self))->exponent_sep); }
void rt_DFS_setExponentSeparator(McjObj* self, McjObj* s) {
    auto* d = static_cast<McjDecimalFormatSymbolsObj*>(mcj_check_null(self));
    auto* ms = static_cast<McjString*>(mcj_check_null(s));
    d->exponent_sep.assign(ms->data.data(), ms->data.size());
}
McjObj* rt_Locale_getBaseLocale(McjObj* self) {
    auto* loc = static_cast<McjLocaleObj*>(mcj_check_null(self));
    McjGcKeep _kl(loc);
    const McjClassInfo* ci = mcj_find_class_info("sun/util/locale/BaseLocale");
    if (!ci) return nullptr;
    McjTrampolineFn fn = nullptr;
    for (uint32_t i = 0; i < ci->method_count; ++i) {
        const auto& m = ci->methods[i];
        if (m.invoke && std::strcmp(m.name, "<clinit>") == 0 && std::strcmp(m.desc, "()V") == 0) {
            m.invoke(nullptr, nullptr, 0);
        } else if (m.invoke && std::strcmp(m.name, "getInstance") == 0 &&
                   std::strcmp(m.desc, "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Lsun/util/locale/BaseLocale;") == 0) {
            fn = m.invoke;
        }
    }
    if (!fn) return nullptr;
    McjString* ls = mcj_str_from_utf8(loc->lang);
    McjGcKeep _k0(ls);
    McjString* ss = mcj_str_from_utf8(loc->script);
    McjGcKeep _k1(ss);
    McjString* cs = mcj_str_from_utf8(loc->country);
    McjGcKeep _k2(cs);
    McjString* vs = mcj_str_from_utf8(loc->variant);
    McjGcKeep _k3(vs);
    McjSlot args[4];
    args[0].r = ls;
    args[1].r = ss;
    args[2].r = cs;
    args[3].r = vs;
    return fn(nullptr, args, 4).r;
}

struct McjScannerObj : McjObj {
    std::string data;
    size_t pos = 0;
    std::string delim_regex = "\\s+";
    McjScannerObj() : McjObj(&MCJ_CLS_java_util_Scanner) {}
    void skip_delim() {
        while (pos < data.size() && std::isspace(static_cast<unsigned char>(data[pos]))) ++pos;
    }
    bool j_hasNext() override { return rt_Scanner_hasNext(this) != 0; }
    McjObj* j_next() override { return rt_Scanner_next(this); }
};
McjObj* mcj_new_Scanner() { return mcj_alloc<McjScannerObj>(); }
void rt_Scanner_init_S(McjObj* self, McjObj* source) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    sc->data = static_cast<McjString*>(mcj_check_null(source))->to_utf8();
    sc->pos = 0;
}
void rt_Scanner_init_IS(McjObj* self, McjObj* is) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    auto* b = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(mcj_check_null(is)));
    sc->data.assign(reinterpret_cast<const char*>(b->elems.data()), b->elems.size());
    sc->pos = 0;
}
void rt_Scanner_init_File(McjObj* self, McjObj* file) {
    McjObj* fis = mcj_new_FileInputStream();
    rt_FIS_init_File(fis, file);
    rt_Scanner_init_IS(self, fis);
    rt_InputStream_close(fis);
}
void rt_Scanner_init_Readable(McjObj* self, McjObj* r) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    mcj_check_null(r);
    sc->data.clear();
    if (mcj_instanceof(r, &MCJ_CLS_java_io_Reader)) {
        auto* buf = static_cast<McjCharArray*>(mcj_new_prim_array(5, 4096));
        for (;;) {
            int32_t n = rt_Reader_read_CII(r, buf, 0, 4096);
            if (n < 0) break;
            if (n > 0) sc->data += mcj_str_from_utf16(buf->elems.data(), static_cast<size_t>(n))->to_utf8();
        }
    } else {
        auto* cb = rt_CharBuffer_allocate(4096);
        auto fn = find_user_method_rec(r->klass, "read", "(Ljava/nio/CharBuffer;)I");
        if (fn) {
            for (;;) {
                rt_Buffer_clear(cb);
                McjSlot a[1]; a[0].r = cb;
                int32_t n = fn(r, a, 1).i;
                if (n < 0) break;
                if (n > 0) {
                    rt_Buffer_flip(cb);
                    sc->data += mcj_obj_to_utf8(cb);
                }
            }
        }
    }
    sc->pos = 0;
}
int32_t rt_Scanner_hasNext(McjObj* self) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    size_t p = sc->pos;
    while (p < sc->data.size() && std::isspace(static_cast<unsigned char>(sc->data[p]))) ++p;
    return p < sc->data.size() ? 1 : 0;
}
int32_t rt_Scanner_hasNextLine(McjObj* self) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    return sc->pos < sc->data.size() ? 1 : 0;
}
McjObj* rt_Scanner_next(McjObj* self) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    sc->skip_delim();
    if (sc->pos >= sc->data.size()) mcj_throw_nsee();
    size_t start = sc->pos;
    while (sc->pos < sc->data.size() && !std::isspace(static_cast<unsigned char>(sc->data[sc->pos]))) ++sc->pos;
    return mcj_str_from_utf8(sc->data.substr(start, sc->pos - start));
}
int32_t rt_Scanner_hasNextInt(McjObj* self) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    size_t save = sc->pos;
    if (!rt_Scanner_hasNext(sc)) return 0;
    McjObj* tok = rt_Scanner_next(sc);
    sc->pos = save;
    try { (void)rt_Integer_parseInt(tok); return 1; } catch (McjObj*) { return 0; }
}
McjObj* rt_Scanner_nextLine(McjObj* self) {
    auto* sc = static_cast<McjScannerObj*>(mcj_check_null(self));
    if (sc->pos >= sc->data.size()) mcj_throw_nsee("No line found");
    size_t start = sc->pos;
    while (sc->pos < sc->data.size() && sc->data[sc->pos] != '\n') ++sc->pos;
    size_t end = sc->pos;
    if (sc->pos < sc->data.size() && sc->data[sc->pos] == '\n') ++sc->pos;
    if (end > start && sc->data[end - 1] == '\r') --end;
    return mcj_str_from_utf8(sc->data.substr(start, end - start));
}
int32_t rt_Scanner_nextInt(McjObj* self) { return rt_Integer_parseInt(rt_Scanner_next(self)); }
int64_t rt_Scanner_nextLong(McjObj* self) { return rt_Long_parseLong(rt_Scanner_next(self)); }
double rt_Scanner_nextDouble(McjObj* self) { return rt_Double_parseDouble(rt_Scanner_next(self)); }
McjObj* rt_Scanner_useDelimiter(McjObj* self, McjObj* pat) {
    static_cast<McjScannerObj*>(mcj_check_null(self))->delim_regex = mcj_obj_to_utf8(pat);
    return self;
}
void rt_Scanner_close(McjObj* self) { static_cast<McjScannerObj*>(mcj_check_null(self))->data.clear(); }

// ===========================================================================
// 6. java.util.regex.Pattern & Matcher
// ===========================================================================
namespace {
// Compact backtracking Java regex engine used when std::regex (ES2011) rejects
// a pattern (e.g. positive/negative lookbehind (?<=...) / (?<!...), atomic
// groups (?>...), or constructs unsupported by the platform std::regex).
struct JavaRegex {
    enum class Kind : uint8_t {
        EMPTY, LIT, ANY, CLASS, ANCHOR, SEQ, ALT, GROUP, QUANT, LOOKAHEAD, LOOKBEHIND, BACKREF
    };
    struct CharBits {
        uint64_t w[4] = {0, 0, 0, 0};
        void set(uint8_t c) noexcept { w[c >> 6] |= (uint64_t{1} << (c & 63)); }
        bool test(uint8_t c) const noexcept { return (w[c >> 6] & (uint64_t{1} << (c & 63))) != 0; }
        void merge(const CharBits& o) noexcept { for (int i = 0; i < 4; ++i) w[i] |= o.w[i]; }
        void invert() noexcept { for (int i = 0; i < 4; ++i) w[i] = ~w[i]; }
        void fold_ascii_icase() noexcept {
            for (int c = 'a'; c <= 'z'; ++c) {
                uint8_t lo = static_cast<uint8_t>(c);
                uint8_t hi = static_cast<uint8_t>(c - ('a' - 'A'));
                if (test(lo) || test(hi)) { set(lo); set(hi); }
            }
        }
    };
    struct Node {
        Kind kind = Kind::EMPTY;
        uint8_t lit = 0;
        uint8_t qmode = 0; // 0=greedy, 1=lazy, 2=possessive
        bool flag = false; // icase (LIT/BACKREF), dotall (ANY), multiline (ANCHOR), positive (LOOK*)
        int32_t a = -1;    // child / gidx / class index
        int32_t b = 0;     // min_rep / min_len / gidx (GROUP: 0=nc, >0=cap, -1=atomic)
        int32_t c = 0;     // max_rep (-1=inf) / max_len
        std::vector<int32_t> kids;
    };
    static constexpr int32_t kMaxLookbehind = 1000000;
    static constexpr int32_t kMaxParseDepth = 256;
    static constexpr int32_t kMaxEvalDepth = 1024;
    static constexpr uint32_t kMaxSteps = 4000000u;

    std::vector<Node> nodes;
    std::vector<CharBits> classes;
    int32_t root = 0;
    int32_t group_count = 0;

    static bool is_word(uint8_t c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    }
    static uint8_t to_lower_ascii(uint8_t c) noexcept {
        return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + ('a' - 'A')) : c;
    }
    static void add_shorthand(CharBits& cb, char s) noexcept {
        CharBits tmp;
        bool neg = (s == 'D' || s == 'W' || s == 'S');
        char lo = static_cast<char>(neg ? (s + ('a' - 'A')) : s);
        for (int v = 0; v < 256; ++v) {
            uint8_t c = static_cast<uint8_t>(v);
            bool m = false;
            if (lo == 'd') m = (c >= '0' && c <= '9');
            else if (lo == 'w') m = is_word(c);
            else if (lo == 's') m = (c == ' ' || c == '\t' || c == '\n' || c == '\x0B' || c == '\f' || c == '\r');
            if (m != neg) tmp.set(c);
        }
        cb.merge(tmp);
    }

    struct Parser {
        const std::string& s;
        size_t pos = 0;
        bool icase = false;
        bool multiline = false;
        bool dotall = false;
        bool comments = false;
        int32_t depth = 0;
        JavaRegex& re;
        std::string& err;

        int32_t add(Node n) {
            int32_t id = static_cast<int32_t>(re.nodes.size());
            re.nodes.push_back(std::move(n));
            return id;
        }
        int32_t fail(const char* msg) {
            if (err.empty()) err = msg;
            return -1;
        }
        void skip_comments() {
            if (!comments) return;
            while (pos < s.size()) {
                char c = s[pos];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\x0B') { ++pos; continue; }
                if (c == '#') { while (pos < s.size() && s[pos] != '\n' && s[pos] != '\r') ++pos; continue; }
                break;
            }
        }
        bool parse_hex(size_t count, uint32_t& out) {
            if (pos + count > s.size()) return false;
            uint32_t v = 0;
            for (size_t i = 0; i < count; ++i) {
                char c = s[pos + i];
                uint32_t d = 0;
                if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
                else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
                else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
                else return false;
                v = (v << 4) | d;
            }
            pos += count;
            out = v;
            return true;
        }
        bool parse_escape_char(uint32_t& out, bool in_class) {
            if (pos >= s.size()) { fail("Trailing backslash"); return false; }
            char c = s[pos++];
            switch (c) {
                case 'n': out = '\n'; return true;
                case 'r': out = '\r'; return true;
                case 't': out = '\t'; return true;
                case 'f': out = '\f'; return true;
                case 'a': out = '\x07'; return true;
                case 'e': out = '\x1B'; return true;
                case 'v': out = '\x0B'; return true;
                case 'x': {
                    if (pos < s.size() && s[pos] == '{') {
                        ++pos;
                        size_t st = pos;
                        while (pos < s.size() && s[pos] != '}') ++pos;
                        if (pos >= s.size() || pos == st) { fail("Illegal hexadecimal escape"); return false; }
                        size_t len = pos - st;
                        pos = st;
                        if (len > 8 || !parse_hex(len, out) || out > 0x10FFFFu) { fail("Illegal hexadecimal escape"); return false; }
                        ++pos; // '}'
                        return true;
                    }
                    if (!parse_hex(2, out)) { fail("Illegal hexadecimal escape"); return false; }
                    return true;
                }
                case 'u':
                    if (!parse_hex(4, out)) { fail("Illegal Unicode escape"); return false; }
                    return true;
                case '0': {
                    uint32_t v = 0;
                    if (pos < s.size() && s[pos] >= '0' && s[pos] <= '7') {
                        char first = s[pos++];
                        v = static_cast<uint32_t>(first - '0');
                        if (pos < s.size() && s[pos] >= '0' && s[pos] <= '7') {
                            v = (v << 3) | static_cast<uint32_t>(s[pos++] - '0');
                            if (first <= '3' && pos < s.size() && s[pos] >= '0' && s[pos] <= '7') {
                                v = (v << 3) | static_cast<uint32_t>(s[pos++] - '0');
                            }
                        }
                    } else if (in_class) {
                        v = 0;
                    }
                    out = v;
                    return true;
                }
                default:
                    out = static_cast<uint8_t>(c);
                    return true;
            }
        }
        int32_t make_codepoint_node(uint32_t cp) {
            if (cp < 0x80u) {
                Node n; n.kind = Kind::LIT; n.lit = static_cast<uint8_t>(cp); n.flag = icase;
                return add(std::move(n));
            }
            uint8_t buf[4];
            size_t len = 0;
            if (cp < 0x800u) {
                buf[len++] = static_cast<uint8_t>(0xC0u | (cp >> 6));
                buf[len++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
            } else if (cp < 0x10000u) {
                buf[len++] = static_cast<uint8_t>(0xE0u | (cp >> 12));
                buf[len++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
                buf[len++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
            } else {
                buf[len++] = static_cast<uint8_t>(0xF0u | (cp >> 18));
                buf[len++] = static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu));
                buf[len++] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu));
                buf[len++] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu));
            }
            Node seq; seq.kind = Kind::SEQ;
            for (size_t i = 0; i < len; ++i) {
                Node b; b.kind = Kind::LIT; b.lit = buf[i];
                seq.kids.push_back(add(std::move(b)));
            }
            return add(std::move(seq));
        }
        int32_t parse_class() {
            ++pos; // '['
            bool neg = false;
            if (pos < s.size() && s[pos] == '^') { neg = true; ++pos; }
            CharBits cb;
            bool first = true;
            while (pos < s.size()) {
                if (s[pos] == ']' && !first) {
                    ++pos;
                    if (icase) cb.fold_ascii_icase();
                    if (neg) cb.invert();
                    int32_t cid = static_cast<int32_t>(re.classes.size());
                    re.classes.push_back(cb);
                    Node n; n.kind = Kind::CLASS; n.a = cid;
                    return add(std::move(n));
                }
                first = false;
                bool is_single = false;
                uint32_t lo = 0;
                if (s[pos] == '\\') {
                    ++pos;
                    if (pos >= s.size()) return fail("Unclosed character class");
                    char c = s[pos];
                    if (c == 'd' || c == 'D' || c == 'w' || c == 'W' || c == 's' || c == 'S') {
                        add_shorthand(cb, c);
                        ++pos;
                    } else {
                        if (!parse_escape_char(lo, true)) return -1;
                        is_single = true;
                    }
                } else {
                    lo = static_cast<uint8_t>(s[pos++]);
                    is_single = true;
                }
                if (is_single && pos + 1 < s.size() && s[pos] == '-' && s[pos + 1] != ']') {
                    ++pos; // '-'
                    uint32_t hi = 0;
                    if (s[pos] == '\\') {
                        ++pos;
                        if (pos >= s.size()) return fail("Unclosed character class");
                        char c = s[pos];
                        if (c == 'd' || c == 'D' || c == 'w' || c == 'W' || c == 's' || c == 'S') {
                            return fail("Illegal character range");
                        }
                        if (!parse_escape_char(hi, true)) return -1;
                    } else {
                        hi = static_cast<uint8_t>(s[pos++]);
                    }
                    if (hi < lo) return fail("Illegal character range");
                    if (lo <= 255u) {
                        uint32_t lim = std::min<uint32_t>(hi, 255u);
                        for (uint32_t v = lo; v <= lim; ++v) cb.set(static_cast<uint8_t>(v));
                    }
                } else if (is_single && lo <= 255u) {
                    cb.set(static_cast<uint8_t>(lo));
                }
            }
            return fail("Unclosed character class");
        }
        bool parse_uint(int32_t& out) {
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
            int64_t v = 0;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                v = v * 10 + (s[pos++] - '0');
                if (v > INT32_MAX) return false;
            }
            out = static_cast<int32_t>(v);
            return true;
        }
        bool compute_len_bounds(int32_t id, int32_t& min_l, int32_t& max_l) const {
            const Node& n = re.nodes[static_cast<size_t>(id)];
            switch (n.kind) {
                case Kind::EMPTY: case Kind::ANCHOR: case Kind::LOOKAHEAD: case Kind::LOOKBEHIND:
                    min_l = 0; max_l = 0; return true;
                case Kind::LIT: case Kind::ANY: case Kind::CLASS:
                    min_l = 1; max_l = 1; return true;
                case Kind::BACKREF:
                    return false;
                case Kind::GROUP:
                    return compute_len_bounds(n.a, min_l, max_l);
                case Kind::SEQ: {
                    int64_t mn = 0, mx = 0;
                    for (int32_t k : n.kids) {
                        int32_t cmn = 0, cmx = 0;
                        if (!compute_len_bounds(k, cmn, cmx)) return false;
                        mn = std::min<int64_t>(mn + cmn, kMaxLookbehind + 1);
                        if (mx < 0 || cmx < 0) mx = -1;
                        else {
                            mx += cmx;
                            if (mx > kMaxLookbehind) mx = -1;
                        }
                    }
                    min_l = static_cast<int32_t>(std::min<int64_t>(mn, kMaxLookbehind));
                    max_l = static_cast<int32_t>(mx);
                    return true;
                }
                case Kind::ALT: {
                    int32_t mn = INT32_MAX, mx = 0;
                    for (int32_t k : n.kids) {
                        int32_t cmn = 0, cmx = 0;
                        if (!compute_len_bounds(k, cmn, cmx)) return false;
                        if (cmn < mn) mn = cmn;
                        if (mx < 0 || cmx < 0) mx = -1;
                        else if (cmx > mx) mx = cmx;
                    }
                    min_l = (mn == INT32_MAX) ? 0 : mn;
                    max_l = mx;
                    return true;
                }
                case Kind::QUANT: {
                    int32_t cmn = 0, cmx = 0;
                    if (!compute_len_bounds(n.a, cmn, cmx)) return false;
                    int64_t mn = static_cast<int64_t>(n.b) * cmn;
                    min_l = static_cast<int32_t>(std::min<int64_t>(mn, kMaxLookbehind));
                    if (n.c == 0) max_l = 0;
                    else if (n.c < 0 || cmx < 0) max_l = -1;
                    else {
                        int64_t mx = static_cast<int64_t>(n.c) * cmx;
                        max_l = (mx > kMaxLookbehind) ? -1 : static_cast<int32_t>(mx);
                    }
                    return true;
                }
            }
            min_l = 0; max_l = -1; return true;
        }
        int32_t parse_group() {
            ++pos; // '('
            if (++depth > kMaxParseDepth) return fail("Pattern nested too deeply");
            struct DepthGuard { int32_t& d; ~DepthGuard() { --d; } } _dg{depth};
            bool save_ic = icase, save_ml = multiline, save_da = dotall, save_cm = comments;
            auto restore = [&]() { icase = save_ic; multiline = save_ml; dotall = save_da; comments = save_cm; };
            if (pos < s.size() && s[pos] == '?') {
                ++pos;
                if (pos >= s.size()) return fail("Unclosed group");
                char c = s[pos];
                if (c == ':' || c == '>' || c == '=' || c == '!') {
                    ++pos;
                    int32_t inner = parse_alt();
                    if (inner < 0) return -1;
                    if (pos >= s.size() || s[pos] != ')') return fail("Unclosed group");
                    ++pos;
                    restore();
                    if (c == ':') {
                        const Node& in_node = re.nodes[static_cast<size_t>(inner)];
                        if (in_node.kind == Kind::EMPTY && in_node.flag) {
                            Node n; n.kind = Kind::EMPTY; n.flag = false;
                            return add(std::move(n));
                        }
                        return inner;
                    }
                    Node n;
                    if (c == '>') { n.kind = Kind::GROUP; n.a = inner; n.b = -1; }
                    else { n.kind = Kind::LOOKAHEAD; n.a = inner; n.flag = (c == '='); }
                    return add(std::move(n));
                }
                if (c == '<' && pos + 1 < s.size() && (s[pos + 1] == '=' || s[pos + 1] == '!')) {
                    bool positive = (s[pos + 1] == '=');
                    pos += 2;
                    int32_t inner = parse_alt();
                    if (inner < 0) return -1;
                    if (pos >= s.size() || s[pos] != ')') return fail("Unclosed group");
                    ++pos;
                    restore();
                    int32_t mn = 0, mx = 0;
                    if (!compute_len_bounds(inner, mn, mx)) return fail("Look-behind group does not have an obvious maximum length");
                    Node n; n.kind = Kind::LOOKBEHIND; n.a = inner; n.flag = positive; n.b = mn; n.c = mx;
                    return add(std::move(n));
                }
                // Inline flags (?imsx-imsx) or (?imsx-imsx:...)
                bool on = true;
                bool any_flag = false;
                while (pos < s.size() && s[pos] != ')' && s[pos] != ':') {
                    char fc = s[pos++];
                    if (fc == '-') { on = false; any_flag = true; }
                    else if (fc == 'i') { icase = on; any_flag = true; }
                    else if (fc == 'm') { multiline = on; any_flag = true; }
                    else if (fc == 's') { dotall = on; any_flag = true; }
                    else if (fc == 'x') { comments = on; any_flag = true; }
                    else if (fc == 'd' || fc == 'u' || fc == 'U') { any_flag = true; }
                    else return fail("Unknown inline modifier");
                }
                if (!any_flag || pos >= s.size()) return fail("Unclosed inline modifier");
                if (s[pos] == ')') {
                    ++pos;
                    Node n; n.kind = Kind::EMPTY; n.flag = true; // bare inline-flag directive (not quantifiable)
                    return add(std::move(n));
                }
                ++pos; // ':'
                int32_t inner = parse_alt();
                if (inner < 0) return -1;
                if (pos >= s.size() || s[pos] != ')') return fail("Unclosed group");
                ++pos;
                restore();
                const Node& in_node = re.nodes[static_cast<size_t>(inner)];
                if (in_node.kind == Kind::EMPTY && in_node.flag) {
                    Node n; n.kind = Kind::EMPTY; n.flag = false;
                    return add(std::move(n));
                }
                return inner;
            }
            int32_t gidx = ++re.group_count;
            int32_t inner = parse_alt();
            if (inner < 0) return -1;
            if (pos >= s.size() || s[pos] != ')') return fail("Unclosed group");
            ++pos;
            restore();
            Node n; n.kind = Kind::GROUP; n.a = inner; n.b = gidx;
            return add(std::move(n));
        }
        int32_t parse_atom() {
            skip_comments();
            if (pos >= s.size()) return -1;
            char c = s[pos];
            if (c == '(') return parse_group();
            if (c == '[') return parse_class();
            if (c == '.') {
                ++pos;
                Node n; n.kind = Kind::ANY; n.flag = dotall;
                return add(std::move(n));
            }
            if (c == '^' || c == '$') {
                ++pos;
                Node n; n.kind = Kind::ANCHOR; n.lit = static_cast<uint8_t>(c); n.flag = multiline;
                return add(std::move(n));
            }
            if (c == '\\') {
                ++pos;
                if (pos >= s.size()) return fail("Trailing backslash");
                char e = s[pos];
                if (e == 'A' || e == 'Z' || e == 'z' || e == 'b' || e == 'B') {
                    ++pos;
                    Node n; n.kind = Kind::ANCHOR; n.lit = static_cast<uint8_t>(e);
                    return add(std::move(n));
                }
                if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S') {
                    ++pos;
                    CharBits cb;
                    add_shorthand(cb, e);
                    int32_t cid = static_cast<int32_t>(re.classes.size());
                    re.classes.push_back(cb);
                    Node n; n.kind = Kind::CLASS; n.a = cid;
                    return add(std::move(n));
                }
                if (e >= '1' && e <= '9') {
                    int32_t ref = e - '0';
                    ++pos;
                    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
                        int32_t next = ref * 10 + (s[pos] - '0');
                        if (next > re.group_count) break;
                        ref = next;
                        ++pos;
                    }
                    Node n; n.kind = Kind::BACKREF; n.a = ref; n.flag = icase;
                    return add(std::move(n));
                }
                uint32_t cp = 0;
                if (!parse_escape_char(cp, false)) return -1;
                return make_codepoint_node(cp);
            }
            if (c == '*' || c == '+' || c == '?' || c == '{') return fail("Dangling meta character");
            ++pos;
            Node n; n.kind = Kind::LIT; n.lit = static_cast<uint8_t>(c); n.flag = icase;
            return add(std::move(n));
        }
        int32_t parse_seq() {
            Node seq; seq.kind = Kind::SEQ;
            while (pos < s.size()) {
                skip_comments();
                if (pos >= s.size() || s[pos] == '|' || s[pos] == ')') break;
                int32_t atom = parse_atom();
                if (atom < 0) return -1;
                skip_comments();
                const Node& an = re.nodes[static_cast<size_t>(atom)];
                bool is_flag_dir = (an.kind == Kind::EMPTY && an.flag);
                if (!is_flag_dir && pos < s.size() && (s[pos] == '*' || s[pos] == '+' || s[pos] == '?' || s[pos] == '{')) {
                    char q = s[pos++];
                    int32_t mn = 0, mx = -1;
                    if (q == '*') { mn = 0; mx = -1; }
                    else if (q == '+') { mn = 1; mx = -1; }
                    else if (q == '?') { mn = 0; mx = 1; }
                    else {
                        if (!parse_uint(mn)) return fail("Illegal repetition");
                        if (pos < s.size() && s[pos] == ',') {
                            ++pos;
                            if (pos < s.size() && s[pos] == '}') { mx = -1; ++pos; }
                            else if (parse_uint(mx) && pos < s.size() && s[pos] == '}') {
                                ++pos;
                                if (mx < mn) return fail("Illegal repetition range");
                            } else return fail("Illegal repetition");
                        } else if (pos < s.size() && s[pos] == '}') {
                            mx = mn; ++pos;
                        } else return fail("Illegal repetition");
                    }
                    uint8_t mode = 0;
                    if (pos < s.size() && s[pos] == '?') { mode = 1; ++pos; }
                    else if (pos < s.size() && s[pos] == '+') { mode = 2; ++pos; }
                    Node qn; qn.kind = Kind::QUANT; qn.a = atom; qn.b = mn; qn.c = mx; qn.qmode = mode;
                    atom = add(std::move(qn));
                }
                seq.kids.push_back(atom);
            }
            if (seq.kids.empty()) { Node e; e.kind = Kind::EMPTY; return add(std::move(e)); }
            if (seq.kids.size() == 1) return seq.kids[0];
            return add(std::move(seq));
        }
        int32_t parse_alt() {
            int32_t first = parse_seq();
            if (first < 0) return -1;
            if (pos >= s.size() || s[pos] != '|') return first;
            Node alt; alt.kind = Kind::ALT;
            alt.kids.push_back(first);
            while (pos < s.size() && s[pos] == '|') {
                ++pos;
                int32_t br = parse_seq();
                if (br < 0) return -1;
                alt.kids.push_back(br);
            }
            return add(std::move(alt));
        }
    };

    static std::unique_ptr<JavaRegex> compile(const std::string& expr, bool icase, bool multiline, bool dotall,
                                              bool comments, std::string& err) {
        auto re = std::make_unique<JavaRegex>();
        Parser p{expr, 0, icase, multiline, dotall, comments, 0, *re, err};
        int32_t r = p.parse_alt();
        if (r < 0) return nullptr;
        p.skip_comments();
        if (p.pos != expr.size()) {
            if (err.empty()) err = "Unmatched closing ')'";
            return nullptr;
        }
        re->root = r;
        return re;
    }

    struct Cont {
        void* ctx;
        bool (*fn)(void*, size_t);
        bool operator()(size_t p) const { return fn(ctx, p); }
    };
    template <typename F>
    static Cont make_cont(F& f) noexcept {
        return { &f, [](void* c, size_t p) -> bool { return (*static_cast<F*>(c))(p); } };
    }
    struct Eval {
        const JavaRegex& re;
        const std::string& in;
        std::vector<std::pair<int32_t, int32_t>>& groups;
        int32_t depth = 0;
        uint32_t steps = 0;

        bool match_single(const Node& n, uint8_t ch) const noexcept {
            if (n.kind == Kind::LIT) return n.flag ? (to_lower_ascii(ch) == to_lower_ascii(n.lit)) : (ch == n.lit);
            if (n.kind == Kind::ANY) return n.flag || (ch != '\n' && ch != '\r');
            if (n.kind == Kind::CLASS) return re.classes[static_cast<size_t>(n.a)].test(ch);
            return false;
        }
        static bool is_single(const Node& n) noexcept {
            return n.kind == Kind::LIT || n.kind == Kind::ANY || n.kind == Kind::CLASS;
        }
        struct DepthGuard {
            int32_t& d;
            explicit DepthGuard(int32_t& ref) noexcept : d(ref) { ++d; }
            ~DepthGuard() { --d; }
        };
        int32_t unwrap_nc(int32_t id) const noexcept {
            while (re.nodes[static_cast<size_t>(id)].kind == Kind::GROUP &&
                   re.nodes[static_cast<size_t>(id)].b == 0) {
                id = re.nodes[static_cast<size_t>(id)].a;
            }
            return id;
        }
        bool eval_seq(const std::vector<int32_t>& kids, size_t idx, size_t pos, Cont cont) {
            const size_t len = in.size();
            while (idx < kids.size()) {
                if (++steps > kMaxSteps) return false;
                const Node& kn = re.nodes[static_cast<size_t>(unwrap_nc(kids[idx]))];
                if (kn.kind == Kind::EMPTY) { ++idx; continue; }
                if (is_single(kn)) {
                    if (pos >= len || !match_single(kn, static_cast<uint8_t>(in[pos]))) return false;
                    ++pos; ++idx; continue;
                }
                break;
            }
            if (idx >= kids.size()) return cont(pos);
            if (idx + 1 == kids.size()) return eval(kids[idx], pos, cont);
            DepthGuard _dg(depth);
            if (depth > kMaxEvalDepth) return false;
            auto next = [&](size_t p) { return eval_seq(kids, idx + 1, p, cont); };
            return eval(kids[idx], pos, make_cont(next));
        }
        bool eval_quant(int32_t child, int32_t min_r, int32_t max_r, uint8_t mode, int32_t rep, size_t pos, Cont cont) {
            if (++steps > kMaxSteps) return false;
            DepthGuard _dg(depth);
            if (depth > kMaxEvalDepth) return false;
            if (max_r >= 0 && rep == max_r) return cont(pos);
            if (mode == 1) { // lazy
                if (rep >= min_r && cont(pos)) return true;
                auto more = [&](size_t p) {
                    if (rep >= min_r && p == pos) return false;
                    return eval_quant(child, min_r, max_r, mode, rep + 1, p, cont);
                };
                return eval(child, pos, make_cont(more));
            }
            // greedy
            auto more = [&](size_t p) {
                if (rep >= min_r && p == pos) return cont(p);
                return eval_quant(child, min_r, max_r, mode, rep + 1, p, cont);
            };
            if (eval(child, pos, make_cont(more))) return true;
            if (rep >= min_r) return cont(pos);
            return false;
        }
        bool eval(int32_t id, size_t pos, Cont cont) {
            if (++steps > kMaxSteps || depth > kMaxEvalDepth) return false;
            id = unwrap_nc(id);
            const Node& n = re.nodes[static_cast<size_t>(id)];
            const size_t len = in.size();
            switch (n.kind) {
                case Kind::EMPTY:
                    return cont(pos);
                case Kind::LIT: case Kind::ANY: case Kind::CLASS:
                    if (pos >= len || !match_single(n, static_cast<uint8_t>(in[pos]))) return false;
                    return cont(pos + 1);
                case Kind::ANCHOR: {
                    bool ok = false;
                    switch (static_cast<char>(n.lit)) {
                        case '^':
                            ok = (pos == 0) || (n.flag && pos < len &&
                                 (in[pos - 1] == '\n' || (in[pos - 1] == '\r' && in[pos] != '\n')));
                            break;
                        case '$':
                            if (n.flag) {
                                ok = (pos == len) || (pos < len &&
                                     (in[pos] == '\r' || (in[pos] == '\n' && (pos == 0 || in[pos - 1] != '\r'))));
                            } else {
                                ok = (pos == len) ||
                                     (pos + 1 == len && (in[pos] == '\n' || in[pos] == '\r')) ||
                                     (pos + 2 == len && in[pos] == '\r' && in[pos + 1] == '\n');
                            }
                            break;
                        case 'A': ok = (pos == 0); break;
                        case 'z': ok = (pos == len); break;
                        case 'Z':
                            ok = (pos == len) ||
                                 (pos + 1 == len && (in[pos] == '\n' || in[pos] == '\r')) ||
                                 (pos + 2 == len && in[pos] == '\r' && in[pos + 1] == '\n');
                            break;
                        case 'b': case 'B': {
                            bool lw = pos > 0 && is_word(static_cast<uint8_t>(in[pos - 1]));
                            bool rw = pos < len && is_word(static_cast<uint8_t>(in[pos]));
                            ok = (static_cast<char>(n.lit) == 'b') ? (lw != rw) : (lw == rw);
                            break;
                        }
                    }
                    return ok && cont(pos);
                }
                case Kind::SEQ:
                    ++depth;
                    { bool r = eval_seq(n.kids, 0, pos, cont); --depth; return r; }
                case Kind::ALT:
                    ++depth;
                    for (int32_t k : n.kids) {
                        if (eval(k, pos, cont)) { --depth; return true; }
                    }
                    --depth;
                    return false;
                case Kind::GROUP: {
                    if (n.b == 0) return eval(n.a, pos, cont);
                    if (n.b < 0) { // atomic (?>...)
                        auto saved = groups;
                        size_t mend = 0;
                        auto cap = [&](size_t e) { mend = e; return true; };
                        ++depth;
                        bool hit = eval(n.a, pos, make_cont(cap));
                        --depth;
                        if (!hit) { groups = std::move(saved); return false; }
                        if (cont(mend)) return true;
                        groups = std::move(saved);
                        return false;
                    }
                    auto prev = groups[static_cast<size_t>(n.b)];
                    auto done = [&](size_t e) {
                        groups[static_cast<size_t>(n.b)] = {static_cast<int32_t>(pos), static_cast<int32_t>(e)};
                        if (cont(e)) return true;
                        groups[static_cast<size_t>(n.b)] = prev;
                        return false;
                    };
                    ++depth;
                    bool r = eval(n.a, pos, make_cont(done));
                    --depth;
                    return r;
                }
                case Kind::QUANT: {
                    int32_t cid = unwrap_nc(n.a);
                    const Node& ch = re.nodes[static_cast<size_t>(cid)];
                    if (ch.kind == Kind::EMPTY) return cont(pos);
                    if (ch.kind == Kind::ANCHOR) return (n.b == 0) ? cont(pos) : eval(cid, pos, cont);
                    if (is_single(ch)) {
                        size_t max_k = (n.c < 0) ? (len - pos) : std::min<size_t>(static_cast<size_t>(n.c), len - pos);
                        size_t min_k = static_cast<size_t>(n.b);
                        if (max_k < min_k) return false;
                        if (n.qmode == 1) { // lazy iterative
                            for (size_t k = 0; ; ++k) {
                                if (k >= min_k && cont(pos + k)) return true;
                                if (k == max_k || !match_single(ch, static_cast<uint8_t>(in[pos + k]))) return false;
                            }
                        }
                        size_t cnt = 0;
                        while (cnt < max_k && match_single(ch, static_cast<uint8_t>(in[pos + cnt]))) ++cnt;
                        if (cnt < min_k) return false;
                        if (n.qmode == 2) return cont(pos + cnt); // possessive
                        for (size_t k = cnt; ; --k) {
                            if (cont(pos + k)) return true;
                            if (k == min_k) return false;
                        }
                    }
                    if (n.qmode == 2) { // possessive compound
                        auto saved = groups;
                        size_t cur = pos;
                        int32_t rep = 0;
                        while (n.c < 0 || rep < n.c) {
                            size_t mend = 0;
                            auto cap = [&](size_t e) { mend = e; return true; };
                            ++depth;
                            bool hit = eval(n.a, cur, make_cont(cap));
                            --depth;
                            if (!hit || (rep >= n.b && mend == cur)) break;
                            cur = mend;
                            ++rep;
                        }
                        if (rep < n.b || !cont(cur)) { groups = std::move(saved); return false; }
                        return true;
                    }
                    return eval_quant(cid, n.b, n.c, n.qmode, 0, pos, cont);
                }
                case Kind::LOOKAHEAD: {
                    auto saved = groups;
                    auto ok = [](size_t) { return true; };
                    ++depth;
                    bool hit = eval(n.a, pos, make_cont(ok));
                    --depth;
                    if (!n.flag) {
                        groups = std::move(saved);
                        return !hit && cont(pos);
                    }
                    if (!hit) { groups = std::move(saved); return false; }
                    if (cont(pos)) return true;
                    groups = std::move(saved);
                    return false;
                }
                case Kind::LOOKBEHIND: {
                    auto saved = groups;
                    size_t mn = static_cast<size_t>(n.b);
                    bool hit = false;
                    if (pos >= mn) {
                        size_t hi = (n.c < 0) ? pos : std::min(static_cast<size_t>(n.c), pos);
                        auto eq = [&](size_t e) { return e == pos; };
                        ++depth;
                        for (size_t l = mn; l <= hi && steps <= kMaxSteps; ++l) {
                            if (eval(n.a, pos - l, make_cont(eq))) { hit = true; break; }
                        }
                        --depth;
                    }
                    if (!n.flag) {
                        groups = std::move(saved);
                        return !hit && cont(pos);
                    }
                    if (!hit) { groups = std::move(saved); return false; }
                    if (cont(pos)) return true;
                    groups = std::move(saved);
                    return false;
                }
                case Kind::BACKREF: {
                    if (n.a <= 0 || static_cast<size_t>(n.a) >= groups.size()) return false;
                    auto [gs, ge] = groups[static_cast<size_t>(n.a)];
                    if (gs < 0) return false;
                    size_t gl = static_cast<size_t>(ge - gs);
                    if (pos + gl > len) return false;
                    for (size_t i = 0; i < gl; ++i) {
                        uint8_t a = static_cast<uint8_t>(in[static_cast<size_t>(gs) + i]);
                        uint8_t b = static_cast<uint8_t>(in[pos + i]);
                        if (n.flag ? (to_lower_ascii(a) != to_lower_ascii(b)) : (a != b)) return false;
                    }
                    return cont(pos + gl);
                }
            }
            return false;
        }
    };

    bool match_at(const std::string& input, size_t start, bool full,
                  std::vector<std::pair<int32_t, int32_t>>& out_groups) const {
        std::vector<std::pair<int32_t, int32_t>> groups(static_cast<size_t>(group_count + 1), {-1, -1});
        Eval ev{*this, input, groups};
        auto finish = [&](size_t end) {
            if (full && end != input.size()) return false;
            groups[0] = {static_cast<int32_t>(start), static_cast<int32_t>(end)};
            return true;
        };
        if (!ev.eval(root, start, make_cont(finish))) return false;
        out_groups = std::move(groups);
        return true;
    }
    bool find_from(const std::string& input, size_t start,
                   std::vector<std::pair<int32_t, int32_t>>& out_groups) const {
        for (size_t p = start; p <= input.size(); ++p) {
            if (match_at(input, p, false, out_groups)) return true;
        }
        return false;
    }
};
} // namespace

struct McjPatternObj : McjObj {
    std::string raw;
    int32_t flags = 0;
    std::regex re;
    std::unique_ptr<JavaRegex> custom;
    std::map<std::string, int32_t> named_groups;
    McjPatternObj(std::string r, int32_t f, std::regex compiled, std::map<std::string, int32_t> ng = {})
        : McjObj(&MCJ_CLS_java_util_regex_Pattern), raw(std::move(r)), flags(f), re(std::move(compiled)), named_groups(std::move(ng)) {}
    McjPatternObj(std::string r, int32_t f, std::unique_ptr<JavaRegex> compiled, std::map<std::string, int32_t> ng = {})
        : McjObj(&MCJ_CLS_java_util_regex_Pattern), raw(std::move(r)), flags(f), custom(std::move(compiled)), named_groups(std::move(ng)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(raw); }
};

struct McjMatcherObj : McjObj {
    McjPatternObj* pat = nullptr;
    std::string input;
    std::smatch match;
    bool has_match = false;
    bool is_snapshot = false;
    std::vector<std::pair<int32_t, int32_t>> snap_groups;
    size_t search_pos = 0;
    size_t append_pos = 0;
    McjMatcherObj(McjPatternObj* p, std::string in)
        : McjObj(&MCJ_CLS_java_util_regex_Matcher), pat(p), input(std::move(in)) {}
    void mcj_trace(McjGcVisitor& v) override { if (pat) v.visit(pat); }
};

static const void* const kVptrMatcher = mcj_init_vptr<McjMatcherObj>(nullptr, std::string());
static inline McjMatcherObj* as_matcher(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrMatcher ? static_cast<McjMatcherObj*>(o) : nullptr;
}

static std::string escape_regex_literal(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (std::strchr(".^$|()[]{}+*?\\", c)) out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

static std::string translate_java_regex(const std::string& raw, std::regex_constants::syntax_option_type& opts, bool& dotall,
                                        bool for_java_engine = false) {
    std::string out;
    out.reserve(raw.size() + 16);
    size_t i = 0;
    // Strip leading inline flags like (?i), (?m), (?s), (?d), (?u), (?im)
    while (!for_java_engine && i + 3 <= raw.size() && raw[i] == '(' && raw[i + 1] == '?') {
        size_t j = i + 2;
        bool valid = (j < raw.size() && raw[j] != ')');
        while (j < raw.size() && raw[j] != ')') {
            char c = raw[j];
            if (c != 'i' && c != 'm' && c != 's' && c != 'd' && c != 'u' && c != 'U' && c != 'x' && c != '-') {
                valid = false; break;
            }
            ++j;
        }
        if (!valid || j >= raw.size()) break;
        bool on = true;
        for (size_t k = i + 2; k < j; ++k) {
            char c = raw[k];
            if (c == '-') on = false;
            else if (c == 'i' && on) opts |= std::regex::icase;
            else if (c == 'm' && on) opts |= std::regex::multiline;
            else if (c == 's' && on) dotall = true;
        }
        i = j + 1;
    }
    auto map_prop = [](const std::string& prop, bool neg) -> std::string {
        std::string cls;
        if (prop == "InCombiningDiacriticalMarks" || prop == "Mn" || prop == "M" || prop == "Mc" || prop == "Me") {
            // Combining marks are multi-byte UTF-8 U+0300..U+036F (CC 80..CD AF)
            return neg ? "." : "(?:\\xCC[\\x80-\\xBF]|\\xCD[\\x80-\\xAF])";
        }
        if (prop == "Lower" || prop == "Ll") cls = "a-z";
        else if (prop == "Upper" || prop == "Lu" || prop == "Lt") cls = "A-Z";
        else if (prop == "Alpha" || prop == "L" || prop == "Lo" || prop == "Lm" || prop == "IsAlphabetic") cls = "A-Za-z";
        else if (prop == "Digit" || prop == "Nd" || prop == "N") cls = "0-9";
        else if (prop == "Alnum") cls = "A-Za-z0-9";
        else if (prop == "XDigit") cls = "0-9A-Fa-f";
        else if (prop == "Space" || prop == "Z" || prop == "Zs" || prop == "IsWhite_Space" || prop == "IsWhitespace") cls = " \\t\\n\\x0B\\f\\r";
        else if (prop == "Blank") cls = " \\t";
        else if (prop == "Punct" || prop == "P") cls = "!\"#$%&'()*+,\\-./:;<=>?@\\[\\\\\\]^_`{|}~";
        else if (prop == "ASCII") cls = "\\x00-\\x7F";
        else if (prop == "Cntrl" || prop == "Cc") cls = "\\x00-\\x1F\\x7F";
        else if (prop == "Graph") cls = "\\x21-\\x7E";
        else if (prop == "Print") cls = "\\x20-\\x7E";
        else if (prop == "S" || prop == "Sc" || prop == "Sm" || prop == "So") cls = "$+<=>^`|~";
        else if (prop == "javaJavaIdentifierStart") cls = "A-Za-z_$";
        else if (prop == "javaJavaIdentifierPart") cls = "A-Za-z0-9_$";
        else return neg ? "[^]" : "[\\x00-\\x7F]";
        return neg ? ("[^" + cls + "]") : ("[" + cls + "]");
    };
    bool in_class = false;
    bool class_start = false;
    // Stack of paren-group icase flags for scoped (?i:...) / (?-i:...) groups.
    std::vector<bool> icase_stack;
    bool cur_icase = (opts & std::regex::icase) != 0;
    while (i < raw.size()) {
        char c = raw[i];
        if (c == '\\' && i + 1 < raw.size()) {
            class_start = false;
            char n = raw[i + 1];
            if (n == 'Q') {
                size_t e = raw.find("\\E", i + 2);
                if (e == std::string::npos) {
                    out += escape_regex_literal(raw.substr(i + 2));
                    break;
                }
                out += escape_regex_literal(raw.substr(i + 2, e - (i + 2)));
                i = e + 2;
                continue;
            }
            if (n == 'E') { i += 2; continue; }
            if (!for_java_engine && !in_class && n == 'A') { out.push_back('^'); i += 2; continue; }
            if (!for_java_engine && !in_class && (n == 'Z' || n == 'z')) { out.push_back('$'); i += 2; continue; }
            if (!in_class && n == 'R') { out += "(?:\\r\\n|[\\n\\v\\f\\r])"; i += 2; continue; }
            if (!in_class && n == 'h') { out += "[ \\t]"; i += 2; continue; }
            if (!in_class && n == 'v') { out += "[\\n\\x0B\\f\\r]"; i += 2; continue; }
            if ((n == 'p' || n == 'P') && i + 2 < raw.size() && raw[i + 2] == '{') {
                size_t close = raw.find('}', i + 3);
                if (close != std::string::npos) {
                    std::string prop = raw.substr(i + 3, close - (i + 3));
                    out += map_prop(prop, n == 'P');
                    i = close + 1;
                    continue;
                }
            }
            if ((n == 'p' || n == 'P') && i + 2 < raw.size()) {
                out += map_prop(std::string(1, raw[i + 2]), n == 'P');
                i += 3;
                continue;
            }
            out.push_back(c);
            out.push_back(n);
            i += 2;
            continue;
        }
        if (in_class) {
            if (c == '^' && class_start) {
                out.push_back(c);
                ++i;
                continue;
            }
            if (c == ']' && !class_start) {
                in_class = false;
                out.push_back(c);
                ++i;
                continue;
            }
            if (c == ']' && class_start) {
                out += "\\]";
                class_start = false;
                ++i;
                continue;
            }
            class_start = false;
            out.push_back(c);
            ++i;
            continue;
        }
        if (c == '[') {
            in_class = true;
            class_start = true;
            out.push_back(c);
            ++i;
            continue;
        }
        // Scoped inline flag groups: (?i:...) / (?-i:...) -> (?:...)
        if (!for_java_engine && c == '(' && i + 2 < raw.size() && raw[i + 1] == '?') {
            size_t j = i + 2;
            bool flags_ok = false;
            while (j < raw.size() && raw[j] != ':' && raw[j] != ')') {
                char fc = raw[j];
                if (fc != 'i' && fc != 'm' && fc != 's' && fc != 'd' && fc != 'u' && fc != 'U' && fc != 'x' && fc != '-') break;
                flags_ok = true;
                ++j;
            }
            if (flags_ok && j < raw.size() && raw[j] == ':') {
                bool next_ic = cur_icase;
                bool on = true;
                for (size_t k = i + 2; k < j; ++k) {
                    if (raw[k] == '-') on = false;
                    else if (raw[k] == 'i') next_ic = on;
                }
                icase_stack.push_back(cur_icase);
                cur_icase = next_ic;
                out += "(?:";
                i = j + 1;
                continue;
            }
            if (flags_ok && j < raw.size() && raw[j] == ')') {
                bool on = true;
                for (size_t k = i + 2; k < j; ++k) {
                    if (raw[k] == '-') on = false;
                    else if (raw[k] == 'i') cur_icase = on;
                    else if (raw[k] == 'm' && on) opts |= std::regex::multiline;
                    else if (raw[k] == 's') dotall = on;
                }
                i = j + 1;
                continue;
            }
        }
        if (c == '(') {
            icase_stack.push_back(cur_icase);
            out.push_back(c);
            ++i;
            continue;
        }
        if (c == ')' && !icase_stack.empty()) {
            cur_icase = icase_stack.back();
            icase_stack.pop_back();
            out.push_back(c);
            ++i;
            continue;
        }
        // Java allows quantifiers on ^ and $ anchors; ECMAScript std::regex forbids them.
        if (!for_java_engine && (c == '^' || c == '$') && i + 1 < raw.size() &&
            (raw[i + 1] == '?' || raw[i + 1] == '*' || raw[i + 1] == '+')) {
            char q = raw[i + 1];
            i += 2;
            if (i < raw.size() && (raw[i] == '?' || raw[i] == '+')) ++i;
            if (q == '+') out.push_back(c);
            else out += "(?:)";
            continue;
        }
        if (!for_java_engine && c == '.' && dotall) {
            out += "[\\s\\S]";
            ++i;
            continue;
        }
        // Convert possessive quantifiers ++, *+, ?+ to greedy +, *, ?
        if (!for_java_engine && (c == '+' || c == '*' || c == '?') && i + 1 < raw.size() && raw[i + 1] == '+') {
            out.push_back(c);
            i += 2;
            continue;
        }
        if (!for_java_engine && cur_icase && !(opts & std::regex::icase) &&
            ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
            char lo = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
            char hi = static_cast<char>(lo - ('a' - 'A'));
            out.push_back('['); out.push_back(hi); out.push_back(lo); out.push_back(']');
            ++i;
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

static std::string extract_named_groups(const std::string& raw, std::map<std::string, int32_t>& ng) {
    std::string out;
    out.reserve(raw.size());
    bool in_class = false;
    bool escaped = false;
    int32_t gidx = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (escaped) { out.push_back(c); escaped = false; continue; }
        if (c == '\\') { out.push_back(c); escaped = true; continue; }
        if (c == '[' && !in_class) { in_class = true; out.push_back(c); continue; }
        if (c == ']' && in_class) { in_class = false; out.push_back(c); continue; }
        if (!in_class && c == '(') {
            if (i + 3 < raw.size() && raw[i + 1] == '?' && raw[i + 2] == '<' && raw[i + 3] != '=' && raw[i + 3] != '!') {
                size_t close = raw.find('>', i + 3);
                if (close != std::string::npos) {
                    std::string name = raw.substr(i + 3, close - (i + 3));
                    ng[name] = ++gidx;
                    out.push_back('(');
                    i = close;
                    continue;
                }
            } else if (i + 1 >= raw.size() || raw[i + 1] != '?') {
                ++gidx;
            }
        }
        out.push_back(c);
    }
    return out;
}
McjObj* rt_Pattern_compile(McjObj* regex) { return rt_Pattern_compile_I(regex, 0); }
McjObj* rt_Pattern_compile_I(McjObj* regex, int32_t flags) {
    mcj_check_null(regex);
    std::string raw = static_cast<McjString*>(regex)->to_utf8();
    auto opts = std::regex::ECMAScript;
    if (flags & 2) opts |= std::regex::icase;
    if (flags & 8) opts |= std::regex::multiline;
    bool dotall = (flags & 32) != 0;
    std::map<std::string, int32_t> ng;
    std::string stripped = (flags & 16) ? escape_regex_literal(raw) : extract_named_groups(raw, ng);
    std::string expr = (flags & 16) ? stripped : translate_java_regex(stripped, opts, dotall);
    try {
        return mcj_alloc<McjPatternObj>(raw, flags, std::regex(expr, opts), std::move(ng));
    } catch (const std::regex_error& e) {
        std::string jerr;
        if (!(flags & 16)) {
            auto jopts = std::regex::ECMAScript;
            bool jdotall = (flags & 32) != 0;
            std::string jexpr = translate_java_regex(stripped, jopts, jdotall, /*for_java_engine=*/true);
            if (auto compiled = JavaRegex::compile(jexpr, (flags & 2) != 0, (flags & 8) != 0,
                                                   (flags & 32) != 0, (flags & 4) != 0, jerr)) {
                return mcj_alloc<McjPatternObj>(raw, flags, std::move(compiled), std::move(ng));
            }
        }
        mcj_throw_pattern_syntax(!jerr.empty() ? jerr.c_str() : e.what());
    }
}
int32_t rt_Pattern_matches(McjObj* regex, McjObj* input) {
    McjObj* p = rt_Pattern_compile(regex);
    McjObj* m = rt_Pattern_matcher(p, input);
    return rt_Matcher_matches(m);
}
McjObj* rt_Pattern_quote(McjObj* s) {
    mcj_check_null(s);
    return mcj_str_from_utf8(escape_regex_literal(static_cast<McjString*>(s)->to_utf8()));
}
McjObj* rt_Pattern_matcher(McjObj* self, McjObj* input) {
    auto* p = static_cast<McjPatternObj*>(mcj_check_null(self));
    mcj_check_null(input);
    McjGcKeep _kp(p);
    return mcj_alloc<McjMatcherObj>(p, mcj_obj_to_utf8(input));
}
McjObj* rt_Pattern_pattern(McjObj* self) { return mcj_str_from_utf8(static_cast<McjPatternObj*>(mcj_check_null(self))->raw); }
int32_t rt_Pattern_flags(McjObj* self) { return static_cast<McjPatternObj*>(mcj_check_null(self))->flags; }
McjObj* rt_Pattern_split(McjObj* self, McjObj* input) { return rt_Pattern_split_I(self, input, 0); }
McjObj* rt_Pattern_split_I(McjObj* self, McjObj* input, int32_t limit) {
    auto* p = static_cast<McjPatternObj*>(mcj_check_null(self));
    mcj_check_null(input);
    McjGcKeep _kp(p);
    std::string in = mcj_obj_to_utf8(input);
    std::vector<std::string> parts;
    size_t idx = 0;
    bool limited = limit > 0;
    if (p->custom) {
        size_t pos = 0;
        std::vector<std::pair<int32_t, int32_t>> groups;
        while (pos <= in.size() && p->custom->find_from(in, pos, groups)) {
            size_t mpos = static_cast<size_t>(groups[0].first);
            size_t mlen = static_cast<size_t>(groups[0].second - groups[0].first);
            pos = (mlen == 0) ? (mpos + 1) : (mpos + mlen);
            if (idx == 0 && mpos == 0 && mlen == 0 && !in.empty()) continue;
            if (limited && static_cast<int32_t>(parts.size()) >= limit - 1) break;
            parts.push_back(in.substr(idx, mpos - idx));
            idx = mpos + mlen;
        }
    } else {
        auto it = std::sregex_iterator(in.begin(), in.end(), p->re);
        auto end = std::sregex_iterator();
        for (; it != end; ++it) {
            size_t mpos = static_cast<size_t>(it->position());
            size_t mlen = static_cast<size_t>(it->length());
            // Java Pattern.split skips zero-width match at index 0 for non-empty input
            if (idx == 0 && mpos == 0 && mlen == 0 && !in.empty()) continue;
            if (limited && static_cast<int32_t>(parts.size()) >= limit - 1) break;
            parts.push_back(in.substr(idx, mpos - idx));
            idx = mpos + mlen;
        }
    }
    if (idx == 0) {
        auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, 1);
        McjGcKeep _ka(arr);
        arr->elems[0] = mcj_str_from_utf8(in);
        return arr;
    }
    parts.push_back(in.substr(idx));
    if (limit == 0) {
        while (!parts.empty() && parts.back().empty()) parts.pop_back();
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, static_cast<int32_t>(parts.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < parts.size(); ++i) arr->elems[i] = mcj_str_from_utf8(parts[i]);
    return arr;
}

int32_t rt_Matcher_matches(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (m->pat->custom) {
        m->is_snapshot = true;
        m->has_match = m->pat->custom->match_at(m->input, 0, true, m->snap_groups);
        return m->has_match ? 1 : 0;
    }
    m->is_snapshot = false;
    m->has_match = std::regex_match(m->input, m->match, m->pat->re);
    return m->has_match ? 1 : 0;
}
int32_t rt_Matcher_lookingAt(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (m->pat->custom) {
        m->is_snapshot = true;
        m->has_match = m->pat->custom->match_at(m->input, 0, false, m->snap_groups);
        return m->has_match ? 1 : 0;
    }
    m->is_snapshot = false;
    m->has_match = std::regex_search(m->input, m->match, m->pat->re, std::regex_constants::match_continuous);
    return m->has_match ? 1 : 0;
}
int32_t rt_Matcher_find(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (m->search_pos > m->input.size()) { m->has_match = false; return 0; }
    if (m->pat->custom) {
        m->is_snapshot = true;
        m->has_match = m->pat->custom->find_from(m->input, m->search_pos, m->snap_groups);
        if (m->has_match) {
            size_t st = static_cast<size_t>(m->snap_groups[0].first);
            size_t en = static_cast<size_t>(m->snap_groups[0].second);
            m->search_pos = (en == st) ? (en + 1) : en;
        }
        return m->has_match ? 1 : 0;
    }
    m->is_snapshot = false;
    auto flags = (m->search_pos > 0) ? std::regex_constants::match_prev_avail : std::regex_constants::match_default;
    m->has_match = std::regex_search(m->input.cbegin() + static_cast<ptrdiff_t>(m->search_pos),
                                     m->input.cend(), m->match, m->pat->re, flags);
    if (m->has_match) {
        size_t st = static_cast<size_t>(m->match[0].first - m->input.cbegin());
        size_t en = static_cast<size_t>(m->match[0].second - m->input.cbegin());
        m->search_pos = (en == st) ? (en + 1) : en;
    }
    return m->has_match ? 1 : 0;
}
int32_t rt_Matcher_find_I(McjObj* self, int32_t start) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (start < 0 || static_cast<size_t>(start) > m->input.size()) mcj_throw_ioobe();
    m->search_pos = static_cast<size_t>(start);
    return rt_Matcher_find(m);
}
McjObj* rt_Matcher_group(McjObj* self) { return rt_Matcher_group_I(self, 0); }
McjObj* rt_Matcher_group_I(McjObj* self, int32_t g) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (!m->has_match) mcj_throw_ise("No match found");
    if (m->is_snapshot) {
        if (g < 0 || static_cast<size_t>(g) >= m->snap_groups.size()) mcj_throw_ioobe("No group");
        auto [s, e] = m->snap_groups[static_cast<size_t>(g)];
        if (s < 0) return nullptr;
        return mcj_str_from_utf8(m->input.substr(static_cast<size_t>(s), static_cast<size_t>(e - s)));
    }
    if (g < 0 || static_cast<size_t>(g) >= m->match.size()) mcj_throw_ioobe("No group");
    if (!m->match[static_cast<size_t>(g)].matched) return nullptr;
    return mcj_str_from_utf8(m->match[static_cast<size_t>(g)].str());
}
int32_t rt_Matcher_groupCount(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    return m->pat->custom ? m->pat->custom->group_count : static_cast<int32_t>(m->pat->re.mark_count());
}
int32_t rt_Matcher_start(McjObj* self) { return rt_Matcher_start_I(self, 0); }
int32_t rt_Matcher_start_I(McjObj* self, int32_t g) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (!m->has_match) mcj_throw_ise("No match available");
    if (m->is_snapshot) {
        if (g < 0 || static_cast<size_t>(g) >= m->snap_groups.size()) mcj_throw_ioobe();
        return m->snap_groups[static_cast<size_t>(g)].first;
    }
    if (g < 0 || static_cast<size_t>(g) >= m->match.size()) mcj_throw_ioobe();
    if (!m->match[static_cast<size_t>(g)].matched) return -1;
    return static_cast<int32_t>(m->match[static_cast<size_t>(g)].first - m->input.cbegin());
}
int32_t rt_Matcher_end(McjObj* self) { return rt_Matcher_end_I(self, 0); }
int32_t rt_Matcher_end_I(McjObj* self, int32_t g) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    if (!m->has_match) mcj_throw_ise("No match available");
    if (m->is_snapshot) {
        if (g < 0 || static_cast<size_t>(g) >= m->snap_groups.size()) mcj_throw_ioobe();
        return m->snap_groups[static_cast<size_t>(g)].second;
    }
    if (g < 0 || static_cast<size_t>(g) >= m->match.size()) mcj_throw_ioobe();
    if (!m->match[static_cast<size_t>(g)].matched) return -1;
    return static_cast<int32_t>(m->match[static_cast<size_t>(g)].second - m->input.cbegin());
}
static std::string expand_java_replacement(const McjMatcherObj* m, const std::string& repl) {
    std::string out;
    for (size_t i = 0; i < repl.size(); ++i) {
        if (repl[i] == '\\' && i + 1 < repl.size()) {
            out.push_back(repl[++i]);
        } else if (repl[i] == '$' && i + 1 < repl.size() && repl[i + 1] >= '0' && repl[i + 1] <= '9') {
            int g = 0;
            while (i + 1 < repl.size() && repl[i + 1] >= '0' && repl[i + 1] <= '9') {
                g = g * 10 + (repl[++i] - '0');
            }
            if (m->is_snapshot) {
                if (static_cast<size_t>(g) < m->snap_groups.size()) {
                    auto [gs, ge] = m->snap_groups[static_cast<size_t>(g)];
                    if (gs >= 0) out.append(m->input, static_cast<size_t>(gs), static_cast<size_t>(ge - gs));
                }
            } else if (static_cast<size_t>(g) < m->match.size() && m->match[static_cast<size_t>(g)].matched) {
                out += m->match[static_cast<size_t>(g)].str();
            }
        } else {
            out.push_back(repl[i]);
        }
    }
    return out;
}
McjObj* rt_Matcher_appendReplacement(McjObj* self, McjObj* sb, McjObj* repl) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    mcj_check_null(sb);
    if (!m->has_match) mcj_throw_ise("No match available");
    mcj_check_null(repl);
    McjGcKeep _km(m); McjGcKeep _ksb(sb); McjGcKeep _kr(repl);
    size_t st = static_cast<size_t>(rt_Matcher_start_I(m, 0));
    size_t en = static_cast<size_t>(rt_Matcher_end_I(m, 0));
    std::string chunk = m->input.substr(m->append_pos, st - m->append_pos);
    chunk += expand_java_replacement(m, static_cast<McjString*>(repl)->to_utf8());
    rt_SB_append_S(sb, mcj_str_from_utf8(chunk));
    m->append_pos = en;
    return m;
}
McjObj* rt_Matcher_appendTail(McjObj* self, McjObj* sb) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    mcj_check_null(sb);
    McjGcKeep _km(m); McjGcKeep _ksb(sb);
    rt_SB_append_S(sb, mcj_str_from_utf8(m->input.substr(m->append_pos)));
    return sb;
}
McjObj* rt_Matcher_replaceAll(McjObj* self, McjObj* repl) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    McjGcKeep _km(m); McjGcKeep _kr(repl);
    rt_Matcher_reset(m);
    if (!rt_Matcher_find(m)) return mcj_str_from_utf8(m->input);
    McjObj* sb = mcj_new_StringBuilder();
    McjGcKeep _ksb(sb);
    do {
        rt_Matcher_appendReplacement(m, sb, repl);
    } while (rt_Matcher_find(m));
    rt_Matcher_appendTail(m, sb);
    return rt_SB_toString(sb);
}
McjObj* rt_Matcher_replaceFirst(McjObj* self, McjObj* repl) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    McjGcKeep _km(m); McjGcKeep _kr(repl);
    rt_Matcher_reset(m);
    if (!rt_Matcher_find(m)) return mcj_str_from_utf8(m->input);
    McjObj* sb = mcj_new_StringBuilder();
    McjGcKeep _ksb(sb);
    rt_Matcher_appendReplacement(m, sb, repl);
    rt_Matcher_appendTail(m, sb);
    return rt_SB_toString(sb);
}
McjObj* rt_Matcher_reset(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    m->has_match = false; m->search_pos = 0; m->append_pos = 0;
    return m;
}
McjObj* rt_Matcher_reset_CS(McjObj* self, McjObj* input) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    m->input = mcj_obj_to_utf8(mcj_check_null(input));
    return rt_Matcher_reset(m);
}
McjObj* rt_Matcher_quoteReplacement(McjObj* s) {
    std::string in = static_cast<McjString*>(mcj_check_null(s))->to_utf8();
    std::string out;
    for (char c : in) {
        if (c == '\\' || c == '$') out.push_back('\\');
        out.push_back(c);
    }
    return mcj_str_from_utf8(out);
}

// ===========================================================================
// Milestone 2: Util / Collections / BitSet / Base64 / EnumSet / Streams
// ===========================================================================
McjObj* mcj_new_PriorityBlockingQueue() {
    return mcj_alloc<McjPriorityQueueObj>(&MCJ_CLS_java_util_concurrent_PriorityBlockingQueue);
}

void rt_List_removeRange(McjObj* self, int32_t from, int32_t to) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    auto* l = static_cast<McjListBase*>(self);
    if (l->unmodifiable) mcj_throw_uoe();
    int32_t n = list_len(l);
    if (from < 0 || to > n || from > to) mcj_throw_ioobe("removeRange out of bounds");
    if (from == to) return;
    McjListBase* r = list_root(l);
    int32_t off = list_off(l);
    { McjGcDeferGuard _gd; r->items.erase(r->items.begin() + off + from, r->items.begin() + off + to); }
    list_bump_mod(l, -(to - from));
}

int32_t rt_Vector_capacity(McjObj* self) {
    auto* l = static_cast<McjListBase*>(mcj_check_null(self));
    size_t cap = std::max<size_t>(10, std::max(l->items.size(), l->items.capacity()));
    return static_cast<int32_t>(std::min<size_t>(cap, std::numeric_limits<int32_t>::max()));
}

McjObj* rt_List_of_4(McjObj* a, McjObj* b, McjObj* c, McjObj* d) { return make_unmod_list({a, b, c, d}); }
McjObj* rt_List_of_5(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e) { return make_unmod_list({a, b, c, d, e}); }
McjObj* rt_List_of_6(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e, McjObj* f) { return make_unmod_list({a, b, c, d, e, f}); }
McjObj* rt_List_of_7(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e, McjObj* f, McjObj* g) { return make_unmod_list({a, b, c, d, e, f, g}); }
McjObj* rt_List_of_8(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e, McjObj* f, McjObj* g, McjObj* h) { return make_unmod_list({a, b, c, d, e, f, g, h}); }

McjObj* rt_Set_of_4(McjObj* a, McjObj* b, McjObj* c, McjObj* d) { return make_unmod_set({a, b, c, d}); }
McjObj* rt_Set_of_5(McjObj* a, McjObj* b, McjObj* c, McjObj* d, McjObj* e) { return make_unmod_set({a, b, c, d, e}); }

static McjObj* make_unmod_map(std::initializer_list<std::pair<McjObj*, McjObj*>> kvs) {
    auto* m = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_HashMap);
    for (auto [k, v] : kvs) {
        if (!k || !v) mcj_throw_npe();
        bool existed = false;
        m->impl->put(k, v, &existed);
        if (existed) mcj_throw_iae("duplicate key");
    }
    m->impl->unmodifiable = true;
    return m;
}
McjObj* rt_Map_of_3(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3) {
    return make_unmod_map({{k1, v1}, {k2, v2}, {k3, v3}});
}
McjObj* rt_Map_of_4(McjObj* k1, McjObj* v1, McjObj* k2, McjObj* v2, McjObj* k3, McjObj* v3, McjObj* k4, McjObj* v4) {
    return make_unmod_map({{k1, v1}, {k2, v2}, {k3, v3}, {k4, v4}});
}

McjObj* rt_Map_computeIfPresent(McjObj* self, McjObj* k, McjObj* fn) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(fn);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "computeIfPresent", "(Ljava/lang/Object;Ljava/util/function/BiFunction;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = fn; return ufn(self, a, 2).r;
        }
        McjObj* old = rt_Map_get(self, k);
        if (old == nullptr) return nullptr;
        McjObj* nv = fn->j_biApply(k, old);
        if (nv != nullptr) { rt_Map_put(self, k, nv); return nv; }
        rt_Map_remove(self, k);
        return nullptr;
    }
    if (m->impl->is_concurrent) {
        if (!m->impl->allow_null_key && !k) mcj_throw_npe();
        ConcurrentKeyGuard kg(m->impl, k);
        McjObj* old = nullptr;
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            old = m->impl->get_val(k);
            if (old == nullptr) return nullptr;
        }
        McjObj* nv = fn->j_biApply(k, old);
        MapSyncLock lk(m->impl, false);
        if (m->impl->synchronized_ops) lk.lock();
        if (nv != nullptr) {
            m->impl->put(k, nv);
            return nv;
        }
        m->impl->remove_key(k);
        return nullptr;
    }
    MapSyncLock lk(m->impl, false);
    if (m->impl->synchronized_ops) lk.lock();
    McjObj* old = m->impl->get_val(k);
    if (old == nullptr) return nullptr;
    McjObj* nv = fn->j_biApply(k, old);
    if (nv != nullptr) {
        m->impl->put(k, nv);
        return nv;
    }
    m->impl->remove_key(k);
    return nullptr;
}
McjObj* rt_Map_compute(McjObj* self, McjObj* k, McjObj* fn) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(fn);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "compute", "(Ljava/lang/Object;Ljava/util/function/BiFunction;)Ljava/lang/Object;")) {
            McjSlot a[2]; a[0].r = k; a[1].r = fn; return ufn(self, a, 2).r;
        }
        McjObj* old = rt_Map_get(self, k);
        McjObj* nv = fn->j_biApply(k, old);
        if (nv == nullptr) {
            if (old != nullptr || rt_Map_containsKey(self, k)) rt_Map_remove(self, k);
            return nullptr;
        }
        rt_Map_put(self, k, nv);
        return nv;
    }
    if (m->impl->is_concurrent) {
        if (!m->impl->allow_null_key && !k) mcj_throw_npe();
        ConcurrentKeyGuard kg(m->impl, k);
        McjObj* old = nullptr;
        bool present = false;
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            old = m->impl->get_val(k, &present);
        }
        McjObj* nv = fn->j_biApply(k, old);
        MapSyncLock lk(m->impl, false);
        if (m->impl->synchronized_ops) lk.lock();
        if (nv == nullptr) {
            if (present || m->impl->contains_key(k)) m->impl->remove_key(k);
            return nullptr;
        }
        m->impl->put(k, nv);
        return nv;
    }
    MapSyncLock lk(m->impl, false);
    if (m->impl->synchronized_ops) lk.lock();
    bool present = false;
    McjObj* old = m->impl->get_val(k, &present);
    McjObj* nv = fn->j_biApply(k, old);
    if (nv == nullptr) {
        if (present) m->impl->remove_key(k);
        return nullptr;
    }
    m->impl->put(k, nv);
    return nv;
}
void rt_Map_replaceAll(McjObj* self, McjObj* fn) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(fn);
    auto* m = as_map_base(self);
    if (!m) {
        if (auto ufn = find_user_method_rec(self->klass, "replaceAll", "(Ljava/util/function/BiFunction;)V")) {
            McjSlot a[1]; a[0].r = fn; ufn(self, a, 1); return;
        }
        McjObj* it = rt_Map_entrySet(self)->j_iterator();
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            rt_MapEntry_setValue(e, fn->j_biApply(rt_MapEntry_getKey(e), rt_MapEntry_getValue(e)));
        }
        return;
    }
    if (m->impl->is_concurrent) {
        size_t est = 0;
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            est = m->impl->size();
        }
        GcObjBuf snap;
        if (est > 0u) snap.reserve_exact(est * 2u);
        {
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            size_t n = m->impl->size();
            if (n * 2u > snap.capacity()) snap.reserve_exact(n * 2u);
            m->impl->for_each_kv_snapshot([&](McjObj* k, McjObj* v) {
                snap.push_back(k);
                snap.push_back(v);
            });
        }
        McjGcKeep _ksnap(snap.array());
        for (size_t i = 0; i + 1 < snap.size(); i += 2) {
            McjObj* nv = fn->j_biApply(snap[i], snap[i + 1]);
            if (!m->impl->allow_null_val && !nv) mcj_throw_npe();
            MapSyncLock lk(m->impl, false);
            if (m->impl->synchronized_ops) lk.lock();
            m->impl->set_existing(snap[i], nv);
        }
        return;
    }
    MapSyncLock lk(m->impl, false);
    if (m->impl->synchronized_ops) lk.lock();
    m->impl->for_each_kv_mut([&](McjObj* k, McjObj*& v) {
        McjObj* nv = fn->j_biApply(k, v);
        if (!m->impl->allow_null_val && !nv) mcj_throw_npe();
        v = nv;
    });
}
McjObj* rt_Map_comparator(McjObj* self) {
    auto* imp = static_cast<McjMapBase*>(mcj_check_null(self))->impl;
    return (imp->mode == MapMode::TREE) ? imp->comparator : nullptr;
}
static McjObj* map_range_copy(McjObj* self, bool has_from, McjObj* from, bool from_inc,
                              bool has_to, McjObj* to, bool to_inc) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    McjGcKeep _km(m), _kf(from), _kt(to);
    McjObj* cmp = (m->impl->mode == MapMode::TREE) ? m->impl->comparator : nullptr;
    if (has_from && !cmp && !from) mcj_throw_npe();
    if (has_to && !cmp && !to) mcj_throw_npe();
    bool empty_range = false;
    if (has_from && has_to) {
        int32_t c = cmp_objs(from, to, cmp);
        if (c > 0) mcj_throw_iae("fromKey > toKey");
        if (c == 0 && !(from_inc && to_inc)) empty_range = true;
    }
    auto* out = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_TreeMap);
    McjGcKeep _kout(out);
    out->impl->comparator = cmp;
    if (empty_range) return out;
    if (m->impl->mode == MapMode::TREE) {
        m->impl->tree_for_each_range(has_from, from, has_to, to,
                                     [&](McjObj* k, McjObj* v) { out->impl->put(k, v); },
                                     from_inc, to_inc);
        return out;
    }
    m->impl->for_each_kv([&](McjObj* k, McjObj* v) {
        if (has_from) {
            int32_t c = cmp_objs(k, from, cmp);
            if (from_inc ? (c < 0) : (c <= 0)) return;
        }
        if (has_to) {
            int32_t c = cmp_objs(k, to, cmp);
            if (to_inc ? (c > 0) : (c >= 0)) return;
        }
        out->impl->put(k, v);
    });
    return out;
}
McjObj* rt_Map_subMap(McjObj* self, McjObj* from, McjObj* to) { return map_range_copy(self, true, from, true, true, to, false); }
McjObj* rt_Map_headMap(McjObj* self, McjObj* to) { return map_range_copy(self, false, nullptr, false, true, to, false); }
McjObj* rt_Map_tailMap(McjObj* self, McjObj* from) { return map_range_copy(self, true, from, true, false, nullptr, false); }
McjObj* rt_Map_subMap_4(McjObj* self, McjObj* from, int32_t from_inc, McjObj* to, int32_t to_inc) {
    return map_range_copy(self, true, from, from_inc != 0, true, to, to_inc != 0);
}
McjObj* rt_Map_headMap_2(McjObj* self, McjObj* to, int32_t to_inc) {
    return map_range_copy(self, false, nullptr, false, true, to, to_inc != 0);
}
McjObj* rt_Map_tailMap_2(McjObj* self, McjObj* from, int32_t from_inc) {
    return map_range_copy(self, true, from, from_inc != 0, false, nullptr, false);
}
McjObj* rt_PQ_comparator(McjObj* self) {
    return static_cast<McjPriorityQueueObj*>(mcj_check_null(self))->comparator;
}

void rt_BitSet_set_IIZ(McjObj* self, int32_t from, int32_t to, int32_t val) {
    if (val) rt_BitSet_set_II(self, from, to);
    else rt_BitSet_clear_II(self, from, to);
}
McjObj* rt_BitSet_get_II(McjObj* self, int32_t from, int32_t to) {
    if (from < 0 || to < 0 || from > to) mcj_throw_ioobe();
    auto* out = mcj_alloc<McjBitSetObj>();
    int32_t lim = std::min(to, rt_BitSet_length(self));
    for (int32_t i = from; i < lim; ++i) {
        if (rt_BitSet_get_I(self, i)) rt_BitSet_set_I(out, i - from);
    }
    return out;
}
int32_t rt_BitSet_previousSetBit(McjObj* self, int32_t from) {
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    if (from < 0) {
        if (from == -1) return -1;
        mcj_throw_ioobe("fromIndex < -1");
    }
    bs->trim();
    if (bs->empty()) return -1;
    int32_t u = static_cast<int32_t>(from >> 6);
    if (u >= static_cast<int32_t>(bs->word_count())) {
        return rt_BitSet_length(self) - 1;
    }
    const uint64_t* d = bs->data();
    uint64_t mask = (from & 63) == 63 ? ~0ULL : ((1ULL << ((from & 63) + 1)) - 1ULL);
    uint64_t word = d[static_cast<size_t>(u)] & mask;
    while (true) {
        if (word != 0) return u * 64 + 63 - __builtin_clzll(word);
        if (u-- == 0) return -1;
        word = d[static_cast<size_t>(u)];
    }
}
int32_t rt_BitSet_previousClearBit(McjObj* self, int32_t from) {
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    if (from < 0) {
        if (from == -1) return -1;
        mcj_throw_ioobe("fromIndex < -1");
    }
    bs->trim();
    int32_t u = static_cast<int32_t>(from >> 6);
    if (u >= static_cast<int32_t>(bs->word_count())) return from;
    const uint64_t* d = bs->data();
    uint64_t mask = (from & 63) == 63 ? ~0ULL : ((1ULL << ((from & 63) + 1)) - 1ULL);
    uint64_t word = (~d[static_cast<size_t>(u)]) & mask;
    while (true) {
        if (word != 0) return u * 64 + 63 - __builtin_clzll(word);
        if (u-- == 0) return -1;
        word = ~d[static_cast<size_t>(u)];
    }
}
McjObj* rt_BitSet_valueOf_J(McjObj* longs) {
    auto* arr = static_cast<McjLongArray*>(mcj_check_null(longs));
    McjGcKeep _ka(arr);
    auto* bs = mcj_alloc<McjBitSetObj>();
    bs->resize_words(arr->elems.size());
    uint64_t* d = bs->data();
    for (size_t i = 0; i < arr->elems.size(); ++i) d[i] = static_cast<uint64_t>(arr->elems[i]);
    bs->trim();
    return bs;
}
McjObj* rt_BitSet_toLongArray(McjObj* self) {
    McjGcKeep _ks(self);
    auto* bs = static_cast<McjBitSetObj*>(mcj_check_null(self));
    bs->trim();
    auto* arr = static_cast<McjLongArray*>(mcj_new_prim_array(11, static_cast<int32_t>(bs->word_count())));
    const uint64_t* d = bs->data();
    for (size_t i = 0; i < bs->word_count(); ++i) arr->elems[i] = static_cast<int64_t>(d[i]);
    return arr;
}

int32_t rt_Collections_replaceAll(McjObj* list, McjObj* old_v, McjObj* new_v) {
    mcj_check_null(list);
    int32_t n = rt_Collection_size(list);
    bool res = false;
    for (int32_t i = 0; i < n; ++i) {
        if (java_eq(rt_List_get(list, i), old_v)) {
            rt_List_set(list, i, new_v);
            res = true;
        }
    }
    return res ? 1 : 0;
}
McjObj* rt_Collections_asLifoQueue(McjObj* deque) {
    return mcj_alloc<McjLifoQueueObj>(mcj_check_null(deque));
}
[[gnu::noinline, gnu::cold]] static void rt_Collections_newSetFromMap_check_slow(McjMapBase* m) {
    McjGcKeep _km(m);
    McjMapImpl* imp = m->impl;
    MapSyncLock lk(imp, false);
    if (imp->synchronized_ops) lk.lock();
    if (!imp->empty()) mcj_throw_iae("Map is non-empty");
}
McjObj* rt_Collections_newSetFromMap(McjObj* map) {
    if (!map) [[unlikely]] mcj_throw_npe();
    auto* m = static_cast<McjMapBase*>(map);
    const McjMapImpl* imp = m->impl;
    if (imp->mode == MapMode::IDENTITY) {
        if (__atomic_load_n(&imp->flat_seq, __ATOMIC_ACQUIRE) != 0u) [[unlikely]] {
            rt_Collections_newSetFromMap_check_slow(m);
        }
    } else if (imp->is_flat() && !imp->is_concurrent && !imp->synchronized_ops) [[likely]] {
        if (imp->flat_len != 0u) [[unlikely]] mcj_throw_iae("Map is non-empty");
    } else {
        rt_Collections_newSetFromMap_check_slow(m);
    }
    return mcj_alloc_set_fast(&MCJ_CLS_java_util_Set, m);
}

McjObj* rt_Base64_getMimeEncoder_IB(int32_t line_len, McjObj* line_sep) {
    auto* sep = static_cast<McjByteArray*>(mcj_check_null(line_sep));
    for (int8_t b : sep->elems) {
        uint8_t u = static_cast<uint8_t>(b);
        if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '+' || u == '/' || u == '=') {
            mcj_throw_iae("Illegal base64 line separator character");
        }
    }
    int32_t rounded = (line_len > 0) ? (line_len & ~3) : 0;
    std::string sep_str(reinterpret_cast<const char*>(sep->elems.data()), sep->elems.size());
    return mcj_alloc<McjB64Encoder>(false, rounded > 0, true, rounded, std::move(sep_str));
}
int32_t rt_Matcher_hasMatch(McjObj* self) {
    auto* m = as_matcher(mcj_check_null(self));
    if (!m) mcj_throw_uoe();
    return m->has_match ? 1 : 0;
}
static McjObj* make_named_groups_map(const std::map<std::string, int32_t>& ng) {
    if (ng.empty()) return mcj_collections_empty_map();
    auto* m = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_HashMap);
    for (const auto& [k, v] : ng) m->impl->put(mcj_str_from_utf8(k), rt_Integer_valueOf_I(v));
    m->impl->unmodifiable = true;
    return m;
}
static int32_t resolve_named_group(McjMatcherObj* m, McjObj* name_obj) {
    if (!name_obj) mcj_throw_npe("Null group name");
    if (!m->has_match) mcj_throw_ise("No match found");
    std::string nm = static_cast<McjString*>(name_obj)->to_utf8();
    auto it = m->pat->named_groups.find(nm);
    if (it == m->pat->named_groups.end()) mcj_throw_iae(("No group with name <" + nm + ">").c_str());
    return it->second;
}
McjObj* rt_Pattern_namedGroups(McjObj* self) {
    auto* p = static_cast<McjPatternObj*>(mcj_check_null(self));
    return make_named_groups_map(p->named_groups);
}
McjObj* rt_MatchResult_namedGroups(McjObj* self) {
    auto* m = as_matcher(mcj_check_null(self));
    if (!m) mcj_throw_uoe();
    return make_named_groups_map(m->pat->named_groups);
}
int32_t rt_MatchResult_start_S(McjObj* self, McjObj* name) {
    auto* m = as_matcher(mcj_check_null(self));
    if (!m) mcj_throw_uoe();
    return rt_Matcher_start_I(self, resolve_named_group(m, name));
}
int32_t rt_MatchResult_end_S(McjObj* self, McjObj* name) {
    auto* m = as_matcher(mcj_check_null(self));
    if (!m) mcj_throw_uoe();
    return rt_Matcher_end_I(self, resolve_named_group(m, name));
}
McjObj* rt_MatchResult_group_S(McjObj* self, McjObj* name) {
    auto* m = as_matcher(mcj_check_null(self));
    if (!m) mcj_throw_uoe();
    return rt_Matcher_group_I(self, resolve_named_group(m, name));
}
McjObj* rt_Matcher_toMatchResult(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    auto* snap = mcj_alloc<McjMatcherObj>(m->pat, m->input);
    snap->is_snapshot = true;
    snap->has_match = m->has_match;
    if (m->is_snapshot) {
        snap->snap_groups = m->snap_groups;
    } else if (m->has_match) {
        snap->snap_groups.reserve(m->match.size());
        for (size_t i = 0; i < m->match.size(); ++i) {
            if (m->match[i].matched) {
                snap->snap_groups.emplace_back(
                    static_cast<int32_t>(m->match[i].first - m->input.cbegin()),
                    static_cast<int32_t>(m->match[i].second - m->input.cbegin()));
            } else {
                snap->snap_groups.emplace_back(-1, -1);
            }
        }
    }
    return snap;
}
McjObj* rt_Matcher_usePattern(McjObj* self, McjObj* new_pat) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    auto* p = static_cast<McjPatternObj*>(mcj_check_null(new_pat));
    m->pat = p;
    m->has_match = false;
    m->is_snapshot = false;
    return m;
}

// EnumSet (ordinal-order iteration via TreeMap backing + retained enum_elem_type for complementOf)
namespace {
const McjClassInfo* enum_declaring_class_u(const McjClassInfo* ci) {
    if (ci && ci->super_class && ci->super_class->cls_id != MCJ_CID_ENUM &&
        (ci->super_class->flags & MCJ_ACC_ENUM)) {
        return ci->super_class;
    }
    return ci;
}
McjSetBase* make_enum_set_u(const McjClassInfo* elem_cls) {
    auto* backing = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_TreeMap);
    backing->impl->allow_null_key = false;
    backing->impl->enum_elem_type = elem_cls;
    return mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_EnumSet, backing);
}
} // namespace
McjObj* rt_EnumSet_noneOf(McjObj* elem_type) {
    mcj_check_null(elem_type);
    if (!rt_Class_isEnum(elem_type)) mcj_throw_class_cast(static_cast<McjClass*>(elem_type)->target, &MCJ_CLS_java_lang_Enum);
    return make_enum_set_u(static_cast<McjClass*>(elem_type)->target);
}
McjObj* rt_EnumSet_allOf(McjObj* elem_type) {
    McjObj* s = rt_EnumSet_noneOf(elem_type);
    McjObj* vals = rt_Class_getEnumConstants(elem_type);
    if (vals) {
        auto* arr = static_cast<McjObjArray*>(vals);
        for (int32_t i = 0; i < arr->length; ++i) rt_Collection_add(s, arr->elems[static_cast<size_t>(i)]);
    }
    return s;
}
McjObj* rt_EnumSet_of_1(McjObj* e) {
    mcj_check_null(e);
    McjSetBase* s = make_enum_set_u(enum_declaring_class_u(e->klass));
    rt_Collection_add(s, e);
    return s;
}
McjObj* rt_EnumSet_of_2(McjObj* e1, McjObj* e2) {
    McjObj* s = rt_EnumSet_of_1(e1);
    rt_Collection_add(s, mcj_check_null(e2));
    return s;
}
McjObj* rt_EnumSet_of_3(McjObj* e1, McjObj* e2, McjObj* e3) {
    McjObj* s = rt_EnumSet_of_2(e1, e2);
    rt_Collection_add(s, mcj_check_null(e3));
    return s;
}
McjObj* rt_EnumSet_of_var(McjObj* first, McjObj* rest) {
    McjObj* s = rt_EnumSet_of_1(first);
    if (rest) {
        auto* arr = static_cast<McjObjArray*>(rest);
        for (int32_t i = 0; i < arr->length; ++i) rt_Collection_add(s, mcj_check_null(arr->elems[static_cast<size_t>(i)]));
    }
    return s;
}
McjObj* rt_EnumSet_copyOf(McjObj* col) {
    mcj_check_null(col);
    if (auto* src = as_set_base(col)) {
        if (src->backing && src->backing->impl &&
            src->backing->impl->mode == MapMode::TREE && src->backing->impl->enum_elem_type) {
            McjSetBase* out = make_enum_set_u(src->backing->impl->enum_elem_type);
            rt_Collection_addAll(out, col);
            return out;
        }
    }
    McjObj* it = col->j_iterator();
    if (!it->j_hasNext()) mcj_throw_iae("Collection is empty");
    McjObj* first = mcj_check_null(it->j_next());
    McjSetBase* out = make_enum_set_u(enum_declaring_class_u(first->klass));
    rt_Collection_add(out, first);
    while (it->j_hasNext()) rt_Collection_add(out, mcj_check_null(it->j_next()));
    return out;
}
McjObj* rt_EnumSet_complementOf(McjObj* s) {
    mcj_check_null(s);
    const McjClassInfo* ec = nullptr;
    if (auto* sb = as_set_base(s)) {
        if (sb->backing && sb->backing->impl) {
            ec = (sb->backing->impl->mode == MapMode::TREE) ? sb->backing->impl->enum_elem_type : nullptr;
            if (!ec && !sb->backing->impl->empty()) {
                sb->backing->impl->any_kv([&](McjObj* k, McjObj*) {
                    if (k) { ec = enum_declaring_class_u(k->klass); return true; }
                    return false;
                });
            }
        }
    }
    McjSetBase* out = make_enum_set_u(ec);
    if (ec) {
        McjObj* vals = rt_Class_getEnumConstants(mcj_get_class_obj(ec));
        if (vals) {
            auto* arr = static_cast<McjObjArray*>(vals);
            for (int32_t i = 0; i < arr->length; ++i) {
                McjObj* c = arr->elems[static_cast<size_t>(i)];
                if (c && !rt_Collection_contains(s, c)) rt_Collection_add(out, c);
            }
        }
    }
    return out;
}
McjObj* rt_EnumSet_range(McjObj* from, McjObj* to) {
    auto* f = static_cast<McjEnumBase*>(mcj_check_null(from));
    auto* t = static_cast<McjEnumBase*>(mcj_check_null(to));
    if (f->enum_ordinal > t->enum_ordinal) mcj_throw_iae("from > to");
    const McjClassInfo* ec = enum_declaring_class_u(f->klass);
    McjSetBase* out = make_enum_set_u(ec);
    McjObj* vals = rt_Class_getEnumConstants(mcj_get_class_obj(ec));
    if (vals) {
        auto* arr = static_cast<McjObjArray*>(vals);
        for (int32_t i = f->enum_ordinal; i <= t->enum_ordinal && i < arr->length; ++i) {
            rt_Collection_add(out, arr->elems[static_cast<size_t>(i)]);
        }
    }
    return out;
}

// Lazy pull-based PrimitiveIterator / IntStream / LongStream / Stream / Collectors
static const McjClassInfo* const kIfPrimIterBase[] = { &MCJ_CLS_java_util_Iterator };
const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator = {
    638, "java/util/PrimitiveIterator", "java.util.PrimitiveIterator",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfPrimIterBase, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
static const McjClassInfo* const kIfPrimIter[] = { &MCJ_CLS_java_util_PrimitiveIterator };
const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfInt = {
    639, "java/util/PrimitiveIterator$OfInt", "java.util.PrimitiveIterator$OfInt",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfPrimIter, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfLong = {
    640, "java/util/PrimitiveIterator$OfLong", "java.util.PrimitiveIterator$OfLong",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfPrimIter, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
// DoubleStream / PrimitiveIterator$OfDouble / Spliterator$OfDouble (cls_ids 647..649; OptionalDouble is in mcj_rt_core.cpp)
static const McjClassInfo* const kIfDoubleBaseStream[] = { &MCJ_CLS_java_util_stream_BaseStream };
static const McjClassInfo* const kIfSplBase[] = { &MCJ_CLS_java_util_Spliterator };
const McjClassInfo MCJ_CLS_java_util_stream_DoubleStream = {
    647, "java/util/stream/DoubleStream", "java.util.stream.DoubleStream",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfDoubleBaseStream, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_PrimitiveIterator_OfDouble = {
    648, "java/util/PrimitiveIterator$OfDouble", "java.util.PrimitiveIterator$OfDouble",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfPrimIter, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_util_Spliterator_OfDouble = {
    649, "java/util/Spliterator$OfDouble", "java.util.Spliterator$OfDouble",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    kIfSplBase, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};

namespace {
struct PrimIterClassRegistrar {
    PrimIterClassRegistrar() {
        mcj_register_class(&MCJ_CLS_java_util_PrimitiveIterator);
        mcj_register_class(&MCJ_CLS_java_util_PrimitiveIterator_OfInt);
        mcj_register_class(&MCJ_CLS_java_util_PrimitiveIterator_OfLong);
        mcj_register_class(&MCJ_CLS_java_util_stream_DoubleStream);
        mcj_register_class(&MCJ_CLS_java_util_PrimitiveIterator_OfDouble);
        mcj_register_class(&MCJ_CLS_java_util_Spliterator_OfDouble);
    }
};
const PrimIterClassRegistrar g_prim_iter_class_registrar{};

bool stream_pull_lazy_obj(McjObj* s, McjObj*& out);

template <typename T>
struct McjPrimStreamBase : McjObj {
    enum class Kind : uint8_t {
        DATA,
        ITERATE,
        GENERATE,
        FILTER,
        MAP,
        PEEK,
        MAP_FROM_OBJ,
        LIMIT,
        SKIP,
        TAKE_WHILE,
        DROP_WHILE,
    };
    std::vector<T> data;
    GcObjBuf close_handlers;
    size_t data_pos = 0;
    T cur{};
    int64_t count_arg = 0;
    McjPrimStreamBase* parent = nullptr;
    McjObj* obj_parent = nullptr; // lazy McjStreamObj when kind == MAP_FROM_OBJ
    McjObj* pred = nullptr;       // hasNext (ITERATE) or predicate (FILTER/TAKE_WHILE/DROP_WHILE)
    McjObj* fn = nullptr;         // next_fn (ITERATE), supplier (GENERATE), unary op (MAP/MAP_FROM_OBJ), consumer (PEEK)
    Kind kind = Kind::DATA;
    bool started = false;
    bool done = false;
    bool consumed = false;

    explicit McjPrimStreamBase(const McjClassInfo* cls) noexcept : McjObj(cls) {}
    McjPrimStreamBase(const McjClassInfo* cls, std::vector<T> d) noexcept
        : McjObj(cls), data(std::move(d)) {}

    static McjObj* box(T v) {
        if constexpr (std::is_same_v<T, int32_t>) return rt_Integer_valueOf_I(v);
        else if constexpr (std::is_same_v<T, int64_t>) return rt_Long_valueOf_J(v);
        else return rt_Double_valueOf_D(v);
    }
    static T unbox(McjObj* o) {
        if constexpr (std::is_same_v<T, int32_t>) return rt_Number_intValue(mcj_check_null(o));
        else if constexpr (std::is_same_v<T, int64_t>) return rt_Number_longValue(mcj_check_null(o));
        else return rt_Number_doubleValue(mcj_check_null(o));
    }
    bool is_eager_data() const noexcept { return kind == Kind::DATA && data_pos == 0; }
    void mark_consumed() {
        if (consumed) mcj_throw_ise("stream has already been operated upon or closed");
        consumed = true;
    }
    void j_close() override {
        consumed = true;
        McjGcKeep _ks(this);
        if (!close_handlers.empty()) {
            GcObjBuf tmp = close_handlers;
            close_handlers = {};
            McjGcKeep _ktmp(tmp.array());
            for (McjObj* h : tmp) {
                if (h) h->j_run();
            }
        }
        if (parent) parent->j_close();
        if (obj_parent) obj_parent->j_close();
    }

    bool pull(T& out) {
        if (done) return false;
        McjGcKeep _ks(this);
        switch (kind) {
            case Kind::DATA:
                if (data_pos >= data.size()) { done = true; return false; }
                out = data[data_pos++];
                return true;
            case Kind::ITERATE: {
                if (!started) {
                    started = true;
                } else {
                    McjObj* f = fn;
                    McjGcKeep _kf(f);
                    McjObj* b = box(cur);
                    McjGcKeep _kb(b);
                    cur = unbox(f->j_apply(b));
                }
                if (pred) {
                    McjObj* p = pred;
                    McjGcKeep _kp(p);
                    McjObj* b = box(cur);
                    McjGcKeep _kb(b);
                    if (!p->j_test(b)) { done = true; return false; }
                }
                out = cur;
                return true;
            }
            case Kind::GENERATE: {
                McjObj* f = fn;
                McjGcKeep _kf(f);
                out = unbox(f->j_get());
                return true;
            }
            case Kind::FILTER: {
                McjObj* p = pred;
                McjGcKeep _kp(p);
                T v{};
                while (parent->pull(v)) {
                    McjObj* b = box(v);
                    McjGcKeep _kb(b);
                    if (p->j_test(b)) { out = v; return true; }
                }
                done = true;
                return false;
            }
            case Kind::MAP: {
                McjObj* f = fn;
                McjGcKeep _kf(f);
                T v{};
                if (!parent->pull(v)) { done = true; return false; }
                McjObj* b = box(v);
                McjGcKeep _kb(b);
                out = unbox(f->j_apply(b));
                return true;
            }
            case Kind::PEEK: {
                McjObj* f = fn;
                McjGcKeep _kf(f);
                T v{};
                if (!parent->pull(v)) { done = true; return false; }
                McjObj* b = box(v);
                McjGcKeep _kb(b);
                f->j_accept(b);
                out = v;
                return true;
            }
            case Kind::MAP_FROM_OBJ: {
                McjObj* f = fn;
                McjGcKeep _kf(f);
                McjObj* e = nullptr;
                if (!stream_pull_lazy_obj(obj_parent, e)) { done = true; return false; }
                McjGcKeep _ke(e);
                out = unbox(f->j_apply(e));
                return true;
            }
            case Kind::LIMIT: {
                if (count_arg <= 0) { done = true; return false; }
                T v{};
                if (!parent->pull(v)) { done = true; return false; }
                if (--count_arg == 0) done = true;
                out = v;
                return true;
            }
            case Kind::SKIP: {
                T v{};
                while (count_arg > 0) {
                    if (!parent->pull(v)) { done = true; return false; }
                    --count_arg;
                }
                if (!parent->pull(v)) { done = true; return false; }
                out = v;
                return true;
            }
            case Kind::TAKE_WHILE: {
                McjObj* p = pred;
                McjGcKeep _kp(p);
                T v{};
                if (!parent->pull(v)) { done = true; return false; }
                McjObj* b = box(v);
                McjGcKeep _kb(b);
                if (!p->j_test(b)) { done = true; return false; }
                out = v;
                return true;
            }
            case Kind::DROP_WHILE: {
                McjObj* p = pred;
                McjGcKeep _kp(p);
                T v{};
                while (parent->pull(v)) {
                    if (!started) {
                        McjObj* b = box(v);
                        McjGcKeep _kb(b);
                        if (p->j_test(b)) continue;
                        started = true;
                    }
                    out = v;
                    return true;
                }
                done = true;
                return false;
            }
        }
        return false;
    }
    void mcj_trace(McjGcVisitor& v) override {
        close_handlers.trace(v);
        if (parent) v.visit(parent);
        if (obj_parent) v.visit(obj_parent);
        if (pred) v.visit(pred);
        if (fn) v.visit(fn);
    }
};

struct McjIntStreamObj : McjPrimStreamBase<int32_t> {
    McjIntStreamObj() noexcept : McjPrimStreamBase<int32_t>(&MCJ_CLS_java_util_stream_IntStream) {}
    explicit McjIntStreamObj(std::vector<int32_t> d) noexcept
        : McjPrimStreamBase<int32_t>(&MCJ_CLS_java_util_stream_IntStream, std::move(d)) {}
    McjObj* j_iterator() override { return rt_IntStream_iterator(this); }
};
struct McjLongStreamObj : McjPrimStreamBase<int64_t> {
    McjLongStreamObj() noexcept : McjPrimStreamBase<int64_t>(&MCJ_CLS_java_util_stream_LongStream) {}
    explicit McjLongStreamObj(std::vector<int64_t> d) noexcept
        : McjPrimStreamBase<int64_t>(&MCJ_CLS_java_util_stream_LongStream, std::move(d)) {}
    McjObj* j_iterator() override { return rt_LongStream_iterator(this); }
};
struct McjDoubleStreamObj : McjPrimStreamBase<double> {
    McjDoubleStreamObj() noexcept : McjPrimStreamBase<double>(&MCJ_CLS_java_util_stream_DoubleStream) {}
    explicit McjDoubleStreamObj(std::vector<double> d) noexcept
        : McjPrimStreamBase<double>(&MCJ_CLS_java_util_stream_DoubleStream, std::move(d)) {}
    McjObj* j_iterator() override { return rt_DoubleStream_iterator(this); }
};

template <typename T>
struct McjPrimIterObj : McjObj {
    McjPrimStreamBase<T>* stream = nullptr;
    T next_val{};
    uint8_t state = 0; // 0=unknown, 1=buffered, 2=exhausted
    McjPrimIterObj(const McjClassInfo* cls, McjPrimStreamBase<T>* s) noexcept : McjObj(cls), stream(s) {}
    bool j_hasNext() override {
        if (state == 1) return true;
        if (state == 2) return false;
        McjGcKeep _ks(this);
        if (stream->pull(next_val)) { state = 1; return true; }
        state = 2;
        return false;
    }
    T next_prim() {
        if (state == 1) { state = 0; return next_val; }
        if (state == 2) mcj_throw_nsee();
        McjGcKeep _ks(this);
        T v{};
        if (!stream->pull(v)) { state = 2; mcj_throw_nsee(); }
        return v;
    }
    McjObj* j_next() override { return McjPrimStreamBase<T>::box(next_prim()); }
    void mcj_trace(McjGcVisitor& v) override {
        if (stream) v.visit(stream);
    }
};
struct McjIntIterObj : McjPrimIterObj<int32_t> {
    explicit McjIntIterObj(McjIntStreamObj* s) noexcept
        : McjPrimIterObj<int32_t>(&MCJ_CLS_java_util_PrimitiveIterator_OfInt, s) {}
};
struct McjLongIterObj : McjPrimIterObj<int64_t> {
    explicit McjLongIterObj(McjLongStreamObj* s) noexcept
        : McjPrimIterObj<int64_t>(&MCJ_CLS_java_util_PrimitiveIterator_OfLong, s) {}
};
struct McjDoubleIterObj : McjPrimIterObj<double> {
    explicit McjDoubleIterObj(McjDoubleStreamObj* s) noexcept
        : McjPrimIterObj<double>(&MCJ_CLS_java_util_PrimitiveIterator_OfDouble, s) {}
};

struct McjStreamObj : McjObj {
    GcObjBuf data;
    GcObjBuf close_handlers;
    // Optional lazy infinite/derived source (Stream.iterate / generate / *Stream.boxed / mapToObj).
    bool lazy = false;
    bool lazy_started = false;
    bool lazy_done = false;
    McjObj* lazy_cur = nullptr;
    McjObj* lazy_next_fn = nullptr;
    McjObj* lazy_gen_fn = nullptr;
    McjStreamObj* lazy_parent = nullptr;
    McjIntStreamObj* lazy_int_parent = nullptr;
    McjLongStreamObj* lazy_long_parent = nullptr;
    McjDoubleStreamObj* lazy_double_parent = nullptr;
    McjObj* lazy_pred = nullptr; // filter predicate when lazy_parent != nullptr
    McjObj* lazy_map = nullptr;  // map function when lazy_parent / lazy_*_parent != nullptr
    int64_t lazy_skip = 0;       // remaining elements to skip when lazy_parent != nullptr
    bool lazy_drop_while = false;
    McjStreamObj() noexcept : McjObj(&MCJ_CLS_java_util_stream_Stream) {}
    bool next_lazy(McjObj*& out) {
        if (lazy_done) return false;
        McjGcKeep _ks(this);
        if (lazy_parent) {
            while (true) {
                McjObj* e = nullptr;
                if (!lazy_parent->next_lazy(e)) { lazy_done = true; return false; }
                McjGcKeep _ke(e);
                if (lazy_skip > 0) { --lazy_skip; continue; }
                if (lazy_drop_while && lazy_pred) {
                    if (lazy_pred->j_test(e)) continue;
                    lazy_drop_while = false;
                    lazy_pred = nullptr;
                } else if (lazy_pred) {
                    if (!lazy_pred->j_test(e)) continue;
                }
                if (lazy_map) e = lazy_map->j_apply(e);
                out = e;
                return true;
            }
        }
        if (lazy_int_parent) {
            int32_t iv = 0;
            if (!lazy_int_parent->pull(iv)) { lazy_done = true; return false; }
            McjObj* e = rt_Integer_valueOf_I(iv);
            if (lazy_map) {
                McjObj* m = lazy_map;
                McjGcKeep _ke(e); McjGcKeep _km(m);
                e = m->j_apply(e);
            }
            out = e;
            return true;
        }
        if (lazy_long_parent) {
            int64_t lv = 0;
            if (!lazy_long_parent->pull(lv)) { lazy_done = true; return false; }
            McjObj* e = rt_Long_valueOf_J(lv);
            if (lazy_map) {
                McjObj* m = lazy_map;
                McjGcKeep _ke(e); McjGcKeep _km(m);
                e = m->j_apply(e);
            }
            out = e;
            return true;
        }
        if (lazy_double_parent) {
            double dv = 0.0;
            if (!lazy_double_parent->pull(dv)) { lazy_done = true; return false; }
            McjObj* e = rt_Double_valueOf_D(dv);
            if (lazy_map) {
                McjObj* m = lazy_map;
                McjGcKeep _ke(e); McjGcKeep _km(m);
                e = m->j_apply(e);
            }
            out = e;
            return true;
        }
        if (lazy_gen_fn) {
            out = lazy_gen_fn->j_get();
            return true;
        }
        if (!lazy_started) {
            lazy_started = true;
            out = lazy_cur;
            return true;
        }
        lazy_cur = lazy_next_fn->j_apply(lazy_cur);
        out = lazy_cur;
        return true;
    }
    void materialize_lazy() {
        if (!lazy) return;
        McjGcKeep _ks(this);
        McjObj* e = nullptr;
        while (next_lazy(e)) {
            McjGcKeep _ke(e);
            data.push_back(e);
        }
        lazy = false;
        lazy_done = true;
        lazy_cur = nullptr;
        lazy_next_fn = nullptr;
        lazy_gen_fn = nullptr;
        lazy_parent = nullptr;
        lazy_int_parent = nullptr;
        lazy_long_parent = nullptr;
        lazy_double_parent = nullptr;
        lazy_pred = nullptr;
        lazy_map = nullptr;
    }
    McjObj* j_iterator() override;
    void j_close() override {
        if (close_handlers.empty()) return;
        GcObjBuf tmp = close_handlers;
        close_handlers = {};
        McjGcKeep _ktmp(tmp.array());
        for (McjObj* h : tmp) {
            if (h) h->j_run();
        }
    }
    void mcj_trace(McjGcVisitor& v) override {
        data.trace(v);
        close_handlers.trace(v);
        if (lazy_cur) v.visit(lazy_cur);
        if (lazy_next_fn) v.visit(lazy_next_fn);
        if (lazy_gen_fn) v.visit(lazy_gen_fn);
        if (lazy_parent) v.visit(lazy_parent);
        if (lazy_int_parent) v.visit(lazy_int_parent);
        if (lazy_long_parent) v.visit(lazy_long_parent);
        if (lazy_double_parent) v.visit(lazy_double_parent);
        if (lazy_pred) v.visit(lazy_pred);
        if (lazy_map) v.visit(lazy_map);
    }
};
bool stream_pull_lazy_obj(McjObj* s, McjObj*& out) {
    return static_cast<McjStreamObj*>(s)->next_lazy(out);
}
struct McjLazyStreamIterator : McjObj {
    McjStreamObj* stream = nullptr;
    McjObj* next_val = nullptr;
    uint8_t state = 0; // 0=unknown, 1=buffered, 2=exhausted
    explicit McjLazyStreamIterator(McjStreamObj* s) noexcept
        : McjObj(&MCJ_CLS_java_util_Iterator), stream(s) {}
    bool j_hasNext() override {
        if (state == 1) return true;
        if (state == 2) return false;
        McjGcKeep _ks(this);
        McjObj* e = nullptr;
        if (stream->next_lazy(e)) { next_val = e; state = 1; return true; }
        state = 2;
        return false;
    }
    McjObj* j_next() override {
        if (state == 1) { state = 0; McjObj* e = next_val; next_val = nullptr; return e; }
        if (state == 2) mcj_throw_nsee();
        McjGcKeep _ks(this);
        McjObj* e = nullptr;
        if (!stream->next_lazy(e)) { state = 2; mcj_throw_nsee(); }
        return e;
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (stream) v.visit(stream);
        if (next_val) v.visit(next_val);
    }
};
struct McjCollectorObj : McjObj {
    int kind = 0; // 0=toList, 1=toSet, 2=joining, 3=custom, 4=counting, 5=toCollection, 6=toMap, 7=groupingBy
    std::string delim;
    std::string prefix;
    std::string suffix;
    McjObj* supplier = nullptr;
    McjObj* accumulator = nullptr;
    McjObj* combiner = nullptr;
    McjObj* finisher = nullptr;
    McjCollectorObj(int k, std::string d = "", std::string p = "", std::string s = "")
        : McjObj(&MCJ_CLS_java_util_stream_Collector), kind(k), delim(std::move(d)), prefix(std::move(p)), suffix(std::move(s)) {}
    void mcj_trace(McjGcVisitor& v) override {
        if (supplier) v.visit(supplier);
        if (accumulator) v.visit(accumulator);
        if (combiner) v.visit(combiner);
        if (finisher) v.visit(finisher);
    }
};
const void* const kVptrStream = mcj_init_vptr<McjStreamObj>();
const void* const kVptrIntStream = mcj_init_vptr<McjIntStreamObj>();
const void* const kVptrLongStream = mcj_init_vptr<McjLongStreamObj>();
const void* const kVptrDoubleStream = mcj_init_vptr<McjDoubleStreamObj>();
const void* const kVptrIntIter = mcj_init_vptr<McjIntIterObj>(nullptr);
const void* const kVptrLongIter = mcj_init_vptr<McjLongIterObj>(nullptr);
const void* const kVptrDoubleIter = mcj_init_vptr<McjDoubleIterObj>(nullptr);
const void* const kVptrCollector = mcj_init_vptr<McjCollectorObj>(0);
inline McjStreamObj* as_stream(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrStream ? static_cast<McjStreamObj*>(o) : nullptr;
}
inline McjIntStreamObj* as_int_stream(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrIntStream ? static_cast<McjIntStreamObj*>(o) : nullptr;
}
inline McjLongStreamObj* as_long_stream(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrLongStream ? static_cast<McjLongStreamObj*>(o) : nullptr;
}
inline McjDoubleStreamObj* as_double_stream(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrDoubleStream ? static_cast<McjDoubleStreamObj*>(o) : nullptr;
}
inline McjIntIterObj* as_int_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrIntIter ? static_cast<McjIntIterObj*>(o) : nullptr;
}
inline McjLongIterObj* as_long_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrLongIter ? static_cast<McjLongIterObj*>(o) : nullptr;
}
inline McjDoubleIterObj* as_double_iter(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrDoubleIter ? static_cast<McjDoubleIterObj*>(o) : nullptr;
}
inline McjCollectorObj* as_collector(McjObj* o) noexcept {
    return obj_vptr(o) == kVptrCollector ? static_cast<McjCollectorObj*>(o) : nullptr;
}
} // namespace

#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjStreamObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjIntIterObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjLongIterObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjLazyStreamIterator> : std::true_type {};
#endif

namespace {
McjObj* McjStreamObj::j_iterator() {
    if (lazy) {
        McjGcKeep _ks(this);
        return mcj_alloc<McjLazyStreamIterator>(this);
    }
    if (data.empty()) return make_empty_iterator();
    McjGcKeep _ks(this);
    GcObjBuf snap = data;
    return mcj_alloc<McjVecIterator>(snap);
}
} // namespace

McjObj* rt_Collection_stream(McjObj* self) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    McjObj* it = self->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) ns->data.push_back(it->j_next());
    return ns;
}
McjObj* rt_Stream_empty() { return mcj_alloc<McjStreamObj>(); }
McjObj* rt_Stream_of_1(McjObj* t) {
    McjGcKeep _kt(t);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(1u);
    ns->data.push_back_unchecked(t);
    return ns;
}
McjObj* rt_Stream_ofNullable(McjObj* t) {
    if (!t) return mcj_alloc<McjStreamObj>();
    return rt_Stream_of_1(t);
}
McjObj* rt_Stream_iterate_2(McjObj* seed, McjObj* fn) {
    mcj_check_null(fn);
    McjGcKeep _ks(seed); McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<McjStreamObj>();
    ns->lazy = true;
    ns->lazy_cur = seed;
    ns->lazy_next_fn = fn;
    return ns;
}
McjObj* rt_Stream_iterate_3(McjObj* seed, McjObj* has_next, McjObj* fn) {
    mcj_check_null(has_next); mcj_check_null(fn);
    McjGcKeep _kh(has_next); McjGcKeep _kf(fn);
    McjObj* cur = seed;
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    while (true) {
        McjGcKeep _kc(cur);
        if (!has_next->j_test(cur)) break;
        ns->data.push_back(cur);
        cur = fn->j_apply(cur);
    }
    return ns;
}
McjObj* rt_Stream_generate(McjObj* supplier) {
    mcj_check_null(supplier);
    McjGcKeep _ks(supplier);
    auto* ns = mcj_alloc<McjStreamObj>();
    ns->lazy = true;
    ns->lazy_gen_fn = supplier;
    return ns;
}
McjObj* rt_Stream_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(arr_obj)); McjGcKeep _mcj_ka(arr);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.assign_span(arr->elems.data(), arr->elems.size());
    return ns;
}
McjObj* rt_Stream_concat(McjObj* a_obj, McjObj* b_obj) {
    auto* a = static_cast<McjStreamObj*>(mcj_check_null(a_obj));
    auto* b = static_cast<McjStreamObj*>(mcj_check_null(b_obj));
    McjGcKeep _ka(a);
    McjGcKeep _kb(b);
    a->materialize_lazy();
    b->materialize_lazy();
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(a->data.size() + b->data.size());
    ns->data.append_span(a->data.data(), a->data.size());
    ns->data.append_span(b->data.data(), b->data.size());
    return ns;
}
McjObj* rt_Matcher_results(McjObj* self) {
    auto* m = static_cast<McjMatcherObj*>(mcj_check_null(self));
    McjGcKeep _km(m);
    m->search_pos = 0;
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    while (rt_Matcher_find(m)) ns->data.push_back(rt_Matcher_toMatchResult(m));
    return ns;
}
McjObj* rt_Stream_filter(McjObj* self, McjObj* pred) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(pred); McjGcKeep _mcj_kp(pred);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (s->lazy) {
        ns->lazy = true; ns->lazy_parent = s; ns->lazy_pred = pred;
        return ns;
    }
    McjGcKeep _mcj_kns(ns);
    for (McjObj* e : s->data) {
        if (pred->j_test(e)) ns->data.push_back(e);
    }
    return ns;
}
McjObj* rt_Stream_map(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(fn); McjGcKeep _mcj_kf(fn);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (s->lazy) {
        ns->lazy = true; ns->lazy_parent = s; ns->lazy_map = fn;
        return ns;
    }
    McjGcKeep _mcj_kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (McjObj* e : s->data) ns->data.push_back_unchecked(fn->j_apply(e));
    return ns;
}
McjObj* rt_Stream_flatMap(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(fn); McjGcKeep _mcj_kf(fn);
    s->materialize_lazy();
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _mcj_kns(ns);
    for (McjObj* e : s->data) {
        McjObj* sub = fn->j_apply(e);
        if (sub) {
            auto* ss = static_cast<McjStreamObj*>(sub); McjGcKeep _mcj_kss(ss);
            ss->materialize_lazy();
            ns->data.append_span(ss->data.data(), ss->data.size());
        }
    }
    return ns;
}
void rt_Stream_forEach(McjObj* self, McjObj* consumer) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(consumer); McjGcKeep _mcj_kc(consumer);
    if (s->lazy) {
        McjObj* e = nullptr;
        while (s->next_lazy(e)) {
            McjGcKeep _ke(e);
            consumer->j_accept(e);
        }
        return;
    }
    for (McjObj* e : s->data) consumer->j_accept(e);
}
McjObj* mcj_collector_char(int32_t ord) {
    static const char* const kNames[3] = { "CONCURRENT", "UNORDERED", "IDENTITY_FINISH" };
    static McjEnumBase* vals[3] = { nullptr, nullptr, nullptr };
    if (ord < 0 || ord >= 3) ord = 0;
    if (!vals[ord]) {
        auto* e = new McjEnumBase(&MCJ_CLS_java_util_stream_Collector_Characteristics);
        e->enum_name = mcj_str_literal(kNames[ord], std::strlen(kNames[ord]));
        e->enum_ordinal = ord;
        mcj_gc_pin_object(e);
        vals[ord] = e;
    }
    return vals[ord];
}
McjObj* rt_Collector_of_4(McjObj* sup, McjObj* acc, McjObj* comb, McjObj* chars) {
    mcj_check_null(sup); mcj_check_null(acc); mcj_check_null(comb); mcj_check_null(chars);
    auto* c = mcj_alloc<McjCollectorObj>(3);
    c->supplier = sup; c->accumulator = acc; c->combiner = comb; c->finisher = nullptr;
    return c;
}
McjObj* rt_Collector_of_5(McjObj* sup, McjObj* acc, McjObj* comb, McjObj* fin, McjObj* chars) {
    mcj_check_null(sup); mcj_check_null(acc); mcj_check_null(comb); mcj_check_null(fin); mcj_check_null(chars);
    auto* c = mcj_alloc<McjCollectorObj>(3);
    c->supplier = sup; c->accumulator = acc; c->combiner = comb; c->finisher = fin;
    return c;
}
static McjObj* invoke_zero_arg_method(McjObj* obj, const char* name, const char* desc) {
    if (!obj || !obj->klass) return nullptr;
    for (const McjClassInfo* ci = obj->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
                return m.invoke(obj, nullptr, 0).r;
            }
        }
    }
    return nullptr;
}
McjObj* rt_Stream_collect(McjObj* self, McjObj* collector) {
    auto* s = as_stream(mcj_check_null(self)); McjGcKeep _mcj_ks(self);
    if (!s) mcj_throw_uoe("Stream.collect requires runtime Stream");
    mcj_check_null(collector);
    McjGcKeep _mcj_kc(collector);
    s->materialize_lazy();
    if (auto* c = as_collector(collector)) {
        if (c->kind == 0) {
            auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
            l->items.assign(s->data.begin(), s->data.end());
            return l;
        }
        if (c->kind == 1) {
            auto* set = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_HashSet);
            McjGcKeep _kset(set);
            for (McjObj* e : s->data) rt_Collection_add(set, e);
            return set;
        }
        if (c->kind == 3) {
            McjObj* acc = c->supplier->j_get();
            McjGcKeep _kacc(acc);
            for (McjObj* e : s->data) c->accumulator->j_biAccept(acc, e);
            return c->finisher ? c->finisher->j_apply(acc) : acc;
        }
        if (c->kind == 4) {
            return rt_Long_valueOf_J(static_cast<int64_t>(s->data.size()));
        }
        if (c->kind == 5) {
            McjObj* col = mcj_check_null(c->supplier->j_get());
            McjGcKeep _kcol(col);
            for (McjObj* e : s->data) rt_Collection_add(col, e);
            return col;
        }
        if (c->kind == 6) {
            McjObj* map = c->finisher ? mcj_check_null(c->finisher->j_get()) : mcj_new_HashMap();
            McjGcKeep _km(map);
            for (McjObj* e : s->data) {
                McjObj* k = c->supplier->j_apply(e);
                McjGcKeep _kk(k);
                McjObj* v = mcj_check_null(c->accumulator->j_apply(e));
                McjGcKeep _kv(v);
                if (c->combiner) {
                    McjObj* prev = rt_Map_get(map, k);
                    if (prev != nullptr) {
                        McjGcKeep _kp(prev);
                        McjObj* merged = c->combiner->j_biApply(prev, v);
                        if (merged == nullptr) rt_Map_remove(map, k);
                        else rt_Map_put(map, k, merged);
                    } else {
                        rt_Map_put(map, k, v);
                    }
                } else {
                    if (rt_Map_containsKey(map, k)) mcj_throw_ise("Duplicate key");
                    rt_Map_put(map, k, v);
                }
            }
            return map;
        }
        if (c->kind == 7) {
            McjObj* map = c->accumulator
                ? mcj_check_null(c->accumulator->j_get())
                : mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_LinkedHashMap);
            McjGcKeep _km(map);
            auto* keys = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
            McjGcKeep _kkeys(keys);
            for (McjObj* e : s->data) {
                McjObj* k = mcj_check_null(c->supplier->j_apply(e));
                McjGcKeep _kk(k);
                auto* bucket = static_cast<McjListBase*>(rt_Map_get(map, k));
                if (!bucket) {
                    bucket = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
                    McjGcKeep _kb(bucket);
                    rt_Map_put(map, k, bucket);
                    keys->items.push_back(k);
                }
                bucket->items.push_back(e);
            }
            if (c->combiner) {
                for (McjObj* k : keys->items) {
                    McjGcKeep _kk(k);
                    auto* bucket = static_cast<McjListBase*>(rt_Map_get(map, k));
                    McjGcKeep _kb(bucket);
                    auto* bs = mcj_alloc<McjStreamObj>();
                    McjGcKeep _kbs(bs);
                    bs->data.assign_list(bucket->items, 0u, bucket->items.size());
                    McjObj* fv = rt_Stream_collect(bs, c->combiner);
                    rt_Map_put(map, k, fv);
                }
            }
            return map;
        }
        if (c->kind == 8) {
            McjObj* mid = rt_Stream_collect(s, c->combiner);
            McjGcKeep _kmid(mid);
            return c->finisher->j_apply(mid);
        }
        if (c->kind == 9) {
            McjObj* mapped = rt_Stream_map(s, c->supplier);
            McjGcKeep _kmap(mapped);
            return rt_Stream_collect(mapped, c->combiner);
        }
        if (c->kind == 10) {
            auto* ts = mcj_alloc<McjStreamObj>();
            McjGcKeep _kts(ts);
            auto* fs = mcj_alloc<McjStreamObj>();
            McjGcKeep _kfs(fs);
            for (McjObj* e : s->data) {
                if (c->supplier->j_test(e)) ts->data.push_back(e);
                else fs->data.push_back(e);
            }
            McjObj* map = mcj_new_HashMap();
            McjGcKeep _km(map);
            McjObj* tv = rt_Stream_collect(ts, c->combiner);
            McjGcKeep _ktv(tv);
            McjObj* fv = rt_Stream_collect(fs, c->combiner);
            McjGcKeep _kfv(fv);
            rt_Map_put(map, mcj_bool_true(), tv);
            rt_Map_put(map, mcj_bool_false(), fv);
            return map;
        }
        std::string out = c->prefix;
        for (size_t i = 0; i < s->data.size(); ++i) {
            if (i) out += c->delim;
            out += mcj_obj_to_utf8(s->data[i]);
        }
        out += c->suffix;
        return mcj_str_from_utf8(out);
    }
    // General Collector: invoke supplier()/accumulator()/finisher() via McjMethodInfo::invoke trampolines
    McjObj* sup = invoke_zero_arg_method(collector, "supplier", "()Ljava/util/function/Supplier;");
    McjObj* acc_fn = invoke_zero_arg_method(collector, "accumulator", "()Ljava/util/function/BiConsumer;");
    if (sup && acc_fn) {
        McjObj* fin = invoke_zero_arg_method(collector, "finisher", "()Ljava/util/function/Function;");
        McjObj* acc = sup->j_get();
        for (McjObj* e : s->data) acc_fn->j_biAccept(acc, e);
        return fin ? fin->j_apply(acc) : acc;
    }
    mcj_throw_uoe("Stream.collect: unsupported Collector implementation");
}
McjObj* rt_Stream_toList(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    s->materialize_lazy();
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    l->items.assign(s->data.begin(), s->data.end());
    l->unmodifiable = true;
    return l;
}
McjObj* rt_Stream_toArray(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    s->materialize_lazy();
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, static_cast<int32_t>(s->data.size()));
    for (size_t i = 0; i < s->data.size(); ++i) arr->elems[i] = s->data[i];
    return arr;
}
int64_t rt_Stream_count(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    if (s->lazy) {
        int64_t n = 0;
        McjObj* e = nullptr;
        while (s->next_lazy(e)) ++n;
        return n;
    }
    return static_cast<int64_t>(s->data.size());
}
McjObj* rt_Stream_findFirst(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    if (s->lazy) {
        McjObj* e = nullptr;
        if (!s->next_lazy(e)) return rt_Optional_empty();
        return rt_Optional_of(e);
    }
    return s->data.empty() ? rt_Optional_empty() : rt_Optional_of(s->data.front());
}
int32_t rt_Stream_anyMatch(McjObj* self, McjObj* pred) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(pred); McjGcKeep _mcj_kp(pred);
    if (s->lazy) {
        McjObj* e = nullptr;
        while (s->next_lazy(e)) if (pred->j_test(e)) return 1;
        return 0;
    }
    for (McjObj* e : s->data) if (pred->j_test(e)) return 1;
    return 0;
}
int32_t rt_Stream_allMatch(McjObj* self, McjObj* pred) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(pred); McjGcKeep _mcj_kp(pred);
    if (s->lazy) {
        McjObj* e = nullptr;
        while (s->next_lazy(e)) if (!pred->j_test(e)) return 0;
        return 1;
    }
    for (McjObj* e : s->data) if (!pred->j_test(e)) return 0;
    return 1;
}
int32_t rt_Stream_noneMatch(McjObj* self, McjObj* pred) { return rt_Stream_anyMatch(self, pred) ? 0 : 1; }
McjObj* rt_Stream_distinct(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    s->materialize_lazy();
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    for (McjObj* e : s->data) {
        bool dup = false;
        for (McjObj* x : ns->data) if (java_eq(x, e)) { dup = true; break; }
        if (!dup) ns->data.push_back(e);
    }
    return ns;
}
McjObj* rt_Stream_sorted(McjObj* self) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    s->materialize_lazy();
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.clone_from(s->data);
    if (ns->data.size() > 1u) {
        std::stable_sort(ns->data.begin(), ns->data.end(), [](McjObj* a, McjObj* b) { return cmp_objs(a, b, nullptr) < 0; });
    }
    return ns;
}
McjObj* rt_Stream_limit(McjObj* self, int64_t max_size) {
    if (max_size < 0) mcj_throw_iae("maxSize < 0");
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    if (s->lazy) {
        for (int64_t i = 0; i < max_size; ++i) {
            McjObj* e = nullptr;
            if (!s->next_lazy(e)) break;
            ns->data.push_back(e);
        }
        return ns;
    }
    size_t n = static_cast<size_t>(std::min<int64_t>(max_size, static_cast<int64_t>(s->data.size())));
    ns->data.assign_span(s->data.data(), n);
    return ns;
}
McjObj* rt_Stream_skip(McjObj* self, int64_t n) {
    if (n < 0) mcj_throw_iae("n < 0");
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (s->lazy) {
        ns->lazy = true; ns->lazy_parent = s; ns->lazy_skip = n;
        return ns;
    }
    McjGcKeep _kns(ns);
    size_t off = static_cast<size_t>(std::min<int64_t>(n, static_cast<int64_t>(s->data.size())));
    ns->data.assign_span(s->data.data() + off, s->data.size() - off);
    return ns;
}

McjObj* rt_IntStream_range(int32_t start, int32_t end) {
    std::vector<int32_t> d;
    if (end > start) {
        d.reserve(static_cast<size_t>(end - start));
        for (int32_t i = start; i < end; ++i) d.push_back(i);
    }
    return mcj_alloc<McjIntStreamObj>(std::move(d));
}
McjObj* rt_IntStream_rangeClosed(int32_t start, int32_t end) {
    std::vector<int32_t> d;
    if (end >= start) {
        d.reserve(static_cast<size_t>(end - start) + 1);
        for (int64_t i = start; i <= end; ++i) d.push_back(static_cast<int32_t>(i));
    }
    return mcj_alloc<McjIntStreamObj>(std::move(d));
}
namespace {
template <typename S, typename T>
McjObj* prim_stream_iterate_2(T seed, McjObj* fn) {
    mcj_check_null(fn);
    McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<S>();
    ns->kind = S::Kind::ITERATE;
    ns->cur = seed;
    ns->fn = fn;
    return ns;
}
template <typename S, typename T>
McjObj* prim_stream_iterate_3(T seed, McjObj* has_next, McjObj* fn) {
    mcj_check_null(has_next);
    mcj_check_null(fn);
    McjGcKeep _kh(has_next);
    McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<S>();
    ns->kind = S::Kind::ITERATE;
    ns->cur = seed;
    ns->pred = has_next;
    ns->fn = fn;
    return ns;
}
template <typename S>
McjObj* prim_stream_filter_like(McjObj* self, McjObj* pred, typename S::Kind k) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    mcj_check_null(pred);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kp(pred);
    auto* ns = mcj_alloc<S>();
    ns->kind = k;
    ns->parent = s;
    ns->pred = pred;
    return ns;
}
template <typename S>
McjObj* prim_stream_map(McjObj* self, McjObj* fn) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<S>();
    ns->kind = S::Kind::MAP;
    ns->parent = s;
    ns->fn = fn;
    return ns;
}
template <typename S>
McjObj* prim_stream_count_stage(McjObj* self, int64_t n, typename S::Kind k, const char* msg) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    if (n < 0) mcj_throw_iae(msg);
    s->mark_consumed();
    McjGcKeep _ks(s);
    auto* ns = mcj_alloc<S>();
    ns->kind = k;
    ns->parent = s;
    ns->count_arg = n;
    return ns;
}
template <typename S, typename T>
void prim_stream_for_each(McjObj* self, McjObj* consumer) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    mcj_check_null(consumer);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kc(consumer);
    T v{};
    while (s->pull(v)) {
        McjObj* b = S::box(v);
        McjGcKeep _kb(b);
        consumer->j_accept(b);
    }
}
template <typename S, typename T, typename U>
T prim_stream_sum(McjObj* self) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    U sum = 0;
    T v{};
    while (s->pull(v)) sum += static_cast<U>(v);
    return static_cast<T>(sum);
}
template <typename S, typename T>
int64_t prim_stream_count(McjObj* self) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    s->mark_consumed();
    if (s->is_eager_data()) return static_cast<int64_t>(s->data.size());
    McjGcKeep _ks(s);
    int64_t n = 0;
    T v{};
    while (s->pull(v)) ++n;
    return n;
}
template <typename S, typename T>
int32_t prim_stream_any_match(McjObj* self, McjObj* pred) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    mcj_check_null(pred);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kp(pred);
    T v{};
    while (s->pull(v)) {
        McjObj* b = S::box(v);
        McjGcKeep _kb(b);
        if (pred->j_test(b)) return 1;
    }
    return 0;
}
template <typename S, typename T>
int32_t prim_stream_all_match(McjObj* self, McjObj* pred) {
    auto* s = static_cast<S*>(mcj_check_null(self));
    mcj_check_null(pred);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kp(pred);
    T v{};
    while (s->pull(v)) {
        McjObj* b = S::box(v);
        McjGcKeep _kb(b);
        if (!pred->j_test(b)) return 0;
    }
    return 1;
}
} // namespace

McjObj* rt_IntStream_empty() { return mcj_alloc<McjIntStreamObj>(); }
McjObj* rt_IntStream_of_1(int32_t v) { return mcj_alloc<McjIntStreamObj>(std::vector<int32_t>{v}); }
McjObj* rt_IntStream_iterate_2(int32_t seed, McjObj* fn) { return prim_stream_iterate_2<McjIntStreamObj>(seed, fn); }
McjObj* rt_IntStream_iterate_3(int32_t seed, McjObj* has_next, McjObj* fn) { return prim_stream_iterate_3<McjIntStreamObj>(seed, has_next, fn); }
McjObj* rt_IntStream_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjIntArray*>(mcj_check_null(arr_obj));
    McjGcKeep _ka(arr);
    return mcj_alloc<McjIntStreamObj>(arr->elems);
}
McjObj* rt_IntStream_filter(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjIntStreamObj>(self, pred, McjIntStreamObj::Kind::FILTER); }
McjObj* rt_IntStream_map(McjObj* self, McjObj* fn) { return prim_stream_map<McjIntStreamObj>(self, fn); }
McjObj* rt_IntStream_limit(McjObj* self, int64_t max_size) { return prim_stream_count_stage<McjIntStreamObj>(self, max_size, McjIntStreamObj::Kind::LIMIT, "maxSize < 0"); }
McjObj* rt_IntStream_skip(McjObj* self, int64_t n) { return prim_stream_count_stage<McjIntStreamObj>(self, n, McjIntStreamObj::Kind::SKIP, "n < 0"); }
McjObj* rt_IntStream_takeWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjIntStreamObj>(self, pred, McjIntStreamObj::Kind::TAKE_WHILE); }
McjObj* rt_IntStream_dropWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjIntStreamObj>(self, pred, McjIntStreamObj::Kind::DROP_WHILE); }
McjObj* rt_IntStream_iterator(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    return mcj_alloc<McjIntIterObj>(s);
}
McjObj* rt_IntStream_mapToObj(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_int_parent = s; ns->lazy_map = fn;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (int32_t v : s->data) {
        McjObj* b = rt_Integer_valueOf_I(v);
        McjGcKeep _kb(b);
        ns->data.push_back_unchecked(fn->j_apply(b));
    }
    return ns;
}
McjObj* rt_IntStream_boxed(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_int_parent = s;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (int32_t v : s->data) ns->data.push_back_unchecked(rt_Integer_valueOf_I(v));
    return ns;
}
void rt_IntStream_forEach(McjObj* self, McjObj* consumer) { prim_stream_for_each<McjIntStreamObj, int32_t>(self, consumer); }
int32_t rt_IntStream_sum(McjObj* self) { return prim_stream_sum<McjIntStreamObj, int32_t, uint32_t>(self); }
int64_t rt_IntStream_count(McjObj* self) { return prim_stream_count<McjIntStreamObj, int32_t>(self); }
McjObj* rt_IntStream_findFirst(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int32_t v = 0;
    return s->pull(v) ? rt_OptionalInt_of(v) : rt_OptionalInt_empty();
}
McjObj* rt_IntStream_toArray(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    if (s->is_eager_data()) {
        auto* arr = static_cast<McjIntArray*>(mcj_new_prim_array(10, static_cast<int32_t>(s->data.size())));
        arr->elems = s->data;
        return arr;
    }
    std::vector<int32_t> out;
    int32_t v = 0;
    while (s->pull(v)) out.push_back(v);
    auto* arr = static_cast<McjIntArray*>(mcj_new_prim_array(10, static_cast<int32_t>(out.size())));
    arr->elems = std::move(out);
    return arr;
}
McjObj* rt_Collectors_toList() { return mcj_alloc<McjCollectorObj>(0); }
McjObj* rt_Collectors_toSet() { return mcj_alloc<McjCollectorObj>(1); }
McjObj* rt_Collectors_joining_0() { return mcj_alloc<McjCollectorObj>(2, ""); }
McjObj* rt_Collectors_joining_1(McjObj* delim) {
    return mcj_alloc<McjCollectorObj>(2, mcj_obj_to_utf8(mcj_check_null(delim)));
}
McjObj* rt_Collectors_joining_3(McjObj* delim, McjObj* prefix, McjObj* suffix) {
    return mcj_alloc<McjCollectorObj>(2, mcj_obj_to_utf8(mcj_check_null(delim)),
                                      mcj_obj_to_utf8(mcj_check_null(prefix)),
                                      mcj_obj_to_utf8(mcj_check_null(suffix)));
}
McjObj* rt_Stream_min(McjObj* self, McjObj* cmp) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(cmp); McjGcKeep _kcmp(cmp);
    s->materialize_lazy();
    if (s->data.empty()) return rt_Optional_empty();
    McjObj* best = s->data[0];
    for (size_t i = 1; i < s->data.size(); ++i) {
        if (cmp->j_compare(s->data[i], best) < 0) best = s->data[i];
    }
    return rt_Optional_of(best);
}
McjObj* rt_Stream_max(McjObj* self, McjObj* cmp) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(cmp); McjGcKeep _kcmp(cmp);
    s->materialize_lazy();
    if (s->data.empty()) return rt_Optional_empty();
    McjObj* best = s->data[0];
    for (size_t i = 1; i < s->data.size(); ++i) {
        if (cmp->j_compare(s->data[i], best) > 0) best = s->data[i];
    }
    return rt_Optional_of(best);
}
McjObj* rt_Optional_orElseThrow_Sup(McjObj* self, McjObj* sup) {
    mcj_check_null(self); McjGcKeep _ks(self);
    McjGcKeep _ksup(sup);
    if (rt_Optional_isPresent(self)) return rt_Optional_get(self);
    McjObj* ex = mcj_check_null(sup)->j_get();
    mcj_throw(mcj_check_null(ex));
}
McjObj* rt_Optional_or(McjObj* self, McjObj* sup) {
    mcj_check_null(self); mcj_check_null(sup);
    if (rt_Optional_isPresent(self)) return self;
    McjObj* res = sup->j_get();
    return mcj_check_null(res);
}
void rt_Optional_ifPresentOrElse(McjObj* self, McjObj* action, McjObj* empty_action) {
    mcj_check_null(self); mcj_check_null(action); mcj_check_null(empty_action);
    if (rt_Optional_isPresent(self)) {
        McjObj* v = rt_Optional_get(self);
        action->j_accept(v);
    } else {
        empty_action->j_run();
    }
}
McjObj* rt_Optional_stream(McjObj* self) {
    mcj_check_null(self);
    if (rt_Optional_isPresent(self)) return rt_Stream_of_1(rt_Optional_get(self));
    return rt_Stream_empty();
}
void rt_Vector_ensureCapacity(McjObj* self, int32_t min_cap) {
    if (min_cap > 0) static_cast<McjListBase*>(mcj_check_null(self))->items.reserve(static_cast<size_t>(min_cap));
}
static McjObj* wrap_tree_set_view(McjSetBase* src, McjObj* sub_map) {
    McjGcKeep _ks(src), _km(sub_map);
    auto* out = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_TreeSet);
    out->backing = static_cast<McjMapBase*>(sub_map);
    out->unmodifiable = src->unmodifiable;
    return out;
}
McjObj* rt_SortedSet_comparator(McjObj* self) {
    return rt_Map_comparator(static_cast<McjSetBase*>(mcj_check_null(self))->backing);
}
McjObj* rt_SortedSet_subSet(McjObj* self, McjObj* from, McjObj* to) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_subMap(s->backing, from, to));
}
McjObj* rt_SortedSet_headSet(McjObj* self, McjObj* to) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_headMap(s->backing, to));
}
McjObj* rt_SortedSet_tailSet(McjObj* self, McjObj* from) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_tailMap(s->backing, from));
}
McjObj* rt_NavSet_subSet_4(McjObj* self, McjObj* from, int32_t from_inc, McjObj* to, int32_t to_inc) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_subMap_4(s->backing, from, from_inc, to, to_inc));
}
McjObj* rt_NavSet_headSet_2(McjObj* self, McjObj* to, int32_t to_inc) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_headMap_2(s->backing, to, to_inc));
}
McjObj* rt_NavSet_tailSet_2(McjObj* self, McjObj* from, int32_t from_inc) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_tailMap_2(s->backing, from, from_inc));
}
McjObj* rt_NavSet_descendingSet(McjObj* self) {
    auto* s = static_cast<McjSetBase*>(mcj_check_null(self));
    McjGcKeep _ks(s);
    return wrap_tree_set_view(s, rt_Map_descendingMap(s->backing));
}

// ===========================================================================
// SDK-tool Phase A: OptionalInt, OptionalLong, logging.Logger/Level,
// jar.Manifest/Attributes/Attributes$Name, MessageFormat, Instant,
// Stream.mapToInt/mapToLong, IntStream.anyMatch/min, LongStream
// ===========================================================================

namespace {

struct McjOptionalIntObj : McjObj {
    bool present = false;
    int32_t value = 0;
    McjOptionalIntObj() : McjObj(&MCJ_CLS_java_util_OptionalInt) {}
    McjOptionalIntObj(bool p, int32_t v) : McjObj(&MCJ_CLS_java_util_OptionalInt), present(p), value(v) {}
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjOptionalIntObj*>(o) : nullptr;
        if (!other) return false;
        return present == other->present && (!present || value == other->value);
    }
    int32_t j_hashCode() override { return present ? value : 0; }
    McjString* j_toString() override {
        return present ? mcj_str_from_utf8("OptionalInt[" + std::to_string(value) + "]")
                       : mcj_str_from_utf8("OptionalInt.empty");
    }
};

struct McjOptionalLongObj : McjObj {
    bool present = false;
    int64_t value = 0;
    McjOptionalLongObj() : McjObj(&MCJ_CLS_java_util_OptionalLong) {}
    McjOptionalLongObj(bool p, int64_t v) : McjObj(&MCJ_CLS_java_util_OptionalLong), present(p), value(v) {}
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjOptionalLongObj*>(o) : nullptr;
        if (!other) return false;
        return present == other->present && (!present || value == other->value);
    }
    int32_t j_hashCode() override {
        return present ? static_cast<int32_t>(static_cast<uint64_t>(value) ^ (static_cast<uint64_t>(value) >> 32)) : 0;
    }
    McjString* j_toString() override {
        return present ? mcj_str_from_utf8("OptionalLong[" + std::to_string(value) + "]")
                       : mcj_str_from_utf8("OptionalLong.empty");
    }
};

struct McjOptionalDoubleObj : McjObj {
    bool present = false;
    double value = 0.0;
    McjOptionalDoubleObj() : McjObj(&MCJ_CLS_java_util_OptionalDouble) {}
    McjOptionalDoubleObj(bool p, double v) : McjObj(&MCJ_CLS_java_util_OptionalDouble), present(p), value(v) {}
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjOptionalDoubleObj*>(o) : nullptr;
        if (!other) return false;
        return present == other->present && (!present || rt_Double_compare(value, other->value) == 0);
    }
    int32_t j_hashCode() override { return present ? rt_Double_hashCode_D(value) : 0; }
    McjString* j_toString() override {
        if (!present) return mcj_str_from_utf8("OptionalDouble.empty");
        McjObj* ds = rt_Double_toString_D(value);
        McjGcKeep _kd(ds);
        return mcj_str_from_utf8("OptionalDouble[" + static_cast<McjString*>(ds)->to_utf8() + "]");
    }
};

struct McjLogLevelObj : McjObj {
    std::string name;
    int32_t value = 0;
    McjLogLevelObj(std::string n, int32_t v)
        : McjObj(&MCJ_CLS_java_util_logging_Level), name(std::move(n)), value(v) {}
    McjString* j_toString() override { return mcj_str_from_utf8(name); }
    int32_t j_hashCode() override { return value; }
    bool j_equals(McjObj* o) override {
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjLogLevelObj*>(o) : nullptr;
        return other && other->value == value;
    }
};

struct McjAttrNameObj : McjObj {
    std::string name;
    int32_t hash = 0;
    McjAttrNameObj() : McjObj(&MCJ_CLS_java_util_jar_Attributes_Name) {}
    explicit McjAttrNameObj(std::string n)
        : McjObj(&MCJ_CLS_java_util_jar_Attributes_Name) {
        set(std::move(n));
    }
    void set(std::string n) {
        name = std::move(n);
        uint32_t h = 0;
        for (unsigned char c : name) {
            unsigned char lc = (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c - 'A' + 'a') : c;
            h = h * 31u + lc;
        }
        hash = static_cast<int32_t>(h);
    }
    McjString* j_toString() override { return mcj_str_from_utf8(name); }
    int32_t j_hashCode() override { return hash; }
    bool j_equals(McjObj* o) override {
        if (this == o) return true;
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjAttrNameObj*>(o) : nullptr;
        if (!other || name.size() != other->name.size()) return false;
        for (size_t i = 0; i < name.size(); ++i) {
            unsigned char a = static_cast<unsigned char>(name[i]);
            unsigned char b = static_cast<unsigned char>(other->name[i]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) return false;
        }
        return true;
    }
};

struct McjJarManifestObj : McjObj {
    McjMapBase* main_attrs = nullptr;
    McjMapBase* entries = nullptr;
    McjJarManifestObj() : McjObj(&MCJ_CLS_java_util_jar_Manifest) {}
    void mcj_trace(McjGcVisitor& v) override {
        if (main_attrs) v.visit(main_attrs);
        if (entries) v.visit(entries);
    }
};

struct McjInstantObj : McjObj {
    int64_t seconds = 0;
    int32_t nanos = 0;
    McjInstantObj(int64_t s, int32_t n) : McjObj(&MCJ_CLS_java_time_Instant), seconds(s), nanos(n) {}
    bool j_equals(McjObj* o) override {
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjInstantObj*>(o) : nullptr;
        return other && other->seconds == seconds && other->nanos == nanos;
    }
    int32_t j_hashCode() override {
        return static_cast<int32_t>(static_cast<uint64_t>(seconds) ^ (static_cast<uint64_t>(seconds) >> 32)) + 51 * nanos;
    }
    McjString* j_toString() override {
        return mcj_str_from_utf8(std::to_string(seconds) + "s");
    }
};

static bool is_valid_attr_name(const std::string& s) {
    if (s.empty() || s.size() > 70) return false;
    for (unsigned char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static void parse_manifest_bytes(const std::string& raw, McjMapBase* main_attrs, McjMapBase* entries) {
    // Split into logical lines handling CR, LF, CRLF and RFC-822 leading-space continuation.
    std::vector<std::string> lines;
    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        size_t start = i;
        while (i < n && raw[i] != '\n' && raw[i] != '\r') ++i;
        std::string line = raw.substr(start, i - start);
        if (i < n && raw[i] == '\r') {
            ++i;
            if (i < n && raw[i] == '\n') ++i;
        } else if (i < n && raw[i] == '\n') {
            ++i;
        }
        if (!line.empty() && line[0] == ' ' && !lines.empty() && !lines.back().empty()) {
            lines.back().append(line.substr(1));
        } else {
            lines.push_back(std::move(line));
        }
    }

    McjMapBase* cur_section = main_attrs;
    bool in_main = true;
    bool need_name = false;
    for (const std::string& line : lines) {
        if (line.empty()) {
            if (in_main) {
                if (main_attrs->impl && !main_attrs->impl->empty()) {
                    in_main = false;
                    need_name = true;
                    cur_section = nullptr;
                }
            } else {
                need_name = true;
                cur_section = nullptr;
            }
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) mcj_throw_ioe("invalid header field");
        std::string key = line.substr(0, colon);
        size_t vs = colon + 1;
        if (vs < line.size() && line[vs] == ' ') ++vs;
        std::string val = line.substr(vs);
        if (need_name) {
            std::string kl = key;
            for (char& c : kl) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (kl != "name") mcj_throw_ioe("Manifest section must start with Name");
            McjObj* entry_key = mcj_str_from_utf8(val);
            McjObj* existing = rt_Map_get(entries, entry_key);
            if (existing) {
                cur_section = static_cast<McjMapBase*>(existing);
            } else {
                cur_section = static_cast<McjMapBase*>(mcj_new_JarAttributes());
                rt_Map_put(entries, entry_key, cur_section);
            }
            need_name = false;
            continue;
        }
        if (cur_section) {
            if (!is_valid_attr_name(key)) mcj_throw_ioe(("invalid header field name: " + key).c_str());
            rt_Map_put(cur_section, mcj_alloc<McjAttrNameObj>(key), mcj_str_from_utf8(val));
        }
    }
}

static void write_manifest_line(std::string& out, const std::string& name, const std::string& val) {
    std::string full = name + ": " + val;
    size_t pos = 0;
    size_t limit = 70;
    while (pos < full.size()) {
        if (pos > 0) {
            out.push_back(' ');
            limit = 69;
        }
        size_t chunk = std::min(limit, full.size() - pos);
        out.append(full, pos, chunk);
        out.append("\r\n");
        pos += chunk;
    }
}

} // namespace

// OptionalInt
McjObj* rt_OptionalInt_empty() {
    static std::once_flag once;
    static McjOptionalIntObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjOptionalIntObj(false, 0);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
McjObj* rt_OptionalInt_of(int32_t v) { return mcj_alloc<McjOptionalIntObj>(true, v); }
int32_t rt_OptionalInt_isPresent(McjObj* self) {
    return static_cast<McjOptionalIntObj*>(mcj_check_null(self))->present ? 1 : 0;
}
int32_t rt_OptionalInt_isEmpty(McjObj* self) {
    return static_cast<McjOptionalIntObj*>(mcj_check_null(self))->present ? 0 : 1;
}
int32_t rt_OptionalInt_getAsInt(McjObj* self) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    if (!o->present) mcj_throw_nsee("No value present");
    return o->value;
}
int32_t rt_OptionalInt_orElse(McjObj* self, int32_t other) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    return o->present ? o->value : other;
}
int32_t rt_OptionalInt_orElseGet(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    return rt_Number_intValue(mcj_check_null(sup)->j_get());
}
int32_t rt_OptionalInt_orElseThrow(McjObj* self) { return rt_OptionalInt_getAsInt(self); }
void rt_OptionalInt_ifPresent(McjObj* self, McjObj* action) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        mcj_check_null(action)->j_accept(rt_Integer_valueOf_I(o->value));
    }
}
void rt_OptionalInt_ifPresentOrElse(McjObj* self, McjObj* action, McjObj* empty_action) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        mcj_check_null(action)->j_accept(rt_Integer_valueOf_I(o->value));
    } else {
        mcj_check_null(empty_action)->j_run();
    }
}
int32_t rt_OptionalInt_orElseThrow_Sup(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    McjObj* ex = mcj_check_null(sup)->j_get();
    mcj_throw(mcj_check_null(ex));
}
McjObj* rt_OptionalInt_stream(McjObj* self) {
    auto* o = static_cast<McjOptionalIntObj*>(mcj_check_null(self));
    return o->present ? mcj_alloc<McjIntStreamObj>(std::vector<int32_t>{o->value}) : mcj_alloc<McjIntStreamObj>();
}

// OptionalLong
McjObj* rt_OptionalLong_empty() {
    static std::once_flag once;
    static McjOptionalLongObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjOptionalLongObj(false, 0);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
McjObj* rt_OptionalLong_of(int64_t v) { return mcj_alloc<McjOptionalLongObj>(true, v); }
int32_t rt_OptionalLong_isPresent(McjObj* self) {
    return static_cast<McjOptionalLongObj*>(mcj_check_null(self))->present ? 1 : 0;
}
int32_t rt_OptionalLong_isEmpty(McjObj* self) {
    return static_cast<McjOptionalLongObj*>(mcj_check_null(self))->present ? 0 : 1;
}
int64_t rt_OptionalLong_getAsLong(McjObj* self) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    if (!o->present) mcj_throw_nsee("No value present");
    return o->value;
}
int64_t rt_OptionalLong_orElse(McjObj* self, int64_t other) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    return o->present ? o->value : other;
}
int64_t rt_OptionalLong_orElseGet(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    return rt_Number_longValue(mcj_check_null(sup)->j_get());
}
int64_t rt_OptionalLong_orElseThrow(McjObj* self) { return rt_OptionalLong_getAsLong(self); }
int64_t rt_OptionalLong_orElseThrow_Sup(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    McjObj* ex = mcj_check_null(sup)->j_get();
    mcj_throw(mcj_check_null(ex));
}
void rt_OptionalLong_ifPresent(McjObj* self, McjObj* action) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        mcj_check_null(action)->j_accept(rt_Long_valueOf_J(o->value));
    }
}
void rt_OptionalLong_ifPresentOrElse(McjObj* self, McjObj* action, McjObj* empty_action) {
    auto* o = static_cast<McjOptionalLongObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        mcj_check_null(action)->j_accept(rt_Long_valueOf_J(o->value));
    } else {
        mcj_check_null(empty_action)->j_run();
    }
}

// java.util.logging.Level & Logger (no-op logger matching SDK CLI defaults)
McjObj* mcj_log_level(int32_t id) {
    static std::once_flag once;
    static McjLogLevelObj* levels[9] = {};
    std::call_once(once, []() {
        struct Spec { const char* name; int32_t val; };
        static const Spec kSpecs[9] = {
            {"OFF", INT32_MAX}, {"SEVERE", 1000}, {"WARNING", 900},
            {"INFO", 800}, {"CONFIG", 700}, {"FINE", 500},
            {"FINER", 400}, {"FINEST", 300}, {"ALL", INT32_MIN},
        };
        for (int i = 0; i < 9; ++i) {
            levels[i] = new McjLogLevelObj(kSpecs[i].name, kSpecs[i].val);
            mcj_gc_pin_object(levels[i]);
        }
    });
    if (id < 0 || id >= 9) id = 3;
    return levels[id];
}
McjObj* rt_Logger_getLogger(McjObj* /*name*/) {
    static std::once_flag once;
    static McjObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjObj(&MCJ_CLS_java_util_logging_Logger);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
void rt_Logger_log_LS(McjObj* self, McjObj* /*lvl*/, McjObj* /*msg*/) { mcj_check_null(self); }
void rt_Logger_log_LSO(McjObj* self, McjObj* /*lvl*/, McjObj* /*msg*/, McjObj* /*param*/) { mcj_check_null(self); }
void rt_Logger_log_LSOa(McjObj* self, McjObj* /*lvl*/, McjObj* /*msg*/, McjObj* /*params*/) { mcj_check_null(self); }
void rt_Logger_log_LST(McjObj* self, McjObj* /*lvl*/, McjObj* /*msg*/, McjObj* /*thrown*/) { mcj_check_null(self); }
int32_t rt_Logger_isLoggable(McjObj* self, McjObj* /*lvl*/) { mcj_check_null(self); return 0; }

// java.util.jar.Attributes$Name, Attributes, Manifest
McjObj* mcj_new_JarAttributesName() { return mcj_alloc<McjAttrNameObj>(); }
void rt_JarAttrName_init_S(McjObj* self, McjObj* name_obj) {
    auto* a = static_cast<McjAttrNameObj*>(mcj_check_null(self));
    std::string s = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (!is_valid_attr_name(s)) mcj_throw_iae(s.c_str());
    a->set(std::move(s));
}
McjObj* mcj_attr_name(int32_t id) {
    static std::once_flag once;
    static McjAttrNameObj* names[6] = {};
    std::call_once(once, []() {
        static const char* const kNames[6] = {
            "Manifest-Version", "Signature-Version", "Content-Type",
            "Main-Class", "Class-Path", "Name",
        };
        for (int i = 0; i < 6; ++i) {
            names[i] = new McjAttrNameObj(kNames[i]);
            mcj_gc_pin_object(names[i]);
        }
    });
    if (id < 0 || id >= 6) id = 0;
    return names[id];
}
McjObj* mcj_new_JarAttributes() { return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_jar_Attributes); }
void rt_JarAttributes_init(McjObj* self) { rt_Map_init(self); }
void rt_JarAttributes_init_I(McjObj* self, int32_t cap) { rt_Map_init_I(self, cap); }
void rt_JarAttributes_init_Attr(McjObj* self, McjObj* other) { rt_Map_init_Map(self, other); }
McjObj* rt_JarAttributes_getValue_Name(McjObj* self, McjObj* name_obj) {
    if (!name_obj) return nullptr;
    return rt_Map_get(self, name_obj);
}
McjObj* rt_JarAttributes_getValue_S(McjObj* self, McjObj* name_str) {
    auto* key = mcj_alloc<McjAttrNameObj>();
    rt_JarAttrName_init_S(key, name_str);
    return rt_Map_get(self, key);
}
McjObj* rt_JarAttributes_putValue_SS(McjObj* self, McjObj* name_str, McjObj* val_str) {
    auto* key = mcj_alloc<McjAttrNameObj>();
    rt_JarAttrName_init_S(key, name_str);
    return rt_Map_put(self, key, val_str);
}

McjObj* mcj_new_JarManifest() { return mcj_alloc<McjJarManifestObj>(); }
void rt_JarManifest_init(McjObj* self) {
    auto* m = static_cast<McjJarManifestObj*>(mcj_check_null(self));
    m->main_attrs = static_cast<McjMapBase*>(mcj_new_JarAttributes());
    m->entries = static_cast<McjMapBase*>(mcj_new_LinkedHashMap());
}
void rt_JarManifest_init_IS(McjObj* self, McjObj* is) {
    rt_JarManifest_init(self);
    auto* m = static_cast<McjJarManifestObj*>(self);
    auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
    std::string raw(reinterpret_cast<const char*>(bytes->elems.data()), bytes->elems.size());
    parse_manifest_bytes(raw, m->main_attrs, m->entries);
}
McjObj* rt_JarManifest_getMainAttributes(McjObj* self) {
    return static_cast<McjJarManifestObj*>(mcj_check_null(self))->main_attrs;
}
McjObj* rt_JarManifest_getAttributes(McjObj* self, McjObj* name) {
    auto* m = static_cast<McjJarManifestObj*>(mcj_check_null(self));
    return rt_Map_get(m->entries, name);
}
McjObj* rt_JarManifest_getEntries(McjObj* self) {
    return static_cast<McjJarManifestObj*>(mcj_check_null(self))->entries;
}
void rt_JarManifest_clear(McjObj* self) {
    auto* m = static_cast<McjJarManifestObj*>(mcj_check_null(self));
    rt_Map_clear(m->main_attrs);
    rt_Map_clear(m->entries);
}
void rt_JarManifest_write(McjObj* self, McjObj* os) {
    auto* m = static_cast<McjJarManifestObj*>(mcj_check_null(self));
    mcj_check_null(os);
    std::string out;
    if (m->main_attrs && m->main_attrs->impl) {
        McjObj* ver_key = mcj_attr_name(0);
        McjObj* ver_val = rt_Map_get(m->main_attrs, ver_key);
        if (ver_val) write_manifest_line(out, "Manifest-Version", mcj_obj_to_utf8(ver_val));
        m->main_attrs->impl->for_each_kv([&](McjObj* k, McjObj* v) {
            if (!k || k->j_equals(ver_key)) return;
            write_manifest_line(out, mcj_obj_to_utf8(k), v ? mcj_obj_to_utf8(v) : "");
        });
    }
    out.append("\r\n");
    if (m->entries && m->entries->impl) {
        m->entries->impl->for_each_kv([&](McjObj* ek, McjObj* ev) {
            if (!ek || !ev) return;
            write_manifest_line(out, "Name", mcj_obj_to_utf8(ek));
            auto* attrs = static_cast<McjMapBase*>(ev);
            if (attrs->impl) {
                attrs->impl->for_each_kv([&](McjObj* k, McjObj* v) {
                    if (!k) return;
                    write_manifest_line(out, mcj_obj_to_utf8(k), v ? mcj_obj_to_utf8(v) : "");
                });
            }
            out.append("\r\n");
        });
    }
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(out.size())));
    if (!out.empty()) std::memcpy(arr->elems.data(), out.data(), out.size());
    rt_OutputStream_write_B(os, arr);
}

// java.text.MessageFormat.format(String, Object...)
McjObj* rt_MessageFormat_format(McjObj* pat_obj, McjObj* args_obj) {
    std::string pat = static_cast<McjString*>(mcj_check_null(pat_obj))->to_utf8();
    auto* args = static_cast<McjObjArray*>(args_obj);
    std::string out;
    out.reserve(pat.size() + 16);
    bool in_quote = false;
    for (size_t i = 0; i < pat.size(); ++i) {
        char c = pat[i];
        if (c == '\'') {
            if (i + 1 < pat.size() && pat[i + 1] == '\'') {
                out.push_back('\'');
                ++i;
            } else {
                in_quote = !in_quote;
            }
        } else if (!in_quote && c == '{') {
            size_t j = i + 1;
            int32_t idx = 0;
            bool has_digit = false;
            while (j < pat.size() && pat[j] >= '0' && pat[j] <= '9') {
                idx = idx * 10 + (pat[j] - '0');
                has_digit = true;
                ++j;
            }
            size_t close = pat.find('}', j);
            if (!has_digit || close == std::string::npos) {
                out.push_back(c);
                continue;
            }
            if (args && idx >= 0 && static_cast<size_t>(idx) < args->elems.size()) {
                McjObj* arg = args->elems[static_cast<size_t>(idx)];
                out.append(arg ? mcj_obj_to_utf8(arg) : "null");
            } else {
                out.append(pat, i, close - i + 1);
            }
            i = close;
        } else {
            out.push_back(c);
        }
    }
    return mcj_str_from_utf8(out);
}

// java.time.Instant
McjObj* rt_Instant_now() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(now);
    auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now - secs);
    return mcj_alloc<McjInstantObj>(secs.count(), static_cast<int32_t>(nanos.count()));
}
McjObj* rt_Instant_ofEpochSecond(int64_t sec) { return mcj_alloc<McjInstantObj>(sec, 0); }
McjObj* rt_Instant_ofEpochSecond_JJ(int64_t sec, int64_t nano_adj) {
    int64_t q = nano_adj / 1000000000LL;
    int64_t r = nano_adj % 1000000000LL;
    if (r < 0) { r += 1000000000LL; --q; }
    __int128 total = static_cast<__int128>(sec) + static_cast<__int128>(q);
    constexpr int64_t kMinSecond = -31557014167219200LL;
    constexpr int64_t kMaxSecond = 31556889864403199LL;
    if (total < kMinSecond || total > kMaxSecond) {
        McjObj* ex = mcj_new_DateTimeException();
        McjGcKeep _ke(ex);
        rt_Throwable_init_S(ex, mcj_str_from_utf8("Instant exceeds minimum or maximum instant"));
        mcj_throw(ex);
    }
    return mcj_alloc<McjInstantObj>(static_cast<int64_t>(total), static_cast<int32_t>(r));
}
McjObj* rt_Instant_ofEpochMilli(int64_t ms) {
    int64_t sec = ms / 1000;
    int64_t rem = ms % 1000;
    if (rem < 0) { rem += 1000; --sec; }
    return mcj_alloc<McjInstantObj>(sec, static_cast<int32_t>(rem * 1000000LL));
}
int64_t rt_Instant_getEpochSecond(McjObj* self) {
    return static_cast<McjInstantObj*>(mcj_check_null(self))->seconds;
}
int32_t rt_Instant_getNano(McjObj* self) {
    return static_cast<McjInstantObj*>(mcj_check_null(self))->nanos;
}
int64_t rt_Instant_toEpochMilli(McjObj* self) {
    auto* inst = static_cast<McjInstantObj*>(mcj_check_null(self));
    return inst->seconds * 1000LL + inst->nanos / 1000000LL;
}

// Stream / IntStream / LongStream additions
McjObj* rt_Stream_mapToInt(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(fn); McjGcKeep _kf(fn);
    s->materialize_lazy();
    std::vector<int32_t> out;
    out.reserve(s->data.size());
    for (McjObj* e : s->data) out.push_back(rt_Number_intValue(fn->j_apply(e)));
    return mcj_alloc<McjIntStreamObj>(std::move(out));
}
McjObj* rt_Stream_mapToLong(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(fn); McjGcKeep _kf(fn);
    s->materialize_lazy();
    std::vector<int64_t> out;
    out.reserve(s->data.size());
    for (McjObj* e : s->data) out.push_back(rt_Number_longValue(fn->j_apply(e)));
    return mcj_alloc<McjLongStreamObj>(std::move(out));
}
McjObj* rt_Stream_mapToDouble(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(fn); McjGcKeep _kf(fn);
    if (s->lazy) {
        auto* ns = mcj_alloc<McjDoubleStreamObj>();
        ns->kind = McjDoubleStreamObj::Kind::MAP_FROM_OBJ;
        ns->obj_parent = s;
        ns->fn = fn;
        return ns;
    }
    std::vector<double> out;
    out.reserve(s->data.size());
    for (McjObj* e : s->data) out.push_back(rt_Number_doubleValue(mcj_check_null(fn->j_apply(e))));
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
int32_t rt_IntStream_anyMatch(McjObj* self, McjObj* pred) {
    return prim_stream_any_match<McjIntStreamObj, int32_t>(self, pred);
}
McjObj* rt_Stream_dropWhile(McjObj* self, McjObj* pred) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _ks(s);
    mcj_check_null(pred); McjGcKeep _kp(pred);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (s->lazy) {
        ns->lazy = true; ns->lazy_parent = s; ns->lazy_pred = pred; ns->lazy_drop_while = true;
        return ns;
    }
    McjGcKeep _kns(ns);
    bool dropping = true;
    for (McjObj* e : s->data) {
        if (dropping && pred->j_test(e)) continue;
        dropping = false;
        ns->data.push_back(e);
    }
    return ns;
}
McjObj* rt_Stream_takeWhile(McjObj* self, McjObj* pred) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _ks(s);
    mcj_check_null(pred); McjGcKeep _kp(pred);
    auto* ns = mcj_alloc<McjStreamObj>(); McjGcKeep _kns(ns);
    if (s->lazy) {
        McjObj* e = nullptr;
        while (s->next_lazy(e)) {
            McjGcKeep _ke(e);
            if (!pred->j_test(e)) break;
            ns->data.push_back(e);
        }
        return ns;
    }
    for (McjObj* e : s->data) {
        if (!pred->j_test(e)) break;
        ns->data.push_back(e);
    }
    return ns;
}
McjObj* rt_Stream_collect_3(McjObj* self, McjObj* sup, McjObj* acc_fn, McjObj* comb) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _ks(s);
    mcj_check_null(sup); McjGcKeep _ksup(sup);
    mcj_check_null(acc_fn); McjGcKeep _kaf(acc_fn);
    mcj_check_null(comb);
    s->materialize_lazy();
    McjObj* acc = sup->j_get();
    McjGcKeep _ka(acc);
    for (McjObj* e : s->data) acc_fn->j_biAccept(acc, e);
    return acc;
}
McjObj* rt_Stream_reduce_3(McjObj* self, McjObj* id, McjObj* acc_fn, McjObj* comb) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _ks(s);
    mcj_check_null(acc_fn); McjGcKeep _kaf(acc_fn);
    mcj_check_null(comb);
    McjGcKeep _kid(id);
    s->materialize_lazy();
    McjObj* res = id;
    for (McjObj* e : s->data) {
        McjGcKeep _kr(res);
        res = acc_fn->j_biApply(res, e);
    }
    return res;
}
int32_t rt_IntStream_allMatch(McjObj* self, McjObj* pred) {
    return prim_stream_all_match<McjIntStreamObj, int32_t>(self, pred);
}
int32_t rt_IntStream_noneMatch(McjObj* self, McjObj* pred) {
    return rt_IntStream_anyMatch(self, pred) ? 0 : 1;
}
McjObj* rt_IntStream_min(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int32_t best = 0;
    if (!s->pull(best)) return rt_OptionalInt_empty();
    int32_t v = 0;
    while (s->pull(v)) if (v < best) best = v;
    return rt_OptionalInt_of(best);
}
McjObj* rt_IntStream_max(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int32_t best = 0;
    if (!s->pull(best)) return rt_OptionalInt_empty();
    int32_t v = 0;
    while (s->pull(v)) if (v > best) best = v;
    return rt_OptionalInt_of(best);
}
McjObj* rt_LongStream_empty() { return mcj_alloc<McjLongStreamObj>(); }
McjObj* rt_LongStream_of_1(int64_t v) { return mcj_alloc<McjLongStreamObj>(std::vector<int64_t>{v}); }
McjObj* rt_LongStream_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjLongArray*>(mcj_check_null(arr_obj));
    McjGcKeep _ka(arr);
    return mcj_alloc<McjLongStreamObj>(arr->elems);
}
McjObj* rt_LongStream_iterate_2(int64_t seed, McjObj* fn) { return prim_stream_iterate_2<McjLongStreamObj>(seed, fn); }
McjObj* rt_LongStream_iterate_3(int64_t seed, McjObj* has_next, McjObj* fn) { return prim_stream_iterate_3<McjLongStreamObj>(seed, has_next, fn); }
McjObj* rt_LongStream_filter(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjLongStreamObj>(self, pred, McjLongStreamObj::Kind::FILTER); }
McjObj* rt_LongStream_map(McjObj* self, McjObj* fn) { return prim_stream_map<McjLongStreamObj>(self, fn); }
McjObj* rt_LongStream_limit(McjObj* self, int64_t max_size) { return prim_stream_count_stage<McjLongStreamObj>(self, max_size, McjLongStreamObj::Kind::LIMIT, "maxSize < 0"); }
McjObj* rt_LongStream_skip(McjObj* self, int64_t n) { return prim_stream_count_stage<McjLongStreamObj>(self, n, McjLongStreamObj::Kind::SKIP, "n < 0"); }
McjObj* rt_LongStream_takeWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjLongStreamObj>(self, pred, McjLongStreamObj::Kind::TAKE_WHILE); }
McjObj* rt_LongStream_dropWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjLongStreamObj>(self, pred, McjLongStreamObj::Kind::DROP_WHILE); }
McjObj* rt_LongStream_iterator(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    return mcj_alloc<McjLongIterObj>(s);
}
void rt_LongStream_forEach(McjObj* self, McjObj* consumer) { prim_stream_for_each<McjLongStreamObj, int64_t>(self, consumer); }
McjObj* rt_LongStream_findFirst(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int64_t v = 0;
    return s->pull(v) ? rt_OptionalLong_of(v) : rt_OptionalLong_empty();
}
int32_t rt_LongStream_anyMatch(McjObj* self, McjObj* pred) { return prim_stream_any_match<McjLongStreamObj, int64_t>(self, pred); }
int32_t rt_LongStream_allMatch(McjObj* self, McjObj* pred) { return prim_stream_all_match<McjLongStreamObj, int64_t>(self, pred); }
int32_t rt_LongStream_noneMatch(McjObj* self, McjObj* pred) { return rt_LongStream_anyMatch(self, pred) ? 0 : 1; }
McjObj* rt_LongStream_min(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int64_t best = 0;
    if (!s->pull(best)) return rt_OptionalLong_empty();
    int64_t v = 0;
    while (s->pull(v)) if (v < best) best = v;
    return rt_OptionalLong_of(best);
}
McjObj* rt_LongStream_max(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    int64_t best = 0;
    if (!s->pull(best)) return rt_OptionalLong_empty();
    int64_t v = 0;
    while (s->pull(v)) if (v > best) best = v;
    return rt_OptionalLong_of(best);
}
int32_t rt_PrimitiveIteratorOfInt_nextInt(McjObj* self) {
    mcj_check_null(self);
    if (auto* it = as_int_iter(self)) return it->next_prim();
    if (auto fn = find_user_method_rec(self->klass, "nextInt", "()I")) {
        return fn(self, nullptr, 0).i;
    }
    mcj_throw_uoe("PrimitiveIterator.OfInt.nextInt");
}
void rt_PrimitiveIteratorOfInt_forEachRemaining(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    McjGcKeep _ks(self); McjGcKeep _ka(action);
    if (auto* it = as_int_iter(self)) {
        while (it->j_hasNext()) {
            McjObj* b = rt_Integer_valueOf_I(it->next_prim());
            McjGcKeep _kb(b);
            action->j_accept(b);
        }
        return;
    }
    while (self->j_hasNext()) {
        McjObj* b = rt_Integer_valueOf_I(rt_PrimitiveIteratorOfInt_nextInt(self));
        McjGcKeep _kb(b);
        action->j_accept(b);
    }
}
int64_t rt_PrimitiveIteratorOfLong_nextLong(McjObj* self) {
    mcj_check_null(self);
    if (auto* it = as_long_iter(self)) return it->next_prim();
    if (auto fn = find_user_method_rec(self->klass, "nextLong", "()J")) {
        return fn(self, nullptr, 0).j;
    }
    mcj_throw_uoe("PrimitiveIterator.OfLong.nextLong");
}
void rt_PrimitiveIteratorOfLong_forEachRemaining(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    McjGcKeep _ks(self); McjGcKeep _ka(action);
    if (auto* it = as_long_iter(self)) {
        while (it->j_hasNext()) {
            McjObj* b = rt_Long_valueOf_J(it->next_prim());
            McjGcKeep _kb(b);
            action->j_accept(b);
        }
        return;
    }
    while (self->j_hasNext()) {
        McjObj* b = rt_Long_valueOf_J(rt_PrimitiveIteratorOfLong_nextLong(self));
        McjGcKeep _kb(b);
        action->j_accept(b);
    }
}
// OptionalDouble / DoubleStream / PrimitiveIterator$OfDouble
McjObj* rt_OptionalDouble_empty() {
    static std::once_flag once;
    static McjOptionalDoubleObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjOptionalDoubleObj(false, 0.0);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
McjObj* rt_OptionalDouble_of(double v) { return mcj_alloc<McjOptionalDoubleObj>(true, v); }
int32_t rt_OptionalDouble_isPresent(McjObj* self) {
    return static_cast<McjOptionalDoubleObj*>(mcj_check_null(self))->present ? 1 : 0;
}
int32_t rt_OptionalDouble_isEmpty(McjObj* self) {
    return static_cast<McjOptionalDoubleObj*>(mcj_check_null(self))->present ? 0 : 1;
}
double rt_OptionalDouble_getAsDouble(McjObj* self) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    if (!o->present) mcj_throw_nsee("No value present");
    return o->value;
}
double rt_OptionalDouble_orElse(McjObj* self, double other) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    return o->present ? o->value : other;
}
double rt_OptionalDouble_orElseGet(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    McjGcKeep _ks(sup);
    return rt_Number_doubleValue(mcj_check_null(mcj_check_null(sup)->j_get()));
}
double rt_OptionalDouble_orElseThrow(McjObj* self) { return rt_OptionalDouble_getAsDouble(self); }
double rt_OptionalDouble_orElseThrow_Sup(McjObj* self, McjObj* sup) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    if (o->present) return o->value;
    McjGcKeep _ks(sup);
    mcj_throw(mcj_check_null(mcj_check_null(sup)->j_get()));
}
void rt_OptionalDouble_ifPresent(McjObj* self, McjObj* action) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        McjObj* b = rt_Double_valueOf_D(o->value);
        McjGcKeep _kb(b);
        mcj_check_null(action)->j_accept(b);
    }
}
void rt_OptionalDouble_ifPresentOrElse(McjObj* self, McjObj* action, McjObj* empty_action) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    if (o->present) {
        McjGcKeep _ka(action);
        McjObj* b = rt_Double_valueOf_D(o->value);
        McjGcKeep _kb(b);
        mcj_check_null(action)->j_accept(b);
    } else {
        mcj_check_null(empty_action)->j_run();
    }
}
McjObj* rt_OptionalDouble_stream(McjObj* self) {
    auto* o = static_cast<McjOptionalDoubleObj*>(mcj_check_null(self));
    return o->present ? rt_DoubleStream_of_1(o->value) : rt_DoubleStream_empty();
}

namespace {
// OpenJDK-compatible compensated sum (returns +0.0 on empty or all-(-0.0),
// and preserves signed infinity when compensated tmp is NaN).
double double_stream_sum_impl(McjDoubleStreamObj* s, int64_t* out_count) {
    McjGcKeep _ks(s);
    double sum = 0.0, comp = 0.0, simple = 0.0;
    int64_t cnt = 0;
    double v = 0.0;
    while (s->pull(v)) {
        ++cnt;
        simple += v;
        double y = v - comp;
        double velvel = sum + y;
        comp = (velvel - sum) - y;
        sum = velvel;
    }
    if (out_count) *out_count = cnt;
    double tmp = sum - comp;
    return (std::isnan(tmp) && std::isinf(simple)) ? simple : tmp;
}
} // namespace

McjObj* rt_DoubleStream_empty() { return mcj_alloc<McjDoubleStreamObj>(); }
McjObj* rt_DoubleStream_of_1(double v) { return mcj_alloc<McjDoubleStreamObj>(std::vector<double>{v}); }
McjObj* rt_DoubleStream_of_arr(McjObj* arr_obj) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(arr_obj));
    McjGcKeep _ka(arr);
    return mcj_alloc<McjDoubleStreamObj>(arr->elems);
}
McjObj* rt_Arrays_stream_D(McjObj* arr_obj) { return rt_DoubleStream_of_arr(arr_obj); }
McjObj* rt_Arrays_stream_D_II(McjObj* arr_obj, int32_t start, int32_t end) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(arr_obj));
    int32_t len = static_cast<int32_t>(arr->elems.size());
    if (start < 0 || start > end || end > len) mcj_throw_aioobe(start < 0 ? start : end, len);
    McjGcKeep _ka(arr);
    std::vector<double> out(arr->elems.begin() + start, arr->elems.begin() + end);
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
McjObj* rt_DoubleStream_iterate_2(double seed, McjObj* fn) { return prim_stream_iterate_2<McjDoubleStreamObj>(seed, fn); }
McjObj* rt_DoubleStream_iterate_3(double seed, McjObj* has_next, McjObj* fn) { return prim_stream_iterate_3<McjDoubleStreamObj>(seed, has_next, fn); }
McjObj* rt_DoubleStream_generate(McjObj* sup) {
    mcj_check_null(sup);
    McjGcKeep _ks(sup);
    auto* ns = mcj_alloc<McjDoubleStreamObj>();
    ns->kind = McjDoubleStreamObj::Kind::GENERATE;
    ns->fn = sup;
    return ns;
}
McjObj* rt_DoubleStream_filter(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjDoubleStreamObj>(self, pred, McjDoubleStreamObj::Kind::FILTER); }
McjObj* rt_DoubleStream_map(McjObj* self, McjObj* fn) { return prim_stream_map<McjDoubleStreamObj>(self, fn); }
McjObj* rt_DoubleStream_peek(McjObj* self, McjObj* consumer) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(consumer);
    s->mark_consumed();
    McjGcKeep _ks(s), _kc(consumer);
    auto* ns = mcj_alloc<McjDoubleStreamObj>();
    ns->kind = McjDoubleStreamObj::Kind::PEEK;
    ns->parent = s;
    ns->fn = consumer;
    return ns;
}
McjObj* rt_DoubleStream_limit(McjObj* self, int64_t max_size) { return prim_stream_count_stage<McjDoubleStreamObj>(self, max_size, McjDoubleStreamObj::Kind::LIMIT, "maxSize < 0"); }
McjObj* rt_DoubleStream_skip(McjObj* self, int64_t n) { return prim_stream_count_stage<McjDoubleStreamObj>(self, n, McjDoubleStreamObj::Kind::SKIP, "n < 0"); }
McjObj* rt_DoubleStream_takeWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjDoubleStreamObj>(self, pred, McjDoubleStreamObj::Kind::TAKE_WHILE); }
McjObj* rt_DoubleStream_dropWhile(McjObj* self, McjObj* pred) { return prim_stream_filter_like<McjDoubleStreamObj>(self, pred, McjDoubleStreamObj::Kind::DROP_WHILE); }
McjObj* rt_DoubleStream_iterator(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    return mcj_alloc<McjDoubleIterObj>(s);
}
McjObj* rt_DoubleStream_boxed(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_double_parent = s;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (double v : s->data) ns->data.push_back_unchecked(rt_Double_valueOf_D(v));
    return ns;
}
McjObj* rt_DoubleStream_mapToObj(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s), _kf(fn);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_double_parent = s; ns->lazy_map = fn;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (double v : s->data) {
        McjObj* b = rt_Double_valueOf_D(v);
        McjGcKeep _kb(b);
        ns->data.push_back_unchecked(fn->j_apply(b));
    }
    return ns;
}
McjObj* rt_DoubleStream_mapToInt(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s), _kf(fn);
    std::vector<int32_t> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    double v = 0.0;
    while (s->pull(v)) {
        McjObj* b = rt_Double_valueOf_D(v);
        McjGcKeep _kb(b);
        out.push_back(rt_Number_intValue(mcj_check_null(fn->j_apply(b))));
    }
    return mcj_alloc<McjIntStreamObj>(std::move(out));
}
McjObj* rt_DoubleStream_mapToLong(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s), _kf(fn);
    std::vector<int64_t> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    double v = 0.0;
    while (s->pull(v)) {
        McjObj* b = rt_Double_valueOf_D(v);
        McjGcKeep _kb(b);
        out.push_back(rt_Number_longValue(mcj_check_null(fn->j_apply(b))));
    }
    return mcj_alloc<McjLongStreamObj>(std::move(out));
}
McjObj* rt_IntStream_asDoubleStream(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    std::vector<double> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    int32_t v = 0;
    while (s->pull(v)) out.push_back(static_cast<double>(v));
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
McjObj* rt_IntStream_mapToDouble(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s), _kf(fn);
    std::vector<double> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    int32_t v = 0;
    while (s->pull(v)) {
        McjObj* b = rt_Integer_valueOf_I(v);
        McjGcKeep _kb(b);
        out.push_back(rt_Number_doubleValue(mcj_check_null(fn->j_apply(b))));
    }
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
McjObj* rt_LongStream_asDoubleStream(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    std::vector<double> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    int64_t v = 0;
    while (s->pull(v)) out.push_back(static_cast<double>(v));
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
McjObj* rt_LongStream_mapToDouble(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s), _kf(fn);
    std::vector<double> out;
    if (s->is_eager_data()) out.reserve(s->data.size());
    int64_t v = 0;
    while (s->pull(v)) {
        McjObj* b = rt_Long_valueOf_J(v);
        McjGcKeep _kb(b);
        out.push_back(rt_Number_doubleValue(mcj_check_null(fn->j_apply(b))));
    }
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
void rt_DoubleStream_forEach(McjObj* self, McjObj* consumer) { prim_stream_for_each<McjDoubleStreamObj, double>(self, consumer); }
int64_t rt_DoubleStream_count(McjObj* self) { return prim_stream_count<McjDoubleStreamObj, double>(self); }
double rt_DoubleStream_sum(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    return double_stream_sum_impl(s, nullptr);
}
McjObj* rt_DoubleStream_average(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    int64_t cnt = 0;
    double total = double_stream_sum_impl(s, &cnt);
    return cnt > 0 ? rt_OptionalDouble_of(total / static_cast<double>(cnt)) : rt_OptionalDouble_empty();
}
McjObj* rt_DoubleStream_min(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    double best = 0.0;
    if (!s->pull(best)) return rt_OptionalDouble_empty();
    double v = 0.0;
    while (s->pull(v)) {
        if (std::isnan(best) || std::isnan(v)) best = std::numeric_limits<double>::quiet_NaN();
        else if (rt_Double_compare(v, best) < 0) best = v;
    }
    return rt_OptionalDouble_of(best);
}
McjObj* rt_DoubleStream_max(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    double best = 0.0;
    if (!s->pull(best)) return rt_OptionalDouble_empty();
    double v = 0.0;
    while (s->pull(v)) {
        if (std::isnan(best) || std::isnan(v)) best = std::numeric_limits<double>::quiet_NaN();
        else if (rt_Double_compare(v, best) > 0) best = v;
    }
    return rt_OptionalDouble_of(best);
}
McjObj* rt_DoubleStream_findFirst(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    double v = 0.0;
    return s->pull(v) ? rt_OptionalDouble_of(v) : rt_OptionalDouble_empty();
}
int32_t rt_DoubleStream_anyMatch(McjObj* self, McjObj* pred) { return prim_stream_any_match<McjDoubleStreamObj, double>(self, pred); }
int32_t rt_DoubleStream_allMatch(McjObj* self, McjObj* pred) { return prim_stream_all_match<McjDoubleStreamObj, double>(self, pred); }
int32_t rt_DoubleStream_noneMatch(McjObj* self, McjObj* pred) { return rt_DoubleStream_anyMatch(self, pred) ? 0 : 1; }
double rt_DoubleStream_reduce_2(McjObj* self, double identity, McjObj* op) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(op);
    s->mark_consumed();
    McjGcKeep _ks(s), _ko(op);
    double acc = identity;
    double v = 0.0;
    while (s->pull(v)) {
        McjObj* ba = rt_Double_valueOf_D(acc);
        McjGcKeep _kba(ba);
        McjObj* bv = rt_Double_valueOf_D(v);
        McjGcKeep _kbv(bv);
        acc = rt_Number_doubleValue(mcj_check_null(op->j_biApply(ba, bv)));
    }
    return acc;
}
McjObj* rt_DoubleStream_reduce_1(McjObj* self, McjObj* op) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(op);
    s->mark_consumed();
    McjGcKeep _ks(s), _ko(op);
    double acc = 0.0;
    if (!s->pull(acc)) return rt_OptionalDouble_empty();
    double v = 0.0;
    while (s->pull(v)) {
        McjObj* ba = rt_Double_valueOf_D(acc);
        McjGcKeep _kba(ba);
        McjObj* bv = rt_Double_valueOf_D(v);
        McjGcKeep _kbv(bv);
        acc = rt_Number_doubleValue(mcj_check_null(op->j_biApply(ba, bv)));
    }
    return rt_OptionalDouble_of(acc);
}
McjObj* rt_DoubleStream_collect(McjObj* self, McjObj* sup, McjObj* acc_fn, McjObj* comb) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    mcj_check_null(sup);
    mcj_check_null(acc_fn);
    mcj_check_null(comb);
    s->mark_consumed();
    McjGcKeep _ks(s), _ksup(sup), _kaf(acc_fn);
    McjObj* acc = sup->j_get();
    McjGcKeep _ka(acc);
    double v = 0.0;
    while (s->pull(v)) {
        McjObj* bv = rt_Double_valueOf_D(v);
        McjGcKeep _kbv(bv);
        acc_fn->j_biAccept(acc, bv);
    }
    return acc;
}
McjObj* rt_DoubleStream_toArray(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    if (s->is_eager_data()) {
        auto* arr = static_cast<McjDoubleArray*>(mcj_new_prim_array(7, static_cast<int32_t>(s->data.size())));
        arr->elems = s->data;
        return arr;
    }
    std::vector<double> out;
    double v = 0.0;
    while (s->pull(v)) out.push_back(v);
    auto* arr = static_cast<McjDoubleArray*>(mcj_new_prim_array(7, static_cast<int32_t>(out.size())));
    arr->elems = std::move(out);
    return arr;
}
double rt_PrimitiveIteratorOfDouble_nextDouble(McjObj* self) {
    mcj_check_null(self);
    if (auto* it = as_double_iter(self)) return it->next_prim();
    if (auto fn = find_user_method_rec(self->klass, "nextDouble", "()D")) {
        return fn(self, nullptr, 0).d;
    }
    return rt_Number_doubleValue(mcj_check_null(self->j_next()));
}
void rt_PrimitiveIteratorOfDouble_forEachRemaining(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    McjGcKeep _ks(self), _ka(action);
    while (self->j_hasNext()) {
        McjObj* b = rt_Double_valueOf_D(rt_PrimitiveIteratorOfDouble_nextDouble(self));
        McjGcKeep _kb(b);
        action->j_accept(b);
    }
}
McjObj* rt_LongStream_range(int64_t start, int64_t end) {
    std::vector<int64_t> d;
    if (end > start) {
        uint64_t cnt = static_cast<uint64_t>(end) - static_cast<uint64_t>(start);
        d.reserve(static_cast<size_t>(cnt));
        for (int64_t i = start; i < end; ++i) d.push_back(i);
    }
    return mcj_alloc<McjLongStreamObj>(std::move(d));
}
McjObj* rt_LongStream_rangeClosed(int64_t start, int64_t end) {
    std::vector<int64_t> d;
    if (end >= start) {
        uint64_t cnt = static_cast<uint64_t>(end) - static_cast<uint64_t>(start) + 1;
        d.reserve(static_cast<size_t>(cnt));
        for (int64_t i = start;; ++i) {
            d.push_back(i);
            if (i == end) break;
        }
    }
    return mcj_alloc<McjLongStreamObj>(std::move(d));
}
int64_t rt_LongStream_sum(McjObj* self) { return prim_stream_sum<McjLongStreamObj, int64_t, uint64_t>(self); }
int64_t rt_LongStream_count(McjObj* self) { return prim_stream_count<McjLongStreamObj, int64_t>(self); }
McjObj* rt_LongStream_toArray(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    if (s->is_eager_data()) {
        auto* arr = static_cast<McjLongArray*>(mcj_new_prim_array(11, static_cast<int32_t>(s->data.size())));
        arr->elems = s->data;
        return arr;
    }
    std::vector<int64_t> out;
    int64_t v = 0;
    while (s->pull(v)) out.push_back(v);
    auto* arr = static_cast<McjLongArray*>(mcj_new_prim_array(11, static_cast<int32_t>(out.size())));
    arr->elems = std::move(out);
    return arr;
}
McjObj* rt_LongStream_boxed(McjObj* self) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_long_parent = s;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (int64_t v : s->data) ns->data.push_back_unchecked(rt_Long_valueOf_J(v));
    return ns;
}
McjObj* rt_LongStream_mapToObj(McjObj* self, McjObj* fn) {
    auto* s = static_cast<McjLongStreamObj*>(mcj_check_null(self));
    mcj_check_null(fn);
    s->mark_consumed();
    McjGcKeep _ks(s); McjGcKeep _kf(fn);
    auto* ns = mcj_alloc<McjStreamObj>();
    if (!s->is_eager_data()) {
        ns->lazy = true; ns->lazy_long_parent = s; ns->lazy_map = fn;
        return ns;
    }
    McjGcKeep _kns(ns);
    ns->data.reserve_exact(s->data.size());
    for (int64_t v : s->data) {
        McjObj* b = rt_Long_valueOf_J(v);
        McjGcKeep _kb(b);
        ns->data.push_back_unchecked(fn->j_apply(b));
    }
    return ns;
}

// ===========================================================================
// SDK-tool Phase B (d8/r8): Composed functional interfaces, Stream/Collectors,
// Spliterator/Spliterators/StreamSupport, ServiceLoader, CHM KeySetView,
// ConcurrentLinkedDeque, ConcurrentSkipListMap/Set, Logger.info/warning
// ===========================================================================
namespace {

struct McjComposedFnObj : McjObj {
    enum class Kind {
        FN_IDENTITY,
        FN_AND_THEN,
        FN_COMPOSE,
        PRED_AND,
        PRED_OR,
        PRED_NEGATE,
        CONS_AND_THEN,
        BICONS_AND_THEN,
    };
    Kind kind;
    McjObj* a = nullptr;
    McjObj* b = nullptr;
    McjComposedFnObj(const McjClassInfo* k, Kind kd, McjObj* x = nullptr, McjObj* y = nullptr)
        : McjObj(k), kind(kd), a(x), b(y) {}
    McjObj* j_apply(McjObj* x) override {
        switch (kind) {
            case Kind::FN_IDENTITY: return x;
            case Kind::FN_AND_THEN: return b->j_apply(a->j_apply(x));
            case Kind::FN_COMPOSE:  return a->j_apply(b->j_apply(x));
            default: mcj_throw_uoe("Not a Function");
        }
    }
    bool j_test(McjObj* x) override {
        switch (kind) {
            case Kind::PRED_AND:    return a->j_test(x) && b->j_test(x);
            case Kind::PRED_OR:     return a->j_test(x) || b->j_test(x);
            case Kind::PRED_NEGATE: return !a->j_test(x);
            default: mcj_throw_uoe("Not a Predicate");
        }
    }
    void j_accept(McjObj* x) override {
        if (kind == Kind::CONS_AND_THEN) { a->j_accept(x); b->j_accept(x); return; }
        mcj_throw_uoe("Not a Consumer");
    }
    void j_biAccept(McjObj* x, McjObj* y) override {
        if (kind == Kind::BICONS_AND_THEN) { a->j_biAccept(x, y); b->j_biAccept(x, y); return; }
        mcj_throw_uoe("Not a BiConsumer");
    }
    void mcj_trace(McjGcVisitor& v) override { if (a) v.visit(a); if (b) v.visit(b); }
};
} // namespace
#if MCJ_GC_MODE != 0
static_assert(std::is_trivially_destructible_v<McjComposedFnObj::Kind>,
              "McjComposedFnObj payload must be trivially destructible");
template <> struct McjGcTrivialPayload<McjComposedFnObj> : std::true_type {};
#endif
namespace {

struct McjSpliteratorObj : McjObj {
    std::vector<McjObj*> items;
    size_t cursor = 0;
    McjObj* iter = nullptr; // optional lazy iterator
    int64_t est_size = 0;
    int32_t chars = 0;
    McjSpliteratorObj(const McjClassInfo* k = &MCJ_CLS_java_util_Spliterator) : McjObj(k) {}
    bool advance_one(McjObj*& out) {
        if (iter) {
            if (!iter->j_hasNext()) return false;
            out = iter->j_next();
            if (est_size > 0 && est_size != INT64_MAX) --est_size;
            return true;
        }
        if (cursor >= items.size()) return false;
        out = items[cursor++];
        if (est_size > 0 && est_size != INT64_MAX) --est_size;
        return true;
    }
    void mcj_trace(McjGcVisitor& v) override {
        for (McjObj* e : items) {
            if (e) v.visit(e);
        }
        if (iter) v.visit(iter);
    }
};
const void* const kVptrSpliterator = mcj_init_vptr<McjSpliteratorObj>();
inline McjSpliteratorObj* as_spliterator(McjObj* o) noexcept {
    return (o && obj_vptr(o) == kVptrSpliterator) ? static_cast<McjSpliteratorObj*>(o) : nullptr;
}

struct McjSlotConsumerObj : McjObj {
    McjObj* value = nullptr;
    McjSlotConsumerObj() : McjObj(&MCJ_CLS_java_util_function_Consumer) {}
    void j_accept(McjObj* x) override { value = x; }
    void mcj_trace(McjGcVisitor& v) override { if (value) v.visit(value); }
};

static McjTrampolineFn find_method_trampoline(McjObj* obj, const char* name, const char* desc) {
    return (obj && obj->klass) ? find_user_method_rec_uncached(obj->klass, name, desc, 0) : nullptr;
}

struct McjSpliteratorIteratorObj : McjObj {
    McjObj* spl = nullptr;
    McjSlotConsumerObj* holder = nullptr;
    McjTrampolineFn try_adv = nullptr;
    bool has_buffered = false;
    bool exhausted = false;
    explicit McjSpliteratorIteratorObj(McjObj* s, const McjClassInfo* cls = &MCJ_CLS_java_util_Iterator)
        : McjObj(cls), spl(s) {
        if (!as_spliterator(s)) {
            holder = mcj_alloc<McjSlotConsumerObj>();
            try_adv = find_method_trampoline(s, "tryAdvance", "(Ljava/util/function/Consumer;)Z");
        }
    }
    void fill() {
        if (has_buffered || exhausted) return;
        if (auto* ms = as_spliterator(spl)) {
            McjObj* v = nullptr;
            if (ms->advance_one(v)) {
                if (!holder) holder = mcj_alloc<McjSlotConsumerObj>();
                holder->value = v;
                has_buffered = true;
            } else {
                exhausted = true;
            }
            return;
        }
        if (try_adv) {
            McjSlot arg{};
            arg.r = holder;
            if (try_adv(spl, &arg, 1).i != 0) {
                has_buffered = true;
                return;
            }
        }
        exhausted = true;
    }
    bool j_hasNext() override { fill(); return has_buffered; }
    McjObj* j_next() override {
        fill();
        if (!has_buffered) mcj_throw_nsee();
        has_buffered = false;
        McjObj* v = holder->value;
        holder->value = nullptr;
        return v;
    }
    void mcj_trace(McjGcVisitor& v) override { if (spl) v.visit(spl); if (holder) v.visit(holder); }
};

} // namespace

namespace mcj_rt_internal {
McjObj* make_stream_from_list(McjObj* list) {
    if (!list) return mcj_alloc<McjStreamObj>();
    if (list->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        McjObj* elem = static_cast<McjSingletonListObj*>(list)->elem;
        McjGcKeep _ke(elem);
        auto* ns = mcj_alloc<McjStreamObj>();
        ns->data.push_back(elem);
        return ns;
    }
    auto* l = static_cast<McjListBase*>(list);
    McjGcKeep _kl(l);
    ListLockGuard lg(l);
    int32_t n = list_len(l);
    int32_t off = list_off(l);
    McjListBase* r = list_root(l);
    McjGcKeep _kr(r);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.assign_list(r->items, static_cast<size_t>(off), static_cast<size_t>(n));
    return ns;
}
} // namespace mcj_rt_internal

// Functional interface dispatch + combinators
McjObj* rt_Function_apply(McjObj* self, McjObj* x) { return mcj_check_null(self)->j_apply(x); }
McjObj* rt_Function_identity() {
    static McjComposedFnObj id(&MCJ_CLS_java_util_function_UnaryOperator, McjComposedFnObj::Kind::FN_IDENTITY);
    return &id;
}
McjObj* rt_Function_andThen(McjObj* self, McjObj* after) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Function, McjComposedFnObj::Kind::FN_AND_THEN,
                                       mcj_check_null(self), mcj_check_null(after));
}
McjObj* rt_Function_compose(McjObj* self, McjObj* before) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Function, McjComposedFnObj::Kind::FN_COMPOSE,
                                       mcj_check_null(self), mcj_check_null(before));
}
int32_t rt_Predicate_test(McjObj* self, McjObj* x) { return mcj_check_null(self)->j_test(x) ? 1 : 0; }
McjObj* rt_Predicate_and(McjObj* self, McjObj* other) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Predicate, McjComposedFnObj::Kind::PRED_AND,
                                       mcj_check_null(self), mcj_check_null(other));
}
McjObj* rt_Predicate_or(McjObj* self, McjObj* other) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Predicate, McjComposedFnObj::Kind::PRED_OR,
                                       mcj_check_null(self), mcj_check_null(other));
}
McjObj* rt_Predicate_negate(McjObj* self) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Predicate, McjComposedFnObj::Kind::PRED_NEGATE,
                                       mcj_check_null(self));
}
McjObj* rt_Predicate_not(McjObj* target) { return rt_Predicate_negate(target); }
void rt_Consumer_accept(McjObj* self, McjObj* x) { mcj_check_null(self)->j_accept(x); }
McjObj* rt_Consumer_andThen(McjObj* self, McjObj* after) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_Consumer, McjComposedFnObj::Kind::CONS_AND_THEN,
                                       mcj_check_null(self), mcj_check_null(after));
}
void rt_BiConsumer_accept(McjObj* self, McjObj* x, McjObj* y) { mcj_check_null(self)->j_biAccept(x, y); }
McjObj* rt_BiConsumer_andThen(McjObj* self, McjObj* after) {
    return mcj_alloc<McjComposedFnObj>(&MCJ_CLS_java_util_function_BiConsumer, McjComposedFnObj::Kind::BICONS_AND_THEN,
                                       mcj_check_null(self), mcj_check_null(after));
}
McjObj* rt_Supplier_get(McjObj* self) { return mcj_check_null(self)->j_get(); }
McjObj* rt_BiFunction_apply(McjObj* self, McjObj* a, McjObj* b) { return mcj_check_null(self)->j_biApply(a, b); }

// Stream / Collectors / List.toArray(IntFunction) / IntStream.spliterator
int32_t rt_Stream_isParallel(McjObj* self) { mcj_check_null(self); return 0; }
McjObj* rt_Stream_onClose(McjObj* self, McjObj* handler) {
    mcj_check_null(self);
    mcj_check_null(handler);
    McjGcKeep _mcj_ks(self); McjGcKeep _kh(handler);
    if (auto* s = as_stream(self)) { s->close_handlers.push_back(handler); return s; }
    if (auto* is = as_int_stream(self)) { is->close_handlers.push_back(handler); return is; }
    if (auto* ls = as_long_stream(self)) { ls->close_handlers.push_back(handler); return ls; }
    if (auto* ds = as_double_stream(self)) { ds->close_handlers.push_back(handler); return ds; }
    return self;
}
void rt_Stream_close(McjObj* self) { mcj_check_null(self)->j_close(); }
McjObj* rt_Stream_iterator(McjObj* self) {
    mcj_check_null(self); McjGcKeep _mcj_ks(self);
    if (auto* s = as_stream(self)) return s->j_iterator();
    if (as_int_stream(self)) return rt_IntStream_iterator(self);
    if (as_long_stream(self)) return rt_LongStream_iterator(self);
    if (as_double_stream(self)) return rt_DoubleStream_iterator(self);
    return self->j_iterator();
}
McjObj* rt_Stream_spliterator(McjObj* self) {
    mcj_check_null(self); McjGcKeep _ks(self);
    if (auto* s = as_stream(self)) {
        s->materialize_lazy();
        auto* spl = mcj_alloc<McjSpliteratorObj>();
        { McjGcDeferGuard _gd; spl->items.assign(s->data.begin(), s->data.end()); }
        spl->est_size = static_cast<int64_t>(s->data.size());
        spl->chars = 0x00000010 | 0x00000040 | 0x00004000;
        return spl;
    }
    if (as_int_stream(self)) return rt_IntStream_spliterator(self);
    if (as_double_stream(self)) return rt_DoubleStream_spliterator(self);
    return rt_Spliterators_spliteratorUnknownSize(rt_Stream_iterator(self), 0);
}
McjObj* rt_Stream_self(McjObj* self) { return mcj_check_null(self); }
McjObj* rt_Stream_sorted_Cmp(McjObj* self, McjObj* cmp) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(cmp); McjGcKeep _kcmp(cmp);
    s->materialize_lazy();
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    ns->data.clone_from(s->data);
    ns->close_handlers.clone_from(s->close_handlers);
    if (ns->data.size() > 1u) {
        std::stable_sort(ns->data.begin(), ns->data.end(), [cmp](McjObj* a, McjObj* b) { return cmp->j_compare(a, b) < 0; });
    }
    return ns;
}
McjObj* rt_Stream_peek(McjObj* self, McjObj* action) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(action); McjGcKeep _ka(action);
    s->materialize_lazy();
    for (McjObj* e : s->data) action->j_accept(e);
    return s;
}
McjObj* rt_Stream_reduce_2(McjObj* self, McjObj* identity, McjObj* accumulator) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(accumulator); McjGcKeep _kacc(accumulator);
    McjGcKeep _kid(identity);
    s->materialize_lazy();
    McjObj* acc = identity;
    for (McjObj* e : s->data) {
        McjGcKeep _ka(acc);
        acc = accumulator->j_biApply(acc, e);
    }
    return acc;
}
McjObj* rt_Stream_toArray_Fn(McjObj* self, McjObj* gen) {
    auto* s = static_cast<McjStreamObj*>(mcj_check_null(self)); McjGcKeep _mcj_ks(s);
    mcj_check_null(gen); McjGcKeep _kg(gen);
    s->materialize_lazy();
    int32_t n = static_cast<int32_t>(s->data.size());
    auto* out = static_cast<McjObjArray*>(mcj_check_null(gen->j_apply(rt_Integer_valueOf_I(n))));
    for (int32_t i = 0; i < n; ++i) mcj_aastore(out, i, s->data[static_cast<size_t>(i)]);
    return out;
}
McjObj* rt_List_toArray_Fn(McjObj* self, McjObj* gen) {
    McjGcKeep _mcj_kself(self);
    mcj_check_null(self);
    mcj_check_null(gen);
    auto* snap = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjGcKeep _ksnap(snap);
    McjObj* it = self->j_iterator();
    McjGcKeep _kit(it);
    while (it->j_hasNext()) snap->items.push_back(it->j_next());
    int32_t n = static_cast<int32_t>(snap->items.size());
    auto* out = static_cast<McjObjArray*>(mcj_check_null(gen->j_apply(rt_Integer_valueOf_I(n))));
    for (int32_t i = 0; i < n; ++i) mcj_aastore(out, i, snap->items[static_cast<size_t>(i)]);
    return out;
}
McjObj* rt_IntStream_spliterator(McjObj* self) {
    auto* s = static_cast<McjIntStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _mcj_ks(s);
    auto* spl = mcj_alloc<McjSpliteratorObj>(&MCJ_CLS_java_util_Spliterator_OfInt);
    McjGcKeep _kspl(spl);
    if (s->is_eager_data()) {
        { McjGcDeferGuard _gd; spl->items.reserve(s->data.size()); }
        for (int32_t v : s->data) { McjObj* b = rt_Integer_valueOf_I(v); McjGcDeferGuard _gd; spl->items.push_back(b); }
    } else {
        int32_t v = 0;
        while (s->pull(v)) { McjObj* b = rt_Integer_valueOf_I(v); McjGcDeferGuard _gd; spl->items.push_back(b); }
    }
    spl->est_size = static_cast<int64_t>(spl->items.size());
    spl->chars = 0x00000010 | 0x00000040 | 0x00004000 | 0x00000100 | 0x00000400; // ORDERED|SIZED|SUBSIZED|NONNULL|IMMUTABLE
    return spl;
}
McjObj* rt_DoubleStream_spliterator(McjObj* self) {
    auto* s = static_cast<McjDoubleStreamObj*>(mcj_check_null(self));
    s->mark_consumed();
    McjGcKeep _ks(s);
    auto* spl = mcj_alloc<McjSpliteratorObj>(&MCJ_CLS_java_util_Spliterator_OfDouble);
    McjGcKeep _kspl(spl);
    if (s->is_eager_data()) {
        { McjGcDeferGuard _gd; spl->items.reserve(s->data.size()); }
        for (double v : s->data) { McjObj* b = rt_Double_valueOf_D(v); McjGcDeferGuard _gd; spl->items.push_back(b); }
    } else {
        double v = 0.0;
        while (s->pull(v)) { McjObj* b = rt_Double_valueOf_D(v); McjGcDeferGuard _gd; spl->items.push_back(b); }
    }
    spl->est_size = static_cast<int64_t>(spl->items.size());
    spl->chars = 0x00000010 | 0x00000040 | 0x00004000 | 0x00000100 | 0x00000400;
    return spl;
}
McjObj* rt_Collectors_counting() { return mcj_alloc<McjCollectorObj>(4); }
McjObj* rt_Collectors_toCollection(McjObj* sup) {
    auto* c = mcj_alloc<McjCollectorObj>(5);
    c->supplier = mcj_check_null(sup);
    return c;
}
McjObj* rt_Collectors_toMap_2(McjObj* key_fn, McjObj* val_fn) {
    mcj_check_null(key_fn); mcj_check_null(val_fn);
    McjGcKeep _kk(key_fn); McjGcKeep _kv(val_fn);
    auto* c = mcj_alloc<McjCollectorObj>(6);
    c->supplier = key_fn;
    c->accumulator = val_fn;
    return c;
}
McjObj* rt_Collectors_toMap_3(McjObj* key_fn, McjObj* val_fn, McjObj* merge_fn) {
    mcj_check_null(key_fn); mcj_check_null(val_fn); mcj_check_null(merge_fn);
    McjGcKeep _kk(key_fn); McjGcKeep _kv(val_fn); McjGcKeep _km(merge_fn);
    auto* c = mcj_alloc<McjCollectorObj>(6);
    c->supplier = key_fn;
    c->accumulator = val_fn;
    c->combiner = merge_fn;
    return c;
}
McjObj* rt_Collectors_toMap_4(McjObj* key_fn, McjObj* val_fn, McjObj* merge_fn, McjObj* map_factory) {
    mcj_check_null(key_fn); mcj_check_null(val_fn); mcj_check_null(merge_fn); mcj_check_null(map_factory);
    McjGcKeep _kk(key_fn); McjGcKeep _kv(val_fn); McjGcKeep _km(merge_fn); McjGcKeep _kf(map_factory);
    auto* c = mcj_alloc<McjCollectorObj>(6);
    c->supplier = key_fn;
    c->accumulator = val_fn;
    c->combiner = merge_fn;
    c->finisher = map_factory;
    return c;
}
McjObj* rt_Collectors_groupingBy_2(McjObj* classifier, McjObj* downstream) {
    mcj_check_null(classifier); mcj_check_null(downstream);
    McjGcKeep _kc(classifier); McjGcKeep _kd(downstream);
    auto* c = mcj_alloc<McjCollectorObj>(7);
    c->supplier = classifier;
    c->combiner = downstream;
    return c;
}
McjObj* rt_Collectors_groupingBy_3(McjObj* classifier, McjObj* map_factory, McjObj* downstream) {
    mcj_check_null(classifier); mcj_check_null(map_factory); mcj_check_null(downstream);
    McjGcKeep _kc(classifier); McjGcKeep _km(map_factory); McjGcKeep _kd(downstream);
    auto* c = mcj_alloc<McjCollectorObj>(7);
    c->supplier = classifier;
    c->accumulator = map_factory;
    c->combiner = downstream;
    return c;
}
McjObj* rt_Collectors_groupingBy_1(McjObj* classifier) {
    McjGcKeep _kc(classifier);
    return rt_Collectors_groupingBy_2(classifier, rt_Collectors_toList());
}
McjObj* rt_Collectors_collectingAndThen(McjObj* downstream, McjObj* finisher) {
    mcj_check_null(downstream); mcj_check_null(finisher);
    McjGcKeep _kd(downstream); McjGcKeep _kf(finisher);
    auto* c = mcj_alloc<McjCollectorObj>(8);
    c->combiner = downstream;
    c->finisher = finisher;
    return c;
}
McjObj* rt_Collectors_mapping(McjObj* mapper, McjObj* downstream) {
    mcj_check_null(mapper); mcj_check_null(downstream);
    McjGcKeep _km(mapper); McjGcKeep _kd(downstream);
    auto* c = mcj_alloc<McjCollectorObj>(9);
    c->supplier = mapper;
    c->combiner = downstream;
    return c;
}
McjObj* rt_Collectors_partitioningBy_2(McjObj* predicate, McjObj* downstream) {
    mcj_check_null(predicate); mcj_check_null(downstream);
    McjGcKeep _kp(predicate); McjGcKeep _kd(downstream);
    auto* c = mcj_alloc<McjCollectorObj>(10);
    c->supplier = predicate;
    c->combiner = downstream;
    return c;
}
McjObj* rt_Collectors_partitioningBy_1(McjObj* predicate) {
    McjGcKeep _kp(predicate);
    return rt_Collectors_partitioningBy_2(predicate, rt_Collectors_toList());
}

// Spliterator / Spliterators / StreamSupport / ServiceLoader
int32_t rt_Spliterator_characteristics(McjObj* self) {
    mcj_check_null(self);
    if (auto* ms = as_spliterator(self)) return ms->chars;
    if (auto fn = find_method_trampoline(self, "characteristics", "()I")) return fn(self, nullptr, 0).i;
    return 0;
}
int32_t rt_Spliterator_hasCharacteristics(McjObj* self, int32_t chars) {
    return (rt_Spliterator_characteristics(self) & chars) == chars ? 1 : 0;
}
int64_t rt_Spliterator_estimateSize(McjObj* self) {
    mcj_check_null(self);
    if (auto* ms = as_spliterator(self)) return ms->est_size;
    if (auto fn = find_method_trampoline(self, "estimateSize", "()J")) return fn(self, nullptr, 0).j;
    return INT64_MAX;
}
int32_t rt_Spliterator_tryAdvance(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    if (auto* ms = as_spliterator(self)) {
        McjObj* v = nullptr;
        if (!ms->advance_one(v)) return 0;
        action->j_accept(v);
        return 1;
    }
    if (auto fn = find_method_trampoline(self, "tryAdvance", "(Ljava/util/function/Consumer;)Z")) {
        McjSlot arg{};
        arg.r = action;
        return fn(self, &arg, 1).i != 0 ? 1 : 0;
    }
    return 0;
}
void rt_Spliterator_forEachRemaining(McjObj* self, McjObj* action) {
    while (rt_Spliterator_tryAdvance(self, action) != 0) {}
}
McjObj* rt_Spliterator_trySplit(McjObj* self) {
    mcj_check_null(self);
    return nullptr;
}
McjObj* rt_Spliterators_iterator(McjObj* spl) {
    mcj_check_null(spl);
    return mcj_alloc<McjSpliteratorIteratorObj>(spl);
}
McjObj* rt_Spliterators_iterator_D(McjObj* spl) {
    mcj_check_null(spl);
    McjGcKeep _ks(spl);
    return mcj_alloc<McjSpliteratorIteratorObj>(spl, &MCJ_CLS_java_util_PrimitiveIterator_OfDouble);
}
int32_t rt_SpliteratorOfDouble_tryAdvance(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    if (as_spliterator(self)) return rt_Spliterator_tryAdvance(self, action);
    if (auto fn = find_method_trampoline(self, "tryAdvance", "(Ljava/util/function/DoubleConsumer;)Z")) {
        McjSlot arg{};
        arg.r = action;
        return fn(self, &arg, 1).i != 0 ? 1 : 0;
    }
    return rt_Spliterator_tryAdvance(self, action);
}
void rt_SpliteratorOfDouble_forEachRemaining(McjObj* self, McjObj* action) {
    mcj_check_null(self);
    mcj_check_null(action);
    McjGcKeep _ks(self), _ka(action);
    while (rt_SpliteratorOfDouble_tryAdvance(self, action) != 0) {}
}
McjObj* rt_Spliterators_spliterator_D_III(McjObj* arr_obj, int32_t origin, int32_t fence, int32_t chars) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(arr_obj));
    int32_t len = static_cast<int32_t>(arr->elems.size());
    if (origin < 0 || origin > fence || fence > len) mcj_throw_aioobe(origin < 0 ? origin : fence, len);
    McjGcKeep _ka(arr);
    auto* spl = mcj_alloc<McjSpliteratorObj>(&MCJ_CLS_java_util_Spliterator_OfDouble);
    McjGcKeep _kspl(spl);
    { McjGcDeferGuard _gd; spl->items.reserve(static_cast<size_t>(fence - origin)); }
    for (int32_t i = origin; i < fence; ++i) {
        McjObj* b = rt_Double_valueOf_D(arr->elems[static_cast<size_t>(i)]);
        McjGcDeferGuard _gd;
        spl->items.push_back(b);
    }
    spl->est_size = static_cast<int64_t>(fence - origin);
    spl->chars = chars | 0x00000040 | 0x00004000; // SIZED | SUBSIZED
    return spl;
}
McjObj* rt_Spliterators_spliterator_D_I(McjObj* arr_obj, int32_t chars) {
    auto* arr = static_cast<McjDoubleArray*>(mcj_check_null(arr_obj));
    return rt_Spliterators_spliterator_D_III(arr_obj, 0, static_cast<int32_t>(arr->elems.size()), chars);
}
McjObj* rt_Spliterators_spliterator_ColI(McjObj* col, int32_t chars) {
    mcj_check_null(col);
    auto* spl = mcj_alloc<McjSpliteratorObj>();
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) { McjObj* e = it->j_next(); McjGcDeferGuard _gd; spl->items.push_back(e); }
    spl->est_size = static_cast<int64_t>(spl->items.size());
    spl->chars = chars | 0x00000040 | 0x00004000; // SIZED | SUBSIZED
    return spl;
}
McjObj* rt_Spliterators_spliterator_ItJI(McjObj* it, int64_t size, int32_t chars) {
    mcj_check_null(it);
    auto* spl = mcj_alloc<McjSpliteratorObj>();
    spl->iter = it;
    spl->est_size = size;
    spl->chars = chars | 0x00000040 | 0x00004000;
    return spl;
}
McjObj* rt_Spliterators_spliterator_ArrI(McjObj* arr_obj, int32_t chars) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(arr_obj));
    McjGcKeep _ka(arr);
    auto* spl = mcj_alloc<McjSpliteratorObj>();
    { McjGcDeferGuard _gd; spl->items = arr->elems; }
    spl->est_size = static_cast<int64_t>(arr->elems.size());
    spl->chars = chars | 0x00000040 | 0x00004000;
    return spl;
}
McjObj* rt_Spliterators_spliterator_ArrIII(McjObj* arr_obj, int32_t origin, int32_t fence, int32_t chars) {
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(arr_obj));
    int32_t len = static_cast<int32_t>(arr->elems.size());
    if (origin < 0 || origin > fence || fence > len) mcj_throw_aioobe(origin < 0 ? origin : fence, len);
    McjGcKeep _ka(arr);
    auto* spl = mcj_alloc<McjSpliteratorObj>();
    {
        McjGcDeferGuard _gd;
        spl->items.assign(arr->elems.begin() + origin, arr->elems.begin() + fence);
    }
    spl->est_size = static_cast<int64_t>(fence - origin);
    spl->chars = chars | 0x00000040 | 0x00004000;
    return spl;
}
McjObj* rt_Spliterators_spliteratorUnknownSize(McjObj* it, int32_t chars) {
    mcj_check_null(it);
    auto* spl = mcj_alloc<McjSpliteratorObj>();
    spl->iter = it;
    spl->est_size = INT64_MAX;
    spl->chars = chars & ~(0x00000040 | 0x00004000);
    return spl;
}
McjObj* rt_StreamSupport_stream(McjObj* spl, int32_t /*parallel*/) {
    mcj_check_null(spl); McjGcKeep _kspl(spl);
    auto* ns = mcj_alloc<McjStreamObj>();
    McjGcKeep _kns(ns);
    if (auto* ms = as_spliterator(spl)) {
        McjObj* v = nullptr;
        while (ms->advance_one(v)) ns->data.push_back(v);
    } else {
        McjObj* it = rt_Spliterators_iterator(spl);
        McjGcKeep _kit(it);
        while (it->j_hasNext()) ns->data.push_back(it->j_next());
    }
    return ns;
}
McjObj* rt_StreamSupport_doubleStream(McjObj* spl, int32_t /*parallel*/) {
    mcj_check_null(spl);
    McjGcKeep _kspl(spl);
    std::vector<double> out;
    if (auto* ms = as_spliterator(spl)) {
        McjObj* v = nullptr;
        while (ms->advance_one(v)) out.push_back(rt_Number_doubleValue(mcj_check_null(v)));
    } else {
        McjObj* it = rt_Spliterators_iterator_D(spl);
        McjGcKeep _kit(it);
        while (it->j_hasNext()) out.push_back(rt_Number_doubleValue(mcj_check_null(it->j_next())));
    }
    return mcj_alloc<McjDoubleStreamObj>(std::move(out));
}
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
McjObj* rt_ServiceLoader_load_1(McjObj* service) {
    return rt_ServiceLoader_load_2(service, nullptr);
}
McjObj* rt_ServiceLoader_load_2(McjObj* service, McjObj* cl) {
#else
McjObj* rt_ServiceLoader_load_1(McjObj* service) {
#endif
    auto* list = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ServiceLoader);
    if (!service) return list;
    McjObj* sname_obj = rt_Class_getName(service);
    if (!sname_obj) return list;
    std::string res_path = "META-INF/services/" + static_cast<McjString*>(sname_obj)->to_utf8();
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
    McjGcKeep keep_list(list), keep_loader(cl), keep_service(service);
    std::unordered_set<std::string> seen;
    std::string text;
    if (!mcj_plugin_services(cl, res_path, text)) {
        auto* is = rt_ClassLoader_getSystemResourceAsStream(mcj_str_from_utf8(res_path));
        if (!is) return list;
        auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
        rt_InputStream_close(is);
        if (!bytes || bytes->elems.empty()) return list;
        text.assign(reinterpret_cast<const char*>(bytes->elems.data()), bytes->elems.size());
    }
#else
    McjObj* is = rt_ClassLoader_getSystemResourceAsStream(mcj_str_from_utf8(res_path));
    if (!is) return list;
    auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is));
    rt_InputStream_close(is);
    if (!bytes) return list;
    std::string text(reinterpret_cast<const char*>(bytes->elems.data()), bytes->elems.size());
#endif
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        size_t a = 0, b = line.size();
        while (a < b && std::isspace(static_cast<unsigned char>(line[a]))) ++a;
        while (b > a && std::isspace(static_cast<unsigned char>(line[b - 1]))) --b;
        if (a >= b) continue;
        std::string impl = line.substr(a, b - a);
        try {
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
            if (!seen.insert(impl).second) continue;
            McjObj* cls = rt_Class_forName_ZCL(mcj_str_from_utf8(impl), 0, cl);
            if (!rt_Class_isAssignableFrom(service, cls)) continue;
#else
            McjObj* cls = rt_Class_forName(mcj_str_from_utf8(impl));
#endif
            McjObj* ctor = rt_Class_getDeclaredConstructor(cls, nullptr);
            McjObj* inst = rt_Constructor_newInstance(ctor, nullptr);
            if (inst) { McjGcKeep _kl(list); list->items.push_back(inst); }
        } catch (McjObj*) {
            // Skip providers unavailable or not retained in closed-world AOT.
        }
    }
    return list;
}
#if !defined(MCJ_PLUGIN_HOST) && !defined(MCJ_BAKED_PLUGINS)
McjObj* rt_ServiceLoader_load_2(McjObj* service, McjObj* /*cl*/) {
    return rt_ServiceLoader_load_1(service);
}
#endif

// ConcurrentHashMap.KeySetView & ConcurrentSkipListMap/Set & ConcurrentLinkedDeque
McjObj* rt_CHM_keySetView(McjObj* self) {
    auto* m = static_cast<McjMapBase*>(mcj_check_null(self));
    return mcj_alloc<McjMapKeySetObj>(m, &MCJ_CLS_java_util_concurrent_ConcurrentHashMap_KeySetView);
}
McjObj* rt_CHM_newKeySet() {
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_concurrent_ConcurrentHashMap_KeySetView);
    s->backing = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_concurrent_ConcurrentHashMap);
    return s;
}
McjObj* rt_CHM_newKeySet_I(int32_t initial_cap) {
    if (initial_cap < 0) mcj_throw_iae("Illegal initial capacity");
    return rt_CHM_newKeySet();
}
McjObj* mcj_new_ConcurrentLinkedDeque() {
    auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_concurrent_ConcurrentLinkedDeque);
    l->synchronized_ops = true;
    return l;
}
McjObj* mcj_new_ConcurrentSkipListMap() {
    return mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap);
}
McjObj* mcj_new_ConcurrentSkipListSet() {
    auto* s = mcj_alloc<McjSetBase>(&MCJ_CLS_java_util_concurrent_ConcurrentSkipListSet);
    s->backing = mcj_alloc<McjMapBase>(&MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap);
    return s;
}

// Logger single-arg convenience methods (no-op)
void rt_Logger_log_S(McjObj* self, McjObj* /*msg*/) { mcj_check_null(self); }

// Java 8 default methods on Iterable / Iterator / Collection / List
McjObj* rt_Iterable_spliterator(McjObj* self) {
    mcj_check_null(self);
    if (self->klass && self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(self->klass, "spliterator", "()Ljava/util/Spliterator;")) {
            return fn(self, nullptr, 0).r;
        }
    }
    return rt_Spliterators_spliteratorUnknownSize(self->j_iterator(), 0);
}
void rt_Iterator_forEachRemaining(McjObj* self, McjObj* consumer) {
    mcj_check_null(self);
    mcj_check_null(consumer);
    if (self->klass && self->klass->cls_id >= MCJ_CID_USER_BASE) {
        if (auto fn = find_user_method_rec(self->klass, "forEachRemaining", "(Ljava/util/function/Consumer;)V")) {
            McjSlot a[1]; a[0].r = consumer; fn(self, a, 1); return;
        }
    }
    while (self->j_hasNext()) consumer->j_accept(self->j_next());
}
void rt_List_replaceAll(McjObj* self, McjObj* op) {
    mcj_check_null(self);
    mcj_check_null(op);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) mcj_throw_uoe();
    if (auto* l = as_concrete_list(self)) {
        ListLockGuard lk(l);
        if (l->unmodifiable) mcj_throw_uoe();
        McjListBase* r = list_root(l);
        int32_t off = list_off(l);
        int32_t n = list_len(l);
        for (int32_t i = 0; i < n; ++i) {
            r->items[static_cast<size_t>(off + i)] = op->j_apply(r->items[static_cast<size_t>(off + i)]);
        }
        return;
    }
    if (auto fn = find_user_method_rec(self->klass, "replaceAll", "(Ljava/util/function/UnaryOperator;)V")) {
        McjSlot a[1]; a[0].r = op; fn(self, a, 1); return;
    }
    McjObj* it = rt_List_listIterator_I(self, 0);
    McjGcKeep _kit(it);
    McjGcKeep _kop(op);
    while (it->j_hasNext()) {
        rt_ListIterator_set(it, op->j_apply(it->j_next()));
    }
}
int32_t rt_AbstractList_get_modCount(McjObj* self) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) return 0;
    return static_cast<int32_t>(static_cast<McjListBase*>(self)->mod_count);
}
void rt_AbstractList_set_modCount(McjObj* self, int32_t v) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) return;
    static_cast<McjListBase*>(self)->mod_count = static_cast<uint32_t>(v);
}
int32_t rt_AbstractList_add(McjObj* self, McjObj* e) {
    mcj_check_null(self);
    if (as_concrete_list(self)) return rt_Collection_add(self, e);
    int32_t sz = rt_Collection_size(self);
    rt_List_add_I(self, sz, e);
    return 1;
}
void rt_AbstractList_clear(McjObj* self) {
    mcj_check_null(self);
    if (as_concrete_list(self)) { rt_Collection_clear(self); return; }
    int32_t sz = rt_Collection_size(self);
    if (auto fn = find_user_method_rec(self->klass, "removeRange", "(II)V")) {
        McjSlot a[2]{}; a[0].i = 0; a[1].i = sz;
        fn(self, a, 2);
        return;
    }
    if (is_abstract_sequential_list_user(self)) {
        McjObj* it = self->j_iterator();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) { (void)it->j_next(); rt_Iterator_remove(it); }
        return;
    }
    for (int32_t i = sz - 1; i >= 0; --i) (void)rt_List_remove_I(self, i);
}
int32_t rt_AbstractList_equals(McjObj* self, McjObj* other) {
    mcj_check_null(self);
    if (self == other) return 1;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_List)) return 0;
    McjObj* it1 = self->j_iterator();
    McjObj* it2 = other->j_iterator();
    while (it1->j_hasNext() && it2->j_hasNext()) {
        if (!java_eq(it1->j_next(), it2->j_next())) return 0;
    }
    return (!it1->j_hasNext() && !it2->j_hasNext()) ? 1 : 0;
}
int32_t rt_AbstractList_hashCode(McjObj* self) {
    mcj_check_null(self);
    ColDepthGuard dg;
    uint32_t h = 1;
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        h = 31u * h + (e ? static_cast<uint32_t>(e->j_hashCode()) : 0u);
    }
    return static_cast<int32_t>(h);
}
int32_t rt_AbstractSet_equals(McjObj* self, McjObj* other) {
    mcj_check_null(self);
    if (self == other) return 1;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_Set)) return 0;
    ColDepthGuard dg;
    if (rt_Collection_size(other) != rt_Collection_size(self)) return 0;
    try {
        return rt_Collection_containsAll(self, other) != 0 ? 1 : 0;
    } catch (McjObj* ex) {
        if (mcj_instanceof(ex, &MCJ_CLS_java_lang_ClassCastException) ||
            mcj_instanceof(ex, &MCJ_CLS_java_lang_NullPointerException)) return 0;
        throw;
    }
}
int32_t rt_AbstractSet_hashCode(McjObj* self) {
    mcj_check_null(self);
    ColDepthGuard dg;
    uint32_t h = 0;
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        if (e) h += static_cast<uint32_t>(e->j_hashCode());
    }
    return static_cast<int32_t>(h);
}
int32_t rt_AbstractMap_equals(McjObj* self, McjObj* other) {
    mcj_check_null(self);
    if (self == other) return 1;
    if (!other || !mcj_instanceof(other, &MCJ_CLS_java_util_Map)) return 0;
    ColDepthGuard dg;
    McjGcKeep _ks(self), _ko(other);
    if (map_dyn_size(other) != map_dyn_size(self)) return 0;
    try {
        McjTrampolineFn self_es_fn = as_map_base(self) ? map_entry_set_override(self) : nullptr;
        McjObj* es = self_es_fn ? self_es_fn(self, nullptr, 0).r : rt_Map_entrySet(self);
        if (!es) mcj_throw_npe();
        McjGcKeep _kes(es);
        McjObj* it = es->j_iterator();
        if (!it) mcj_throw_npe();
        McjGcKeep _kit(it);
        while (it->j_hasNext()) {
            McjObj* e = it->j_next();
            McjGcKeep _ke(e);
            McjObj* k = rt_MapEntry_getKey(e);
            McjGcKeep _kk(k);
            McjObj* v = rt_MapEntry_getValue(e);
            McjGcKeep _kv(v);
            if (!v) {
                if (map_dyn_get(other, k) != nullptr || !map_dyn_contains_key(other, k)) return 0;
            } else {
                if (!java_eq(v, map_dyn_get(other, k))) return 0;
            }
        }
        return 1;
    } catch (McjObj* ex) {
        if (mcj_instanceof(ex, &MCJ_CLS_java_lang_ClassCastException) ||
            mcj_instanceof(ex, &MCJ_CLS_java_lang_NullPointerException)) return 0;
        throw;
    }
}
int32_t rt_AbstractMap_hashCode(McjObj* self) {
    mcj_check_null(self);
    ColDepthGuard dg;
    uint32_t h = 0;
    McjObj* it = rt_Map_entrySet(self)->j_iterator();
    while (it->j_hasNext()) {
        McjObj* e = it->j_next();
        if (e) h += static_cast<uint32_t>(e->j_hashCode());
    }
    return static_cast<int32_t>(h);
}
int32_t rt_AbstractCollection_remove(McjObj* self, McjObj* o) {
    mcj_check_null(self);
    if (as_concrete_list(self) || is_set_like(self) || is_pq(self)) return rt_Collection_remove_Obj(self, o);
    McjObj* it = self->j_iterator();
    while (it->j_hasNext()) {
        if (java_eq(it->j_next(), o)) {
            rt_Iterator_remove(it);
            return 1;
        }
    }
    return 0;
}

// ===========================================================================
// FR-28: LocalDateTime, Duration, LinkedHashMap.sequencedKeySet, SequencedSet,
//        Spliterators.emptySpliterator, BreakIterator
// ===========================================================================
namespace {

[[noreturn]] void throw_date_time_ex(const std::string& msg) {
    McjObj* ex = mcj_new_DateTimeException();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, mcj_str_from_utf8(msg));
    mcj_throw(ex);
}

bool is_leap_year_iso(int32_t y) {
    return (y % 4 == 0) && ((y % 100 != 0) || (y % 400 == 0));
}

int32_t days_in_month_iso(int32_t y, int32_t m) {
    static constexpr int32_t kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    return (m == 2 && is_leap_year_iso(y)) ? 29 : kDays[m - 1];
}

struct McjLocalDateTimeObj : McjObj {
    int32_t year = 0;
    int32_t month = 1;
    int32_t day = 1;
    int32_t hour = 0;
    int32_t minute = 0;
    int32_t second = 0;
    int32_t nano = 0;
    McjLocalDateTimeObj(int32_t y, int32_t mo, int32_t d, int32_t h, int32_t mi, int32_t s, int32_t n)
        : McjObj(&MCJ_CLS_java_time_LocalDateTime),
          year(y), month(mo), day(d), hour(h), minute(mi), second(s), nano(n) {}
    int32_t cmp_raw(const McjLocalDateTimeObj* o) const {
        if (year != o->year) return year < o->year ? -1 : 1;
        if (month != o->month) return month < o->month ? -1 : 1;
        if (day != o->day) return day < o->day ? -1 : 1;
        if (hour != o->hour) return hour < o->hour ? -1 : 1;
        if (minute != o->minute) return minute < o->minute ? -1 : 1;
        if (second != o->second) return second < o->second ? -1 : 1;
        if (nano != o->nano) return nano < o->nano ? -1 : 1;
        return 0;
    }
    int32_t j_compareTo(McjObj* o) override {
        mcj_check_null(o);
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjLocalDateTimeObj*>(o) : nullptr;
        if (!other) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_time_LocalDateTime);
        return cmp_raw(other);
    }
    bool j_equals(McjObj* o) override {
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjLocalDateTimeObj*>(o) : nullptr;
        return other && cmp_raw(other) == 0;
    }
    int32_t j_hashCode() override {
        int32_t dh = (year & ~0x7FF) ^ ((year << 11) + (month << 6) + day);
        int64_t nod = (static_cast<int64_t>(hour) * 3600LL + static_cast<int64_t>(minute) * 60LL + second) * 1000000000LL + nano;
        int32_t th = static_cast<int32_t>(static_cast<uint64_t>(nod) ^ (static_cast<uint64_t>(nod) >> 32));
        return dh ^ th;
    }
    McjString* j_toString() override {
        char buf[64];
        int n = 0;
        if (year >= 0 && year <= 9999) {
            n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d", year, month, day, hour, minute);
        } else if (year > 9999) {
            n = std::snprintf(buf, sizeof(buf), "+%d-%02d-%02dT%02d:%02d", year, month, day, hour, minute);
        } else if (year >= -9999) {
            n = std::snprintf(buf, sizeof(buf), "-%04d-%02d-%02dT%02d:%02d", -year, month, day, hour, minute);
        } else {
            n = std::snprintf(buf, sizeof(buf), "%d-%02d-%02dT%02d:%02d", year, month, day, hour, minute);
        }
        std::string out(buf, static_cast<size_t>(n));
        if (second != 0 || nano != 0) {
            std::snprintf(buf, sizeof(buf), ":%02d", second);
            out += buf;
            if (nano != 0) {
                std::snprintf(buf, sizeof(buf), ".%09d", nano);
                size_t len = 10;
                if (nano % 1000000 == 0) len = 4;
                else if (nano % 1000 == 0) len = 7;
                out.append(buf, len);
            }
        }
        return mcj_str_from_utf8(out);
    }
};

struct McjDurationObj : McjObj {
    int64_t seconds = 0;
    int32_t nanos = 0; // invariant: 0 <= nanos < 1_000_000_000
    McjDurationObj(int64_t s, int32_t n) : McjObj(&MCJ_CLS_java_time_Duration), seconds(s), nanos(n) {}
    int32_t j_compareTo(McjObj* o) override {
        mcj_check_null(o);
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjDurationObj*>(o) : nullptr;
        if (!other) mcj_throw_class_cast(o->klass, &MCJ_CLS_java_time_Duration);
        if (seconds != other->seconds) return seconds < other->seconds ? -1 : 1;
        return nanos < other->nanos ? -1 : (nanos > other->nanos ? 1 : 0);
    }
    bool j_equals(McjObj* o) override {
        auto* other = (o && obj_vptr(o) == obj_vptr(this)) ? static_cast<McjDurationObj*>(o) : nullptr;
        return other && seconds == other->seconds && nanos == other->nanos;
    }
    int32_t j_hashCode() override {
        return static_cast<int32_t>(static_cast<uint64_t>(seconds) ^ (static_cast<uint64_t>(seconds) >> 32)) + 51 * nanos;
    }
    McjString* j_toString() override {
        if (seconds == 0 && nanos == 0) return mcj_str_literal("PT0S", 4);
        bool neg = seconds < 0;
        __int128 total_sec = static_cast<__int128>(seconds);
        int32_t rem_nano = nanos;
        if (neg && rem_nano > 0) {
            total_sec += 1;
            rem_nano = 1000000000 - rem_nano;
        }
        __int128 abs_sec = total_sec < 0 ? -total_sec : total_sec;
        int64_t hours = static_cast<int64_t>(abs_sec / 3600);
        int32_t mins = static_cast<int32_t>((abs_sec % 3600) / 60);
        int32_t secs = static_cast<int32_t>(abs_sec % 60);
        std::string out = "PT";
        if (hours != 0) {
            if (neg) out.push_back('-');
            out += std::to_string(hours);
            out.push_back('H');
        }
        if (mins != 0) {
            if (neg) out.push_back('-');
            out += std::to_string(mins);
            out.push_back('M');
        }
        if (secs != 0 || rem_nano != 0 || (hours == 0 && mins == 0)) {
            if (neg) out.push_back('-');
            out += std::to_string(secs);
            if (rem_nano > 0) {
                char buf[16];
                std::snprintf(buf, sizeof(buf), ".%09d", rem_nano);
                std::string frac(buf);
                while (!frac.empty() && frac.back() == '0') frac.pop_back();
                out += frac;
            }
            out.push_back('S');
        }
        return mcj_str_from_utf8(out);
    }
};

struct McjBreakIteratorObj : McjObj {
    enum class Kind { LINE, WORD, CHAR, SENTENCE };
    Kind kind = Kind::LINE;
    std::u16string text;
    std::vector<int32_t> breaks{0};
    size_t idx = 0;
    explicit McjBreakIteratorObj(Kind k) : McjObj(&MCJ_CLS_java_text_BreakIterator), kind(k) {}
    static bool is_ws(char16_t c) {
        return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r' || c == u'\f' || c == u'\v' || c == 0x3000;
    }
    static bool is_word_ch(char16_t c) {
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') || (c >= u'0' && c <= u'9') || c == u'_' || c >= 0x80;
    }
    void recompute() {
        breaks.clear();
        breaks.push_back(0);
        size_t n = text.size();
        if (n == 0) { idx = 0; return; }
        if (kind == Kind::CHAR) {
            size_t i = 0;
            while (i < n) {
                if (text[i] >= 0xD800 && text[i] <= 0xDBFF && i + 1 < n && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
                    i += 2;
                } else {
                    i += 1;
                }
                breaks.push_back(static_cast<int32_t>(i));
            }
        } else if (kind == Kind::LINE) {
            size_t i = 0;
            while (i < n) {
                char16_t c = text[i];
                if (c == u'\r') {
                    i += (i + 1 < n && text[i + 1] == u'\n') ? 2 : 1;
                    if (i < n) breaks.push_back(static_cast<int32_t>(i));
                } else if (c == u'\n' || c == u'\f' || c == u'\v' || c == 0x0085 || c == 0x2028 || c == 0x2029) {
                    ++i;
                    if (i < n) breaks.push_back(static_cast<int32_t>(i));
                } else if (is_ws(c)) {
                    while (i < n && is_ws(text[i]) && text[i] != u'\r' && text[i] != u'\n') ++i;
                    if (i < n && text[i] != u'\r' && text[i] != u'\n') breaks.push_back(static_cast<int32_t>(i));
                } else if (c == u'-' && i + 1 < n && !is_ws(text[i + 1]) && text[i + 1] != u'-') {
                    ++i;
                    breaks.push_back(static_cast<int32_t>(i));
                } else {
                    ++i;
                }
            }
            if (breaks.back() != static_cast<int32_t>(n)) breaks.push_back(static_cast<int32_t>(n));
        } else if (kind == Kind::WORD) {
            size_t i = 0;
            while (i < n) {
                if (is_word_ch(text[i])) {
                    while (i < n && is_word_ch(text[i])) ++i;
                } else if (is_ws(text[i])) {
                    while (i < n && is_ws(text[i])) ++i;
                } else {
                    ++i;
                }
                breaks.push_back(static_cast<int32_t>(i));
            }
        } else { // SENTENCE
            size_t i = 0;
            while (i < n) {
                char16_t c = text[i++];
                if (c == u'.' || c == u'!' || c == u'?') {
                    while (i < n && is_ws(text[i])) ++i;
                    breaks.push_back(static_cast<int32_t>(i));
                }
            }
            if (breaks.back() != static_cast<int32_t>(n)) breaks.push_back(static_cast<int32_t>(n));
        }
        idx = 0;
    }
    McjObj* j_clone() override {
        auto* cp = mcj_alloc<McjBreakIteratorObj>(kind);
        cp->text = text;
        cp->breaks = breaks;
        cp->idx = idx;
        return cp;
    }
};

} // namespace

McjObj* rt_LocalDateTime_of_7(int32_t y, int32_t mo, int32_t d, int32_t h, int32_t mi, int32_t s, int32_t n) {
    if (y < -999999999 || y > 999999999) throw_date_time_ex("Invalid value for Year: " + std::to_string(y));
    if (mo < 1 || mo > 12) throw_date_time_ex("Invalid value for MonthOfYear: " + std::to_string(mo));
    int32_t max_d = days_in_month_iso(y, mo);
    if (d < 1 || d > max_d) throw_date_time_ex("Invalid date " + std::to_string(mo) + "/" + std::to_string(d));
    if (h < 0 || h > 23) throw_date_time_ex("Invalid value for HourOfDay: " + std::to_string(h));
    if (mi < 0 || mi > 59) throw_date_time_ex("Invalid value for MinuteOfHour: " + std::to_string(mi));
    if (s < 0 || s > 59) throw_date_time_ex("Invalid value for SecondOfMinute: " + std::to_string(s));
    if (n < 0 || n > 999999999) throw_date_time_ex("Invalid value for NanoOfSecond: " + std::to_string(n));
    return mcj_alloc<McjLocalDateTimeObj>(y, mo, d, h, mi, s, n);
}
McjObj* rt_LocalDateTime_of_6(int32_t y, int32_t mo, int32_t d, int32_t h, int32_t mi, int32_t s) {
    return rt_LocalDateTime_of_7(y, mo, d, h, mi, s, 0);
}
McjObj* rt_LocalDateTime_of_5(int32_t y, int32_t mo, int32_t d, int32_t h, int32_t mi) {
    return rt_LocalDateTime_of_7(y, mo, d, h, mi, 0, 0);
}
McjObj* rt_LocalDateTime_now() {
    auto tp = std::chrono::system_clock::now();
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(tp.time_since_epoch());
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch() - secs).count();
    if (ns < 0) { ns += 1000000000LL; secs -= std::chrono::seconds(1); }
    std::time_t tt = static_cast<std::time_t>(secs.count());
    struct tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    int32_t sec = lt.tm_sec > 59 ? 59 : lt.tm_sec;
    return mcj_alloc<McjLocalDateTimeObj>(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                                          lt.tm_hour, lt.tm_min, sec, static_cast<int32_t>(ns));
}
int32_t rt_LocalDateTime_getYear(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->year; }
int32_t rt_LocalDateTime_getMonthValue(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->month; }
int32_t rt_LocalDateTime_getDayOfMonth(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->day; }
int32_t rt_LocalDateTime_getHour(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->hour; }
int32_t rt_LocalDateTime_getMinute(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->minute; }
int32_t rt_LocalDateTime_getSecond(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->second; }
int32_t rt_LocalDateTime_getNano(McjObj* self) { return static_cast<McjLocalDateTimeObj*>(mcj_check_null(self))->nano; }

McjObj* mcj_duration_zero() {
    static std::once_flag once;
    static McjDurationObj* z = nullptr;
    std::call_once(once, []() { z = new McjDurationObj(0, 0); });
    return z;
}
static McjObj* make_duration_checked(__int128 sec, int32_t nano) {
    if (sec < INT64_MIN || sec > INT64_MAX) mcj_throw_arith("long overflow");
    if (sec == 0 && nano == 0) return mcj_duration_zero();
    return mcj_alloc<McjDurationObj>(static_cast<int64_t>(sec), nano);
}
McjObj* rt_Duration_ofNanos(int64_t nanos) {
    int64_t secs = nanos / 1000000000LL;
    int64_t nos = nanos % 1000000000LL;
    if (nos < 0) { nos += 1000000000LL; --secs; }
    if (secs == 0 && nos == 0) return mcj_duration_zero();
    return mcj_alloc<McjDurationObj>(secs, static_cast<int32_t>(nos));
}
McjObj* rt_Duration_ofMillis(int64_t millis) {
    int64_t secs = millis / 1000LL;
    int64_t mos = millis % 1000LL;
    if (mos < 0) { mos += 1000LL; --secs; }
    if (secs == 0 && mos == 0) return mcj_duration_zero();
    return mcj_alloc<McjDurationObj>(secs, static_cast<int32_t>(mos * 1000000LL));
}
McjObj* rt_Duration_ofSeconds(int64_t secs) {
    return secs == 0 ? mcj_duration_zero() : mcj_alloc<McjDurationObj>(secs, 0);
}
McjObj* rt_Duration_ofSeconds_JJ(int64_t secs, int64_t nano_adj) {
    int64_t q = nano_adj / 1000000000LL;
    int64_t r = nano_adj % 1000000000LL;
    if (r < 0) { r += 1000000000LL; --q; }
    return make_duration_checked(static_cast<__int128>(secs) + static_cast<__int128>(q), static_cast<int32_t>(r));
}
[[noreturn]] static void throw_unsupported_temporal(const std::string& msg) {
    if (const McjClassInfo* ci = mcj_find_class_info("java/time/temporal/UnsupportedTemporalTypeException")) {
        if (ci->new_instance_fn) {
            McjTrampolineFn ctor = nullptr;
            for (uint32_t i = 0; i < ci->method_count; ++i) {
                const auto& m = ci->methods[i];
                if (m.invoke && std::strcmp(m.name, "<clinit>") == 0 && std::strcmp(m.desc, "()V") == 0) {
                    m.invoke(nullptr, nullptr, 0);
                } else if (m.invoke && std::strcmp(m.name, "<init>") == 0 &&
                           std::strcmp(m.desc, "(Ljava/lang/String;)V") == 0) {
                    ctor = m.invoke;
                }
            }
            if (ctor) {
                McjObj* ex = ci->new_instance_fn();
                McjGcKeep _ke(ex);
                McjString* ms = mcj_str_from_utf8(msg);
                McjGcKeep _km(ms);
                McjSlot a[1];
                a[0].r = ms;
                ctor(ex, a, 1);
                mcj_throw(ex);
            }
        }
    }
    throw_date_time_ex(msg);
}
static McjObj* duration_add_checked(const McjDurationObj* base, __int128 add_sec, __int128 add_ns) {
    __int128 total_ns = static_cast<__int128>(base->nanos) + add_ns;
    __int128 q = total_ns / 1000000000;
    __int128 r = total_ns % 1000000000;
    if (r < 0) { r += 1000000000; --q; }
    __int128 total_sec = static_cast<__int128>(base->seconds) + add_sec + q;
    return make_duration_checked(total_sec, static_cast<int32_t>(r));
}
McjObj* rt_Duration_multipliedBy(McjObj* self, int64_t multiplicand) {
    auto* d = static_cast<McjDurationObj*>(mcj_check_null(self));
    if (multiplicand == 0) return mcj_duration_zero();
    if (multiplicand == 1) return self;
    __int128 prod_sec = static_cast<__int128>(d->seconds) * static_cast<__int128>(multiplicand);
    __int128 prod_ns = static_cast<__int128>(d->nanos) * static_cast<__int128>(multiplicand);
    __int128 q = prod_ns / 1000000000;
    __int128 r = prod_ns % 1000000000;
    if (r < 0) { r += 1000000000; --q; }
    return make_duration_checked(prod_sec + q, static_cast<int32_t>(r));
}
McjObj* rt_Duration_plus_JT(McjObj* self, int64_t amount, McjObj* unit) {
    auto* base = static_cast<McjDurationObj*>(mcj_check_null(self));
    mcj_check_null(unit);
    McjGcKeep _ks(self), _ku(unit);
    if (unit->klass && unit->klass->name &&
        std::strcmp(unit->klass->name, "java/time/temporal/ChronoUnit") == 0) {
        McjObj* name_obj = rt_Enum_name(unit);
        std::string uname = name_obj ? static_cast<McjString*>(name_obj)->to_utf8() : std::string();
        if (uname == "DAYS") {
            if (amount == 0) return self;
            return duration_add_checked(base, static_cast<__int128>(amount) * 86400, 0);
        }
        if (uname == "NANOS") {
            if (amount == 0) return self;
            int64_t q = amount / 1000000000LL;
            int64_t r = amount % 1000000000LL;
            return duration_add_checked(base, q, r);
        }
        if (uname == "MICROS") {
            if (amount == 0) return self;
            int64_t q = amount / 1000000LL;
            int64_t r = amount % 1000000LL;
            return duration_add_checked(base, q, static_cast<__int128>(r) * 1000);
        }
        if (uname == "MILLIS") {
            if (amount == 0) return self;
            int64_t q = amount / 1000LL;
            int64_t r = amount % 1000LL;
            return duration_add_checked(base, q, static_cast<__int128>(r) * 1000000);
        }
        if (uname == "SECONDS") {
            if (amount == 0) return self;
            return duration_add_checked(base, amount, 0);
        }
        if (uname == "MINUTES") {
            if (amount == 0) return self;
            return duration_add_checked(base, static_cast<__int128>(amount) * 60, 0);
        }
        if (uname == "HOURS") {
            if (amount == 0) return self;
            return duration_add_checked(base, static_cast<__int128>(amount) * 3600, 0);
        }
        if (uname == "HALF_DAYS") {
            if (amount == 0) return self;
            return duration_add_checked(base, static_cast<__int128>(amount) * 43200, 0);
        }
        throw_unsupported_temporal("Unit must not have an estimated duration");
    }
    if (auto est_fn = find_user_method_rec(unit->klass, "isDurationEstimated", "()Z")) {
        if (est_fn(unit, nullptr, 0).i != 0) {
            throw_unsupported_temporal("Unit must not have an estimated duration");
        }
    }
    if (amount == 0) return self;
    auto dur_fn = find_user_method_rec(unit->klass, "getDuration", "()Ljava/time/Duration;");
    if (!dur_fn) throw_unsupported_temporal("Unsupported TemporalUnit");
    McjObj* ud_obj = dur_fn(unit, nullptr, 0).r;
    mcj_check_null(ud_obj);
    if (!mcj_instanceof(ud_obj, &MCJ_CLS_java_time_Duration)) {
        mcj_throw_class_cast(ud_obj->klass, &MCJ_CLS_java_time_Duration);
    }
    McjGcKeep _kud(ud_obj);
    McjObj* scaled_obj = rt_Duration_multipliedBy(ud_obj, amount);
    auto* scaled = static_cast<McjDurationObj*>(scaled_obj);
    return duration_add_checked(base, scaled->seconds, scaled->nanos);
}
McjObj* rt_Duration_minus_JT(McjObj* self, int64_t amount, McjObj* unit) {
    mcj_check_null(self);
    if (amount == INT64_MIN) {
        McjGcKeep _ku(unit);
        McjObj* mid = rt_Duration_plus_JT(self, INT64_MAX, unit);
        return rt_Duration_plus_JT(mid, 1, unit);
    }
    return rt_Duration_plus_JT(self, -amount, unit);
}
McjObj* rt_Duration_of_JT(int64_t amount, McjObj* unit) {
    return rt_Duration_plus_JT(mcj_duration_zero(), amount, unit);
}
int64_t rt_Duration_getSeconds(McjObj* self) { return static_cast<McjDurationObj*>(mcj_check_null(self))->seconds; }
int32_t rt_Duration_getNano(McjObj* self) { return static_cast<McjDurationObj*>(mcj_check_null(self))->nanos; }
int64_t rt_Duration_toNanos(McjObj* self) {
    auto* d = static_cast<McjDurationObj*>(mcj_check_null(self));
    __int128 v = static_cast<__int128>(d->seconds) * 1000000000 + d->nanos;
    if (v < INT64_MIN || v > INT64_MAX) mcj_throw_arith("long overflow");
    return static_cast<int64_t>(v);
}
int64_t rt_Duration_toMillis(McjObj* self) {
    auto* d = static_cast<McjDurationObj*>(mcj_check_null(self));
    __int128 v = static_cast<__int128>(d->seconds) * 1000 + (d->nanos / 1000000);
    if (v < INT64_MIN || v > INT64_MAX) mcj_throw_arith("long overflow");
    return static_cast<int64_t>(v);
}
int32_t rt_Duration_isZero(McjObj* self) {
    auto* d = static_cast<McjDurationObj*>(mcj_check_null(self));
    return (d->seconds == 0 && d->nanos == 0) ? 1 : 0;
}
int32_t rt_Duration_isNegative(McjObj* self) {
    return static_cast<McjDurationObj*>(mcj_check_null(self))->seconds < 0 ? 1 : 0;
}
int32_t rt_Duration_isPositive(McjObj* self) {
    auto* d = static_cast<McjDurationObj*>(mcj_check_null(self));
    return (d->seconds > 0 || (d->seconds == 0 && d->nanos > 0)) ? 1 : 0;
}

McjObj* rt_LinkedHashMap_sequencedKeySet(McjObj* self) {
    mcj_check_null(self);
    auto* m = as_map_base(self);
    if (!m) return dyn_map_call0(self, "sequencedKeySet", "()Ljava/util/SequencedSet;").r;
    return mcj_alloc<McjMapKeySetObj>(m, &MCJ_CLS_java_util_SequencedSet, false);
}
namespace {
struct SeqFirstCacheEntry {
    const McjClassInfo* ci;
    McjTrampolineFn size_fn;
    McjTrampolineFn get_fn;
    uint8_t kind; // 0 = empty, 1 = user non-concrete List with size()+get(int), 2 = other
};
thread_local SeqFirstCacheEntry tl_seq_first_cache[kSiteMethodCacheMask + 1u];
} // namespace

[[gnu::noinline]] static McjObj* rt_SequencedCollection_getFirst_fallback(McjObj* self) {
    McjGcKeep _ks(self);
    if (auto* ks = as_map_key_set(self)) {
        return ks->reversed_view ? rt_Map_lastKey(ks->backing) : rt_Map_firstKey(ks->backing);
    }
    if (auto* l = as_concrete_list(self)) {
        if (rt_Collection_size(l) == 0) mcj_throw_nsee();
        return rt_List_get(l, 0);
    }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) {
        const McjClassInfo* k = self->klass;
        if (k->cls_id >= MCJ_CID_USER_BASE && k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) {
            McjTrampolineFn sfn = find_user_method_rec(k, "size", "()I");
            McjTrampolineFn gfn = find_user_method_rec(k, "get", "(I)Ljava/lang/Object;");
            auto& ce = tl_seq_first_cache[site_method_cache_idx(k)];
            ce.ci = k;
            ce.size_fn = sfn;
            ce.get_fn = gfn;
            ce.kind = (sfn && gfn) ? uint8_t(1u) : uint8_t(2u);
            if (sfn && gfn) {
                if (sfn(self, nullptr, 0).i == 0) mcj_throw_nsee();
                McjSlot a[1];
                a[0].i = 0;
                return gfn(self, a, 1).r;
            }
        }
        if (rt_Collection_size(self) == 0) mcj_throw_nsee();
        return rt_List_get(self, 0);
    }
    const McjClassInfo* k = self->klass;
    if (k->cls_id >= MCJ_CID_USER_BASE && k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) {
        auto& ce = tl_seq_first_cache[site_method_cache_idx(k)];
        ce.ci = k;
        ce.size_fn = nullptr;
        ce.get_fn = nullptr;
        ce.kind = 2u;
    }
    if (is_set_like(self)) return rt_SortedSet_first(self);
    McjObj* it = self->j_iterator();
    McjGcKeep _ki(it);
    if (!it->j_hasNext()) mcj_throw_nsee();
    return it->j_next();
}
[[gnu::noinline]] static McjObj* rt_SequencedCollection_getFirst_slow(McjObj* self) {
    const McjClassInfo* k = self->klass;
    if (k->cls_id >= MCJ_CID_USER_BASE && k->hooks && k->hooks->base_kind != MCJ_BASE_LIST) [[likely]] {
        const auto& ce = tl_seq_first_cache[site_method_cache_idx(k)];
        if (ce.ci == k && ce.kind == 1u) [[likely]] {
            McjGcKeep _ks(self);
            if (ce.size_fn(self, nullptr, 0).i == 0) [[unlikely]] mcj_throw_nsee();
            McjSlot a[1];
            a[0].i = 0;
            return ce.get_fn(self, a, 1).r;
        }
    }
    return rt_SequencedCollection_getFirst_fallback(self);
}
McjObj* rt_SequencedCollection_getFirst(McjObj* self) {
    if (!self) [[unlikely]] mcj_throw_npe();
    if (is_builtin_list_cid(self->klass->cls_id)) [[likely]] {
        auto* l = static_cast<McjListBase*>(self);
        if (!l->is_subview && !l->synchronized_ops && !l->items.empty()) [[likely]] {
            return l->items.front();
        }
    }
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) {
        return static_cast<McjSingletonListObj*>(self)->elem;
    }
    return rt_SequencedCollection_getFirst_slow(self);
}
McjObj* rt_SequencedCollection_getLast(McjObj* self) {
    McjGcKeep _ks(self);
    mcj_check_null(self);
    if (auto* ks = as_map_key_set(self)) {
        return ks->reversed_view ? rt_Map_firstKey(ks->backing) : rt_Map_lastKey(ks->backing);
    }
    if (auto* l = as_concrete_list(self)) {
        int32_t n = rt_Collection_size(l);
        if (n == 0) mcj_throw_nsee();
        return rt_List_get(l, n - 1);
    }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) {
        int32_t n = rt_Collection_size(self);
        if (n == 0) mcj_throw_nsee();
        return rt_List_get(self, n - 1);
    }
    if (is_set_like(self)) return rt_SortedSet_last(self);
    McjObj* it = self->j_iterator();
    McjGcKeep _ki(it);
    if (!it->j_hasNext()) mcj_throw_nsee();
    McjObj* last = nullptr;
    while (it->j_hasNext()) last = it->j_next();
    return last;
}
McjObj* rt_SequencedCollection_removeFirst(McjObj* self) {
    McjGcKeep _ks(self);
    mcj_check_null(self);
    if (auto* ks = as_map_key_set(self)) {
        McjObj* e = ks->reversed_view ? rt_Map_pollLastEntry(ks->backing) : rt_Map_pollFirstEntry(ks->backing);
        if (!e) mcj_throw_nsee();
        return rt_MapEntry_getKey(e);
    }
    if (auto* l = as_concrete_list(self)) {
        if (l->unmodifiable) mcj_throw_uoe();
        if (rt_Collection_size(l) == 0) mcj_throw_nsee();
        return rt_List_remove_I(l, 0);
    }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) {
        if (rt_Collection_size(self) == 0) mcj_throw_nsee();
        return rt_List_remove_I(self, 0);
    }
    McjObj* it = self->j_iterator();
    McjGcKeep _ki(it);
    if (!it->j_hasNext()) mcj_throw_nsee();
    McjObj* first = it->j_next();
    McjGcKeep _kf(first);
    rt_Iterator_remove(it);
    return first;
}
McjObj* rt_SequencedCollection_removeLast(McjObj* self) {
    McjGcKeep _ks(self);
    mcj_check_null(self);
    if (auto* ks = as_map_key_set(self)) {
        McjObj* e = ks->reversed_view ? rt_Map_pollFirstEntry(ks->backing) : rt_Map_pollLastEntry(ks->backing);
        if (!e) mcj_throw_nsee();
        return rt_MapEntry_getKey(e);
    }
    if (auto* l = as_concrete_list(self)) {
        if (l->unmodifiable) mcj_throw_uoe();
        int32_t n = rt_Collection_size(l);
        if (n == 0) mcj_throw_nsee();
        return rt_List_remove_I(l, n - 1);
    }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) {
        int32_t n = rt_Collection_size(self);
        if (n == 0) mcj_throw_nsee();
        return rt_List_remove_I(self, n - 1);
    }
    mcj_throw_uoe("SequencedCollection.removeLast");
}
void rt_SequencedCollection_addFirst(McjObj* self, McjObj* e) {
    McjGcKeep _ks(self), _ke(e);
    mcj_check_null(self);
    if (as_map_key_set(self)) mcj_throw_uoe();
    if (auto* l = as_concrete_list(self)) { rt_List_add_I(l, 0, e); return; }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) { rt_List_add_I(self, 0, e); return; }
    mcj_throw_uoe("SequencedCollection.addFirst");
}
void rt_SequencedCollection_addLast(McjObj* self, McjObj* e) {
    McjGcKeep _ks(self), _ke(e);
    mcj_check_null(self);
    if (as_map_key_set(self)) mcj_throw_uoe();
    if (auto* l = as_concrete_list(self)) { rt_Collection_add(l, e); return; }
    if (mcj_instanceof(self, &MCJ_CLS_java_util_List)) { rt_Collection_add(self, e); return; }
    mcj_throw_uoe("SequencedCollection.addLast");
}
McjObj* rt_SequencedCollection_reversed(McjObj* self) {
    mcj_check_null(self);
    if (self->klass->cls_id == MCJ_CID_SINGLETON_LIST) return self;
    if (auto* ks = as_map_key_set(self)) {
        return mcj_alloc<McjMapKeySetObj>(ks->backing, &MCJ_CLS_java_util_SequencedSet, !ks->reversed_view);
    }
    if (auto* s = as_set_base(self)) {
        return mcj_alloc<McjMapKeySetObj>(s->backing, &MCJ_CLS_java_util_SequencedSet, true);
    }
    mcj_throw_uoe("SequencedCollection.reversed");
}

McjObj* rt_Spliterators_emptySpliterator() {
    auto* spl = mcj_alloc<McjSpliteratorObj>(&MCJ_CLS_java_util_Spliterator);
    spl->est_size = 0;
    spl->chars = 0x00000040 | 0x00004000; // SIZED | SUBSIZED
    return spl;
}

McjObj* rt_BreakIterator_getLineInstance() { return mcj_alloc<McjBreakIteratorObj>(McjBreakIteratorObj::Kind::LINE); }
McjObj* rt_BreakIterator_getLineInstance_L(McjObj* /*loc*/) { return rt_BreakIterator_getLineInstance(); }
McjObj* rt_BreakIterator_getWordInstance() { return mcj_alloc<McjBreakIteratorObj>(McjBreakIteratorObj::Kind::WORD); }
McjObj* rt_BreakIterator_getWordInstance_L(McjObj* /*loc*/) { return rt_BreakIterator_getWordInstance(); }
McjObj* rt_BreakIterator_getCharacterInstance() { return mcj_alloc<McjBreakIteratorObj>(McjBreakIteratorObj::Kind::CHAR); }
McjObj* rt_BreakIterator_getCharacterInstance_L(McjObj* /*loc*/) { return rt_BreakIterator_getCharacterInstance(); }
McjObj* rt_BreakIterator_getSentenceInstance() { return mcj_alloc<McjBreakIteratorObj>(McjBreakIteratorObj::Kind::SENTENCE); }
McjObj* rt_BreakIterator_getSentenceInstance_L(McjObj* /*loc*/) { return rt_BreakIterator_getSentenceInstance(); }
void rt_BreakIterator_setText_S(McjObj* self, McjObj* s) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    bi->text = str->data;
    bi->recompute();
}
int32_t rt_BreakIterator_first(McjObj* self) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    bi->idx = 0;
    return bi->breaks[0];
}
int32_t rt_BreakIterator_last(McjObj* self) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    bi->idx = bi->breaks.size() - 1;
    return bi->breaks[bi->idx];
}
int32_t rt_BreakIterator_current(McjObj* self) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    return bi->breaks[bi->idx];
}
int32_t rt_BreakIterator_next(McjObj* self) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (bi->idx + 1 >= bi->breaks.size()) return -1;
    return bi->breaks[++bi->idx];
}
int32_t rt_BreakIterator_next_I(McjObj* self, int32_t n) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (n == 0) return bi->breaks[bi->idx];
    if (n > 0) {
        size_t un = static_cast<size_t>(n);
        if (un >= bi->breaks.size() - bi->idx) {
            bi->idx = bi->breaks.size() - 1;
            return -1;
        }
        bi->idx += un;
        return bi->breaks[bi->idx];
    }
    size_t un = static_cast<size_t>(-static_cast<int64_t>(n));
    if (un > bi->idx) {
        bi->idx = 0;
        return -1;
    }
    bi->idx -= un;
    return bi->breaks[bi->idx];
}
int32_t rt_BreakIterator_previous(McjObj* self) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (bi->idx == 0) return -1;
    return bi->breaks[--bi->idx];
}
int32_t rt_BreakIterator_following(McjObj* self, int32_t offset) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (offset < 0 || offset > bi->breaks.back()) mcj_throw_iae("offset out of bounds");
    auto it = std::upper_bound(bi->breaks.begin(), bi->breaks.end(), offset);
    if (it == bi->breaks.end()) {
        bi->idx = bi->breaks.size() - 1;
        return -1;
    }
    bi->idx = static_cast<size_t>(it - bi->breaks.begin());
    return *it;
}
int32_t rt_BreakIterator_preceding(McjObj* self, int32_t offset) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (offset < 0 || offset > bi->breaks.back()) mcj_throw_iae("offset out of bounds");
    auto it = std::lower_bound(bi->breaks.begin(), bi->breaks.end(), offset);
    if (it == bi->breaks.begin()) {
        bi->idx = 0;
        return -1;
    }
    --it;
    bi->idx = static_cast<size_t>(it - bi->breaks.begin());
    return *it;
}
int32_t rt_BreakIterator_isBoundary(McjObj* self, int32_t offset) {
    auto* bi = static_cast<McjBreakIteratorObj*>(mcj_check_null(self));
    if (offset < 0 || offset > bi->breaks.back()) mcj_throw_iae("offset out of bounds");
    auto it = std::lower_bound(bi->breaks.begin(), bi->breaks.end(), offset);
    if (it != bi->breaks.end() && *it == offset) {
        bi->idx = static_cast<size_t>(it - bi->breaks.begin());
        return 1;
    }
    bi->idx = (it == bi->breaks.end()) ? (bi->breaks.size() - 1) : static_cast<size_t>(it - bi->breaks.begin());
    return 0;
}
