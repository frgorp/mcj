#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <iostream>
#include <mutex>
#ifndef _WIN32
#include <pthread.h>
#endif
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unwind.h>

#if defined(__has_feature)
#define MCJ_RT_ASAN __has_feature(address_sanitizer)
#define MCJ_RT_TSAN __has_feature(thread_sanitizer)
#else
#if defined(__SANITIZE_ADDRESS__)
#define MCJ_RT_ASAN 1
#else
#define MCJ_RT_ASAN 0
#endif
#if defined(__SANITIZE_THREAD__)
#define MCJ_RT_TSAN 1
#else
#define MCJ_RT_TSAN 0
#endif
#endif
#define MCJ_RT_SANITIZER (MCJ_RT_ASAN || MCJ_RT_TSAN)

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <malloc.h>
#include <windows.h>
#ifdef interface
#undef interface
#endif
#ifdef ERROR
#undef ERROR
#endif
#ifdef DELETE
#undef DELETE
#endif
#ifdef yield
#undef yield
#endif
#elif defined(__linux__) || defined(__ANDROID__)
#include <linux/futex.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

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
thread_local uint32_t tl_stack_probe_cnt = 0;

// Thread interrupt state — exported via internal hooks for mcj_rt_concurrent.cpp
thread_local std::atomic<bool> tl_interrupted{false};
thread_local std::atomic<std::condition_variable*> tl_waiting_cv{nullptr};

} // namespace

constinit thread_local uintptr_t mcj_tl_stack_limit = UINTPTR_MAX;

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

// Immortal runtime registries so static destructors at process exit never race
// with detached daemon / executor / GC threads (matches gc_global()).
std::vector<void (*)(McjGcVisitor&)>& gc_root_callbacks() {
    static auto* cbs = new std::vector<void (*)(McjGcVisitor&)>();
    return *cbs;
}
void register_gc_root_callback(void (*cb)(McjGcVisitor&)) {
    gc_root_callbacks().push_back(cb);
}

// Shutdown hooks
std::mutex& shutdown_hooks_mu() {
    static auto* m = new std::mutex();
    return *m;
}
std::vector<McjObj*>& shutdown_hooks() {
    static auto* v = new std::vector<McjObj*>();
    return *v;
}

// System properties map
std::mutex& sys_props_mu() {
    static auto* m = new std::mutex();
    return *m;
}
std::unordered_map<std::string, std::string>& sys_props() {
    static auto* p = new std::unordered_map<std::string, std::string>();
    return *p;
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
void intern_pool_lock();
void intern_pool_unlock();
void gc_sweep_intern_pool_mark_dead_locked();
void gc_sweep_intern_pool_erase_dead_locked();
void thread_registry_lock();
void thread_registry_unlock();
void visit_thread_roots_locked(McjGcVisitor& v);
bool gc_is_live(McjObj* obj);

} // namespace mcj_rt_internal

namespace {
// Parsed runtime CLI options (e.g. --mcj-gc-arena=<size>), stripped before Java main(String[]).
constexpr size_t kDefaultGcArenaSize = 100ULL * 1024ULL * 1024ULL; // 100 MiB default
constexpr size_t kDefaultMaxAdaptiveArenaSize = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GiB adaptive cap
constexpr size_t kMinGcArenaSize = 64ULL * 1024ULL;
constexpr size_t kMaxGcArenaSize = 64ULL * 1024ULL * 1024ULL * 1024ULL;
std::atomic<size_t> g_configured_arena_size{kDefaultGcArenaSize};
std::atomic<bool> g_configured_arena_adaptive{true};
std::atomic<size_t> g_configured_max_arena{kDefaultMaxAdaptiveArenaSize};
std::atomic<size_t> g_configured_max_heap{0};
std::atomic<bool> g_configured_trim{false};
int g_init_argc = 0;
char** g_init_argv = nullptr;
bool g_filtered_args_valid = false;
std::vector<const char*>& filtered_main_args() {
    static std::vector<const char*> v;
    return v;
}

bool is_auto_size_arg(const char* s) {
    if (!s) return false;
    while (std::isspace(static_cast<unsigned char>(*s))) ++s;
    const char* expect = "auto";
    for (int i = 0; i < 4; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != expect[i]) return false;
    }
    s += 4;
    while (std::isspace(static_cast<unsigned char>(*s))) ++s;
    return *s == '\0';
}

bool parse_gc_size_arg(const char* s, size_t& out) {
    if (!s || *s == '\0') return false;
    while (std::isspace(static_cast<unsigned char>(*s))) ++s;
    if (*s == '\0' || *s == '-' || *s == '+') return false;
    if (!std::isdigit(static_cast<unsigned char>(*s))) return false;
    errno = 0;
    char* end = nullptr;
    unsigned long long val = std::strtoull(s, &end, 10);
    if (errno == ERANGE || end == s) return false;
    uint64_t mult = 1;
    if (*end != '\0') {
        char c0 = static_cast<char>(std::toupper(static_cast<unsigned char>(end[0])));
        char c1 = end[1] ? static_cast<char>(std::toupper(static_cast<unsigned char>(end[1]))) : '\0';
        const char* rest = end + 1;
        if (c0 == 'K') { mult = 1024ULL; if (c1 == 'B') rest = end + 2; }
        else if (c0 == 'M') { mult = 1024ULL * 1024ULL; if (c1 == 'B') rest = end + 2; }
        else if (c0 == 'G') { mult = 1024ULL * 1024ULL * 1024ULL; if (c1 == 'B') rest = end + 2; }
        else if (c0 == 'B') { mult = 1ULL; }
        else return false;
        while (std::isspace(static_cast<unsigned char>(*rest))) ++rest;
        if (*rest != '\0') return false;
    }
    if (val == 0 || val > kMaxGcArenaSize / mult) return false;
    size_t bytes = static_cast<size_t>(val * mult);
    if (bytes < kMinGcArenaSize) return false;
    // Round up to 64 KiB slab multiple.
    bytes = (bytes + 65535ULL) & ~size_t(65535ULL);
    out = bytes;
    return true;
}

void parse_mcj_rt_args(int argc, char** argv) {
    g_init_argc = argc;
    g_init_argv = argv;
    auto& out = filtered_main_args();
    out.clear();
    if (!argv || argc <= 1) {
        g_filtered_args_valid = true;
        return;
    }
    bool saw_double_dash = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i] ? argv[i] : "";
        if (!saw_double_dash) {
            if (std::strcmp(a, "--") == 0) {
                saw_double_dash = true;
                out.push_back(a);
                continue;
            }
            if (std::strncmp(a, "--mcj-gc-arena=", 15) == 0) {
                const char* val = a + 15;
                if (is_auto_size_arg(val)) {
                    g_configured_arena_size.store(kDefaultGcArenaSize, std::memory_order_release);
                    g_configured_arena_adaptive.store(true, std::memory_order_release);
                    continue;
                }
                size_t sz = 0;
                if (!parse_gc_size_arg(val, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-arena size '%s' (expected 'auto' or 64K..64G, e.g. 100M, 2G)\n", val);
                    std::exit(2);
                }
                g_configured_arena_size.store(sz, std::memory_order_release);
                g_configured_arena_adaptive.store(false, std::memory_order_release);
                continue;
            }
            if (std::strcmp(a, "--mcj-gc-arena") == 0) {
                if (i + 1 >= argc || !argv[i + 1]) {
                    std::fprintf(stderr, "mcj: --mcj-gc-arena requires a size argument (e.g. auto, 100M, 2G)\n");
                    std::exit(2);
                }
                const char* val = argv[++i];
                if (is_auto_size_arg(val)) {
                    g_configured_arena_size.store(kDefaultGcArenaSize, std::memory_order_release);
                    g_configured_arena_adaptive.store(true, std::memory_order_release);
                    continue;
                }
                size_t sz = 0;
                if (!parse_gc_size_arg(val, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-arena size '%s' (expected 'auto' or 64K..64G, e.g. 100M, 2G)\n", val);
                    std::exit(2);
                }
                g_configured_arena_size.store(sz, std::memory_order_release);
                g_configured_arena_adaptive.store(false, std::memory_order_release);
                continue;
            }
            if (std::strncmp(a, "--mcj-gc-max-arena=", 19) == 0) {
                size_t sz = 0;
                if (!parse_gc_size_arg(a + 19, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-max-arena size '%s' (expected 64K..64G, e.g. 512M, 2G)\n", a + 19);
                    std::exit(2);
                }
                g_configured_max_arena.store(sz, std::memory_order_release);
                continue;
            }
            if (std::strcmp(a, "--mcj-gc-max-arena") == 0) {
                if (i + 1 >= argc || !argv[i + 1]) {
                    std::fprintf(stderr, "mcj: --mcj-gc-max-arena requires a size argument (e.g. 512M, 2G)\n");
                    std::exit(2);
                }
                const char* val = argv[++i];
                size_t sz = 0;
                if (!parse_gc_size_arg(val, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-max-arena size '%s' (expected 64K..64G, e.g. 512M, 2G)\n", val);
                    std::exit(2);
                }
                g_configured_max_arena.store(sz, std::memory_order_release);
                continue;
            }
            if (std::strcmp(a, "--mcj-gc-trim") == 0) {
                g_configured_trim.store(true, std::memory_order_release);
                continue;
            }
            if (std::strncmp(a, "--mcj-gc-max-heap=", 18) == 0) {
                size_t sz = 0;
                if (!parse_gc_size_arg(a + 18, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-max-heap size '%s' (expected 64K..64G, e.g. 256M, 2G)\n", a + 18);
                    std::exit(2);
                }
                g_configured_max_heap.store(sz, std::memory_order_release);
                continue;
            }
            if (std::strcmp(a, "--mcj-gc-max-heap") == 0) {
                if (i + 1 >= argc || !argv[i + 1]) {
                    std::fprintf(stderr, "mcj: --mcj-gc-max-heap requires a size argument (e.g. 256M, 2G)\n");
                    std::exit(2);
                }
                const char* val = argv[++i];
                size_t sz = 0;
                if (!parse_gc_size_arg(val, sz)) {
                    std::fprintf(stderr, "mcj: invalid --mcj-gc-max-heap size '%s' (expected 64K..64G, e.g. 256M, 2G)\n", val);
                    std::exit(2);
                }
                g_configured_max_heap.store(sz, std::memory_order_release);
                continue;
            }
        }
        out.push_back(a);
    }
    g_filtered_args_valid = true;
}
} // namespace

// ===========================================================================
// 1. Memory Allocator & Stop-the-World Mark-Sweep GC
// ===========================================================================
#if MCJ_GC_MODE == 0

constinit thread_local McjTlab g_mcj_tlab{nullptr, nullptr, nullptr, 0};

namespace {

inline void* mcj_aligned_alloc_bytes(size_t align, size_t size) noexcept {
#ifdef _WIN32
    return ::_aligned_malloc(size, align);
#else
    void* p = nullptr;
    if (::posix_memalign(&p, align, size) != 0) return nullptr;
    return p;
#endif
}

inline void mcj_aligned_free_bytes(void* p) noexcept {
#ifdef _WIN32
    ::_aligned_free(p);
#else
    std::free(p);
#endif
}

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
        void* p = mcj_aligned_alloc_bytes(align, size);
        if (!p) mcj_throw_oom_safe();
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

    void* p = mcj_aligned_alloc_bytes(slab_align, block_sz);
    if (!p) mcj_throw_oom_safe();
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
    if (obj) obj->gc_bits_fetch_or(MCJ_GC_PINNED, std::memory_order_acq_rel);
}
void mcj_register_static_root(McjObj** /*root_ptr*/) {}
void mcj_gc_collect() {}
size_t mcj_gc_live_object_count() { return 0; }
size_t mcj_gc_arena_size() { return g_configured_arena_size.load(std::memory_order_acquire); }
size_t mcj_gc_arena_count() { return 0; }
size_t mcj_gc_munmap_count() { return 0; }
size_t mcj_gc_cycle_count() { return 0; }
void mcj_gc_record_external_bytes(size_t) {}
namespace mcj_rt_internal { bool gc_is_live(McjObj*) { return true; } }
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

constinit thread_local McjGcTlsFast g_mcj_gc_tls{};

namespace {

constexpr uint64_t kSlabMagic = 0x4D434A534C414231ULL;
constexpr uint64_t kLargeMagic = 0x4D434A4C41524731ULL;
constexpr size_t kMaxThreads = 1024;
constexpr size_t kMaxArenas = 1024;
constexpr size_t kFirstAdaptiveStepBytes = 256ULL * 1024ULL * 1024ULL; // 100M -> 256M -> 512M -> 1G -> 2G
constexpr size_t kRadixL1Size = 65536;    // bits 47..32 (48-bit VA)
constexpr size_t kRadixL2Words = 1024;    // 65536 bits = 4 GiB per leaf (1 bit per 64 KiB slab)
constexpr size_t kSlabBitmapWords = 44;   // 2816 bits (max 2666 slots at 24 B)
static_assert((kMcjGcSlabSize - kMcjGcSlabDataOff) / kMcjGcClassSizes[0] <= kSlabBitmapWords * 64u,
              "smallest slab capacity exceeds bitmap");
static_assert(kMcjGcClassSizes[mcj_gc_size_class(24)] == 24 &&
              kMcjGcClassSizes[mcj_gc_size_class(25)] == 32 &&
              kMcjGcClassSizes[mcj_gc_size_class(32)] == 32 &&
              kMcjGcClassSizes[mcj_gc_size_class(33)] == 40 &&
              kMcjGcClassSizes[mcj_gc_size_class(40)] == 40 &&
              kMcjGcClassSizes[mcj_gc_size_class(41)] == 48 &&
              kMcjGcClassSizes[mcj_gc_size_class(48)] == 48 &&
              kMcjGcClassSizes[mcj_gc_size_class(49)] == 56 &&
              kMcjGcClassSizes[mcj_gc_size_class(56)] == 56 &&
              kMcjGcClassSizes[mcj_gc_size_class(57)] == 64 &&
              kMcjGcClassSizes[mcj_gc_size_class(64)] == 64 &&
              kMcjGcClassSizes[mcj_gc_size_class(65)] == 80 &&
              kMcjGcClassSizes[mcj_gc_size_class(128)] == 128 &&
              kMcjGcClassSizes[mcj_gc_size_class(129)] == 160 &&
              kMcjGcClassSizes[mcj_gc_size_class(8192)] == 8192,
              "mcj_gc_size_class boundary mismatch");

#if defined(__has_feature)
#define MCJ_GC_ASAN __has_feature(address_sanitizer)
#elif defined(__SANITIZE_ADDRESS__)
#define MCJ_GC_ASAN 1
#else
#define MCJ_GC_ASAN 0
#endif

#if defined(__linux__) || defined(__ANDROID__)
#if defined(SIGXCPU)
constexpr int kGcSuspendSig = SIGXCPU;
#else
constexpr int kGcSuspendSig = SIGUSR1;
#endif
#endif

inline void* gc_os_alloc_rw(size_t bytes) noexcept {
#ifdef _WIN32
    return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

inline void gc_os_free(void* p, size_t bytes) noexcept {
#ifdef _WIN32
    (void)bytes;
    if (p) ::VirtualFree(p, 0, MEM_RELEASE);
#else
    if (p) ::munmap(p, bytes);
#endif
}

[[maybe_unused]] inline size_t gc_os_page_size() noexcept {
    static const size_t kPage = []() noexcept -> size_t {
#ifdef _WIN32
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        return (si.dwPageSize > 0) ? static_cast<size_t>(si.dwPageSize) : 4096u;
#else
        long p = ::sysconf(_SC_PAGESIZE);
        return (p > 0) ? static_cast<size_t>(p) : 4096u;
#endif
    }();
    return kPage;
}

[[noreturn]] void gc_throw_oom() {
    static McjThrowable oom(&MCJ_CLS_java_lang_OutOfMemoryError, nullptr, nullptr);
    throw static_cast<McjObj*>(&oom);
}

// mmap-backed growable vector: NEVER calls glibc malloc/free, so safe during STW pauses.
template <typename T>
struct MmapVec {
    T* data = nullptr;
    size_t len = 0;
    size_t cap = 0;

    void clear() noexcept { len = 0; }
    bool empty() const noexcept { return len == 0; }
    T pop_back() noexcept { return data[--len]; }

    void release_if_over(size_t max_keep_bytes) noexcept {
        len = 0;
        if (!data) return;
        size_t bytes = (cap * sizeof(T) + 4095u) & ~size_t(4095u);
        if (bytes > max_keep_bytes) {
            gc_os_free(data, bytes);
            data = nullptr;
            cap = 0;
        }
    }

    [[gnu::noinline, gnu::cold]] void grow() {
        size_t new_cap = (cap == 0) ? (65536u / sizeof(T) > 64u ? 65536u / sizeof(T) : 64u) : cap * 2u;
        if (new_cap < cap || new_cap > SIZE_MAX / sizeof(T)) gc_throw_oom();
        size_t new_bytes = (new_cap * sizeof(T) + 4095u) & ~size_t(4095u);
        void* p = gc_os_alloc_rw(new_bytes);
        if (!p) gc_throw_oom();
        if (data && len > 0) std::memcpy(p, data, len * sizeof(T));
        if (data) {
            size_t old_bytes = (cap * sizeof(T) + 4095u) & ~size_t(4095u);
            gc_os_free(data, old_bytes);
        }
        data = static_cast<T*>(p);
        cap = new_bytes / sizeof(T);
    }

    inline void push(const T& v) {
        if (len >= cap) [[unlikely]] grow();
        data[len++] = v;
    }

    inline void push_batch(const T* src, size_t n) {
        while (len + n > cap) grow();
        if (n > 0) {
            std::memcpy(data + len, src, n * sizeof(T));
            len += n;
        }
    }
};

struct GcArena {
#ifdef _WIN32
    // VirtualFree(..., MEM_RELEASE) requires the exact original base address;
    // keep the unaligned reservation separately from aligned `base`.
    void* raw_base = nullptr;
    size_t raw_bytes = 0;
#endif
    uint8_t* base = nullptr;
    size_t bytes = 0;
    // Lazily allocated 1-bit-per-slab map for slabs returned via MADV_DONTNEED.
    uint64_t* decommitted_bits = nullptr;
    uint32_t num_slabs = 0;
    uint32_t next_virgin = 0;
    uint32_t free_count = 0;
    uint32_t decommitted_count = 0;
    uint32_t decommit_hint_word = 0;
    bool is_primary = false;
    bool active = false;
};

enum GcSlabState : uint8_t {
    SLAB_FREE = 0,
    SLAB_ACTIVE = 1,
    SLAB_PARTIAL = 2,
    SLAB_FULL = 3,
    SLAB_DRAINING = 4,
};

struct alignas(64) GcSlab {
    uint64_t magic;
    GcArena* arena;
    GcSlab* list_prev;
    GcSlab* list_next;
    GcSlab* all_next;
    void* free_head;
    uint32_t slot_size;
    uint32_t capacity;
    uint32_t bump_idx;
    uint16_t live_count;
    uint8_t size_class;
    uint8_t state;
    inline uint8_t load_state_relaxed() const noexcept { return __atomic_load_n(&state, __ATOMIC_RELAXED); }
    inline uint8_t load_state_acquire() const noexcept { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }
    inline void store_state_release(uint8_t st) noexcept { __atomic_store_n(&state, st, __ATOMIC_RELEASE); }
    uint64_t alloc_bits[kSlabBitmapWords];
    uint64_t mark_bits[kSlabBitmapWords];
    uint64_t dtor_bits[kSlabBitmapWords];
    uint64_t drain_bits[kSlabBitmapWords];
    uint32_t draining_count;
    uint8_t free_list_dirty;
    uint8_t scan_word; // next alloc_bits word [0..kSlabBitmapWords] to scan while free_list_dirty != 0
    uint8_t scan_bit;  // next bit [0..63] inside alloc_bits[scan_word]
};
static_assert(kSlabBitmapWords <= UINT8_MAX, "scan_word requires kSlabBitmapWords <= 255");
static_assert(offsetof(GcSlab, alloc_bits) == kMcjGcAllocBitsOff, "alloc_bits offset mismatch");
static_assert(offsetof(GcSlab, mark_bits) == kMcjGcMarkBitsOff, "mark_bits offset mismatch");
static_assert(offsetof(GcSlab, dtor_bits) == kMcjGcDtorBitsOff, "dtor_bits offset mismatch");
static_assert(offsetof(GcSlab, drain_bits) == kMcjGcDrainBitsOff, "drain_bits offset mismatch");
static_assert(sizeof(GcSlab) <= kMcjGcSlabDataOff, "GcSlab header exceeds kMcjGcSlabDataOff");

struct GcSlabList {
    GcSlab* head = nullptr;
    size_t count = 0;

    bool empty() const noexcept { return head == nullptr; }
    void push_front(GcSlab* s) noexcept {
        s->list_prev = nullptr;
        s->list_next = head;
        if (head) head->list_prev = s;
        head = s;
        ++count;
    }
    void remove(GcSlab* s) noexcept {
        if (s->list_prev) s->list_prev->list_next = s->list_next;
        else if (head == s) head = s->list_next;
        if (s->list_next) s->list_next->list_prev = s->list_prev;
        s->list_prev = nullptr;
        s->list_next = nullptr;
        if (count > 0) --count;
    }
    GcSlab* pop_front() noexcept {
        GcSlab* s = head;
        if (!s) return nullptr;
        remove(s);
        return s;
    }
};

struct alignas(16) GcLargeObj {
    uint64_t magic;
    GcLargeObj* prev;
    GcLargeObj* next;
    size_t obj_size;
    size_t map_size;
    uint8_t published;
    uint8_t marked;
    uint8_t needs_dtor;
    uint8_t draining;
    uint32_t _pad;
};
static_assert(sizeof(GcLargeObj) == 48, "GcLargeObj header must be 16-byte aligned");

struct GcLargeRange {
    uintptr_t lo;
    uintptr_t hi;
    GcLargeObj* node;
};

// 2-level radix bitmap: 1 bit per 64 KiB slab across 48-bit user VA.
struct GcRadixMap {
    uint64_t* l1[kRadixL1Size]{};
    uintptr_t min_addr = UINTPTR_MAX;
    uintptr_t max_addr = 0;

    inline bool test(uintptr_t addr) const noexcept {
        uintptr_t lo = __atomic_load_n(&min_addr, __ATOMIC_ACQUIRE);
        uintptr_t hi = __atomic_load_n(&max_addr, __ATOMIC_ACQUIRE);
        if (addr < lo || addr >= hi) return false;
        size_t i1 = static_cast<size_t>(addr >> 32);
        if (i1 >= kRadixL1Size) return false;
        uint64_t* leaf = __atomic_load_n(&l1[i1], __ATOMIC_ACQUIRE);
        if (!leaf) return false;
        size_t slab_idx = static_cast<size_t>((addr >> 16) & 0xFFFFu);
        return ((__atomic_load_n(&leaf[slab_idx >> 6], __ATOMIC_ACQUIRE) >> (slab_idx & 63u)) & 1u) != 0;
    }

    inline bool test_stw(uintptr_t addr) const noexcept {
        size_t i1 = static_cast<size_t>(addr >> 32);
        if (i1 >= kRadixL1Size) return false;
        const uint64_t* leaf = l1[i1];
        if (!leaf) return false;
        size_t slab_idx = static_cast<size_t>((addr >> 16) & 0xFFFFu);
        return ((__atomic_load_n(&leaf[slab_idx >> 6], __ATOMIC_RELAXED) >> (slab_idx & 63u)) & 1u) != 0;
    }

    void set(uintptr_t addr) {
        size_t i1 = static_cast<size_t>(addr >> 32);
        if (i1 >= kRadixL1Size) gc_throw_oom();
        uint64_t* leaf = l1[i1];
        if (!leaf) {
            void* p = gc_os_alloc_rw(kRadixL2Words * sizeof(uint64_t));
            if (!p) gc_throw_oom();
            leaf = static_cast<uint64_t*>(p);
            __atomic_store_n(&l1[i1], leaf, __ATOMIC_RELEASE);
        }
        size_t slab_idx = static_cast<size_t>((addr >> 16) & 0xFFFFu);
        __atomic_fetch_or(&leaf[slab_idx >> 6], 1ULL << (slab_idx & 63u), __ATOMIC_RELEASE);
        uintptr_t lo = __atomic_load_n(&min_addr, __ATOMIC_RELAXED);
        if (addr < lo) __atomic_store_n(&min_addr, addr, __ATOMIC_RELEASE);
        uintptr_t hi = __atomic_load_n(&max_addr, __ATOMIC_RELAXED);
        if (addr + kMcjGcSlabSize > hi) __atomic_store_n(&max_addr, addr + kMcjGcSlabSize, __ATOMIC_RELEASE);
    }

    void clear(uintptr_t addr) noexcept {
        size_t i1 = static_cast<size_t>(addr >> 32);
        if (i1 >= kRadixL1Size) return;
        uint64_t* leaf = l1[i1];
        if (!leaf) return;
        size_t slab_idx = static_cast<size_t>((addr >> 16) & 0xFFFFu);
        __atomic_fetch_and(&leaf[slab_idx >> 6], ~(1ULL << (slab_idx & 63u)), __ATOMIC_RELEASE);
    }
};

struct alignas(64) GcThreadSlot {
    std::atomic<uint32_t> state{0};      // 0=FREE, 1=RUNNING, 2=STOPPED
    std::atomic<uint64_t> stop_epoch{0};
    std::atomic<uint64_t> deferred_epoch{0};
#ifdef _WIN32
    HANDLE win_thread = nullptr;
#else
    pthread_t pt{};
#endif
    McjGcTlsFast* tls_ptr = nullptr;
    uintptr_t stack_low = 0;
    uintptr_t stack_high = 0;
    uintptr_t saved_sp = 0;
#ifdef _WIN32
    uintptr_t saved_regs[16]{};
#endif
    GcSlab* cur_slab[kMcjGcNumClasses]{};
#if defined(__linux__) || defined(__ANDROID__)
    sem_t resume_sem{};
#endif
    bool sem_inited = false;
};

constexpr size_t kMaxMarkThreads = 16;

inline void gc_cpu_relax_early() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

struct GcSpinLock {
    std::atomic<uint32_t> flag{0};
    void lock() noexcept {
        while (flag.exchange(1u, std::memory_order_acquire) != 0u) {
            while (flag.load(std::memory_order_relaxed) != 0u) gc_cpu_relax_early();
        }
    }
    void unlock() noexcept { flag.store(0u, std::memory_order_release); }
};

struct alignas(64) GcMarkWorker {
    MmapVec<McjObj*> local_stack;
    MmapVec<McjObj*> local_weaks;
    MmapVec<McjObj*> local_unmanaged;
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
    struct SweepList {
        GcSlab* head = nullptr;
        GcSlab* tail = nullptr;
        size_t count = 0;
        void clear() noexcept { head = nullptr; tail = nullptr; count = 0; }
        inline void push(GcSlab* s) noexcept {
            s->list_prev = nullptr;
            s->list_next = head;
            if (head) head->list_prev = s;
            else tail = s;
            head = s;
            ++count;
        }
        inline void splice_into(GcSlabList& dst) noexcept {
            if (count == 0) return;
            tail->list_next = dst.head;
            if (dst.head) dst.head->list_prev = tail;
            dst.head = head;
            dst.count += count;
            clear();
        }
    };
    SweepList local_partial[kMcjGcNumClasses]{};
    SweepList local_full{};
    SweepList local_draining{};
    SweepList local_free{};
    size_t local_live_bytes = 0;
    sem_t start_sem{};
    sem_t done_sem{};
#endif
};

constexpr size_t kLargeCacheBins = 64;

inline size_t gc_large_cache_bin(size_t msz) noexcept {
    size_t pages = msz >> 12;
    if (pages < 4u) return pages;
    uint32_t msb = static_cast<uint32_t>(63 - __builtin_clzll(static_cast<unsigned long long>(pages)));
    size_t sub = (pages >> (msb - 2u)) & 3u;
    size_t bin = static_cast<size_t>(msb) * 4u + sub;
    return bin < kLargeCacheBins ? bin : (kLargeCacheBins - 1u);
}

struct GcGlobal {
    std::mutex stw_mu;   // serializes collectors & thread register/unregister
    std::mutex heap_mu;  // protects arenas, slab lists, large list, roots

    std::atomic<uint64_t> epoch{0}; // odd = STW stop requested, even = running
    std::atomic<uint32_t> max_slot{0};
#if defined(__linux__) || defined(__ANDROID__)
    sem_t ack_sem{};
#endif
    bool signal_installed = false;
    bool enabled = true;
    bool stats_enabled = false;
    std::atomic<bool> shutting_down{false};
    bool threshold_pinned_by_env = false;
    bool trim_enabled = false;
    bool adaptive_arena = true;

    size_t arena_size = kDefaultGcArenaSize;
    size_t max_arena_size = kDefaultMaxAdaptiveArenaSize;
    size_t max_heap_bytes = 0;
    size_t base_threshold = (kDefaultGcArenaSize * 3ULL) / 4ULL;
    std::atomic<size_t> adaptive_arena_step{kDefaultGcArenaSize};
    std::atomic<size_t> peak_arena_bytes{kDefaultGcArenaSize};
    uint32_t adaptive_mult_q4 = 6u; // target headroom in quarters of live_bytes (6 = 1.5x .. 16 = 4.0x)
    uint32_t gc_pressure_streak = 0u;
    uint32_t low_live_streak = 0u;
    uint64_t last_gc_end_ns = 0u;
    std::atomic<size_t> gc_threshold{(kDefaultGcArenaSize * 3ULL) / 4ULL};
    std::atomic<size_t> gc_soft_threshold{(kDefaultGcArenaSize * 3ULL) / 4ULL};
    std::atomic<size_t> bytes_since_gc{0};
    std::atomic<size_t> total_allocated{0};
    std::atomic<size_t> live_bytes{0};
    std::atomic<size_t> external_live_est{0};
    std::atomic<size_t> arena_count{0};
    std::atomic<size_t> total_mmap_arenas{0};
    std::atomic<size_t> munmap_arenas{0};
    std::atomic<size_t> committed_slabs{0};
    std::atomic<size_t> decommit_slabs{0};
    std::atomic<size_t> large_bytes_stat{0};
    std::atomic<size_t> large_cache_bytes_stat{0};
    std::atomic<size_t> cycle_count{0};
    std::atomic<size_t> forced_cycles{0};
    std::atomic<size_t> abort_count{0};
    std::atomic<uint64_t> total_pause_us{0};
    std::atomic<uint64_t> total_stw_us{0};
    std::atomic<uint64_t> total_mark_us{0};
    std::atomic<uint64_t> total_sweep_us{0};
    std::atomic<uint64_t> total_dtor_us{0};

    GcRadixMap radix;
    GcArena arenas[kMaxArenas]{};
    uint32_t arena_hwm = 0;

    GcSlab* all_slabs = nullptr;
    GcSlabList free_slabs;
    GcSlabList partial_slabs[kMcjGcNumClasses]{};
    GcSlabList full_slabs;
    GcSlabList draining_slabs;

    GcLargeObj* large_head = nullptr;
    size_t large_count = 0;
    size_t large_bytes = 0;
    uintptr_t large_min = UINTPTR_MAX;
    uintptr_t large_max = 0;
    GcLargeObj* large_cache_bins[kLargeCacheBins]{};
    uint64_t large_cache_mask = 0;
    size_t large_cache_bytes = 0;

    MmapVec<McjObj*> pinned_roots;
    MmapVec<McjObj**> static_roots;
    MmapVec<McjObj*> mark_stack;
    MmapVec<McjObj*> marked_unmanaged;
    MmapVec<McjObj*> marked_weaks;
    MmapVec<McjObj*> pending_enqueues;
    MmapVec<McjObj*> pending_dtors;
    MmapVec<GcLargeObj*> pending_large_dtors;
    MmapVec<GcLargeRange> large_ranges;
    bool large_ranges_valid = false;

    // Parallel STW mark/sweep pool (worker 0 = collector thread; 1..mark_helper_count = helper pthreads).
    bool mark_pool_inited = false;
    uint32_t mark_helper_count = 0;
    uint32_t mark_total_threads = 1;
    uint32_t worker_mode = 0; // 0 = mark, 1 = sweep
    uint32_t sweep_num_arenas = 0;
    uint32_t sweep_total_slabs = 0;
    uint32_t sweep_arena_ids[kMaxArenas]{};
    uint32_t sweep_arena_prefix[kMaxArenas + 1]{};
    std::atomic<uint32_t> sweep_cursor{0};
    GcSpinLock mark_lock;
    std::atomic<uint32_t> mark_active{0};
    std::atomic<uint32_t> mark_work_nonempty{0};
    std::atomic<uint32_t> mark_futex{0};
    std::atomic<uint32_t> mark_waiters{0};
    GcMarkWorker mark_workers[kMaxMarkThreads]{};

    GcThreadSlot slots[kMaxThreads]{};
    // Scratch array for stop-the-world targets (owned exclusively under stw_mu)
    // so gc_collect_impl does not reserve 8 KiB on the collector thread stack.
    GcThreadSlot* stw_targets[kMaxThreads]{};
};

// Deferred post-STW enqueue helper defined alongside McjRefQueueObj.
void gc_enqueue_pending_refs(McjObj* const* refs, size_t count);

// Immortal storage so static destructors at process exit never race with daemon threads.
GcGlobal& gc_global() {
    static GcGlobal* g = []() {
        void* p = gc_os_alloc_rw((sizeof(GcGlobal) + 4095u) & ~size_t(4095u));
        if (!p) std::abort();
        return ::new (p) GcGlobal();
    }();
    return *g;
}

thread_local GcThreadSlot* g_mcj_gc_slot = nullptr;

#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
void gc_suspend_handler(int /*sig*/) {
    int saved_errno = errno;
    GcGlobal& g = gc_global();
    uint64_t ep = g.epoch.load(std::memory_order_acquire);
    if ((ep & 1u) == 0) {
        errno = saved_errno;
        return;
    }
    pthread_t self = pthread_self();
    uint32_t hi = g.max_slot.load(std::memory_order_acquire);
    GcThreadSlot* slot = nullptr;
    for (uint32_t i = 0; i < hi; ++i) {
        if (g.slots[i].state.load(std::memory_order_acquire) == 1 &&
            pthread_equal(g.slots[i].pt, self)) {
            slot = &g.slots[i];
            break;
        }
    }
    if (!slot || !slot->tls_ptr) {
        errno = saved_errno;
        return;
    }
    if (__atomic_load_n(&slot->tls_ptr->defer_depth, __ATOMIC_RELAXED) != 0u) {
        slot->deferred_epoch.store(ep, std::memory_order_release);
        errno = saved_errno;
        return;
    }
    jmp_buf regs;
    std::memset(&regs, 0, sizeof(regs));
    (void)setjmp(regs);
    volatile uintptr_t sp_probe = 0;
    uintptr_t rlo = reinterpret_cast<uintptr_t>(&regs);
    uintptr_t slo = reinterpret_cast<uintptr_t>(&sp_probe);
    slot->saved_sp = (rlo < slo) ? rlo : slo;
    if (g.epoch.load(std::memory_order_acquire) != ep) {
        errno = saved_errno;
        return;
    }
    slot->stop_epoch.store(ep, std::memory_order_relaxed);
    slot->state.store(2, std::memory_order_release);
    sem_post(&g.ack_sem);
    while (g.epoch.load(std::memory_order_acquire) == ep) {
        if (sem_wait(&slot->resume_sem) == 0) {
            if (g.epoch.load(std::memory_order_acquire) != ep) break;
        }
    }
    slot->state.store(1, std::memory_order_release);
    errno = saved_errno;
}
#endif

void gc_ensure_signal_installed_locked(GcGlobal& g) {
    if (g.signal_installed) return;
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
    sem_init(&g.ack_sem, 0, 0);
    struct sigaction sa{};
    sa.sa_handler = gc_suspend_handler;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, kGcSuspendSig);
    sa.sa_flags = SA_RESTART;
    sigaction(kGcSuspendSig, &sa, nullptr);
#endif
    g.signal_installed = true;
}

void gc_query_stack_bounds(uintptr_t& low_out, uintptr_t& high_out) {
    low_out = 0;
    high_out = 0;
#if defined(__linux__) || defined(__ANDROID__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* addr = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&attr, &addr, &sz) == 0 && addr && sz > 0) {
            low_out = reinterpret_cast<uintptr_t>(addr);
            high_out = low_out + sz;
        }
        pthread_attr_destroy(&attr);
    }
#elif defined(_WIN32)
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    ::GetCurrentThreadStackLimits(&low, &high);
    if (low != 0 && high > low) {
        low_out = static_cast<uintptr_t>(low);
        high_out = static_cast<uintptr_t>(high);
    }
#endif
}

struct GcThreadAutoUnreg {
    ~GcThreadAutoUnreg() {
        mcj_gc_unregister_current_thread();
    }
};

inline size_t gc_effective_arena_bytes(const GcGlobal& g) noexcept {
    if (!g.adaptive_arena) return g.arena_size;
    size_t step = g.adaptive_arena_step.load(std::memory_order_relaxed);
    return step > g.arena_size ? step : g.arena_size;
}

inline size_t gc_large_cache_cap(const GcGlobal& g) noexcept {
    constexpr size_t kHardCap = 256ULL * 1024ULL * 1024ULL;
    size_t q = gc_effective_arena_bytes(g) / 4u;
    return q < kHardCap ? q : kHardCap;
}

inline size_t gc_large_cache_max_obj(const GcGlobal& g) noexcept {
    constexpr size_t kHardObj = 64ULL * 1024ULL * 1024ULL;
    size_t q = gc_effective_arena_bytes(g) / 8u;
    return q < kHardObj ? q : kHardObj;
}

inline size_t gc_align_arena_bytes(size_t sz, size_t cap) noexcept {
    if (sz > cap) sz = cap;
    constexpr size_t kHugePageSize = 2ULL * 1024ULL * 1024ULL;
    if (sz >= kHugePageSize) {
        size_t up = (sz <= kMaxGcArenaSize - (kHugePageSize - 1u))
                        ? ((sz + kHugePageSize - 1u) & ~(kHugePageSize - 1u))
                        : (kMaxGcArenaSize & ~(kHugePageSize - 1u));
        sz = (up <= cap) ? up : (cap & ~(kMcjGcSlabSize - 1u));
    } else {
        size_t up = (sz + kMcjGcSlabSize - 1u) & ~(kMcjGcSlabSize - 1u);
        sz = (up <= cap) ? up : (cap & ~(kMcjGcSlabSize - 1u));
    }
    if (sz < kMinGcArenaSize) sz = kMinGcArenaSize;
    return sz;
}

inline size_t gc_mapped_arena_bytes_locked(const GcGlobal& g) noexcept {
    size_t total = 0u;
    for (uint32_t i = 0; i < g.arena_hwm; ++i) {
        if (g.arenas[i].active) total += g.arenas[i].bytes;
    }
    return total;
}

size_t gc_flush_large_cache(GcGlobal& g) noexcept;

// Pre-zero [sizeof(GcLargeObj), msz) without faulting untouched demand-paged tail
// pages (e.g. sparse 256 KiB per-class scratch buffers). Resident pages are zeroed
// in-place; non-resident pages receive MADV_DONTNEED (no-op on unfaulted PTEs, and
// drops any swapped-out dirty pages so subsequent reads are guaranteed zero).
bool gc_scrub_large_for_cache(GcLargeObj* lo, size_t msz) noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
    const size_t kPage = gc_os_page_size();
    if (kPage < sizeof(GcLargeObj) || (msz % kPage) != 0u) return false;
    const size_t npages = msz / kPage;
    if (npages == 0u) return false;
    constexpr size_t kChunkPages = 4096u;
    unsigned char vec[kChunkPages];
    auto* base = reinterpret_cast<uint8_t*>(lo);
    for (size_t base_p = 0; base_p < npages; base_p += kChunkPages) {
        size_t chunk = (npages - base_p < kChunkPages) ? (npages - base_p) : kChunkPages;
        uint8_t* cbase = base + base_p * kPage;
        if (::mincore(cbase, chunk * kPage, vec) != 0) return false;
        size_t i = 0;
        while (i < chunk) {
            const bool res = (vec[i] & 1u) != 0u;
            size_t j = i + 1u;
            while (j < chunk && ((vec[j] & 1u) != 0u) == res) ++j;
            const bool is_page0 = (base_p == 0u && i == 0u);
            if (res || is_page0) {
                size_t off = is_page0 ? sizeof(GcLargeObj) : (i * kPage);
                size_t end = res ? (j * kPage) : kPage;
                std::memset(cbase + off, 0, end - off);
                if (!res && j > 1u) {
                    if (::madvise(cbase + kPage, (j - 1u) * kPage, MADV_DONTNEED) != 0) return false;
                }
            } else {
                if (::madvise(cbase + i * kPage, (j - i) * kPage, MADV_DONTNEED) != 0) return false;
            }
            i = j;
        }
    }
    return true;
#else
    (void)lo;
    (void)msz;
    return false;
#endif
}

void gc_flush_slot_locked(GcGlobal& g, GcThreadSlot* slot, bool to_lists) {
    McjGcTlsFast* tls = slot->tls_ptr;
    for (size_t sc = 0; sc < kMcjGcNumClasses; ++sc) {
        GcSlab* s = slot->cur_slab[sc];
        if (!s) continue;
        uint8_t* data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
        if (s->free_list_dirty != 0) {
            // While dirty, tls->bump_cur/bump_end covers only a scanned sub-run inside
            // [0, s->bump_idx), not the slab high-water mark. Preserve s->bump_idx and
            // reset scan cursor so the next refill/GC re-scans ~alloc_bits from slot 0.
            if (tls) {
                tls->bump_cur[sc] = nullptr;
                tls->bump_end[sc] = nullptr;
                tls->free_head[sc] = nullptr;
            }
            s->free_head = nullptr;
            s->scan_word = 0;
            s->scan_bit = 0;
        } else if (tls) {
            if (tls->bump_cur[sc] != nullptr && tls->bump_cur[sc] >= data_base) {
                uint32_t b = static_cast<uint32_t>((tls->bump_cur[sc] - data_base) / s->slot_size);
                if (b > s->capacity) b = s->capacity;
                if (b > s->bump_idx) s->bump_idx = b;
            }
            s->free_head = tls->free_head[sc];
            tls->bump_cur[sc] = nullptr;
            tls->bump_end[sc] = nullptr;
            tls->free_head[sc] = nullptr;
        }
        slot->cur_slab[sc] = nullptr;
        if (to_lists) {
            if (s->bump_idx < s->capacity || s->free_head != nullptr || s->free_list_dirty != 0) {
                s->store_state_release(SLAB_PARTIAL);
                g.partial_slabs[sc].push_front(s);
            } else {
                s->store_state_release(SLAB_FULL);
                g.full_slabs.push_front(s);
            }
        }
    }
}

GcArena* gc_map_arena_locked(GcGlobal& g, bool is_primary) {
    uint32_t idx = kMaxArenas;
    for (uint32_t i = 0; i < kMaxArenas; ++i) {
        if (!g.arenas[i].active) { idx = i; break; }
    }
    if (idx == kMaxArenas) gc_throw_oom();
    size_t sz = g.arena_size;
    if (g.adaptive_arena && !is_primary) {
        size_t cap = g.max_arena_size;
        if (g.max_heap_bytes > 0u && g.max_heap_bytes < cap) cap = g.max_heap_bytes;
        if (cap < kMinGcArenaSize) cap = kMinGcArenaSize;
        size_t cur_step = g.adaptive_arena_step.load(std::memory_order_relaxed);
        size_t doubled = (cur_step <= cap / 2u) ? (cur_step * 2u) : cap;
        size_t step_floor = std::min(kFirstAdaptiveStepBytes, cap);
        sz = gc_align_arena_bytes(std::max(doubled, step_floor), cap);
    }
    constexpr size_t kHugePageSize = 2ULL * 1024ULL * 1024ULL;
    const size_t align = (sz >= kHugePageSize) ? kHugePageSize : kMcjGcSlabSize;
    size_t req = sz + align;
    auto reserve_arena = [&](size_t bytes) noexcept -> void* {
#ifdef _WIN32
        // Reserve VA without committing so unused tail/alignment padding does not
        // consume commit charge; slabs are committed on demand in gc_carve_virgin_slab_locked.
        return ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
#else
        return gc_os_alloc_rw(bytes);
#endif
    };
    void* raw = reserve_arena(req);
    if (!raw && g.large_cache_mask != 0) {
        uint64_t m = g.large_cache_mask;
        g.large_cache_mask = 0;
        g.large_cache_bytes = 0;
        g.large_cache_bytes_stat.store(0, std::memory_order_relaxed);
        while (m) {
            uint32_t b = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ULL;
            GcLargeObj* list = g.large_cache_bins[b];
            g.large_cache_bins[b] = nullptr;
            while (list) {
                GcLargeObj* nxt = list->next;
                gc_os_free(list, list->map_size);
                list = nxt;
            }
        }
        raw = reserve_arena(req);
    }
    if (!raw) gc_throw_oom();
    uintptr_t r = reinterpret_cast<uintptr_t>(raw);
    uintptr_t aligned = (r + align - 1u) & ~uintptr_t(align - 1u);
#ifndef _WIN32
    size_t head_trim = static_cast<size_t>(aligned - r);
    size_t tail_trim = align - head_trim;
    if (head_trim > 0) ::munmap(raw, head_trim);
    if (tail_trim > 0) ::munmap(reinterpret_cast<void*>(aligned + sz), tail_trim);
#endif
    // Keep 2 MiB alignment so kernels with transparent hugepages enabled can back
    // arenas opportunistically, without issuing MADV_HUGEPAGE (which triggers
    // synchronous direct compaction stalls under defrag=madvise).

    GcArena& a = g.arenas[idx];
#ifdef _WIN32
    a.raw_base = raw;
    a.raw_bytes = req;
#endif
    a.base = reinterpret_cast<uint8_t*>(aligned);
    a.bytes = sz;
    a.decommitted_bits = nullptr;
    a.num_slabs = static_cast<uint32_t>(sz / kMcjGcSlabSize);
    a.next_virgin = 0;
    a.free_count = 0;
    a.decommitted_count = 0;
    a.decommit_hint_word = 0;
    a.is_primary = is_primary;
    a.active = true;
    if (idx + 1u > g.arena_hwm) g.arena_hwm = idx + 1u;
    if (g.adaptive_arena && !is_primary) {
        g.adaptive_arena_step.store(sz, std::memory_order_relaxed);
        size_t prev_peak = g.peak_arena_bytes.load(std::memory_order_relaxed);
        if (sz > prev_peak) g.peak_arena_bytes.store(sz, std::memory_order_relaxed);
    }
    g.arena_count.fetch_add(1, std::memory_order_relaxed);
    g.total_mmap_arenas.fetch_add(1, std::memory_order_relaxed);
    return &a;
}

void gc_init_slab_for_class(GcSlab* s, uint32_t sc) noexcept {
    s->slot_size = kMcjGcClassSizes[sc];
    s->capacity = static_cast<uint32_t>((kMcjGcSlabSize - kMcjGcSlabDataOff) / s->slot_size);
    s->bump_idx = 0;
    s->live_count = 0;
    s->draining_count = 0;
    s->free_list_dirty = 0;
    s->scan_word = 0;
    s->scan_bit = 0;
    s->size_class = static_cast<uint8_t>(sc);
    s->free_head = nullptr;
    // Callers only pass virgin mmap slabs or SLAB_FREE slabs returned from sweep /
    // recycle_drained_slab_locked, both of which already have all 4 bitmaps zeroed.
    s->store_state_release(SLAB_ACTIVE);
}

GcSlab* gc_carve_virgin_slab_locked(GcGlobal& g) {
    for (uint32_t i = 0; i < g.arena_hwm; ++i) {
        GcArena& a = g.arenas[i];
        if (!a.active) continue;
        uint32_t sidx = UINT32_MAX;
#ifdef _WIN32
        bool from_decommitted = false;
        uint32_t dec_wi = 0u;
        uint32_t dec_b = 0u;
#endif
        if (a.decommitted_count != 0u) [[unlikely]] {
            uint32_t nwords = (a.num_slabs + 63u) >> 6;
            uint32_t start = (a.decommit_hint_word < nwords) ? a.decommit_hint_word : 0u;
            for (uint32_t off = 0; off < nwords; ++off) {
                uint32_t wi = start + off;
                if (wi >= nwords) wi -= nwords;
                uint64_t w = a.decommitted_bits[wi];
                if (w != 0ULL) {
                    uint32_t b = static_cast<uint32_t>(__builtin_ctzll(w));
                    sidx = (wi << 6) | b;
                    a.decommitted_bits[wi] = w & (w - 1ULL);
                    --a.decommitted_count;
                    a.decommit_hint_word = wi;
#ifdef _WIN32
                    from_decommitted = true;
                    dec_wi = wi;
                    dec_b = b;
#endif
                    break;
                }
            }
        }
        if (sidx == UINT32_MAX) {
            if (a.next_virgin >= a.num_slabs) continue;
            sidx = a.next_virgin++;
        }
        auto* s = reinterpret_cast<GcSlab*>(a.base + static_cast<size_t>(sidx) * kMcjGcSlabSize);
#ifdef _WIN32
        if (!::VirtualAlloc(s, kMcjGcSlabSize, MEM_COMMIT, PAGE_READWRITE)) {
            if (from_decommitted) {
                a.decommitted_bits[dec_wi] |= (1ULL << dec_b);
                ++a.decommitted_count;
            } else {
                --a.next_virgin;
            }
            return nullptr;
        }
#endif
        s->magic = kSlabMagic;
        s->arena = &a;
        s->list_prev = nullptr;
        s->list_next = nullptr;
        s->all_next = g.all_slabs;
        g.all_slabs = s;
        g.radix.set(reinterpret_cast<uintptr_t>(s));
        g.committed_slabs.fetch_add(1u, std::memory_order_relaxed);
        return s;
    }
    return nullptr;
}

// Rebuild the partial-slab free list in ascending FIFO order so newly allocated
// objects preserve forward spatial locality for both mutator access and marking
// (and avoid frequent slow-path refills from small chunked rebuilds).
void gc_rebuild_free_list(GcSlab* s) noexcept {
    void* head = nullptr;
    void** tail = &head;
    const uint32_t bump = s->bump_idx;
    const uint32_t full_words = bump >> 6;
    uint8_t* word_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
    const size_t ss = s->slot_size;
    const size_t word_stride = ss << 6;
    for (uint32_t wi = 0; wi < full_words; ++wi, word_base += word_stride) {
        uint64_t avail = ~s->alloc_bits[wi];
        if (avail == ~0ULL) {
            uint8_t* p = word_base;
            for (uint32_t k = 0; k < 64u; ++k, p += ss) {
                if ((k & 7u) == 0u) __builtin_prefetch(p + (ss << 3), 1, 1);
                *tail = p;
                tail = reinterpret_cast<void**>(p);
            }
            continue;
        }
        while (avail) {
            uint32_t b = static_cast<uint32_t>(__builtin_ctzll(avail));
            avail &= avail - 1ULL;
            void* p = word_base + static_cast<size_t>(b) * ss;
            *tail = p;
            tail = reinterpret_cast<void**>(p);
        }
    }
    uint32_t rem = bump & 63u;
    if (rem) {
        uint64_t avail = (~s->alloc_bits[full_words]) & ((1ULL << rem) - 1ULL);
        while (avail) {
            uint32_t b = static_cast<uint32_t>(__builtin_ctzll(avail));
            avail &= avail - 1ULL;
            void* p = word_base + static_cast<size_t>(b) * ss;
            *tail = p;
            tail = reinterpret_cast<void**>(p);
        }
    }
    *tail = nullptr;
    s->free_head = head;
    s->free_list_dirty = 0;
    s->scan_word = 0;
    s->scan_bit = 0;
}

// Lock-free ascending bitmap-run refill for a dirty partial slab owned by the
// calling thread's TLS slot (caller MUST hold McjGcDeferGuard with empty TLS
// bump_cur/bump_end and free_head[sc] == nullptr).
// Contiguous free runs of >= kMinBumpRun slots (including sub-word runs and runs
// crossing 64-bit word boundaries or extending into a trailing remainder word)
// are handed straight to TLS bump_cur/bump_end with zero writes to the slab
// payload. Shorter sparse runs are linked in ascending FIFO batches capped at
// ~16 KiB / 8 non-empty words (stopping before any bumpable run). Keeps
// free_list_dirty == 1 until all [0, bump_idx) words are consumed so a mid-run
// STW flush or thread exit never shrinks s->bump_idx or drops unscanned slots.
static bool gc_refill_dirty_slab_tls(GcSlab* s, uint32_t sc) noexcept {
    constexpr uint32_t kMinBumpRun = 16u;
    constexpr uint32_t kDirtyBatchBytes = 16384u;
    constexpr uint32_t kDirtyBatchMaxWords = 8u;
    const uint32_t bump = s->bump_idx;
    const uint32_t cap = s->capacity;
    const uint32_t full_words = bump >> 6;
    const uint32_t rem = bump & 63u;
    const uint32_t words = full_words + (rem ? 1u : 0u);
    uint8_t* const data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
    const size_t ss = s->slot_size;

    // Caller ensures w < words (so w == full_words implies rem in [1, 63]).
    auto word_avail = [&](uint32_t w) noexcept -> uint64_t {
        uint64_t av = ~s->alloc_bits[w];
        if (w == full_words) av &= (1ULL << rem) - 1ULL;
        return av;
    };
    // Caller ensures av != 0 and lo in [0, 63] with bit lo set in av.
    auto ones_run_from = [](uint64_t av, uint32_t lo) noexcept -> uint32_t {
        uint64_t sh = av >> lo;
        return (sh == ~0ULL) ? (64u - lo) : static_cast<uint32_t>(__builtin_ctzll(~sh));
    };
    auto is_bumpable_run = [&](uint32_t w, uint32_t lo, uint32_t rlen) noexcept -> bool {
        if (rlen >= kMinBumpRun) return true;
        if (lo + rlen == 64u && w + 1u < words) {
            uint64_t nav = word_avail(w + 1u);
            if ((nav & 1ULL) != 0ULL) return (rlen + ones_run_from(nav, 0u)) >= kMinBumpRun;
        }
        return false;
    };
    auto emit_bump_run = [&](uint32_t w, uint32_t lo, uint32_t first_run) noexcept -> void {
        const uint32_t run_start = (w << 6) + lo;
        uint32_t end_bit = lo + first_run;
        uint32_t run_end = run_start + first_run;
        if (end_bit == 64u) {
            ++w;
            end_bit = 0u;
            while (w < full_words && s->alloc_bits[w] == 0ULL) ++w;
            run_end = w << 6;
            if (w < words) {
                uint64_t nav = word_avail(w);
                if ((nav & 1ULL) != 0ULL) {
                    // For w < full_words, alloc_bits[w] != 0 guarantees nr in [1, 63].
                    // For w == full_words, rem in [1, 63] guarantees nr in [1, rem].
                    uint32_t nr = ones_run_from(nav, 0u);
                    run_end += nr;
                    if (w == full_words && nr == rem) {
                        w = words;
                        end_bit = 0u;
                    } else {
                        end_bit = nr;
                    }
                }
            }
        } else if (w == full_words && end_bit >= rem) {
            w = words;
            end_bit = 0u;
        }
        s->scan_word = static_cast<uint8_t>(w);
        s->scan_bit = static_cast<uint8_t>(end_bit);
        g_mcj_gc_tls.bump_cur[sc] = data_base + static_cast<size_t>(run_start) * ss;
        g_mcj_gc_tls.bump_end[sc] = data_base + static_cast<size_t>(run_end) * ss;
    };

    uint32_t wi = s->scan_word;
    uint32_t bi = s->scan_bit;
    while (wi < words) {
        uint64_t av = word_avail(wi) & (~0ULL << bi);
        if (av == 0ULL) {
            ++wi;
            bi = 0u;
            continue;
        }
        uint32_t lo = static_cast<uint32_t>(__builtin_ctzll(av));
        uint32_t run = ones_run_from(av, lo);
        if (is_bumpable_run(wi, lo, run) || (wi == full_words && lo == 0u && run == rem)) {
            emit_bump_run(wi, lo, run);
            return true;
        }
        const uint32_t max_linked = static_cast<uint32_t>(kDirtyBatchBytes / ss);
        void* head = nullptr;
        void** tail = &head;
        uint32_t batch_words = 0u;
        uint32_t linked = 0u;
        while (wi < words && (linked == 0u || (batch_words < kDirtyBatchMaxWords && linked < max_linked))) {
            uint64_t wav = word_avail(wi) & (~0ULL << bi);
            if (wav == 0ULL) {
                ++wi;
                bi = 0u;
                continue;
            }
            uint8_t* word_base = data_base + static_cast<size_t>(wi << 6) * ss;
            // SWAR test for any run >= kMinBumpRun inside wav (plus top-bit cross-word guard).
            uint64_t r2 = wav & (wav >> 1);
            uint64_t r4 = r2 & (r2 >> 2);
            uint64_t r8 = r4 & (r4 >> 4);
            static_assert(kMinBumpRun == 16u, "SWAR r16 check requires kMinBumpRun == 16");
            uint64_t r16 = r8 & (r8 >> 8);
            if (r16 == 0ULL && (wav >> 63) == 0ULL) {
                while (wav != 0ULL) {
                    uint32_t b = static_cast<uint32_t>(__builtin_ctzll(wav));
                    wav &= wav - 1ULL;
                    void* p = word_base + static_cast<size_t>(b) * ss;
                    *tail = p;
                    tail = reinterpret_cast<void**>(p);
                    ++linked;
                }
                ++batch_words;
                ++wi;
                bi = 0u;
                continue;
            }
            bool stopped_for_run = false;
            while (wav != 0ULL) {
                uint32_t rlo = static_cast<uint32_t>(__builtin_ctzll(wav));
                uint32_t rlen = ones_run_from(wav, rlo);
                if (is_bumpable_run(wi, rlo, rlen)) {
                    bi = rlo;
                    stopped_for_run = true;
                    break;
                }
                uint8_t* p = word_base + static_cast<size_t>(rlo) * ss;
#if defined(__clang__)
                #pragma clang loop unroll(disable)
#endif
                for (uint32_t k = 0u; k < rlen; ++k) {
                    *tail = p;
                    tail = reinterpret_cast<void**>(p);
                    p += ss;
                }
                linked += rlen;
                uint32_t rhi = rlo + rlen;
                wav = (rhi >= 64u) ? 0ULL : (wav & (~0ULL << rhi));
            }
            ++batch_words;
            if (stopped_for_run) break;
            ++wi;
            bi = 0u;
        }
        *tail = nullptr;
        s->scan_word = static_cast<uint8_t>(wi);
        s->scan_bit = static_cast<uint8_t>(bi);
        g_mcj_gc_tls.bump_cur[sc] = nullptr;
        g_mcj_gc_tls.bump_end[sc] = nullptr;
        g_mcj_gc_tls.free_head[sc] = head;
        return head != nullptr;
    }

    s->scan_word = static_cast<uint8_t>(words);
    s->scan_bit = 0u;
    s->free_list_dirty = 0;
    g_mcj_gc_tls.free_head[sc] = nullptr;
    if (bump < cap) {
        g_mcj_gc_tls.bump_cur[sc] = data_base + static_cast<size_t>(bump) * ss;
        g_mcj_gc_tls.bump_end[sc] = data_base + static_cast<size_t>(cap) * ss;
        return true;
    }
    g_mcj_gc_tls.bump_cur[sc] = nullptr;
    g_mcj_gc_tls.bump_end[sc] = nullptr;
    return false;
}

GcLargeObj* gc_find_large_locked(GcGlobal& g, uintptr_t addr) noexcept {
    if (g.large_count == 0 || addr < g.large_min || addr >= g.large_max) return nullptr;
    for (GcLargeObj* lo = g.large_head; lo; lo = lo->next) {
        uintptr_t obj_addr = reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj);
        if (obj_addr == addr && lo->magic == kLargeMagic && lo->published && !lo->draining) return lo;
    }
    return nullptr;
}

GcLargeObj* gc_find_large_stw(const GcGlobal& g, uintptr_t addr) noexcept {
    size_t n = g.large_ranges.len;
    if (n == 0 || addr < g.large_min || addr >= g.large_max) return nullptr;
    const GcLargeRange* arr = g.large_ranges.data;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (arr[mid].lo < addr) lo = mid + 1;
        else hi = mid;
    }
    return (lo < n && arr[lo].lo == addr) ? arr[lo].node : nullptr;
}

GcLargeObj* gc_find_large_interior_stw(const GcGlobal& g, uintptr_t addr) noexcept {
    size_t n = g.large_ranges.len;
    if (n == 0 || addr < g.large_min || addr >= g.large_max) return nullptr;
    const GcLargeRange* arr = g.large_ranges.data;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        if (arr[mid].lo <= addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return nullptr;
    const GcLargeRange& r = arr[lo - 1];
    return (addr < r.hi) ? r.node : nullptr;
}

struct MarkVisitor : McjGcVisitor {
    GcGlobal& g;
    uintptr_t heap_lo;
    uintptr_t heap_hi;
    explicit MarkVisitor(GcGlobal& gg)
        : g(gg), heap_lo(gg.radix.min_addr), heap_hi(gg.radix.max_addr) {}

    [[gnu::always_inline]] inline void mark_slab_obj(GcSlab* s, McjObj* obj, uint32_t idx) {
        uint64_t bit = 1ULL << (idx & 63u);
        uint32_t wi = idx >> 6;
        // mark_bits is only ever set for allocated slots; checking it first avoids
        // loading the cold alloc_bits cache line on already-marked edges.
        if ((s->mark_bits[wi] & bit) != 0) return;
        if ((s->alloc_bits[wi] & bit) == 0) return;
        s->mark_bits[wi] |= bit;
        __builtin_prefetch(obj, 0, 1);
        g.mark_stack.push(obj);
    }

    inline void visit_nonnull(McjObj* obj) {
        uintptr_t w = reinterpret_cast<uintptr_t>(obj);
        if ((w & 7u) != 0) return;
        if (w >= heap_lo && w < heap_hi && g.radix.test_stw(w)) {
            auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
            uint8_t st = s->load_state_relaxed();
            if (s->magic == kSlabMagic && st != SLAB_FREE && st != SLAB_DRAINING) {
                uintptr_t off = w - reinterpret_cast<uintptr_t>(s);
                if (off >= kMcjGcSlabDataOff && s->size_class < kMcjGcNumClasses) {
                    uint32_t rel = static_cast<uint32_t>(off - kMcjGcSlabDataOff);
                    uint32_t idx = mcj_gc_div_class(rel, s->size_class);
                    if (idx < s->capacity && idx * s->slot_size == rel) {
                        mark_slab_obj(s, obj, idx);
                    }
                }
            }
            return;
        }
        if (GcLargeObj* lo = gc_find_large_stw(g, w)) {
            if (!lo->marked) {
                lo->marked = 1;
                g.mark_stack.push(obj);
            }
            return;
        }
        // Unmanaged static / new-allocated singleton object (e.g. ForkJoinPool.commonPool, emptySet)
        if ((obj->gc_bits_load() & MCJ_GC_MARKED) == 0) {
            obj->gc_bits_or_stw(MCJ_GC_MARKED);
            g.marked_unmanaged.push(obj);
            g.mark_stack.push(obj);
        }
    }

    void visit(McjObj* obj) override {
        if (obj) visit_nonnull(obj);
    }

    inline void visit_conservative(uintptr_t w) {
        // Interior-pointer-safe (like Boehm GC_all_interior_pointers): Clang -O3 routinely
        // keeps &obj->field (e.g. `add $0x20, %rax; jmp mcj_alloc`) and drops `obj`.
        if (w >= heap_lo && w < heap_hi && g.radix.test_stw(w)) {
            auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
            uint8_t st = s->load_state_relaxed();
            if (s->magic == kSlabMagic && st != SLAB_FREE && st != SLAB_DRAINING) {
                uintptr_t off = w - reinterpret_cast<uintptr_t>(s);
                if (off >= kMcjGcSlabDataOff && s->size_class < kMcjGcNumClasses) {
                    uint32_t rel = static_cast<uint32_t>(off - kMcjGcSlabDataOff);
                    uint32_t idx = mcj_gc_div_class(rel, s->size_class);
                    if (idx < s->capacity) {
                        uintptr_t obj_addr = reinterpret_cast<uintptr_t>(s) + kMcjGcSlabDataOff +
                                             static_cast<size_t>(idx) * s->slot_size;
                        mark_slab_obj(s, reinterpret_cast<McjObj*>(obj_addr), idx);
                    }
                }
            }
            return;
        }
        if (g.large_count != 0) {
            if (GcLargeObj* lo = gc_find_large_interior_stw(g, w)) {
                if (!lo->marked) {
                    lo->marked = 1;
                    g.mark_stack.push(reinterpret_cast<McjObj*>(reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj)));
                }
            }
        }
    }
};

inline bool gc_is_leaf_class(const McjClassInfo* k) noexcept {
    if (!k) return true;
    int32_t cid = k->cls_id;
    if (cid == MCJ_CID_STRING ||
        (cid >= MCJ_CID_BOOLEAN && cid <= MCJ_CID_DOUBLE)) return true;
    if (k->array_dims == 1 && k->component_type && k->component_type->prim_kind != MCJ_PRIM_REF) return true;
    if (const McjObjHooks* h = k->hooks) {
        // Generated classes, lambdas, and annotation proxies always emit exact ref_offsets;
        // base_kind == MCJ_BASE_OBJ (0) has no runtime C++ GC fields in McjObj.
        return h->base_kind == 0 && h->ref_offset_count == 0;
    }
    return false;
}

inline bool gc_has_exact_trace(int32_t cid) noexcept {
    switch (cid) {
        case MCJ_CID_STRINGBUILDER:
        case MCJ_CID_STRINGBUFFER:
        case MCJ_CID_SINGLETON_LIST:
        case MCJ_CID_ARRAYLIST:
        case MCJ_CID_LINKEDLIST:
        case MCJ_CID_ARRAYDEQUE:
        case MCJ_CID_HASHMAP:
        case MCJ_CID_LINKEDHASHMAP:
        case MCJ_CID_TREEMAP:
        case MCJ_CID_HASHTABLE:
        case MCJ_CID_PROPERTIES:
        case MCJ_CID_IDENTITYHASHMAP:
        case MCJ_CID_CONCURRENT_HASHMAP:
        case MCJ_CID_CONCURRENT_SKIP_LIST_MAP:
        case MCJ_CID_HASHSET:
        case MCJ_CID_LINKEDHASHSET:
        case MCJ_CID_TREESET:
        case MCJ_CID_ENUM_SET:
            return true;
        default:
            return false;
    }
}

template <typename Visitor>
inline void gc_trace_obj(McjObj* cur, Visitor& visitor, MmapVec<McjObj*>& weaks) {
    const McjClassInfo* k = cur->klass;
    if (gc_is_leaf_class(k)) return;
    if (k->array_dims > 0) {
        auto* arr = static_cast<McjObjArray*>(cur);
        McjObj* const* p = arr->elems.data();
        size_t n = arr->elems.size();
        for (size_t i = 0; i < n; ++i) {
            if (i + 8u < n) {
                if (McjObj* pe = p[i + 8u]) {
                    __builtin_prefetch(
                        reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(pe) & ~uintptr_t(kMcjGcSlabSize - 1u)),
                        0, 1);
                }
            }
            if (McjObj* e = p[i]) visitor.visit_nonnull(e);
        }
        return;
    }
    int32_t cid = k->cls_id;
    const McjObjHooks* h = k->hooks;
    const bool is_ref = (h && h->base_kind == MCJ_BASE_REF) ||
                        cid == MCJ_CID_WEAK_REFERENCE ||
                        cid == MCJ_CID_SOFT_REFERENCE ||
                        cid == MCJ_CID_PHANTOM_REFERENCE ||
                        cid == MCJ_CID_REFERENCE;
    if (is_ref) {
        weaks.push(cur);
    }
    if (!h || h->base_kind != 0) {
        cur->mcj_trace(visitor);
    }
    if (h) {
        if (h->ref_offsets) {
            const uint8_t* base = reinterpret_cast<const uint8_t*>(cur);
            uint32_t cnt = h->ref_offset_count;
            const uint32_t* offs = h->ref_offsets;
            for (uint32_t i = 0; i < cnt; ++i) {
                McjObj* ref = nullptr;
                std::memcpy(&ref, base + offs[i], sizeof(ref));
                if (ref) visitor.visit_nonnull(ref);
            }
        }
    } else if (!is_ref && !gc_has_exact_trace(cid) && k->instance_size > sizeof(McjObj)) {
        const uint8_t* base = reinterpret_cast<const uint8_t*>(cur);
        size_t sz = k->instance_size;
        for (size_t off = sizeof(McjObj); off + sizeof(uintptr_t) <= sz; off += sizeof(uintptr_t)) {
            uintptr_t word = 0;
            std::memcpy(&word, base + off, sizeof(word));
            visitor.visit_conservative(word);
        }
    }
}

#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
struct ParMarkVisitor : McjGcVisitor {
    GcGlobal& g;
    const uint64_t* const* radix_l1;
    MmapVec<McjObj*>& stack;
    MmapVec<McjObj*>& unmanaged;
    uintptr_t heap_lo;
    uintptr_t heap_hi;
    ParMarkVisitor(GcGlobal& gg, MmapVec<McjObj*>& st, MmapVec<McjObj*>& unm)
        : g(gg), radix_l1(gg.radix.l1), stack(st), unmanaged(unm),
          heap_lo(gg.radix.min_addr), heap_hi(gg.radix.max_addr) {}

    [[gnu::noinline, gnu::cold]] void visit_nonslab(McjObj* obj) {
        uintptr_t w = reinterpret_cast<uintptr_t>(obj);
        if (g.large_count != 0) {
            if (GcLargeObj* lo = gc_find_large_stw(g, w)) {
                if (!__atomic_load_n(&lo->marked, __ATOMIC_RELAXED) &&
                    !__atomic_exchange_n(&lo->marked, uint8_t(1), __ATOMIC_RELAXED)) {
                    stack.push(obj);
                }
                return;
            }
        }
        if ((obj->gc_bits_load(std::memory_order_relaxed) & MCJ_GC_MARKED) == 0 &&
            (obj->gc_bits_fetch_or(MCJ_GC_MARKED, std::memory_order_relaxed) & MCJ_GC_MARKED) == 0) {
            unmanaged.push(obj);
            stack.push(obj);
        }
    }

    [[gnu::always_inline]] inline void mark_slab_obj(GcSlab* s, McjObj* obj, uint32_t idx) {
        uint64_t bit = 1ULL << (idx & 63u);
        uint32_t wi = idx >> 6;
        if ((__atomic_load_n(&s->mark_bits[wi], __ATOMIC_RELAXED) & bit) != 0) return;
        if ((s->alloc_bits[wi] & bit) == 0) return;
        if ((__atomic_fetch_or(&s->mark_bits[wi], bit, __ATOMIC_RELAXED) & bit) != 0) return;
        __builtin_prefetch(obj, 0, 1);
        stack.push(obj);
    }

    [[gnu::always_inline]] inline void visit_nonnull(McjObj* obj) {
        uintptr_t w = reinterpret_cast<uintptr_t>(obj);
        if ((w & 7u) != 0) [[unlikely]] return;
        if (w >= heap_lo && w < heap_hi) [[likely]] {
            size_t i1 = static_cast<size_t>(w >> 32);
            if (i1 < kRadixL1Size) [[likely]] {
                const uint64_t* leaf = radix_l1[i1];
                if (leaf) [[likely]] {
                    size_t slab_idx = static_cast<size_t>((w >> 16) & 0xFFFFu);
                    if (((__atomic_load_n(&leaf[slab_idx >> 6], __ATOMIC_RELAXED) >> (slab_idx & 63u)) & 1u) != 0) [[likely]] {
                        auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
                        uint8_t st = s->load_state_relaxed();
                        if (s->magic == kSlabMagic && st != SLAB_FREE && st != SLAB_DRAINING) [[likely]] {
                            uintptr_t off = w - reinterpret_cast<uintptr_t>(s);
                            if (off >= kMcjGcSlabDataOff && s->size_class < kMcjGcNumClasses) [[likely]] {
                                uint32_t rel = static_cast<uint32_t>(off - kMcjGcSlabDataOff);
                                uint32_t idx = mcj_gc_div_class(rel, s->size_class);
                                if (idx < s->capacity && idx * s->slot_size == rel) [[likely]] {
                                    mark_slab_obj(s, obj, idx);
                                }
                            }
                        }
                        return;
                    }
                }
            }
        }
        visit_nonslab(obj);
    }

    void visit(McjObj* obj) override {
        if (obj) visit_nonnull(obj);
    }

    inline void visit_conservative(uintptr_t w) {
        if (w >= heap_lo && w < heap_hi && g.radix.test_stw(w)) {
            auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
            uint8_t st = s->load_state_relaxed();
            if (s->magic == kSlabMagic && st != SLAB_FREE && st != SLAB_DRAINING) {
                uintptr_t off = w - reinterpret_cast<uintptr_t>(s);
                if (off >= kMcjGcSlabDataOff && s->size_class < kMcjGcNumClasses) {
                    uint32_t rel = static_cast<uint32_t>(off - kMcjGcSlabDataOff);
                    uint32_t idx = mcj_gc_div_class(rel, s->size_class);
                    if (idx < s->capacity) {
                        uintptr_t obj_addr = reinterpret_cast<uintptr_t>(s) + kMcjGcSlabDataOff +
                                             static_cast<size_t>(idx) * s->slot_size;
                        mark_slab_obj(s, reinterpret_cast<McjObj*>(obj_addr), idx);
                    }
                }
            }
            return;
        }
        if (g.large_count != 0) {
            if (GcLargeObj* lo = gc_find_large_interior_stw(g, w)) {
                if (!__atomic_load_n(&lo->marked, __ATOMIC_RELAXED) &&
                    !__atomic_exchange_n(&lo->marked, uint8_t(1), __ATOMIC_RELAXED)) {
                    stack.push(reinterpret_cast<McjObj*>(reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj)));
                }
            }
        }
    }
};

inline void gc_futex_wake(std::atomic<uint32_t>& addr, int count) noexcept {
    (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&addr), FUTEX_WAKE_PRIVATE,
                    count, nullptr, nullptr, 0);
}

inline void gc_futex_wait(std::atomic<uint32_t>& addr, uint32_t expected) noexcept {
    (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&addr), FUTEX_WAIT_PRIVATE,
                    expected, nullptr, nullptr, 0);
}

inline void gc_take_mark_batch_locked(GcGlobal& g, MmapVec<McjObj*>& dst, uint32_t n_total) {
    size_t avail = g.mark_stack.len;
    size_t take = avail / n_total;
    if (take < 1u) take = 1u;
    if (take > 2048u) take = 2048u;
    if (take > avail) take = avail;
    dst.push_batch(g.mark_stack.data + (avail - take), take);
    g.mark_stack.len = avail - take;
    if (g.mark_stack.empty()) g.mark_work_nonempty.store(0u, std::memory_order_relaxed);
}

void gc_run_mark_worker(GcGlobal& g, GcMarkWorker& w) {
    // w.local_stack is pre-seeded by gc_collect_impl before sem_post.
    w.local_weaks.clear();
    w.local_unmanaged.clear();
    ParMarkVisitor vis(g, w.local_stack, w.local_unmanaged);
    const uint32_t n_total = g.mark_total_threads;
    bool active = true;
    uint32_t idle_spins = 0;
    // Keep the prefetch FIFO shallow (2 entries): larger widths (8-16) interleave
    // too many distant subtrees across workers on tree-like heaps, thrashing
    // per-slab mark_bits cache lines while destroying DFS locality.
    constexpr uint32_t kPfLen = 2u;
    McjObj* pf[kPfLen];
    uint32_t pf_head = 0u;
    uint32_t pf_cnt = 0u;
    while (true) {
        while (!w.local_stack.empty() || pf_cnt > 0u) {
            while (pf_cnt < kPfLen && !w.local_stack.empty()) {
                McjObj* o = w.local_stack.pop_back();
                __builtin_prefetch(o, 0, 1);
                pf[(pf_head + pf_cnt) & (kPfLen - 1u)] = o;
                ++pf_cnt;
            }
            McjObj* cur = pf[pf_head];
            pf_head = (pf_head + 1u) & (kPfLen - 1u);
            --pf_cnt;
            gc_trace_obj(cur, vis, w.local_weaks);
            size_t llen = w.local_stack.len;
            if (llen >= 4096u || (llen >= 256u && g.mark_active.load(std::memory_order_relaxed) < n_total)) {
                size_t spill = llen / 2u;
                if (spill > 16384u) spill = 16384u;
                g.mark_lock.lock();
                g.mark_stack.push_batch(w.local_stack.data + (llen - spill), spill);
                g.mark_work_nonempty.store(1u, std::memory_order_release);
                g.mark_futex.fetch_add(1u, std::memory_order_release);
                uint32_t waiters = g.mark_waiters.load(std::memory_order_acquire);
                g.mark_lock.unlock();
                w.local_stack.len = llen - spill;
                if (waiters > 0u) {
                    uint32_t want = static_cast<uint32_t>((spill + 255u) / 256u);
                    if (want < 1u) want = 1u;
                    if (want > waiters) want = waiters;
                    gc_futex_wake(g.mark_futex, static_cast<int>(want));
                }
            }
        }
        if (active) {
            g.mark_lock.lock();
            if (!g.mark_stack.empty()) {
                gc_take_mark_batch_locked(g, w.local_stack, n_total);
                g.mark_lock.unlock();
                idle_spins = 0;
                continue;
            }
            active = false;
            uint32_t prev = g.mark_active.fetch_sub(1u, std::memory_order_acq_rel);
            uint32_t waiters = 0u;
            if (prev == 1u) {
                g.mark_futex.fetch_add(1u, std::memory_order_release);
                waiters = g.mark_waiters.load(std::memory_order_acquire);
            }
            g.mark_lock.unlock();
            if (prev == 1u) {
                if (waiters > 0u) gc_futex_wake(g.mark_futex, static_cast<int>(kMaxMarkThreads));
                return;
            }
            idle_spins = 0;
        }
        if (g.mark_active.load(std::memory_order_acquire) == 0u) return;
        if (g.mark_work_nonempty.load(std::memory_order_acquire) != 0u &&
            g.mark_lock.flag.load(std::memory_order_relaxed) == 0u &&
            g.mark_lock.flag.exchange(1u, std::memory_order_acquire) == 0u) {
            if (!g.mark_stack.empty()) {
                gc_take_mark_batch_locked(g, w.local_stack, n_total);
                g.mark_active.fetch_add(1u, std::memory_order_acq_rel);
                active = true;
                g.mark_lock.unlock();
                idle_spins = 0;
                continue;
            }
            g.mark_lock.unlock();
        }
        if (idle_spins < 512u) {
            ++idle_spins;
            gc_cpu_relax_early();
        } else {
            g.mark_lock.lock();
            if (!g.mark_stack.empty()) {
                gc_take_mark_batch_locked(g, w.local_stack, n_total);
                g.mark_active.fetch_add(1u, std::memory_order_acq_rel);
                active = true;
                g.mark_lock.unlock();
                idle_spins = 0;
                continue;
            }
            if (g.mark_active.load(std::memory_order_acquire) == 0u) {
                g.mark_lock.unlock();
                return;
            }
            uint32_t seq = g.mark_futex.load(std::memory_order_relaxed);
            g.mark_waiters.fetch_add(1u, std::memory_order_acq_rel);
            g.mark_lock.unlock();
            gc_futex_wait(g.mark_futex, seq);
            g.mark_waiters.fetch_sub(1u, std::memory_order_acq_rel);
            idle_spins = 0;
        }
    }
}

void gc_run_sweep_worker(GcGlobal& g, GcMarkWorker& w) {
    // Reuse w.local_stack to collect dead dtor objects for this worker.
    w.local_stack.clear();
    for (size_t sc = 0; sc < kMcjGcNumClasses; ++sc) w.local_partial[sc].clear();
    w.local_full.clear();
    w.local_draining.clear();
    w.local_free.clear();
    size_t live_bytes = 0;
    const uint32_t total = g.sweep_total_slabs;
    const uint32_t na = g.sweep_num_arenas;
    constexpr uint32_t kSweepChunk = 64u;
    while (true) {
        uint32_t lo = g.sweep_cursor.fetch_add(kSweepChunk, std::memory_order_relaxed);
        if (lo >= total) break;
        uint32_t hi = lo + kSweepChunk;
        if (hi > total) hi = total;
        uint32_t ai = 0u;
        while (ai + 1u < na && g.sweep_arena_prefix[ai + 1u] <= lo) ++ai;
        while (lo < hi) {
            uint32_t base_off = g.sweep_arena_prefix[ai];
            uint32_t seg_end = g.sweep_arena_prefix[ai + 1u];
            if (seg_end > hi) seg_end = hi;
            GcArena& a = g.arenas[g.sweep_arena_ids[ai]];
            uint32_t sidx = lo - base_off;
            uint32_t send = seg_end - base_off;
            uint32_t freed_in_seg = 0u;
            const uint64_t* dbits = (a.decommitted_count != 0u) ? a.decommitted_bits : nullptr;
            for (; sidx < send; ++sidx) {
                if (dbits && ((dbits[sidx >> 6] >> (sidx & 63u)) & 1ULL) != 0ULL) continue;
                if (sidx + 4u < send) {
                    const uint8_t* ns = a.base + static_cast<size_t>(sidx + 4u) * kMcjGcSlabSize;
                    __builtin_prefetch(ns, 0, 1);
                    __builtin_prefetch(ns + kMcjGcAllocBitsOff, 1, 1);
                    __builtin_prefetch(ns + kMcjGcMarkBitsOff, 1, 1);
                }
                auto* s = reinterpret_cast<GcSlab*>(a.base + static_cast<size_t>(sidx) * kMcjGcSlabSize);
                if (s->load_state_relaxed() == SLAB_FREE) continue;
                s->list_prev = nullptr;
                s->list_next = nullptr;
                uint32_t words = (s->bump_idx + 63u) >> 6;
                uint32_t live = 0;
                uint32_t draining = 0;
                uint32_t dead_total = 0;
                uint8_t* data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
                uint32_t ss = s->slot_size;
                for (uint32_t wi = 0; wi < words; ++wi) {
                    uint64_t a_bits = s->alloc_bits[wi];
                    uint64_t m_bits = s->mark_bits[wi];
                    uint64_t keep = a_bits & m_bits;
                    uint64_t dead = a_bits & ~m_bits;
                    if (keep) live += static_cast<uint32_t>(__builtin_popcountll(keep));
                    if (dead) {
                        dead_total += static_cast<uint32_t>(__builtin_popcountll(dead));
                        uint64_t dt = __atomic_load_n(&s->dtor_bits[wi], __ATOMIC_RELAXED);
                        uint64_t need_d = dead & dt;
                        while (need_d) {
                            uint32_t b = static_cast<uint32_t>(__builtin_ctzll(need_d));
                            need_d &= need_d - 1ULL;
                            uint32_t idx = (wi << 6) | b;
                            auto* obj = reinterpret_cast<McjObj*>(data_base + static_cast<size_t>(idx) * ss);
                            s->drain_bits[wi] |= (1ULL << b);
                            w.local_stack.push(obj);
                            ++draining;
                        }
                        s->alloc_bits[wi] = keep;
                    }
                    if (m_bits != 0u) s->mark_bits[wi] = 0;
                }
                s->live_count = static_cast<uint16_t>(live);
                live_bytes += static_cast<size_t>(live) * ss;
                if (draining > 0) {
                    s->draining_count = draining;
                    s->store_state_release(SLAB_DRAINING);
                    w.local_draining.push(s);
                } else if (live == 0) {
                    s->bump_idx = 0;
                    s->free_head = nullptr;
                    s->free_list_dirty = 0;
                    s->scan_word = 0;
                    s->scan_bit = 0;
                    s->store_state_release(SLAB_FREE);
                    w.local_free.push(s);
                    ++freed_in_seg;
                } else if (live < s->capacity) {
                    if (dead_total > 0) {
                        s->free_head = nullptr;
                        s->free_list_dirty = 1;
                    }
                    s->scan_word = 0;
                    s->scan_bit = 0;
                    s->store_state_release(SLAB_PARTIAL);
                    w.local_partial[s->size_class].push(s);
                } else {
                    s->free_head = nullptr;
                    s->free_list_dirty = 0;
                    s->scan_word = 0;
                    s->scan_bit = 0;
                    s->store_state_release(SLAB_FULL);
                    w.local_full.push(s);
                }
            }
            if (freed_in_seg > 0u) {
                __atomic_fetch_add(&a.free_count, freed_in_seg, __ATOMIC_RELAXED);
            }
            lo = seg_end;
            ++ai;
        }
    }
    w.local_live_bytes = live_bytes;
}

void* gc_mark_helper_main(void* arg) {
    // Never register in g.slots; block STW suspend signal on GC helper threads.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, kGcSuspendSig);
    pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    auto* w = static_cast<GcMarkWorker*>(arg);
    GcGlobal& g = gc_global();
    while (true) {
        while (sem_wait(&w->start_sem) != 0) {
            if (errno != EINTR) return nullptr;
        }
        if (g.shutting_down.load(std::memory_order_acquire)) {
            sem_post(&w->done_sem);
            return nullptr;
        }
        if (g.worker_mode == 1u) {
            gc_run_sweep_worker(g, *w);
        } else {
            gc_run_mark_worker(g, *w);
        }
        sem_post(&w->done_sem);
    }
}
#endif

void gc_ensure_mark_pool_locked(GcGlobal& g) {
    if (g.mark_pool_inited) return;
    g.mark_pool_inited = true;
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
    unsigned hc = std::thread::hardware_concurrency();
    if (hc <= 1u) return;
    uint32_t want = static_cast<uint32_t>(std::min<size_t>(kMaxMarkThreads, hc)) - 1u;
    uint32_t started = 0;
    for (uint32_t i = 0; i < want; ++i) {
        GcMarkWorker& w = g.mark_workers[started + 1u];
        sem_init(&w.start_sem, 0, 0);
        sem_init(&w.done_sem, 0, 0);
        pthread_t pt{};
        if (pthread_create(&pt, nullptr, gc_mark_helper_main, &w) == 0) {
            pthread_detach(pt);
            ++started;
        }
    }
    g.mark_helper_count = started;
#else
    (void)g;
#endif
}

#if defined(__linux__) || defined(__ANDROID__)
inline void gc_cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}
#endif

struct GcLockDeferSafe {
    std::mutex& mu;
    explicit GcLockDeferSafe(std::mutex& m) : mu(m) {
        if (!mu.try_lock()) [[unlikely]] {
            uint32_t d = __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED);
            if (d == 1u) {
                std::atomic_signal_fence(std::memory_order_seq_cst);
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 0u, __ATOMIC_RELAXED);
            }
            bool locked = false;
#if defined(__linux__) || defined(__ANDROID__)
            for (int spin = 0; spin < 32; ++spin) {
                if ((gc_global().epoch.load(std::memory_order_relaxed) & 1u) != 0u) break;
                gc_cpu_relax();
                if (mu.try_lock()) {
                    locked = true;
                    break;
                }
            }
#endif
            if (!locked) mu.lock();
            if (d == 1u) {
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 1u, __ATOMIC_RELAXED);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
        }
    }
    ~GcLockDeferSafe() { mu.unlock(); }
};

size_t gc_flush_large_cache(GcGlobal& g) noexcept {
    GcLargeObj* lists[kLargeCacheBins];
    uint64_t mask = 0;
    {
        GcLockDeferSafe hlk(g.heap_mu);
        mask = g.large_cache_mask;
        if (mask == 0) return 0;
        g.large_cache_mask = 0;
        g.large_cache_bytes = 0;
        g.large_cache_bytes_stat.store(0, std::memory_order_relaxed);
        uint64_t m = mask;
        while (m) {
            uint32_t b = static_cast<uint32_t>(__builtin_ctzll(m));
            m &= m - 1ULL;
            lists[b] = g.large_cache_bins[b];
            g.large_cache_bins[b] = nullptr;
        }
    }
    size_t freed = 0;
    while (mask) {
        uint32_t b = static_cast<uint32_t>(__builtin_ctzll(mask));
        mask &= mask - 1ULL;
        GcLargeObj* list = lists[b];
        while (list) {
            GcLargeObj* nxt = list->next;
            freed += list->map_size;
            gc_os_free(list, list->map_size);
            list = nxt;
        }
    }
    return freed;
}

__attribute__((noinline))
void gc_scrub_below_frame() {
    // Cover gc_collect_trampoline's entire frame (jmp_buf + saved registers +
    // alignment padding) on x86_64 and aarch64 so stale dead-frame pointers do
    // not survive above scan_low.
    alignas(16) volatile uint64_t buf[128];
    for (size_t i = 0; i < 128; ++i) buf[i] = 0;
    (void)buf[0];
}

__attribute__((noinline))
void gc_scan_stack_range(MarkVisitor& visitor, uintptr_t low, uintptr_t stack_high) {
#if MCJ_GC_ASAN
    (void)visitor; (void)low; (void)stack_high;
#else
    if (low == 0 || low >= stack_high) return;
    low = (low + sizeof(uintptr_t) - 1u) & ~(sizeof(uintptr_t) - 1u);
    uintptr_t high = stack_high & ~(sizeof(uintptr_t) - 1u);
    if (high - low > 16ULL * 1024ULL * 1024ULL) high = low + 16ULL * 1024ULL * 1024ULL;
    for (uintptr_t p = low; p + sizeof(uintptr_t) <= high; p += sizeof(uintptr_t)) {
        uintptr_t word = 0;
        std::memcpy(&word, reinterpret_cast<const void*>(p), sizeof(word));
        visitor.visit_conservative(word);
    }
#endif
}

// Release excess fully-empty secondary arenas (including arenas whose carved
// slabs are a mix of SLAB_FREE and already-decommitted slabs).
size_t gc_release_excess_arenas_locked(GcGlobal& g,
                                       bool aggressive, size_t keep_free_bytes,
                                       size_t hysteresis_bytes) {
    if (g.arena_count.load(std::memory_order_relaxed) <= 1) return 0u;
    size_t retain = keep_free_bytes;
    size_t hysteresis = aggressive ? 0u : hysteresis_bytes;
    size_t free_bytes = g.free_slabs.count * kMcjGcSlabSize;
    if (!aggressive && free_bytes <= retain + hysteresis) return 0u;

    size_t released_committed = 0u;
    for (uint32_t ri = g.arena_hwm; ri > 0u; --ri) {
        GcArena& a = g.arenas[ri - 1u];
        if (!a.active || a.is_primary) continue;
        if (a.free_count + a.decommitted_count != a.next_virgin) continue;
        size_t a_free = static_cast<size_t>(a.free_count) * kMcjGcSlabSize;
        if (!(aggressive && a.free_count == 0u) && free_bytes < retain + hysteresis + a_free) continue;
        // Remove all carved slabs of this arena from free_slabs & all_slabs.
        uintptr_t alo = reinterpret_cast<uintptr_t>(a.base);
        uintptr_t ahi = alo + a.bytes;
        GcSlab** pp = &g.all_slabs;
        while (*pp) {
            uintptr_t sw = reinterpret_cast<uintptr_t>(*pp);
            if (sw >= alo && sw < ahi) {
                GcSlab* s = *pp;
                *pp = s->all_next;
                g.free_slabs.remove(s);
                g.radix.clear(sw);
            } else {
                pp = &(*pp)->all_next;
            }
        }
#ifdef _WIN32
        if (a.raw_base) ::VirtualFree(a.raw_base, 0, MEM_RELEASE);
        a.raw_base = nullptr;
        a.raw_bytes = 0;
#else
        ::munmap(a.base, a.bytes);
#endif
        if (a.decommitted_bits) {
            std::free(a.decommitted_bits);
            a.decommitted_bits = nullptr;
        }
        if (a.free_count > 0u) {
            g.committed_slabs.fetch_sub(a.free_count, std::memory_order_relaxed);
            released_committed += a_free;
        }
        a.base = nullptr;
        a.bytes = 0;
        a.num_slabs = 0;
        a.next_virgin = 0;
        a.free_count = 0;
        a.decommitted_count = 0;
        a.decommit_hint_word = 0;
        a.active = false;
        free_bytes -= a_free;
        g.arena_count.fetch_sub(1, std::memory_order_relaxed);
        g.munmap_arenas.fetch_add(1, std::memory_order_relaxed);
    }
    return released_committed;
}

// Decommit SLAB_FREE slabs above keep_free_bytes via coalesced MADV_DONTNEED so
// partially-pinned arenas (a single live object holding a 100 MiB arena mapped)
// still return empty 64 KiB slabs to the OS. Scans highest-index arenas first so
// any retained warm free slabs stay packed in the lowest-index/primary arenas.
// Caller holds stw_mu and heap_mu (outside STW).
size_t gc_trim_free_slabs_locked(GcGlobal& g, size_t keep_free_bytes) {
#if (defined(__linux__) || defined(__ANDROID__) || defined(_WIN32)) && !MCJ_GC_ASAN
    const size_t kPage = gc_os_page_size();
    if (kMcjGcSlabSize < kPage || (kMcjGcSlabSize % kPage) != 0u) return 0u;
    size_t keep_slabs = keep_free_bytes / kMcjGcSlabSize;
    if (g.free_slabs.count <= keep_slabs) return 0u;
    size_t to_free = g.free_slabs.count - keep_slabs;

    struct DecommitRun {
        uint8_t* addr;
        size_t len;
    };
    std::vector<DecommitRun> runs;
    size_t trimmed_slabs = 0u;

    for (uint32_t ri = g.arena_hwm; ri > 0u && to_free > 0u; --ri) {
        GcArena& a = g.arenas[ri - 1u];
        if (!a.active || a.free_count == 0u || a.next_virgin == 0u) continue;
        if (!a.decommitted_bits) {
            uint32_t nwords = (a.num_slabs + 63u) >> 6;
            a.decommitted_bits = static_cast<uint64_t*>(std::calloc(nwords, sizeof(uint64_t)));
            if (!a.decommitted_bits) continue;
        }
        uint32_t sidx = 0u;
        uint32_t limit = a.next_virgin;
        while (sidx < limit && to_free > 0u && a.free_count > 0u) {
            if (((a.decommitted_bits[sidx >> 6] >> (sidx & 63u)) & 1ULL) != 0ULL) {
                ++sidx;
                continue;
            }
            auto* s = reinterpret_cast<GcSlab*>(a.base + static_cast<size_t>(sidx) * kMcjGcSlabSize);
            if (s->load_state_relaxed() != SLAB_FREE) {
                ++sidx;
                continue;
            }
            if (runs.size() == runs.capacity()) {
                try {
                    runs.reserve(runs.empty() ? 64u : runs.capacity() * 2u);
                } catch (...) {
                    to_free = 0u;
                    break;
                }
            }
            uint32_t run_lo = sidx;
            while (sidx < limit && to_free > 0u && a.free_count > 0u) {
                if (((a.decommitted_bits[sidx >> 6] >> (sidx & 63u)) & 1ULL) != 0ULL) break;
                auto* cur = reinterpret_cast<GcSlab*>(a.base + static_cast<size_t>(sidx) * kMcjGcSlabSize);
                if (cur->load_state_relaxed() != SLAB_FREE) break;
                g.free_slabs.remove(cur);
                g.radix.clear(reinterpret_cast<uintptr_t>(cur));
                a.decommitted_bits[sidx >> 6] |= (1ULL << (sidx & 63u));
                --a.free_count;
                ++a.decommitted_count;
                --to_free;
                ++trimmed_slabs;
                ++sidx;
            }
            runs.push_back(DecommitRun{
                a.base + static_cast<size_t>(run_lo) * kMcjGcSlabSize,
                static_cast<size_t>(sidx - run_lo) * kMcjGcSlabSize,
            });
        }
        // Reclaim trailing decommitted slabs back into the arena's virgin tail.
        while (a.next_virgin > 0u) {
            uint32_t last = a.next_virgin - 1u;
            if (((a.decommitted_bits[last >> 6] >> (last & 63u)) & 1ULL) == 0ULL) break;
            a.decommitted_bits[last >> 6] &= ~(1ULL << (last & 63u));
            --a.decommitted_count;
            --a.next_virgin;
        }
        a.decommit_hint_word = 0u;
    }

    if (trimmed_slabs == 0u) return 0u;

    // Splice all cleared slabs out of g.all_slabs BEFORE madvise wipes s->all_next.
    GcSlab** pp = &g.all_slabs;
    while (*pp) {
        if (!g.radix.test_stw(reinterpret_cast<uintptr_t>(*pp))) {
            *pp = (*pp)->all_next;
        } else {
            pp = &(*pp)->all_next;
        }
    }

    for (const auto& r : runs) {
#ifdef _WIN32
        if (!::VirtualFree(r.addr, r.len, MEM_DECOMMIT)) {
            std::memset(r.addr, 0, r.len);
        }
#else
        if (::madvise(r.addr, r.len, MADV_DONTNEED) != 0) {
            std::memset(r.addr, 0, r.len);
        }
#endif
    }

    g.committed_slabs.fetch_sub(trimmed_slabs, std::memory_order_relaxed);
    g.decommit_slabs.fetch_add(trimmed_slabs, std::memory_order_relaxed);
    return trimmed_slabs * kMcjGcSlabSize;
#else
    (void)g;
    (void)keep_free_bytes;
    return 0u;
#endif
}

// Keep out of gc_collect_trampoline's frame so gc_collect_impl locals stay
// strictly below scan_low; inlining pulls uninitialized frame slots above
// scan_low and pins stale dead-call pointers across collections.
__attribute__((noinline))
void gc_collect_impl(uintptr_t scan_low, bool forced, size_t expected_cycle,
                     bool soft_limit = false, bool trim = false) {
    GcGlobal& g = gc_global();
    if (!g.enabled || g.shutting_down.load(std::memory_order_acquire)) return;
    if (std::uncaught_exceptions() > 0) return;
    if (__atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) != 0u) return;

    mcj_gc_register_current_thread();
    GcThreadSlot* self_slot = g_mcj_gc_slot;
    if (!self_slot || self_slot->stack_high == 0) return;

    if (expected_cycle != SIZE_MAX && g.cycle_count.load(std::memory_order_acquire) != expected_cycle) {
        return;
    }

    std::unique_lock<std::mutex> stw_lk(g.stw_mu);
    if (!g.enabled || g.shutting_down.load(std::memory_order_acquire)) return;
    if (expected_cycle != SIZE_MAX && g.cycle_count.load(std::memory_order_acquire) != expected_cycle) {
        return;
    }
    if (!forced) {
        size_t thresh = soft_limit ? g.gc_soft_threshold.load(std::memory_order_acquire)
                                   : g.gc_threshold.load(std::memory_order_acquire);
        if (g.bytes_since_gc.load(std::memory_order_acquire) < thresh) {
            return;
        }
    }

    // Lazily spawn parallel mark helpers BEFORE stopping the world (pthread_create uses malloc).
    if (!g.mark_pool_inited &&
        (g.live_bytes.load(std::memory_order_relaxed) >= 4ULL * 1024ULL * 1024ULL ||
         g.total_allocated.load(std::memory_order_relaxed) >= 32ULL * 1024ULL * 1024ULL)) {
        gc_ensure_mark_pool_locked(g);
    }

    auto t0 = std::chrono::steady_clock::now();
    GcThreadSlot** targets = g.stw_targets;
    size_t n_targets = 0;
    bool stopped_all = false;
    uint64_t ep = 0;

    // Acquire all root-registry mutexes BEFORE stopping the world (fixed lock order).
    // If any thread is stuck in defer_depth > 0 (e.g. waiting on malloc held by a stopped
    // thread), abort the STW attempt quickly, resume & unlock, yield, and retry.
    const int max_attempts = forced ? 200 : 32;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        // Ensure no thread from a prior cycle is still exiting gc_suspend_handler.
        {
            uint32_t hi = g.max_slot.load(std::memory_order_acquire);
            for (uint32_t i = 0; i < hi; ++i) {
                GcThreadSlot* sl = &g.slots[i];
                if (sl != self_slot) {
                    while (sl->state.load(std::memory_order_acquire) == 2) {
                        std::this_thread::yield();
                    }
                }
            }
        }
        mcj_rt_internal::shutdown_hooks_mu().lock();
        mcj_rt_internal::thread_registry_lock();
        mcj_rt_internal::intern_pool_lock();
        g.heap_mu.lock();

        n_targets = 0;
        uint32_t hi = g.max_slot.load(std::memory_order_acquire);
        // g.stw_mu is held (blocking register/unregister), so every slot with state != 0
        // is a live mutator thread — including one still transitioning out of a prior
        // aborted attempt's gc_suspend_handler (state == 2 with stale stop_epoch).
        // Checking == 1 would skip that thread and let it run concurrently during STW!
        for (uint32_t i = 0; i < hi; ++i) {
            GcThreadSlot* sl = &g.slots[i];
            if (sl != self_slot && sl->state.load(std::memory_order_acquire) != 0) {
#if defined(__linux__) || defined(__ANDROID__)
                while (sem_trywait(&sl->resume_sem) == 0) {}
#endif
                sl->deferred_epoch.store(0, std::memory_order_relaxed);
                targets[n_targets++] = sl;
            }
        }
#if defined(__linux__) || defined(__ANDROID__)
        while (sem_trywait(&g.ack_sem) == 0) {}
#endif
        ep = g.epoch.fetch_add(1, std::memory_order_acq_rel) + 1u; // odd = stop

        if (n_targets == 0) {
            stopped_all = true;
            break;
        }
#if defined(__linux__) || defined(__ANDROID__)
        for (size_t i = 0; i < n_targets; ++i) {
            pthread_kill(targets[i]->pt, kGcSuspendSig);
        }
        auto att_start = std::chrono::steady_clock::now();
        auto last_resig = att_start;
        auto last_safety_resig = att_start;
        const int64_t budget_us = std::min<int64_t>(3000, 1000 + static_cast<int64_t>(attempt) * 200);
        for (int spin = 0; ; ++spin) {
            size_t stopped = 0;
            bool any_deferred = false;
            for (size_t i = 0; i < n_targets; ++i) {
                GcThreadSlot* t = targets[i];
                if (t->state.load(std::memory_order_acquire) == 2 &&
                    t->stop_epoch.load(std::memory_order_relaxed) == ep) {
                    ++stopped;
                } else if (t->deferred_epoch.load(std::memory_order_acquire) == ep) {
                    any_deferred = true;
                }
            }
            if (stopped == n_targets) {
                stopped_all = true;
                break;
            }
            if (spin < 64) {
                gc_cpu_relax();
            } else {
                std::this_thread::yield();
            }
            if ((spin & 15) == 15) {
                auto now = std::chrono::steady_clock::now();
                int64_t elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(now - att_start).count();
                if (elapsed_us >= budget_us) break;
                int64_t since_resig = std::chrono::duration_cast<std::chrono::microseconds>(now - last_resig).count();
                int64_t since_safety = std::chrono::duration_cast<std::chrono::microseconds>(now - last_safety_resig).count();
                if ((any_deferred && since_resig >= 15) || since_safety >= 250) {
                    bool safety = (since_safety >= 250);
                    for (size_t i = 0; i < n_targets; ++i) {
                        GcThreadSlot* t = targets[i];
                        if (t->state.load(std::memory_order_acquire) == 2 &&
                            t->stop_epoch.load(std::memory_order_relaxed) == ep) {
                            continue;
                        }
                        if (safety || t->deferred_epoch.exchange(0, std::memory_order_acq_rel) == ep) {
                            t->deferred_epoch.store(0, std::memory_order_relaxed);
                            pthread_kill(t->pt, kGcSuspendSig);
                        }
                    }
                    last_resig = now;
                    if (safety) last_safety_resig = now;
                }
            }
        }
#elif defined(_WIN32)
        size_t suspended = 0;
        bool ok = true;
        for (size_t i = 0; i < n_targets; ++i) {
            GcThreadSlot* t = targets[i];
            HANDLE h = t->win_thread;
            if (!h || !t->tls_ptr) {
                ok = false;
                break;
            }
            if (::SuspendThread(h) == static_cast<DWORD>(-1)) {
                ok = false;
                break;
            }
            alignas(16) CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_INTEGER | CONTEXT_CONTROL;
            if (!::GetThreadContext(h, &ctx)) {
                ::ResumeThread(h);
                ok = false;
                break;
            }
            // GetThreadContext synchronizes with the halted target thread so prior
            // stores to defer_depth are visible before inspecting it.
            if (__atomic_load_n(&t->tls_ptr->defer_depth, __ATOMIC_ACQUIRE) != 0u) {
                ::ResumeThread(h);
                ok = false;
                break;
            }
#if defined(__x86_64__) || defined(_M_X64)
            t->saved_sp = static_cast<uintptr_t>(ctx.Rsp);
            t->saved_regs[0] = static_cast<uintptr_t>(ctx.Rax);
            t->saved_regs[1] = static_cast<uintptr_t>(ctx.Rcx);
            t->saved_regs[2] = static_cast<uintptr_t>(ctx.Rdx);
            t->saved_regs[3] = static_cast<uintptr_t>(ctx.Rbx);
            t->saved_regs[4] = static_cast<uintptr_t>(ctx.Rsp);
            t->saved_regs[5] = static_cast<uintptr_t>(ctx.Rbp);
            t->saved_regs[6] = static_cast<uintptr_t>(ctx.Rsi);
            t->saved_regs[7] = static_cast<uintptr_t>(ctx.Rdi);
            t->saved_regs[8] = static_cast<uintptr_t>(ctx.R8);
            t->saved_regs[9] = static_cast<uintptr_t>(ctx.R9);
            t->saved_regs[10] = static_cast<uintptr_t>(ctx.R10);
            t->saved_regs[11] = static_cast<uintptr_t>(ctx.R11);
            t->saved_regs[12] = static_cast<uintptr_t>(ctx.R12);
            t->saved_regs[13] = static_cast<uintptr_t>(ctx.R13);
            t->saved_regs[14] = static_cast<uintptr_t>(ctx.R14);
            t->saved_regs[15] = static_cast<uintptr_t>(ctx.R15);
#else
            t->saved_sp = 0;
#endif
            t->stop_epoch.store(ep, std::memory_order_relaxed);
            t->state.store(2, std::memory_order_release);
            ++suspended;
        }
        if (ok && suspended == n_targets) {
            stopped_all = true;
        }
#endif
        if (stopped_all) break;

        // Abort attempt: resume everyone, release locks, retry after brief pause.
        g.abort_count.fetch_add(1, std::memory_order_relaxed);
        g.epoch.fetch_add(1, std::memory_order_release); // even = run
#if defined(__linux__) || defined(__ANDROID__)
        for (size_t i = 0; i < n_targets; ++i) {
            sem_post(&targets[i]->resume_sem);
        }
#elif defined(_WIN32)
        for (size_t i = 0; i < n_targets; ++i) {
            if (targets[i]->state.load(std::memory_order_acquire) == 2 &&
                targets[i]->stop_epoch.load(std::memory_order_relaxed) == ep) {
                targets[i]->state.store(1, std::memory_order_release);
                if (targets[i]->win_thread) ::ResumeThread(targets[i]->win_thread);
            }
        }
#endif
        g.heap_mu.unlock();
        mcj_rt_internal::intern_pool_unlock();
        mcj_rt_internal::thread_registry_unlock();
        mcj_rt_internal::shutdown_hooks_mu().unlock();
        // Wait for any stopped thread to exit handler before retrying.
        for (size_t i = 0; i < n_targets; ++i) {
            while (targets[i]->state.load(std::memory_order_acquire) == 2) {
                std::this_thread::yield();
            }
        }
        if (attempt < 2) {
#ifdef _WIN32
            ::Sleep(0);
#else
            std::this_thread::yield();
#endif
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    if (!stopped_all) {
        if (forced) gc_flush_large_cache(g);
        return;
    }

    // === ALL MUTATOR THREADS ARE STOPPED; ZERO MALLOC/FREE ALLOWED HERE ===
    auto t_stopped = std::chrono::steady_clock::now();
    size_t alloc_before_gc = g.bytes_since_gc.exchange(0, std::memory_order_relaxed);
    g.mark_stack.clear();
    g.marked_unmanaged.clear();
    g.marked_weaks.clear();
    g.pending_enqueues.clear();
    g.pending_dtors.clear();
    g.pending_large_dtors.clear();
    g.large_ranges.clear();
    for (GcLargeObj* lo = g.large_head; lo; lo = lo->next) {
        if (lo->magic == kLargeMagic && lo->published && !lo->draining) {
            uintptr_t oa = reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj);
            g.large_ranges.push(GcLargeRange{oa, oa + lo->obj_size, lo});
        }
    }
    if (g.large_ranges.len > 1u) {
        // std::sort (introsort) uses O(log N) stack and zero heap allocation.
        std::sort(g.large_ranges.data, g.large_ranges.data + g.large_ranges.len,
                  [](const GcLargeRange& a, const GcLargeRange& b) noexcept { return a.lo < b.lo; });
    }
    g.large_ranges_valid = true;

    // Flush all per-thread cur_slab bump cursors back into slab headers.
    gc_flush_slot_locked(g, self_slot, false);
    for (size_t i = 0; i < n_targets; ++i) {
        gc_flush_slot_locked(g, targets[i], false);
    }

    MarkVisitor visitor(g);

    // 1. Pinned roots (both managed and new-allocated singletons)
    for (size_t i = 0; i < g.pinned_roots.len; ++i) {
        visitor.visit(g.pinned_roots.data[i]);
    }
    // 2. Registered static roots
    for (size_t i = 0; i < g.static_roots.len; ++i) {
        McjObj** rp = g.static_roots.data[i];
        if (rp && *rp) visitor.visit(*rp);
    }
    // 3. System globals & runtime subsystems (already locked)
    if (McjObj* p = mcj_rt_internal::g_sys_in_ptr.load(std::memory_order_relaxed)) visitor.visit(p);
    if (McjObj* p = mcj_rt_internal::g_sys_out_ptr.load(std::memory_order_relaxed)) visitor.visit(p);
    if (McjObj* p = mcj_rt_internal::g_sys_err_ptr.load(std::memory_order_relaxed)) visitor.visit(p);
    for (McjObj* h : mcj_rt_internal::shutdown_hooks()) visitor.visit(h);
    mcj_rt_internal::visit_thread_roots_locked(visitor);
    for (auto cb : mcj_rt_internal::gc_root_callbacks()) {
        if (cb) cb(visitor);
    }
    // 4. Conservative stack scan of collector thread + all stopped mutator threads
    gc_scan_stack_range(visitor, scan_low, self_slot->stack_high);
    for (size_t i = 0; i < n_targets; ++i) {
#ifdef _WIN32
        for (size_t r = 0; r < 16u; ++r) {
            visitor.visit_conservative(targets[i]->saved_regs[r]);
        }
        if (targets[i]->stack_low != 0 && targets[i]->saved_sp >= targets[i]->stack_low &&
            targets[i]->saved_sp < targets[i]->stack_high) {
            gc_scan_stack_range(visitor, targets[i]->saved_sp, targets[i]->stack_high);
        }
#else
        gc_scan_stack_range(visitor, targets[i]->saved_sp, targets[i]->stack_high);
#endif
    }

    // 5. Mark closure (parallel across collector + helper pool for non-trivial heaps)
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
    const bool use_parallel = (g.mark_helper_count > 0 &&
                               (g.mark_stack.len >= 512u || g.live_bytes.load(std::memory_order_relaxed) >= 4ULL * 1024ULL * 1024ULL));
    if (use_parallel) {
        uint32_t nh = g.mark_helper_count;
        size_t live_est = g.live_bytes.load(std::memory_order_relaxed);
        if (live_est < 16ULL * 1024ULL * 1024ULL && g.mark_stack.len < 2048u && nh > 3u) nh = 3u;
        else if (live_est < 64ULL * 1024ULL * 1024ULL && g.mark_stack.len < 8192u && nh > 7u) nh = 7u;
        uint32_t nt = nh + 1u;
        for (uint32_t i = 0u; i < nt; ++i) g.mark_workers[i].local_stack.clear();
        size_t root_n = g.mark_stack.len;
        if (root_n > 0u) {
            size_t per = (root_n + nt - 1u) / nt;
            for (uint32_t i = 0u; i < nt; ++i) {
                size_t lo = static_cast<size_t>(i) * per;
                if (lo >= root_n) break;
                size_t hi = (lo + per < root_n) ? (lo + per) : root_n;
                g.mark_workers[i].local_stack.push_batch(g.mark_stack.data + lo, hi - lo);
            }
            g.mark_stack.clear();
        }
        g.worker_mode = 0u;
        g.mark_total_threads = nt;
        g.mark_futex.store(0u, std::memory_order_relaxed);
        g.mark_waiters.store(0u, std::memory_order_relaxed);
        g.mark_active.store(nt, std::memory_order_release);
        g.mark_work_nonempty.store(0u, std::memory_order_release);
        for (uint32_t i = 1u; i <= nh; ++i) {
            sem_post(&g.mark_workers[i].start_sem);
        }
        gc_run_mark_worker(g, g.mark_workers[0]);
        for (uint32_t i = 1u; i <= nh; ++i) {
            while (sem_wait(&g.mark_workers[i].done_sem) != 0 && errno == EINTR) {}
        }
        for (uint32_t i = 0u; i <= nh; ++i) {
            auto& w = g.mark_workers[i];
            if (!w.local_weaks.empty()) g.marked_weaks.push_batch(w.local_weaks.data, w.local_weaks.len);
            if (!w.local_unmanaged.empty()) g.marked_unmanaged.push_batch(w.local_unmanaged.data, w.local_unmanaged.len);
        }
    } else
#endif
    {
        while (!g.mark_stack.empty()) {
            McjObj* cur = g.mark_stack.pop_back();
            gc_trace_obj(cur, visitor, g.marked_weaks);
        }
    }

    auto t_marked = std::chrono::steady_clock::now();

    // 6. Process Soft/Weak/Phantom references (direct and subclassed McjRefObj).
    // SoftReferences survive normal low-pressure GC cycles (transitively re-marking
    // their referents to a fixed point before clearing Weak/Phantom references) and
    // are cleared on forced cycles (System.gc / arena exhaustion / OOM retry) or when
    // live marked bytes reach >= 75% of gc_threshold or active arena capacity.
    if (!g.marked_weaks.empty()) {
        bool has_unmarked_soft = false;
        if (!forced) {
            for (size_t i = 0; i < g.marked_weaks.len; ++i) {
                auto* r = static_cast<McjRefObj*>(g.marked_weaks.data[i]);
                if (r->kind != McjRefObj::KIND_SOFT) continue;
                McjObj* target = r->referent.load(std::memory_order_relaxed);
                if (target && (target->gc_bits_load() & MCJ_GC_MANAGED) && !mcj_rt_internal::gc_is_live(target)) {
                    has_unmarked_soft = true;
                    break;
                }
            }
        }
        bool clear_soft = forced;
        if (!clear_soft && has_unmarked_soft) {
            size_t total_arena_bytes = 0;
            for (uint32_t i = 0; i < g.arena_hwm; ++i) {
                if (g.arenas[i].active) total_arena_bytes += g.arenas[i].bytes;
            }
            size_t marked_bytes = 0;
            for (GcSlab* s = g.all_slabs; s; s = s->all_next) {
                if (s->load_state_relaxed() == SLAB_FREE) continue;
                uint32_t words = (s->bump_idx + 63u) >> 6;
                uint32_t live = 0;
                for (uint32_t wi = 0; wi < words; ++wi) {
                    live += static_cast<uint32_t>(__builtin_popcountll(s->alloc_bits[wi] & s->mark_bits[wi]));
                }
                marked_bytes += static_cast<size_t>(live) * s->slot_size;
            }
            for (GcLargeObj* lo = g.large_head; lo; lo = lo->next) {
                if (lo->marked) marked_bytes += lo->obj_size;
            }
            size_t thresh = g.gc_threshold.load(std::memory_order_relaxed);
            size_t hi_thresh = (thresh / 4u) * 3u;
            size_t hi_arena = (total_arena_bytes / 4u) * 3u;
            clear_soft = (g.arena_count.load(std::memory_order_relaxed) >= kMaxArenas) ||
                         (hi_thresh > 0 && marked_bytes >= hi_thresh) ||
                         (hi_arena > 0 && marked_bytes >= hi_arena);
        }
        if (!clear_soft && has_unmarked_soft) {
            size_t scan_idx = 0;
            while (scan_idx < g.marked_weaks.len) {
                while (scan_idx < g.marked_weaks.len) {
                    auto* r = static_cast<McjRefObj*>(g.marked_weaks.data[scan_idx++]);
                    if (r->kind != McjRefObj::KIND_SOFT) continue;
                    McjObj* target = r->referent.load(std::memory_order_relaxed);
                    if (target && (target->gc_bits_load() & MCJ_GC_MANAGED) && !mcj_rt_internal::gc_is_live(target)) {
                        visitor.visit_nonnull(target);
                    }
                }
                while (!g.mark_stack.empty()) {
                    McjObj* cur = g.mark_stack.pop_back();
                    gc_trace_obj(cur, visitor, g.marked_weaks);
                }
            }
        }
        for (size_t i = 0; i < g.marked_weaks.len; ++i) {
            auto* r = static_cast<McjRefObj*>(g.marked_weaks.data[i]);
            McjObj* target = r->referent.load(std::memory_order_relaxed);
            if (target && (target->gc_bits_load() & MCJ_GC_MANAGED) && !mcj_rt_internal::gc_is_live(target)) {
                r->referent.store(nullptr, std::memory_order_relaxed);
                // Defer ReferenceQueue insertion until after STW resume (never lock queue mutex in STW).
                if (r->queue && r->state.load(std::memory_order_relaxed) == McjRefObj::STATE_ACTIVE) {
                    r->state.store(McjRefObj::STATE_PENDING, std::memory_order_relaxed);
                    g.pending_enqueues.push(r);
                }
            }
        }
    }

    // 7. Mark dead entries in intern pool (no free() during STW!)
    mcj_rt_internal::gc_sweep_intern_pool_mark_dead_locked();

    // 8. Clear temporary MCJ_GC_MARKED on unmanaged objects
    for (size_t i = 0; i < g.marked_unmanaged.len; ++i) {
        g.marked_unmanaged.data[i]->gc_bits_clear_stw(MCJ_GC_MARKED);
    }

    // 9. Sweep slabs: rebuild partial/full/draining lists in one pass
    for (size_t sc = 0; sc < kMcjGcNumClasses; ++sc) {
        g.partial_slabs[sc].head = nullptr;
        g.partial_slabs[sc].count = 0;
    }
    g.full_slabs.head = nullptr;
    g.full_slabs.count = 0;

    size_t live_bytes = 0;
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
    uint32_t na = 0u;
    uint32_t total_slabs = 0u;
    g.sweep_arena_prefix[0] = 0u;
    for (uint32_t i = 0u; i < g.arena_hwm; ++i) {
        if (g.arenas[i].active && g.arenas[i].next_virgin > 0u) {
            g.sweep_arena_ids[na] = i;
            total_slabs += g.arenas[i].next_virgin;
            g.sweep_arena_prefix[na + 1u] = total_slabs;
            ++na;
        }
    }
    if (g.mark_helper_count > 0u && total_slabs >= 512u) {
        uint32_t s_nh = g.mark_helper_count;
        if (total_slabs < 2048u && s_nh > 3u) s_nh = 3u;
        else if (total_slabs < 8192u && s_nh > 7u) s_nh = 7u;
        g.sweep_num_arenas = na;
        g.sweep_total_slabs = total_slabs;
        g.sweep_cursor.store(0u, std::memory_order_relaxed);
        g.worker_mode = 1u;
        for (uint32_t i = 1u; i <= s_nh; ++i) {
            sem_post(&g.mark_workers[i].start_sem);
        }
        gc_run_sweep_worker(g, g.mark_workers[0]);
        for (uint32_t i = 1u; i <= s_nh; ++i) {
            while (sem_wait(&g.mark_workers[i].done_sem) != 0 && errno == EINTR) {}
        }
        for (uint32_t i = 0u; i <= s_nh; ++i) {
            auto& w = g.mark_workers[i];
            live_bytes += w.local_live_bytes;
            for (size_t sc = 0; sc < kMcjGcNumClasses; ++sc) {
                w.local_partial[sc].splice_into(g.partial_slabs[sc]);
            }
            w.local_full.splice_into(g.full_slabs);
            w.local_draining.splice_into(g.draining_slabs);
            w.local_free.splice_into(g.free_slabs);
            if (!w.local_stack.empty()) {
                g.pending_dtors.push_batch(w.local_stack.data, w.local_stack.len);
                w.local_stack.clear();
            }
        }
    } else
#endif
    for (GcSlab* s = g.all_slabs; s; s = s->all_next) {
        if (s->load_state_relaxed() == SLAB_FREE) continue;
        s->list_prev = nullptr;
        s->list_next = nullptr;
        uint32_t words = (s->bump_idx + 63u) >> 6;
        uint32_t live = 0;
        uint32_t draining = 0;
        uint32_t dead_total = 0;
        uint8_t* data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
        uint32_t ss = s->slot_size;
        for (uint32_t wi = 0; wi < words; ++wi) {
            uint64_t a = s->alloc_bits[wi];
            uint64_t m = s->mark_bits[wi];
            uint64_t keep = a & m;
            uint64_t dead = a & ~m;
            if (keep) live += static_cast<uint32_t>(__builtin_popcountll(keep));
            if (dead) {
                dead_total += static_cast<uint32_t>(__builtin_popcountll(dead));
                uint64_t dt = __atomic_load_n(&s->dtor_bits[wi], __ATOMIC_RELAXED);
                uint64_t need_d = dead & dt;
                while (need_d) {
                    uint32_t b = static_cast<uint32_t>(__builtin_ctzll(need_d));
                    need_d &= need_d - 1ULL;
                    uint32_t idx = (wi << 6) | b;
                    auto* obj = reinterpret_cast<McjObj*>(data_base + static_cast<size_t>(idx) * ss);
                    s->drain_bits[wi] |= (1ULL << b);
                    g.pending_dtors.push(obj);
                    ++draining;
                }
                s->alloc_bits[wi] = keep;
            }
            if (m != 0u) s->mark_bits[wi] = 0;
        }
        s->live_count = static_cast<uint16_t>(live);
        live_bytes += static_cast<size_t>(live) * ss;
        if (draining > 0) {
            s->draining_count = draining;
            s->store_state_release(SLAB_DRAINING);
            g.draining_slabs.push_front(s);
        } else if (live == 0) {
            s->bump_idx = 0;
            s->free_head = nullptr;
            s->free_list_dirty = 0;
            s->scan_word = 0;
            s->scan_bit = 0;
            s->store_state_release(SLAB_FREE);
            g.free_slabs.push_front(s);
            if (s->arena) ++s->arena->free_count;
        } else if (live < s->capacity) {
            if (dead_total > 0) {
                s->free_head = nullptr;
                s->free_list_dirty = 1;
            }
            s->scan_word = 0;
            s->scan_bit = 0;
            s->store_state_release(SLAB_PARTIAL);
            g.partial_slabs[s->size_class].push_front(s);
        } else {
            s->free_head = nullptr;
            s->free_list_dirty = 0;
            s->scan_word = 0;
            s->scan_bit = 0;
            s->store_state_release(SLAB_FULL);
            g.full_slabs.push_front(s);
        }
    }

    // 10. Sweep large objects
    GcLargeObj* lo = g.large_head;
    uintptr_t new_min = UINTPTR_MAX;
    uintptr_t new_max = 0;
    while (lo) {
        GcLargeObj* nxt = lo->next;
        if (!lo->published) {
            uintptr_t oa = reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj);
            if (oa < new_min) new_min = oa;
            if (oa + lo->obj_size > new_max) new_max = oa + lo->obj_size;
            lo = nxt;
            continue;
        }
        if (lo->marked) {
            lo->marked = 0;
            live_bytes += lo->obj_size;
            uintptr_t oa = reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj);
            if (oa < new_min) new_min = oa;
            if (oa + lo->obj_size > new_max) new_max = oa + lo->obj_size;
        } else {
            if (lo->prev) lo->prev->next = lo->next;
            else g.large_head = lo->next;
            if (lo->next) lo->next->prev = lo->prev;
            lo->prev = nullptr;
            lo->next = nullptr;
            lo->draining = 1;
            if (g.large_count > 0) --g.large_count;
            g.large_bytes = (g.large_bytes > lo->obj_size) ? (g.large_bytes - lo->obj_size) : 0;
            g.large_bytes_stat.store(g.large_bytes, std::memory_order_relaxed);
            g.pending_large_dtors.push(lo);
        }
        lo = nxt;
    }
    g.large_min = new_min;
    g.large_max = new_max;
    g.large_ranges_valid = false;
    g.large_ranges.clear();
    g.live_bytes.store(live_bytes, std::memory_order_release);

    auto compute_next_thresh = [&](size_t lb) noexcept -> size_t {
        uint32_t mult_q4 = g.adaptive_arena ? g.adaptive_mult_q4 : 6u;
        size_t nt = (lb / 4u) * mult_q4 + ((lb & 3u) * mult_q4) / 4u;
        if (g.adaptive_arena && !g.threshold_pinned_by_env) {
            size_t max_t = (g.max_arena_size <= SIZE_MAX / 2u) ? (g.max_arena_size * 2u) : SIZE_MAX;
            if (max_t < g.base_threshold) max_t = g.base_threshold;
            if (nt > max_t) nt = max_t;
        }
        if (nt < g.base_threshold) nt = g.base_threshold;
        if (g.max_heap_bytes > 0u && !g.threshold_pinned_by_env) {
            size_t floor_t = std::max<size_t>(4ULL * 1024ULL * 1024ULL, g.max_heap_bytes / 16u);
            if (floor_t > g.max_heap_bytes) floor_t = g.max_heap_bytes;
            if (lb < g.max_heap_bytes) {
                size_t cap_t = std::max(floor_t, g.max_heap_bytes - lb);
                if (nt > cap_t) nt = cap_t;
            } else {
                size_t cap_t = std::max<size_t>(lb / 2u, g.max_heap_bytes / 4u);
                if (cap_t < floor_t) cap_t = floor_t;
                if (nt > cap_t) nt = cap_t;
            }
        }
        return nt;
    };

    size_t next_thresh = compute_next_thresh(live_bytes);
    g.gc_soft_threshold.store(next_thresh, std::memory_order_release);
    g.gc_threshold.store(next_thresh, std::memory_order_release);
    g.cycle_count.fetch_add(1, std::memory_order_release);
    if (forced) g.forced_cycles.fetch_add(1, std::memory_order_relaxed);

    // === RESUME ALL MUTATOR THREADS ===
    g.epoch.fetch_add(1, std::memory_order_release); // even = run
#if defined(__linux__) || defined(__ANDROID__)
    for (size_t i = 0; i < n_targets; ++i) {
        sem_post(&targets[i]->resume_sem);
    }
#elif defined(_WIN32)
    for (size_t i = 0; i < n_targets; ++i) {
        if (targets[i]->state.load(std::memory_order_acquire) == 2 &&
            targets[i]->stop_epoch.load(std::memory_order_relaxed) == ep) {
            targets[i]->state.store(1, std::memory_order_release);
            if (targets[i]->win_thread) ::ResumeThread(targets[i]->win_thread);
        }
    }
#endif
    auto t1 = std::chrono::steady_clock::now();
    uint64_t cycle_pause_us =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    g.total_stw_us.fetch_add(
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t_stopped - t0).count()),
        std::memory_order_relaxed);
    g.total_mark_us.fetch_add(
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t_marked - t_stopped).count()),
        std::memory_order_relaxed);
    g.total_sweep_us.fetch_add(
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t_marked).count()),
        std::memory_order_relaxed);
    g.total_pause_us.fetch_add(cycle_pause_us, std::memory_order_relaxed);

    // Unlock heap_mu first so mutators can immediately allocate while we finish intern sweep & dtors.
    g.heap_mu.unlock();
    mcj_rt_internal::gc_sweep_intern_pool_erase_dead_locked();
    mcj_rt_internal::intern_pool_unlock();
    mcj_rt_internal::thread_registry_unlock();
    mcj_rt_internal::shutdown_hooks_mu().unlock();

    auto recycle_drained_slab_locked = [&](GcSlab* s) noexcept {
        uint32_t words = (s->bump_idx + 63u) >> 6;
        for (uint32_t wi = 0; wi < words; ++wi) {
            uint64_t db = s->drain_bits[wi];
            if (db) {
                __atomic_fetch_and(&s->dtor_bits[wi], ~db, __ATOMIC_RELAXED);
                s->drain_bits[wi] = 0;
            }
        }
        s->draining_count = 0;
        if (s->live_count == 0) {
            s->bump_idx = 0;
            s->free_head = nullptr;
            s->free_list_dirty = 0;
            s->scan_word = 0;
            s->scan_bit = 0;
            s->store_state_release(SLAB_FREE);
            g.free_slabs.push_front(s);
            if (s->arena) ++s->arena->free_count;
        } else {
            s->free_head = nullptr;
            s->free_list_dirty = 1;
            s->scan_word = 0;
            s->scan_bit = 0;
            s->store_state_release(SLAB_PARTIAL);
            g.partial_slabs[s->size_class].push_front(s);
        }
    };

    // 11. Run deferred destructors outside STW & outside heap_mu (while holding stw_mu).
    // Keep serial on the collector thread to avoid cross-arena glibc malloc lock contention,
    // and return fully drained slabs to heap lists in small batches so mutators don't stall
    // for the entire destructor tail.
    auto t_dtor0 = std::chrono::steady_clock::now();
    GcSlab* ready_slabs[64];
    size_t ready_cnt = 0;
    auto flush_ready_slabs = [&]() {
        if (ready_cnt == 0) return;
        std::lock_guard<std::mutex> hlk(g.heap_mu);
        for (size_t ri = 0; ri < ready_cnt; ++ri) {
            GcSlab* rs = ready_slabs[ri];
            if (rs->load_state_relaxed() == SLAB_DRAINING) {
                g.draining_slabs.remove(rs);
                recycle_drained_slab_locked(rs);
            }
        }
        ready_cnt = 0;
    };
    for (size_t i = 0; i < g.pending_dtors.len; ++i) {
        if (i + 8u < g.pending_dtors.len) {
            __builtin_prefetch(g.pending_dtors.data[i + 8u], 0, 1);
        }
        McjObj* obj = g.pending_dtors.data[i];
        auto* s = reinterpret_cast<GcSlab*>(reinterpret_cast<uintptr_t>(obj) & ~uintptr_t(kMcjGcSlabSize - 1u));
        obj->~McjObj();
        if (s->draining_count > 0 && --s->draining_count == 0) {
            ready_slabs[ready_cnt++] = s;
            if (ready_cnt == 64u) flush_ready_slabs();
        }
    }
    flush_ready_slabs();
    const size_t large_cache_cap = forced ? 0u : gc_large_cache_cap(g);
    const size_t large_cache_max_obj = forced ? 0u : gc_large_cache_max_obj(g);
    for (size_t i = 0; i < g.pending_large_dtors.len; ++i) {
        GcLargeObj* dead_lo = g.pending_large_dtors.data[i];
        if (dead_lo->needs_dtor) {
            reinterpret_cast<McjObj*>(reinterpret_cast<uint8_t*>(dead_lo) + sizeof(GcLargeObj))->~McjObj();
        }
        size_t msz = dead_lo->map_size;
        bool cached = false;
        if (msz <= large_cache_max_obj && msz <= large_cache_cap) {
            bool room = false;
            {
                std::lock_guard<std::mutex> hlk(g.heap_mu);
                room = (g.large_cache_bytes + msz <= large_cache_cap);
            }
            if (room && gc_scrub_large_for_cache(dead_lo, msz)) {
                dead_lo->magic = 0;
                dead_lo->published = 0;
                dead_lo->marked = 0;
                dead_lo->draining = 0;
                dead_lo->obj_size = 0;
                std::lock_guard<std::mutex> hlk(g.heap_mu);
                if (g.large_cache_bytes + msz <= large_cache_cap) {
                    size_t bin = gc_large_cache_bin(msz);
                    dead_lo->prev = nullptr;
                    dead_lo->next = g.large_cache_bins[bin];
                    g.large_cache_bins[bin] = dead_lo;
                    g.large_cache_mask |= (1ULL << bin);
                    g.large_cache_bytes += msz;
                    g.large_cache_bytes_stat.store(g.large_cache_bytes, std::memory_order_relaxed);
                    cached = true;
                }
            }
        }
        if (!cached) gc_os_free(dead_lo, msz);
    }
    if (forced) gc_flush_large_cache(g);
    g.pending_dtors.clear();
    g.pending_large_dtors.clear();
    auto t_dtor1 = std::chrono::steady_clock::now();
    uint64_t cycle_dtor_us =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t_dtor1 - t_dtor0).count());
    g.total_dtor_us.fetch_add(cycle_dtor_us, std::memory_order_relaxed);

    // Enqueue cleared References into their ReferenceQueues outside STW & heap_mu (stw_mu still held
    // so both each ref and its queue remain protected from subsequent GC cycles until inserted).
    if (!g.pending_enqueues.empty()) {
        gc_enqueue_pending_refs(g.pending_enqueues.data, g.pending_enqueues.len);
        g.pending_enqueues.clear();
    }

    // 12. Recycle drained slabs, grow if post-GC free headroom is tight, & release excess arenas.
    bool flush_large_cache = false;
    bool shrink_scratch = false;
    bool do_malloc_trim = false;
    {
        std::lock_guard<std::mutex> hlk(g.heap_mu);
        while (GcSlab* s = g.draining_slabs.pop_front()) {
            recycle_drained_slab_locked(s);
        }
        size_t committed_now = g.committed_slabs.load(std::memory_order_relaxed) * kMcjGcSlabSize +
                               g.large_bytes + g.large_cache_bytes;
        bool over_max = (g.max_heap_bytes > 0u && committed_now > g.max_heap_bytes);
        bool aggressive_trim = trim || g.trim_enabled || over_max;

        // Update adaptive arena step & threshold headroom controller.
        if (g.adaptive_arena) {
            uint64_t t0_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t0.time_since_epoch()).count());
            uint64_t end_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t_dtor1.time_since_epoch()).count());
            if (trim) {
                // Explicit System.gc() / inter-job trim: step next-arena size back down
                // proportionally to live_bytes so subsequent small jobs stay compact.
                g.gc_pressure_streak = 0u;
                g.low_live_streak = 0u;
                g.adaptive_mult_q4 = 6u;
                size_t cap = g.max_arena_size;
                if (g.max_heap_bytes > 0u && g.max_heap_bytes < cap) cap = g.max_heap_bytes;
                if (cap < kMinGcArenaSize) cap = kMinGcArenaSize;
                size_t target_step = std::min(g.arena_size, cap);
                if (target_step < kMinGcArenaSize) target_step = kMinGcArenaSize;
                while (target_step < live_bytes && target_step < cap) {
                    size_t doubled = (target_step <= cap / 2u) ? (target_step * 2u) : cap;
                    size_t grown = std::max(doubled, std::min(kFirstAdaptiveStepBytes, cap));
                    grown = gc_align_arena_bytes(grown, cap);
                    if (grown <= target_step) break;
                    target_step = grown;
                }
                g.adaptive_arena_step.store(target_step, std::memory_order_relaxed);
                next_thresh = compute_next_thresh(live_bytes);
                g.gc_soft_threshold.store(next_thresh, std::memory_order_release);
                g.gc_threshold.store(next_thresh, std::memory_order_release);
            } else if (!forced && !g.trim_enabled && g.max_heap_bytes == 0u && !g.threshold_pinned_by_env) {
                uint64_t work_us = cycle_pause_us + cycle_dtor_us;
                uint64_t mut_us = (g.last_gc_end_ns > 0u && t0_ns > g.last_gc_end_ns)
                                      ? ((t0_ns - g.last_gc_end_ns) / 1000u)
                                      : 0u;
                bool high_overhead = (mut_us > 0u && work_us >= 5000u &&
                                      work_us * 12u >= (mut_us + work_us));
                bool high_survival = (live_bytes >= 128ULL * 1024ULL * 1024ULL &&
                                      alloc_before_gc > 0u && live_bytes * 3u >= alloc_before_gc);
                bool large_live = (live_bytes >= 256ULL * 1024ULL * 1024ULL);
                if (high_overhead) {
                    // Sustained GC thrashing (>= ~8.3% wall time): step headroom aggressively up to 4.0x.
                    ++g.gc_pressure_streak;
                    g.low_live_streak = 0u;
                    g.adaptive_mult_q4 = std::min<uint32_t>(16u, g.adaptive_mult_q4 + 4u);
                } else if (high_survival || large_live) {
                    // Growing or large live set without GC thrashing: cap headroom at 2.5x to avoid
                    // excessive zero-page faults when mark+sweep is already cheap.
                    ++g.gc_pressure_streak;
                    g.low_live_streak = 0u;
                    if (g.adaptive_mult_q4 < 10u) {
                        g.adaptive_mult_q4 = std::min<uint32_t>(10u, g.adaptive_mult_q4 + 2u);
                    }
                } else if (live_bytes < 64ULL * 1024ULL * 1024ULL) {
                    g.gc_pressure_streak = 0u;
                    ++g.low_live_streak;
                    if (g.adaptive_mult_q4 > 6u) {
                        g.adaptive_mult_q4 = std::max<uint32_t>(6u, g.adaptive_mult_q4 - 2u);
                    }
                    if (g.low_live_streak >= 2u) {
                        size_t cur_step = g.adaptive_arena_step.load(std::memory_order_relaxed);
                        if (cur_step > g.arena_size) {
                            size_t decayed = std::max(g.arena_size, cur_step / 2u);
                            g.adaptive_arena_step.store(decayed, std::memory_order_relaxed);
                        }
                    }
                } else {
                    g.low_live_streak = 0u;
                }
                next_thresh = compute_next_thresh(live_bytes);
                g.gc_soft_threshold.store(next_thresh, std::memory_order_release);
                g.gc_threshold.store(next_thresh, std::memory_order_release);
            }
            g.last_gc_end_ns = end_ns;
        }

        if (!aggressive_trim) {
            size_t virgin_slabs = 0;
            size_t mapped_va = 0;
            for (uint32_t i = 0; i < g.arena_hwm; ++i) {
                if (g.arenas[i].active) {
                    mapped_va += g.arenas[i].bytes;
                    virgin_slabs += (g.arenas[i].num_slabs - g.arenas[i].next_virgin) +
                                    g.arenas[i].decommitted_count;
                }
            }
            size_t free_headroom = (g.free_slabs.count + virgin_slabs) * kMcjGcSlabSize;
            size_t want_headroom = std::max(g.arena_size / 2u, live_bytes);
            if (g.adaptive_arena && g.gc_pressure_streak >= 2u && g.max_heap_bytes == 0u) {
                want_headroom = std::max(want_headroom, next_thresh / 2u);
            }
            if (g.max_heap_bytes > 0u) {
                want_headroom = (mapped_va < g.max_heap_bytes)
                                    ? std::min(want_headroom, g.max_heap_bytes - mapped_va)
                                    : 0u;
            }
            while (free_headroom < want_headroom && g.arena_count.load(std::memory_order_relaxed) < kMaxArenas) {
                if (g.max_heap_bytes > 0u && mapped_va >= g.max_heap_bytes) break;
                GcArena* mapped = gc_map_arena_locked(g, /*is_primary=*/false);
                free_headroom += mapped->bytes;
                mapped_va += mapped->bytes;
            }
        }

        size_t keep_free = 0u;
        size_t eff_arena = gc_effective_arena_bytes(g);
        size_t hysteresis = g.adaptive_arena ? std::max(g.arena_size, eff_arena / 2u) : g.arena_size;
        if (trim) {
            keep_free = 0u;
        } else if (over_max) {
            keep_free = (live_bytes < g.max_heap_bytes)
                            ? std::min(g.arena_size / 4u, (g.max_heap_bytes - live_bytes) / 2u)
                            : 0u;
        } else if (g.trim_enabled) {
            keep_free = std::min(g.arena_size / 4u,
                                 std::max<size_t>(live_bytes / 4u, 8ULL * 1024ULL * 1024ULL));
        } else if (g.adaptive_arena) {
            keep_free = std::max(std::max(live_bytes * 2u, next_thresh), g.arena_size);
        } else {
            keep_free = std::max(live_bytes * 2u, g.arena_size);
        }

        size_t unmapped_bytes = gc_release_excess_arenas_locked(g, aggressive_trim, keep_free, hysteresis);
        size_t trimmed_bytes = 0u;
        if (aggressive_trim) {
            trimmed_bytes = gc_trim_free_slabs_locked(g, keep_free);
            flush_large_cache = trim || over_max || (unmapped_bytes + trimmed_bytes > 0u);
            shrink_scratch = trim || over_max;
            do_malloc_trim = trim || over_max || (unmapped_bytes + trimmed_bytes > 0u);
        } else {
            if (g.free_slabs.count * kMcjGcSlabSize > keep_free + hysteresis) {
                // Excess free slabs trapped in partially-pinned secondary arenas.
                trimmed_bytes = gc_trim_free_slabs_locked(g, keep_free);
            }
            flush_large_cache = (unmapped_bytes > 0u || trimmed_bytes > 0u);
            do_malloc_trim = (trimmed_bytes > 0u);
        }

        if (!g.threshold_pinned_by_env && !forced && !g.trim_enabled && g.max_heap_bytes == 0u) {
            // Reuse already-faulted free slabs plus free-slot slack inside partial slabs
            // (post-drain, post-release) before triggering another STW cycle. Because
            // partial_slabs hold all live non-full/non-large objects (plus a conservative
            // margin from full/large/active slabs subtracted via live_bytes),
            // partial_payload - live_bytes is an O(kMcjGcNumClasses) lower bound on
            // already-faulted free bytes sitting in partial_slabs.
            size_t partial_payload = 0;
            constexpr size_t kSlabPayload = kMcjGcSlabSize - kMcjGcSlabDataOff;
            for (size_t sc = 0; sc < kMcjGcNumClasses; ++sc) {
                size_t cnt = g.partial_slabs[sc].count;
                if (cnt) {
                    size_t ss = kMcjGcClassSizes[sc];
                    partial_payload += cnt * ((kSlabPayload / ss) * ss);
                }
            }
            size_t partial_free = (partial_payload > live_bytes) ? (partial_payload - live_bytes) : 0u;
            size_t faulted_free = g.free_slabs.count * kMcjGcSlabSize + partial_free;
            if (faulted_free > live_bytes) {
                size_t reuse_thresh = faulted_free - live_bytes;
                size_t cap = (faulted_free / 8u) * 7u;
                if (reuse_thresh > cap) reuse_thresh = cap;
                if (reuse_thresh > next_thresh) {
                    g.gc_threshold.store(reuse_thresh, std::memory_order_release);
                }
            }
        }
    }
    if (flush_large_cache) gc_flush_large_cache(g);
    if (shrink_scratch) {
        constexpr size_t kKeepScratch = 256u * 1024u;
        g.mark_stack.release_if_over(kKeepScratch);
        g.marked_unmanaged.release_if_over(kKeepScratch);
        g.marked_weaks.release_if_over(kKeepScratch);
        g.pending_enqueues.release_if_over(kKeepScratch);
        g.pending_dtors.release_if_over(kKeepScratch);
        g.pending_large_dtors.release_if_over(kKeepScratch);
        g.large_ranges.release_if_over(kKeepScratch);
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_GC_ASAN
        if (g.mark_pool_inited) {
            for (uint32_t i = 0u; i <= g.mark_helper_count; ++i) {
                g.mark_workers[i].local_stack.release_if_over(kKeepScratch);
                g.mark_workers[i].local_unmanaged.release_if_over(kKeepScratch);
                g.mark_workers[i].local_weaks.release_if_over(kKeepScratch);
            }
        }
#endif
    }
    // Wait for all resumed threads to exit gc_suspend_handler before releasing stw_mu.
    for (size_t i = 0; i < n_targets; ++i) {
        while (targets[i]->state.load(std::memory_order_acquire) == 2) {
            std::this_thread::yield();
        }
    }
    stw_lk.unlock();
#if defined(__GLIBC__) && !MCJ_RT_SANITIZER
    if (do_malloc_trim) (void)::malloc_trim(0);
#else
    (void)do_malloc_trim;
#endif
}

__attribute__((noinline))
void gc_collect_trampoline(bool forced, size_t expected_cycle, bool soft_limit, bool trim) {
    jmp_buf regs;
    std::memset(&regs, 0, sizeof(regs));
    (void)setjmp(regs);
    volatile uintptr_t sp_probe = 0;
    uintptr_t rlo = reinterpret_cast<uintptr_t>(&regs);
    uintptr_t slo = reinterpret_cast<uintptr_t>(&sp_probe);
    uintptr_t low = (rlo < slo) ? rlo : slo;
    gc_collect_impl(low, forced, expected_cycle, soft_limit, trim);
    __asm__ __volatile__("" : : "m"(regs) : "memory");
}

__attribute__((noinline))
void gc_collect_internal(bool forced, size_t expected_cycle = SIZE_MAX,
                         bool soft_limit = false, bool trim = false) {
    if (!gc_global().enabled) return;
    volatile uint64_t pad = 0;
    (void)pad;
    gc_scrub_below_frame();
    gc_collect_trampoline(forced, expected_cycle, soft_limit, trim);
}

void gc_init_stack_bounds() {
    GcGlobal& g = gc_global();
    size_t asz = g_configured_arena_size.load(std::memory_order_acquire);
    g.adaptive_arena = g_configured_arena_adaptive.load(std::memory_order_acquire);
    g.max_arena_size = g_configured_max_arena.load(std::memory_order_acquire);
    if (g.adaptive_arena && g.max_arena_size < asz) {
        asz = gc_align_arena_bytes(g.max_arena_size, g.max_arena_size);
    }
    g.arena_size = asz;
    g.adaptive_arena_step.store(asz, std::memory_order_relaxed);
    g.peak_arena_bytes.store(asz, std::memory_order_relaxed);
    g.adaptive_mult_q4 = 6u;
    g.gc_pressure_streak = 0u;
    g.low_live_streak = 0u;
    g.last_gc_end_ns = 0u;
    g.trim_enabled = g_configured_trim.load(std::memory_order_acquire);
    g.max_heap_bytes = g_configured_max_heap.load(std::memory_order_acquire);
    g.base_threshold = (asz * 3ULL) / 4ULL;
    if (g.base_threshold < 32ULL * 1024ULL * 1024ULL && asz >= 32ULL * 1024ULL * 1024ULL) {
        g.base_threshold = 32ULL * 1024ULL * 1024ULL;
    }
    if (g.max_heap_bytes > 0u) {
        size_t mh_base = g.max_heap_bytes / 2u;
        size_t min_mh = std::min<size_t>(g.max_heap_bytes, 4ULL * 1024ULL * 1024ULL);
        if (mh_base < min_mh) mh_base = min_mh;
        if (g.base_threshold > mh_base) g.base_threshold = mh_base;
    }
    if (const char* env = std::getenv("MCJ_GC_THRESHOLD_MB")) {
        long mb = std::strtol(env, nullptr, 10);
        if (mb <= 0) {
            g.enabled = false;
        } else {
            g.base_threshold = static_cast<size_t>(mb) * 1024ULL * 1024ULL;
            g.threshold_pinned_by_env = true;
        }
    }
    g.gc_soft_threshold.store(g.base_threshold, std::memory_order_release);
    g.gc_threshold.store(g.base_threshold, std::memory_order_release);
    if (const char* se = std::getenv("MCJ_GC_STATS")) {
        if (se[0] == '1') g.stats_enabled = true;
    }
#if MCJ_GC_ASAN
    g.enabled = false;
#endif
    mcj_gc_register_current_thread();
    // Eagerly reserve the primary demand-paged arena (never munmapped; zero RSS until touched).
    std::lock_guard<std::mutex> hlk(g.heap_mu);
    if (g.arena_count.load(std::memory_order_relaxed) == 0) {
        gc_map_arena_locked(g, /*is_primary=*/true);
    }
}

void gc_print_stats_if_enabled() {
    GcGlobal& g = gc_global();
    if (g.shutting_down.exchange(true, std::memory_order_acq_rel)) return;
    if (!g.stats_enabled) return;
    double live_mb = static_cast<double>(g.live_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
    double alloc_mb = static_cast<double>(g.total_allocated.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
    double pause_ms = static_cast<double>(g.total_pause_us.load(std::memory_order_relaxed)) / 1000.0;
    double stw_ms = static_cast<double>(g.total_stw_us.load(std::memory_order_relaxed)) / 1000.0;
    double mark_ms = static_cast<double>(g.total_mark_us.load(std::memory_order_relaxed)) / 1000.0;
    double sweep_ms = static_cast<double>(g.total_sweep_us.load(std::memory_order_relaxed)) / 1000.0;
    double dtor_ms = static_cast<double>(g.total_dtor_us.load(std::memory_order_relaxed)) / 1000.0;
    size_t d_slabs = g.decommit_slabs.load(std::memory_order_relaxed);
    double peak_arena_mb = static_cast<double>(g.peak_arena_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
    double next_arena_mb = static_cast<double>(g.adaptive_arena_step.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
    if (d_slabs > 0u) {
        double decommit_mb = static_cast<double>(d_slabs * kMcjGcSlabSize) / (1024.0 * 1024.0);
        double committed_mb = static_cast<double>(g.committed_slabs.load(std::memory_order_relaxed) * kMcjGcSlabSize +
                                                  g.large_bytes_stat.load(std::memory_order_relaxed) +
                                                  g.large_cache_bytes_stat.load(std::memory_order_relaxed)) /
                              (1024.0 * 1024.0);
        if (g.adaptive_arena) {
            std::fprintf(stderr,
                         "[mcj-gc] cycles=%zu (forced=%zu) aborts=%zu pause_ms=%.2f (stw=%.1f mark=%.1f sweep=%.1f) dtor_ms=%.1f alloc_MB=%.1f live_MB=%.1f arenas=%zu (mmap=%zu munmap=%zu) arena_MB=%.0f committed_MB=%.1f decommit_MB=%.1f peak_arena_MB=%.0f next_arena_MB=%.0f\n",
                         g.cycle_count.load(std::memory_order_relaxed),
                         g.forced_cycles.load(std::memory_order_relaxed),
                         g.abort_count.load(std::memory_order_relaxed),
                         pause_ms,
                         stw_ms,
                         mark_ms,
                         sweep_ms,
                         dtor_ms,
                         alloc_mb,
                         live_mb,
                         g.arena_count.load(std::memory_order_relaxed),
                         g.total_mmap_arenas.load(std::memory_order_relaxed),
                         g.munmap_arenas.load(std::memory_order_relaxed),
                         static_cast<double>(g.arena_size) / (1024.0 * 1024.0),
                         committed_mb,
                         decommit_mb,
                         peak_arena_mb,
                         next_arena_mb);
        } else {
            std::fprintf(stderr,
                         "[mcj-gc] cycles=%zu (forced=%zu) aborts=%zu pause_ms=%.2f (stw=%.1f mark=%.1f sweep=%.1f) dtor_ms=%.1f alloc_MB=%.1f live_MB=%.1f arenas=%zu (mmap=%zu munmap=%zu) arena_MB=%.0f committed_MB=%.1f decommit_MB=%.1f\n",
                         g.cycle_count.load(std::memory_order_relaxed),
                         g.forced_cycles.load(std::memory_order_relaxed),
                         g.abort_count.load(std::memory_order_relaxed),
                         pause_ms,
                         stw_ms,
                         mark_ms,
                         sweep_ms,
                         dtor_ms,
                         alloc_mb,
                         live_mb,
                         g.arena_count.load(std::memory_order_relaxed),
                         g.total_mmap_arenas.load(std::memory_order_relaxed),
                         g.munmap_arenas.load(std::memory_order_relaxed),
                         static_cast<double>(g.arena_size) / (1024.0 * 1024.0),
                         committed_mb,
                         decommit_mb);
        }
    } else if (g.adaptive_arena) {
        std::fprintf(stderr,
                     "[mcj-gc] cycles=%zu (forced=%zu) aborts=%zu pause_ms=%.2f (stw=%.1f mark=%.1f sweep=%.1f) dtor_ms=%.1f alloc_MB=%.1f live_MB=%.1f arenas=%zu (mmap=%zu munmap=%zu) arena_MB=%.0f peak_arena_MB=%.0f next_arena_MB=%.0f\n",
                     g.cycle_count.load(std::memory_order_relaxed),
                     g.forced_cycles.load(std::memory_order_relaxed),
                     g.abort_count.load(std::memory_order_relaxed),
                     pause_ms,
                     stw_ms,
                     mark_ms,
                     sweep_ms,
                     dtor_ms,
                     alloc_mb,
                     live_mb,
                     g.arena_count.load(std::memory_order_relaxed),
                     g.total_mmap_arenas.load(std::memory_order_relaxed),
                     g.munmap_arenas.load(std::memory_order_relaxed),
                     static_cast<double>(g.arena_size) / (1024.0 * 1024.0),
                     peak_arena_mb,
                     next_arena_mb);
    } else {
        std::fprintf(stderr,
                     "[mcj-gc] cycles=%zu (forced=%zu) aborts=%zu pause_ms=%.2f (stw=%.1f mark=%.1f sweep=%.1f) dtor_ms=%.1f alloc_MB=%.1f live_MB=%.1f arenas=%zu (mmap=%zu munmap=%zu) arena_MB=%.0f\n",
                     g.cycle_count.load(std::memory_order_relaxed),
                     g.forced_cycles.load(std::memory_order_relaxed),
                     g.abort_count.load(std::memory_order_relaxed),
                     pause_ms,
                     stw_ms,
                     mark_ms,
                     sweep_ms,
                     dtor_ms,
                     alloc_mb,
                     live_mb,
                     g.arena_count.load(std::memory_order_relaxed),
                     g.total_mmap_arenas.load(std::memory_order_relaxed),
                     g.munmap_arenas.load(std::memory_order_relaxed),
                     static_cast<double>(g.arena_size) / (1024.0 * 1024.0));
    }
}

} // namespace

namespace mcj_rt_internal {
bool gc_is_live(McjObj* obj) {
    if (!obj) return false;
    if ((obj->gc_bits_load() & MCJ_GC_PINNED) != 0) return true;
    GcGlobal& g = gc_global();
    uintptr_t w = reinterpret_cast<uintptr_t>(obj);
    if (g.radix.test(w)) {
        auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
        uint8_t st = s->load_state_acquire();
        if (s->magic == kSlabMagic && st != SLAB_FREE && st != SLAB_DRAINING) {
            uintptr_t off = w - reinterpret_cast<uintptr_t>(s);
            if (off >= kMcjGcSlabDataOff && s->size_class < kMcjGcNumClasses) {
                uint32_t rel = static_cast<uint32_t>(off - kMcjGcSlabDataOff);
                uint32_t idx = mcj_gc_div_class(rel, s->size_class);
                if (idx < s->capacity) {
                    return ((s->mark_bits[idx >> 6] >> (idx & 63u)) & 1u) != 0;
                }
            }
        }
        return false;
    }
    if (GcLargeObj* lo = g.large_ranges_valid ? gc_find_large_stw(g, w) : gc_find_large_locked(g, w)) {
        return lo->marked != 0;
    }
    return true; // unmanaged object
}
} // namespace mcj_rt_internal

void mcj_gc_register_current_thread() {
    if (g_mcj_gc_slot != nullptr) return;
    GcGlobal& g = gc_global();
    if (g.shutting_down.load(std::memory_order_acquire)) return;
    uintptr_t slo = 0, shi = 0;
    gc_query_stack_bounds(slo, shi);
    std::lock_guard<std::mutex> lk(g.stw_mu);
    gc_ensure_signal_installed_locked(g);
    uint32_t idx = kMaxThreads;
    for (uint32_t i = 0; i < kMaxThreads; ++i) {
        if (g.slots[i].state.load(std::memory_order_relaxed) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == kMaxThreads) return;
    GcThreadSlot* slot = &g.slots[idx];
#ifdef _WIN32
    if (slot->win_thread) {
        ::CloseHandle(slot->win_thread);
        slot->win_thread = nullptr;
    }
    HANDLE dup = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(),
                           ::GetCurrentProcess(), &dup,
                           THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT,
                           FALSE, 0)) {
        return;
    }
    slot->win_thread = dup;
    std::memset(slot->saved_regs, 0, sizeof(slot->saved_regs));
#else
    slot->pt = pthread_self();
#endif
    slot->tls_ptr = &g_mcj_gc_tls;
    slot->stack_low = slo;
    slot->stack_high = shi;
    slot->saved_sp = 0;
    slot->stop_epoch.store(0, std::memory_order_relaxed);
    std::memset(slot->cur_slab, 0, sizeof(slot->cur_slab));
    std::memset(g_mcj_gc_tls.bump_cur, 0, sizeof(g_mcj_gc_tls.bump_cur));
    std::memset(g_mcj_gc_tls.bump_end, 0, sizeof(g_mcj_gc_tls.bump_end));
    std::memset(g_mcj_gc_tls.free_head, 0, sizeof(g_mcj_gc_tls.free_head));
#if defined(__linux__) || defined(__ANDROID__)
    if (!slot->sem_inited) {
        sem_init(&slot->resume_sem, 0, 0);
        slot->sem_inited = true;
    }
#endif
    uint32_t cur_max = g.max_slot.load(std::memory_order_relaxed);
    if (idx + 1u > cur_max) g.max_slot.store(idx + 1u, std::memory_order_release);
    slot->state.store(1, std::memory_order_release);
    g_mcj_gc_slot = slot;
    thread_local GcThreadAutoUnreg auto_unreg;
    (void)auto_unreg;
}

void mcj_gc_unregister_current_thread() {
    GcThreadSlot* slot = g_mcj_gc_slot;
    if (!slot) return;
    GcGlobal& g = gc_global();
    if (g.shutting_down.load(std::memory_order_acquire)) {
        g_mcj_gc_slot = nullptr;
        return;
    }
    std::lock_guard<std::mutex> slk(g.stw_mu);
    std::lock_guard<std::mutex> hlk(g.heap_mu);
    gc_flush_slot_locked(g, slot, true);
#ifdef _WIN32
    if (slot->win_thread) {
        ::CloseHandle(slot->win_thread);
        slot->win_thread = nullptr;
    }
    std::memset(slot->saved_regs, 0, sizeof(slot->saved_regs));
#endif
    slot->tls_ptr = nullptr;
    slot->state.store(0, std::memory_order_release);
    g_mcj_gc_slot = nullptr;
}

[[gnu::noinline]] static void* mcj_gc_alloc_slow_cold(size_t size) {
    GcGlobal& g = gc_global();
    if (g_mcj_gc_slot == nullptr) {
        mcj_gc_register_current_thread();
    }
    GcThreadSlot* slot = g_mcj_gc_slot;

    // Large object (> 8 KiB): direct mmap outside slab allocator.
    if (size > kMcjGcMaxSmall) {
        uint32_t cur_d = __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED);
        size_t new_bsg = g.bytes_since_gc.fetch_add(size, std::memory_order_relaxed) + size;
        g.total_allocated.fetch_add(size, std::memory_order_relaxed);
        if (cur_d <= 1u && g.enabled && new_bsg >= g.gc_threshold.load(std::memory_order_relaxed) &&
            std::uncaught_exceptions() == 0) {
            if (cur_d == 1u) {
                std::atomic_signal_fence(std::memory_order_seq_cst);
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 0u, __ATOMIC_RELAXED);
            }
            gc_collect_internal(false);
            if (cur_d == 1u) {
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 1u, __ATOMIC_RELAXED);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
        }
        if (size > SIZE_MAX - sizeof(GcLargeObj) - 4096u) gc_throw_oom();
        size_t map_sz = (sizeof(GcLargeObj) + size + 4095u) & ~size_t(4095u);
        void* p = nullptr;
        const size_t large_cache_max_obj = gc_large_cache_max_obj(g);
        if (map_sz <= large_cache_max_obj) {
            size_t max_ok = map_sz + (map_sz >> 2);
            if (max_ok < map_sz) max_ok = SIZE_MAX;
            size_t b0 = gc_large_cache_bin(map_sz);
            size_t b1 = gc_large_cache_bin(max_ok);
            GcLockDeferSafe hlk(g.heap_mu);
            uint32_t span = static_cast<uint32_t>(b1 - b0 + 1u);
            uint64_t range_mask = (span >= 64u) ? ~0ULL : (((1ULL << span) - 1ULL) << b0);
            uint64_t cand = g.large_cache_mask & range_mask;
            GcLargeObj** best_pp = nullptr;
            size_t best_bin = 0;
            size_t best_sz = SIZE_MAX;
            while (cand) {
                uint32_t b = static_cast<uint32_t>(__builtin_ctzll(cand));
                cand &= cand - 1ULL;
                uint32_t probes = 0u;
                for (GcLargeObj** pp = &g.large_cache_bins[b]; *pp; pp = &(*pp)->next) {
                    size_t csz = (*pp)->map_size;
                    if (csz >= map_sz && csz <= max_ok && csz < best_sz) {
                        best_sz = csz;
                        best_pp = pp;
                        best_bin = b;
                        if (csz == map_sz) break;
                    }
                    if (++probes >= 32u && best_pp != nullptr) break;
                }
                if (best_sz == map_sz || best_pp != nullptr) break;
            }
            if (best_pp) {
                GcLargeObj* hit = *best_pp;
                *best_pp = hit->next;
                hit->next = nullptr;
                if (g.large_cache_bins[best_bin] == nullptr) {
                    g.large_cache_mask &= ~(1ULL << best_bin);
                }
                g.large_cache_bytes = (g.large_cache_bytes >= best_sz) ? (g.large_cache_bytes - best_sz) : 0;
                g.large_cache_bytes_stat.store(g.large_cache_bytes, std::memory_order_relaxed);
                p = hit;
                map_sz = best_sz;
            }
        }
        if (!p) {
            p = gc_os_alloc_rw(map_sz);
        }
        if (!p && gc_flush_large_cache(g) > 0u) {
            p = gc_os_alloc_rw(map_sz);
        }
        if (!p && cur_d <= 1u && g.enabled && std::uncaught_exceptions() == 0) {
            if (cur_d == 1u) {
                std::atomic_signal_fence(std::memory_order_seq_cst);
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 0u, __ATOMIC_RELAXED);
            }
            gc_collect_internal(/*forced=*/true, SIZE_MAX, false, /*trim=*/true);
            if (cur_d == 1u) {
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 1u, __ATOMIC_RELAXED);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            gc_flush_large_cache(g);
            p = gc_os_alloc_rw(map_sz);
        }
        if (!p) gc_throw_oom();
        auto* lo = static_cast<GcLargeObj*>(p);
        lo->magic = kLargeMagic;
        lo->obj_size = size;
        lo->map_size = map_sz;
        lo->published = 0;
        lo->marked = 0;
        lo->needs_dtor = 1;
        lo->draining = 0;
        {
            GcLockDeferSafe hlk(g.heap_mu);
            lo->prev = nullptr;
            lo->next = g.large_head;
            if (g.large_head) g.large_head->prev = lo;
            g.large_head = lo;
            ++g.large_count;
            g.large_bytes += size;
            g.large_bytes_stat.store(g.large_bytes, std::memory_order_relaxed);
            uintptr_t oa = reinterpret_cast<uintptr_t>(lo) + sizeof(GcLargeObj);
            if (oa < g.large_min) g.large_min = oa;
            if (oa + size > g.large_max) g.large_max = oa + size;
        }
        return reinterpret_cast<uint8_t*>(lo) + sizeof(GcLargeObj);
    }

    uint32_t sc = mcj_gc_size_class(size);
    uint32_t ss = kMcjGcClassSizes[sc];
    bool did_gc = false;

    while (true) {
        bool need_gc = false;
        bool forced_gc = false;
        bool soft_gc = false;
        bool wait_drain = false;
        bool need_rebuild = false;
        size_t seen_cycle = SIZE_MAX;
        GcSlab* s = nullptr;
        {
            GcLockDeferSafe hlk(g.heap_mu);
            // Retire exhausted current slab (if any) into full_slabs.
            if (slot && slot->cur_slab[sc]) {
                GcSlab* old = slot->cur_slab[sc];
                old->bump_idx = old->capacity;
                old->free_head = nullptr;
                old->free_list_dirty = 0;
                old->scan_word = 0;
                old->scan_bit = 0;
                old->store_state_release(SLAB_FULL);
                g.full_slabs.push_front(old);
                slot->cur_slab[sc] = nullptr;
                g_mcj_gc_tls.bump_cur[sc] = nullptr;
                g_mcj_gc_tls.bump_end[sc] = nullptr;
                g_mcj_gc_tls.free_head[sc] = nullptr;
            }
            if (!did_gc && g.enabled &&
                g.bytes_since_gc.load(std::memory_order_relaxed) >= g.gc_threshold.load(std::memory_order_relaxed) &&
                __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) <= 1u &&
                std::uncaught_exceptions() == 0) {
                need_gc = true;
                seen_cycle = g.cycle_count.load(std::memory_order_acquire);
            } else {
                // Prefer already-empty reclaimed slabs (contiguous bump-pointer, zero new
                // page faults) above a class-agnostic reserve (1/4 of arena_size),
                // then drain per-class partial_slabs[sc], then draw down the remaining
                // free_slabs reserve for skewed size classes before carving virgin pages.
                const size_t free_reserve = g.arena_size / (4u * kMcjGcSlabSize);
                if (!g.trim_enabled && g.max_heap_bytes == 0u && g.free_slabs.count > free_reserve) {
                    s = g.free_slabs.pop_front();
                }
                if (s) {
                    if (s->arena && s->arena->free_count > 0) --s->arena->free_count;
                    gc_init_slab_for_class(s, sc);
                    size_t avail_bytes = static_cast<size_t>(s->capacity) * ss;
                    g.bytes_since_gc.fetch_add(avail_bytes, std::memory_order_relaxed);
                    g.total_allocated.fetch_add(avail_bytes, std::memory_order_relaxed);
                } else if ((s = g.partial_slabs[sc].pop_front()) != nullptr) {
                    s->store_state_release(SLAB_ACTIVE);
                    size_t avail_bytes = static_cast<size_t>(s->capacity - s->live_count) * ss;
                    g.bytes_since_gc.fetch_add(avail_bytes, std::memory_order_relaxed);
                    g.total_allocated.fetch_add(avail_bytes, std::memory_order_relaxed);
                    if (!slot && s->free_list_dirty) gc_rebuild_free_list(s);
                } else if ((s = g.free_slabs.pop_front()) != nullptr) {
                    if (s->arena && s->arena->free_count > 0) --s->arena->free_count;
                    gc_init_slab_for_class(s, sc);
                    size_t avail_bytes = static_cast<size_t>(s->capacity) * ss;
                    g.bytes_since_gc.fetch_add(avail_bytes, std::memory_order_relaxed);
                    g.total_allocated.fetch_add(avail_bytes, std::memory_order_relaxed);
                } else if (g.draining_slabs.count > 0 &&
                           __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) <= 1u) {
                    // A GC just swept and is running deferred destructors; wait for slab recycle.
                    wait_drain = true;
                } else if (!did_gc && g.enabled &&
                           g.bytes_since_gc.load(std::memory_order_relaxed) >=
                               g.gc_soft_threshold.load(std::memory_order_relaxed) &&
                           __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) <= 1u &&
                           std::uncaught_exceptions() == 0) {
                    // Already past the un-boosted GC threshold and out of already-faulted
                    // free/partial slabs for this size class: collect now instead of carving
                    // virgin pages or mapping a new arena solely because reuse_thresh raised
                    // gc_threshold.
                    need_gc = true;
                    soft_gc = true;
                    seen_cycle = g.cycle_count.load(std::memory_order_acquire);
                } else if ((s = gc_carve_virgin_slab_locked(g)) != nullptr) {
                    gc_init_slab_for_class(s, sc);
                    size_t avail_bytes = static_cast<size_t>(s->capacity) * ss;
                    g.bytes_since_gc.fetch_add(avail_bytes, std::memory_order_relaxed);
                    g.total_allocated.fetch_add(avail_bytes, std::memory_order_relaxed);
                }
                if (!s && !need_gc && !wait_drain) {
                    bool try_forced_gc = false;
                    if (!did_gc && g.enabled &&
                        __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) <= 1u &&
                        std::uncaught_exceptions() == 0 &&
                        g.arena_count.load(std::memory_order_relaxed) > 0) {
                        size_t bsg = g.bytes_since_gc.load(std::memory_order_relaxed);
                        size_t soft_t = g.gc_soft_threshold.load(std::memory_order_relaxed);
                        if (!g.adaptive_arena || g.trim_enabled || g.max_heap_bytes > 0u) {
                            try_forced_gc = (bsg >= (soft_t / 4u));
                        } else {
                            // In adaptive mode, allow secondary arenas to step up cleanly
                            // below gc_soft_threshold; only force-collect early once mapped
                            // VA already covers the live set plus target headroom budget.
                            size_t mapped_va = gc_mapped_arena_bytes_locked(g);
                            size_t live = g.live_bytes.load(std::memory_order_relaxed);
                            size_t budget = std::max(soft_t, g.max_arena_size);
                            size_t target_va = (live <= SIZE_MAX - budget) ? (live + budget) : SIZE_MAX;
                            try_forced_gc = (mapped_va >= target_va && bsg >= (soft_t / 2u));
                        }
                    }
                    if (try_forced_gc) {
                        need_gc = true;
                        forced_gc = true;
                        seen_cycle = g.cycle_count.load(std::memory_order_acquire);
                    } else {
                        bool is_prim = (g.arena_count.load(std::memory_order_relaxed) == 0);
                        gc_map_arena_locked(g, is_prim);
                        s = gc_carve_virgin_slab_locked(g);
                        if (!s) gc_throw_oom();
                        gc_init_slab_for_class(s, sc);
                        size_t avail_bytes = static_cast<size_t>(s->capacity) * ss;
                        g.bytes_since_gc.fetch_add(avail_bytes, std::memory_order_relaxed);
                        g.total_allocated.fetch_add(avail_bytes, std::memory_order_relaxed);
                    }
                }
                if (s && slot) {
                    uint8_t* data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
                    if (s->free_list_dirty != 0) {
                        // Defer sub-run and trailing un-bumped tail refill to
                        // gc_refill_dirty_slab_tls outside heap_mu for ascending FIFO
                        // locality without touching the full 64 KiB payload.
                        g_mcj_gc_tls.bump_cur[sc] = nullptr;
                        g_mcj_gc_tls.bump_end[sc] = nullptr;
                        g_mcj_gc_tls.free_head[sc] = nullptr;
                        need_rebuild = true;
                    } else {
                        g_mcj_gc_tls.bump_cur[sc] = data_base + static_cast<size_t>(s->bump_idx) * ss;
                        g_mcj_gc_tls.bump_end[sc] = data_base + static_cast<size_t>(s->capacity) * ss;
                        g_mcj_gc_tls.free_head[sc] = s->free_head;
                    }
                    s->free_head = nullptr;
                    slot->cur_slab[sc] = s;
                }
            }
        }
        if (need_rebuild) {
            // Re-verify slot->cur_slab[sc] == s under McjGcDeferGuard before dereferencing s,
            // in case a STW GC flushed (or unmapped) s in the tiny window after heap_mu unlocked.
            McjGcDeferGuard _gd;
            if (slot && slot->cur_slab[sc] == s && s->free_list_dirty) {
                (void)gc_refill_dirty_slab_tls(s, sc);
            }
        }
        if (wait_drain) {
            GcLockDeferSafe slk(g.stw_mu);
            continue;
        }
        if (need_gc) {
            did_gc = true;
            uint32_t cur_d = __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED);
            if (cur_d == 1u) {
                std::atomic_signal_fence(std::memory_order_seq_cst);
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 0u, __ATOMIC_RELAXED);
            }
            gc_collect_internal(forced_gc, seen_cycle, soft_gc);
            if (cur_d == 1u) {
                __atomic_store_n(&g_mcj_gc_tls.defer_depth, 1u, __ATOMIC_RELAXED);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            continue;
        }
        if (!slot && s) {
            // Fallback if > kMaxThreads: allocate one slot from standalone slab.
            uint8_t* data_base = reinterpret_cast<uint8_t*>(s) + kMcjGcSlabDataOff;
            if (s->bump_idx < s->capacity) {
                uint32_t idx = s->bump_idx++;
                return data_base + static_cast<size_t>(idx) * ss;
            }
            if (void* f = s->free_head) {
                s->free_head = *reinterpret_cast<void**>(f);
                return f;
            }
            continue;
        }
        uint8_t* p = g_mcj_gc_tls.bump_cur[sc];
        if (p != nullptr && p + ss <= g_mcj_gc_tls.bump_end[sc]) {
            g_mcj_gc_tls.bump_cur[sc] = p + ss;
            return p;
        }
        void* f = g_mcj_gc_tls.free_head[sc];
        if (f != nullptr) {
            g_mcj_gc_tls.free_head[sc] = *reinterpret_cast<void**>(f);
            return f;
        }
        // Loop if popped partial slab happened to have 0 free slots.
    }
}

void* mcj_gc_alloc_slow(size_t size) {
    if (size <= kMcjGcMaxSmall) [[likely]] {
        GcThreadSlot* slot = g_mcj_gc_slot;
        if (slot != nullptr) [[likely]] {
            uint32_t sc = mcj_gc_size_class(size);
            McjGcDeferGuard _gd;
            if (void* mem = mcj_gc_try_alloc_tls_sc(sc)) {
                return mem;
            }
            GcSlab* cur = slot->cur_slab[sc];
            if (cur != nullptr && cur->free_list_dirty != 0 &&
                gc_refill_dirty_slab_tls(cur, sc)) {
                if (void* mem = mcj_gc_try_alloc_tls_sc(sc)) {
                    return mem;
                }
            }
        }
    }
    return mcj_gc_alloc_slow_cold(size);
}

void mcj_gc_publish_large(McjObj* obj, size_t /*size*/, bool needs_dtor) {
    auto* lo = reinterpret_cast<GcLargeObj*>(reinterpret_cast<uint8_t*>(obj) - sizeof(GcLargeObj));
    lo->needs_dtor = needs_dtor ? 1 : 0;
    __atomic_store_n(&lo->published, uint8_t(1), __ATOMIC_RELEASE);
}

void mcj_gc_abort_raw(void* mem, size_t size) {
    if (!mem) return;
    if (size > kMcjGcMaxSmall) {
        auto* lo = reinterpret_cast<GcLargeObj*>(static_cast<uint8_t*>(mem) - sizeof(GcLargeObj));
        GcGlobal& g = gc_global();
        {
            std::lock_guard<std::mutex> hlk(g.heap_mu);
            if (lo->prev) lo->prev->next = lo->next;
            else g.large_head = lo->next;
            if (lo->next) lo->next->prev = lo->prev;
            if (g.large_count > 0) --g.large_count;
            g.large_bytes = (g.large_bytes > lo->obj_size) ? (g.large_bytes - lo->obj_size) : 0;
            g.large_bytes_stat.store(g.large_bytes, std::memory_order_relaxed);
        }
        gc_os_free(lo, lo->map_size);
        return;
    }
    uint32_t sc = mcj_gc_size_class(size);
    *reinterpret_cast<void**>(mem) = g_mcj_gc_tls.free_head[sc];
    g_mcj_gc_tls.free_head[sc] = mem;
}

void mcj_gc_mark_needs_dtor(McjObj* obj) {
    if (!obj || (obj->gc_bits_load() & MCJ_GC_MANAGED) == 0u) return;
    GcGlobal& g = gc_global();
    uintptr_t w = reinterpret_cast<uintptr_t>(obj);
    if (g.radix.test(w)) {
        auto* s = reinterpret_cast<GcSlab*>(w & ~uintptr_t(kMcjGcSlabSize - 1u));
        if (s->magic == kSlabMagic && s->load_state_acquire() != SLAB_FREE && s->size_class < kMcjGcNumClasses) {
            uint32_t rel = static_cast<uint32_t>(w - reinterpret_cast<uintptr_t>(s) - kMcjGcSlabDataOff);
            uint32_t idx = mcj_gc_div_class(rel, s->size_class);
            if (idx < s->capacity) {
                __atomic_fetch_or(&s->dtor_bits[idx >> 6], 1ULL << (idx & 63u), __ATOMIC_RELAXED);
            }
        }
        return;
    }
    std::lock_guard<std::mutex> hlk(g.heap_mu);
    if (GcLargeObj* lo = gc_find_large_locked(g, w)) {
        lo->needs_dtor = 1;
    }
}

void mcj_gc_record_external_bytes(size_t bytes) {
    GcGlobal& g = gc_global();
    size_t n = g.bytes_since_gc.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    g.total_allocated.fetch_add(bytes, std::memory_order_relaxed);
    if (n >= g.gc_threshold.load(std::memory_order_relaxed) &&
        g.enabled &&
        __atomic_load_n(&g_mcj_gc_tls.defer_depth, __ATOMIC_RELAXED) == 0u &&
        std::uncaught_exceptions() == 0) {
        gc_collect_internal(false);
    }
}

void mcj_gc_register_object(McjObj* obj, size_t /*approx_bytes*/) {
    if (obj) obj->gc_bits_fetch_or(MCJ_GC_MANAGED, std::memory_order_relaxed);
}

void mcj_gc_pin_object(McjObj* obj) {
    if (!obj) return;
    McjObj* volatile keep = obj;
    uint32_t prev = obj->gc_bits_fetch_or(MCJ_GC_PINNED, std::memory_order_acq_rel);
    if ((prev & MCJ_GC_PINNED) == 0) {
        GcGlobal& g = gc_global();
        std::lock_guard<std::mutex> hlk(g.heap_mu);
        g.pinned_roots.push(obj);
    }
    (void)keep;
}

void mcj_register_static_root(McjObj** root_ptr) {
    if (!root_ptr) return;
    // Pin *root_ptr on this thread's stack across the heap_mu lock (which may block
    // during a STW GC): generated stateless-lambda factories cmpxchg the newly
    // allocated singleton into *root_ptr and leave it only in a caller-saved register
    // before calling us to add root_ptr to static_roots.
    McjObj* volatile keep = __atomic_load_n(root_ptr, __ATOMIC_ACQUIRE);
    GcGlobal& g = gc_global();
    std::lock_guard<std::mutex> hlk(g.heap_mu);
    g.static_roots.push(root_ptr);
    (void)keep;
}

__attribute__((noinline))
void mcj_gc_collect() {
    gc_collect_internal(/*forced=*/true, SIZE_MAX, false, /*trim=*/true);
}

size_t mcj_gc_live_object_count() {
    GcGlobal& g = gc_global();
    std::lock_guard<std::mutex> hlk(g.heap_mu);
    size_t cnt = g.large_count;
    for (GcSlab* s = g.all_slabs; s; s = s->all_next) {
        if (s->load_state_relaxed() == SLAB_FREE) continue;
        for (uint32_t wi = 0; wi < kSlabBitmapWords; ++wi) {
            cnt += static_cast<size_t>(__builtin_popcountll(s->alloc_bits[wi]));
        }
    }
    return cnt;
}

size_t mcj_gc_total_allocated_bytes() {
    return gc_global().total_allocated.load(std::memory_order_relaxed);
}

size_t mcj_gc_arena_size() {
    return gc_global().arena_size;
}

size_t mcj_gc_arena_count() {
    return gc_global().total_mmap_arenas.load(std::memory_order_relaxed);
}

size_t mcj_gc_munmap_count() {
    return gc_global().munmap_arenas.load(std::memory_order_relaxed);
}

size_t mcj_gc_cycle_count() {
    return gc_global().cycle_count.load(std::memory_order_relaxed);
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
// Thin-lock monitor: fast uncontended CAS on owner (non-zero monotonic tid,
// never recycled), brief adaptive spin on contention, and waiter-gated
// mutex/condvar sleep so uncontended exits avoid mutex and futex_wake.
struct alignas(16) McjMonitor {
#if defined(__linux__) || defined(__ANDROID__)
    // Single-word futex mutex + private counting semaphore (Go sync.Mutex style):
    // bit 0 = locked, bit 1 = woken/active spinner holds wakeup token, bits 2..31 = waiters.
    // Avoids the double-futex (mutex + condvar) convoy on hot short synchronized blocks.
    static constexpr uint32_t kLocked = 1u;
    static constexpr uint32_t kWoken = 2u;
    static constexpr uint32_t kWaiterShift = 2u;
    static constexpr uint32_t kWaiterInc = 1u << kWaiterShift;

    std::atomic<uint32_t> state{0};
    std::atomic<uint32_t> sem{0};
    uint32_t recursion_count = 0;
    std::atomic<uint64_t> owner{0};
    std::mutex wait_mu; // Used strictly by Object.wait/notify/notifyAll.
#else
    std::atomic<uint64_t> owner{0};
    std::atomic<uint32_t> waiters{0};
    uint32_t recursion_count = 0;
    std::mutex mu;
    std::condition_variable cv;
#endif
};

static uint64_t alloc_mon_tid() noexcept {
    static std::atomic<uint64_t> g_next_tid{1};
    return g_next_tid.fetch_add(1, std::memory_order_relaxed);
}

static inline uint64_t current_mon_tid() noexcept {
    thread_local uint64_t tid = 0;
    if (tid == 0) [[unlikely]] tid = alloc_mon_tid();
    return tid;
}

static inline void mon_cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

static inline bool mon_gc_stw_active() noexcept {
#if MCJ_GC_MODE != 0
    return (gc_global().epoch.load(std::memory_order_relaxed) & 1u) != 0;
#else
    return false;
#endif
}

static McjMonitor* get_or_create_monitor(McjObj* obj) {
    static_assert(alignof(McjMonitor) >= 16 &&
                  alignof(McjMonitor) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
                  "McjMonitor must be 16-byte aligned without over-aligned new");
    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    if (m) return m;
    auto* fresh = new McjMonitor();
    McjMonitor* installed = obj->monitor_try_install(fresh);
    if (installed == fresh) {
#if MCJ_GC_MODE == 0
        arena_record_monitor(fresh);
#else
        mcj_gc_mark_needs_dtor(obj);
#endif
        return fresh;
    }
    delete fresh;
    return installed;
}

#if defined(__linux__) || defined(__ANDROID__)
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) &&
              alignof(std::atomic<uint32_t>) == alignof(uint32_t));

static inline void mon_sem_post(std::atomic<uint32_t>& sem) noexcept {
    sem.fetch_add(1, std::memory_order_release);
    (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&sem), FUTEX_WAKE_PRIVATE,
                    1, nullptr, nullptr, 0);
}

static inline void mon_sem_wait(std::atomic<uint32_t>& sem) noexcept {
    for (;;) {
        uint32_t v = sem.load(std::memory_order_acquire);
        while (v > 0) {
            if (sem.compare_exchange_weak(v, v - 1,
                                          std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
                return;
            }
        }
        // defer_depth is 0 here, so SIGUSR1 STW GC suspends cleanly; EINTR/EAGAIN just retry.
        (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&sem), FUTEX_WAIT_PRIVATE,
                        0, nullptr, nullptr, 0);
    }
}

[[gnu::noinline]] static void monitorenter_slow(McjMonitor* m, uint64_t self) {
    bool awoke = false;
    int iter = 0;
    uint32_t old = m->state.load(std::memory_order_relaxed);
    for (;;) {
        if ((old & McjMonitor::kLocked) != 0 && iter < 8 && !mon_gc_stw_active()) {
            // Claim kWoken while spinning so unlock skips an unnecessary FUTEX_WAKE.
            if (!awoke && (old & McjMonitor::kWoken) == 0 &&
                (old >> McjMonitor::kWaiterShift) != 0 &&
                m->state.compare_exchange_strong(old, old | McjMonitor::kWoken,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
                awoke = true;
            }
            for (int p = 0; p < 32; ++p) {
                mon_cpu_relax();
                if ((m->state.load(std::memory_order_relaxed) & McjMonitor::kLocked) == 0 ||
                    mon_gc_stw_active()) {
                    break;
                }
            }
            ++iter;
            old = m->state.load(std::memory_order_relaxed);
            continue;
        }
        uint32_t next = old;
        if ((old & McjMonitor::kLocked) == 0) {
            next |= McjMonitor::kLocked;
        } else {
            next += McjMonitor::kWaiterInc;
        }
        if (awoke) {
            next &= ~McjMonitor::kWoken;
        }
        if (m->state.compare_exchange_weak(old, next,
                                           std::memory_order_acq_rel,
                                           std::memory_order_relaxed)) {
            if ((old & McjMonitor::kLocked) == 0) {
                m->owner.store(self, std::memory_order_relaxed);
                m->recursion_count = 1;
                return;
            }
            mon_sem_wait(m->sem);
            awoke = true;
            iter = 0;
            old = m->state.load(std::memory_order_relaxed);
        }
    }
}

[[gnu::noinline]] static void monitorexit_slow(McjMonitor* m, uint32_t cur) noexcept {
    for (;;) {
        if ((cur >> McjMonitor::kWaiterShift) == 0 ||
            (cur & (McjMonitor::kLocked | McjMonitor::kWoken)) != 0) {
            return;
        }
        uint32_t next = (cur - McjMonitor::kWaiterInc) | McjMonitor::kWoken;
        if (m->state.compare_exchange_weak(cur, next,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire)) {
            mon_sem_post(m->sem);
            return;
        }
    }
}

static inline void mon_lock_raw(McjMonitor* m, uint64_t self) {
    uint32_t expected = 0;
    if (m->state.compare_exchange_strong(expected, McjMonitor::kLocked,
                                         std::memory_order_acquire,
                                         std::memory_order_relaxed)) [[likely]] {
        m->owner.store(self, std::memory_order_relaxed);
        m->recursion_count = 1;
        return;
    }
    monitorenter_slow(m, self);
}

static inline void mon_unlock_raw(McjMonitor* m) noexcept {
    m->owner.store(0, std::memory_order_relaxed);
    uint32_t prev = m->state.fetch_sub(McjMonitor::kLocked, std::memory_order_release);
    if (prev != McjMonitor::kLocked) [[unlikely]] {
        monitorexit_slow(m, prev - McjMonitor::kLocked);
    }
}
#else
[[gnu::noinline]] static void monitorenter_slow(McjMonitor* m, uint64_t self) {
    for (int i = 0; i < 64; ++i) {
        if (m->owner.load(std::memory_order_relaxed) == 0) {
            uint64_t expected = 0;
            if (m->owner.compare_exchange_weak(expected, self,
                                               std::memory_order_acquire,
                                               std::memory_order_relaxed)) {
                m->recursion_count = 1;
                return;
            }
        }
        if (mon_gc_stw_active()) break;
        mon_cpu_relax();
    }
    std::unique_lock<std::mutex> lk(m->mu);
    // seq_cst pairs with monitorexit's seq_cst store(owner=0) + load(waiters)
    // (Dekker) so no waiter can sleep without being woken.
    m->waiters.fetch_add(1, std::memory_order_seq_cst);
    for (;;) {
        uint64_t expected = 0;
        if (m->owner.compare_exchange_strong(expected, self,
                                             std::memory_order_seq_cst,
                                             std::memory_order_seq_cst)) {
            m->waiters.fetch_sub(1, std::memory_order_release);
            m->recursion_count = 1;
            return;
        }
        m->cv.wait(lk);
    }
}

[[gnu::noinline]] static void monitorexit_wake(McjMonitor* m) {
    std::lock_guard<std::mutex> lk(m->mu);
    m->cv.notify_one();
}
#endif

void mcj_monitorenter(McjObj* obj) {
    mcj_check_null(obj);
    McjGcKeep _ko(obj);
    McjMonitor* m = get_or_create_monitor(obj);
    const uint64_t self = current_mon_tid();
    uint64_t cur = m->owner.load(std::memory_order_relaxed);
    if (cur == self) [[unlikely]] {
        ++m->recursion_count;
        return;
    }
#if defined(__linux__) || defined(__ANDROID__)
    mon_lock_raw(m, self);
#else
    if (cur == 0 &&
        m->owner.compare_exchange_strong(cur, self,
                                         std::memory_order_acquire,
                                         std::memory_order_relaxed)) [[likely]] {
        m->recursion_count = 1;
        return;
    }
    monitorenter_slow(m, self);
#endif
}

void mcj_monitorexit(McjObj* obj) {
    mcj_check_null(obj);
    McjGcKeep _ko(obj);
    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    const uint64_t self = current_mon_tid();
    if (!m || m->owner.load(std::memory_order_relaxed) != self || m->recursion_count == 0) [[unlikely]] {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
    if (--m->recursion_count > 0) [[unlikely]] {
        return;
    }
#if defined(__linux__) || defined(__ANDROID__)
    mon_unlock_raw(m);
#else
    m->owner.store(0, std::memory_order_seq_cst);
    if (m->waiters.load(std::memory_order_seq_cst) > 0) [[unlikely]] {
        monitorexit_wake(m);
    }
#endif
}

bool mcj_monitor_is_held_by_current_thread(McjObj* obj) {
    if (!obj) return false;
    McjGcKeep _ko(obj);
    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    return m && m->owner.load(std::memory_order_relaxed) == current_mon_tid();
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
    static auto* wq = new WaitQueue();
    return *wq;
}
} // namespace

void mcj_object_wait(McjObj* obj, int64_t timeout_ms, int32_t nanos) {
    mcj_check_null(obj);
    McjGcKeep _ko(obj);
    if (timeout_ms < 0) mcj_throw_iae("timeout value is negative");
    if (nanos < 0 || nanos > 999999) mcj_throw_iae("nanosecond timeout value out of range");

    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    const uint64_t self = current_mon_tid();
    if (!m || m->owner.load(std::memory_order_relaxed) != self || m->recursion_count == 0) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }

    std::condition_variable* wcv = wait_queue().get(m);
#if defined(__linux__) || defined(__ANDROID__)
    // Lock order is strictly monitor -> wait_mu, preventing lost wakeups without deadlock.
    std::unique_lock<std::mutex> lk(m->wait_mu);

    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }

    uint32_t saved_count = m->recursion_count;
    m->recursion_count = 0;
    mon_unlock_raw(m);

    mcj_rt_internal::thread_set_waiting_cv(wcv);
    if (timeout_ms == 0 && nanos == 0) {
        wcv->wait(lk);
    } else {
        auto dur = std::chrono::milliseconds(timeout_ms) + std::chrono::nanoseconds(nanos);
        wcv->wait_for(lk, dur);
    }
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    lk.unlock();

    // Reacquire monitor with exact saved recursion depth.
    mon_lock_raw(m, self);
    m->recursion_count = saved_count;
#else
    std::unique_lock<std::mutex> lk(m->mu);

    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }

    uint32_t saved_count = m->recursion_count;
    m->recursion_count = 0;
    m->owner.store(0, std::memory_order_seq_cst);
    if (m->waiters.load(std::memory_order_seq_cst) > 0) {
        m->cv.notify_one(); // release monitor for other threads
    }

    mcj_rt_internal::thread_set_waiting_cv(wcv);
    if (timeout_ms == 0 && nanos == 0) {
        wcv->wait(lk);
    } else {
        auto dur = std::chrono::milliseconds(timeout_ms) + std::chrono::nanoseconds(nanos);
        wcv->wait_for(lk, dur);
    }
    mcj_rt_internal::thread_set_waiting_cv(nullptr);

    // Reacquire monitor with exact saved recursion depth
    m->waiters.fetch_add(1, std::memory_order_seq_cst);
    for (;;) {
        uint64_t expected = 0;
        if (m->owner.compare_exchange_strong(expected, self,
                                             std::memory_order_seq_cst,
                                             std::memory_order_seq_cst)) {
            m->waiters.fetch_sub(1, std::memory_order_release);
            break;
        }
        m->cv.wait(lk);
    }
    m->recursion_count = saved_count;
    lk.unlock();
#endif

    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }
}

void mcj_object_notify(McjObj* obj) {
    mcj_check_null(obj);
    McjGcKeep _ko(obj);
    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    const uint64_t self = current_mon_tid();
    if (!m || m->owner.load(std::memory_order_relaxed) != self || m->recursion_count == 0) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
#if defined(__linux__) || defined(__ANDROID__)
    std::lock_guard<std::mutex> lk(m->wait_mu);
#else
    std::lock_guard<std::mutex> lk(m->mu);
#endif
    wait_queue().get(m)->notify_one();
}

void mcj_object_notify_all(McjObj* obj) {
    mcj_check_null(obj);
    McjGcKeep _ko(obj);
    McjMonitor* m = obj->monitor_load(std::memory_order_acquire);
    const uint64_t self = current_mon_tid();
    if (!m || m->owner.load(std::memory_order_relaxed) != self || m->recursion_count == 0) {
        mcj_throw_illegal_monitor_state("current thread is not owner");
    }
#if defined(__linux__) || defined(__ANDROID__)
    std::lock_guard<std::mutex> lk(m->wait_mu);
#else
    std::lock_guard<std::mutex> lk(m->mu);
#endif
    wait_queue().get(m)->notify_all();
}

// ===========================================================================
// 3. Thread-Safe <clinit> Initialization (JVMS §5.5)
// ===========================================================================
namespace {
std::mutex& clinit_mu() {
    static auto* m = new std::mutex();
    return *m;
}
std::condition_variable& clinit_cv() {
    static auto* cv = new std::condition_variable();
    return *cv;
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

namespace {

struct UnwindRegistry {
    std::mutex mu;
    std::vector<McjUnwindEntry> entries;
    std::atomic<bool> has_entries{false};
    bool sorted = true;
};

UnwindRegistry& unwind_registry() {
    static UnwindRegistry* r = new UnwindRegistry();
    return *r;
}

struct UnwindCollectState {
    uintptr_t regions[256];
    size_t count = 0;
};

_Unwind_Reason_Code unwind_collect_cb(struct _Unwind_Context* uctx, void* arg) {
    auto* st = static_cast<UnwindCollectState*>(arg);
    if (st->count >= 256) return _URC_END_OF_STACK;
    uintptr_t region = static_cast<uintptr_t>(_Unwind_GetRegionStart(uctx));
    if (region != 0) st->regions[st->count++] = region;
    return _URC_NO_REASON;
}

struct UnwindDepthState {
    uint32_t count = 0;
    uint32_t cap = 0;
};

_Unwind_Reason_Code unwind_depth_cb(struct _Unwind_Context* /*uctx*/, void* arg) {
    auto* st = static_cast<UnwindDepthState*>(arg);
    if (++st->count >= st->cap) return _URC_END_OF_STACK;
    return _URC_NO_REASON;
}

uint32_t count_unwind_frames_capped(uint32_t cap) {
    UnwindDepthState st{0, cap};
    _Unwind_Backtrace(unwind_depth_cb, &st);
    return st.count;
}

bool query_stack_limit(const void* sp, uintptr_t& limit_out) {
#if (defined(__linux__) || defined(__ANDROID__)) && !MCJ_RT_SANITIZER
    constexpr size_t kHeadroom = 128u * 1024u;
    // Reject unbounded main-thread stacks (e.g. `ulimit -s unlimited`, where
    // glibc reports the entire gap down to the previous VMA) into probe mode.
    constexpr size_t kMaxBoundedStack = 64u * 1024u * 1024u;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return false;
    void* addr = nullptr;
    size_t sz = 0;
    size_t guard = 0;
    bool ok = false;
    if (pthread_attr_getstack(&attr, &addr, &sz) == 0 && addr && sz > 0) {
        if (pthread_attr_getguardsize(&attr, &guard) != 0) guard = 0;
        uintptr_t low = reinterpret_cast<uintptr_t>(addr);
        if (sz <= kMaxBoundedStack && sz > guard && sz - guard > kHeadroom && low <= UINTPTR_MAX - sz) {
            uintptr_t high = low + sz;
            uintptr_t lim = low + guard + kHeadroom;
            uintptr_t cur = reinterpret_cast<uintptr_t>(sp);
            if (lim < UINTPTR_MAX - 1 && cur >= low + guard && cur <= high) {
                limit_out = lim;
                ok = true;
            }
        }
    }
    pthread_attr_destroy(&attr);
    return ok;
#elif defined(_WIN32) && !MCJ_RT_SANITIZER
    constexpr size_t kHeadroom = 128u * 1024u;
    constexpr size_t kMaxBoundedStack = 64u * 1024u * 1024u;
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    ::GetCurrentThreadStackLimits(&low, &high);
    if (low != 0 && high > low) {
        size_t sz = static_cast<size_t>(high - low);
        if (sz <= kMaxBoundedStack && sz > kHeadroom) {
            uintptr_t lim = static_cast<uintptr_t>(low) + kHeadroom;
            uintptr_t cur = reinterpret_cast<uintptr_t>(sp);
            if (lim < UINTPTR_MAX - 1 && cur >= static_cast<uintptr_t>(low) &&
                cur <= static_cast<uintptr_t>(high)) {
                limit_out = lim;
                return true;
            }
        }
    }
    return false;
#else
    (void)sp;
    (void)limit_out;
    return false;
#endif
}

void capture_unwind_stack_trace(std::vector<McjStackTraceEntry>& out) {
    auto& reg = unwind_registry();
    if (!reg.has_entries.load(std::memory_order_acquire)) return;

    UnwindCollectState collected;
    _Unwind_Backtrace(unwind_collect_cb, &collected);
    if (collected.count == 0) return;

    const McjMethodMeta* metas[128];
    size_t meta_count = 0;
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        if (reg.entries.empty()) return;
        if (!reg.sorted) {
            std::sort(reg.entries.begin(), reg.entries.end(),
                      [](const McjUnwindEntry& a, const McjUnwindEntry& b) {
                          return a.fn_addr < b.fn_addr;
                      });
            reg.entries.erase(
                std::unique(reg.entries.begin(), reg.entries.end(),
                            [](const McjUnwindEntry& a, const McjUnwindEntry& b) {
                                return a.fn_addr == b.fn_addr;
                            }),
                reg.entries.end());
            reg.sorted = true;
        }
        for (size_t i = 0; i < collected.count && meta_count < 128; ++i) {
            uintptr_t region = collected.regions[i];
            auto it = std::lower_bound(reg.entries.begin(), reg.entries.end(), region,
                                       [](const McjUnwindEntry& e, uintptr_t key) {
                                           return e.fn_addr < key;
                                       });
            if (it != reg.entries.end() && it->fn_addr == region && it->meta) {
                metas[meta_count++] = it->meta;
            }
        }
    }

    out.reserve(meta_count);
    for (size_t i = 0; i < meta_count; ++i) {
        const McjMethodMeta* meta = metas[i];
        McjStackTraceEntry e;
        e.class_name = meta->class_dot_name ? meta->class_dot_name : "";
        e.method_name = meta->method_name ? meta->method_name : "";
        e.file_name = meta->source_file ? meta->source_file : "";
        e.line_number = -1;
        out.push_back(std::move(e));
    }
}

} // namespace

void mcj_register_unwind_table(const McjUnwindEntry* entries, size_t count) {
    if (!entries || count == 0) return;
    auto& reg = unwind_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.entries.reserve(reg.entries.size() + count);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].fn_addr != 0 && entries[i].meta != nullptr) {
            reg.entries.push_back(entries[i]);
        }
    }
    if (!reg.entries.empty()) {
        reg.sorted = false;
        reg.has_entries.store(true, std::memory_order_release);
    }
}

void mcj_stack_check_slow(const void* sp) {
    constexpr uintptr_t kUninitialized = UINTPTR_MAX;
    constexpr uintptr_t kFallbackProbe = UINTPTR_MAX - 1;
    if (mcj_tl_stack_limit == kUninitialized) {
        uintptr_t lim = 0;
        if (query_stack_limit(sp, lim)) {
            mcj_tl_stack_limit = lim;
        } else {
            mcj_tl_stack_limit = kFallbackProbe;
        }
    }
    if (mcj_tl_stack_limit == kFallbackProbe) {
        // Sampled live-frame depth probe when stack bounds are unavailable
        // (e.g. ASan/TSan or unbounded/tiny initial stack VMA): zero exit hook.
        constexpr uint32_t kStride = MCJ_RT_SANITIZER ? 64u : 256u;
        constexpr uint32_t kMaxDepth = MCJ_RT_SANITIZER ? 1024u : 4096u;
        if ((++tl_stack_probe_cnt & (kStride - 1u)) == 0u &&
            count_unwind_frames_capped(kMaxDepth) >= kMaxDepth) {
            mcj_throw_stack_overflow();
        }
        return;
    }
    if (reinterpret_cast<uintptr_t>(sp) < mcj_tl_stack_limit) {
        mcj_throw_stack_overflow();
    }
}

#if defined(__clang__) && !defined(_WIN32) && (defined(__x86_64__) || (defined(__aarch64__) && !defined(__ANDROID__)))
extern "C" [[gnu::noinline, gnu::cold, clang::preserve_most]] void mcj_stack_check_slow_pm() {
    mcj_stack_check_slow(__builtin_frame_address(0));
}
#endif

#if defined(__clang__) && !defined(_WIN32) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))
extern "C" {
[[gnu::noinline, gnu::cold, clang::preserve_most]] McjObj* mcjc_new_obj_24_pm(const McjClassInfo* ci) {
    return mcjc_new_obj_24(ci);
}
[[gnu::noinline, gnu::cold, clang::preserve_most]] McjObj* mcjc_new_obj_32_pm(const McjClassInfo* ci) {
    return mcjc_new_obj_32(ci);
}
[[gnu::noinline, gnu::cold, clang::preserve_most]] McjObj* mcjc_new_obj_40_pm(const McjClassInfo* ci) {
    return mcjc_new_obj_40(ci);
}
[[gnu::noinline, gnu::cold, clang::preserve_most]] McjObj* mcjc_new_obj_48_pm(const McjClassInfo* ci) {
    return mcjc_new_obj_48(ci);
}
} // extern "C"
#endif

// ===========================================================================
// 5. McjObj Default Methods
// ===========================================================================
McjObj::~McjObj() {
    McjMonitor* m = monitor_take_dtor();
    if (m) {
        wait_queue().erase(m);
        delete m;
    }
}

static uint32_t compute_identity_hash(McjObj* obj) {
    return mcj_identity_hash_ptr(obj);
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

namespace {
constexpr uint32_t kAbsCollCacheBits = 8u;
constexpr uint32_t kAbsCollCacheSize = 1u << kAbsCollCacheBits; // 1 KiB per thread
thread_local uint32_t g_abs_coll_cache[kAbsCollCacheSize];

enum : uint32_t {
    kAbsCollPlain = 1u,
    kAbsCollSet   = 2u,
    kAbsCollMap   = 3u,
};

[[gnu::noinline, gnu::cold]] uint32_t classify_abs_coll_slow(const McjClassInfo* k) {
    uint32_t kind = kAbsCollPlain;
    if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractSet, k)) {
        kind = kAbsCollSet;
    } else if (mcj_is_assignable_from(&MCJ_CLS_java_util_AbstractMap, k)) {
        kind = kAbsCollMap;
    }
    int32_t scid = k->cls_id;
    if (scid > 0 && static_cast<uint32_t>(scid) < (1u << 30)) {
        uint32_t us = static_cast<uint32_t>(scid);
        g_abs_coll_cache[(us * 2654435761u) >> (32u - kAbsCollCacheBits)] = (us << 2) | kind;
    }
    return kind;
}

[[gnu::always_inline]] inline uint32_t lookup_abs_coll_cached(const McjClassInfo* k) noexcept {
    int32_t scid = k->cls_id;
    if (__builtin_expect(scid > 0 && static_cast<uint32_t>(scid) < (1u << 30), 1)) {
        uint32_t us = static_cast<uint32_t>(scid);
        uint32_t entry = g_abs_coll_cache[(us * 2654435761u) >> (32u - kAbsCollCacheBits)];
        if (__builtin_expect((entry >> 2) == us, 1)) return entry & 3u;
    }
    return 0u;
}

[[gnu::noinline, gnu::cold]] bool obj_equals_abs_slow(McjObj* self, McjObj* other, const McjClassInfo* k) {
    uint32_t kind = classify_abs_coll_slow(k);
    if (kind == kAbsCollSet) return rt_AbstractSet_equals(self, other) != 0;
    if (kind == kAbsCollMap) return rt_AbstractMap_equals(self, other) != 0;
    return self == other;
}

[[gnu::noinline, gnu::cold]] int32_t obj_hashcode_abs_slow(McjObj* self, const McjClassInfo* k) {
    uint32_t kind = classify_abs_coll_slow(k);
    if (kind == kAbsCollSet) return rt_AbstractSet_hashCode(self);
    if (kind == kAbsCollMap) return rt_AbstractMap_hashCode(self);
    return static_cast<int32_t>(compute_identity_hash(self));
}
} // namespace

bool McjObj::j_equals(McjObj* other) {
    const McjClassInfo* k = klass;
    if (__builtin_expect(k != nullptr, 1)) {
        if (const McjObjHooks* h = k->hooks; h && h->j_equals) {
            return h->j_equals(this, other) != 0;
        }
        if (k->super_class && k->super_class != &MCJ_CLS_java_lang_Object) {
            uint32_t kind = lookup_abs_coll_cached(k);
            if (__builtin_expect(kind != kAbsCollPlain, 0)) {
                if (kind == kAbsCollSet) return rt_AbstractSet_equals(this, other) != 0;
                if (kind == kAbsCollMap) return rt_AbstractMap_equals(this, other) != 0;
                return obj_equals_abs_slow(this, other, k);
            }
        }
    }
    return this == other;
}

int32_t McjObj::j_hashCode() {
    const McjClassInfo* k = klass;
    if (__builtin_expect(k != nullptr, 1)) {
        if (const McjObjHooks* h = k->hooks; h && h->j_hashCode) {
            return h->j_hashCode(this);
        }
        if (k->super_class && k->super_class != &MCJ_CLS_java_lang_Object) {
            uint32_t kind = lookup_abs_coll_cached(k);
            if (__builtin_expect(kind != kAbsCollPlain, 0)) {
                if (kind == kAbsCollSet) return rt_AbstractSet_hashCode(this);
                if (kind == kAbsCollMap) return rt_AbstractMap_hashCode(this);
                return obj_hashcode_abs_slow(this, k);
            }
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

static McjTrampolineFn find_hook_trampoline(const McjClassInfo* ci, const char* name,
                                            const char* desc, int depth = 0) {
    if (!ci || depth > 16) return nullptr;
    for (const McjClassInfo* c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->method_count; ++i) {
            const auto& m = c->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) {
                return m.invoke;
            }
        }
    }
    for (const McjClassInfo* c = ci; c; c = c->super_class) {
        for (uint32_t i = 0; i < c->interface_count; ++i) {
            if (auto fn = find_hook_trampoline(c->interfaces[i], name, desc, depth + 1)) {
                return fn;
            }
        }
    }
    return nullptr;
}

[[noreturn]] static void throw_hook_unimpl(const char* what, const McjClassInfo* klass) {
    std::string msg(what);
    msg += " not implemented";
    if (klass && klass->dot_name && klass->dot_name[0]) {
        msg += " for ";
        msg += klass->dot_name;
    }
    mcj_throw_uoe(msg.c_str());
}

McjObj* McjObj::j_apply(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_apply) return klass->hooks->j_apply(this, arg);
    if (auto fn = find_hook_trampoline(klass, "apply", "(Ljava/lang/Object;)Ljava/lang/Object;")) {
        McjSlot a{}; a.r = arg;
        return fn(this, &a, 1).r;
    }
    throw_hook_unimpl("Function.apply", klass);
}
McjObj* McjObj::j_biApply(McjObj* a, McjObj* b) {
    if (klass && klass->hooks && klass->hooks->j_biApply) return klass->hooks->j_biApply(this, a, b);
    if (auto fn = find_hook_trampoline(klass, "apply", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;")) {
        McjSlot args[2]; args[0].r = a; args[1].r = b;
        return fn(this, args, 2).r;
    }
    throw_hook_unimpl("BiFunction.apply", klass);
}
bool McjObj::j_test(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_test) return klass->hooks->j_test(this, arg) != 0;
    if (auto fn = find_hook_trampoline(klass, "test", "(Ljava/lang/Object;)Z")) {
        McjSlot a{}; a.r = arg;
        return fn(this, &a, 1).i != 0;
    }
    throw_hook_unimpl("Predicate.test", klass);
}
void McjObj::j_accept(McjObj* arg) {
    if (klass && klass->hooks && klass->hooks->j_accept) { klass->hooks->j_accept(this, arg); return; }
    if (auto fn = find_hook_trampoline(klass, "accept", "(Ljava/lang/Object;)V")) {
        McjSlot a{}; a.r = arg;
        fn(this, &a, 1);
        return;
    }
    throw_hook_unimpl("Consumer.accept", klass);
}
void McjObj::j_biAccept(McjObj* a, McjObj* b) {
    if (klass && klass->hooks && klass->hooks->j_biAccept) { klass->hooks->j_biAccept(this, a, b); return; }
    if (auto fn = find_hook_trampoline(klass, "accept", "(Ljava/lang/Object;Ljava/lang/Object;)V")) {
        McjSlot args[2]; args[0].r = a; args[1].r = b;
        fn(this, args, 2);
        return;
    }
    throw_hook_unimpl("BiConsumer.accept", klass);
}
McjObj* McjObj::j_get() {
    if (klass && klass->hooks && klass->hooks->j_get) return klass->hooks->j_get(this);
    if (auto fn = find_hook_trampoline(klass, "get", "()Ljava/lang/Object;")) {
        return fn(this, nullptr, 0).r;
    }
    if (klass && mcj_is_assignable_from(&MCJ_CLS_java_util_concurrent_Callable, klass)) {
        if (auto fn = find_hook_trampoline(klass, "call", "()Ljava/lang/Object;")) {
            return fn(this, nullptr, 0).r;
        }
    }
    if (klass && mcj_is_assignable_from(&MCJ_CLS_java_security_PrivilegedAction, klass)) {
        if (auto fn = find_hook_trampoline(klass, "run", "()Ljava/lang/Object;")) {
            return fn(this, nullptr, 0).r;
        }
    }
    throw_hook_unimpl("Supplier.get", klass);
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
static const McjClassInfo* const kIfListIface[] = { &MCJ_CLS_java_util_SequencedCollection, &MCJ_CLS_java_util_Collection };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_List, MCJ_CID_LIST, "java/util/List", "java.util.List", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfListIface, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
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

MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ArrayList, MCJ_CID_ARRAYLIST, "java/util/ArrayList", "java.util.ArrayList", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractList, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ArrayList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedList, MCJ_CID_LINKEDLIST, "java/util/LinkedList", "java.util.LinkedList", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractSequentialList, kIfLinkedList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_LinkedList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ArrayDeque, MCJ_CID_ARRAYDEQUE, "java/util/ArrayDeque", "java.util.ArrayDeque", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractCollection, kIfArrayDeque, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ArrayDeque);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Vector, MCJ_CID_VECTOR, "java/util/Vector", "java.util.Vector", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractList, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_Vector);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Stack, MCJ_CID_STACK, "java/util/Stack", "java.util.Stack", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_Vector, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_Stack);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_PriorityQueue, MCJ_CID_PRIORITYQUEUE, "java/util/PriorityQueue", "java.util.PriorityQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_PriorityQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_HashMap, MCJ_CID_HASHMAP, "java/util/HashMap", "java.util.HashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractMap, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_HashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedHashMap, MCJ_CID_LINKEDHASHMAP, "java/util/LinkedHashMap", "java.util.LinkedHashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_HashMap, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_LinkedHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_TreeMap, MCJ_CID_TREEMAP, "java/util/TreeMap", "java.util.TreeMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractMap, kIfTreeMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_TreeMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Hashtable, MCJ_CID_HASHTABLE, "java/util/Hashtable", "java.util.Hashtable", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_Hashtable);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Properties, MCJ_CID_PROPERTIES, "java/util/Properties", "java.util.Properties", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_Hashtable, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_Properties);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_IdentityHashMap, MCJ_CID_IDENTITYHASHMAP, "java/util/IdentityHashMap", "java.util.IdentityHashMap", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractMap, kIfHashMap, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_IdentityHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_WeakHashMap, MCJ_CID_WEAKHASHMAP, "java/util/WeakHashMap", "java.util.WeakHashMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractMap, kIfHashMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_WeakHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_HashSet, MCJ_CID_HASHSET, "java/util/HashSet", "java.util.HashSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractSet, kIfHashSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_HashSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_LinkedHashSet, MCJ_CID_LINKEDHASHSET, "java/util/LinkedHashSet", "java.util.LinkedHashSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_HashSet, kIfHashSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_LinkedHashSet);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_TreeSet, MCJ_CID_TREESET, "java/util/TreeSet", "java.util.TreeSet", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_AbstractSet, kIfTreeSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_TreeSet);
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
extern const McjClassInfo MCJ_CLS_java_util_Enumeration;
static const McjClassInfo* const kIfEnumeration[] = { &MCJ_CLS_java_util_Enumeration };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_StringTokenizer, MCJ_CID_STRING_TOKENIZER, "java/util/StringTokenizer", "java.util.StringTokenizer", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfEnumeration, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_StringTokenizer);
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
static const McjClassInfo* const kIfReader[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_Readable };
static const McjClassInfo* const kIfOS[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_io_Flushable };
static const McjClassInfo* const kIfWriter[] = { &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_io_Flushable, &MCJ_CLS_java_lang_Appendable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_InputStream, MCJ_CID_INPUTSTREAM, "java/io/InputStream", "java.io.InputStream", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseable, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjInputStream), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_OutputStream, MCJ_CID_OUTPUTSTREAM, "java/io/OutputStream", "java.io.OutputStream", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfOS, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjOutputStream), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ByteArrayInputStream, MCJ_CID_BYTEARRAY_INPUTSTREAM, "java/io/ByteArrayInputStream", "java.io.ByteArrayInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjByteArrayIS), nullptr, mcj_new_ByteArrayInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_ByteArrayOutputStream, MCJ_CID_BYTEARRAY_OUTPUTSTREAM, "java/io/ByteArrayOutputStream", "java.io.ByteArrayOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjByteArrayOS), nullptr, mcj_new_ByteArrayOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileInputStream, MCJ_CID_FILE_INPUTSTREAM, "java/io/FileInputStream", "java.io.FileInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjInputStream), nullptr, mcj_new_FileInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileOutputStream, MCJ_CID_FILE_OUTPUTSTREAM, "java/io/FileOutputStream", "java.io.FileOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjOutputStream), nullptr, mcj_new_FileOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FilterInputStream, MCJ_CID_FILTER_INPUTSTREAM, "java/io/FilterInputStream", "java.io.FilterInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_FilterInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FilterOutputStream, MCJ_CID_FILTER_OUTPUTSTREAM, "java/io/FilterOutputStream", "java.io.FilterOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_OutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_FilterOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedInputStream, MCJ_CID_BUFFERED_INPUTSTREAM, "java/io/BufferedInputStream", "java.io.BufferedInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_BufferedInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_BufferedOutputStream, MCJ_CID_BUFFERED_OUTPUTSTREAM, "java/io/BufferedOutputStream", "java.io.BufferedOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_BufferedOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_DataInputStream, MCJ_CID_DATA_INPUTSTREAM, "java/io/DataInputStream", "java.io.DataInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_DataInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_DataOutputStream, MCJ_CID_DATA_OUTPUTSTREAM, "java/io/DataOutputStream", "java.io.DataOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_DataOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_PrintStream, MCJ_CID_PRINTSTREAM, "java/io/PrintStream", "java.io.PrintStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, kIfWriter, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjPrintStream), nullptr, mcj_new_PrintStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_Reader, MCJ_CID_READER, "java/io/Reader", "java.io.Reader", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfReader, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, nullptr);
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
static const McjFieldInfo kBufferFields[1] = {
    {"address", "J", 0, kMcjBufferAddressOff, nullptr},
};
const McjClassInfo MCJ_CLS_java_nio_Buffer = {
    MCJ_CID_BUFFER, "java/nio/Buffer", "java.nio.Buffer",
    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj),
    nullptr, nullptr, kBufferFields, 1, nullptr, 0, nullptr, nullptr
};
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
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentHashMap, MCJ_CID_CONCURRENT_HASHMAP, "java/util/concurrent/ConcurrentHashMap", "java.util.concurrent.ConcurrentHashMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractMap, kIfCHM, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_ConcurrentHashMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue, MCJ_CID_CONCURRENT_LINKED_QUEUE, "java/util/concurrent/ConcurrentLinkedQueue", "java.util.concurrent.ConcurrentLinkedQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ConcurrentLinkedQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CopyOnWriteArrayList, MCJ_CID_COPY_ON_WRITE_ARRAYLIST, "java/util/concurrent/CopyOnWriteArrayList", "java.util.concurrent.CopyOnWriteArrayList", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfArrayList, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_CopyOnWriteArrayList);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedBlockingQueue, MCJ_CID_LINKED_BLOCKING_QUEUE, "java/util/concurrent/LinkedBlockingQueue", "java.util.concurrent.LinkedBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_TimeUnit, MCJ_CID_TIME_UNIT, "java/util/concurrent/TimeUnit", "java.util.concurrent.TimeUnit", MCJ_ACC_PUBLIC | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Callable, MCJ_CID_CALLABLE, "java/util/concurrent/Callable", "java.util.concurrent.Callable", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Future, MCJ_CID_FUTURE, "java/util/concurrent/Future", "java.util.concurrent.Future", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfExecutor[] = { &MCJ_CLS_java_util_concurrent_Executor };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ExecutorService, MCJ_CID_EXECUTOR_SERVICE, "java/util/concurrent/ExecutorService", "java.util.concurrent.ExecutorService", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfExecutor, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Executors, MCJ_CID_EXECUTORS, "java/util/concurrent/Executors", "java.util.concurrent.Executors", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);

// Math & Zip
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_BigInteger, MCJ_CID_BIG_INTEGER, "java/math/BigInteger", "java.math.BigInteger", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_BigInteger);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_BigDecimal, MCJ_CID_BIG_DECIMAL, "java/math/BigDecimal", "java.math.BigDecimal", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Number, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjNumber), nullptr, mcj_new_BigDecimal);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_RoundingMode, MCJ_CID_ROUNDING_MODE, "java/math/RoundingMode", "java.math.RoundingMode", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_math_MathContext, MCJ_CID_MATH_CONTEXT, "java/math/MathContext", "java.math.MathContext", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_MathContext);
static const McjClassInfo* const kIfChecksum[] = { &MCJ_CLS_java_util_zip_Checksum };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_CRC32, MCJ_CID_CRC32, "java/util/zip/CRC32", "java.util.zip.CRC32", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfChecksum, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CRC32);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Adler32, MCJ_CID_ADLER32, "java/util/zip/Adler32", "java.util.zip.Adler32", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfChecksum, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Adler32);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Deflater, MCJ_CID_DEFLATER, "java/util/zip/Deflater", "java.util.zip.Deflater", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Deflater);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Inflater, MCJ_CID_INFLATER, "java/util/zip/Inflater", "java.util.zip.Inflater", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_Inflater);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_GZIPOutputStream, MCJ_CID_GZIP_OUTPUTSTREAM, "java/util/zip/GZIPOutputStream", "java.util.zip.GZIPOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_GZIPOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_GZIPInputStream, MCJ_CID_GZIP_INPUTSTREAM, "java/util/zip/GZIPInputStream", "java.util.zip.GZIPInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_GZIPInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipEntry, MCJ_CID_ZIP_ENTRY, "java/util/zip/ZipEntry", "java.util.zip.ZipEntry", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ZipEntry);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipInputStream, MCJ_CID_ZIP_INPUTSTREAM, "java/util/zip/ZipInputStream", "java.util.zip.ZipInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_ZipInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_ZipOutputStream, MCJ_CID_ZIP_OUTPUTSTREAM, "java/util/zip/ZipOutputStream", "java.util.zip.ZipOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_ZipOutputStream);

// Reflect & Invoke
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_AccessibleObject, MCJ_CID_ACCESSIBLE_OBJECT, "java/lang/reflect/AccessibleObject", "java.lang.reflect.AccessibleObject", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Field, MCJ_CID_REFLECT_FIELD, "java/lang/reflect/Field", "java.lang.reflect.Field", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_reflect_AccessibleObject, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
#ifdef MCJ_PROXY
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Proxy, MCJ_CID_REFLECT_PROXY, "java/lang/reflect/Proxy", "java.lang.reflect.Proxy", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_InvocationHandler, MCJ_CID_INVOCATION_HANDLER, "java/lang/reflect/InvocationHandler", "java.lang.reflect.InvocationHandler", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
#endif
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Method, MCJ_CID_REFLECT_METHOD, "java/lang/reflect/Method", "java.lang.reflect.Method", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_reflect_AccessibleObject, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Constructor, MCJ_CID_REFLECT_CONSTRUCTOR, "java/lang/reflect/Constructor", "java.lang.reflect.Constructor", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_reflect_AccessibleObject, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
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
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_Reference, MCJ_CID_REFERENCE, "java/lang/ref/Reference", "java.lang.ref.Reference", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRefObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_WeakReference, MCJ_CID_WEAK_REFERENCE, "java/lang/ref/WeakReference", "java.lang.ref.WeakReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRefObj), nullptr, mcj_new_WeakReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_SoftReference, MCJ_CID_SOFT_REFERENCE, "java/lang/ref/SoftReference", "java.lang.ref.SoftReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRefObj), nullptr, mcj_new_SoftReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_PhantomReference, MCJ_CID_PHANTOM_REFERENCE, "java/lang/ref/PhantomReference", "java.lang.ref.PhantomReference", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ref_Reference, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRefObj), nullptr, mcj_new_PhantomReference);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ref_ReferenceQueue, MCJ_CID_REFERENCE_QUEUE, "java/lang/ref/ReferenceQueue", "java.lang.ref.ReferenceQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ReferenceQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CyclicBarrier, MCJ_CID_CYCLIC_BARRIER, "java/util/concurrent/CyclicBarrier", "java.util.concurrent.CyclicBarrier", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_CyclicBarrier);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_BrokenBarrierException, MCJ_CID_BROKEN_BARRIER_EXCEPTION, "java/util/concurrent/BrokenBarrierException", "java.util.concurrent.BrokenBarrierException", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Exception, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjThrowable), nullptr, mcj_new_BrokenBarrierException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_PriorityBlockingQueue, MCJ_CID_PRIORITY_BLOCKING_QUEUE, "java/util/concurrent/PriorityBlockingQueue", "java.util.concurrent.PriorityBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_PriorityBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_EnumSet, MCJ_CID_ENUM_SET, "java/util/EnumSet", "java.util.EnumSet", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_AbstractSet, kIfHashSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, nullptr);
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
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ArrayBlockingQueue, MCJ_CID_ARRAY_BLOCKING_QUEUE, "java/util/concurrent/ArrayBlockingQueue", "java.util.concurrent.ArrayBlockingQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ArrayBlockingQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedBlockingDeque, MCJ_CID_LINKED_BLOCKING_DEQUE, "java/util/concurrent/LinkedBlockingDeque", "java.util.concurrent.LinkedBlockingDeque", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfDeque, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedBlockingDeque);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_LinkedTransferQueue, MCJ_CID_LINKED_TRANSFER_QUEUE, "java/util/concurrent/LinkedTransferQueue", "java.util.concurrent.LinkedTransferQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LinkedTransferQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_SynchronousQueue, MCJ_CID_SYNCHRONOUS_QUEUE, "java/util/concurrent/SynchronousQueue", "java.util.concurrent.SynchronousQueue", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractQueue, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_SynchronousQueue);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Enumeration, MCJ_CID_ENUMERATION, "java/util/Enumeration", "java.util.Enumeration", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URLDecoder, MCJ_CID_URL_DECODER, "java/net/URLDecoder", "java.net.URLDecoder", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_EnumMap, MCJ_CID_ENUM_MAP, "java/util/EnumMap", "java.util.EnumMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractMap, kIfMap, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_EnumMap);
static const McjClassInfo* const kIfList[] = { &MCJ_CLS_java_util_List, &MCJ_CLS_java_util_Collection };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractCollection, MCJ_CID_ABSTRACT_COLLECTION, "java/util/AbstractCollection", "java.util.AbstractCollection", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractList, MCJ_CID_ABSTRACT_LIST, "java/util/AbstractList", "java.util.AbstractList", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_AbstractCollection, kIfList, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractSet, MCJ_CID_ABSTRACT_SET, "java/util/AbstractSet", "java.util.AbstractSet", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_AbstractCollection, kIfSet, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_AbstractQueue, MCJ_CID_ABSTRACT_QUEUE, "java/util/AbstractQueue", "java.util.AbstractQueue", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_util_AbstractCollection, kIfQueue, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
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
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_CharArrayReader, MCJ_CID_CHAR_ARRAY_READER, "java/io/CharArrayReader", "java.io.CharArrayReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Reader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_CharArrayReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_PushbackReader, MCJ_CID_PUSHBACK_READER, "java/io/PushbackReader", "java.io.PushbackReader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Reader, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjReader), nullptr, mcj_new_PushbackReader);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_CharArrayWriter, MCJ_CID_CHAR_ARRAY_WRITER, "java/io/CharArrayWriter", "java.io.CharArrayWriter", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_Writer, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjWriter), nullptr, mcj_new_CharArrayWriter);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_RandomAccessFile, MCJ_CID_RANDOM_ACCESS_FILE, "java/io/RandomAccessFile", "java.io.RandomAccessFile", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_RandomAccessFile);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_SecurityManager, MCJ_CID_SECURITY_MANAGER, "java/lang/SecurityManager", "java.lang.SecurityManager", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URL, MCJ_CID_URL, "java/net/URL", "java.net.URL", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
static const McjClassInfo* const kIfFileChannel[] = {
    &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_AutoCloseable, &MCJ_CLS_java_nio_channels_SeekableByteChannel
};
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_FileChannel, MCJ_CID_FILE_CHANNEL, "java/nio/channels/FileChannel", "java.nio.channels.FileChannel", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfFileChannel, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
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
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ThreadPoolExecutor, MCJ_CID_THREAD_POOL_EXECUTOR, "java/util/concurrent/ThreadPoolExecutor", "java.util.concurrent.ThreadPoolExecutor", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfExecSvcPA, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjExecutorObj), nullptr, mcj_new_ThreadPoolExecutor);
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
static const McjClassInfo* const kIfCLD[] = { &MCJ_CLS_java_util_Deque, &MCJ_CLS_java_io_Serializable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentLinkedDeque, MCJ_CID_CONCURRENT_LINKED_DEQUE, "java/util/concurrent/ConcurrentLinkedDeque", "java.util.concurrent.ConcurrentLinkedDeque", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractCollection, kIfCLD, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjListBase), nullptr, mcj_new_ConcurrentLinkedDeque);
static const McjClassInfo* const kIfCSLM[] = { &MCJ_CLS_java_util_NavigableMap, &MCJ_CLS_java_util_concurrent_ConcurrentMap, &MCJ_CLS_java_lang_Cloneable, &MCJ_CLS_java_io_Serializable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentSkipListMap, MCJ_CID_CONCURRENT_SKIP_LIST_MAP, "java/util/concurrent/ConcurrentSkipListMap", "java.util.concurrent.ConcurrentSkipListMap", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractMap, kIfCSLM, 4, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjMapBase), nullptr, mcj_new_ConcurrentSkipListMap);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ConcurrentSkipListSet, MCJ_CID_CONCURRENT_SKIP_LIST_SET, "java/util/concurrent/ConcurrentSkipListSet", "java.util.concurrent.ConcurrentSkipListSet", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractSet, kIfTreeSet, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_ConcurrentSkipListSet);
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
static const McjClassInfo* const kIfDirStream[] = {
    &MCJ_CLS_java_io_Closeable, &MCJ_CLS_java_lang_AutoCloseable, &MCJ_CLS_java_lang_Iterable
};
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_net_URLClassLoader, 575, "java/net/URLClassLoader", "java.net.URLClassLoader", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_ClassLoader, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_URLClassLoader);
MCJ_DEF_EX(MCJ_CLS_java_nio_file_FileSystemNotFoundException, 576, "java/nio/file/FileSystemNotFoundException", "java.nio.file.FileSystemNotFoundException", MCJ_CLS_java_lang_RuntimeException, mcj_new_FileSystemNotFoundException);
MCJ_DEF_EX(MCJ_CLS_java_nio_file_ClosedFileSystemException, 577, "java/nio/file/ClosedFileSystemException", "java.nio.file.ClosedFileSystemException", MCJ_CLS_java_lang_IllegalStateException, mcj_new_ClosedFileSystemException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_DirectoryStream, 578, "java/nio/file/DirectoryStream", "java.nio.file.DirectoryStream", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfDirStream, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_attribute_BasicFileAttributes, 579, "java/nio/file/attribute/BasicFileAttributes", "java.nio.file.attribute.BasicFileAttributes", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet, 580, "java/util/concurrent/CopyOnWriteArraySet", "java.util.concurrent.CopyOnWriteArraySet", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_AbstractSet, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjSetBase), nullptr, mcj_new_CopyOnWriteArraySet);
static const McjClassInfo* const kIfRWSubLock[] = { &MCJ_CLS_java_util_concurrent_locks_Lock, &MCJ_CLS_java_io_Serializable };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_ReadLock, 581, "java/util/concurrent/locks/ReentrantReadWriteLock$ReadLock", "java.util.concurrent.locks.ReentrantReadWriteLock$ReadLock", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kIfRWSubLock, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_WriteLock, 582, "java/util/concurrent/locks/ReentrantReadWriteLock$WriteLock", "java.util.concurrent.locks.ReentrantReadWriteLock$WriteLock", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kIfRWSubLock, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_time_DateTimeException, 585, "java/time/DateTimeException", "java.time.DateTimeException", MCJ_CLS_java_lang_RuntimeException, mcj_new_DateTimeException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_time_LocalDateTime, 586, "java/time/LocalDateTime", "java.time.LocalDateTime", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_time_Duration, 587, "java/time/Duration", "java.time.Duration", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_jar_JarEntry, 588, "java/util/jar/JarEntry", "java.util.jar.JarEntry", MCJ_ACC_PUBLIC | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_util_zip_ZipEntry, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_JarEntry);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_jar_JarOutputStream, 589, "java/util/jar/JarOutputStream", "java.util.jar.JarOutputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_zip_ZipOutputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterOutputStream), nullptr, mcj_new_JarOutputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_Checksum, 590, "java/util/zip/Checksum", "java.util.zip.Checksum", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_zip_InflaterInputStream, 591, "java/util/zip/InflaterInputStream", "java.util.zip.InflaterInputStream", MCJ_ACC_PUBLIC, &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream), nullptr, mcj_new_InflaterInputStream);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_SequencedCollection, 592, "java/util/SequencedCollection", "java.util.SequencedCollection", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCollection, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfSequencedSet[] = { &MCJ_CLS_java_util_SequencedCollection, &MCJ_CLS_java_util_Set };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_SequencedSet, 593, "java/util/SequencedSet", "java.util.SequencedSet", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSequencedSet, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfChannel[] = { &MCJ_CLS_java_nio_channels_Channel };
static const McjClassInfo* const kIfSeekable[] = { &MCJ_CLS_java_nio_channels_ReadableByteChannel, &MCJ_CLS_java_nio_channels_WritableByteChannel };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_SeekableByteChannel, 594, "java/nio/channels/SeekableByteChannel", "java.nio.channels.SeekableByteChannel", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfSeekable, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_text_BreakIterator, 595, "java/text/BreakIterator", "java.text.BreakIterator", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT | MCJ_CLS_CLONEABLE, &MCJ_CLS_java_lang_Object, kArrayIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_io_IOError, 596, "java/io/IOError", "java.io.IOError", MCJ_CLS_java_lang_Error, mcj_new_IOError);
MCJ_DEF_EX(MCJ_CLS_java_lang_MatchException, 597, "java/lang/MatchException", "java.lang.MatchException", MCJ_CLS_java_lang_RuntimeException, mcj_new_MatchException);
MCJ_DEF_EX(MCJ_CLS_java_nio_file_DirectoryIteratorException, 598, "java/nio/file/DirectoryIteratorException", "java.nio.file.DirectoryIteratorException", MCJ_CLS_java_util_ConcurrentModificationException, mcj_new_DirectoryIteratorException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_Channels, 599, "java/nio/channels/Channels", "java.nio.channels.Channels", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_ReadableByteChannel, 600, "java/nio/channels/ReadableByteChannel", "java.nio.channels.ReadableByteChannel", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfChannel, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_WritableByteChannel, 601, "java/nio/channels/WritableByteChannel", "java.nio.channels.WritableByteChannel", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfChannel, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_channels_Channel, 602, "java/nio/channels/Channel", "java.nio.channels.Channel", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfCloseablePA, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Runtime_Version, 603, "java/lang/Runtime$Version", "java.lang.Runtime$Version", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_nio_file_attribute_FileTime, 604, "java/nio/file/attribute/FileTime", "java.nio.file.attribute.FileTime", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kCmpSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
static const McjClassInfo* const kProviderIfaces[] = {&MCJ_CLS_java_util_function_Supplier};
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_ServiceLoader_Provider, 605, "java/util/ServiceLoader$Provider", "java.util.ServiceLoader$Provider", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, kProviderIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_reflect_Parameter, 606, "java/lang/reflect/Parameter", "java.lang.reflect.Parameter", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FileDescriptor, MCJ_CID_FILE_DESCRIPTOR, "java/io/FileDescriptor", "java.io.FileDescriptor", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_FileDescriptor);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Thread_State, MCJ_CID_THREAD_STATE, "java/lang/Thread$State", "java.lang.Thread$State", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_Thread_UncaughtExceptionHandler, MCJ_CID_THREAD_UNCAUGHT_EXCEPTION_HANDLER, "java/lang/Thread$UncaughtExceptionHandler", "java.lang.Thread$UncaughtExceptionHandler", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kUncaughtHandlerIfaces[] = {&MCJ_CLS_java_lang_Thread_UncaughtExceptionHandler};
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_lang_ThreadGroup, MCJ_CID_THREAD_GROUP, "java/lang/ThreadGroup", "java.lang.ThreadGroup", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kUncaughtHandlerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_ThreadGroup);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_KeyStore_LoadStoreParameter, MCJ_CID_KEY_STORE_LOAD_STORE_PARAMETER, "java/security/KeyStore$LoadStoreParameter", "java.security.KeyStore$LoadStoreParameter", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEF_EX(MCJ_CLS_java_io_SyncFailedException, MCJ_CID_SYNC_FAILED_EXCEPTION, "java/io/SyncFailedException", "java.io.SyncFailedException", MCJ_CLS_java_io_IOException, mcj_new_SyncFailedException);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_Locale_Builder, MCJ_CID_LOCALE_BUILDER, "java/util/Locale$Builder", "java.util.Locale$Builder", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_LocaleBuilder);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicIntegerFieldUpdater, MCJ_CID_ATOMIC_INTEGER_FIELD_UPDATER, "java/util/concurrent/atomic/AtomicIntegerFieldUpdater", "java.util.concurrent.atomic.AtomicIntegerFieldUpdater", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicLongFieldUpdater, MCJ_CID_ATOMIC_LONG_FIELD_UPDATER, "java/util/concurrent/atomic/AtomicLongFieldUpdater", "java.util.concurrent.atomic.AtomicLongFieldUpdater", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_atomic_AtomicReferenceFieldUpdater, MCJ_CID_ATOMIC_REFERENCE_FIELD_UPDATER, "java/util/concurrent/atomic/AtomicReferenceFieldUpdater", "java.util.concurrent.atomic.AtomicReferenceFieldUpdater", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_ThreadFactory, MCJ_CID_THREAD_FACTORY, "java/util/concurrent/ThreadFactory", "java.util.concurrent.ThreadFactory", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_text_DecimalFormatSymbols, MCJ_CID_DECIMAL_FORMAT_SYMBOLS, "java/text/DecimalFormatSymbols", "java.text.DecimalFormatSymbols", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kArrayIfaces, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, mcj_new_DecimalFormatSymbols);
// Leave new_fn null on security classes so mcj_rt_core.o does not pull mcj_rt_security.o into non-crypto binaries.
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_SecureRandom, MCJ_CID_SECURE_RANDOM, "java/security/SecureRandom", "java.security.SecureRandom", MCJ_ACC_PUBLIC, &MCJ_CLS_java_util_Random, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjRandom), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_KeyPair, MCJ_CID_KEY_PAIR, "java/security/KeyPair", "java.security.KeyPair", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL, &MCJ_CLS_java_lang_Object, kSerIfaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_security_KeyPairGenerator, MCJ_CID_KEY_PAIR_GENERATOR, "java/security/KeyPairGenerator", "java.security.KeyPairGenerator", MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_Executor, MCJ_CID_EXECUTOR, "java/util/concurrent/Executor", "java.util.concurrent.Executor", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfRunnableFuture[] = { &MCJ_CLS_java_lang_Runnable, &MCJ_CLS_java_util_concurrent_Future };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_RunnableFuture, MCJ_CID_RUNNABLE_FUTURE, "java/util/concurrent/RunnableFuture", "java.util.concurrent.RunnableFuture", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, kIfRunnableFuture, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
static const McjClassInfo* const kIfFutureTask[] = { &MCJ_CLS_java_util_concurrent_RunnableFuture, &MCJ_CLS_java_lang_Runnable, &MCJ_CLS_java_util_concurrent_Future };
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_util_concurrent_FutureTask, MCJ_CID_FUTURE_TASK, "java/util/concurrent/FutureTask", "java.util.concurrent.FutureTask", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kIfFutureTask, 3, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFutureTaskObj), nullptr, mcj_new_FutureTask);
MCJ_DEFINE_CLASS_INFO(MCJ_CLS_java_io_FilenameFilter, MCJ_CID_FILENAME_FILTER, "java/io/FilenameFilter", "java.io.FilenameFilter", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr);
#undef MCJ_DEF_EX

#undef MCJ_DEFINE_CLASS_INFO

// ===========================================================================
// 7. Class Registry, Array Type Interning & JVMS Type Assignability
// ===========================================================================
namespace {

#ifdef MCJ_PLUGIN_HOST
extern "C" int32_t mcj_host_class_limit();
#endif
struct ClassRegistry {
    std::mutex mu;
    std::unordered_map<std::string, const McjClassInfo*> by_internal;
    std::unordered_map<std::string, const McjClassInfo*> by_dot;
    std::unordered_map<const McjClassInfo*, const McjClassInfo*> array_of;
#ifdef MCJ_PLUGIN_HOST
    // Allocate stubs, array mirrors and plugins from one disjoint range.
    std::atomic<int32_t> dynamic_cid{mcj_host_class_limit()};
#else
    std::atomic<int32_t> dynamic_cid{900000};
#endif
    std::atomic<uint64_t> gen{1};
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
#ifdef MCJ_PROXY
            &MCJ_CLS_java_lang_reflect_Proxy, &MCJ_CLS_java_lang_reflect_InvocationHandler,
#endif
            &MCJ_CLS_java_lang_reflect_AccessibleObject,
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
            &MCJ_CLS_java_io_CharArrayReader, &MCJ_CLS_java_io_PushbackReader, &MCJ_CLS_java_io_CharArrayWriter,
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
            &MCJ_CLS_java_net_URLClassLoader,
            &MCJ_CLS_java_nio_file_FileSystemNotFoundException,
            &MCJ_CLS_java_nio_file_ClosedFileSystemException,
            &MCJ_CLS_java_nio_file_DirectoryStream,
            &MCJ_CLS_java_nio_file_attribute_BasicFileAttributes,
            &MCJ_CLS_java_util_concurrent_CopyOnWriteArraySet,
            &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_ReadLock,
            &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_WriteLock,
            &MCJ_CLS_java_time_DateTimeException,
            &MCJ_CLS_java_time_LocalDateTime,
            &MCJ_CLS_java_time_Duration,
            &MCJ_CLS_java_util_jar_JarEntry,
            &MCJ_CLS_java_util_jar_JarOutputStream,
            &MCJ_CLS_java_util_zip_Checksum,
            &MCJ_CLS_java_util_zip_InflaterInputStream,
            &MCJ_CLS_java_util_SequencedCollection,
            &MCJ_CLS_java_util_SequencedSet,
            &MCJ_CLS_java_nio_channels_SeekableByteChannel,
            &MCJ_CLS_java_text_BreakIterator,
            &MCJ_CLS_java_io_IOError,
            &MCJ_CLS_java_lang_MatchException,
            &MCJ_CLS_java_nio_file_DirectoryIteratorException,
            &MCJ_CLS_java_nio_channels_Channels,
            &MCJ_CLS_java_nio_channels_ReadableByteChannel,
            &MCJ_CLS_java_nio_channels_WritableByteChannel,
            &MCJ_CLS_java_nio_channels_Channel,
            &MCJ_CLS_java_lang_Runtime_Version,
            &MCJ_CLS_java_nio_file_attribute_FileTime,
            &MCJ_CLS_java_util_ServiceLoader_Provider,
            &MCJ_CLS_java_lang_reflect_Parameter,
            // cls_ids 607..619 defined in mcj_rt_jdk_stubs.cpp
            &MCJ_CLS_java_lang_Module,
            &MCJ_CLS_java_util_ResourceBundle,
            &MCJ_CLS_java_util_ListResourceBundle,
            &MCJ_CLS_java_util_PropertyResourceBundle,
            &MCJ_CLS_java_util_MissingResourceException,
            &MCJ_CLS_sun_security_util_Debug,
            &MCJ_CLS_java_lang_module_ModuleFinder,
            &MCJ_CLS_java_util_TimeZone,
            &MCJ_CLS_jdk_internal_misc_VM,
            &MCJ_CLS_jdk_internal_misc_CDS,
            &MCJ_CLS_jdk_internal_loader_BootLoader,
            &MCJ_CLS_java_net_InetAddress,
            &MCJ_CLS_java_net_UnknownHostException,
            // cls_ids 620..634 defined in mcj_rt_unsafe.cpp and mcj_rt_io.cpp
            &MCJ_CLS_java_lang_invoke_VarHandle,
            &MCJ_CLS_java_lang_StackWalker,
            &MCJ_CLS_java_lang_StackWalker_Option,
            &MCJ_CLS_java_lang_StackWalker_StackFrame,
            &MCJ_CLS_java_lang_StackWalker_ExtendedOption,
            &MCJ_CLS_java_security_Permission,
            &MCJ_CLS_java_io_FilePermission,
            &MCJ_CLS_java_util_concurrent_ThreadLocalRandom,
            &MCJ_CLS_java_util_concurrent_locks_LockSupport,
            &MCJ_CLS_java_nio_file_spi_FileSystemProvider,
            &MCJ_CLS_sun_nio_fs_DefaultFileSystemProvider,
            &MCJ_CLS_jdk_internal_misc_UnsafeConstants,
            &MCJ_CLS_javax_tools_ToolProvider,
            &MCJ_CLS_java_util_jar_JarFile,
            &MCJ_CLS_java_lang_reflect_TypeVariable,
            // cls_ids 635..637 defined in mcj_rt_io.cpp
            &MCJ_CLS_java_net_URLConnection,
            &MCJ_CLS_java_net_HttpURLConnection,
            &MCJ_CLS_java_lang_Readable,
            // cls_ids 650..654
            &MCJ_CLS_java_io_FileDescriptor,
            &MCJ_CLS_java_lang_Thread_State,
            &MCJ_CLS_java_lang_Thread_UncaughtExceptionHandler,
            &MCJ_CLS_java_security_KeyStore_LoadStoreParameter,
            &MCJ_CLS_java_io_SyncFailedException,
            // cls_ids 655..659
            &MCJ_CLS_java_util_Locale_Builder,
            &MCJ_CLS_java_util_concurrent_atomic_AtomicIntegerFieldUpdater,
            &MCJ_CLS_java_util_concurrent_atomic_AtomicLongFieldUpdater,
            &MCJ_CLS_java_util_concurrent_atomic_AtomicReferenceFieldUpdater,
            &MCJ_CLS_java_util_concurrent_ThreadFactory,
            // cls_ids 661..665
            &MCJ_CLS_java_text_DecimalFormatSymbols,
            &MCJ_CLS_java_security_SecureRandom,
            &MCJ_CLS_java_security_KeyPair,
            &MCJ_CLS_java_security_KeyPairGenerator,
            &MCJ_CLS_java_util_concurrent_Executor,
            // cls_ids 666..668
            &MCJ_CLS_java_util_concurrent_RunnableFuture,
            &MCJ_CLS_java_util_concurrent_FutureTask,
            &MCJ_CLS_java_io_FilenameFilter,
            &MCJ_CLS_java_lang_ThreadGroup,
        };
        for (const McjClassInfo* ci : builtins) reg(ci);
    }
};

ClassRegistry& class_registry() {
    static auto* r = new ClassRegistry();
    return *r;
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

#ifdef MCJ_PLUGIN_HOST
extern "C" void mcjc_register_dynamic_class(McjClassInfo* ci) {
    ci->cls_id = class_registry().dynamic_cid.fetch_add(1, std::memory_order_relaxed);
    mcj_register_class(ci);
}
#endif

void mcj_register_class(const McjClassInfo* ci) {
    if (!ci) return;
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    bool replaced = false;
    if (ci->name) {
        auto [it, ins] = reg.by_internal.emplace(ci->name, ci);
        if (!ins && it->second != ci) {
            it->second = ci;
            replaced = true;
        }
    }
    if (ci->dot_name) {
        auto [it, ins] = reg.by_dot.emplace(ci->dot_name, ci);
        if (!ins && it->second != ci) {
            it->second = ci;
            replaced = true;
        }
    }
    if (replaced) reg.gen.fetch_add(1, std::memory_order_release);
}

namespace {
struct ArrClassCacheEntry {
    const McjClassInfo* comp;
    const McjClassInfo* arr;
};
constexpr size_t kArrClassCacheMask = 127u;
thread_local ArrClassCacheEntry g_mcj_arr_cls_cache[kArrClassCacheMask + 1u];
} // namespace

[[gnu::noinline]] static const McjClassInfo* mcj_array_class_slow(const McjClassInfo* comp) {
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

const McjClassInfo* mcj_array_class(const McjClassInfo* comp) {
    if (!comp) comp = &MCJ_CLS_java_lang_Object;
    size_t h = reinterpret_cast<uintptr_t>(comp);
    h = (h >> 4) ^ (h >> 11);
    auto& e = g_mcj_arr_cls_cache[h & kArrClassCacheMask];
    if (__builtin_expect(e.comp == comp, 1)) return e.arr;
    const McjClassInfo* arr = mcj_array_class_slow(comp);
    e.comp = comp;
    e.arr = arr;
    return arr;
}

namespace {
struct FindClassCacheEntry {
    uint64_t hash;
    uint64_t gen;
    const McjClassInfo* ci;
};
constexpr size_t kFindClassCacheMask = 127u;
thread_local FindClassCacheEntry g_mcj_find_cls_cache[kFindClassCacheMask + 1u];

inline uint64_t fnv1a_cstr(const char* s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (const auto* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}
} // namespace

const McjClassInfo* mcj_find_class_info_exact(const char* name);

[[gnu::noinline]] static const McjClassInfo* mcj_find_class_info_exact_slow(const char* name, uint64_t& out_gen) {
    if (name[0] == '[') {
        uint64_t pre_gen = class_registry().gen.load(std::memory_order_acquire);
        std::string sub(name + 1);
        const McjClassInfo* comp = nullptr;
        if (sub.size() == 1) {
            comp = mcj_find_class_info_exact(sub.c_str());
        } else if (sub[0] == '[') {
            comp = mcj_find_class_info_exact(sub.c_str());
        } else if (sub.size() >= 3 && sub.front() == 'L' && sub.back() == ';') {
            std::string inner = sub.substr(1, sub.size() - 2);
            comp = mcj_find_class_info_exact(inner.c_str());
        }
        out_gen = pre_gen;
        return comp ? mcj_array_class(comp) : nullptr;
    }
    std::string s(name);
    auto& reg = class_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.init_builtins_locked();
    out_gen = reg.gen.load(std::memory_order_relaxed);
    auto it = reg.by_internal.find(s);
    if (it != reg.by_internal.end()) return it->second;
    auto it2 = reg.by_dot.find(s);
    if (it2 != reg.by_dot.end()) return it2->second;
    std::string in = dot_to_internal(s);
    auto it3 = reg.by_internal.find(in);
    if (it3 != reg.by_internal.end()) return it3->second;
    return nullptr;
}

const McjClassInfo* mcj_find_class_info_exact(const char* name) {
    if (!name || !*name) return nullptr;
    uint64_t h = fnv1a_cstr(name);
    uint64_t cur_gen = class_registry().gen.load(std::memory_order_acquire);
    auto& e = g_mcj_find_cls_cache[h & kFindClassCacheMask];
    if (__builtin_expect(e.hash == h && e.gen == cur_gen && e.ci != nullptr, 1)) {
        if ((e.ci->name && std::strcmp(e.ci->name, name) == 0) ||
            (e.ci->dot_name && std::strcmp(e.ci->dot_name, name) == 0)) {
            return e.ci;
        }
    }
    uint64_t hit_gen = 0;
    const McjClassInfo* ci = mcj_find_class_info_exact_slow(name, hit_gen);
    if (ci != nullptr) {
        e.hash = h;
        e.gen = hit_gen;
        e.ci = ci;
    }
    return ci;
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
                                         const McjClassInfo** seen, uint32_t& seen_n, uint32_t seen_cap) noexcept {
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

namespace {

constexpr uint32_t kAssignCacheBits = 12u;
constexpr uint32_t kAssignCacheSize = 1u << kAssignCacheBits; // 4096 * 8 B = 32 KiB
thread_local uint64_t g_mcj_assign_cache[kAssignCacheSize];

[[gnu::always_inline]] inline uint32_t assign_cache_slot(uint32_t us, uint32_t ut) noexcept {
    return ((us * 2654435761u) ^ (ut * 2246822519u)) >> (32u - kAssignCacheBits);
}

[[gnu::always_inline]] inline uint64_t assign_cache_key(uint32_t us, uint32_t ut) noexcept {
    return (static_cast<uint64_t>(us) << 32) | (static_cast<uint64_t>(ut) << 1);
}

// Reference array classes carry MCJ_ACC_FINAL (per JLS/reflection) yet remain covariant,
// so only reject non-array final classes (and only after checking src->cls_id == target->cls_id).
[[gnu::always_inline]] inline bool is_non_array_final(const McjClassInfo* ci) noexcept {
    return (ci->flags & (MCJ_ACC_FINAL | MCJ_CLS_ARRAY)) == MCJ_ACC_FINAL;
}

[[gnu::noinline, gnu::cold]] bool is_builtin_time_jmod_iface(const McjClassInfo* src,
                                                             const McjClassInfo* target) noexcept {
    if (!target->name) return false;
    if (src == &MCJ_CLS_java_time_Instant || src == &MCJ_CLS_java_time_LocalDateTime) {
        if (std::strcmp(target->name, "java/time/temporal/TemporalAccessor") == 0 ||
            std::strcmp(target->name, "java/time/temporal/Temporal") == 0 ||
            std::strcmp(target->name, "java/time/temporal/TemporalAdjuster") == 0) return true;
        if (src == &MCJ_CLS_java_time_LocalDateTime &&
            std::strcmp(target->name, "java/time/chrono/ChronoLocalDateTime") == 0) return true;
    } else if (src == &MCJ_CLS_java_time_Duration) {
        if (std::strcmp(target->name, "java/time/temporal/TemporalAmount") == 0) return true;
    }
    return false;
}

[[gnu::noinline, gnu::cold]] bool mcj_is_assignable_slow(const McjClassInfo* target, const McjClassInfo* src) noexcept {
    // Primitives are only assignable to themselves (handled on the fast path).
    if (target->prim_kind != MCJ_PRIM_REF || src->prim_kind != MCJ_PRIM_REF) return false;
    int32_t scid = src->cls_id;
    int32_t tcid = target->cls_id;
    bool res = false;
    if (src->array_dims > 0) {
        if (tcid == MCJ_CID_CLONEABLE || tcid == MCJ_CID_SERIALIZABLE) {
            res = true;
        } else if (target->array_dims > 0) {
            const McjClassInfo* sc = src->component_type;
            const McjClassInfo* tc = target->component_type;
            if (sc && tc) {
                if (sc->prim_kind != MCJ_PRIM_REF || tc->prim_kind != MCJ_PRIM_REF) {
                    res = (sc == tc || sc->cls_id == tc->cls_id);
                } else {
                    res = mcj_is_assignable_from(tc, sc);
                }
            }
        }
    } else if (target->array_dims == 0) {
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
        if (!res && (target->flags & MCJ_ACC_INTERFACE) != 0 &&
            (src == &MCJ_CLS_java_time_Instant ||
             src == &MCJ_CLS_java_time_LocalDateTime ||
             src == &MCJ_CLS_java_time_Duration)) {
            res = is_builtin_time_jmod_iface(src, target);
        }
    }
    if (scid > 0 && tcid > 0) {
        uint32_t us = static_cast<uint32_t>(scid);
        uint32_t ut = static_cast<uint32_t>(tcid);
        g_mcj_assign_cache[assign_cache_slot(us, ut)] = assign_cache_key(us, ut) | (res ? 1ULL : 0ULL);
    }
    return res;
}

[[gnu::always_inline]] inline bool mcj_is_assignable_ref_fast(const McjClassInfo* target,
                                                              const McjClassInfo* src) noexcept {
    if (__builtin_expect(src == target, 1)) return true;
    if (__builtin_expect(src->super_class == target, 0)) return true;
    int32_t tcid = target->cls_id;
    int32_t scid = src->cls_id;
    if (__builtin_expect(scid == tcid, 0)) return true;
    if (__builtin_expect(tcid == MCJ_CID_OBJECT, 0)) return true;
    if (__builtin_expect(is_non_array_final(target), 0)) return false;
    if (__builtin_expect((scid > 0) & (tcid > 0), 1)) {
        uint32_t us = static_cast<uint32_t>(scid);
        uint32_t ut = static_cast<uint32_t>(tcid);
        uint64_t entry = g_mcj_assign_cache[assign_cache_slot(us, ut)];
        if (__builtin_expect((entry & ~1ULL) == assign_cache_key(us, ut), 1)) return (entry & 1ULL) != 0ULL;
    }
    return mcj_is_assignable_slow(target, src);
}

[[gnu::noinline, gnu::cold]] int32_t mcj_instanceof_slow(const McjClassInfo* target,
                                                         const McjClassInfo* src) noexcept {
    return mcj_is_assignable_slow(target, src) ? 1 : 0;
}

[[gnu::noinline, gnu::cold]] McjObj* mcj_checkcast_slow(McjObj* obj, const McjClassInfo* target) {
    const McjClassInfo* src = obj->klass;
    if (!is_non_array_final(target) && mcj_is_assignable_slow(target, src)) return obj;
    mcj_throw_class_cast(src, target);
}

[[gnu::noinline, gnu::cold]] McjClass* mcj_get_class_obj_slow(const McjClassInfo* ci) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (!ci->java_class_obj) {
        auto* c = new McjClass(ci);
        mcj_gc_pin_object(c);
        ci->java_class_obj = c;
    }
    return ci->java_class_obj;
}

} // namespace

bool mcj_is_assignable_from(const McjClassInfo* target, const McjClassInfo* src) {
    if (__builtin_expect(!target || !src, 0)) return false;
    if (__builtin_expect(target == src || target->cls_id == src->cls_id, 1)) return true;
    if (__builtin_expect((target->prim_kind != MCJ_PRIM_REF) | (src->prim_kind != MCJ_PRIM_REF), 0)) return false;
    return mcj_is_assignable_ref_fast(target, src);
}

int32_t mcj_instanceof(McjObj* obj, const McjClassInfo* target) {
    if (__builtin_expect(!obj, 0)) return 0;
    const McjClassInfo* src = obj->klass;
    // Live McjObj::klass is non-null, so target == nullptr misses src == target.
    if (__builtin_expect(src == target, 1)) return 1;
    if (__builtin_expect(!target, 0)) return 0;
    if (__builtin_expect(src->super_class == target, 0)) return 1;
    int32_t tcid = target->cls_id;
    int32_t scid = src->cls_id;
    if (__builtin_expect(scid == tcid, 0)) return 1;
    if (__builtin_expect(tcid == MCJ_CID_OBJECT, 0)) return 1;
    if (__builtin_expect(is_non_array_final(target), 0)) return 0;
    if (__builtin_expect((scid > 0) & (tcid > 0), 1)) {
        uint32_t us = static_cast<uint32_t>(scid);
        uint32_t ut = static_cast<uint32_t>(tcid);
        uint64_t entry = g_mcj_assign_cache[assign_cache_slot(us, ut)];
        if (__builtin_expect((entry & ~1ULL) == assign_cache_key(us, ut), 1)) {
            return static_cast<int32_t>(entry & 1ULL);
        }
    }
    return mcj_instanceof_slow(target, src);
}

McjObj* mcj_checkcast(McjObj* obj, const McjClassInfo* target) {
    if (__builtin_expect(!obj, 0)) return nullptr;
    const McjClassInfo* src = obj->klass;
    // Live McjObj::klass is non-null, so target == nullptr misses src == target.
    if (__builtin_expect(src == target, 1)) return obj;
    if (__builtin_expect(!target, 0)) return obj;
    if (__builtin_expect(src->super_class == target, 0)) return obj;
    int32_t tcid = target->cls_id;
    int32_t scid = src->cls_id;
    if (__builtin_expect(scid == tcid, 0)) return obj;
    if (__builtin_expect(tcid == MCJ_CID_OBJECT, 0)) return obj;
    if (__builtin_expect((scid > 0) & (tcid > 0), 1)) {
        uint32_t us = static_cast<uint32_t>(scid);
        uint32_t ut = static_cast<uint32_t>(tcid);
        if (__builtin_expect(g_mcj_assign_cache[assign_cache_slot(us, ut)] ==
                                 (assign_cache_key(us, ut) | 1ULL),
                             1)) {
            return obj;
        }
    }
    return mcj_checkcast_slow(obj, target);
}

McjClass* mcj_get_class_obj(const McjClassInfo* ci) {
    if (__builtin_expect(!ci, 0)) ci = &MCJ_CLS_java_lang_Object;
    if (__builtin_expect(ci->java_class_obj != nullptr, 1)) return ci->java_class_obj;
    return mcj_get_class_obj_slow(ci);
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
    if (!tl_stack_top) {
        capture_unwind_stack_trace(stack_trace);
        return;
    }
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
MCJ_PA_EX_FAC(FileSystemNotFoundException, MCJ_CLS_java_nio_file_FileSystemNotFoundException)
MCJ_PA_EX_FAC(ClosedFileSystemException, MCJ_CLS_java_nio_file_ClosedFileSystemException)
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
struct McjRefQueueObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<McjObj*> items;
    McjRefQueueObj() : McjObj(&MCJ_CLS_java_lang_ref_ReferenceQueue) {}
    void mcj_trace(McjGcVisitor& v) override {
        for (McjObj* r : items) v.visit(r);
    }
};

bool ref_enqueue_locked(McjRefQueueObj* q, McjRefObj* r, uint8_t expected_state) {
    uint8_t exp = expected_state;
    if (!r->state.compare_exchange_strong(exp, McjRefObj::STATE_ENQUEUED,
                                          std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
        return false;
    }
    try {
        McjGcDeferGuard _gd;
        q->items.push_back(r);
    } catch (...) {
        r->state.store(expected_state, std::memory_order_release);
        throw;
    }
    return true;
}

#if MCJ_GC_MODE != 0
void gc_enqueue_pending_refs(McjObj* const* refs, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        auto* r = static_cast<McjRefObj*>(refs[i]);
        auto* q = static_cast<McjRefQueueObj*>(r->queue);
        if (!q) {
            r->state.store(McjRefObj::STATE_DEQUEUED, std::memory_order_release);
            continue;
        }
        bool pushed = false;
        {
            std::unique_lock<std::mutex> lk(q->mu);
            pushed = ref_enqueue_locked(q, r, McjRefObj::STATE_PENDING);
        }
        if (pushed) q->cv.notify_all();
    }
}
#endif
} // namespace

McjObj* mcj_new_WeakReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_WeakReference); }
McjObj* mcj_new_SoftReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_SoftReference); }
McjObj* mcj_new_PhantomReference() { return mcj_alloc<McjRefObj>(&MCJ_CLS_java_lang_ref_PhantomReference); }
McjObj* mcj_new_ReferenceQueue() { return mcj_alloc<McjRefQueueObj>(); }
void rt_Reference_init_O(McjObj* self, McjObj* referent) {
    static_cast<McjRefObj*>(mcj_check_null(self))->referent.store(referent, std::memory_order_release);
}
void rt_Reference_init_OQ(McjObj* self, McjObj* referent, McjObj* queue) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    r->queue = queue;
    r->referent.store(referent, std::memory_order_release);
}
McjObj* rt_Reference_get(McjObj* self) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    if (r->kind == McjRefObj::KIND_PHANTOM) return nullptr;
    return r->referent.load(std::memory_order_acquire);
}
void rt_Reference_clear(McjObj* self) {
    static_cast<McjRefObj*>(mcj_check_null(self))->referent.store(nullptr, std::memory_order_release);
}
int32_t rt_Reference_enqueue(McjObj* self) {
    auto* r = static_cast<McjRefObj*>(mcj_check_null(self));
    McjGcKeep _kr(r);
    r->referent.store(nullptr, std::memory_order_release);
    auto* q = static_cast<McjRefQueueObj*>(r->queue);
    if (!q) return 0;
    McjGcKeep _kq(q);
    bool pushed = false;
    {
        std::unique_lock<std::mutex> lk(q->mu);
        pushed = ref_enqueue_locked(q, r, McjRefObj::STATE_ACTIVE);
    }
    if (pushed) q->cv.notify_all();
    return pushed ? 1 : 0;
}
int32_t rt_Reference_isEnqueued(McjObj* self) {
    auto st = static_cast<McjRefObj*>(mcj_check_null(self))->state.load(std::memory_order_acquire);
    return st == McjRefObj::STATE_ENQUEUED ? 1 : 0;
}
int32_t rt_Reference_refersTo(McjObj* self, McjObj* obj) {
    return static_cast<McjRefObj*>(mcj_check_null(self))->referent.load(std::memory_order_acquire) == obj ? 1 : 0;
}
void rt_Reference_reachabilityFence(McjObj* ref) {
    volatile McjObj* volatile sink = ref;
    (void)sink;
}
void rt_ReferenceQueue_init(McjObj* self) { mcj_check_null(self); }
McjObj* rt_ReferenceQueue_poll(McjObj* self) {
    auto* q = static_cast<McjRefQueueObj*>(mcj_check_null(self));
    McjGcKeep _kq(q);
    McjObj* popped = nullptr;
    std::unique_lock<std::mutex> lk(q->mu);
    if (!q->items.empty()) {
        popped = q->items.front();
        {
            McjGcDeferGuard _gd;
            q->items.pop_front();
        }
        static_cast<McjRefObj*>(popped)->state.store(McjRefObj::STATE_DEQUEUED, std::memory_order_release);
    }
    McjGcKeep _kp(popped);
    lk.unlock();
    return popped;
}
McjObj* rt_ReferenceQueue_remove_J(McjObj* self, int64_t timeout) {
    auto* q = static_cast<McjRefQueueObj*>(mcj_check_null(self));
    McjGcKeep _kq(q);
    if (timeout < 0) mcj_throw_iae("Negative timeout value");
    std::unique_lock<std::mutex> lk(q->mu);
    if (q->items.empty()) {
        if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
            lk.unlock();
            mcj_throw_interrupted();
        }
        mcj_rt_internal::thread_set_waiting_cv(&q->cv);
        auto pred = [&]() {
            return !q->items.empty() || mcj_rt_internal::thread_is_interrupted();
        };
        if (timeout == 0) {
            q->cv.wait(lk, pred);
        } else {
            auto now = std::chrono::steady_clock::now();
            auto max_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::time_point::max() - now)
                              .count();
            if (timeout >= max_ms) {
                q->cv.wait(lk, pred);
            } else {
                q->cv.wait_until(lk, now + std::chrono::milliseconds(timeout), pred);
            }
        }
        mcj_rt_internal::thread_set_waiting_cv(nullptr);
        if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
            lk.unlock();
            mcj_throw_interrupted();
        }
    }
    McjObj* popped = nullptr;
    if (!q->items.empty()) {
        popped = q->items.front();
        {
            McjGcDeferGuard _gd;
            q->items.pop_front();
        }
        static_cast<McjRefObj*>(popped)->state.store(McjRefObj::STATE_DEQUEUED, std::memory_order_release);
    }
    McjGcKeep _kp(popped);
    lk.unlock();
    return popped;
}
McjObj* rt_ReferenceQueue_remove(McjObj* self) {
    return rt_ReferenceQueue_remove_J(self, 0);
}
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
MCJ_EX_FACTORY(SyncFailedException, MCJ_CLS_java_io_SyncFailedException)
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
MCJ_EX_FACTORY(DateTimeException, MCJ_CLS_java_time_DateTimeException)
MCJ_EX_FACTORY(IOError, MCJ_CLS_java_io_IOError)
MCJ_EX_FACTORY(MatchException, MCJ_CLS_java_lang_MatchException)
MCJ_EX_FACTORY(DirectoryIteratorException, MCJ_CLS_java_nio_file_DirectoryIteratorException)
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
    { McjGcDeferGuard _gd; t->suppressed.push_back(ex); }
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
#ifdef _WIN32
    props["file.separator"] = "\\";
    props["path.separator"] = ";";
    props["line.separator"] = "\r\n";
    props["file.encoding"] = "UTF-8";
    props["native.encoding"] = "UTF-8";
    props["sun.jnu.encoding"] = "UTF-8";
    props["os.name"] = "Windows";
#if defined(__aarch64__) || defined(_M_ARM64)
    props["os.arch"] = "aarch64";
#else
    props["os.arch"] = "amd64";
#endif
    props["os.version"] = "10.0";
#else
    props["file.separator"] = "/";
    props["path.separator"] = ":";
    props["line.separator"] = "\n";
    props["file.encoding"] = "UTF-8";
    props["native.encoding"] = "UTF-8";
    props["sun.jnu.encoding"] = "UTF-8";
    props["os.name"] = "Linux";
#if defined(__aarch64__)
    props["os.arch"] = "aarch64";
#else
    props["os.arch"] = "amd64";
#endif
    props["os.version"] = "6.0";
#endif
    props["java.version"] = "21";
    props["java.specification.version"] = "21";
    props["java.vm.name"] = "mcj-aot";
    props["java.vendor"] = "mcj";
#ifdef _WIN32
    {
        const char* tmp = std::getenv("TEMP");
        if (!tmp || !*tmp) tmp = std::getenv("TMP");
        if (tmp && *tmp) {
            props["java.io.tmpdir"] = tmp;
        } else {
            char tbuf[MAX_PATH + 2];
            DWORD tn = ::GetTempPathA(sizeof(tbuf), tbuf);
            if (tn > 0 && tn < sizeof(tbuf)) props["java.io.tmpdir"] = std::string(tbuf, tn);
            else props["java.io.tmpdir"] = ".";
        }
        if (const char* h = std::getenv("USERPROFILE"); h && *h) props["user.home"] = h;
        else props["user.home"] = props["java.io.tmpdir"];
        if (const char* u = std::getenv("USERNAME"); u && *u) props["user.name"] = u;
        else props["user.name"] = "user";
    }
#else
    props["java.io.tmpdir"] = "/tmp";
    if (const char* h = std::getenv("HOME")) props["user.home"] = h;
    else props["user.home"] = "/tmp";
    if (const char* u = std::getenv("USER")) props["user.name"] = u;
    else props["user.name"] = "user";
#endif
    if (const char* jh = std::getenv("JAVA_HOME"); jh && *jh) {
        props["java.home"] = jh;
        std::string rel = std::string(jh) + "/release";
        if (FILE* fp = std::fopen(rel.c_str(), "r")) {
            char buf[256];
            bool at_line_start = true;
            while (std::fgets(buf, sizeof(buf), fp)) {
                size_t len = std::strlen(buf);
                bool is_start = at_line_start;
                at_line_start = (len > 0 && buf[len - 1] == '\n');
                constexpr const char kKey[] = "JAVA_VERSION=";
                if (!is_start || std::strncmp(buf, kKey, sizeof(kKey) - 1) != 0) continue;
                std::string_view v(buf + sizeof(kKey) - 1, len - (sizeof(kKey) - 1));
                while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ' || v.back() == '\t')) {
                    v.remove_suffix(1);
                }
                if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
                    v.remove_prefix(1);
                    v.remove_suffix(1);
                }
                if (!v.empty() && std::isdigit(static_cast<unsigned char>(v.front()))) {
                    std::string vs(v);
                    size_t sep = vs.find_first_of(".-+");
                    props["java.version"] = vs;
                    props["java.specification.version"] = (sep != std::string::npos) ? vs.substr(0, sep) : vs;
                }
                break;
            }
            std::fclose(fp);
        }
    }
#if defined(_WIN32)
    char cwd[4096];
    if (::_getcwd(cwd, static_cast<int>(sizeof(cwd)))) props["user.dir"] = cwd;
#elif defined(__linux__)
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
#ifdef _WIN32
    char** envp = _environ;
#else
    char** envp = environ;
#endif
    if (envp) {
        for (char** ep = envp; *ep; ++ep) {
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
    if (!sep) {
#ifdef _WIN32
        sep = mcj_str_from_utf8("\r\n");
#else
        sep = mcj_str_from_utf8("\n");
#endif
        mcj_gc_pin_object(sep);
    }
    return sep;
}
int32_t rt_File_separatorChar() {
#ifdef _WIN32
    return static_cast<int32_t>('\\');
#else
    return static_cast<int32_t>('/');
#endif
}
int32_t rt_File_pathSeparatorChar() {
#ifdef _WIN32
    return static_cast<int32_t>(';');
#else
    return static_cast<int32_t>(':');
#endif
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
#if MCJ_GC_MODE != 0
    gc_print_stats_if_enabled();
#endif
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
    auto& g = gc_global();
    size_t committed = g.committed_slabs.load(std::memory_order_relaxed) * kMcjGcSlabSize +
                       g.large_bytes_stat.load(std::memory_order_relaxed) +
                       g.large_cache_bytes_stat.load(std::memory_order_relaxed);
    size_t live = g.live_bytes.load(std::memory_order_relaxed);
    size_t tot = (committed > live) ? committed : live;
    return static_cast<int64_t>(tot > 0 ? tot : g.arena_size);
#endif
}
int64_t rt_Runtime_freeMemory(McjObj* self) {
    mcj_check_null(self);
#if MCJ_GC_MODE == 0
    size_t slab = mcj_arena_total_slab_bytes();
    size_t used = mcj_gc_total_allocated_bytes();
    return (slab > used) ? static_cast<int64_t>(slab - used) : 0LL;
#else
    auto& g = gc_global();
    size_t committed = g.committed_slabs.load(std::memory_order_relaxed) * kMcjGcSlabSize +
                       g.large_bytes_stat.load(std::memory_order_relaxed) +
                       g.large_cache_bytes_stat.load(std::memory_order_relaxed);
    size_t live = g.live_bytes.load(std::memory_order_relaxed);
    size_t tot = (committed > live) ? committed : live;
    if (tot == 0) tot = g.arena_size;
    return (tot > live) ? static_cast<int64_t>(tot - live) : 0LL;
#endif
}
int64_t rt_Runtime_maxMemory(McjObj* self) {
    mcj_check_null(self);
    int64_t tot = rt_Runtime_totalMemory(self);
    size_t cfg_max = g_configured_max_heap.load(std::memory_order_acquire);
    int64_t cap = (cfg_max > 0u) ? static_cast<int64_t>(cfg_max) : (2048LL * 1024LL * 1024LL);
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

namespace {
struct McjRuntimeVersionObj : McjObj {
    std::vector<int32_t> nums;
    bool has_pre = false;
    std::string pre;
    bool has_build = false;
    int32_t build = 0;
    bool has_opt = false;
    std::string opt;

    McjRuntimeVersionObj() : McjObj(&MCJ_CLS_java_lang_Runtime_Version) {}

    static bool is_ascii_digits(const std::string& s) {
        if (s.empty()) return false;
        for (unsigned char c : s) {
            if (c < '0' || c > '9') return false;
        }
        return true;
    }

    static int32_t cmp_pre(const McjRuntimeVersionObj& a, const McjRuntimeVersionObj& b) {
        if (!a.has_pre && !b.has_pre) return 0;
        if (!a.has_pre) return 1;  // 21 > 21-ea
        if (!b.has_pre) return -1;
        bool ad = is_ascii_digits(a.pre);
        bool bd = is_ascii_digits(b.pre);
        if (ad && bd) {
            size_t ai = a.pre.find_first_not_of('0');
            size_t bi = b.pre.find_first_not_of('0');
            std::string_view as = (ai == std::string::npos) ? "0" : std::string_view(a.pre).substr(ai);
            std::string_view bs = (bi == std::string::npos) ? "0" : std::string_view(b.pre).substr(bi);
            if (as.size() != bs.size()) return as.size() < bs.size() ? -1 : 1;
            int c = as.compare(bs);
            return c < 0 ? -1 : (c > 0 ? 1 : 0);
        }
        if (ad != bd) return ad ? -1 : 1;
        int c = a.pre.compare(b.pre);
        return c < 0 ? -1 : (c > 0 ? 1 : 0);
    }

    int32_t compare_with(const McjRuntimeVersionObj& o, bool ignore_opt) const {
        size_t n = std::min(nums.size(), o.nums.size());
        for (size_t i = 0; i < n; ++i) {
            if (nums[i] != o.nums[i]) return nums[i] < o.nums[i] ? -1 : 1;
        }
        if (nums.size() != o.nums.size()) return nums.size() < o.nums.size() ? -1 : 1;
        if (int32_t c = cmp_pre(*this, o); c != 0) return c;
        if (has_build != o.has_build) return has_build ? 1 : -1;
        if (has_build && build != o.build) return build < o.build ? -1 : 1;
        if (!ignore_opt) {
            if (has_opt != o.has_opt) return has_opt ? 1 : -1;
            if (has_opt) {
                int c = opt.compare(o.opt);
                if (c != 0) return c < 0 ? -1 : 1;
            }
        }
        return 0;
    }

    McjString* j_toString() override {
        std::string s;
        for (size_t i = 0; i < nums.size(); ++i) {
            if (i) s.push_back('.');
            s += std::to_string(nums[i]);
        }
        if (has_pre) { s.push_back('-'); s += pre; }
        if (has_build) {
            s.push_back('+');
            s += std::to_string(build);
            if (has_opt) { s.push_back('-'); s += opt; }
        } else if (has_opt) {
            s += has_pre ? "-" : "+-";
            s += opt;
        }
        return mcj_str_from_utf8(s);
    }

    bool j_equals(McjObj* o) override {
        if (o == this) return true;
        if (!o || !o->klass || o->klass->cls_id != 603) return false;
        const auto& b = *static_cast<const McjRuntimeVersionObj*>(o);
        return nums == b.nums && has_pre == b.has_pre && pre == b.pre &&
               has_build == b.has_build && build == b.build &&
               has_opt == b.has_opt && opt == b.opt;
    }

    int32_t j_hashCode() override {
        uint32_t h = 1;
        for (int32_t v : nums) h = h * 31u + static_cast<uint32_t>(v);
        auto mix_str = [&](const std::string& st) {
            for (unsigned char c : st) h = h * 31u + c;
        };
        if (has_pre) mix_str(pre);
        if (has_build) h = h * 31u + static_cast<uint32_t>(build);
        if (has_opt) mix_str(opt);
        return static_cast<int32_t>(h);
    }

    int32_t j_compareTo(McjObj* o) override {
        mcj_check_null(o);
        if (!o->klass || o->klass->cls_id != 603) {
            mcj_throw_class_cast(o->klass, &MCJ_CLS_java_lang_Runtime_Version);
        }
        return compare_with(*static_cast<const McjRuntimeVersionObj*>(o), false);
    }
};

[[noreturn]] void throw_bad_runtime_version(std::string_view sv) {
    std::string msg = "Invalid version string: '";
    msg.append(sv.data(), sv.size());
    msg.push_back('\'');
    mcj_throw_iae(msg.c_str());
}

McjRuntimeVersionObj* parse_runtime_version(std::string_view sv) {
    auto bad = [&]() { throw_bad_runtime_version(sv); };
    if (sv.empty()) bad();
    auto parse_nonneg_i32 = [&](size_t& p, bool forbid_zero) -> int32_t {
        if (p >= sv.size() || sv[p] < '0' || sv[p] > '9') bad();
        size_t start = p;
        int64_t val = 0;
        while (p < sv.size() && sv[p] >= '0' && sv[p] <= '9') {
            val = val * 10 + (sv[p] - '0');
            if (val > INT32_MAX) {
                std::string tok(sv.data() + start, sv.size() - start);
                mcj_throw_nfe(tok.c_str());
            }
            ++p;
        }
        if (p - start > 1 && sv[start] == '0') bad();
        if (forbid_zero && val == 0) bad();
        return static_cast<int32_t>(val);
    };
    auto is_alnum = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    auto is_opt = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
    };

    std::vector<int32_t> nums;
    bool has_pre = false;
    std::string pre;
    bool has_build = false;
    int32_t build = 0;
    bool has_opt = false;
    std::string opt;
    size_t p = 0;
    nums.push_back(parse_nonneg_i32(p, /*forbid_zero=*/true));
    while (p < sv.size() && sv[p] == '.') {
        ++p;
        nums.push_back(parse_nonneg_i32(p, /*forbid_zero=*/false));
    }
    if (nums.size() > 1 && nums.back() == 0) bad();
    if (p < sv.size() && sv[p] == '-') {
        ++p;
        size_t s0 = p;
        while (p < sv.size() && is_alnum(sv[p])) ++p;
        if (p == s0) bad();
        has_pre = true;
        pre.assign(sv.data() + s0, p - s0);
    }
    if (p < sv.size() && sv[p] == '+') {
        ++p;
        if (p >= sv.size()) bad();
        if (sv[p] == '-') {
            if (has_pre) bad();
            ++p;
            size_t s0 = p;
            while (p < sv.size() && is_opt(sv[p])) ++p;
            if (p == s0) bad();
            has_opt = true;
            opt.assign(sv.data() + s0, p - s0);
        } else {
            has_build = true;
            build = parse_nonneg_i32(p, /*forbid_zero=*/false);
            if (p < sv.size() && sv[p] == '-') {
                ++p;
                size_t s0 = p;
                while (p < sv.size() && is_opt(sv[p])) ++p;
                if (p == s0) bad();
                has_opt = true;
                opt.assign(sv.data() + s0, p - s0);
            }
        }
    } else if (has_pre && p < sv.size() && sv[p] == '-') {
        ++p;
        size_t s0 = p;
        while (p < sv.size() && is_opt(sv[p])) ++p;
        if (p == s0) bad();
        has_opt = true;
        opt.assign(sv.data() + s0, p - s0);
    }
    if (p != sv.size()) bad();
    auto* v = mcj_alloc<McjRuntimeVersionObj>();
    v->nums = std::move(nums);
    v->has_pre = has_pre;
    v->pre = std::move(pre);
    v->has_build = has_build;
    v->build = build;
    v->has_opt = has_opt;
    v->opt = std::move(opt);
    return v;
}
} // namespace

McjObj* rt_Runtime_version() {
    std::string ver;
    {
        std::lock_guard<std::mutex> lk(mcj_rt_internal::sys_props_mu());
        init_default_sys_props_locked();
        auto& props = mcj_rt_internal::sys_props();
        auto it = props.find("java.version");
        ver = (it != props.end() && !it->second.empty()) ? it->second : "21";
    }
    try {
        return parse_runtime_version(ver);
    } catch (McjObj* ex) {
        if (mcj_instanceof(ex, &MCJ_CLS_java_lang_IllegalArgumentException)) {
            return parse_runtime_version("21");
        }
        throw;
    }
}
McjObj* rt_RuntimeVersion_parse(McjObj* s) {
    std::string sv = static_cast<McjString*>(mcj_check_null(s))->to_utf8();
    return parse_runtime_version(sv);
}
int32_t rt_RuntimeVersion_feature(McjObj* self) {
    const auto& n = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self))->nums;
    return n.size() > 0 ? n[0] : 0;
}
int32_t rt_RuntimeVersion_interim(McjObj* self) {
    const auto& n = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self))->nums;
    return n.size() > 1 ? n[1] : 0;
}
int32_t rt_RuntimeVersion_update(McjObj* self) {
    const auto& n = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self))->nums;
    return n.size() > 2 ? n[2] : 0;
}
int32_t rt_RuntimeVersion_patch(McjObj* self) {
    const auto& n = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self))->nums;
    return n.size() > 3 ? n[3] : 0;
}
McjObj* rt_RuntimeVersion_version(McjObj* self) {
    auto* v = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self));
    McjGcKeep _kv(v);
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    for (int32_t x : v->nums) {
        McjObj* boxed = rt_Integer_valueOf_I(x);
        McjGcKeep _kb(boxed);
        rt_Collection_add(list, boxed);
    }
    return rt_Collections_unmodifiableList(list);
}
McjObj* rt_RuntimeVersion_pre(McjObj* self) {
    auto* v = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self));
    McjGcKeep _kv(v);
    if (!v->has_pre) return rt_Optional_empty();
    McjObj* s = mcj_str_from_utf8(v->pre);
    McjGcKeep _ks(s);
    return rt_Optional_of(s);
}
McjObj* rt_RuntimeVersion_build(McjObj* self) {
    auto* v = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self));
    McjGcKeep _kv(v);
    if (!v->has_build) return rt_Optional_empty();
    McjObj* b = rt_Integer_valueOf_I(v->build);
    McjGcKeep _kb(b);
    return rt_Optional_of(b);
}
McjObj* rt_RuntimeVersion_optional(McjObj* self) {
    auto* v = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self));
    McjGcKeep _kv(v);
    if (!v->has_opt) return rt_Optional_empty();
    McjObj* s = mcj_str_from_utf8(v->opt);
    McjGcKeep _ks(s);
    return rt_Optional_of(s);
}
int32_t rt_RuntimeVersion_compareTo(McjObj* self, McjObj* other) {
    return mcj_check_null(self)->j_compareTo(other);
}
int32_t rt_RuntimeVersion_compareToIgnoreOptional(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjRuntimeVersionObj*>(mcj_check_null(self));
    mcj_check_null(other);
    if (!other->klass || other->klass->cls_id != 603) {
        mcj_throw_class_cast(other->klass, &MCJ_CLS_java_lang_Runtime_Version);
    }
    return a->compare_with(*static_cast<const McjRuntimeVersionObj*>(other), true);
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

void mcj_rt_init(int argc, char** argv) {
    static std::once_flag once;
    std::call_once(once, [argc, argv] {
#if defined(__GLIBC__)
        // Avoid repeated small mprotect/brk calls in glibc's per-thread arenas during
        // parallel allocation bursts in short-lived CLIs (virtual-only until touched).
        if (!std::getenv("MALLOC_TOP_PAD_")) {
            (void)::mallopt(M_TOP_PAD, 64 * 1024 * 1024);
        }
        if (!std::getenv("MALLOC_TRIM_THRESHOLD_")) {
            (void)::mallopt(M_TRIM_THRESHOLD, -1);
        }
#endif
        parse_mcj_rt_args(argc, argv);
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
            mcj_aligned_free_bytes(b.ptr);
        }
    }
#else
    gc_print_stats_if_enabled();
    // Wait briefly for any in-flight STW cycle (e.g. step 11 dtors) to exit cleanly.
    {
        std::lock_guard<std::mutex> slk(gc_global().stw_mu);
    }
    std::fflush(stderr);
#endif
}

McjObjArray* mcj_make_main_args(int argc, char** argv) {
    if (g_filtered_args_valid && argc == g_init_argc && argv == g_init_argv) {
        const auto& fa = filtered_main_args();
        int32_t n = static_cast<int32_t>(fa.size());
        auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, n);
        for (int32_t i = 0; i < n; ++i) {
            arr->elems[static_cast<size_t>(i)] = mcj_str_from_utf8(fa[static_cast<size_t>(i)]);
        }
        return arr;
    }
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
