#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#if defined(__linux__) || defined(__ANDROID__)
#include <unistd.h>
#endif

extern char** environ;

// ===========================================================================
// Internal Helpers & Global State
// ===========================================================================
namespace {

uint64_t current_tid_u64() {
    static std::atomic<uint64_t> next_id{1};
    thread_local uint64_t tid = next_id.fetch_add(1, std::memory_order_relaxed);
    return tid;
}

// Track live threads & interrupt flags (shared with mcj_rt_concurrent.cpp)
std::atomic<int32_t> g_active_threads{1};
thread_local McjStackFrame* tl_stack_top = nullptr;
thread_local int32_t tl_stack_depth = 0;

// Thread interrupt state — exported via internal hooks for mcj_rt_concurrent.cpp
thread_local std::atomic<bool> tl_interrupted{false};
thread_local std::atomic<std::condition_variable*> tl_waiting_cv{nullptr};

} // namespace

// Internal hooks used by other mcj_rt_*.cpp translation units
namespace mcj_rt_internal {

std::atomic<int32_t>& active_threads() { return g_active_threads; }
bool thread_check_and_clear_interrupt() {
    return tl_interrupted.exchange(false, std::memory_order_acq_rel);
}
bool thread_is_interrupted() {
    return tl_interrupted.load(std::memory_order_acquire);
}
void thread_set_interrupted(bool v) {
    tl_interrupted.store(v, std::memory_order_release);
}
void thread_set_waiting_cv(std::condition_variable* cv) {
    tl_waiting_cv.store(cv, std::memory_order_release);
}
std::atomic<bool>* current_thread_interrupt_flag_ptr() { return &tl_interrupted; }
std::atomic<std::condition_variable*>* current_thread_waiting_cv_ptr() { return &tl_waiting_cv; }

// Resource storage
struct ResourceStore {
    std::mutex mu;
    std::unordered_map<std::string, std::pair<const uint8_t*, size_t>> entries;
};
ResourceStore& resource_store() {
    static ResourceStore s;
    return s;
}

// GC root hooks for runtime subsystems (e.g. interned strings)
std::vector<void (*)(McjGcVisitor&)>& gc_root_callbacks() {
    static std::vector<void (*)(McjGcVisitor&)> cbs;
    return cbs;
}
void register_gc_root_callback(void (*cb)(McjGcVisitor&)) {
    gc_root_callbacks().push_back(cb);
}

// Shutdown hooks
std::mutex& shutdown_hooks_mu() {
    static std::mutex m;
    return m;
}
std::vector<McjObj*>& shutdown_hooks() {
    static std::vector<McjObj*> v;
    return v;
}

// System properties map
std::mutex& sys_props_mu() {
    static std::mutex m;
    return m;
}
std::unordered_map<std::string, std::string>& sys_props() {
    static std::unordered_map<std::string, std::string> p;
    return p;
}

// Global System.in / out / err pointers
std::atomic<McjObj*> g_sys_in_ptr{nullptr};
std::atomic<McjObj*> g_sys_out_ptr{nullptr};
std::atomic<McjObj*> g_sys_err_ptr{nullptr};

// Forward-declared helpers implemented in mcj_rt_io.cpp / mcj_rt_util.cpp
McjObj* create_default_sys_in();
McjObj* create_default_sys_out();
McjObj* create_default_sys_err();
McjObj* create_properties_from_map(const std::unordered_map<std::string, std::string>& m);
McjObj* create_string_map_from_env(const std::unordered_map<std::string, std::string>& m);
void wait_for_non_daemon_threads();
void gc_sweep_intern_pool();

} // namespace mcj_rt_internal

// ===========================================================================
// 1. Memory Allocator & Stop-the-World Mark-Sweep GC
// ===========================================================================
#if MCJ_GC_MODE == 0

thread_local McjTlab g_mcj_tlab{nullptr, nullptr, nullptr, 0};

namespace {

struct ArenaBlock {
    void* ptr;
    size_t size;
};

struct ArenaState {
    std::mutex mu;
    std::vector<ArenaBlock> blocks;
    std::vector<McjMonitor*> monitors;
    std::atomic<size_t> total_slab_bytes{0};
    std::atomic<size_t> total_used_bytes{0};
};

ArenaState& arena_state() {
    static ArenaState s;
    return s;
}

[[noreturn]] void mcj_throw_oom_safe() {
    static McjThrowable oom(&MCJ_CLS_java_lang_OutOfMemoryError, nullptr, nullptr);
    throw static_cast<McjObj*>(&oom);
}

void gc_init_stack_bounds() {}

void arena_record_monitor(McjMonitor* m) {
    auto& st = arena_state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.monitors.push_back(m);
}

} // namespace

void* mcj_tlab_alloc_slow(size_t size, size_t align) {
    constexpr size_t kInitBlock = 64u * 1024u;
    constexpr size_t kMaxBlock = 4u * 1024u * 1024u;

    size_t a = 16u;
    while (a < align) {
        if (a > (SIZE_MAX >> 1)) mcj_throw_oom_safe();
        a <<= 1;
    }
    align = a;
    if (size == 0) size = 16u;
    if (size > SIZE_MAX - align) mcj_throw_oom_safe();
    size = (size + align - 1) & ~(align - 1);

    auto& st = arena_state();
    McjTlab& t = g_mcj_tlab;
    if (t.next_block_size == 0) t.next_block_size = kInitBlock;

    // Oversized allocation: direct aligned block so the active TLAB stays intact.
    if (size > t.next_block_size / 2 || size > kMaxBlock / 2) {
        void* p = nullptr;
        if (::posix_memalign(&p, align, size) != 0 || !p) mcj_throw_oom_safe();
        {
            std::lock_guard<std::mutex> lk(st.mu);
            st.blocks.push_back(ArenaBlock{p, size});
        }
        st.total_slab_bytes.fetch_add(size, std::memory_order_relaxed);
        st.total_used_bytes.fetch_add(size, std::memory_order_relaxed);
        return p;
    }

    // Flush previously consumed bytes from the retiring slab.
    if (t.slab_start && t.cur > t.slab_start) {
        st.total_used_bytes.fetch_add(static_cast<size_t>(t.cur - t.slab_start), std::memory_order_relaxed);
    }

    size_t slab_align = (align > 64u) ? align : 64u;
    size_t block_sz = t.next_block_size;
    if (block_sz < size) block_sz = (size + 4095u) & ~size_t(4095u);

    void* p = nullptr;
    if (::posix_memalign(&p, slab_align, block_sz) != 0 || !p) mcj_throw_oom_safe();
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.blocks.push_back(ArenaBlock{p, block_sz});
    }
    st.total_slab_bytes.fetch_add(block_sz, std::memory_order_relaxed);

    auto* base = static_cast<uint8_t*>(p);
    t.slab_start = base;
    t.cur = base + size;
    t.end = base + block_sz;
    t.next_block_size = (t.next_block_size < kMaxBlock)
                            ? ((t.next_block_size * 2 <= kMaxBlock) ? t.next_block_size * 2 : kMaxBlock)
                            : kMaxBlock;
    return base;
}

size_t mcj_arena_total_slab_bytes() {
    return arena_state().total_slab_bytes.load(std::memory_order_relaxed);
}

size_t mcj_arena_block_count() {
    auto& st = arena_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.blocks.size();
}

void mcj_gc_register_object(McjObj* /*obj*/, size_t /*approx_bytes*/) {}
void mcj_gc_pin_object(McjObj* obj) {
    if (obj) obj->gc_bits |= MCJ_GC_PINNED;
}
void mcj_register_static_root(McjObj** /*root_ptr*/) {}
void mcj_gc_collect() {}
size_t mcj_gc_live_object_count() { return 0; }
size_t mcj_gc_total_allocated_bytes() {
    size_t used = arena_state().total_used_bytes.load(std::memory_order_relaxed);
    if (g_mcj_tlab.slab_start && g_mcj_tlab.cur > g_mcj_tlab.slab_start) {
        used += static_cast<size_t>(g_mcj_tlab.cur - g_mcj_tlab.slab_start);
    }
    return used;
}

void* mcj_alloc_bytes(size_t n) {
    size_t sz = n > 0 ? n : 1u;
    void* p = mcj_tlab_alloc(sz, 16u);
    std::memset(p, 0, sz);
    return p;
}

void mcj_free_bytes(void* /*p*/) {}

#else // MCJ_GC_MODE != 0 (stw)

namespace {

struct GcState {
    std::mutex mu;
    std::unordered_set<McjObj*> live_objects;
    std::vector<McjObj**> static_roots;
    size_t total_allocated = 0;
    size_t live_bytes = 0;
    size_t bytes_since_gc = 0;
    size_t gc_threshold = 128ULL * 1024ULL * 1024ULL; // 128 MB default
    bool enabled = true;
    bool collecting = false;
    uintptr_t main_stack_high = 0;
    uintptr_t main_stack_low = 0;
    pthread_t main_pthread{};
    bool main_stack_known = false;
};

GcState& gc_state() {
    static GcState s;
    return s;
}

void gc_init_stack_bounds() {
    auto& st = gc_state();
    if (const char* env = std::getenv("MCJ_GC_THRESHOLD_MB")) {
        long mb = std::strtol(env, nullptr, 10);
        if (mb <= 0) {
            st.enabled = false;
        } else {
            st.gc_threshold = static_cast<size_t>(mb) * 1024ULL * 1024ULL;
        }
    }
#if defined(__SANITIZE_ADDRESS__)
    // Under ASan, conservative stack scanning can hit stack redzones.
    st.enabled = false;
#endif
#if defined(__linux__)
    st.main_pthread = pthread_self();
    pthread_attr_t attr;
    if (pthread_getattr_np(st.main_pthread, &attr) == 0) {
        void* addr = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&attr, &addr, &sz) == 0 && addr && sz > 0) {
            st.main_stack_low = reinterpret_cast<uintptr_t>(addr);
            st.main_stack_high = st.main_stack_low + sz;
            st.main_stack_known = true;
        }
        pthread_attr_destroy(&attr);
    }
#endif
}

struct MarkVisitor : McjGcVisitor {
    std::unordered_set<McjObj*>* live;
    std::vector<McjObj*> worklist;
    explicit MarkVisitor(std::unordered_set<McjObj*>* l) : live(l) {}
    void visit(McjObj* obj) override {
        if (!obj) return;
        if ((obj->gc_bits & MCJ_GC_MARKED) != 0) return;
        obj->gc_bits |= MCJ_GC_MARKED;
        worklist.push_back(obj);
    }
};

#if !defined(__SANITIZE_ADDRESS__)
__attribute__((noinline))
void gc_scrub_below_frame() {
    alignas(16) volatile uint64_t buf[64];
    for (size_t i = 0; i < 64; ++i) buf[i] = 0;
    (void)buf[0];
}

__attribute__((noinline))
void gc_scan_stack_range(MarkVisitor& visitor, uintptr_t low, uintptr_t stack_high) {
    if (low >= stack_high) return;
    low = (low + sizeof(uintptr_t) - 1) & ~(sizeof(uintptr_t) - 1);
    uintptr_t high = stack_high & ~(sizeof(uintptr_t) - 1);
    if (high - low > 16ULL * 1024ULL * 1024ULL) high = low + 16ULL * 1024ULL * 1024ULL;
    for (uintptr_t p = low; p + sizeof(uintptr_t) <= high; p += sizeof(uintptr_t)) {
        uintptr_t word = 0;
        std::memcpy(&word, reinterpret_cast<const void*>(p), sizeof(word));
        if (word == 0 || (word & (alignof(void*) - 1)) != 0) continue;
        auto* cand = reinterpret_cast<McjObj*>(word);
        if (visitor.live->find(cand) != visitor.live->end()) {
            visitor.visit(cand);
        }
    }
}

__attribute__((noinline))
void mcj_gc_collect_impl(uintptr_t scan_low);

__attribute__((noinline))
void mcj_gc_collect_trampoline() {
    jmp_buf regs;
    std::memset(&regs, 0, sizeof(regs));
    (void)setjmp(regs);
    volatile uintptr_t sp_probe = 0;
    uintptr_t rlo = reinterpret_cast<uintptr_t>(&regs);
    uintptr_t slo = reinterpret_cast<uintptr_t>(&sp_probe);
    uintptr_t low = rlo < slo ? rlo : slo;
    mcj_gc_collect_impl(low);
}
#endif

} // namespace

void mcj_gc_register_object(McjObj* obj, size_t approx_bytes) {
    if (!obj) return;
    obj->gc_bits |= MCJ_GC_MANAGED;
    auto& st = gc_state();
    bool trigger = false;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.live_objects.insert(obj);
        st.total_allocated += approx_bytes;
        st.live_bytes += approx_bytes;
        st.bytes_since_gc += approx_bytes;
        if (st.enabled && !st.collecting && st.bytes_since_gc >= st.gc_threshold &&
            g_active_threads.load(std::memory_order_acquire) <= 1 &&
            std::uncaught_exceptions() == 0) {
            trigger = true;
        }
    }
    if (trigger) {
        mcj_gc_collect();
    }
}

void mcj_gc_pin_object(McjObj* obj) {
    if (!obj) return;
    obj->gc_bits |= MCJ_GC_PINNED;
}

void mcj_register_static_root(McjObj** root_ptr) {
    if (!root_ptr) return;
    auto& st = gc_state();
    std::lock_guard<std::mutex> lk(st.mu);
    st.static_roots.push_back(root_ptr);
}

__attribute__((noinline))
void mcj_gc_collect() {
#if defined(__SANITIZE_ADDRESS__)
    return;
#else
    volatile uint64_t pad = 0;
    (void)pad;
    gc_scrub_below_frame();
    mcj_gc_collect_trampoline();
#endif
}

#if !defined(__SANITIZE_ADDRESS__)
namespace {
__attribute__((noinline))
void mcj_gc_collect_impl(uintptr_t scan_low) {
    auto& st = gc_state();
    if (!st.enabled || !st.main_stack_known) return;
    if (g_active_threads.load(std::memory_order_acquire) > 1) return;
    if (std::uncaught_exceptions() > 0) return;
    if (!pthread_equal(pthread_self(), st.main_pthread)) return;

    std::vector<McjObj*> to_delete;
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.collecting) return;
        st.collecting = true;
        st.bytes_since_gc = 0;

        MarkVisitor visitor(&st.live_objects);

        // 1. Pinned objects
        for (McjObj* obj : st.live_objects) {
            if ((obj->gc_bits & MCJ_GC_PINNED) != 0) {
                visitor.visit(obj);
            }
        }
        // 2. Registered static roots
        for (McjObj** rp : st.static_roots) {
            if (rp && *rp) visitor.visit(*rp);
        }
        // 3. System globals & runtime callbacks
        if (McjObj* p = mcj_rt_internal::g_sys_in_ptr.load()) visitor.visit(p);
        if (McjObj* p = mcj_rt_internal::g_sys_out_ptr.load()) visitor.visit(p);
        if (McjObj* p = mcj_rt_internal::g_sys_err_ptr.load()) visitor.visit(p);
        for (auto cb : mcj_rt_internal::gc_root_callbacks()) {
            if (cb) cb(visitor);
        }
        {
            std::lock_guard<std::mutex> hlk(mcj_rt_internal::shutdown_hooks_mu());
            for (McjObj* h : mcj_rt_internal::shutdown_hooks()) visitor.visit(h);
        }
        // 4. Conservative stack scan of main thread (starting at trampoline frame, skipping impl locals)
        gc_scan_stack_range(visitor, scan_low, st.main_stack_high);

        // 5. Mark closure: exact mcj_trace + conservative scan of user object body fields
        while (!visitor.worklist.empty()) {
            McjObj* cur = visitor.worklist.back();
            visitor.worklist.pop_back();
            cur->mcj_trace(visitor);
            if (cur->klass && cur->klass->hooks && cur->klass->hooks->ref_offsets) {
                const uint8_t* base = reinterpret_cast<const uint8_t*>(cur);
                const auto* h = cur->klass->hooks;
                for (uint32_t i = 0; i < h->ref_offset_count; ++i) {
                    McjObj* ref = nullptr;
                    std::memcpy(&ref, base + h->ref_offsets[i], sizeof(ref));
                    if (ref) visitor.visit(ref);
                }
            } else if (cur->klass && cur->klass->instance_size > sizeof(McjObj)) {
                const uint8_t* base = reinterpret_cast<const uint8_t*>(cur);
                size_t sz = cur->klass->instance_size;
                for (size_t off = sizeof(McjObj); off + sizeof(uintptr_t) <= sz; off += sizeof(uintptr_t)) {
                    uintptr_t word = 0;
                    std::memcpy(&word, base + off, sizeof(word));
                    if (word == 0 || (word & (alignof(void*) - 1)) != 0) continue;
                    auto* cand = reinterpret_cast<McjObj*>(word);
                    if (st.live_objects.find(cand) != st.live_objects.end()) {
                        visitor.visit(cand);
                    }
                }
            }
        }

        // 6. Sweep
        // First clear any Weak/Soft/Phantom references pointing to unmarked objects
        for (McjObj* obj : st.live_objects) {
            int32_t cid = obj->klass ? obj->klass->cls_id : 0;
            if (cid == MCJ_CID_WEAK_REFERENCE || cid == MCJ_CID_SOFT_REFERENCE || cid == MCJ_CID_PHANTOM_REFERENCE) {
                if ((obj->gc_bits & (MCJ_GC_MARKED | MCJ_GC_PINNED)) != 0) {
                    auto* ref = reinterpret_cast<McjObj**>(reinterpret_cast<uint8_t*>(obj) + sizeof(McjObj));
                    McjObj* target = *ref;
                    if (target && (target->gc_bits & MCJ_GC_MANAGED) &&
                        (target->gc_bits & (MCJ_GC_MARKED | MCJ_GC_PINNED)) == 0) {
                        *ref = nullptr;
                    }
                }
            }
        }
        // Sweep unmarked dynamically-interned strings (class literals stay MCJ_GC_PINNED)
        mcj_rt_internal::gc_sweep_intern_pool();
        for (auto it = st.live_objects.begin(); it != st.live_objects.end(); ) {
            McjObj* obj = *it;
            if ((obj->gc_bits & (MCJ_GC_MARKED | MCJ_GC_PINNED)) == 0) {
                size_t sz = (obj->klass && obj->klass->instance_size > sizeof(McjObj))
                                ? obj->klass->instance_size : sizeof(McjObj);
                st.live_bytes = (st.live_bytes > sz) ? (st.live_bytes - sz) : 0;
                to_delete.push_back(obj);
                it = st.live_objects.erase(it);
            } else {
                obj->gc_bits &= ~MCJ_GC_MARKED;
                ++it;
            }
        }
        st.collecting = false;
    }

    for (McjObj* dead : to_delete) {
        if ((dead->gc_bits & MCJ_GC_UNSIZED_ALLOC) != 0 || (dead->klass && dead->klass->hooks != nullptr)) {
            dead->~McjObj();
            ::operator delete(dead);
        } else {
            delete dead;
        }
    }
}
} // namespace
#endif

size_t mcj_gc_live_object_count() {
    auto& st = gc_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.live_objects.size();
}

size_t mcj_gc_total_allocated_bytes() {
    auto& st = gc_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return st.total_allocated;
}

void* mcj_alloc_bytes(size_t n) {
    return std::calloc(1, n > 0 ? n : 1);
}

void mcj_free_bytes(void* p) {
    std::free(p);
}

#endif // MCJ_GC_MODE

float mcj_frem(float a, float b) { return std::fmod(a, b); }
double mcj_drem(double a, double b) { return std::fmod(a, b); }

// ===========================================================================
// 2. Monitors (JVMS monitorenter / monitorexit / Object.wait / notify)
// ===========================================================================
struct McjMonitor {
    std::mutex mu;
    std::condition_variable cv;
    std::thread::id owner{};
    uint32_t recursion_count = 0;
};

static McjMonitor* get_or_create_monitor(McjObj* obj) {
    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (m) return m;
    auto* fresh = new McjMonitor();
    McjMonitor* expected = nullptr;
    if (obj->monitor.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) {
#if MCJ_GC_MODE == 0
        arena_record_monitor(fresh);
#endif
        return fresh;
    }
    delete fresh;
    return expected;
}

void mcj_monitorenter(McjObj* obj) {
    mcj_check_null(obj);
    McjMonitor* m = get_or_create_monitor(obj);
    std::thread::id self = std::this_thread::get_id();
    std::unique_lock<std::mutex> lk(m->mu);
    if (m->recursion_count > 0 && m->owner == self) {
        ++m->recursion_count;
        return;
    }
    m->cv.wait(lk, [&] { return m->recursion_count == 0; });
    m->owner = self;
    m->recursion_count = 1;
}

void mcj_monitorexit(McjObj* obj) {
    mcj_check_null(obj);
    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state("current thread is not owner");
    std::thread::id self = std::this_thread::get_id();
    std::unique_lock<std::mutex> lk(m->mu);
    if (m->recursion_count == 0 || m->owner != self) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
    --m->recursion_count;
    if (m->recursion_count == 0) {
        m->owner = std::thread::id{};
        lk.unlock();
        m->cv.notify_one();
    }
}

bool mcj_monitor_is_held_by_current_thread(McjObj* obj) {
    if (!obj) return false;
    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (!m) return false;
    std::lock_guard<std::mutex> lk(m->mu);
    return m->recursion_count > 0 && m->owner == std::this_thread::get_id();
}

// Separate waiter condvar per monitor for wait/notify vs mutex contention
namespace {
struct WaitQueue {
    std::mutex mu;
    std::unordered_map<McjMonitor*, std::condition_variable*> map;
    std::condition_variable* get(McjMonitor* m) {
        std::lock_guard<std::mutex> lk(mu);
        auto& cv = map[m];
        if (!cv) cv = new std::condition_variable();
        return cv;
    }
    void erase(McjMonitor* m) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(m);
        if (it != map.end()) {
            delete it->second;
            map.erase(it);
        }
    }
};
WaitQueue& wait_queue() {
    static WaitQueue wq;
    return wq;
}
} // namespace

void mcj_object_wait(McjObj* obj, int64_t timeout_ms, int32_t nanos) {
    mcj_check_null(obj);
    if (timeout_ms < 0) mcj_throw_iae("timeout value is negative");
    if (nanos < 0 || nanos > 999999) mcj_throw_iae("nanosecond timeout value out of range");

    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state("current thread is not owner");

    std::thread::id self = std::this_thread::get_id();
    std::condition_variable* wcv = wait_queue().get(m);

    std::unique_lock<std::mutex> lk(m->mu);
    if (m->recursion_count == 0 || m->owner != self) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }

    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }

    uint32_t saved_count = m->recursion_count;
    m->recursion_count = 0;
    m->owner = std::thread::id{};
    m->cv.notify_one(); // release monitor for other threads

    mcj_rt_internal::thread_set_waiting_cv(wcv);
    if (timeout_ms == 0 && nanos == 0) {
        wcv->wait(lk);
    } else {
        auto dur = std::chrono::milliseconds(timeout_ms) + std::chrono::nanoseconds(nanos);
        wcv->wait_for(lk, dur);
    }
    mcj_rt_internal::thread_set_waiting_cv(nullptr);

    // Reacquire monitor with exact saved recursion depth
    m->cv.wait(lk, [&] { return m->recursion_count == 0; });
    m->owner = self;
    m->recursion_count = saved_count;

    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }
}

void mcj_object_notify(McjObj* obj) {
    mcj_check_null(obj);
    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state("current thread is not owner");
    std::lock_guard<std::mutex> lk(m->mu);
    if (m->recursion_count == 0 || m->owner != std::this_thread::get_id()) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
    wait_queue().get(m)->notify_one();
}

void mcj_object_notify_all(McjObj* obj) {
    mcj_check_null(obj);
    McjMonitor* m = obj->monitor.load(std::memory_order_acquire);
    if (!m) mcj_throw_illegal_monitor_state("current thread is not owner");
    std::lock_guard<std::mutex> lk(m->mu);
    if (m->recursion_count == 0 || m->owner != std::this_thread::get_id()) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
    wait_queue().get(m)->notify_all();
}

// ===========================================================================
// 3. Thread-Safe <clinit> Initialization (JVMS §5.5)
// ===========================================================================
namespace {
std::mutex& clinit_mu() {
    static std::mutex m;
    return m;
}
std::condition_variable& clinit_cv() {
    static std::condition_variable cv;
    return cv;
}
} // namespace

void mcj_clinit_exec_slow(McjClinitState* st, const McjClassInfo* cls, void (*body)()) {
    uint64_t tid = current_tid_u64();
    std::unique_lock<std::mutex> lk(clinit_mu());
    while (true) {
        int32_t cur = st->state.load(std::memory_order_acquire);
        if (cur == 2) return; // already initialized
        if (cur == 1) {
            if (st->owner_tid.load(std::memory_order_acquire) == tid) {
                return; // recursive init by same thread (JVMS §5.5 step 3)
            }
            clinit_cv().wait(lk, [&] { return st->state.load(std::memory_order_acquire) != 1; });
            continue;
        }
        if (cur == 3) {
            lk.unlock();
            std::string msg = "Could not initialize class ";
            msg += (cls && cls->dot_name) ? cls->dot_name : "<unknown>";
            mcj_throw_no_class_def(msg.c_str());
        }
        // Claim initialization
        st->owner_tid.store(tid, std::memory_order_release);
        st->state.store(1, std::memory_order_release);
        break;
    }
    lk.unlock();

    try {
        if (body) body();
    } catch (McjObj* ex) {
        {
            std::lock_guard<std::mutex> glk(clinit_mu());
            st->owner_tid.store(0, std::memory_order_release);
            st->state.store(3, std::memory_order_release);
        }
        clinit_cv().notify_all();
        if (ex && ex->klass && mcj_is_assignable_from(&MCJ_CLS_java_lang_Error, ex->klass)) {
            throw ex;
        }
        auto* eiie = mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_ExceptionInInitializerError, nullptr, ex);
        throw static_cast<McjObj*>(eiie);
    } catch (...) {
        {
            std::lock_guard<std::mutex> glk(clinit_mu());
            st->owner_tid.store(0, std::memory_order_release);
            st->state.store(3, std::memory_order_release);
        }
        clinit_cv().notify_all();
        throw;
    }

    {
        std::lock_guard<std::mutex> glk(clinit_mu());
        st->owner_tid.store(0, std::memory_order_release);
        st->state.store(2, std::memory_order_release);
    }
    clinit_cv().notify_all();
}

// ===========================================================================
// 4. Lightweight Thread-Local Stack Trace Frames
// ===========================================================================
McjStackFrame::McjStackFrame(const McjMethodMeta* m, const int32_t* pc)
    : meta(m), pc_ptr(pc), prev(tl_stack_top) {
    if (++tl_stack_depth > 4096) {
        --tl_stack_depth;
        mcj_throw_stack_overflow();
    }
    tl_stack_top = this;
}

McjStackFrame::~McjStackFrame() {
    tl_stack_top = prev;
    --tl_stack_depth;
}

static int32_t resolve_line_for_pc(const McjMethodMeta* meta, int32_t pc) {
    if (!meta || !meta->lines || meta->line_count == 0 || pc < 0) return -1;
    int32_t best = -1;
    for (uint32_t i = 0; i < meta->line_count; ++i) {
        if (static_cast<int32_t>(meta->lines[i].start_pc) <= pc) {
            best = static_cast<int32_t>(meta->lines[i].line);
        } else {
            break;
        }
    }
    return best;
}

// ===========================================================================
// 5. McjObj Default Methods
// ===========================================================================
McjObj::~McjObj() {
    McjMonitor* m = monitor.exchange(nullptr, std::memory_order_acq_rel);
    if (m) {
        wait_queue().erase(m);
        delete m;
    }
}

static uint32_t compute_identity_hash(McjObj* obj) {
    if (obj->identity_hash != 0) return obj->identity_hash;
    // Fast xorshift mix of pointer address (guaranteed non-zero)
    uint64_t x = reinterpret_cast<uintptr_t>(obj);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    uint32_t h = static_cast<uint32_t>(x & 0x7fffffffULL);
    if (h == 0) h = 1;
    obj->identity_hash = h;
    return h;
}

McjString* McjObj::j_toString() {
    if (klass && klass->hooks && klass->hooks->j_toString) {
        return static_cast<McjString*>(klass->hooks->j_toString(this));
    }
    const char* cname = (klass && klass->dot_name) ? klass->dot_name : "java.lang.Object";
    uint32_t h = static_cast<uint32_t>(j_hashCode());
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s@%x", cname, h);
    return mcj_str_from_utf8(buf);
}

bool McjObj::j_equals(McjObj* other) {
    if (klass && klass->hooks && klass->hooks->j_equals) {
        return klass->hooks->j_equals(this, other) != 0;
    }
    if (klass && klass->super_class && klass->super_class != &MCJ_CLS_java_lang_Object) {
        if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractSet, klass)) {
            return rt_AbstractSet_equals(this, other) != 0;
        }
        if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractMap, klass)) {
            return rt_AbstractMap_equals(this, other) != 0;
        }
    }
    return this == other;
}

int32_t McjObj::j_hashCode() {
    if (klass && klass->hooks && klass->hooks->j_hashCode) {
        return klass->hooks->j_hashCode(this);
    }
    if (klass && klass->super_class && klass->super_class != &MCJ_CLS_java_lang_Object) {
        if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractSet, klass)) {
            return rt_AbstractSet_hashCode(this);
        }
        if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractMap, klass)) {
            return rt_AbstractMap_hashCode(this);
        }
    }
    return static_cast<int32_t>(compute_identity_hash(this));
}

McjObj* McjObj::j_clone() {
    if (klass && klass->hooks && klass->hooks->j_clone) {
        return klass->hooks->j_clone(this);
    }
    if (!klass || !mcj_is_assignable_from(&MCJ_CLS_java_lang_Cloneable, klass)) {
        mcj_throw_clone_not_supported(klass ? klass->dot_name : nullptr);
    }
    if (klass->clone_fn) {
        return klass->clone_fn(this);
    }
    if (klass->hooks) {
        return mcjc_clone_subobj(this);
    }
    mcj_throw_clone_not_supported(klass->dot_name);
}

int32_t McjObj::j_compareTo(McjObj* other) {
    if (klass && klass->hooks && klass->hooks->j_compareTo) {
        return klass->hooks->j_compareTo(this, other);
    }
    mcj_throw_class_cast(klass, &MCJ_CLS_java_lang_Comparable);
}

int32_t McjObj::j_compare(McjObj* a, McjObj* b) {
    if (klass && klass->hooks && klass->hooks->j_compare) {
        return klass->hooks->j_compare(this, a, b);
    }
    mcj_throw_class_cast(klass, &MCJ_CLS_java_util_Comparator);
}

void McjObj::j_run() {
    if (klass && klass->hooks && klass->hooks->j_run) klass->hooks->j_run(this);
}
void McjObj::j_close() {
    if (klass && klass->hooks && klass->hooks->j_close) klass->hooks->j_close(this);
}

McjObj* McjObj::j_iterator() {
    if (klass && klass->hooks && klass->hooks->j_iterator) {
        return klass->hooks->j_iterator(this);
    }
    mcj_throw_uoe("iterator() not supported");
}

bool McjObj::j_hasNext() {
    if (klass && klass->hooks && klass->hooks->j_hasNext) {
        return klass->hooks->j_hasNext(this) != 0;
    }
    return false;
}

McjObj* McjObj::j_next() {
    if (klass && klass->hooks && klass->hooks->j_next) {
        return klass->hooks->j_next(this);
    }
    mcj_throw_nsee();
}

int32_t McjObj::j_charSequenceLength() {
    if (klass && klass->hooks && klass->hooks->j_charSequenceLength) {
        return klass->hooks->j_charSequenceLength(this);
    }
    McjString* s = j_toString();
    return s ? s->length() : 0;
}

uint16_t McjObj::j_charSequenceCharAt(int32_t idx) {
    if (klass && klass->hooks && klass->hooks->j_charSequenceCharAt) {
        return static_cast<uint16_t>(klass->hooks->j_charSequenceCharAt(this, idx) & 0xFFFF);
    }
    McjString* s = j_toString();
    return s ? s->j_charSequenceCharAt(idx) : 0;
}

McjObj* McjObj::j_apply(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_apply) return klass->hooks->j_apply(this, arg);
    mcj_throw_uoe("Function.apply not implemented");
}
McjObj* McjObj::j_biApply(McjObj* a, McjObj* b) {
    if (klass && klass->hooks && klass->hooks->j_biApply) return klass->hooks->j_biApply(this, a, b);
    mcj_throw_uoe("BiFunction.apply not implemented");
}
bool McjObj::j_test(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_test) return klass->hooks->j_test(this, arg) != 0;
    mcj_throw_uoe("Predicate.test not implemented");
}
void McjObj::j_accept(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_accept) { klass->hooks->j_accept(this, arg); return; }
    mcj_throw_uoe("Consumer.accept not implemented");
}
void McjObj::j_biAccept(McjObj* a, McjObj* b) {
    if (klass && klass->hooks && klass->hooks->j_biAccept) { klass->hooks->j_biAccept(this, a, b); return; }
    mcj_throw_uoe("BiConsumer.accept not implemented");
}
McjObj* McjObj::j_get() {
    if (klass && klass->hooks && klass->hooks->j_get) return klass->hooks->j_get(this);
    mcj_throw_uoe("Supplier.get not implemented");
}
void McjObj::mcj_trace(McjGcVisitor& /*v*/) {}

// ===========================================================================
// 6. Builtin McjClassInfo Definitions
// ===========================================================================
#define MCJ_DEFINE_CLASS_INFO(sym, cid, iname, dname, flgs, sup, ifaces, niface, comp, elem, dims, pkind, isz, cfn, nfn) \
    const McjClassInfo sym = {                                                                                         \
        cid, iname, dname, flgs, sup, ifaces, niface, comp, elem, dims, pkind, isz, cfn, nfn, nullptr, 0, nullptr, 0, \
        nullptr, nullptr                                                                                               \
    }

// Primitive types
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_Z, MCJ_CID_PRIM_Z, "Z", "boolean", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_BOOL, 1, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_B, MCJ_CID_PRIM_B, "B", "byte", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_BYTE, 1, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_C, MCJ_CID_PRIM_C, "C", "char", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_CHAR, 2, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_S, MCJ_CID_PRIM_S, "S", "short", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_SHORT, 2, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_I, MCJ_CID_PRIM_I, "I", "int", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_INT, 4, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_J, MCJ_CID_PRIM_J, "J", "long", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_LONG, 8, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_F, MCJ_CID_PRIM_F, "F", "float", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_FLOAT, 4, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_D, MCJ_CID_PRIM_D, "D", "double", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_DOUBLE, 8, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_PRIM_V, MCJ_CID_PRIM_V, "V", "void", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ABSTRACT | MCJ_CLS_PRIMITIVE, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_VOID, 0, nullptr, nullptr);

// Core Object & interfaces
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Object, MCJ_CID_OBJECT, "java/lang/Object", "java.lang.Object", MCJ_ACC_PUBLIC, nullptr, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Object);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Cloneable, MCJ_CID_CLONEABLE, "java/lang/Cloneable", "java.lang.Cloneable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Serializable, MCJ_CID_SERIALIZABLE, "java/io/Serializable", "java.io.Serializable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_CharSequence, MCJ_CID_CHARSEQUENCE, "java/lang/CharSequence", "java.lang.CharSequence", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Comparable, MCJ_CID_COMPARABLE, "java/lang/Comparable", "java.lang.Comparable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Iterable, MCJ_CID_ITERABLE, "java/lang/Iterable", "java.lang.Iterable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Runnable, MCJ_CID_RUNNABLE, "java/lang/Runnable", "java.lang.Runnable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_AutoCloseable, MCJ_CID_AUTOCLOSEABLE, "java/lang/AutoCloseable", "java.lang.AutoCloseable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfaceAutoCloseable[] = { &MCJ_CLS_java_lang_AutoCloseable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Closeable, MCJ_CID_CLOSEABLE, "java/io/Closeable", "java.io.Closeable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfaceAutoCloseable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Appendable, MCJ_CID_APPENDABLE, "java/lang/Appendable", "java.lang.Appendable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Flushable, MCJ_CID_FLUSHABLE, "java/io/Flushable", "java.io.Flushable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

static const McjClassInfo* const kArrayIfaces[] = { &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kSerIfaces[] = { &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kCmpSerIfaces[] = { &MCJ_CLS_java_lang_Comparable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kStrIfaces[] = { &MCJ_CLS_java_lang_CharSequence, &MCJ_CLS_java_lang_Comparable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kSbIfaces[] = { &MCJ_CLS_java_lang_CharSequence, &MCJ_CLS_java_lang_Appendable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kRunnableIfaces[] = { &MCJ_CLS_java_lang_Runnable };

// Core arrays
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_Z, MCJ_CID_ARR_Z, "[Z", "[Z", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_Z, &MCJ_CLS_PRIM_Z, 1, MCJ_PRIM_REF, sizeof(McjBoolArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_B, MCJ_CID_ARR_B, "[B", "[B", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_B, &MCJ_CLS_PRIM_B, 1, MCJ_PRIM_REF, sizeof(McjByteArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_C, MCJ_CID_ARR_C, "[C", "[C", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_C, &MCJ_CLS_PRIM_C, 1, MCJ_PRIM_REF, sizeof(McjCharArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_S, MCJ_CID_ARR_S, "[S", "[S", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_S, &MCJ_CLS_PRIM_S, 1, MCJ_PRIM_REF, sizeof(McjShortArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_I, MCJ_CID_ARR_I, "[I", "[I", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_I, &MCJ_CLS_PRIM_I, 1, MCJ_PRIM_REF, sizeof(McjIntArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_J, MCJ_CID_ARR_J, "[J", "[J", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_J, &MCJ_CLS_PRIM_J, 1, MCJ_PRIM_REF, sizeof(McjLongArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_F, MCJ_CID_ARR_F, "[F", "[F", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_F, &MCJ_CLS_PRIM_F, 1, MCJ_PRIM_REF, sizeof(McjFloatArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_D, MCJ_CID_ARR_D, "[D", "[D", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_PRIM_D, &MCJ_CLS_PRIM_D, 1, MCJ_PRIM_REF, sizeof(McjDoubleArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_OBJECT, MCJ_CID_ARR_OBJECT, "[Ljava/lang/Object;", "[Ljava.lang.Object;", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_java_lang_Object, &MCJ_CLS_java_lang_Object, 1, MCJ_PRIM_REF, sizeof(McjObjArray), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_ARR_STRING, MCJ_CID_ARR_STRING, "[Ljava/lang/String;", "[Ljava.lang.String;", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, &MCJ_CLS_java_lang_String, &MCJ_CLS_java_lang_String, 1, MCJ_PRIM_REF, sizeof(McjObjArray), nullptr, nullptr);

// Core java.lang classes
static const McjClassInfo* const kIfClass[] = { &MCJ_CLS_java_io_Serializable, &MCJ_CLS_java_lang_reflect_Type };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Class, MCJ_CID_CLASS, "java/lang/Class", "java.lang.Class", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfClass, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjClass), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_String, MCJ_CID_STRING, "java/lang/String", "java.lang.String", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kStrIfaces, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjString), nullptr, mcj_new_String);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_StringBuilder, MCJ_CID_STRINGBUILDER, "java/lang/StringBuilder", "java.lang.StringBuilder", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSbIfaces, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjStringBuilder), nullptr, mcj_new_StringBuilder);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_StringBuffer, MCJ_CID_STRINGBUFFER, "java/lang/StringBuffer", "java.lang.StringBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSbIfaces, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjStringBuffer), nullptr, mcj_new_StringBuffer);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Enum, MCJ_CID_ENUM, "java/lang/Enum", "java.lang.Enum", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Number, MCJ_CID_NUMBER, "java/lang/Number", "java.lang.Number", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Boolean, MCJ_CID_BOOLEAN, "java/lang/Boolean", "java.lang.Boolean", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxBool), nullptr, mcj_new_Boolean);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Byte, MCJ_CID_BYTE, "java/lang/Byte", "java.lang.Byte", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxByte), nullptr, mcj_new_Byte);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Character, MCJ_CID_CHARACTER, "java/lang/Character", "java.lang.Character", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxChar), nullptr, mcj_new_Character);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Short, MCJ_CID_SHORT, "java/lang/Short", "java.lang.Short", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxShort), nullptr, mcj_new_Short);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Integer, MCJ_CID_INTEGER, "java/lang/Integer", "java.lang.Integer", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxInt), nullptr, mcj_new_Integer);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Long, MCJ_CID_LONG, "java/lang/Long", "java.lang.Long", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxLong), nullptr, mcj_new_Long);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Float, MCJ_CID_FLOAT, "java/lang/Float", "java.lang.Float", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxFloat), nullptr, mcj_new_Float);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Double, MCJ_CID_DOUBLE, "java/lang/Double", "java.lang.Double", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjBoxDouble), nullptr, mcj_new_Double);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Void, MCJ_CID_VOID, "java/lang/Void", "java.lang.Void", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_StackTraceElement, MCJ_CID_STACK_TRACE_ELEMENT, "java/lang/StackTraceElement", "java.lang.StackTraceElement", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_StackTraceElement);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_System, MCJ_CID_SYSTEM, "java/lang/System", "java.lang.System", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Runtime, MCJ_CID_RUNTIME, "java/lang/Runtime", "java.lang.Runtime", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Math, MCJ_CID_MATH, "java/lang/Math", "java.lang.Math", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_StrictMath, MCJ_CID_STRICT_MATH, "java/lang/StrictMath", "java.lang.StrictMath", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Thread, MCJ_CID_THREAD, "java/lang/Thread", "java.lang.Thread", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kRunnableIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThread), nullptr, mcj_new_Thread);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ThreadLocal, MCJ_CID_THREAD_LOCAL, "java/lang/ThreadLocal", "java.lang.ThreadLocal", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ThreadLocal);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ClassLoader, MCJ_CID_CLASS_LOADER, "java/lang/ClassLoader", "java.lang.ClassLoader", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Record, MCJ_CID_RECORD, "java/lang/Record", "java.lang.Record", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_runtime_ObjectMethods, MCJ_CID_OBJECT_METHODS, "java/lang/runtime/ObjectMethods", "java.lang.runtime.ObjectMethods", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// Throwable hierarchy
#define MCJ_DEF_EX(sym, cid, iname, dname, sup, fn) \
    MCJ_DEFINE_CLASS_INFO(sym, cid, iname, dname, MCJ_ACC_PUBLIC, &sup, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, fn)

MCJ_DEF_EX(MCJ_CLS_java_lang_Throwable, MCJ_CID_THROWABLE, "java/lang/Throwable", "java.lang.Throwable", MCJ_CLS_java_lang_Object, mcj_new_Throwable);
MCJ_DEF_EX(MCJ_CLS_java_lang_Error, MCJ_CID_ERROR, "java/lang/Error", "java.lang.Error", MCJ_CLS_java_lang_Throwable, mcj_new_Error);
MCJ_DEF_EX(MCJ_CLS_java_lang_AssertionError, MCJ_CID_ASSERTION_ERROR, "java/lang/AssertionError", "java.lang.AssertionError", MCJ_CLS_java_lang_Error, mcj_new_AssertionError);
MCJ_DEF_EX(MCJ_CLS_java_lang_VirtualMachineError, MCJ_CID_VIRTUAL_MACHINE_ERROR, "java/lang/VirtualMachineError", "java.lang.VirtualMachineError", MCJ_CLS_java_lang_Error, mcj_new_VirtualMachineError);
MCJ_DEF_EX(MCJ_CLS_java_lang_StackOverflowError, MCJ_CID_STACK_OVERFLOW_ERROR, "java/lang/StackOverflowError", "java.lang.StackOverflowError", MCJ_CLS_java_lang_VirtualMachineError, mcj_new_StackOverflowError);
MCJ_DEF_EX(MCJ_CLS_java_lang_OutOfMemoryError, MCJ_CID_OUT_OF_MEMORY_ERROR, "java/lang/OutOfMemoryError", "java.lang.OutOfMemoryError", MCJ_CLS_java_lang_VirtualMachineError, mcj_new_OutOfMemoryError);
MCJ_DEF_EX(MCJ_CLS_java_lang_LinkageError, MCJ_CID_LINKAGE_ERROR, "java/lang/LinkageError", "java.lang.LinkageError", MCJ_CLS_java_lang_Error, mcj_new_LinkageError);
MCJ_DEF_EX(MCJ_CLS_java_lang_NoClassDefFoundError, MCJ_CID_NO_CLASS_DEF_FOUND_ERROR, "java/lang/NoClassDefFoundError", "java.lang.NoClassDefFoundError", MCJ_CLS_java_lang_LinkageError, mcj_new_NoClassDefFoundError);
MCJ_DEF_EX(MCJ_CLS_java_lang_IncompatibleClassChangeError, MCJ_CID_INCOMPATIBLE_CLASS_CHANGE_ERROR, "java/lang/IncompatibleClassChangeError", "java.lang.IncompatibleClassChangeError", MCJ_CLS_java_lang_LinkageError, mcj_new_IncompatibleClassChangeError);
MCJ_DEF_EX(MCJ_CLS_java_lang_NoSuchMethodError, MCJ_CID_NO_SUCH_METHOD_ERROR, "java/lang/NoSuchMethodError", "java.lang.NoSuchMethodError", MCJ_CLS_java_lang_IncompatibleClassChangeError, mcj_new_NoSuchMethodError);
MCJ_DEF_EX(MCJ_CLS_java_lang_NoSuchFieldError, MCJ_CID_NO_SUCH_FIELD_ERROR, "java/lang/NoSuchFieldError", "java.lang.NoSuchFieldError", MCJ_CLS_java_lang_IncompatibleClassChangeError, mcj_new_NoSuchFieldError);
MCJ_DEF_EX(MCJ_CLS_java_lang_AbstractMethodError, MCJ_CID_ABSTRACT_METHOD_ERROR, "java/lang/AbstractMethodError", "java.lang.AbstractMethodError", MCJ_CLS_java_lang_IncompatibleClassChangeError, mcj_new_AbstractMethodError);
MCJ_DEF_EX(MCJ_CLS_java_lang_ExceptionInInitializerError, MCJ_CID_EXCEPTION_IN_INITIALIZER_ERROR, "java/lang/ExceptionInInitializerError", "java.lang.ExceptionInInitializerError", MCJ_CLS_java_lang_LinkageError, mcj_new_ExceptionInInitializerError);
MCJ_DEF_EX(MCJ_CLS_java_lang_UnsatisfiedLinkError, MCJ_CID_UNSATISFIED_LINK_ERROR, "java/lang/UnsatisfiedLinkError", "java.lang.UnsatisfiedLinkError", MCJ_CLS_java_lang_LinkageError, mcj_new_UnsatisfiedLinkError);
MCJ_DEF_EX(MCJ_CLS_java_lang_VerifyError, MCJ_CID_VERIFY_ERROR, "java/lang/VerifyError", "java.lang.VerifyError", MCJ_CLS_java_lang_LinkageError, mcj_new_VerifyError);
MCJ_DEF_EX(MCJ_CLS_java_lang_BootstrapMethodError, MCJ_CID_BOOTSTRAP_METHOD_ERROR, "java/lang/BootstrapMethodError", "java.lang.BootstrapMethodError", MCJ_CLS_java_lang_LinkageError, mcj_new_BootstrapMethodError);
MCJ_DEF_EX(MCJ_CLS_java_lang_ClassFormatError, MCJ_CID_CLASS_FORMAT_ERROR, "java/lang/ClassFormatError", "java.lang.ClassFormatError", MCJ_CLS_java_lang_LinkageError, mcj_new_ClassFormatError);
MCJ_DEF_EX(MCJ_CLS_java_lang_IllegalAccessError, MCJ_CID_ILLEGAL_ACCESS_ERROR, "java/lang/IllegalAccessError", "java.lang.IllegalAccessError", MCJ_CLS_java_lang_IncompatibleClassChangeError, mcj_new_IllegalAccessError);
MCJ_DEF_EX(MCJ_CLS_java_lang_InstantiationError, MCJ_CID_INSTANTIATION_ERROR, "java/lang/InstantiationError", "java.lang.InstantiationError", MCJ_CLS_java_lang_IncompatibleClassChangeError, mcj_new_InstantiationError);

MCJ_DEF_EX(MCJ_CLS_java_lang_Exception, MCJ_CID_EXCEPTION, "java/lang/Exception", "java.lang.Exception", MCJ_CLS_java_lang_Throwable, mcj_new_Exception);
MCJ_DEF_EX(MCJ_CLS_java_lang_RuntimeException, MCJ_CID_RUNTIME_EXCEPTION, "java/lang/RuntimeException", "java.lang.RuntimeException", MCJ_CLS_java_lang_Exception, mcj_new_RuntimeException);
MCJ_DEF_EX(MCJ_CLS_java_lang_NullPointerException, MCJ_CID_NULL_POINTER_EXCEPTION, "java/lang/NullPointerException", "java.lang.NullPointerException", MCJ_CLS_java_lang_RuntimeException, mcj_new_NullPointerException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ArithmeticException, MCJ_CID_ARITHMETIC_EXCEPTION, "java/lang/ArithmeticException", "java.lang.ArithmeticException", MCJ_CLS_java_lang_RuntimeException, mcj_new_ArithmeticException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ClassCastException, MCJ_CID_CLASS_CAST_EXCEPTION, "java/lang/ClassCastException", "java.lang.ClassCastException", MCJ_CLS_java_lang_RuntimeException, mcj_new_ClassCastException);
MCJ_DEF_EX(MCJ_CLS_java_lang_IndexOutOfBoundsException, MCJ_CID_INDEX_OUT_OF_BOUNDS_EXCEPTION, "java/lang/IndexOutOfBoundsException", "java.lang.IndexOutOfBoundsException", MCJ_CLS_java_lang_RuntimeException, mcj_new_IndexOutOfBoundsException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ArrayIndexOutOfBoundsException, MCJ_CID_ARRAY_INDEX_OUT_OF_BOUNDS_EXCEPTION, "java/lang/ArrayIndexOutOfBoundsException", "java.lang.ArrayIndexOutOfBoundsException", MCJ_CLS_java_lang_IndexOutOfBoundsException, mcj_new_ArrayIndexOutOfBoundsException);
MCJ_DEF_EX(MCJ_CLS_java_lang_StringIndexOutOfBoundsException, MCJ_CID_STRING_INDEX_OUT_OF_BOUNDS_EXCEPTION, "java/lang/StringIndexOutOfBoundsException", "java.lang.StringIndexOutOfBoundsException", MCJ_CLS_java_lang_IndexOutOfBoundsException, mcj_new_StringIndexOutOfBoundsException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ArrayStoreException, MCJ_CID_ARRAY_STORE_EXCEPTION, "java/lang/ArrayStoreException", "java.lang.ArrayStoreException", MCJ_CLS_java_lang_RuntimeException, mcj_new_ArrayStoreException);
MCJ_DEF_EX(MCJ_CLS_java_lang_NegativeArraySizeException, MCJ_CID_NEGATIVE_ARRAY_SIZE_EXCEPTION, "java/lang/NegativeArraySizeException", "java.lang.NegativeArraySizeException", MCJ_CLS_java_lang_RuntimeException, mcj_new_NegativeArraySizeException);
MCJ_DEF_EX(MCJ_CLS_java_lang_IllegalArgumentException, MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, "java/lang/IllegalArgumentException", "java.lang.IllegalArgumentException", MCJ_CLS_java_lang_RuntimeException, mcj_new_IllegalArgumentException);
MCJ_DEF_EX(MCJ_CLS_java_lang_NumberFormatException, MCJ_CID_NUMBER_FORMAT_EXCEPTION, "java/lang/NumberFormatException", "java.lang.NumberFormatException", MCJ_CLS_java_lang_IllegalArgumentException, mcj_new_NumberFormatException);
MCJ_DEF_EX(MCJ_CLS_java_lang_IllegalStateException, MCJ_CID_ILLEGAL_STATE_EXCEPTION, "java/lang/IllegalStateException", "java.lang.IllegalStateException", MCJ_CLS_java_lang_RuntimeException, mcj_new_IllegalStateException);
MCJ_DEF_EX(MCJ_CLS_java_lang_UnsupportedOperationException, MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, "java/lang/UnsupportedOperationException", "java.lang.UnsupportedOperationException", MCJ_CLS_java_lang_RuntimeException, mcj_new_UnsupportedOperationException);
MCJ_DEF_EX(MCJ_CLS_java_util_ConcurrentModificationException, MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, "java/util/ConcurrentModificationException", "java.util.ConcurrentModificationException", MCJ_CLS_java_lang_RuntimeException, mcj_new_ConcurrentModificationException);
MCJ_DEF_EX(MCJ_CLS_java_util_NoSuchElementException, MCJ_CID_NO_SUCH_ELEMENT_EXCEPTION, "java/util/NoSuchElementException", "java.util.NoSuchElementException", MCJ_CLS_java_lang_RuntimeException, mcj_new_NoSuchElementException);
MCJ_DEF_EX(MCJ_CLS_java_lang_SecurityException, MCJ_CID_SECURITY_EXCEPTION, "java/lang/SecurityException", "java.lang.SecurityException", MCJ_CLS_java_lang_RuntimeException, mcj_new_SecurityException);
MCJ_DEF_EX(MCJ_CLS_java_lang_IllegalMonitorStateException, MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION, "java/lang/IllegalMonitorStateException", "java.lang.IllegalMonitorStateException", MCJ_CLS_java_lang_RuntimeException, mcj_new_IllegalMonitorStateException);
MCJ_DEF_EX(MCJ_CLS_java_util_regex_PatternSyntaxException, MCJ_CID_PATTERN_SYNTAX_EXCEPTION, "java/util/regex/PatternSyntaxException", "java.util.regex.PatternSyntaxException", MCJ_CLS_java_lang_IllegalArgumentException, mcj_new_PatternSyntaxException);
MCJ_DEF_EX(MCJ_CLS_java_nio_BufferOverflowException, MCJ_CID_BUFFER_OVERFLOW_EXCEPTION, "java/nio/BufferOverflowException", "java.nio.BufferOverflowException", MCJ_CLS_java_lang_RuntimeException, mcj_new_BufferOverflowException);
MCJ_DEF_EX(MCJ_CLS_java_nio_BufferUnderflowException, MCJ_CID_BUFFER_UNDERFLOW_EXCEPTION, "java/nio/BufferUnderflowException", "java.nio.BufferUnderflowException", MCJ_CLS_java_lang_RuntimeException, mcj_new_BufferUnderflowException);
MCJ_DEF_EX(MCJ_CLS_java_nio_ReadOnlyBufferException, MCJ_CID_READ_ONLY_BUFFER_EXCEPTION, "java/nio/ReadOnlyBufferException", "java.nio.ReadOnlyBufferException", MCJ_CLS_java_lang_UnsupportedOperationException, mcj_new_ReadOnlyBufferException);
MCJ_DEF_EX(MCJ_CLS_java_util_concurrent_CompletionException, MCJ_CID_COMPLETION_EXCEPTION, "java/util/concurrent/CompletionException", "java.util.concurrent.CompletionException", MCJ_CLS_java_lang_RuntimeException, mcj_new_CompletionException);
MCJ_DEF_EX(MCJ_CLS_java_nio_charset_IllegalCharsetNameException, MCJ_CID_ILLEGAL_CHARSET_NAME_EXCEPTION, "java/nio/charset/IllegalCharsetNameException", "java.nio.charset.IllegalCharsetNameException", MCJ_CLS_java_lang_IllegalArgumentException, mcj_new_IllegalCharsetNameException);
MCJ_DEF_EX(MCJ_CLS_java_nio_charset_UnsupportedCharsetException, MCJ_CID_UNSUPPORTED_CHARSET_EXCEPTION, "java/nio/charset/UnsupportedCharsetException", "java.nio.charset.UnsupportedCharsetException", MCJ_CLS_java_lang_IllegalArgumentException, mcj_new_UnsupportedCharsetException);

MCJ_DEF_EX(MCJ_CLS_java_lang_InterruptedException, MCJ_CID_INTERRUPTED_EXCEPTION, "java/lang/InterruptedException", "java.lang.InterruptedException", MCJ_CLS_java_lang_Exception, mcj_new_InterruptedException);
MCJ_DEF_EX(MCJ_CLS_java_lang_CloneNotSupportedException, MCJ_CID_CLONE_NOT_SUPPORTED_EXCEPTION, "java/lang/CloneNotSupportedException", "java.lang.CloneNotSupportedException", MCJ_CLS_java_lang_Exception, mcj_new_CloneNotSupportedException);
MCJ_DEF_EX(MCJ_CLS_java_io_IOException, MCJ_CID_IO_EXCEPTION, "java/io/IOException", "java.io.IOException", MCJ_CLS_java_lang_Exception, mcj_new_IOException);
MCJ_DEF_EX(MCJ_CLS_java_io_FileNotFoundException, MCJ_CID_FILE_NOT_FOUND_EXCEPTION, "java/io/FileNotFoundException", "java.io.FileNotFoundException", MCJ_CLS_java_io_IOException, mcj_new_FileNotFoundException);
MCJ_DEF_EX(MCJ_CLS_java_io_EOFException, MCJ_CID_EOF_EXCEPTION, "java/io/EOFException", "java.io.EOFException", MCJ_CLS_java_io_IOException, mcj_new_EOFException);
MCJ_DEF_EX(MCJ_CLS_java_io_UnsupportedEncodingException, MCJ_CID_UNSUPPORTED_ENCODING_EXCEPTION, "java/io/UnsupportedEncodingException", "java.io.UnsupportedEncodingException", MCJ_CLS_java_io_IOException, mcj_new_UnsupportedEncodingException);
MCJ_DEF_EX(MCJ_CLS_java_util_zip_ZipException, MCJ_CID_ZIP_EXCEPTION, "java/util/zip/ZipException", "java.util.zip.ZipException", MCJ_CLS_java_io_IOException, mcj_new_ZipException);
MCJ_DEF_EX(MCJ_CLS_java_util_zip_DataFormatException, MCJ_CID_DATA_FORMAT_EXCEPTION, "java/util/zip/DataFormatException", "java.util.zip.DataFormatException", MCJ_CLS_java_lang_Exception, mcj_new_DataFormatException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ReflectiveOperationException, MCJ_CID_REFLECTIVE_OPERATION_EXCEPTION, "java/lang/ReflectiveOperationException", "java.lang.ReflectiveOperationException", MCJ_CLS_java_lang_Exception, mcj_new_ReflectiveOperationException);
MCJ_DEF_EX(MCJ_CLS_java_lang_ClassNotFoundException, MCJ_CID_CLASS_NOT_FOUND_EXCEPTION, "java/lang/ClassNotFoundException", "java.lang.ClassNotFoundException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_ClassNotFoundException);
MCJ_DEF_EX(MCJ_CLS_java_lang_NoSuchMethodException, MCJ_CID_NO_SUCH_METHOD_EXCEPTION, "java/lang/NoSuchMethodException", "java.lang.NoSuchMethodException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_NoSuchMethodException);
MCJ_DEF_EX(MCJ_CLS_java_lang_NoSuchFieldException, MCJ_CID_NO_SUCH_FIELD_EXCEPTION, "java/lang/NoSuchFieldException", "java.lang.NoSuchFieldException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_NoSuchFieldException);
MCJ_DEF_EX(MCJ_CLS_java_lang_IllegalAccessException, MCJ_CID_ILLEGAL_ACCESS_EXCEPTION, "java/lang/IllegalAccessException", "java.lang.IllegalAccessException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_IllegalAccessException);
MCJ_DEF_EX(MCJ_CLS_java_lang_InstantiationException, MCJ_CID_INSTANTIATION_EXCEPTION, "java/lang/InstantiationException", "java.lang.InstantiationException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_InstantiationException);
MCJ_DEF_EX(MCJ_CLS_java_lang_reflect_InvocationTargetException, MCJ_CID_INVOCATION_TARGET_EXCEPTION, "java/lang/reflect/InvocationTargetException", "java.lang.reflect.InvocationTargetException", MCJ_CLS_java_lang_ReflectiveOperationException, mcj_new_InvocationTargetException);
MCJ_DEF_EX(MCJ_CLS_java_util_concurrent_ExecutionException, MCJ_CID_EXECUTION_EXCEPTION, "java/util/concurrent/ExecutionException", "java.util.concurrent.ExecutionException", MCJ_CLS_java_lang_Exception, mcj_new_ExecutionException);
MCJ_DEF_EX(MCJ_CLS_java_util_concurrent_TimeoutException, MCJ_CID_TIMEOUT_EXCEPTION, "java/util/concurrent/TimeoutException", "java.util.concurrent.TimeoutException", MCJ_CLS_java_lang_Exception, mcj_new_TimeoutException);
MCJ_DEF_EX(MCJ_CLS_java_nio_file_NoSuchFileException, MCJ_CID_NO_SUCH_FILE_EXCEPTION, "java/nio/file/NoSuchFileException", "java.nio.file.NoSuchFileException", MCJ_CLS_java_nio_file_FileSystemException, mcj_new_NoSuchFileException);
#undef MCJ_DEF_EX

// Collections & Util interfaces/classes
static const McjClassInfo* const kIfIterable[] = { &MCJ_CLS_java_lang_Iterable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Collection, MCJ_CID_COLLECTION, "java/util/Collection", "java.util.Collection", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfIterable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfCollection[] = { &MCJ_CLS_java_util_Collection };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_List, MCJ_CID_LIST, "java/util/List", "java.util.List", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Set, MCJ_CID_SET, "java/util/Set", "java.util.Set", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfSet[] = { &MCJ_CLS_java_util_Set };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_SortedSet, MCJ_CID_SORTED_SET, "java/util/SortedSet", "java.util.SortedSet", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSet, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfSortedSet[] = { &MCJ_CLS_java_util_SortedSet };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_NavigableSet, MCJ_CID_NAVIGABLE_SET, "java/util/NavigableSet", "java.util.NavigableSet", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSortedSet, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Queue, MCJ_CID_QUEUE, "java/util/Queue", "java.util.Queue", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfQueue[] = { &MCJ_CLS_java_util_Queue };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Deque, MCJ_CID_DEQUE, "java/util/Deque", "java.util.Deque", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Map, MCJ_CID_MAP, "java/util/Map", "java.util.Map", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfMap[] = { &MCJ_CLS_java_util_Map };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_SortedMap, MCJ_CID_SORTED_MAP, "java/util/SortedMap", "java.util.SortedMap", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfSortedMap[] = { &MCJ_CLS_java_util_SortedMap };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_NavigableMap, MCJ_CID_NAVIGABLE_MAP, "java/util/NavigableMap", "java.util.NavigableMap", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSortedMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Map_Entry, MCJ_CID_MAP_ENTRY, "java/util/Map$Entry", "java.util.Map$Entry", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Iterator, MCJ_CID_ITERATOR, "java/util/Iterator", "java.util.Iterator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfIterator[] = { &MCJ_CLS_java_util_Iterator };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ListIterator, MCJ_CID_LIST_ITERATOR, "java/util/ListIterator", "java.util.ListIterator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfIterator, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Comparator, MCJ_CID_COMPARATOR, "java/util/Comparator", "java.util.Comparator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_RandomAccess, MCJ_CID_RANDOM_ACCESS, "java/util/RandomAccess", "java.util.RandomAccess", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

static const McjClassInfo* const kIfArrayList[] = { &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_RandomAccess, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfLinkedList[] = { &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_Deque, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfArrayDeque[] = { &MCJ_CLS_java_util_Deque, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfHashMap[] = { &MCJ_CLS_java_util_Map, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfTreeMap[] = { &MCJ_CLS_java_util_NavigableMap, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfHashSet[] = { &MCJ_CLS_java_util_Set, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfTreeSet[] = { &MCJ_CLS_java_util_NavigableSet, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfMapEntry[] = { &MCJ_CLS_java_util_Map_Entry, &MCJ_CLS_java_io_Serializable };

MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ArrayList, MCJ_CID_ARRAYLIST, "java/util/ArrayList", "java.util.ArrayList", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ArrayList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedList, MCJ_CID_LINKEDLIST, "java/util/LinkedList", "java.util.LinkedList", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfLinkedList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_LinkedList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ArrayDeque, MCJ_CID_ARRAYDEQUE, "java/util/ArrayDeque", "java.util.ArrayDeque", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfArrayDeque, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ArrayDeque);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Vector, MCJ_CID_VECTOR, "java/util/Vector", "java.util.Vector", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_Vector);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Stack, MCJ_CID_STACK, "java/util/Stack", "java.util.Stack", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_Vector, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_Stack);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_PriorityQueue, MCJ_CID_PRIORITYQUEUE, "java/util/PriorityQueue", "java.util.PriorityQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_PriorityQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_HashMap, MCJ_CID_HASHMAP, "java/util/HashMap", "java.util.HashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_HashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedHashMap, MCJ_CID_LINKEDHASHMAP, "java/util/LinkedHashMap", "java.util.LinkedHashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_HashMap, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_LinkedHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_TreeMap, MCJ_CID_TREEMAP, "java/util/TreeMap", "java.util.TreeMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfTreeMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_TreeMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Hashtable, MCJ_CID_HASHTABLE, "java/util/Hashtable", "java.util.Hashtable", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_Hashtable);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Properties, MCJ_CID_PROPERTIES, "java/util/Properties", "java.util.Properties", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_Hashtable, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_Properties);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_IdentityHashMap, MCJ_CID_IDENTITYHASHMAP, "java/util/IdentityHashMap", "java.util.IdentityHashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_IdentityHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_WeakHashMap, MCJ_CID_WEAKHASHMAP, "java/util/WeakHashMap", "java.util.WeakHashMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfHashMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_WeakHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_HashSet, MCJ_CID_HASHSET, "java/util/HashSet", "java.util.HashSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfHashSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_HashSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedHashSet, MCJ_CID_LINKEDHASHSET, "java/util/LinkedHashSet", "java.util.LinkedHashSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_HashSet, kIfHashSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_LinkedHashSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_TreeSet, MCJ_CID_TREESET, "java/util/TreeSet", "java.util.TreeSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfTreeSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_TreeSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractMap_SimpleEntry, MCJ_CID_MAP_SIMPLE_ENTRY, "java/util/AbstractMap$SimpleEntry", "java.util.AbstractMap$SimpleEntry", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfMapEntry, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_SimpleEntry);

MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Collections, MCJ_CID_COLLECTIONS, "java/util/Collections", "java.util.Collections", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Arrays, MCJ_CID_ARRAYS, "java/util/Arrays", "java.util.Arrays", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Objects, MCJ_CID_OBJECTS, "java/util/Objects", "java.util.Objects", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Optional, MCJ_CID_OPTIONAL, "java/util/Optional", "java.util.Optional", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_OptionalInt, MCJ_CID_OPTIONAL_INT, "java/util/OptionalInt", "java.util.OptionalInt", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_OptionalLong, MCJ_CID_OPTIONAL_LONG, "java/util/OptionalLong", "java.util.OptionalLong", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_OptionalDouble, MCJ_CID_OPTIONAL_DOUBLE, "java/util/OptionalDouble", "java.util.OptionalDouble", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Random, MCJ_CID_RANDOM, "java/util/Random", "java.util.Random", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRandom), nullptr, mcj_new_Random);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_BitSet, MCJ_CID_BITSET, "java/util/BitSet", "java.util.BitSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_BitSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_StringTokenizer, MCJ_CID_STRING_TOKENIZER, "java/util/StringTokenizer", "java.util.StringTokenizer", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_StringTokenizer);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_StringJoiner, MCJ_CID_STRING_JOINER, "java/util/StringJoiner", "java.util.StringJoiner", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_StringJoiner);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_UUID, MCJ_CID_UUID, "java/util/UUID", "java.util.UUID", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_UUID);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Base64, MCJ_CID_BASE64, "java/util/Base64", "java.util.Base64", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Base64_Encoder, MCJ_CID_BASE64_ENCODER, "java/util/Base64$Encoder", "java.util.Base64$Encoder", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Base64_Decoder, MCJ_CID_BASE64_DECODER, "java/util/Base64$Decoder", "java.util.Base64$Decoder", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_regex_Pattern, MCJ_CID_PATTERN, "java/util/regex/Pattern", "java.util.regex.Pattern", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
static const McjClassInfo* const kIfMatchResult[] = { &MCJ_CLS_java_util_regex_MatchResult };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_regex_Matcher, MCJ_CID_MATCHER, "java/util/regex/Matcher", "java.util.regex.Matcher", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfMatchResult, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Scanner, MCJ_CID_SCANNER, "java/util/Scanner", "java.util.Scanner", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfIterator, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Scanner);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Date, MCJ_CID_DATE, "java/util/Date", "java.util.Date", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Date);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Locale, MCJ_CID_LOCALE, "java/util/Locale", "java.util.Locale", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Locale);

// java.util.function
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_Function, MCJ_CID_FUNCTION, "java/util/function/Function", "java.util.function.Function", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_BiFunction, MCJ_CID_BIFUNCTION, "java/util/function/BiFunction", "java.util.function.BiFunction", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_Predicate, MCJ_CID_PREDICATE, "java/util/function/Predicate", "java.util.function.Predicate", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_Consumer, MCJ_CID_CONSUMER, "java/util/function/Consumer", "java.util.function.Consumer", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_BiConsumer, MCJ_CID_BICONSUMER, "java/util/function/BiConsumer", "java.util.function.BiConsumer", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_Supplier, MCJ_CID_SUPPLIER, "java/util/function/Supplier", "java.util.function.Supplier", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfFunc[] = { &MCJ_CLS_java_util_function_Function };
static const McjClassInfo* const kIfBiFunc[] = { &MCJ_CLS_java_util_function_BiFunction };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_UnaryOperator, MCJ_CID_UNARY_OPERATOR, "java/util/function/UnaryOperator", "java.util.function.UnaryOperator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfFunc, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_function_BinaryOperator, MCJ_CID_BINARY_OPERATOR, "java/util/function/BinaryOperator", "java.util.function.BinaryOperator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfBiFunc, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// I/O & NIO
static const McjClassInfo* const kIfCloseable[] = { &MCJ_CLS_java_io_Closeable };
static const McjClassInfo* const kIfOS[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_io_Flushable };
static const McjClassInfo* const kIfWriter[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_io_Flushable, &MCJ_CLS_java_lang_Appendable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_InputStream, MCJ_CID_INPUTSTREAM, "java/io/InputStream", "java.io.InputStream", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjInputStream), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_OutputStream, MCJ_CID_OUTPUTSTREAM, "java/io/OutputStream", "java.io.OutputStream", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfOS, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjOutputStream), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ByteArrayInputStream, MCJ_CID_BYTEARRAY_INPUTSTREAM, "java/io/ByteArrayInputStream", "java.io.ByteArrayInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjInputStream), nullptr, mcj_new_ByteArrayInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ByteArrayOutputStream, MCJ_CID_BYTEARRAY_OUTPUTSTREAM, "java/io/ByteArrayOutputStream", "java.io.ByteArrayOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjOutputStream), nullptr, mcj_new_ByteArrayOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileInputStream, MCJ_CID_FILE_INPUTSTREAM, "java/io/FileInputStream", "java.io.FileInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjInputStream), nullptr, mcj_new_FileInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileOutputStream, MCJ_CID_FILE_OUTPUTSTREAM, "java/io/FileOutputStream", "java.io.FileOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjOutputStream), nullptr, mcj_new_FileOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FilterInputStream, MCJ_CID_FILTER_INPUTSTREAM, "java/io/FilterInputStream", "java.io.FilterInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_FilterInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FilterOutputStream, MCJ_CID_FILTER_OUTPUTSTREAM, "java/io/FilterOutputStream", "java.io.FilterOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_FilterOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedInputStream, MCJ_CID_BUFFERED_INPUTSTREAM, "java/io/BufferedInputStream", "java.io.BufferedInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_BufferedInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedOutputStream, MCJ_CID_BUFFERED_OUTPUTSTREAM, "java/io/BufferedOutputStream", "java.io.BufferedOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_BufferedOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_DataInputStream, MCJ_CID_DATA_INPUTSTREAM, "java/io/DataInputStream", "java.io.DataInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_DataInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_DataOutputStream, MCJ_CID_DATA_OUTPUTSTREAM, "java/io/DataOutputStream", "java.io.DataOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_DataOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_PrintStream, MCJ_CID_PRINTSTREAM, "java/io/PrintStream", "java.io.PrintStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, kIfWriter, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjPrintStream), nullptr, mcj_new_PrintStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Reader, MCJ_CID_READER, "java/io/Reader", "java.io.Reader", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Writer, MCJ_CID_WRITER, "java/io/Writer", "java.io.Writer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfWriter, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_InputStreamReader, MCJ_CID_INPUTSTREAM_READER, "java/io/InputStreamReader", "java.io.InputStreamReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Reader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_InputStreamReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_OutputStreamWriter, MCJ_CID_OUTPUTSTREAM_WRITER, "java/io/OutputStreamWriter", "java.io.OutputStreamWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Writer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_OutputStreamWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedReader, MCJ_CID_BUFFERED_READER, "java/io/BufferedReader", "java.io.BufferedReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Reader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_BufferedReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedWriter, MCJ_CID_BUFFERED_WRITER, "java/io/BufferedWriter", "java.io.BufferedWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Writer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_BufferedWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_StringReader, MCJ_CID_STRING_READER, "java/io/StringReader", "java.io.StringReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Reader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_StringReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_StringWriter, MCJ_CID_STRING_WRITER, "java/io/StringWriter", "java.io.StringWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Writer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_StringWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileReader, MCJ_CID_FILE_READER, "java/io/FileReader", "java.io.FileReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStreamReader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_FileReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileWriter, MCJ_CID_FILE_WRITER, "java/io/FileWriter", "java.io.FileWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStreamWriter, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_FileWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_PrintWriter, MCJ_CID_PRINTWRITER, "java/io/PrintWriter", "java.io.PrintWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Writer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_PrintWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_File, MCJ_CID_FILE, "java/io/File", "java.io.File", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_File);

MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_Charset, MCJ_CID_CHARSET, "java/nio/charset/Charset", "java.nio.charset.Charset", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_StandardCharsets, MCJ_CID_STANDARD_CHARSETS, "java/nio/charset/StandardCharsets", "java.nio.charset.StandardCharsets", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_ByteOrder, MCJ_CID_BYTE_ORDER, "java/nio/ByteOrder", "java.nio.ByteOrder", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_Buffer, MCJ_CID_BUFFER, "java/nio/Buffer", "java.nio.Buffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_ByteBuffer, MCJ_CID_BYTE_BUFFER, "java/nio/ByteBuffer", "java.nio.ByteBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_CharBuffer, MCJ_CID_CHAR_BUFFER, "java/nio/CharBuffer", "java.nio.CharBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kStrIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_IntBuffer, MCJ_CID_INT_BUFFER, "java/nio/IntBuffer", "java.nio.IntBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_Path, MCJ_CID_PATH, "java/nio/file/Path", "java.nio.file.Path", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_Paths, MCJ_CID_PATHS, "java/nio/file/Paths", "java.nio.file.Paths", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_Files, MCJ_CID_FILES, "java/nio/file/Files", "java.nio.file.Files", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// Concurrency
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicInteger, MCJ_CID_ATOMIC_INTEGER, "java/util/concurrent/atomic/AtomicInteger", "java.util.concurrent.atomic.AtomicInteger", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_AtomicInteger);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicLong, MCJ_CID_ATOMIC_LONG, "java/util/concurrent/atomic/AtomicLong", "java.util.concurrent.atomic.AtomicLong", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_AtomicLong);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicBoolean, MCJ_CID_ATOMIC_BOOLEAN, "java/util/concurrent/atomic/AtomicBoolean", "java.util.concurrent.atomic.AtomicBoolean", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_AtomicBoolean);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicReference, MCJ_CID_ATOMIC_REFERENCE, "java/util/concurrent/atomic/AtomicReference", "java.util.concurrent.atomic.AtomicReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_AtomicReference);
static const McjClassInfo* const kIfReentrantLock[] = { &MCJ_CLS_java_util_concurrent_locks_Lock, &MCJ_CLS_java_io_Serializable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_ReentrantLock, MCJ_CID_REENTRANT_LOCK, "java/util/concurrent/locks/ReentrantLock", "java.util.concurrent.locks.ReentrantLock", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfReentrantLock, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ReentrantLock);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CountDownLatch, MCJ_CID_COUNT_DOWN_LATCH, "java/util/concurrent/CountDownLatch", "java.util.concurrent.CountDownLatch", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CountDownLatch);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Semaphore, MCJ_CID_SEMAPHORE, "java/util/concurrent/Semaphore", "java.util.concurrent.Semaphore", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Semaphore);
static const McjClassInfo* const kIfCHM[] = { &MCJ_CLS_java_util_concurrent_ConcurrentMap, &MCJ_CLS_java_util_Map };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentHashMap, MCJ_CID_CONCURRENT_HASHMAP, "java/util/concurrent/ConcurrentHashMap", "java.util.concurrent.ConcurrentHashMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfCHM, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_ConcurrentHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue, MCJ_CID_CONCURRENT_LINKED_QUEUE, "java/util/concurrent/ConcurrentLinkedQueue", "java.util.concurrent.ConcurrentLinkedQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ConcurrentLinkedQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CopyOnWriteArrayList, MCJ_CID_COPY_ON_WRITE_ARRAYLIST, "java/util/concurrent/CopyOnWriteArrayList", "java.util.concurrent.CopyOnWriteArrayList", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_CopyOnWriteArrayList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedBlockingQueue, MCJ_CID_LINKED_BLOCKING_QUEUE, "java/util/concurrent/LinkedBlockingQueue", "java.util.concurrent.LinkedBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_TimeUnit, MCJ_CID_TIME_UNIT, "java/util/concurrent/TimeUnit", "java.util.concurrent.TimeUnit", MCJ_ACC_PUBLIC | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Callable, MCJ_CID_CALLABLE, "java/util/concurrent/Callable", "java.util.concurrent.Callable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Future, MCJ_CID_FUTURE, "java/util/concurrent/Future", "java.util.concurrent.Future", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ExecutorService, MCJ_CID_EXECUTOR_SERVICE, "java/util/concurrent/ExecutorService", "java.util.concurrent.ExecutorService", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Executors, MCJ_CID_EXECUTORS, "java/util/concurrent/Executors", "java.util.concurrent.Executors", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// Math & Zip
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_BigInteger, MCJ_CID_BIG_INTEGER, "java/math/BigInteger", "java.math.BigInteger", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_BigInteger);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_BigDecimal, MCJ_CID_BIG_DECIMAL, "java/math/BigDecimal", "java.math.BigDecimal", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_BigDecimal);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_RoundingMode, MCJ_CID_ROUNDING_MODE, "java/math/RoundingMode", "java.math.RoundingMode", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_MathContext, MCJ_CID_MATH_CONTEXT, "java/math/MathContext", "java.math.MathContext", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_MathContext);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_CRC32, MCJ_CID_CRC32, "java/util/zip/CRC32", "java.util.zip.CRC32", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CRC32);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Adler32, MCJ_CID_ADLER32, "java/util/zip/Adler32", "java.util.zip.Adler32", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Adler32);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Deflater, MCJ_CID_DEFLATER, "java/util/zip/Deflater", "java.util.zip.Deflater", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Deflater);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Inflater, MCJ_CID_INFLATER, "java/util/zip/Inflater", "java.util.zip.Inflater", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Inflater);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_GZIPOutputStream, MCJ_CID_GZIP_OUTPUTSTREAM, "java/util/zip/GZIPOutputStream", "java.util.zip.GZIPOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_GZIPOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_GZIPInputStream, MCJ_CID_GZIP_INPUTSTREAM, "java/util/zip/GZIPInputStream", "java.util.zip.GZIPInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_GZIPInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipEntry, MCJ_CID_ZIP_ENTRY, "java/util/zip/ZipEntry", "java.util.zip.ZipEntry", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ZipEntry);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipInputStream, MCJ_CID_ZIP_INPUTSTREAM, "java/util/zip/ZipInputStream", "java.util.zip.ZipInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_ZipInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipOutputStream, MCJ_CID_ZIP_OUTPUTSTREAM, "java/util/zip/ZipOutputStream", "java.util.zip.ZipOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_ZipOutputStream);

// Reflect & Invoke
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Field, MCJ_CID_REFLECT_FIELD, "java/lang/reflect/Field", "java.lang.reflect.Field", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Method, MCJ_CID_REFLECT_METHOD, "java/lang/reflect/Method", "java.lang.reflect.Method", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Constructor, MCJ_CID_REFLECT_CONSTRUCTOR, "java/lang/reflect/Constructor", "java.lang.reflect.Constructor", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Array, MCJ_CID_REFLECT_ARRAY, "java/lang/reflect/Array", "java.lang.reflect.Array", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Modifier, MCJ_CID_REFLECT_MODIFIER, "java/lang/reflect/Modifier", "java.lang.reflect.Modifier", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_invoke_MethodType, MCJ_CID_METHOD_TYPE, "java/lang/invoke/MethodType", "java.lang.invoke.MethodType", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_invoke_MethodHandle, MCJ_CID_METHOD_HANDLE, "java/lang/invoke/MethodHandle", "java.lang.invoke.MethodHandle", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_invoke_MethodHandles, MCJ_CID_METHOD_HANDLES, "java/lang/invoke/MethodHandles", "java.lang.invoke.MethodHandles", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_invoke_MethodHandles_Lookup, MCJ_CID_METHOD_HANDLES_LOOKUP, "java/lang/invoke/MethodHandles$Lookup", "java.lang.invoke.MethodHandles$Lookup", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);

// Milestone 2 additions
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Package, MCJ_CID_PACKAGE, "java/lang/Package", "java.lang.Package", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_UTFDataFormatException, MCJ_CID_UTF_DATA_FORMAT_EXCEPTION, "java/io/UTFDataFormatException", "java.io.UTFDataFormatException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_IOException, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_UTFDataFormatException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ObjectStreamClass, MCJ_CID_OBJECT_STREAM_CLASS, "java/io/ObjectStreamClass", "java.io.ObjectStreamClass", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_Reference, MCJ_CID_REFERENCE, "java/lang/ref/Reference", "java.lang.ref.Reference", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_WeakReference, MCJ_CID_WEAK_REFERENCE, "java/lang/ref/WeakReference", "java.lang.ref.WeakReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_WeakReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_SoftReference, MCJ_CID_SOFT_REFERENCE, "java/lang/ref/SoftReference", "java.lang.ref.SoftReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_SoftReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_PhantomReference, MCJ_CID_PHANTOM_REFERENCE, "java/lang/ref/PhantomReference", "java.lang.ref.PhantomReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_PhantomReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_ReferenceQueue, MCJ_CID_REFERENCE_QUEUE, "java/lang/ref/ReferenceQueue", "java.lang.ref.ReferenceQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ReferenceQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CyclicBarrier, MCJ_CID_CYCLIC_BARRIER, "java/util/concurrent/CyclicBarrier", "java.util.concurrent.CyclicBarrier", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CyclicBarrier);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_BrokenBarrierException, MCJ_CID_BROKEN_BARRIER_EXCEPTION, "java/util/concurrent/BrokenBarrierException", "java.util.concurrent.BrokenBarrierException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Exception, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_BrokenBarrierException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_PriorityBlockingQueue, MCJ_CID_PRIORITY_BLOCKING_QUEUE, "java/util/concurrent/PriorityBlockingQueue", "java.util.concurrent.PriorityBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_PriorityQueue, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_PriorityBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_EnumSet, MCJ_CID_ENUM_SET, "java/util/EnumSet", "java.util.EnumSet", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_HashSet, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, nullptr);
static const McjClassInfo* const kIfBaseStream[] = { &MCJ_CLS_java_util_stream_BaseStream };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_Stream, MCJ_CID_STREAM, "java/util/stream/Stream", "java.util.stream.Stream", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfBaseStream, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_IntStream, MCJ_CID_INT_STREAM, "java/util/stream/IntStream", "java.util.stream.IntStream", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfBaseStream, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_Collectors, MCJ_CID_COLLECTORS, "java/util/stream/Collectors", "java.util.stream.Collectors", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_Collector, MCJ_CID_COLLECTOR, "java/util/stream/Collector", "java.util.stream.Collector", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_InvalidMarkException, MCJ_CID_INVALID_MARK_EXCEPTION, "java/nio/InvalidMarkException", "java.nio.InvalidMarkException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_IllegalStateException, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_InvalidMarkException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_System_Logger, MCJ_CID_SYSTEM_LOGGER, "java/lang/System$Logger", "java.lang.System$Logger", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_System_Logger_Level, MCJ_CID_SYSTEM_LOGGER_LEVEL, "java/lang/System$Logger$Level", "java.lang.System$Logger$Level", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ObjectStreamField, MCJ_CID_OBJECT_STREAM_FIELD, "java/io/ObjectStreamField", "java.io.ObjectStreamField", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);

// Milestone 3 additions
static const McjClassInfo* const kIfDeque[] = { &MCJ_CLS_java_util_Deque, &MCJ_CLS_java_util_Queue };
static const McjClassInfo* const kIfRWLock[] = { &MCJ_CLS_java_util_concurrent_locks_ReadWriteLock, &MCJ_CLS_java_io_Serializable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_ShortBuffer, MCJ_CID_SHORT_BUFFER, "java/nio/ShortBuffer", "java.nio.ShortBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_LongBuffer, MCJ_CID_LONG_BUFFER, "java/nio/LongBuffer", "java.nio.LongBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_FloatBuffer, MCJ_CID_FLOAT_BUFFER, "java/nio/FloatBuffer", "java.nio.FloatBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_DoubleBuffer, MCJ_CID_DOUBLE_BUFFER, "java/nio/DoubleBuffer", "java.nio.DoubleBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_Buffer, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_CharsetDecoder, MCJ_CID_CHARSET_DECODER, "java/nio/charset/CharsetDecoder", "java.nio.charset.CharsetDecoder", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_CharsetEncoder, MCJ_CID_CHARSET_ENCODER, "java/nio/charset/CharsetEncoder", "java.nio.charset.CharsetEncoder", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_CodingErrorAction, MCJ_CID_CODING_ERROR_ACTION, "java/nio/charset/CodingErrorAction", "java.nio.charset.CodingErrorAction", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_CoderResult, MCJ_CID_CODER_RESULT, "java/nio/charset/CoderResult", "java.nio.charset.CoderResult", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_CharacterCodingException, MCJ_CID_CHARACTER_CODING_EXCEPTION, "java/nio/charset/CharacterCodingException", "java.nio.charset.CharacterCodingException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_IOException, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_CharacterCodingException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_MalformedInputException, MCJ_CID_MALFORMED_INPUT_EXCEPTION, "java/nio/charset/MalformedInputException", "java.nio.charset.MalformedInputException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_nio_charset_CharacterCodingException, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_MalformedInputException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_charset_UnmappableCharacterException, MCJ_CID_UNMAPPABLE_CHARACTER_EXCEPTION, "java/nio/charset/UnmappableCharacterException", "java.nio.charset.UnmappableCharacterException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_nio_charset_CharacterCodingException, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_UnmappableCharacterException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_Lock, MCJ_CID_LOCK, "java/util/concurrent/locks/Lock", "java.util.concurrent.locks.Lock", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_ReadWriteLock, MCJ_CID_READ_WRITE_LOCK, "java/util/concurrent/locks/ReadWriteLock", "java.util.concurrent.locks.ReadWriteLock", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock, MCJ_CID_REENTRANT_READ_WRITE_LOCK, "java/util/concurrent/locks/ReentrantReadWriteLock", "java.util.concurrent.locks.ReentrantReadWriteLock", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfRWLock, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ReentrantReadWriteLock);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Character_UnicodeBlock, MCJ_CID_CHARACTER_UNICODE_BLOCK, "java/lang/Character$UnicodeBlock", "java.lang.Character$UnicodeBlock", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_regex_MatchResult, MCJ_CID_MATCH_RESULT, "java/util/regex/MatchResult", "java.util.regex.MatchResult", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_Collector_Characteristics, MCJ_CID_COLLECTOR_CHARACTERISTICS, "java/util/stream/Collector$Characteristics", "java.util.stream.Collector$Characteristics", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ArrayBlockingQueue, MCJ_CID_ARRAY_BLOCKING_QUEUE, "java/util/concurrent/ArrayBlockingQueue", "java.util.concurrent.ArrayBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ArrayBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedBlockingDeque, MCJ_CID_LINKED_BLOCKING_DEQUE, "java/util/concurrent/LinkedBlockingDeque", "java.util.concurrent.LinkedBlockingDeque", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfDeque, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedBlockingDeque);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedTransferQueue, MCJ_CID_LINKED_TRANSFER_QUEUE, "java/util/concurrent/LinkedTransferQueue", "java.util.concurrent.LinkedTransferQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedTransferQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_SynchronousQueue, MCJ_CID_SYNCHRONOUS_QUEUE, "java/util/concurrent/SynchronousQueue", "java.util.concurrent.SynchronousQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_SynchronousQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Enumeration, MCJ_CID_ENUMERATION, "java/util/Enumeration", "java.util.Enumeration", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URLDecoder, MCJ_CID_URL_DECODER, "java/net/URLDecoder", "java.net.URLDecoder", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_EnumMap, MCJ_CID_ENUM_MAP, "java/util/EnumMap", "java.util.EnumMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_EnumMap);
static const McjClassInfo* const kIfList[] = { &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_Collection };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractCollection, MCJ_CID_ABSTRACT_COLLECTION, "java/util/AbstractCollection", "java.util.AbstractCollection", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractList, MCJ_CID_ABSTRACT_LIST, "java/util/AbstractList", "java.util.AbstractList", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfList, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractSet, MCJ_CID_ABSTRACT_SET, "java/util/AbstractSet", "java.util.AbstractSet", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSet, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractQueue, MCJ_CID_ABSTRACT_QUEUE, "java/util/AbstractQueue", "java.util.AbstractQueue", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractMap, MCJ_CID_ABSTRACT_MAP, "java/util/AbstractMap", "java.util.AbstractMap", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_annotation_Annotation, MCJ_CID_ANNOTATION, "java/lang/annotation/Annotation", "java.lang.annotation.Annotation", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Type, MCJ_CID_REFLECT_TYPE, "java/lang/reflect/Type", "java.lang.reflect.Type", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentMap, MCJ_CID_CONCURRENT_MAP, "java/util/concurrent/ConcurrentMap", "java.util.concurrent.ConcurrentMap", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// SDK-tool Phase A (apksigner)
static const McjClassInfo* const kIfKey[] = { &MCJ_CLS_java_security_Key };
static const McjClassInfo* const kIfKeySpec[] = { &MCJ_CLS_java_security_spec_KeySpec };
static const McjClassInfo* const kIfAlgParamSpec[] = { &MCJ_CLS_java_security_spec_AlgorithmParameterSpec };
static const McjClassInfo* const kIfPrincipal[] = { &MCJ_CLS_java_security_Principal, &MCJ_CLS_java_io_Serializable };
static const McjClassInfo* const kIfCopyOpt[] = { &MCJ_CLS_java_nio_file_CopyOption };
static const McjClassInfo* const kIfCloseablePA[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_AutoCloseable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Console, MCJ_CID_CONSOLE, "java/io/Console", "java.io.Console", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_PushbackInputStream, MCJ_CID_PUSHBACK_INPUTSTREAM, "java/io/PushbackInputStream", "java.io.PushbackInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_PushbackInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_RandomAccessFile, MCJ_CID_RANDOM_ACCESS_FILE, "java/io/RandomAccessFile", "java.io.RandomAccessFile", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_RandomAccessFile);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_SecurityManager, MCJ_CID_SECURITY_MANAGER, "java/lang/SecurityManager", "java.lang.SecurityManager", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URL, MCJ_CID_URL, "java/net/URL", "java.net.URL", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_FileChannel, MCJ_CID_FILE_CHANNEL, "java/nio/channels/FileChannel", "java.nio.channels.FileChannel", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_CopyOption, MCJ_CID_COPY_OPTION, "java/nio/file/CopyOption", "java.nio.file.CopyOption", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_StandardCopyOption, MCJ_CID_STANDARD_COPY_OPTION, "java/nio/file/StandardCopyOption", "java.nio.file.StandardCopyOption", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, kIfCopyOpt, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_LinkOption, MCJ_CID_LINK_OPTION, "java/nio/file/LinkOption", "java.nio.file.LinkOption", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_text_MessageFormat, MCJ_CID_MESSAGE_FORMAT, "java/text/MessageFormat", "java.text.MessageFormat", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_time_Instant, MCJ_CID_INSTANT, "java/time/Instant", "java.time.Instant", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Phaser, MCJ_CID_PHASER, "java/util/concurrent/Phaser", "java.util.concurrent.Phaser", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Phaser);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_jar_Manifest, MCJ_CID_JAR_MANIFEST, "java/util/jar/Manifest", "java.util.jar.Manifest", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_JarManifest);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_jar_Attributes, MCJ_CID_JAR_ATTRIBUTES, "java/util/jar/Attributes", "java.util.jar.Attributes", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_JarAttributes);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_jar_Attributes_Name, MCJ_CID_JAR_ATTRIBUTES_NAME, "java/util/jar/Attributes$Name", "java.util.jar.Attributes$Name", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_JarAttributesName);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_logging_Logger, MCJ_CID_LOGGER, "java/util/logging/Logger", "java.util.logging.Logger", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_logging_Level, MCJ_CID_LOG_LEVEL, "java/util/logging/Level", "java.util.logging.Level", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_LongStream, MCJ_CID_LONG_STREAM, "java/util/stream/LongStream", "java.util.stream.LongStream", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfBaseStream, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
#define MCJ_DEF_EX(sym, cid, iname, dname, sup, fn) \
    MCJ_DEFINE_CLASS_INFO(sym, cid, iname, dname, MCJ_ACC_PUBLIC, &sup, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, fn)
MCJ_DEF_EX(MCJ_CLS_java_security_GeneralSecurityException, MCJ_CID_GENERAL_SECURITY_EXCEPTION, "java/security/GeneralSecurityException", "java.security.GeneralSecurityException", MCJ_CLS_java_lang_Exception, mcj_new_GeneralSecurityException);
MCJ_DEF_EX(MCJ_CLS_java_security_DigestException, MCJ_CID_DIGEST_EXCEPTION, "java/security/DigestException", "java.security.DigestException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_DigestException);
MCJ_DEF_EX(MCJ_CLS_java_security_InvalidAlgorithmParameterException, MCJ_CID_INVALID_ALG_PARAM_EXCEPTION, "java/security/InvalidAlgorithmParameterException", "java.security.InvalidAlgorithmParameterException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_InvalidAlgorithmParameterException);
MCJ_DEF_EX(MCJ_CLS_java_security_InvalidKeyException, MCJ_CID_INVALID_KEY_EXCEPTION, "java/security/InvalidKeyException", "java.security.InvalidKeyException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_InvalidKeyException);
MCJ_DEF_EX(MCJ_CLS_java_security_KeyStoreException, MCJ_CID_KEY_STORE_EXCEPTION, "java/security/KeyStoreException", "java.security.KeyStoreException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_KeyStoreException);
MCJ_DEF_EX(MCJ_CLS_java_security_NoSuchAlgorithmException, MCJ_CID_NO_SUCH_ALGORITHM_EXCEPTION, "java/security/NoSuchAlgorithmException", "java.security.NoSuchAlgorithmException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_NoSuchAlgorithmException);
MCJ_DEF_EX(MCJ_CLS_java_security_NoSuchProviderException, MCJ_CID_NO_SUCH_PROVIDER_EXCEPTION, "java/security/NoSuchProviderException", "java.security.NoSuchProviderException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_NoSuchProviderException);
MCJ_DEF_EX(MCJ_CLS_java_security_SignatureException, MCJ_CID_SIGNATURE_EXCEPTION, "java/security/SignatureException", "java.security.SignatureException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_SignatureException);
MCJ_DEF_EX(MCJ_CLS_java_security_UnrecoverableKeyException, MCJ_CID_UNRECOVERABLE_KEY_EXCEPTION, "java/security/UnrecoverableKeyException", "java.security.UnrecoverableKeyException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_UnrecoverableKeyException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_AccessController, MCJ_CID_ACCESS_CONTROLLER, "java/security/AccessController", "java.security.AccessController", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_PrivilegedAction, MCJ_CID_PRIVILEGED_ACTION, "java/security/PrivilegedAction", "java.security.PrivilegedAction", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_Key, MCJ_CID_KEY, "java/security/Key", "java.security.Key", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_PublicKey, MCJ_CID_PUBLIC_KEY, "java/security/PublicKey", "java.security.PublicKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfKey, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_PrivateKey, MCJ_CID_PRIVATE_KEY, "java/security/PrivateKey", "java.security.PrivateKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfKey, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_Principal, MCJ_CID_PRINCIPAL, "java/security/Principal", "java.security.Principal", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_Provider, MCJ_CID_PROVIDER, "java/security/Provider", "java.security.Provider", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_Properties, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_Security, MCJ_CID_SECURITY, "java/security/Security", "java.security.Security", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_MessageDigest, MCJ_CID_MESSAGE_DIGEST, "java/security/MessageDigest", "java.security.MessageDigest", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_Signature, MCJ_CID_SIGNATURE, "java/security/Signature", "java.security.Signature", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_KeyFactory, MCJ_CID_KEY_FACTORY, "java/security/KeyFactory", "java.security.KeyFactory", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_KeyStore, MCJ_CID_KEY_STORE, "java/security/KeyStore", "java.security.KeyStore", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_cert_Certificate, MCJ_CID_CERTIFICATE, "java/security/cert/Certificate", "java.security.cert.Certificate", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_cert_X509Certificate, MCJ_CID_X509_CERTIFICATE, "java/security/cert/X509Certificate", "java.security.cert.X509Certificate", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_security_cert_Certificate, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_cert_CertificateFactory, MCJ_CID_CERTIFICATE_FACTORY, "java/security/cert/CertificateFactory", "java.security.cert.CertificateFactory", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_security_cert_CertificateException, MCJ_CID_CERTIFICATE_EXCEPTION, "java/security/cert/CertificateException", "java.security.cert.CertificateException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_CertificateException);
MCJ_DEF_EX(MCJ_CLS_java_security_cert_CertificateEncodingException, MCJ_CID_CERTIFICATE_ENCODING_EXCEPTION, "java/security/cert/CertificateEncodingException", "java.security.cert.CertificateEncodingException", MCJ_CLS_java_security_cert_CertificateException, mcj_new_CertificateEncodingException);
MCJ_DEF_EX(MCJ_CLS_java_security_cert_CertificateExpiredException, MCJ_CID_CERTIFICATE_EXPIRED_EXCEPTION, "java/security/cert/CertificateExpiredException", "java.security.cert.CertificateExpiredException", MCJ_CLS_java_security_cert_CertificateException, mcj_new_CertificateExpiredException);
MCJ_DEF_EX(MCJ_CLS_java_security_cert_CertificateNotYetValidException, MCJ_CID_CERTIFICATE_NOT_YET_VALID_EXCEPTION, "java/security/cert/CertificateNotYetValidException", "java.security.cert.CertificateNotYetValidException", MCJ_CLS_java_security_cert_CertificateException, mcj_new_CertificateNotYetValidException);
MCJ_DEF_EX(MCJ_CLS_java_security_cert_CertificateParsingException, MCJ_CID_CERTIFICATE_PARSING_EXCEPTION, "java/security/cert/CertificateParsingException", "java.security.cert.CertificateParsingException", MCJ_CLS_java_security_cert_CertificateException, mcj_new_CertificateParsingException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_interfaces_RSAKey, MCJ_CID_RSA_KEY, "java/security/interfaces/RSAKey", "java.security.interfaces.RSAKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_interfaces_ECKey, MCJ_CID_EC_KEY, "java/security/interfaces/ECKey", "java.security.interfaces.ECKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_interfaces_DSAKey, MCJ_CID_DSA_KEY, "java/security/interfaces/DSAKey", "java.security.interfaces.DSAKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_interfaces_DSAParams, MCJ_CID_DSA_PARAMS, "java/security/interfaces/DSAParams", "java.security.interfaces.DSAParams", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_KeySpec, MCJ_CID_KEY_SPEC, "java/security/spec/KeySpec", "java.security.spec.KeySpec", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_AlgorithmParameterSpec, MCJ_CID_ALG_PARAM_SPEC, "java/security/spec/AlgorithmParameterSpec", "java.security.spec.AlgorithmParameterSpec", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_EncodedKeySpec, MCJ_CID_ENCODED_KEY_SPEC, "java/security/spec/EncodedKeySpec", "java.security.spec.EncodedKeySpec", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfKeySpec, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_PKCS8EncodedKeySpec, MCJ_CID_PKCS8_ENCODED_KEY_SPEC, "java/security/spec/PKCS8EncodedKeySpec", "java.security.spec.PKCS8EncodedKeySpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_security_spec_EncodedKeySpec, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_X509EncodedKeySpec, MCJ_CID_X509_ENCODED_KEY_SPEC, "java/security/spec/X509EncodedKeySpec", "java.security.spec.X509EncodedKeySpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_security_spec_EncodedKeySpec, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_MGF1ParameterSpec, MCJ_CID_MGF1_PARAM_SPEC, "java/security/spec/MGF1ParameterSpec", "java.security.spec.MGF1ParameterSpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfAlgParamSpec, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_PSSParameterSpec, MCJ_CID_PSS_PARAM_SPEC, "java/security/spec/PSSParameterSpec", "java.security.spec.PSSParameterSpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfAlgParamSpec, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_spec_ECParameterSpec, MCJ_CID_EC_PARAM_SPEC, "java/security/spec/ECParameterSpec", "java.security.spec.ECParameterSpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfAlgParamSpec, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_security_spec_InvalidKeySpecException, MCJ_CID_INVALID_KEY_SPEC_EXCEPTION, "java/security/spec/InvalidKeySpecException", "java.security.spec.InvalidKeySpecException", MCJ_CLS_java_security_GeneralSecurityException, mcj_new_InvalidKeySpecException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_security_auth_x500_X500Principal, MCJ_CID_X500_PRINCIPAL, "javax/security/auth/x500/X500Principal", "javax.security.auth.x500.X500Principal", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfPrincipal, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_crypto_SecretKey, MCJ_CID_SECRET_KEY, "javax/crypto/SecretKey", "javax.crypto.SecretKey", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfKey, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_crypto_SecretKeyFactory, MCJ_CID_SECRET_KEY_FACTORY, "javax/crypto/SecretKeyFactory", "javax.crypto.SecretKeyFactory", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_crypto_EncryptedPrivateKeyInfo, MCJ_CID_ENCRYPTED_PRIVATE_KEY_INFO, "javax/crypto/EncryptedPrivateKeyInfo", "javax.crypto.EncryptedPrivateKeyInfo", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_crypto_spec_PBEKeySpec, MCJ_CID_PBE_KEY_SPEC, "javax/crypto/spec/PBEKeySpec", "javax.crypto.spec.PBEKeySpec", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfKeySpec, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_org_conscrypt_NativeCrypto, MCJ_CID_CONSCRYPT_NATIVE_CRYPTO, "org/conscrypt/NativeCrypto", "org.conscrypt.NativeCrypto", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfExecSvcPA[] = { &MCJ_CLS_java_util_concurrent_ExecutorService };
static const McjClassInfo* const kIfRejHandlerPA[] = { &MCJ_CLS_java_util_concurrent_RejectedExecutionHandler };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_RejectedExecutionHandler, MCJ_CID_REJECTED_EXECUTION_HANDLER, "java/util/concurrent/RejectedExecutionHandler", "java.util.concurrent.RejectedExecutionHandler", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ThreadPoolExecutor, MCJ_CID_THREAD_POOL_EXECUTOR, "java/util/concurrent/ThreadPoolExecutor", "java.util.concurrent.ThreadPoolExecutor", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfExecSvcPA, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ThreadPoolExecutor);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ThreadPoolExecutor_CallerRunsPolicy, MCJ_CID_CALLER_RUNS_POLICY, "java/util/concurrent/ThreadPoolExecutor$CallerRunsPolicy", "java.util.concurrent.ThreadPoolExecutor$CallerRunsPolicy", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfRejHandlerPA, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CallerRunsPolicy);

// SDK-tool Phase B (d8/r8)
static const McjClassInfo* const kIfOpenOptPB[] = { &MCJ_CLS_java_nio_file_OpenOption };
static const McjClassInfo* const kIfSplPB[] = { &MCJ_CLS_java_util_Spliterator };
static const McjClassInfo* const kIfSetPB[] = { &MCJ_CLS_java_util_Set, &MCJ_CLS_java_util_Collection, &MCJ_CLS_java_lang_Iterable };
static const McjClassInfo* const kIfAutoClosePB[] = { &MCJ_CLS_java_lang_AutoCloseable };
static McjObj g_unsafe_inst(&MCJ_CLS_sun_misc_Unsafe);
static McjObj* g_the_unsafe_ptr = &g_unsafe_inst;
static const McjFieldInfo kUnsafeFields[1] = {
    {"theUnsafe", "Lsun/misc/Unsafe;", MCJ_ACC_PRIVATE | MCJ_ACC_STATIC | MCJ_ACC_FINAL, 0, &g_the_unsafe_ptr},
};
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ObjectOutputStream, MCJ_CID_OBJECT_OUTPUT_STREAM, "java/io/ObjectOutputStream", "java.io.ObjectOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_DataOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjDataOutputStream), nullptr, mcj_new_ObjectOutputStream);
MCJ_DEF_EX(MCJ_CLS_java_io_UncheckedIOException, MCJ_CID_UNCHECKED_IO_EXCEPTION, "java/io/UncheckedIOException", "java.io.UncheckedIOException", MCJ_CLS_java_lang_RuntimeException, mcj_new_UncheckedIOException);
MCJ_DEF_EX(MCJ_CLS_java_lang_InternalError, MCJ_CID_INTERNAL_ERROR, "java/lang/InternalError", "java.lang.InternalError", MCJ_CLS_java_lang_VirtualMachineError, mcj_new_InternalError);
MCJ_DEF_EX(MCJ_CLS_java_lang_TypeNotPresentException, MCJ_CID_TYPE_NOT_PRESENT_EXCEPTION, "java/lang/TypeNotPresentException", "java.lang.TypeNotPresentException", MCJ_CLS_java_lang_RuntimeException, mcj_new_TypeNotPresentException);
MCJ_DEF_EX(MCJ_CLS_java_lang_reflect_GenericSignatureFormatError, MCJ_CID_GENERIC_SIGNATURE_FORMAT_ERROR, "java/lang/reflect/GenericSignatureFormatError", "java.lang.reflect.GenericSignatureFormatError", MCJ_CLS_java_lang_ClassFormatError, mcj_new_GenericSignatureFormatError);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_annotation_RetentionPolicy, MCJ_CID_RETENTION_POLICY, "java/lang/annotation/RetentionPolicy", "java.lang.annotation.RetentionPolicy", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URI, MCJ_CID_URI, "java/net/URI", "java.net.URI", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_MappedByteBuffer, MCJ_CID_MAPPED_BYTE_BUFFER, "java/nio/MappedByteBuffer", "java.nio.MappedByteBuffer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_nio_ByteBuffer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_FileChannel_MapMode, MCJ_CID_FILE_CHANNEL_MAP_MODE, "java/nio/channels/FileChannel$MapMode", "java.nio.channels.FileChannel$MapMode", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_FileSystem, MCJ_CID_FILE_SYSTEM, "java/nio/file/FileSystem", "java.nio.file.FileSystem", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_FileSystems, MCJ_CID_FILE_SYSTEMS, "java/nio/file/FileSystems", "java.nio.file.FileSystems", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_nio_file_FileSystemException, MCJ_CID_FILE_SYSTEM_EXCEPTION, "java/nio/file/FileSystemException", "java.nio.file.FileSystemException", MCJ_CLS_java_io_IOException, mcj_new_FileSystemException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_OpenOption, MCJ_CID_OPEN_OPTION, "java/nio/file/OpenOption", "java.nio.file.OpenOption", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_StandardOpenOption, MCJ_CID_STANDARD_OPEN_OPTION, "java/nio/file/StandardOpenOption", "java.nio.file.StandardOpenOption", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, kIfOpenOptPB, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_FileVisitOption, MCJ_CID_FILE_VISIT_OPTION, "java/nio/file/FileVisitOption", "java.nio.file.FileVisitOption", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_FileVisitResult, MCJ_CID_FILE_VISIT_RESULT, "java/nio/file/FileVisitResult", "java.nio.file.FileVisitResult", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_PrivilegedExceptionAction, MCJ_CID_PRIVILEGED_EXCEPTION_ACTION, "java/security/PrivilegedExceptionAction", "java.security.PrivilegedExceptionAction", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractMap_SimpleImmutableEntry, MCJ_CID_SIMPLE_IMMUTABLE_ENTRY, "java/util/AbstractMap$SimpleImmutableEntry", "java.util.AbstractMap$SimpleImmutableEntry", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kIfMapEntry, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_SimpleEntry);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractSequentialList, MCJ_CID_ABSTRACT_SEQUENTIAL_LIST, "java/util/AbstractSequentialList", "java.util.AbstractSequentialList", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_AbstractList, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ServiceLoader, MCJ_CID_SERVICE_LOADER, "java/util/ServiceLoader", "java.util.ServiceLoader", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kIfIterable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Spliterator, MCJ_CID_SPLITERATOR, "java/util/Spliterator", "java.util.Spliterator", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Spliterator_OfInt, MCJ_CID_SPLITERATOR_OF_INT, "java/util/Spliterator$OfInt", "java.util.Spliterator$OfInt", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSplPB, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Spliterators, MCJ_CID_SPLITERATORS, "java/util/Spliterators", "java.util.Spliterators", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Spliterators_AbstractSpliterator, MCJ_CID_ABSTRACT_SPLITERATOR, "java/util/Spliterators$AbstractSpliterator", "java.util.Spliterators$AbstractSpliterator", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kIfSplPB, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentHashMap_KeySetView, MCJ_CID_CHM_KEY_SET_VIEW, "java/util/concurrent/ConcurrentHashMap$KeySetView", "java.util.concurrent.ConcurrentHashMap$KeySetView", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kIfSetPB, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ForkJoinPool, MCJ_CID_FORK_JOIN_POOL, "java/util/concurrent/ForkJoinPool", "java.util.concurrent.ForkJoinPool", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfExecSvcPA, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ForkJoinPool);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_AbstractExecutorService, MCJ_CID_ABSTRACT_EXECUTOR_SERVICE, "java/util/concurrent/AbstractExecutorService", "java.util.concurrent.AbstractExecutorService", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfExecSvcPA, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_util_concurrent_CancellationException, MCJ_CID_CANCELLATION_EXCEPTION, "java/util/concurrent/CancellationException", "java.util.concurrent.CancellationException", MCJ_CLS_java_lang_IllegalStateException, mcj_new_CancellationException);
MCJ_DEF_EX(MCJ_CLS_java_util_concurrent_RejectedExecutionException, MCJ_CID_REJECTED_EXECUTION_EXCEPTION, "java/util/concurrent/RejectedExecutionException", "java.util.concurrent.RejectedExecutionException", MCJ_CLS_java_lang_RuntimeException, mcj_new_RejectedExecutionException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentLinkedDeque, MCJ_CID_CONCURRENT_LINKED_DEQUE, "java/util/concurrent/ConcurrentLinkedDeque", "java.util.concurrent.ConcurrentLinkedDeque", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_ArrayDeque, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ConcurrentLinkedDeque);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap, MCJ_CID_CONCURRENT_SKIP_LIST_MAP, "java/util/concurrent/ConcurrentSkipListMap", "java.util.concurrent.ConcurrentSkipListMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_TreeMap, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_ConcurrentSkipListMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentSkipListSet, MCJ_CID_CONCURRENT_SKIP_LIST_SET, "java/util/concurrent/ConcurrentSkipListSet", "java.util.concurrent.ConcurrentSkipListSet", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_TreeSet, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_ConcurrentSkipListSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_AbstractOwnableSynchronizer, MCJ_CID_ABSTRACT_OWNABLE_SYNCHRONIZER, "java/util/concurrent/locks/AbstractOwnableSynchronizer", "java.util.concurrent.locks.AbstractOwnableSynchronizer", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_BaseStream, MCJ_CID_BASE_STREAM, "java/util/stream/BaseStream", "java.util.stream.BaseStream", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfAutoClosePB, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_stream_StreamSupport, MCJ_CID_STREAM_SUPPORT, "java/util/stream/StreamSupport", "java.util.stream.StreamSupport", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipFile, MCJ_CID_ZIP_FILE, "java/util/zip/ZipFile", "java.util.zip.ZipFile", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ZipFile);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_xml_stream_XMLInputFactory, MCJ_CID_XML_INPUT_FACTORY, "javax/xml/stream/XMLInputFactory", "javax.xml.stream.XMLInputFactory", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_javax_xml_stream_XMLStreamReader, MCJ_CID_XML_STREAM_READER, "javax/xml/stream/XMLStreamReader", "javax.xml.stream.XMLStreamReader", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
const McjClassInfo MCJ_CLS_sun_misc_Unsafe = {
    MCJ_CID_UNSAFE, "sun/misc/Unsafe", "sun.misc.Unsafe", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL,
    &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj),
    nullptr, nullptr, kUnsafeFields, 1, nullptr, 0, nullptr, nullptr
};
#undef MCJ_DEF_EX

#undef MCJ_DEFINE_CLASS_INFO

// ===========================================================================
// 7. Class Registry, Array Type Interning & JVMS Type Assignability
// ===========================================================================
namespace {

struct ClassRegistry {
    std::mutex mu;
    std::unordered_map<std::string, const McjClassInfo*> by_internal;
    std::unordered_map<std::string, const McjClassInfo*> by_dot;
    std::unordered_map<const McjClassInfo*, const McjClassInfo*> array_of;
    std::atomic<int32_t> dynamic_cid{900000};
    bool initialized = false;

    void init_builtins_locked() {
        if (initialized) return;
        initialized = true;
        auto reg = [&](const McjClassInfo* ci) {
            if (!ci) return;
            if (ci->name) by_internal[ci->name] = ci;
            if (ci->dot_name) by_dot[ci->dot_name] = ci;
        };
        reg(&MCJ_CLS_PRIM_Z); reg(&MCJ_CLS_PRIM_B); reg(&MCJ_CLS_PRIM_C); reg(&MCJ_CLS_PRIM_S);
        reg(&MCJ_CLS_PRIM_I); reg(&MCJ_CLS_PRIM_J); reg(&MCJ_CLS_PRIM_F); reg(&MCJ_CLS_PRIM_D);
        reg(&MCJ_CLS_PRIM_V);
        reg(&MCJ_CLS_ARR_Z); reg(&MCJ_CLS_ARR_B); reg(&MCJ_CLS_ARR_C); reg(&MCJ_CLS_ARR_S);
        reg(&MCJ_CLS_ARR_I); reg(&MCJ_CLS_ARR_J); reg(&MCJ_CLS_ARR_F); reg(&MCJ_CLS_ARR_D);
        reg(&MCJ_CLS_ARR_OBJECT); reg(&MCJ_CLS_ARR_STRING);

        array_of[&MCJ_CLS_PRIM_Z] = &MCJ_CLS_ARR_Z;
        array_of[&MCJ_CLS_PRIM_B] = &MCJ_CLS_ARR_B;
        array_of[&MCJ_CLS_PRIM_C] = &MCJ_CLS_ARR_C;
        array_of[&MCJ_CLS_PRIM_S] = &MCJ_CLS_ARR_S;
        array_of[&MCJ_CLS_PRIM_I] = &MCJ_CLS_ARR_I;
        array_of[&MCJ_CLS_PRIM_J] = &MCJ_CLS_ARR_J;
        array_of[&MCJ_CLS_PRIM_F] = &MCJ_CLS_ARR_F;
        array_of[&MCJ_CLS_PRIM_D] = &MCJ_CLS_ARR_D;
        array_of[&MCJ_CLS_java_lang_Object] = &MCJ_CLS_ARR_OBJECT;
        array_of[&MCJ_CLS_java_lang_String] = &MCJ_CLS_ARR_STRING;

        const McjClassInfo* builtins[] = {
            &MCJ_CLS_java_lang_Object, &MCJ_CLS_java_lang_Class, &MCJ_CLS_java_lang_String,
            &MCJ_CLS_java_lang_StringBuilder, &MCJ_CLS_java_lang_StringBuffer, &MCJ_CLS_java_lang_Enum,
            &MCJ_CLS_java_lang_CharSequence, &MCJ_CLS_java_lang_Comparable, &MCJ_CLS_java_lang_Cloneable,
            &MCJ_CLS_java_io_Serializable, &MCJ_CLS_java_lang_Iterable, &MCJ_CLS_java_lang_Runnable,
            &MCJ_CLS_java_lang_AutoCloseable, &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_Appendable,
            &MCJ_CLS_java_io_Flushable, &MCJ_CLS_java_lang_Number, &MCJ_CLS_java_lang_Boolean,
            &MCJ_CLS_java_lang_Byte, &MCJ_CLS_java_lang_Character, &MCJ_CLS_java_lang_Short,
            &MCJ_CLS_java_lang_Integer, &MCJ_CLS_java_lang_Long, &MCJ_CLS_java_lang_Float,
            &MCJ_CLS_java_lang_Double, &MCJ_CLS_java_lang_Void, &MCJ_CLS_java_lang_StackTraceElement,
            &MCJ_CLS_java_lang_System, &MCJ_CLS_java_lang_Runtime, &MCJ_CLS_java_lang_Math,
            &MCJ_CLS_java_lang_StrictMath, &MCJ_CLS_java_lang_Thread, &MCJ_CLS_java_lang_ThreadLocal,
            &MCJ_CLS_java_lang_ClassLoader, &MCJ_CLS_java_lang_Record, &MCJ_CLS_java_lang_runtime_ObjectMethods,
            &MCJ_CLS_java_lang_Throwable, &MCJ_CLS_java_lang_Error, &MCJ_CLS_java_lang_AssertionError,
            &MCJ_CLS_java_lang_VirtualMachineError, &MCJ_CLS_java_lang_StackOverflowError,
            &MCJ_CLS_java_lang_OutOfMemoryError, &MCJ_CLS_java_lang_LinkageError,
            &MCJ_CLS_java_lang_NoClassDefFoundError, &MCJ_CLS_java_lang_IncompatibleClassChangeError,
            &MCJ_CLS_java_lang_NoSuchMethodError, &MCJ_CLS_java_lang_NoSuchFieldError,
            &MCJ_CLS_java_lang_AbstractMethodError, &MCJ_CLS_java_lang_ExceptionInInitializerError,
            &MCJ_CLS_java_lang_UnsatisfiedLinkError, &MCJ_CLS_java_lang_VerifyError,
            &MCJ_CLS_java_lang_BootstrapMethodError, &MCJ_CLS_java_lang_ClassFormatError,
            &MCJ_CLS_java_lang_IllegalAccessError, &MCJ_CLS_java_lang_InstantiationError,
            &MCJ_CLS_java_lang_Exception, &MCJ_CLS_java_lang_RuntimeException,
            &MCJ_CLS_java_lang_NullPointerException, &MCJ_CLS_java_lang_ArithmeticException,
            &MCJ_CLS_java_lang_ClassCastException, &MCJ_CLS_java_lang_IndexOutOfBoundsException,
            &MCJ_CLS_java_lang_ArrayIndexOutOfBoundsException, &MCJ_CLS_java_lang_StringIndexOutOfBoundsException,
            &MCJ_CLS_java_lang_ArrayStoreException, &MCJ_CLS_java_lang_NegativeArraySizeException,
            &MCJ_CLS_java_lang_IllegalArgumentException, &MCJ_CLS_java_lang_NumberFormatException,
            &MCJ_CLS_java_lang_IllegalStateException, &MCJ_CLS_java_lang_UnsupportedOperationException,
            &MCJ_CLS_java_util_ConcurrentModificationException, &MCJ_CLS_java_util_NoSuchElementException,
            &MCJ_CLS_java_lang_SecurityException, &MCJ_CLS_java_lang_IllegalMonitorStateException,
            &MCJ_CLS_java_util_regex_PatternSyntaxException, &MCJ_CLS_java_nio_BufferOverflowException,
            &MCJ_CLS_java_nio_BufferUnderflowException, &MCJ_CLS_java_nio_ReadOnlyBufferException,
            &MCJ_CLS_java_util_concurrent_CompletionException,
            &MCJ_CLS_java_nio_charset_IllegalCharsetNameException,
            &MCJ_CLS_java_nio_charset_UnsupportedCharsetException,
            &MCJ_CLS_java_lang_InterruptedException, &MCJ_CLS_java_lang_CloneNotSupportedException,
            &MCJ_CLS_java_io_IOException, &MCJ_CLS_java_io_FileNotFoundException,
            &MCJ_CLS_java_io_EOFException, &MCJ_CLS_java_io_UnsupportedEncodingException,
            &MCJ_CLS_java_util_zip_ZipException, &MCJ_CLS_java_util_zip_DataFormatException,
            &MCJ_CLS_java_lang_ReflectiveOperationException, &MCJ_CLS_java_lang_ClassNotFoundException,
            &MCJ_CLS_java_lang_NoSuchMethodException, &MCJ_CLS_java_lang_NoSuchFieldException,
            &MCJ_CLS_java_lang_IllegalAccessException, &MCJ_CLS_java_lang_InstantiationException,
            &MCJ_CLS_java_lang_reflect_InvocationTargetException,
            &MCJ_CLS_java_util_concurrent_ExecutionException, &MCJ_CLS_java_util_concurrent_TimeoutException,
            &MCJ_CLS_java_nio_file_NoSuchFileException,
            &MCJ_CLS_java_util_Collection, &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_Set,
            &MCJ_CLS_java_util_SortedSet, &MCJ_CLS_java_util_NavigableSet, &MCJ_CLS_java_util_Queue,
            &MCJ_CLS_java_util_Deque, &MCJ_CLS_java_util_Map, &MCJ_CLS_java_util_SortedMap,
            &MCJ_CLS_java_util_NavigableMap, &MCJ_CLS_java_util_Map_Entry, &MCJ_CLS_java_util_Iterator,
            &MCJ_CLS_java_util_ListIterator, &MCJ_CLS_java_util_Comparator, &MCJ_CLS_java_util_RandomAccess,
            &MCJ_CLS_java_util_ArrayList, &MCJ_CLS_java_util_LinkedList, &MCJ_CLS_java_util_ArrayDeque,
            &MCJ_CLS_java_util_Vector, &MCJ_CLS_java_util_Stack, &MCJ_CLS_java_util_PriorityQueue,
            &MCJ_CLS_java_util_HashMap, &MCJ_CLS_java_util_LinkedHashMap, &MCJ_CLS_java_util_TreeMap,
            &MCJ_CLS_java_util_Hashtable, &MCJ_CLS_java_util_Properties, &MCJ_CLS_java_util_IdentityHashMap,
            &MCJ_CLS_java_util_WeakHashMap, &MCJ_CLS_java_util_HashSet, &MCJ_CLS_java_util_LinkedHashSet,
            &MCJ_CLS_java_util_TreeSet, &MCJ_CLS_java_util_AbstractMap_SimpleEntry,
            &MCJ_CLS_java_util_Collections, &MCJ_CLS_java_util_Arrays, &MCJ_CLS_java_util_Objects,
            &MCJ_CLS_java_util_Optional, &MCJ_CLS_java_util_OptionalInt, &MCJ_CLS_java_util_OptionalLong,
            &MCJ_CLS_java_util_OptionalDouble, &MCJ_CLS_java_util_Random, &MCJ_CLS_java_util_BitSet,
            &MCJ_CLS_java_util_StringTokenizer, &MCJ_CLS_java_util_StringJoiner, &MCJ_CLS_java_util_UUID,
            &MCJ_CLS_java_util_Base64, &MCJ_CLS_java_util_Base64_Encoder, &MCJ_CLS_java_util_Base64_Decoder,
            &MCJ_CLS_java_util_regex_Pattern, &MCJ_CLS_java_util_regex_Matcher, &MCJ_CLS_java_util_Scanner,
            &MCJ_CLS_java_util_Date, &MCJ_CLS_java_util_Locale,
            &MCJ_CLS_java_util_function_Function, &MCJ_CLS_java_util_function_BiFunction,
            &MCJ_CLS_java_util_function_Predicate, &MCJ_CLS_java_util_function_Consumer,
            &MCJ_CLS_java_util_function_BiConsumer, &MCJ_CLS_java_util_function_Supplier,
            &MCJ_CLS_java_util_function_UnaryOperator, &MCJ_CLS_java_util_function_BinaryOperator,
            &MCJ_CLS_java_io_InputStream, &MCJ_CLS_java_io_OutputStream, &MCJ_CLS_java_io_ByteArrayInputStream,
            &MCJ_CLS_java_io_ByteArrayOutputStream, &MCJ_CLS_java_io_FileInputStream,
            &MCJ_CLS_java_io_FileOutputStream, &MCJ_CLS_java_io_FilterInputStream,
            &MCJ_CLS_java_io_FilterOutputStream, &MCJ_CLS_java_io_BufferedInputStream,
            &MCJ_CLS_java_io_BufferedOutputStream, &MCJ_CLS_java_io_DataInputStream,
            &MCJ_CLS_java_io_DataOutputStream, &MCJ_CLS_java_io_PrintStream, &MCJ_CLS_java_io_Reader,
            &MCJ_CLS_java_io_Writer, &MCJ_CLS_java_io_InputStreamReader, &MCJ_CLS_java_io_OutputStreamWriter,
            &MCJ_CLS_java_io_BufferedReader, &MCJ_CLS_java_io_BufferedWriter, &MCJ_CLS_java_io_StringReader,
            &MCJ_CLS_java_io_StringWriter, &MCJ_CLS_java_io_FileReader, &MCJ_CLS_java_io_FileWriter,
            &MCJ_CLS_java_io_PrintWriter, &MCJ_CLS_java_io_File,
            &MCJ_CLS_java_nio_charset_Charset, &MCJ_CLS_java_nio_charset_StandardCharsets,
            &MCJ_CLS_java_nio_ByteOrder, &MCJ_CLS_java_nio_Buffer, &MCJ_CLS_java_nio_ByteBuffer,
            &MCJ_CLS_java_nio_CharBuffer, &MCJ_CLS_java_nio_IntBuffer, &MCJ_CLS_java_nio_file_Path,
            &MCJ_CLS_java_nio_file_Paths, &MCJ_CLS_java_nio_file_Files,
            &MCJ_CLS_java_util_concurrent_atomic_AtomicInteger, &MCJ_CLS_java_util_concurrent_atomic_AtomicLong,
            &MCJ_CLS_java_util_concurrent_atomic_AtomicBoolean, &MCJ_CLS_java_util_concurrent_atomic_AtomicReference,
            &MCJ_CLS_java_util_concurrent_locks_ReentrantLock, &MCJ_CLS_java_util_concurrent_CountDownLatch,
            &MCJ_CLS_java_util_concurrent_Semaphore, &MCJ_CLS_java_util_concurrent_ConcurrentHashMap,
            &MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue, &MCJ_CLS_java_util_concurrent_CopyOnWriteArrayList,
            &MCJ_CLS_java_util_concurrent_LinkedBlockingQueue, &MCJ_CLS_java_util_concurrent_TimeUnit,
            &MCJ_CLS_java_util_concurrent_Callable, &MCJ_CLS_java_util_concurrent_Future,
            &MCJ_CLS_java_util_concurrent_ExecutorService, &MCJ_CLS_java_util_concurrent_Executors,
            &MCJ_CLS_java_math_BigInteger, &MCJ_CLS_java_math_BigDecimal, &MCJ_CLS_java_math_RoundingMode,
            &MCJ_CLS_java_math_MathContext, &MCJ_CLS_java_util_zip_CRC32, &MCJ_CLS_java_util_zip_Adler32,
            &MCJ_CLS_java_util_zip_Deflater, &MCJ_CLS_java_util_zip_Inflater,
            &MCJ_CLS_java_util_zip_GZIPOutputStream, &MCJ_CLS_java_util_zip_GZIPInputStream,
            &MCJ_CLS_java_util_zip_ZipEntry, &MCJ_CLS_java_util_zip_ZipInputStream,
            &MCJ_CLS_java_util_zip_ZipOutputStream,
            &MCJ_CLS_java_lang_reflect_Field, &MCJ_CLS_java_lang_reflect_Method,
            &MCJ_CLS_java_lang_reflect_Constructor, &MCJ_CLS_java_lang_reflect_Array,
            &MCJ_CLS_java_lang_reflect_Modifier, &MCJ_CLS_java_lang_invoke_MethodType,
            &MCJ_CLS_java_lang_invoke_MethodHandle, &MCJ_CLS_java_lang_invoke_MethodHandles,
            &MCJ_CLS_java_lang_invoke_MethodHandles_Lookup,
            &MCJ_CLS_java_lang_Package, &MCJ_CLS_java_io_UTFDataFormatException,
            &MCJ_CLS_java_io_ObjectStreamClass, &MCJ_CLS_java_lang_ref_Reference,
            &MCJ_CLS_java_lang_ref_WeakReference, &MCJ_CLS_java_lang_ref_SoftReference,
            &MCJ_CLS_java_lang_ref_PhantomReference, &MCJ_CLS_java_lang_ref_ReferenceQueue,
            &MCJ_CLS_java_util_concurrent_CyclicBarrier, &MCJ_CLS_java_util_concurrent_BrokenBarrierException,
            &MCJ_CLS_java_util_concurrent_PriorityBlockingQueue, &MCJ_CLS_java_util_EnumSet,
            &MCJ_CLS_java_util_stream_Stream, &MCJ_CLS_java_util_stream_IntStream,
            &MCJ_CLS_java_util_stream_Collectors, &MCJ_CLS_java_util_stream_Collector,
            &MCJ_CLS_java_nio_InvalidMarkException, &MCJ_CLS_java_lang_System_Logger,
            &MCJ_CLS_java_lang_System_Logger_Level, &MCJ_CLS_java_io_ObjectStreamField,
            &MCJ_CLS_java_nio_ShortBuffer, &MCJ_CLS_java_nio_LongBuffer,
            &MCJ_CLS_java_nio_FloatBuffer, &MCJ_CLS_java_nio_DoubleBuffer,
            &MCJ_CLS_java_nio_charset_CharsetDecoder, &MCJ_CLS_java_nio_charset_CharsetEncoder,
            &MCJ_CLS_java_nio_charset_CodingErrorAction, &MCJ_CLS_java_nio_charset_CoderResult,
            &MCJ_CLS_java_nio_charset_CharacterCodingException, &MCJ_CLS_java_nio_charset_MalformedInputException,
            &MCJ_CLS_java_nio_charset_UnmappableCharacterException,
            &MCJ_CLS_java_util_concurrent_locks_Lock, &MCJ_CLS_java_util_concurrent_locks_ReadWriteLock,
            &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock,
            &MCJ_CLS_java_lang_Character_UnicodeBlock, &MCJ_CLS_java_util_regex_MatchResult,
            &MCJ_CLS_java_util_stream_Collector_Characteristics,
            &MCJ_CLS_java_util_concurrent_ArrayBlockingQueue, &MCJ_CLS_java_util_concurrent_LinkedBlockingDeque,
            &MCJ_CLS_java_util_concurrent_LinkedTransferQueue, &MCJ_CLS_java_util_concurrent_SynchronousQueue,
            &MCJ_CLS_java_util_Enumeration, &MCJ_CLS_java_net_URLDecoder, &MCJ_CLS_java_util_EnumMap,
            &MCJ_CLS_java_util_AbstractCollection, &MCJ_CLS_java_util_AbstractList,
            &MCJ_CLS_java_util_AbstractSet, &MCJ_CLS_java_util_AbstractQueue, &MCJ_CLS_java_util_AbstractMap,
            &MCJ_CLS_java_lang_annotation_Annotation, &MCJ_CLS_java_lang_reflect_Type,
            &MCJ_CLS_java_util_concurrent_ConcurrentMap,
            &MCJ_CLS_java_io_Console, &MCJ_CLS_java_io_PushbackInputStream, &MCJ_CLS_java_io_RandomAccessFile,
            &MCJ_CLS_java_lang_SecurityManager, &MCJ_CLS_java_net_URL, &MCJ_CLS_java_nio_channels_FileChannel,
            &MCJ_CLS_java_nio_file_CopyOption, &MCJ_CLS_java_nio_file_StandardCopyOption, &MCJ_CLS_java_nio_file_LinkOption,
            &MCJ_CLS_java_text_MessageFormat, &MCJ_CLS_java_time_Instant,
            &MCJ_CLS_java_util_concurrent_Phaser,
            &MCJ_CLS_java_util_jar_Manifest, &MCJ_CLS_java_util_jar_Attributes, &MCJ_CLS_java_util_jar_Attributes_Name,
            &MCJ_CLS_java_util_logging_Logger, &MCJ_CLS_java_util_logging_Level, &MCJ_CLS_java_util_stream_LongStream,
            &MCJ_CLS_java_security_GeneralSecurityException, &MCJ_CLS_java_security_DigestException,
            &MCJ_CLS_java_security_InvalidAlgorithmParameterException, &MCJ_CLS_java_security_InvalidKeyException,
            &MCJ_CLS_java_security_KeyStoreException, &MCJ_CLS_java_security_NoSuchAlgorithmException,
            &MCJ_CLS_java_security_NoSuchProviderException, &MCJ_CLS_java_security_SignatureException,
            &MCJ_CLS_java_security_UnrecoverableKeyException, &MCJ_CLS_java_security_AccessController,
            &MCJ_CLS_java_security_PrivilegedAction, &MCJ_CLS_java_security_Key,
            &MCJ_CLS_java_security_PublicKey, &MCJ_CLS_java_security_PrivateKey,
            &MCJ_CLS_java_security_Principal, &MCJ_CLS_java_security_Provider, &MCJ_CLS_java_security_Security,
            &MCJ_CLS_java_security_MessageDigest, &MCJ_CLS_java_security_Signature,
            &MCJ_CLS_java_security_KeyFactory, &MCJ_CLS_java_security_KeyStore,
            &MCJ_CLS_java_security_cert_Certificate, &MCJ_CLS_java_security_cert_X509Certificate,
            &MCJ_CLS_java_security_cert_CertificateFactory, &MCJ_CLS_java_security_cert_CertificateException,
            &MCJ_CLS_java_security_cert_CertificateEncodingException, &MCJ_CLS_java_security_cert_CertificateExpiredException,
            &MCJ_CLS_java_security_cert_CertificateNotYetValidException, &MCJ_CLS_java_security_cert_CertificateParsingException,
            &MCJ_CLS_java_security_interfaces_RSAKey, &MCJ_CLS_java_security_interfaces_ECKey,
            &MCJ_CLS_java_security_interfaces_DSAKey, &MCJ_CLS_java_security_interfaces_DSAParams,
            &MCJ_CLS_java_security_spec_KeySpec, &MCJ_CLS_java_security_spec_AlgorithmParameterSpec,
            &MCJ_CLS_java_security_spec_EncodedKeySpec, &MCJ_CLS_java_security_spec_PKCS8EncodedKeySpec,
            &MCJ_CLS_java_security_spec_X509EncodedKeySpec, &MCJ_CLS_java_security_spec_MGF1ParameterSpec,
            &MCJ_CLS_java_security_spec_PSSParameterSpec, &MCJ_CLS_java_security_spec_ECParameterSpec,
            &MCJ_CLS_java_security_spec_InvalidKeySpecException, &MCJ_CLS_javax_security_auth_x500_X500Principal,
            &MCJ_CLS_javax_crypto_SecretKey, &MCJ_CLS_javax_crypto_SecretKeyFactory,
            &MCJ_CLS_javax_crypto_EncryptedPrivateKeyInfo, &MCJ_CLS_javax_crypto_spec_PBEKeySpec,
            &MCJ_CLS_org_conscrypt_NativeCrypto, &MCJ_CLS_java_util_concurrent_RejectedExecutionHandler,
            &MCJ_CLS_java_util_concurrent_ThreadPoolExecutor,
            &MCJ_CLS_java_util_concurrent_ThreadPoolExecutor_CallerRunsPolicy,
            &MCJ_CLS_java_io_ObjectOutputStream, &MCJ_CLS_java_io_UncheckedIOException,
            &MCJ_CLS_java_lang_InternalError, &MCJ_CLS_java_lang_TypeNotPresentException,
            &MCJ_CLS_java_lang_reflect_GenericSignatureFormatError, &MCJ_CLS_java_lang_annotation_RetentionPolicy,
            &MCJ_CLS_java_net_URI, &MCJ_CLS_java_nio_MappedByteBuffer, &MCJ_CLS_java_nio_channels_FileChannel_MapMode,
            &MCJ_CLS_java_nio_file_FileSystem, &MCJ_CLS_java_nio_file_FileSystems, &MCJ_CLS_java_nio_file_FileSystemException,
            &MCJ_CLS_java_nio_file_OpenOption, &MCJ_CLS_java_nio_file_StandardOpenOption,
            &MCJ_CLS_java_nio_file_FileVisitOption, &MCJ_CLS_java_nio_file_FileVisitResult,
            &MCJ_CLS_java_security_PrivilegedExceptionAction, &MCJ_CLS_java_util_AbstractMap_SimpleImmutableEntry,
            &MCJ_CLS_java_util_AbstractSequentialList, &MCJ_CLS_java_util_ServiceLoader,
            &MCJ_CLS_java_util_Spliterator, &MCJ_CLS_java_util_Spliterator_OfInt,
            &MCJ_CLS_java_util_Spliterators, &MCJ_CLS_java_util_Spliterators_AbstractSpliterator,
            &MCJ_CLS_java_util_concurrent_ConcurrentHashMap_KeySetView, &MCJ_CLS_java_util_concurrent_ForkJoinPool,
            &MCJ_CLS_java_util_concurrent_AbstractExecutorService, &MCJ_CLS_java_util_concurrent_CancellationException,
            &MCJ_CLS_java_util_concurrent_RejectedExecutionException, &MCJ_CLS_java_util_concurrent_ConcurrentLinkedDeque,
            &MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap, &MCJ_CLS_java_util_concurrent_ConcurrentSkipListSet,
            &MCJ_CLS_java_util_concurrent_locks_AbstractOwnableSynchronizer, &MCJ_CLS_java_util_stream_BaseStream,
            &MCJ_CLS_java_util_stream_StreamSupport, &MCJ_CLS_java_util_zip_ZipFile,
            &MCJ_CLS_javax_xml_stream_XMLInputFactory, &MCJ_CLS_javax_xml_stream_XMLStreamReader,
            &MCJ_CLS_sun_misc_Unsafe,
        };
        for (const McjClassInfo* ci : builtins) reg(ci);
    }
};

ClassRegistry& class_registry() {
    static ClassRegistry r;
    return r;
}

static const char* dup_cstr(const std::string& s) {
    char* p = new char[s.size() + 1];
    std::memcpy(p, s.data(), s.size() + 1);
    return p;
}

static std::string internal_to_dot(std::string_view in) {
    std::string out(in);
    for (char& c : out) if (c == '/') c = '.';
    return out;
}

static std::string dot_to_internal(std::string_view in) {
    std::string out(in);
    for (char& c : out) if (c == '.') c = '/';
    return out;
}

} // namespace

void mcj_register_class(const McjClassInfo* ci) {
    if (!ci) return;
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    if (ci->name) reg.by_internal[ci->name] = ci;
    if (ci->dot_name) reg.by_dot[ci->dot_name] = ci;
}

const McjClassInfo* mcj_array_class(const McjClassInfo* comp) {
    if (!comp) comp = &MCJ_CLS_java_lang_Object;
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    auto it = reg.array_of.find(comp);
    if (it != reg.array_of.end()) return it->second;

    std::string iname = "[";
    std::string dname = "[";
    if (comp->array_dims > 0) {
        iname += comp->name;
        dname += comp->dot_name;
    } else if (comp->prim_kind != MCJ_PRIM_REF) {
        iname += comp->name;
        dname += comp->name;
    } else {
        iname += "L";
        iname += comp->name;
        iname += ";";
        dname += "L";
        dname += comp->dot_name;
        dname += ";";
    }

    auto* ci = new McjClassInfo{
        reg.dynamic_cid.fetch_add(1, std::memory_order_relaxed),
        dup_cstr(iname),
        dup_cstr(dname),
        MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_CLS_ARRAY | MCJ_CLS_CLONEABLE,
        &MCJ_CLS_java_lang_Object,
        kArrayIfaces,
        2,
        comp,
        comp->array_dims > 0 ? comp->element_type : comp,
        static_cast<uint8_t>(comp->array_dims + 1),
        MCJ_PRIM_REF,
        sizeof(McjObjArray),
        nullptr,
        nullptr,
        nullptr,
        0,
        nullptr,
        0,
        nullptr,
    };
    reg.array_of[comp] = ci;
    reg.by_internal[iname] = ci;
    reg.by_dot[dname] = ci;
    return ci;
}

const McjClassInfo* mcj_find_class_info_exact(const char* name) {
    if (!name || !*name) return nullptr;
    std::string s(name);
    if (s[0] == '[') {
        std::string sub = s.substr(1);
        const McjClassInfo* comp = nullptr;
        if (sub.size() == 1) {
            comp = mcj_find_class_info_exact(sub.c_str());
        } else if (sub[0] == '[') {
            comp = mcj_find_class_info_exact(sub.c_str());
        } else if (sub.size() >= 3 && sub.front() == 'L' && sub.back() == ';') {
            std::string inner = sub.substr(1, sub.size() - 2);
            comp = mcj_find_class_info_exact(inner.c_str());
        }
        return comp ? mcj_array_class(comp) : nullptr;
    }
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    auto it = reg.by_internal.find(s);
    if (it != reg.by_internal.end()) return it->second;
    auto it2 = reg.by_dot.find(s);
    if (it2 != reg.by_dot.end()) return it2->second;
    std::string in = dot_to_internal(s);
    auto it3 = reg.by_internal.find(in);
    if (it3 != reg.by_internal.end()) return it3->second;
    return nullptr;
}

const McjClassInfo* mcj_find_class_info(const char* internal_name) {
    if (!internal_name || !*internal_name) return &MCJ_CLS_java_lang_Object;
    if (const McjClassInfo* found = mcj_find_class_info_exact(internal_name)) return found;

    std::string s(internal_name);
    if (s[0] == '[') {
        std::string sub = s.substr(1);
        const McjClassInfo* comp = nullptr;
        if (sub.size() >= 3 && sub.front() == 'L' && sub.back() == ';') {
            comp = mcj_find_class_info(sub.substr(1, sub.size() - 2).c_str());
        } else {
            comp = mcj_find_class_info(sub.c_str());
        }
        return mcj_array_class(comp);
    }

    // Create stub McjClassInfo for unknown external class so casts/metadata still work
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    std::string in = dot_to_internal(s);
    auto it = reg.by_internal.find(in);
    if (it != reg.by_internal.end()) return it->second;
    std::string dn = internal_to_dot(in);
    auto* ci = new McjClassInfo{
        reg.dynamic_cid.fetch_add(1, std::memory_order_relaxed),
        dup_cstr(in),
        dup_cstr(dn),
        MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Object,
        nullptr,
        0,
        nullptr,
        nullptr,
        0,
        MCJ_PRIM_REF,
        sizeof(McjObj),
        nullptr,
        nullptr,
        nullptr,
        0,
        nullptr,
        0,
        nullptr,
    };
    reg.by_internal[in] = ci;
    reg.by_dot[dn] = ci;
    return ci;
}

static bool mcj_is_assignable_iface_slow(const McjClassInfo* target, const McjClassInfo* src,
                                         const McjClassInfo** seen, uint32_t& seen_n, uint32_t seen_cap) {
    if (!src) return false;
    for (uint32_t i = 0; i < seen_n; ++i) {
        if (seen[i] == src) return false;
    }
    if (seen_n < seen_cap) seen[seen_n++] = src;
    for (const McjClassInfo* cur = src; cur; cur = cur->super_class) {
        if (cur == target || cur->cls_id == target->cls_id) return true;
        for (uint32_t i = 0; i < cur->interface_count; ++i) {
            if (mcj_is_assignable_iface_slow(target, cur->interfaces[i], seen, seen_n, seen_cap)) return true;
        }
    }
    return false;
}

bool mcj_is_assignable_from(const McjClassInfo* target, const McjClassInfo* src) {
    if (!target || !src) return false;
    if (target == src || target->cls_id == src->cls_id) return true;
    // Primitives are only assignable to themselves (handled above)
    if (target->prim_kind != MCJ_PRIM_REF || src->prim_kind != MCJ_PRIM_REF) return false;
    // Everything non-primitive is assignable to java.lang.Object
    if (target->cls_id == MCJ_CID_OBJECT) return true;
    // Arrays (JVMS §6.5 instanceof / checkcast)
    if (src->array_dims > 0) {
        if (target->cls_id == MCJ_CID_CLONEABLE || target->cls_id == MCJ_CID_SERIALIZABLE) {
            return true;
        }
        if (target->array_dims > 0) {
            const McjClassInfo* sc = src->component_type;
            const McjClassInfo* tc = target->component_type;
            if (!sc || !tc) return false;
            if (sc->prim_kind != MCJ_PRIM_REF || tc->prim_kind != MCJ_PRIM_REF) {
                return sc == tc || sc->cls_id == tc->cls_id;
            }
            return mcj_is_assignable_from(tc, sc);
        }
        return false;
    }
    if (target->array_dims > 0) return false;

    // Fast lock-free thread-local direct-mapped cache for non-array (src, target) pairs.
    struct AssignSlot {
        uint64_t key;
        uint8_t val;
    };
    constexpr uint32_t kCacheMask = 4095u;
    static thread_local AssignSlot cache[kCacheMask + 1u]{};
    int32_t scid = src->cls_id;
    int32_t tcid = target->cls_id;
    if (scid != 0 && tcid != 0) {
        uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(scid)) << 32) |
                       static_cast<uint64_t>(static_cast<uint32_t>(tcid));
        uint32_t slot = static_cast<uint32_t>((key ^ (key >> 17) ^ (key >> 33)) * 2654435761u) & kCacheMask;
        if (cache[slot].key == key) return cache[slot].val != 0;
        bool res = false;
        // Superclass chain first (avoids touching interfaces when target is a concrete class).
        for (const McjClassInfo* cur = src->super_class; cur; cur = cur->super_class) {
            if (cur == target || cur->cls_id == tcid) { res = true; break; }
        }
        if (!res && (tcid >= MCJ_CID_USER_BASE || (target->flags & MCJ_ACC_INTERFACE) != 0)) {
            const McjClassInfo* seen[64];
            uint32_t seen_n = 0;
            for (const McjClassInfo* cur = src; cur && !res; cur = cur->super_class) {
                for (uint32_t i = 0; i < cur->interface_count; ++i) {
                    if (mcj_is_assignable_iface_slow(target, cur->interfaces[i], seen, seen_n, 64)) {
                        res = true;
                        break;
                    }
                }
            }
        }
        cache[slot].key = key;
        cache[slot].val = res ? 1u : 0u;
        return res;
    }

    // Fallback when either cls_id is 0.
    const McjClassInfo* seen[64];
    uint32_t seen_n = 0;
    return mcj_is_assignable_iface_slow(target, src, seen, seen_n, 64);
}

int32_t mcj_instanceof(McjObj* obj, const McjClassInfo* target) {
    if (!obj || !target) return 0;
    return mcj_is_assignable_from(target, obj->klass) ? 1 : 0;
}

McjObj* mcj_checkcast(McjObj* obj, const McjClassInfo* target) {
    if (!obj) return nullptr;
    if (!target || mcj_is_assignable_from(target, obj->klass)) return obj;
    mcj_throw_class_cast(obj->klass, target);
}

McjClass* mcj_get_class_obj(const McjClassInfo* ci) {
    if (!ci) ci = &MCJ_CLS_java_lang_Object;
    if (ci->java_class_obj) return ci->java_class_obj;
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!ci->java_class_obj) {
        auto* c = new McjClass(ci);
        mcj_gc_pin_object(c);
        ci->java_class_obj = c;
    }
    return ci->java_class_obj;
}

// ===========================================================================
// 8. Throwable, StackTraceElement & Exception Throwing Helpers
// ===========================================================================
McjThrowable::McjThrowable(const McjClassInfo* k, McjString* msg, McjObj* c)
    : McjObj(k), detail_message(msg), cause(c), cause_initialized(c != nullptr) {
    capture_stack_trace();
}

void McjThrowable::capture_stack_trace() {
    stack_trace.clear();
    int depth = 0;
    for (McjStackFrame* f = tl_stack_top; f && depth < 128; f = f->prev, ++depth) {
        if (!f->meta) continue;
        McjStackTraceEntry e;
        e.class_name = f->meta->class_dot_name ? f->meta->class_dot_name : "";
        e.method_name = f->meta->method_name ? f->meta->method_name : "";
        e.file_name = f->meta->source_file ? f->meta->source_file : "";
        e.line_number = f->pc_ptr ? resolve_line_for_pc(f->meta, *f->pc_ptr) : -1;
        stack_trace.push_back(std::move(e));
    }
}

McjString* McjThrowable::j_toString() {
    if (klass && klass->hooks && klass->hooks->j_toString) {
        return static_cast<McjString*>(klass->hooks->j_toString(this));
    }
    std::string s = (klass && klass->dot_name) ? klass->dot_name : "java.lang.Throwable";
    if (detail_message) {
        s += ": ";
        s += detail_message->to_utf8();
    }
    return mcj_str_from_utf8(s);
}

void McjThrowable::mcj_trace(McjGcVisitor& v) {
    v.visit(detail_message);
    v.visit(cause);
    for (McjObj* sup : suppressed) v.visit(sup);
}

struct McjStackTraceElementObj : McjObj {
    McjString* cls_name = nullptr;
    McjString* method_name = nullptr;
    McjString* file_name = nullptr;
    int32_t line_number = -1;

    McjStackTraceElementObj() : McjObj(&MCJ_CLS_java_lang_StackTraceElement) {}

    McjString* j_toString() override {
        std::string s;
        if (cls_name) s += cls_name->to_utf8();
        s += ".";
        if (method_name) s += method_name->to_utf8();
        s += "(";
        if (line_number == -2) {
            s += "Native Method";
        } else if (file_name && file_name->length() > 0) {
            s += file_name->to_utf8();
            if (line_number >= 0) {
                s += ":";
                s += std::to_string(line_number);
            }
        } else {
            s += "Unknown Source";
        }
        s += ")";
        return mcj_str_from_utf8(s);
    }

    bool j_equals(McjObj* other) override {
        if (!other || other->klass->cls_id != MCJ_CID_STACK_TRACE_ELEMENT) return false;
        auto* o = static_cast<McjStackTraceElementObj*>(other);
        auto eq_str = [](McjString* a, McjString* b) {
            if (a == b) return true;
            if (!a || !b) return false;
            return a->data == b->data;
        };
        return line_number == o->line_number && eq_str(cls_name, o->cls_name) &&
               eq_str(method_name, o->method_name) && eq_str(file_name, o->file_name);
    }

    int32_t j_hashCode() override {
        uint32_t h = 31u * (cls_name ? uint32_t(cls_name->j_hashCode()) : 0u) +
                     (method_name ? uint32_t(method_name->j_hashCode()) : 0u);
        h = 31u * h + (file_name ? uint32_t(file_name->j_hashCode()) : 0u);
        h = 31u * h + uint32_t(line_number);
        return static_cast<int32_t>(h);
    }

    void mcj_trace(McjGcVisitor& v) override {
        v.visit(cls_name);
        v.visit(method_name);
        v.visit(file_name);
    }
};

static McjThrowable* make_ex(const McjClassInfo* cls, const char* msg) {
    return mcj_alloc<McjThrowable>(cls, msg ? mcj_str_from_utf8(msg) : nullptr, nullptr);
}

[[noreturn]] void mcj_throw(McjObj* ex) {
    if (!ex) mcj_throw_npe("Cannot throw exception because exception is null");
    throw ex;
}

[[noreturn]] void mcj_throw_npe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_NullPointerException, detail));
}
[[noreturn]] void mcj_throw_arith(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_ArithmeticException, detail));
}
[[noreturn]] void mcj_throw_aioobe(int32_t idx, int32_t len) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "Index %d out of bounds for length %d", idx, len);
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_ArrayIndexOutOfBoundsException, buf));
}
[[noreturn]] void mcj_throw_sioobe(int32_t idx, int32_t len) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "Index %d out of bounds for length %d", idx, len);
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_StringIndexOutOfBoundsException, buf));
}
[[noreturn]] void mcj_throw_sioobe_range(int32_t start, int32_t end, int32_t len) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "Range [%d, %d) out of bounds for length %d", start, end, len);
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_StringIndexOutOfBoundsException, buf));
}
[[noreturn]] void mcj_throw_sioobe_msg(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_StringIndexOutOfBoundsException, detail));
}
[[noreturn]] void mcj_throw_oom(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_OutOfMemoryError, detail));
}
[[noreturn]] void mcj_throw_utf_data_format(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_io_UTFDataFormatException, detail));
}

McjObj* mcj_new_UTFDataFormatException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_io_UTFDataFormatException); }
McjObj* mcj_new_BrokenBarrierException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_util_concurrent_BrokenBarrierException); }
McjObj* mcj_new_InvalidMarkException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_InvalidMarkException); }
McjObj* mcj_new_CharacterCodingException() { return mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_charset_CharacterCodingException); }
#define MCJ_PA_EX_FAC(Name, Cls) McjObj* mcj_new_##Name() { return mcj_alloc<McjThrowable>(&Cls); }
MCJ_PA_EX_FAC(GeneralSecurityException, MCJ_CLS_java_security_GeneralSecurityException)
MCJ_PA_EX_FAC(DigestException, MCJ_CLS_java_security_DigestException)
MCJ_PA_EX_FAC(InvalidAlgorithmParameterException, MCJ_CLS_java_security_InvalidAlgorithmParameterException)
MCJ_PA_EX_FAC(InvalidKeyException, MCJ_CLS_java_security_InvalidKeyException)
MCJ_PA_EX_FAC(KeyStoreException, MCJ_CLS_java_security_KeyStoreException)
MCJ_PA_EX_FAC(NoSuchAlgorithmException, MCJ_CLS_java_security_NoSuchAlgorithmException)
MCJ_PA_EX_FAC(NoSuchProviderException, MCJ_CLS_java_security_NoSuchProviderException)
MCJ_PA_EX_FAC(SignatureException, MCJ_CLS_java_security_SignatureException)
MCJ_PA_EX_FAC(UnrecoverableKeyException, MCJ_CLS_java_security_UnrecoverableKeyException)
MCJ_PA_EX_FAC(CertificateException, MCJ_CLS_java_security_cert_CertificateException)
MCJ_PA_EX_FAC(CertificateEncodingException, MCJ_CLS_java_security_cert_CertificateEncodingException)
MCJ_PA_EX_FAC(CertificateExpiredException, MCJ_CLS_java_security_cert_CertificateExpiredException)
MCJ_PA_EX_FAC(CertificateNotYetValidException, MCJ_CLS_java_security_cert_CertificateNotYetValidException)
MCJ_PA_EX_FAC(CertificateParsingException, MCJ_CLS_java_security_cert_CertificateParsingException)
MCJ_PA_EX_FAC(InvalidKeySpecException, MCJ_CLS_java_security_spec_InvalidKeySpecException)
MCJ_PA_EX_FAC(UncheckedIOException, MCJ_CLS_java_io_UncheckedIOException)
MCJ_PA_EX_FAC(InternalError, MCJ_CLS_java_lang_InternalError)
MCJ_PA_EX_FAC(TypeNotPresentException, MCJ_CLS_java_lang_TypeNotPresentException)
MCJ_PA_EX_FAC(GenericSignatureFormatError, MCJ_CLS_java_lang_reflect_GenericSignatureFormatError)
MCJ_PA_EX_FAC(FileSystemException, MCJ_CLS_java_nio_file_FileSystemException)
MCJ_PA_EX_FAC(CancellationException, MCJ_CLS_java_util_concurrent_CancellationException)
MCJ_PA_EX_FAC(RejectedExecutionException, MCJ_CLS_java_util_concurrent_RejectedExecutionException)
#undef MCJ_PA_EX_FAC

void rt_IllegalCharsetNameException_init_S(McjObj* self, McjObj* name) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = name ? static_cast<McjString*>(name) : mcj_str_literal("null", 4);
    t->capture_stack_trace();
}
McjObj* rt_IllegalCharsetNameException_getCharsetName(McjObj* self) {
    return static_cast<McjThrowable*>(mcj_check_null(self))->detail_message;
}
void rt_UnsupportedCharsetException_init_S(McjObj* self, McjObj* name) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = name ? static_cast<McjString*>(name) : mcj_str_literal("null", 4);
    t->capture_stack_trace();
}

namespace {
// IMPORTANT: referent MUST be the first field right after McjObj so GC sweep clearing works!
struct McjRefObj : McjObj {
    McjObj* referent = nullptr;
    McjObj* queue = nullptr;
    bool enqueued = false;
    explicit McjRefObj(const McjClassInfo* k) : McjObj(k) {}
    void mcj_trace(McjGcVisitor& v) override {
        // Deliberately do NOT trace referent (weak/soft/phantom)!
        v.visit(queue);
    }
};
struct McjRefQueueObj : McjObj {
    McjRefQueueObj() : McjObj(&MCJ_CLS_java_lang_ref_ReferenceQueue) {}
};
} // namespace

McjObj* mcj_new_WeakReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_WeakReference); }
McjObj* mcj_new_SoftReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_SoftReference); }
McjObj* mcj_new_PhantomReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_PhantomReference); }
McjObj* mcj_new_ReferenceQueue() { return mcj_alloc<McjRefQueueObj>(); }
void rt_Reference_init_O(McjObj* self, McjObj* referent) {
    static_cast<McjRefObj*>(mcj_check_null(self))->referent = referent;
}
void rt_Reference_init_OQ(McjObj* self, McjObj* referent, McjObj* queue) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    r->referent = referent;
    r->queue = queue;
}
McjObj* rt_Reference_get(McjObj* self) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    if (r->klass->cls_id == MCJ_CID_PHANTOM_REFERENCE) return nullptr;
    return r->referent;
}
void rt_Reference_clear(McjObj* self) { static_cast<McjRefObj*>(mcj_check_null(self))->referent = nullptr; }
int32_t rt_Reference_enqueue(McjObj* self) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    r->referent = nullptr;
    if (!r->queue || r->enqueued) return 0;
    r->enqueued = true;
    return 1;
}
int32_t rt_Reference_isEnqueued(McjObj* self) {
    return static_cast<McjRefObj*>(mcj_check_null(self))->enqueued ? 1 : 0;
}
int32_t rt_Reference_refersTo(McjObj* self, McjObj* obj) {
    return static_cast<McjRefObj*>(mcj_check_null(self))->referent == obj ? 1 : 0;
}
void rt_Reference_reachabilityFence(McjObj* ref) {
    volatile McjObj* volatile sink = ref;
    (void)sink;
}
void rt_ReferenceQueue_init(McjObj* self) { mcj_check_null(self); }
McjObj* rt_ReferenceQueue_poll(McjObj* self) { mcj_check_null(self); return nullptr; }
McjObj* rt_ReferenceQueue_remove(McjObj* self) { mcj_check_null(self); return nullptr; }
[[noreturn]] void mcj_throw_ioobe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_IndexOutOfBoundsException, detail));
}
[[noreturn]] void mcj_throw_neg_array_size(int32_t size) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%d", size);
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_NegativeArraySizeException, buf));
}
[[noreturn]] void mcj_throw_array_store(const McjClassInfo* val_cls, const McjClassInfo* comp_cls) {
    std::string msg;
    if (val_cls && val_cls->dot_name) {
        msg = val_cls->dot_name;
        if (comp_cls && comp_cls->dot_name) {
            msg += " cannot be stored in an array of type ";
            msg += comp_cls->dot_name;
        }
    }
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_ArrayStoreException, msg.empty() ? nullptr : msg.c_str()));
}
[[noreturn]] void mcj_throw_class_cast(const McjClassInfo* from, const McjClassInfo* to) {
    std::string msg = "class ";
    msg += (from && from->dot_name) ? from->dot_name : "<unknown>";
    msg += " cannot be cast to class ";
    msg += (to && to->dot_name) ? to->dot_name : "<unknown>";
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_ClassCastException, msg.c_str()));
}
[[noreturn]] void mcj_throw_abstract_method(const char* name) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_AbstractMethodError, name));
}
[[noreturn]] void mcj_throw_no_such_method(const char* name) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_NoSuchMethodError, name));
}
[[noreturn]] void mcj_throw_no_class_def(const char* name) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_NoClassDefFoundError, name));
}
[[noreturn]] void mcj_throw_icce(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_IncompatibleClassChangeError, detail));
}
[[noreturn]] void mcj_throw_illegal_monitor_state(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_IllegalMonitorStateException, detail));
}
[[noreturn]] void mcj_throw_iae(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_IllegalArgumentException, detail));
}
[[noreturn]] void mcj_throw_ise(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_IllegalStateException, detail));
}
[[noreturn]] void mcj_throw_nfe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_NumberFormatException, detail));
}
[[noreturn]] void mcj_throw_uoe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_UnsupportedOperationException, detail));
}
[[noreturn]] void mcj_throw_nsee(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_util_NoSuchElementException, detail));
}
[[noreturn]] void mcj_throw_cme(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_util_ConcurrentModificationException, detail));
}
[[noreturn]] void mcj_throw_ioe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_io_IOException, detail));
}
[[noreturn]] void mcj_throw_fnfe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_io_FileNotFoundException, detail));
}
[[noreturn]] void mcj_throw_eofe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_io_EOFException, detail));
}
[[noreturn]] void mcj_throw_clone_not_supported(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_CloneNotSupportedException, detail));
}
[[noreturn]] void mcj_throw_interrupted(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_InterruptedException, detail));
}
[[noreturn]] void mcj_throw_cnfe(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_ClassNotFoundException, detail));
}
[[noreturn]] void mcj_throw_unsatisfied_link(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_UnsatisfiedLinkError, detail));
}
[[noreturn]] void mcj_throw_security(const char* detail) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_SecurityException, detail));
}
[[noreturn]] void mcj_throw_buffer_overflow() {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_nio_BufferOverflowException, nullptr));
}
[[noreturn]] void mcj_throw_buffer_underflow() {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_nio_BufferUnderflowException, nullptr));
}
[[noreturn]] void mcj_throw_pattern_syntax(const char* msg) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_util_regex_PatternSyntaxException, msg));
}
[[noreturn]] void mcj_throw_zip(const char* msg) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_util_zip_ZipException, msg));
}
[[noreturn]] void mcj_throw_data_format(const char* msg) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_util_zip_DataFormatException, msg));
}
[[noreturn]] void mcj_throw_stack_overflow() {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_lang_StackOverflowError, nullptr));
}
[[noreturn]] void mcj_throw_illegal_charset_name(const char* msg) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_nio_charset_IllegalCharsetNameException, msg));
}
[[noreturn]] void mcj_throw_unsupported_charset(const char* msg) {
    throw static_cast<McjObj*>(make_ex(&MCJ_CLS_java_nio_charset_UnsupportedCharsetException, msg));
}

// ===========================================================================
// 9. Factories for Object, Exceptions & StackTraceElement
// ===========================================================================
McjObj* mcj_new_Object() { return mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object); }
McjObj* mcj_new_StackTraceElement() { return mcj_alloc<McjStackTraceElementObj>(); }

#define MCJ_EX_FACTORY(name, ci) McjObj* mcj_new_##name() { return mcj_alloc<McjThrowable>(&ci); }
MCJ_EX_FACTORY(Throwable, MCJ_CLS_java_lang_Throwable)
MCJ_EX_FACTORY(Error, MCJ_CLS_java_lang_Error)
MCJ_EX_FACTORY(AssertionError, MCJ_CLS_java_lang_AssertionError)
MCJ_EX_FACTORY(VirtualMachineError, MCJ_CLS_java_lang_VirtualMachineError)
MCJ_EX_FACTORY(StackOverflowError, MCJ_CLS_java_lang_StackOverflowError)
MCJ_EX_FACTORY(OutOfMemoryError, MCJ_CLS_java_lang_OutOfMemoryError)
MCJ_EX_FACTORY(LinkageError, MCJ_CLS_java_lang_LinkageError)
MCJ_EX_FACTORY(NoClassDefFoundError, MCJ_CLS_java_lang_NoClassDefFoundError)
MCJ_EX_FACTORY(IncompatibleClassChangeError, MCJ_CLS_java_lang_IncompatibleClassChangeError)
MCJ_EX_FACTORY(NoSuchMethodError, MCJ_CLS_java_lang_NoSuchMethodError)
MCJ_EX_FACTORY(NoSuchFieldError, MCJ_CLS_java_lang_NoSuchFieldError)
MCJ_EX_FACTORY(AbstractMethodError, MCJ_CLS_java_lang_AbstractMethodError)
MCJ_EX_FACTORY(ExceptionInInitializerError, MCJ_CLS_java_lang_ExceptionInInitializerError)
MCJ_EX_FACTORY(UnsatisfiedLinkError, MCJ_CLS_java_lang_UnsatisfiedLinkError)
MCJ_EX_FACTORY(VerifyError, MCJ_CLS_java_lang_VerifyError)
MCJ_EX_FACTORY(BootstrapMethodError, MCJ_CLS_java_lang_BootstrapMethodError)
MCJ_EX_FACTORY(ClassFormatError, MCJ_CLS_java_lang_ClassFormatError)
MCJ_EX_FACTORY(IllegalAccessError, MCJ_CLS_java_lang_IllegalAccessError)
MCJ_EX_FACTORY(InstantiationError, MCJ_CLS_java_lang_InstantiationError)
MCJ_EX_FACTORY(Exception, MCJ_CLS_java_lang_Exception)
MCJ_EX_FACTORY(RuntimeException, MCJ_CLS_java_lang_RuntimeException)
MCJ_EX_FACTORY(NullPointerException, MCJ_CLS_java_lang_NullPointerException)
MCJ_EX_FACTORY(ArithmeticException, MCJ_CLS_java_lang_ArithmeticException)
MCJ_EX_FACTORY(ClassCastException, MCJ_CLS_java_lang_ClassCastException)
MCJ_EX_FACTORY(IndexOutOfBoundsException, MCJ_CLS_java_lang_IndexOutOfBoundsException)
MCJ_EX_FACTORY(ArrayIndexOutOfBoundsException, MCJ_CLS_java_lang_ArrayIndexOutOfBoundsException)
MCJ_EX_FACTORY(StringIndexOutOfBoundsException, MCJ_CLS_java_lang_StringIndexOutOfBoundsException)
MCJ_EX_FACTORY(ArrayStoreException, MCJ_CLS_java_lang_ArrayStoreException)
MCJ_EX_FACTORY(NegativeArraySizeException, MCJ_CLS_java_lang_NegativeArraySizeException)
MCJ_EX_FACTORY(IllegalArgumentException, MCJ_CLS_java_lang_IllegalArgumentException)
MCJ_EX_FACTORY(NumberFormatException, MCJ_CLS_java_lang_NumberFormatException)
MCJ_EX_FACTORY(IllegalStateException, MCJ_CLS_java_lang_IllegalStateException)
MCJ_EX_FACTORY(UnsupportedOperationException, MCJ_CLS_java_lang_UnsupportedOperationException)
MCJ_EX_FACTORY(ConcurrentModificationException, MCJ_CLS_java_util_ConcurrentModificationException)
MCJ_EX_FACTORY(NoSuchElementException, MCJ_CLS_java_util_NoSuchElementException)
MCJ_EX_FACTORY(SecurityException, MCJ_CLS_java_lang_SecurityException)
MCJ_EX_FACTORY(IllegalMonitorStateException, MCJ_CLS_java_lang_IllegalMonitorStateException)
MCJ_EX_FACTORY(PatternSyntaxException, MCJ_CLS_java_util_regex_PatternSyntaxException)
MCJ_EX_FACTORY(BufferOverflowException, MCJ_CLS_java_nio_BufferOverflowException)
MCJ_EX_FACTORY(BufferUnderflowException, MCJ_CLS_java_nio_BufferUnderflowException)
MCJ_EX_FACTORY(ReadOnlyBufferException, MCJ_CLS_java_nio_ReadOnlyBufferException)
MCJ_EX_FACTORY(CompletionException, MCJ_CLS_java_util_concurrent_CompletionException)
MCJ_EX_FACTORY(IllegalCharsetNameException, MCJ_CLS_java_nio_charset_IllegalCharsetNameException)
MCJ_EX_FACTORY(UnsupportedCharsetException, MCJ_CLS_java_nio_charset_UnsupportedCharsetException)
MCJ_EX_FACTORY(InterruptedException, MCJ_CLS_java_lang_InterruptedException)
MCJ_EX_FACTORY(CloneNotSupportedException, MCJ_CLS_java_lang_CloneNotSupportedException)
MCJ_EX_FACTORY(IOException, MCJ_CLS_java_io_IOException)
MCJ_EX_FACTORY(FileNotFoundException, MCJ_CLS_java_io_FileNotFoundException)
MCJ_EX_FACTORY(EOFException, MCJ_CLS_java_io_EOFException)
MCJ_EX_FACTORY(UnsupportedEncodingException, MCJ_CLS_java_io_UnsupportedEncodingException)
MCJ_EX_FACTORY(ZipException, MCJ_CLS_java_util_zip_ZipException)
MCJ_EX_FACTORY(DataFormatException, MCJ_CLS_java_util_zip_DataFormatException)
MCJ_EX_FACTORY(ReflectiveOperationException, MCJ_CLS_java_lang_ReflectiveOperationException)
MCJ_EX_FACTORY(ClassNotFoundException, MCJ_CLS_java_lang_ClassNotFoundException)
MCJ_EX_FACTORY(NoSuchMethodException, MCJ_CLS_java_lang_NoSuchMethodException)
MCJ_EX_FACTORY(NoSuchFieldException, MCJ_CLS_java_lang_NoSuchFieldException)
MCJ_EX_FACTORY(IllegalAccessException, MCJ_CLS_java_lang_IllegalAccessException)
MCJ_EX_FACTORY(InstantiationException, MCJ_CLS_java_lang_InstantiationException)
MCJ_EX_FACTORY(InvocationTargetException, MCJ_CLS_java_lang_reflect_InvocationTargetException)
MCJ_EX_FACTORY(ExecutionException, MCJ_CLS_java_util_concurrent_ExecutionException)
MCJ_EX_FACTORY(TimeoutException, MCJ_CLS_java_util_concurrent_TimeoutException)
MCJ_EX_FACTORY(NoSuchFileException, MCJ_CLS_java_nio_file_NoSuchFileException)
#undef MCJ_EX_FACTORY

// ===========================================================================
// 10. java.lang.Object, Throwable, Enum, StackTraceElement Methods
// ===========================================================================
void rt_Object_init(McjObj* /*self*/) {}
void rt_Record_init(McjObj* /*self*/) {}
McjObj* rt_Object_getClass(McjObj* self) { return mcj_get_class_obj(mcj_check_null(self)->klass); }
int32_t rt_Object_hashCode(McjObj* self) { return mcj_check_null(self)->j_hashCode(); }
int32_t rt_Object_equals(McjObj* self, McjObj* other) { return mcj_check_null(self)->j_equals(other) ? 1 : 0; }
McjObj* rt_Object_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }
McjObj* rt_Object_clone(McjObj* self) { return mcj_check_null(self)->j_clone(); }
void rt_Object_wait(McjObj* self) { mcj_object_wait(self, 0, 0); }
void rt_Object_wait_J(McjObj* self, int64_t ms) { mcj_object_wait(self, ms, 0); }
void rt_Object_wait_JI(McjObj* self, int64_t ms, int32_t ns) { mcj_object_wait(self, ms, ns); }
void rt_Object_notify(McjObj* self) { mcj_object_notify(self); }
void rt_Object_notifyAll(McjObj* self) { mcj_object_notify_all(self); }
void rt_Object_finalize(McjObj* /*self*/) {}
void rt_Runnable_run(McjObj* self) { mcj_check_null(self)->j_run(); }
int32_t rt_Comparable_compareTo(McjObj* self, McjObj* other) { return mcj_check_null(self)->j_compareTo(other); }
void rt_AutoCloseable_close(McjObj* self) { mcj_check_null(self)->j_close(); }
void rt_Flushable_flush(McjObj* self) {
    mcj_check_null(self);
    if (auto* os = dynamic_cast<McjOutputStream*>(self)) os->os_flush();
    else if (auto* w = dynamic_cast<McjWriter*>(self)) w->wr_flush();
}

void rt_Throwable_init(McjObj* self) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->capture_stack_trace();
}
void rt_Throwable_init_S(McjObj* self, McjObj* msg) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = msg ? static_cast<McjString*>(msg) : nullptr;
    t->capture_stack_trace();
}
void rt_Throwable_init_ST(McjObj* self, McjObj* msg, McjObj* cause) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = msg ? static_cast<McjString*>(msg) : nullptr;
    t->cause = cause;
    t->cause_initialized = true;
    t->capture_stack_trace();
}
void rt_Throwable_init_T(McjObj* self, McjObj* cause) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->cause = cause;
    t->cause_initialized = true;
    t->detail_message = cause ? cause->j_toString() : nullptr;
    t->capture_stack_trace();
}
void rt_Throwable_init_STZZ(McjObj* self, McjObj* msg, McjObj* cause, int32_t /*enable_supp*/, int32_t writable_st) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = msg ? static_cast<McjString*>(msg) : nullptr;
    t->cause = cause;
    t->cause_initialized = true;
    if (writable_st) t->capture_stack_trace();
    else t->stack_trace.clear();
}
void rt_AssertionError_init_Obj(McjObj* self, McjObj* detail) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->detail_message = mcj_val_str_r(detail);
    if (detail && mcj_instanceof(detail, &MCJ_CLS_java_lang_Throwable)) {
        t->cause = detail;
        t->cause_initialized = true;
    }
    t->capture_stack_trace();
}
void rt_AssertionError_init_Z(McjObj* self, int32_t v) { rt_Throwable_init_S(self, mcj_val_str_z(v)); }
void rt_AssertionError_init_C(McjObj* self, int32_t v) { rt_Throwable_init_S(self, mcj_val_str_c(v)); }
void rt_AssertionError_init_I(McjObj* self, int32_t v) { rt_Throwable_init_S(self, mcj_val_str_i(v)); }
void rt_AssertionError_init_J(McjObj* self, int64_t v) { rt_Throwable_init_S(self, mcj_val_str_j(v)); }
void rt_AssertionError_init_F(McjObj* self, float v) { rt_Throwable_init_S(self, mcj_val_str_f(v)); }
void rt_AssertionError_init_D(McjObj* self, double v) { rt_Throwable_init_S(self, mcj_val_str_d(v)); }
void rt_InvocationTargetException_init_T(McjObj* self, McjObj* target) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->cause = target;
    t->cause_initialized = true;
    t->detail_message = nullptr;
    t->capture_stack_trace();
}
void rt_InvocationTargetException_init_TS(McjObj* self, McjObj* target, McjObj* msg) {
    rt_Throwable_init_ST(self, msg, target);
}
McjObj* rt_Throwable_getMessage(McjObj* self) {
    return static_cast<McjThrowable*>(mcj_check_null(self))->detail_message;
}
McjObj* rt_Throwable_getLocalizedMessage(McjObj* self) { return rt_Throwable_getMessage(self); }
McjObj* rt_Throwable_getCause(McjObj* self) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    return (t->cause == t) ? nullptr : t->cause;
}
McjObj* rt_Throwable_initCause(McjObj* self, McjObj* cause) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    if (t->cause_initialized) mcj_throw_ise("Can't overwrite cause");
    if (cause == t) mcj_throw_iae("Self-causation not permitted");
    t->cause = cause;
    t->cause_initialized = true;
    return t;
}
void rt_Throwable_addSuppressed(McjObj* self, McjObj* ex) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    if (ex == t) mcj_throw_iae("Self-suppression not permitted");
    if (!ex) mcj_throw_npe("Cannot suppress a null exception.");
    t->suppressed.push_back(ex);
}
McjObj* rt_Throwable_getSuppressed(McjObj* self) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Throwable, static_cast<int32_t>(t->suppressed.size()));
    for (size_t i = 0; i < t->suppressed.size(); ++i) arr->elems[i] = t->suppressed[i];
    return arr;
}
McjObj* rt_Throwable_fillInStackTrace(McjObj* self) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    t->capture_stack_trace();
    return t;
}
McjObj* rt_Throwable_getStackTrace(McjObj* self) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_StackTraceElement, static_cast<int32_t>(t->stack_trace.size()));
    for (size_t i = 0; i < t->stack_trace.size(); ++i) {
        auto* e = mcj_alloc<McjStackTraceElementObj>();
        e->cls_name = mcj_str_from_utf8(t->stack_trace[i].class_name);
        e->method_name = mcj_str_from_utf8(t->stack_trace[i].method_name);
        e->file_name = t->stack_trace[i].file_name.empty() ? nullptr : mcj_str_from_utf8(t->stack_trace[i].file_name);
        e->line_number = t->stack_trace[i].line_number;
        arr->elems[i] = e;
    }
    return arr;
}
void rt_Throwable_setStackTrace(McjObj* self, McjObj* elems) {
    auto* t = static_cast<McjThrowable*>(mcj_check_null(self));
    mcj_check_null(elems);
    auto* arr = static_cast<McjObjArray*>(elems);
    std::vector<McjStackTraceEntry> copy;
    copy.reserve(arr->elems.size());
    for (McjObj* item : arr->elems) {
        if (!item) mcj_throw_npe("stackTrace element is null");
        auto* e = static_cast<McjStackTraceElementObj*>(item);
        copy.push_back({
            e->cls_name ? e->cls_name->to_utf8() : "",
            e->method_name ? e->method_name->to_utf8() : "",
            e->file_name ? e->file_name->to_utf8() : "",
            e->line_number
        });
    }
    t->stack_trace = std::move(copy);
}

static std::string format_stack_trace(McjObj* ex, std::unordered_set<McjObj*>& seen, const std::string& prefix) {
    if (!ex) return prefix + "null\n";
    if (!seen.insert(ex).second) return prefix + "[CIRCULAR REFERENCE: " + mcj_obj_to_utf8(ex) + "]\n";
    std::ostringstream oss;
    oss << prefix << mcj_obj_to_utf8(ex) << "\n";
    if (mcj_instanceof(ex, &MCJ_CLS_java_lang_Throwable)) {
        auto* t = static_cast<McjThrowable*>(ex);
        for (const auto& f : t->stack_trace) {
            oss << "\tat " << f.class_name << "." << f.method_name << "(";
            if (f.line_number == -2) oss << "Native Method";
            else if (!f.file_name.empty()) {
                oss << f.file_name;
                if (f.line_number >= 0) oss << ":" << f.line_number;
            } else {
                oss << "Unknown Source";
            }
            oss << ")\n";
        }
        for (McjObj* sup : t->suppressed) {
            oss << format_stack_trace(sup, seen, "\tSuppressed: ");
        }
        if (t->cause && t->cause != t) {
            oss << format_stack_trace(t->cause, seen, "Caused by: ");
        }
    }
    return oss.str();
}

void rt_Throwable_printStackTrace(McjObj* self) {
    rt_Throwable_printStackTrace_PS(self, mcj_sys_err());
}
void rt_Throwable_printStackTrace_PS(McjObj* self, McjObj* ps) {
    mcj_check_null(self);
    mcj_check_null(ps);
    std::unordered_set<McjObj*> seen;
    std::string s = format_stack_trace(self, seen, "");
    rt_PrintStream_print_S(ps, mcj_str_from_utf8(s));
}
void rt_Throwable_printStackTrace_PW(McjObj* self, McjObj* pw) {
    mcj_check_null(self);
    mcj_check_null(pw);
    std::unordered_set<McjObj*> seen;
    std::string s = format_stack_trace(self, seen, "");
    rt_PrintWriter_print_S(pw, mcj_str_from_utf8(s));
}
McjObj* rt_Throwable_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }

void rt_StackTraceElement_init(McjObj* self, McjObj* cls, McjObj* method, McjObj* file, int32_t line) {
    auto* e = static_cast<McjStackTraceElementObj*>(mcj_check_null(self));
    e->cls_name = static_cast<McjString*>(mcj_check_null(cls));
    e->method_name = static_cast<McjString*>(mcj_check_null(method));
    e->file_name = file ? static_cast<McjString*>(file) : nullptr;
    e->line_number = line;
}
McjObj* rt_StackTraceElement_getClassName(McjObj* self) { return static_cast<McjStackTraceElementObj*>(mcj_check_null(self))->cls_name; }
McjObj* rt_StackTraceElement_getMethodName(McjObj* self) { return static_cast<McjStackTraceElementObj*>(mcj_check_null(self))->method_name; }
McjObj* rt_StackTraceElement_getFileName(McjObj* self) { return static_cast<McjStackTraceElementObj*>(mcj_check_null(self))->file_name; }
int32_t rt_StackTraceElement_getLineNumber(McjObj* self) { return static_cast<McjStackTraceElementObj*>(mcj_check_null(self))->line_number; }
int32_t rt_StackTraceElement_isNativeMethod(McjObj* self) { return static_cast<McjStackTraceElementObj*>(mcj_check_null(self))->line_number == -2 ? 1 : 0; }
McjObj* rt_StackTraceElement_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }

// Enum
McjString* McjEnumBase::j_toString() {
    if (klass && klass->hooks && klass->hooks->j_toString) {
        return static_cast<McjString*>(klass->hooks->j_toString(this));
    }
    return enum_name ? enum_name : mcj_str_from_utf8("Enum");
}
int32_t McjEnumBase::j_hashCode() {
    if (klass && klass->hooks && klass->hooks->j_hashCode) {
        return klass->hooks->j_hashCode(this);
    }
    return McjObj::j_hashCode();
}
static const McjClassInfo* enum_declaring_class(const McjClassInfo* ci) {
    if (ci && ci->super_class && ci->super_class->cls_id != MCJ_CID_ENUM && (ci->super_class->flags & MCJ_ACC_ENUM)) {
        return ci->super_class;
    }
    return ci;
}
int32_t McjEnumBase::j_compareTo(McjObj* other) {
    // java.lang.Enum.compareTo is final in OpenJDK; never delegate to an interface default hook
    // (which would recurse back into Enum.compareTo for enums implementing Comparable sub-interfaces).
    mcj_check_null(other);
    if (other->klass != klass && enum_declaring_class(other->klass) != enum_declaring_class(klass)) {
        mcj_throw_class_cast(other->klass, klass);
    }
    auto* o = static_cast<McjEnumBase*>(other);
    return enum_ordinal - o->enum_ordinal;
}
void McjEnumBase::mcj_trace(McjGcVisitor& v) { v.visit(enum_name); }

void rt_Enum_init(McjObj* self, McjObj* name, int32_t ordinal) {
    auto* e = static_cast<McjEnumBase*>(mcj_check_null(self));
    e->enum_name = name ? static_cast<McjString*>(name) : nullptr;
    e->enum_ordinal = ordinal;
}
McjObj* rt_Enum_name(McjObj* self) { return static_cast<McjEnumBase*>(mcj_check_null(self))->enum_name; }
int32_t rt_Enum_ordinal(McjObj* self) { return static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal; }
McjObj* rt_Enum_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }
int32_t rt_Enum_compareTo(McjObj* self, McjObj* other) { return mcj_check_null(self)->j_compareTo(other); }
McjObj* rt_Enum_getDeclaringClass(McjObj* self) {
    const McjClassInfo* ci = mcj_check_null(self)->klass;
    if (ci->super_class && ci->super_class->cls_id != MCJ_CID_ENUM && (ci->super_class->flags & MCJ_ACC_ENUM)) {
        ci = ci->super_class;
    }
    return mcj_get_class_obj(ci);
}
McjObj* rt_Enum_valueOf(McjObj* cls, McjObj* name) {
    mcj_check_null(cls);
    mcj_check_null(name);
    auto* c = static_cast<McjClass*>(cls);
    auto* target_name = static_cast<McjString*>(name);
    // Look for static values() method in McjClassInfo metadata
    if (c->target && c->target->methods) {
        for (uint32_t i = 0; i < c->target->method_count; ++i) {
            const auto& m = c->target->methods[i];
            if (m.name && std::strcmp(m.name, "values") == 0 && (m.flags & MCJ_ACC_STATIC) && m.invoke) {
                McjSlot res = m.invoke(nullptr, nullptr, 0);
                if (res.r) {
                    auto* arr = static_cast<McjObjArray*>(res.r);
                    for (McjObj* item : arr->elems) {
                        if (!item) continue;
                        auto* e = static_cast<McjEnumBase*>(item);
                        if (e->enum_name && e->enum_name->data == target_name->data) return e;
                    }
                }
            }
        }
    }
    std::string msg = "No enum constant ";
    if (c->target && c->target->dot_name) {
        std::string canon = c->target->dot_name;
        for (char& ch : canon) if (ch == '$') ch = '.';
        msg += canon;
        msg += ".";
    }
    msg += target_name->to_utf8();
    mcj_throw_iae(msg.c_str());
}

// ===========================================================================
// 11. System, Runtime, Resources & Lifecycle
// ===========================================================================
McjObj* mcj_sys_in() {
    McjObj* p = mcj_rt_internal::g_sys_in_ptr.load(std::memory_order_acquire);
    if (!p) {
        p = mcj_rt_internal::create_default_sys_in();
        mcj_gc_pin_object(p);
        McjObj* expected = nullptr;
        if (!mcj_rt_internal::g_sys_in_ptr.compare_exchange_strong(expected, p)) return expected;
    }
    return p;
}
McjObj* mcj_sys_out() {
    McjObj* p = mcj_rt_internal::g_sys_out_ptr.load(std::memory_order_acquire);
    if (!p) {
        p = mcj_rt_internal::create_default_sys_out();
        mcj_gc_pin_object(p);
        McjObj* expected = nullptr;
        if (!mcj_rt_internal::g_sys_out_ptr.compare_exchange_strong(expected, p)) return expected;
    }
    return p;
}
McjObj* mcj_sys_err() {
    McjObj* p = mcj_rt_internal::g_sys_err_ptr.load(std::memory_order_acquire);
    if (!p) {
        p = mcj_rt_internal::create_default_sys_err();
        mcj_gc_pin_object(p);
        McjObj* expected = nullptr;
        if (!mcj_rt_internal::g_sys_err_ptr.compare_exchange_strong(expected, p)) return expected;
    }
    return p;
}

int64_t rt_System_currentTimeMillis() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}
int64_t rt_System_nanoTime() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
}
int32_t rt_System_identityHashCode(McjObj* x) {
    return x ? static_cast<int32_t>(compute_identity_hash(x)) : 0;
}

static void init_default_sys_props_locked() {
    auto& props = mcj_rt_internal::sys_props();
    if (!props.empty()) return;
    props["file.separator"] = "/";
    props["path.separator"] = ":";
    props["line.separator"] = "\n";
    props["file.encoding"] = "UTF-8";
    props["sun.jnu.encoding"] = "UTF-8";
    props["os.name"] = "Linux";
#if defined(__aarch64__)
    props["os.arch"] = "aarch64";
#else
    props["os.arch"] = "amd64";
#endif
    props["os.version"] = "6.0";
    props["java.version"] = "21";
    props["java.specification.version"] = "21";
    props["java.vm.name"] = "mcj-aot";
    props["java.vendor"] = "mcj";
    props["java.io.tmpdir"] = "/tmp";
    if (const char* h = std::getenv("HOME")) props["user.home"] = h;
    else props["user.home"] = "/tmp";
    if (const char* u = std::getenv("USER")) props["user.name"] = u;
    else props["user.name"] = "user";
#if defined(__linux__)
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) props["user.dir"] = cwd;
#endif
}

McjObj* rt_System_getProperty(McjObj* key) {
    mcj_check_null(key);
    std::string k = static_cast<McjString*>(key)->to_utf8();
    if (k.empty()) mcj_throw_iae("key can't be empty");
    std::lock_guard<std::mutex> lk(mcj_rt_internal::sys_props_mu());
    init_default_sys_props_locked();
    auto& props = mcj_rt_internal::sys_props();
    auto it = props.find(k);
    return it != props.end() ? mcj_str_from_utf8(it->second) : nullptr;
}
McjObj* rt_System_getProperty_def(McjObj* key, McjObj* def) {
    McjObj* v = rt_System_getProperty(key);
    return v ? v : def;
}
McjObj* rt_System_setProperty(McjObj* key, McjObj* val) {
    mcj_check_null(key);
    mcj_check_null(val);
    std::string k = static_cast<McjString*>(key)->to_utf8();
    if (k.empty()) mcj_throw_iae("key can't be empty");
    std::string v = static_cast<McjString*>(val)->to_utf8();
    std::lock_guard<std::mutex> lk(mcj_rt_internal::sys_props_mu());
    init_default_sys_props_locked();
    auto& props = mcj_rt_internal::sys_props();
    McjObj* old = nullptr;
    auto it = props.find(k);
    if (it != props.end()) old = mcj_str_from_utf8(it->second);
    props[k] = std::move(v);
    return old;
}
McjObj* rt_System_clearProperty(McjObj* key) {
    mcj_check_null(key);
    std::string k = static_cast<McjString*>(key)->to_utf8();
    if (k.empty()) mcj_throw_iae("key can't be empty");
    std::lock_guard<std::mutex> lk(mcj_rt_internal::sys_props_mu());
    init_default_sys_props_locked();
    auto& props = mcj_rt_internal::sys_props();
    auto it = props.find(k);
    if (it == props.end()) return nullptr;
    McjObj* old = mcj_str_from_utf8(it->second);
    props.erase(it);
    return old;
}
McjObj* rt_System_getProperties() {
    std::lock_guard<std::mutex> lk(mcj_rt_internal::sys_props_mu());
    init_default_sys_props_locked();
    return mcj_rt_internal::create_properties_from_map(mcj_rt_internal::sys_props());
}
McjObj* rt_System_getenv() {
    std::unordered_map<std::string, std::string> env_map;
    if (environ) {
        for (char** ep = environ; *ep; ++ep) {
            std::string_view entry(*ep);
            size_t eq = entry.find('=');
            if (eq != std::string_view::npos) {
                env_map[std::string(entry.substr(0, eq))] = std::string(entry.substr(eq + 1));
            }
        }
    }
    return mcj_rt_internal::create_string_map_from_env(env_map);
}
McjObj* rt_System_getenv_key(McjObj* key) {
    mcj_check_null(key);
    std::string k = static_cast<McjString*>(key)->to_utf8();
    const char* v = std::getenv(k.c_str());
    return v ? mcj_str_from_utf8(v) : nullptr;
}
McjObj* rt_System_lineSeparator() {
    static McjString* sep = nullptr;
    if (!sep) { sep = mcj_str_from_utf8("\n"); mcj_gc_pin_object(sep); }
    return sep;
}
void rt_System_gc() { mcj_gc_collect(); }
static void run_shutdown_hooks_only() {
    static std::atomic<bool> hooks_ran{false};
    if (hooks_ran.exchange(true)) return;
    std::vector<McjObj*> hooks;
    {
        std::lock_guard<std::mutex> lk(mcj_rt_internal::shutdown_hooks_mu());
        hooks = mcj_rt_internal::shutdown_hooks();
    }
    for (McjObj* h : hooks) {
        try {
            if (h) h->j_run();
        } catch (...) {
        }
    }
}

void rt_System_exit(int32_t status) {
    // JLS §12.8: System.exit does NOT wait for non-daemon threads (e.g. deadlocked <clinit>).
    run_shutdown_hooks_only();
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(status);
}
void rt_System_setOut(McjObj* ps) { mcj_rt_internal::g_sys_out_ptr.store(ps, std::memory_order_release); }
void rt_System_setErr(McjObj* ps) { mcj_rt_internal::g_sys_err_ptr.store(ps, std::memory_order_release); }
void rt_System_setIn(McjObj* is) { mcj_rt_internal::g_sys_in_ptr.store(is, std::memory_order_release); }
void rt_System_loadLibrary(McjObj* name) {
    std::string msg = "Native library loading not supported in AOT: ";
    if (name) msg += mcj_obj_to_utf8(name);
    mcj_throw_unsatisfied_link(msg.c_str());
}
void rt_System_load(McjObj* path) { rt_System_loadLibrary(path); }
McjObj* rt_System_mapLibraryName(McjObj* name) {
    mcj_check_null(name);
    return mcj_str_from_utf8("lib" + static_cast<McjString*>(name)->to_utf8() + ".so");
}
McjObj* rt_System_console() { return nullptr; }
McjObj* rt_System_getSecurityManager() { return nullptr; }
McjObj* rt_AccessController_doPrivileged(McjObj* action) {
    mcj_check_null(action);
    for (const McjClassInfo* ci = action->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && std::strcmp(m.name, "run") == 0 &&
                (std::strcmp(m.desc, "()Ljava/lang/Object;") == 0 || std::strncmp(m.desc, "()L", 3) == 0)) {
                return m.invoke(action, nullptr, 0).r;
            }
        }
    }
    if (action->klass && action->klass->hooks && action->klass->hooks->j_get) {
        return action->klass->hooks->j_get(action);
    }
    mcj_throw_uoe("PrivilegedAction.run() not retained by AOT");
}

// SDK-tool Phase B core helpers (RetentionPolicy, Appendable, exceptions, sun.misc.Unsafe)
namespace mcj_rt_internal {
size_t reflect_field_offset(McjObj* f);
} // namespace mcj_rt_internal

McjObj* mcj_retention_policy(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[3] = {};
    std::call_once(once, []() {
        static const char* const kNames[3] = { "SOURCE", "CLASS", "RUNTIME" };
        for (int i = 0; i < 3; ++i) {
            vals[i] = new McjEnumBase(&MCJ_CLS_java_lang_annotation_RetentionPolicy);
            vals[i]->enum_name = mcj_str_literal(kNames[i], std::strlen(kNames[i]));
            vals[i]->enum_ordinal = i;
            mcj_gc_pin_object(vals[i]);
        }
    });
    if (ord < 0 || ord >= 3) ord = 1;
    return vals[ord];
}
McjObj* rt_RetentionPolicy_values() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_annotation_RetentionPolicy, 3);
    for (int32_t i = 0; i < 3; ++i) arr->elems[static_cast<size_t>(i)] = mcj_retention_policy(i);
    return arr;
}
McjObj* rt_RetentionPolicy_valueOf(McjObj* name_obj) {
    std::string s = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    if (s == "SOURCE") return mcj_retention_policy(0);
    if (s == "CLASS") return mcj_retention_policy(1);
    if (s == "RUNTIME") return mcj_retention_policy(2);
    mcj_throw_iae(("No enum constant RetentionPolicy." + s).c_str());
}
McjObj* rt_Appendable_append_C(McjObj* self, int32_t c) {
    mcj_check_null(self);
    if (dynamic_cast<McjStringBuilder*>(self)) return rt_SB_append_C(self, c);
    if (dynamic_cast<McjWriter*>(self)) return rt_Writer_append_C(self, c);
    if (auto* ps = dynamic_cast<McjPrintStream*>(self)) { ps->os_write(c & 0xFF); return self; }
    mcj_throw_uoe("Appendable.append(char) unsupported");
}
McjObj* rt_Appendable_append_CS(McjObj* self, McjObj* cs) {
    mcj_check_null(self);
    if (dynamic_cast<McjStringBuilder*>(self)) return rt_SB_append_CS(self, cs);
    if (dynamic_cast<McjWriter*>(self)) return rt_Writer_append_CS(self, cs);
    if (auto* ps = dynamic_cast<McjPrintStream*>(self)) {
        ps->ps_print_utf8(cs ? mcj_obj_to_utf8(cs) : "null");
        return self;
    }
    mcj_throw_uoe("Appendable.append(CharSequence) unsupported");
}
McjObj* rt_FileSystemException_getFile(McjObj* self) {
    return static_cast<McjThrowable*>(mcj_check_null(self))->detail_message;
}
void rt_UncheckedIOException_init_IO(McjObj* self, McjObj* cause) {
    mcj_check_null(cause);
    rt_Throwable_init_T(self, cause);
}
void rt_UncheckedIOException_init_SIO(McjObj* self, McjObj* msg, McjObj* cause) {
    mcj_check_null(cause);
    rt_Throwable_init_ST(self, msg, cause);
}
void rt_TypeNotPresentException_init_ST(McjObj* self, McjObj* type_name, McjObj* cause) {
    rt_Throwable_init_ST(self, type_name, cause);
}
void rt_AbstractSpliterator_init_JI(McjObj* self, int64_t /*est*/, int32_t /*chars*/) { mcj_check_null(self); }

namespace {
constexpr int64_t kUnsafeArrBase = 64;
uint8_t* unsafe_ptr(McjObj* o, int64_t off) {
    if (!o) return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(off));
    if (o->klass && o->klass->array_dims > 0) {
        const McjClassInfo* comp = o->klass->component_type;
        uint8_t* base = nullptr;
        if (comp && o->klass->array_dims == 1) {
            switch (comp->prim_kind) {
                case MCJ_PRIM_BOOL:
                case MCJ_PRIM_BYTE:   base = reinterpret_cast<uint8_t*>(static_cast<McjByteArray*>(o)->elems.data()); break;
                case MCJ_PRIM_CHAR:   base = reinterpret_cast<uint8_t*>(static_cast<McjCharArray*>(o)->elems.data()); break;
                case MCJ_PRIM_SHORT:  base = reinterpret_cast<uint8_t*>(static_cast<McjShortArray*>(o)->elems.data()); break;
                case MCJ_PRIM_INT:    base = reinterpret_cast<uint8_t*>(static_cast<McjIntArray*>(o)->elems.data()); break;
                case MCJ_PRIM_LONG:   base = reinterpret_cast<uint8_t*>(static_cast<McjLongArray*>(o)->elems.data()); break;
                case MCJ_PRIM_FLOAT:  base = reinterpret_cast<uint8_t*>(static_cast<McjFloatArray*>(o)->elems.data()); break;
                case MCJ_PRIM_DOUBLE: base = reinterpret_cast<uint8_t*>(static_cast<McjDoubleArray*>(o)->elems.data()); break;
                default:              base = reinterpret_cast<uint8_t*>(static_cast<McjObjArray*>(o)->elems.data()); break;
            }
        } else {
            base = reinterpret_cast<uint8_t*>(static_cast<McjObjArray*>(o)->elems.data());
        }
        return base + (off - kUnsafeArrBase);
    }
    return reinterpret_cast<uint8_t*>(o) + off;
}
} // namespace

int32_t rt_Unsafe_arrayBaseOffset(McjObj* /*self*/, McjObj* /*cls*/) { return static_cast<int32_t>(kUnsafeArrBase); }
int32_t rt_Unsafe_arrayIndexScale(McjObj* /*self*/, McjObj* cls_obj) {
    auto* c = dynamic_cast<McjClass*>(mcj_check_null(cls_obj));
    const McjClassInfo* comp = (c && c->target && c->target->array_dims == 1) ? c->target->component_type : nullptr;
    if (!comp) return static_cast<int32_t>(sizeof(McjObj*));
    switch (comp->prim_kind) {
        case MCJ_PRIM_BOOL:
        case MCJ_PRIM_BYTE:   return 1;
        case MCJ_PRIM_CHAR:
        case MCJ_PRIM_SHORT:  return 2;
        case MCJ_PRIM_INT:
        case MCJ_PRIM_FLOAT:  return 4;
        case MCJ_PRIM_LONG:
        case MCJ_PRIM_DOUBLE: return 8;
        default:              return static_cast<int32_t>(sizeof(McjObj*));
    }
}
int64_t rt_Unsafe_objectFieldOffset(McjObj* /*self*/, McjObj* field_obj) {
    return static_cast<int64_t>(mcj_rt_internal::reflect_field_offset(field_obj));
}
int32_t rt_Unsafe_getByte(McjObj* /*self*/, McjObj* o, int64_t off) {
    int8_t v = 0; std::memcpy(&v, unsafe_ptr(o, off), 1); return v;
}
int32_t rt_Unsafe_getInt(McjObj* /*self*/, McjObj* o, int64_t off) {
    int32_t v = 0; std::memcpy(&v, unsafe_ptr(o, off), 4); return v;
}
int64_t rt_Unsafe_getLong(McjObj* /*self*/, McjObj* o, int64_t off) {
    int64_t v = 0; std::memcpy(&v, unsafe_ptr(o, off), 8); return v;
}
void rt_Unsafe_putByte(McjObj* /*self*/, McjObj* o, int64_t off, int32_t v) {
    int8_t b = static_cast<int8_t>(v); std::memcpy(unsafe_ptr(o, off), &b, 1);
}
void rt_Unsafe_putInt(McjObj* /*self*/, McjObj* o, int64_t off, int32_t v) {
    std::memcpy(unsafe_ptr(o, off), &v, 4);
}
void rt_Unsafe_putLong(McjObj* /*self*/, McjObj* o, int64_t off, int64_t v) {
    std::memcpy(unsafe_ptr(o, off), &v, 8);
}

McjObj* rt_Runtime_getRuntime() {
    static McjObj inst(&MCJ_CLS_java_lang_Runtime);
    return &inst;
}
int32_t rt_Runtime_availableProcessors(McjObj* self) {
    mcj_check_null(self);
    unsigned n = std::thread::hardware_concurrency();
    return n > 0 ? static_cast<int32_t>(n) : 1;
}
int64_t rt_Runtime_totalMemory(McjObj* self) {
    mcj_check_null(self);
#if MCJ_GC_MODE == 0
    size_t slab = mcj_arena_total_slab_bytes();
    size_t used = mcj_gc_total_allocated_bytes();
    size_t tot = (slab > used) ? slab : used;
    return static_cast<int64_t>(tot > 0 ? tot : 64u * 1024u);
#else
    auto& st = gc_state();
    std::lock_guard<std::mutex> lk(st.mu);
    size_t base = st.gc_threshold;
    size_t need = st.live_bytes + st.gc_threshold / 2;
    return static_cast<int64_t>(need > base ? need : base);
#endif
}
int64_t rt_Runtime_freeMemory(McjObj* self) {
    mcj_check_null(self);
#if MCJ_GC_MODE == 0
    size_t slab = mcj_arena_total_slab_bytes();
    size_t used = mcj_gc_total_allocated_bytes();
    return (slab > used) ? static_cast<int64_t>(slab - used) : 0LL;
#else
    auto& st = gc_state();
    std::lock_guard<std::mutex> lk(st.mu);
    size_t base = st.gc_threshold;
    size_t need = st.live_bytes + st.gc_threshold / 2;
    size_t tot = (need > base) ? need : base;
    return (tot > st.live_bytes) ? static_cast<int64_t>(tot - st.live_bytes) : 0LL;
#endif
}
int64_t rt_Runtime_maxMemory(McjObj* self) {
    mcj_check_null(self);
    int64_t tot = rt_Runtime_totalMemory(self);
    int64_t cap = 2048LL * 1024LL * 1024LL;
    return (tot > cap) ? tot : cap;
}
void rt_Runtime_gc(McjObj* self) { mcj_check_null(self); mcj_gc_collect(); }
void rt_Runtime_exit(McjObj* self, int32_t status) { mcj_check_null(self); rt_System_exit(status); }
void rt_Runtime_addShutdownHook(McjObj* self, McjObj* hook) {
    mcj_check_null(self);
    mcj_check_null(hook);
    std::lock_guard<std::mutex> lk(mcj_rt_internal::shutdown_hooks_mu());
    mcj_rt_internal::shutdown_hooks().push_back(hook);
}

void mcj_register_resources(const McjResourceEntry* entries, size_t count) {
    if (!entries || count == 0) return;
    auto& st = mcj_rt_internal::resource_store();
    std::lock_guard<std::mutex> lk(st.mu);
    for (size_t i = 0; i < count; ++i) {
        if (!entries[i].path) continue;
        std::string p(entries[i].path);
        while (!p.empty() && p[0] == '/') p.erase(p.begin());
        st.entries[std::move(p)] = {entries[i].data, entries[i].size};
    }
}

void mcj_rt_init(int /*argc*/, char** /*argv*/) {
    static std::once_flag once;
    std::call_once(once, [] {
        gc_init_stack_bounds();
        auto& reg = class_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        reg.init_builtins_locked();
        std::lock_guard<std::mutex> plk(mcj_rt_internal::sys_props_mu());
        init_default_sys_props_locked();
        (void)mcj_sys_out();
        (void)mcj_sys_err();
    });
}

void mcj_rt_shutdown() {
    static std::atomic<bool> shutting_down{false};
    if (shutting_down.exchange(true)) return;
    mcj_rt_internal::wait_for_non_daemon_threads();
    run_shutdown_hooks_only();
    if (McjObj* out = mcj_rt_internal::g_sys_out_ptr.load()) {
        auto* ps = dynamic_cast<McjPrintStream*>(out);
        if (!ps || ps->std_fd == 0) {
            try { rt_OutputStream_flush(out); } catch (...) {}
        }
    }
    if (McjObj* err = mcj_rt_internal::g_sys_err_ptr.load()) {
        auto* ps = dynamic_cast<McjPrintStream*>(err);
        if (!ps || ps->std_fd == 0) {
            try { rt_OutputStream_flush(err); } catch (...) {}
        }
    }
    std::fflush(stdout);
    std::fflush(stderr);
#if MCJ_GC_MODE == 0
    // Release arena slabs & monitors once no worker/daemon threads remain active.
    if (g_active_threads.load(std::memory_order_acquire) <= 1) {
        g_mcj_tlab = McjTlab{nullptr, nullptr, nullptr, 0};
        auto& st = arena_state();
        std::vector<McjMonitor*> mons;
        std::vector<ArenaBlock> blks;
        {
            std::lock_guard<std::mutex> lk(st.mu);
            mons.swap(st.monitors);
            blks.swap(st.blocks);
            st.total_slab_bytes.store(0, std::memory_order_relaxed);
            st.total_used_bytes.store(0, std::memory_order_relaxed);
        }
        for (McjMonitor* m : mons) {
            wait_queue().erase(m);
            delete m;
        }
        for (const ArenaBlock& b : blks) {
            std::free(b.ptr);
        }
    }
#endif
}

McjObjArray* mcj_make_main_args(int argc, char** argv) {
    int32_t n = (argc > 1) ? (argc - 1) : 0;
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, n);
    for (int32_t i = 0; i < n; ++i) {
        arr->elems[static_cast<size_t>(i)] = mcj_str_from_utf8(argv[i + 1] ? argv[i + 1] : "");
    }
    return arr;
}

void mcj_print_uncaught_exception(McjObj* ex) {
    std::string header = "Exception in thread \"main\" ";
    std::unordered_set<McjObj*> seen;
    std::string trace = format_stack_trace(ex, seen, header);
    std::fwrite(trace.data(), 1, trace.size(), stderr);
    std::fflush(stderr);
}
