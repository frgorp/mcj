#include "mcj_rt.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__) || defined(__ANDROID__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

bool mcj_monitor_is_held_by_current_thread(McjObj* obj);

namespace mcj_rt_internal {
std::atomic<int32_t>& active_threads();
bool thread_check_and_clear_interrupt();
bool thread_is_interrupted();
void thread_set_interrupted(bool v);
void thread_set_waiting_cv(std::condition_variable* cv);
std::atomic<bool>* current_thread_interrupt_flag_ptr();
std::atomic<std::condition_variable*>* current_thread_waiting_cv_ptr();
void register_gc_root_callback(void (*cb)(McjGcVisitor&));
} // namespace mcj_rt_internal

namespace {

static std::atomic<int64_t> g_next_tid{1};
static std::atomic<int32_t> g_next_thread_num{0};
static std::atomic<uint64_t> g_next_tl_id{1};

thread_local McjThread* tl_current_thread = nullptr;
thread_local std::mutex tl_sleep_mu;
thread_local std::condition_variable tl_sleep_cv;
thread_local std::unordered_map<uint64_t, McjObj*>* tl_locals_map = nullptr;

struct TgData {
    std::mutex mu;
    McjObj* name = nullptr;
    McjObj* parent = nullptr;
    int32_t max_priority = 10;
    bool daemon = false;
    bool destroyed = false;
};

// Keep live worker McjThread objects & ThreadLocal roots visible to GC.
struct ThreadRegistry {
    std::mutex mu;
    std::unordered_set<McjObj*> live_threads;
    std::unordered_set<McjObj*> live_executors;
    std::unordered_set<std::unordered_map<uint64_t, McjObj*>*> local_maps;
    std::unordered_map<McjObj*, TgData*> sub_thread_groups;
    std::unordered_set<const std::vector<std::pair<McjObj*, McjObj*>>*> tg_snapshots;
    McjObj* main_thread = nullptr;
    McjObj* default_uncaught_handler = nullptr;
};

ThreadRegistry& thread_registry() {
    static auto* reg = new ThreadRegistry();
    return *reg;
}

void ensure_thread_gc_hook() {}

struct ThreadLocalCleaner {
    ~ThreadLocalCleaner() {
        if (tl_locals_map) {
            auto& reg = thread_registry();
            {
                std::lock_guard<std::mutex> lk(reg.mu);
                reg.local_maps.erase(tl_locals_map);
            }
            delete tl_locals_map;
            tl_locals_map = nullptr;
        }
    }
};
thread_local ThreadLocalCleaner tl_locals_cleaner;

std::unordered_map<uint64_t, McjObj*>& get_tl_map() {
    if (!tl_locals_map) {
        ensure_thread_gc_hook();
        tl_locals_map = new std::unordered_map<uint64_t, McjObj*>();
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> lk(reg.mu);
        reg.local_maps.insert(tl_locals_map);
    }
    return *tl_locals_map;
}

// Saturating multiplication for TimeUnit conversions
int64_t sat_mul_i64(int64_t d, int64_t factor) {
    if (d > std::numeric_limits<int64_t>::max() / factor) return std::numeric_limits<int64_t>::max();
    if (d < std::numeric_limits<int64_t>::min() / factor) return std::numeric_limits<int64_t>::min();
    return d * factor;
}

int64_t timeunit_to_nanos_raw(McjObj* unit, int64_t d) {
    if (!unit) return d;
    int32_t ord = static_cast<McjEnumBase*>(unit)->enum_ordinal;
    switch (ord) {
        case 0: return d; // NANOSECONDS
        case 1: return sat_mul_i64(d, 1000LL); // MICROSECONDS
        case 2: return sat_mul_i64(d, 1000000LL); // MILLISECONDS
        case 3: return sat_mul_i64(d, 1000000000LL); // SECONDS
        case 4: return sat_mul_i64(d, 60LL * 1000000000LL); // MINUTES
        case 5: return sat_mul_i64(d, 3600LL * 1000000000LL); // HOURS
        case 6: return sat_mul_i64(d, 86400LL * 1000000000LL); // DAYS
        default: return d;
    }
}

[[noreturn]] void throw_execution_exception(McjObj* cause) {
    auto* ex = mcj_alloc<McjThrowable>(&MCJ_CLS_java_util_concurrent_ExecutionException,
                                       cause ? cause->j_toString() : nullptr, cause);
    mcj_throw(ex);
}

} // namespace

// ===========================================================================
// 1. java.lang.Thread
// ===========================================================================
struct McjThreadImpl {
    std::mutex mu;
    std::condition_variable done_cv;
    std::thread worker;
    McjObj* target = nullptr;
    McjString* name = nullptr;
    McjObj* thread_group = nullptr;
    int64_t tid = 0;
    int32_t priority = 5;
    bool daemon = false;
    bool started = false;
    bool alive = false;
    bool finished = false;
    bool joining = false;
    bool joined = false;
    std::atomic<bool> interrupted_shadow{false};
    std::atomic<bool>* interrupt_flag_ptr = nullptr;
    std::atomic<std::condition_variable*>* waiting_cv_ptr = nullptr;
};

McjThread::McjThread(const McjClassInfo* k) : McjObj(k), impl(new McjThreadImpl()) {
    ensure_thread_gc_hook();
    impl->tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
    if (impl->tid == 1 && !tl_current_thread) {
        // Reserve id 1 if the very first thread object happens to be main
        impl->tid = g_next_tid.fetch_add(1, std::memory_order_relaxed);
    }
    int32_t num = g_next_thread_num.fetch_add(1, std::memory_order_relaxed);
    impl->name = mcj_str_from_utf8("Thread-" + std::to_string(num));
}

McjThread::~McjThread() {
    if (impl) {
        if (impl->worker.joinable()) {
            impl->worker.detach();
        }
        delete impl;
        impl = nullptr;
    }
}

void McjThread::j_run() {
    if (klass && klass->hooks && klass->hooks->j_run) { klass->hooks->j_run(this); return; }
    if (impl && impl->target) {
        impl->target->j_run();
    }
}

McjString* McjThread::j_toString() {
    McjGcKeep _kt(this);
    if (klass && klass->hooks && klass->hooks->j_toString) return static_cast<McjString*>(klass->hooks->j_toString(this));
    std::string nm = "Thread";
    int32_t prio = 5;
    if (impl) {
        std::lock_guard<std::mutex> lk(impl->mu);
        if (impl->name) nm = impl->name->to_utf8();
        prio = impl->priority;
    }
    return mcj_str_from_utf8("Thread[" + nm + "," + std::to_string(prio) + ",main]");
}

void McjThread::mcj_trace(McjGcVisitor& v) {
    if (!impl) return;
    v.visit(impl->target);
    v.visit(impl->name);
    if (impl->thread_group) v.visit(impl->thread_group);
}

McjObj* mcj_new_Thread() { return mcj_alloc<McjThread>(); }

namespace {

McjObj* current_thread_group_fast() {
    return tl_current_thread ? rt_Thread_getThreadGroup(tl_current_thread) : mcj_main_thread_group();
}

void thread_init_impl(McjObj* self, McjObj* group, McjObj* target, McjObj* name,
                      bool set_target, bool check_name) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    if (check_name && !name) mcj_throw_npe("name cannot be null");
    McjGcKeep _kt(t), _kg(group), _kr(target), _kn(name);
    McjObj* tg = group ? group : current_thread_group_fast();
    McjGcKeep _ktg(tg);
    int32_t mp = rt_ThreadGroup_getMaxPriority(tg);
    int32_t prio = tl_current_thread ? rt_Thread_getPriority(tl_current_thread) : 5;
    if (prio > mp) prio = mp;
    bool daemon = tl_current_thread ? (rt_Thread_isDaemon(tl_current_thread) != 0) : false;
    std::lock_guard<std::mutex> lk(t->impl->mu);
    t->impl->thread_group = tg;
    if (set_target) t->impl->target = target;
    if (name) t->impl->name = static_cast<McjString*>(name);
    t->impl->priority = prio;
    t->impl->daemon = daemon;
}

} // namespace

void rt_Thread_init(McjObj* self) {
    thread_init_impl(self, nullptr, nullptr, nullptr, false, false);
}

void rt_Thread_init_R(McjObj* self, McjObj* target) {
    thread_init_impl(self, nullptr, target, nullptr, true, false);
}

void rt_Thread_init_S(McjObj* self, McjObj* name) {
    thread_init_impl(self, nullptr, nullptr, name, false, true);
}

void rt_Thread_init_RS(McjObj* self, McjObj* target, McjObj* name) {
    thread_init_impl(self, nullptr, target, name, true, true);
}

void rt_Thread_init_GR(McjObj* self, McjObj* group, McjObj* target) {
    thread_init_impl(self, group, target, nullptr, true, false);
}

void rt_Thread_init_GS(McjObj* self, McjObj* group, McjObj* name) {
    thread_init_impl(self, group, nullptr, name, false, true);
}

void rt_Thread_init_GRS(McjObj* self, McjObj* group, McjObj* target, McjObj* name) {
    thread_init_impl(self, group, target, name, true, true);
}

void rt_Thread_init_GRSJ(McjObj* self, McjObj* group, McjObj* target, McjObj* name, int64_t /*stack_size*/) {
    thread_init_impl(self, group, target, name, true, true);
}

void rt_Thread_start(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    McjThreadImpl* imp = t->impl;
    {
        std::lock_guard<std::mutex> lk(imp->mu);
        if (imp->started) {
            mcj_throw_iae("thread already started");
        }
        imp->started = true;
        imp->alive = true;
    }

    mcj_rt_internal::active_threads().fetch_add(1, std::memory_order_acq_rel);
    {
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> rlk(reg.mu);
        reg.live_threads.insert(t);
    }

    imp->worker = std::thread([t, imp]() {
#if MCJ_GC_MODE != 0
        mcj_gc_register_current_thread();
#endif
        tl_current_thread = t;
        auto* flag_ptr = mcj_rt_internal::current_thread_interrupt_flag_ptr();
        auto* cv_ptr = mcj_rt_internal::current_thread_waiting_cv_ptr();
        {
            std::lock_guard<std::mutex> lk(imp->mu);
            imp->interrupt_flag_ptr = flag_ptr;
            imp->waiting_cv_ptr = cv_ptr;
            if (imp->interrupted_shadow.load(std::memory_order_acquire)) {
                flag_ptr->store(true, std::memory_order_release);
            }
        }
        try {
            t->j_run();
        } catch (McjObj* ex) {
            mcj_print_uncaught_exception(ex);
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> lk(imp->mu);
            imp->alive = false;
            imp->finished = true;
            imp->interrupt_flag_ptr = nullptr;
            imp->waiting_cv_ptr = nullptr;
        }
        imp->done_cv.notify_all();
        tl_current_thread = nullptr;
        {
            auto& reg = thread_registry();
            std::lock_guard<std::mutex> rlk(reg.mu);
            reg.live_threads.erase(t);
        }
        mcj_rt_internal::active_threads().fetch_sub(1, std::memory_order_acq_rel);
#if MCJ_GC_MODE != 0
        mcj_gc_unregister_current_thread();
#endif
    });
}

void rt_Thread_run(McjObj* self) {
    mcj_check_null(self)->j_run();
}

void rt_Thread_join_J(McjObj* self, int64_t ms) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    if (ms < 0) mcj_throw_iae("timeout value is negative");
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted();
    }
    const bool timed = (ms > 0);
    const auto deadline = timed ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(ms))
                                : std::chrono::steady_clock::time_point{};
    McjThreadImpl* imp = t->impl;
    std::unique_lock<std::mutex> lk(imp->mu);
    if (!imp->started) return;

    bool interrupted = false;
    if (!imp->finished) {
        mcj_rt_internal::thread_set_waiting_cv(&imp->done_cv);
        auto pred = [&]() {
            return imp->finished || mcj_rt_internal::thread_is_interrupted();
        };
        if (!timed) {
            imp->done_cv.wait(lk, pred);
        } else {
            imp->done_cv.wait_until(lk, deadline, pred);
        }
        mcj_rt_internal::thread_set_waiting_cv(nullptr);
        interrupted = mcj_rt_internal::thread_check_and_clear_interrupt();
    }

    if (imp->finished && !interrupted && imp->worker.get_id() != std::this_thread::get_id()) {
        if (imp->worker.joinable()) {
            std::thread w = std::move(imp->worker);
            imp->joining = true;
            lk.unlock();
            w.join();
            lk.lock();
            imp->joining = false;
            imp->joined = true;
            imp->done_cv.notify_all();
        } else if (imp->joining && !imp->joined && !interrupted) {
            mcj_rt_internal::thread_set_waiting_cv(&imp->done_cv);
            auto jpred = [&]() {
                return imp->joined || mcj_rt_internal::thread_is_interrupted();
            };
            if (!timed) {
                imp->done_cv.wait(lk, jpred);
            } else {
                imp->done_cv.wait_until(lk, deadline, jpred);
            }
            mcj_rt_internal::thread_set_waiting_cv(nullptr);
            interrupted = mcj_rt_internal::thread_check_and_clear_interrupt();
        }
    }
    lk.unlock();
    if (interrupted) mcj_throw_interrupted();
}

void rt_Thread_join(McjObj* self) { rt_Thread_join_J(self, 0); }

void rt_Thread_interrupt(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    McjThreadImpl* imp = t->impl;
    std::condition_variable* cv_to_wake = nullptr;
    {
        std::lock_guard<std::mutex> lk(imp->mu);
        if (!imp->alive && imp->started && imp->finished) return;
        if (imp->interrupt_flag_ptr) {
            imp->interrupt_flag_ptr->store(true, std::memory_order_release);
        } else {
            imp->interrupted_shadow.store(true, std::memory_order_release);
        }
        if (imp->waiting_cv_ptr) {
            cv_to_wake = imp->waiting_cv_ptr->load(std::memory_order_acquire);
        }
    }
    if (cv_to_wake) cv_to_wake->notify_all();
}

int32_t rt_Thread_isInterrupted(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    if (t->impl->interrupt_flag_ptr) {
        return t->impl->interrupt_flag_ptr->load(std::memory_order_acquire) ? 1 : 0;
    }
    return t->impl->interrupted_shadow.load(std::memory_order_acquire) ? 1 : 0;
}

int32_t rt_Thread_interrupted() {
    return mcj_rt_internal::thread_check_and_clear_interrupt() ? 1 : 0;
}

int32_t rt_Thread_isAlive(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    return t->impl->alive ? 1 : 0;
}

static constexpr const char* kThreadStateNames[6] = {
    "NEW", "RUNNABLE", "BLOCKED", "WAITING", "TIMED_WAITING", "TERMINATED"
};

McjObj* mcj_thread_state(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[6]{};
    std::call_once(once, []() {
        for (int32_t i = 0; i < 6; ++i) {
            auto* e = new McjEnumBase(&MCJ_CLS_java_lang_Thread_State);
            e->enum_name = mcj_str_literal(kThreadStateNames[i], std::strlen(kThreadStateNames[i]));
            e->enum_ordinal = i;
            mcj_gc_pin_object(e);
            vals[i] = e;
        }
    });
    return (ord >= 0 && ord < 6) ? vals[ord] : vals[0];
}

McjObj* rt_ThreadState_values() {
    (void)mcj_thread_state(0);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Thread_State, 6);
    for (int32_t i = 0; i < 6; ++i) arr->elems[static_cast<size_t>(i)] = mcj_thread_state(i);
    return arr;
}

McjObj* rt_ThreadState_valueOf(McjObj* name_obj) {
    std::string nm = static_cast<McjString*>(mcj_check_null(name_obj))->to_utf8();
    for (int32_t i = 0; i < 6; ++i) {
        if (nm == kThreadStateNames[i]) return mcj_thread_state(i);
    }
    mcj_throw_iae(("No enum constant java.lang.Thread.State." + nm).c_str());
}

McjObj* rt_Thread_getState(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    McjThreadImpl* imp = t->impl;
    int32_t ord = 0;
    if (imp) {
        std::lock_guard<std::mutex> lk(imp->mu);
        if (!imp->started) ord = 0;
        else if (imp->finished) ord = 5;
        else if (imp->waiting_cv_ptr && imp->waiting_cv_ptr->load(std::memory_order_acquire) != nullptr) ord = 3;
        else ord = 1;
    }
    return mcj_thread_state(ord);
}

McjObj* rt_Thread_getDefaultUncaughtExceptionHandler() {
    auto& reg = thread_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    return reg.default_uncaught_handler;
}

void rt_Thread_setDefaultUncaughtExceptionHandler(McjObj* handler) {
    McjGcKeep _kh(handler);
    auto& reg = thread_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    reg.default_uncaught_handler = handler;
}

namespace {

struct McjThreadGroupObj final : McjObj {
    TgData data;
    explicit McjThreadGroupObj(const McjClassInfo* k = &MCJ_CLS_java_lang_ThreadGroup) : McjObj(k) {}
    McjString* j_toString() override {
        if (klass && klass->hooks && klass->hooks->j_toString) {
            return static_cast<McjString*>(klass->hooks->j_toString(this));
        }
        return static_cast<McjString*>(rt_ThreadGroup_toString(this));
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (data.name) v.visit(data.name);
        if (data.parent) v.visit(data.parent);
    }
};

// Returns backing TgData for direct ThreadGroup instances or a side-table entry
// for user subclasses (which are allocated as plain McjObj).
TgData* tg_data(McjObj* self, bool create) {
    if (!self) return nullptr;
    if (auto* g = dynamic_cast<McjThreadGroupObj*>(self)) return &g->data;
    auto& reg = thread_registry();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.sub_thread_groups.find(self);
    if (it != reg.sub_thread_groups.end()) return it->second;
    if (!create) return nullptr;
    auto* d = new TgData();
    reg.sub_thread_groups.emplace(self, d);
    return d;
}

// Snapshots live (thread, thread_group) pairs under reg.mu and keeps the
// vector's heap buffer rooted in ThreadRegistry::tg_snapshots until exit/unwind
// so concurrent STW GC cannot sweep a thread or its group during iteration.
struct TgSnapshotGuard {
    std::vector<std::pair<McjObj*, McjObj*>> entries;
    bool registered = false;

    explicit TgSnapshotGuard(McjObj* main_tg) {
        auto add_if_alive = [&](McjObj* obj) {
            auto* t = static_cast<McjThread*>(obj);
            if (!t || !t->impl) return;
            std::lock_guard<std::mutex> tlk(t->impl->mu);
            if (!t->impl->alive) return;
            McjObj* tg = t->impl->thread_group ? t->impl->thread_group : main_tg;
            entries.emplace_back(obj, tg);
        };
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> rlk(reg.mu);
        for (McjObj* obj : reg.live_threads) add_if_alive(obj);
        if (reg.main_thread && !reg.live_threads.count(reg.main_thread)) {
            add_if_alive(reg.main_thread);
        }
        if (tl_current_thread && tl_current_thread != reg.main_thread &&
            !reg.live_threads.count(tl_current_thread)) {
            add_if_alive(tl_current_thread);
        }
        if (!entries.empty()) {
            reg.tg_snapshots.insert(&entries);
            registered = true;
        }
    }
    TgSnapshotGuard(const TgSnapshotGuard&) = delete;
    TgSnapshotGuard& operator=(const TgSnapshotGuard&) = delete;
    ~TgSnapshotGuard() {
        if (registered) {
            auto& reg = thread_registry();
            std::lock_guard<std::mutex> rlk(reg.mu);
            reg.tg_snapshots.erase(&entries);
        }
    }
};

} // namespace

McjObj* mcj_new_ThreadGroup() {
    return mcj_alloc<McjThreadGroupObj>(&MCJ_CLS_java_lang_ThreadGroup);
}

McjObj* mcj_main_thread_group() {
    static std::once_flag once;
    static McjThreadGroupObj* inst = nullptr;
    std::call_once(once, []() {
        auto* g = new McjThreadGroupObj(&MCJ_CLS_java_lang_ThreadGroup);
        g->data.name = mcj_str_literal("main", 4);
        g->data.parent = nullptr;
        g->data.max_priority = 10;
        mcj_gc_pin_object(g);
        inst = g;
    });
    return inst;
}

McjObj* rt_Thread_getThreadGroup(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    McjObj* tg = nullptr;
    if (t->impl) {
        std::lock_guard<std::mutex> lk(t->impl->mu);
        tg = t->impl->thread_group;
    }
    return tg ? tg : mcj_main_thread_group();
}

void rt_ThreadGroup_init_GSIZ(McjObj* self, McjObj* parent, McjObj* name, int32_t max_pri, int32_t daemon) {
    mcj_check_null(self);
    McjGcKeep _ks(self), _kp(parent), _kn(name);
    int32_t mp = max_pri < 1 ? 1 : (max_pri > 10 ? 10 : max_pri);
    if (parent) {
        int32_t p_max = rt_ThreadGroup_getMaxPriority(parent);
        if (mp > p_max) mp = p_max;
    }
    TgData* d = tg_data(self, true);
    std::lock_guard<std::mutex> lk(d->mu);
    d->name = name;
    d->parent = parent;
    d->max_priority = mp;
    d->daemon = (daemon != 0);
    d->destroyed = false;
}

void rt_ThreadGroup_init_GS(McjObj* self, McjObj* parent, McjObj* name) {
    mcj_check_null(self);
    mcj_check_null(parent);
    McjGcKeep _ks(self), _kp(parent), _kn(name);
    int32_t p_max = rt_ThreadGroup_getMaxPriority(parent);
    int32_t p_daemon = rt_ThreadGroup_isDaemon(parent);
    rt_ThreadGroup_init_GSIZ(self, parent, name, p_max, p_daemon);
}

void rt_ThreadGroup_init_S(McjObj* self, McjObj* name) {
    mcj_check_null(self);
    McjGcKeep _ks(self), _kn(name);
    McjObj* parent = current_thread_group_fast();
    rt_ThreadGroup_init_GS(self, parent, name);
}

McjObj* rt_ThreadGroup_getName(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, false);
    if (!d) return nullptr;
    std::lock_guard<std::mutex> lk(d->mu);
    return d->name;
}

McjObj* rt_ThreadGroup_getParent(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, false);
    if (!d) return nullptr;
    std::lock_guard<std::mutex> lk(d->mu);
    return d->parent;
}

int32_t rt_ThreadGroup_isDaemon(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, false);
    if (!d) return 0;
    std::lock_guard<std::mutex> lk(d->mu);
    return d->daemon ? 1 : 0;
}

void rt_ThreadGroup_setDaemon(McjObj* self, int32_t daemon) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, true);
    std::lock_guard<std::mutex> lk(d->mu);
    d->daemon = (daemon != 0);
}

int32_t rt_ThreadGroup_getMaxPriority(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, false);
    if (!d) return 10;
    std::lock_guard<std::mutex> lk(d->mu);
    return d->max_priority;
}

void rt_ThreadGroup_setMaxPriority(McjObj* self, int32_t pri) {
    mcj_check_null(self);
    if (pri < 1 || pri > 10) return; // Match OpenJDK: ignore out-of-range priorities.
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, true);
    McjObj* parent = nullptr;
    {
        std::lock_guard<std::mutex> lk(d->mu);
        parent = d->parent;
    }
    McjGcKeep _kp(parent);
    int32_t mp = pri;
    if (parent) {
        int32_t p_max = rt_ThreadGroup_getMaxPriority(parent);
        if (mp > p_max) mp = p_max;
    }
    std::lock_guard<std::mutex> lk(d->mu);
    d->max_priority = mp;
}

int32_t rt_ThreadGroup_parentOf(McjObj* self, McjObj* g) {
    mcj_check_null(self);
    McjGcKeep _ks(self), _kg(g);
    McjObj* cur = g;
    for (int depth = 0; cur && depth < 1024; ++depth) {
        if (cur == self) return 1;
        cur = rt_ThreadGroup_getParent(cur);
    }
    return 0;
}

int32_t rt_ThreadGroup_activeCount(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    if (!tl_current_thread) (void)rt_Thread_currentThread();
    McjObj* main_tg = mcj_main_thread_group();
    TgSnapshotGuard snap(main_tg);
    int32_t count = 0;
    for (const auto& [t, tg] : snap.entries) {
        (void)t;
        if (rt_ThreadGroup_parentOf(self, tg)) ++count;
    }
    return count;
}

int32_t rt_ThreadGroup_enumerate_AZ(McjObj* self, McjObj* list_obj, int32_t recurse) {
    mcj_check_null(self);
    auto* arr = static_cast<McjObjArray*>(mcj_check_null(list_obj));
    McjGcKeep _ks(self), _ka(arr);
    int32_t cap = arr->length;
    if (cap <= 0) return 0;
    if (!tl_current_thread) (void)rt_Thread_currentThread();
    McjObj* main_tg = mcj_main_thread_group();
    TgSnapshotGuard snap(main_tg);
    int32_t n = 0;
    for (const auto& [t, tg] : snap.entries) {
        if (n >= cap) break;
        bool match = recurse ? (rt_ThreadGroup_parentOf(self, tg) != 0) : (tg == self);
        if (match) {
            mcjc_aastore(arr, n++, t);
        }
    }
    return n;
}

int32_t rt_ThreadGroup_enumerate_A(McjObj* self, McjObj* list_obj) {
    return rt_ThreadGroup_enumerate_AZ(self, list_obj, 1);
}

void rt_ThreadGroup_checkAccess(McjObj* self) {
    mcj_check_null(self);
}

int32_t rt_ThreadGroup_isDestroyed(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, false);
    if (!d) return 0;
    std::lock_guard<std::mutex> lk(d->mu);
    return d->destroyed ? 1 : 0;
}

void rt_ThreadGroup_destroy(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    TgData* d = tg_data(self, true);
    std::lock_guard<std::mutex> lk(d->mu);
    d->destroyed = true;
}

void rt_ThreadGroup_uncaughtException(McjObj* self, McjObj* /*t*/, McjObj* e) {
    mcj_check_null(self);
    // Minimal FR-61 handler: print uncaught throwable directly.
    McjGcKeep _ks(self), _ke(e);
    if (e) mcj_print_uncaught_exception(e);
}

McjObj* rt_ThreadGroup_toString(McjObj* self) {
    mcj_check_null(self);
    McjGcKeep _ks(self);
    McjObj* name_obj = nullptr;
    int32_t max_pri = 10;
    if (TgData* d = tg_data(self, false)) {
        std::lock_guard<std::mutex> lk(d->mu);
        name_obj = d->name;
        max_pri = d->max_priority;
    }
    McjGcKeep _kn(name_obj);
    const char* cls_name = (self->klass && self->klass->dot_name)
        ? self->klass->dot_name : "java.lang.ThreadGroup";
    std::string nm = name_obj ? static_cast<McjString*>(name_obj)->to_utf8() : "null";
    return mcj_str_from_utf8(std::string(cls_name) + "[name=" + nm +
                             ",maxpri=" + std::to_string(max_pri) + "]");
}

McjObj* rt_Thread_getName(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    return t->impl->name;
}

void rt_Thread_setName(McjObj* self, McjObj* name) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    if (!name) mcj_throw_npe("name cannot be null");
    std::lock_guard<std::mutex> lk(t->impl->mu);
    t->impl->name = static_cast<McjString*>(name);
}

int64_t rt_Thread_getId(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    return t->impl->tid;
}

void rt_Thread_setDaemon(McjObj* self, int32_t on) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    if (t->impl->alive) mcj_throw_iae("cannot setDaemon on active thread");
    t->impl->daemon = (on != 0);
}

int32_t rt_Thread_isDaemon(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    return t->impl->daemon ? 1 : 0;
}

void rt_Thread_setPriority(McjObj* self, int32_t p) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    if (p < 1 || p > 10) mcj_throw_iae("priority out of range");
    int32_t mp = rt_ThreadGroup_getMaxPriority(rt_Thread_getThreadGroup(t));
    if (p > mp) p = mp;
    std::lock_guard<std::mutex> lk(t->impl->mu);
    t->impl->priority = p;
}

int32_t rt_Thread_getPriority(McjObj* self) {
    auto* t = static_cast<McjThread*>(mcj_check_null(self));
    McjGcKeep _kt(t);
    std::lock_guard<std::mutex> lk(t->impl->mu);
    return t->impl->priority;
}

McjObj* rt_Thread_currentThread() {
    if (!tl_current_thread) {
        McjObj* main_tg = mcj_main_thread_group();
        auto* main_t = mcj_alloc<McjThread>();
        static std::atomic<bool> main_claimed{false};
        bool is_main = !main_claimed.exchange(true, std::memory_order_acq_rel);
        {
            std::lock_guard<std::mutex> lk(main_t->impl->mu);
            if (is_main) {
                main_t->impl->tid = 1;
                main_t->impl->name = mcj_str_from_utf8("main");
            }
            main_t->impl->thread_group = main_tg;
            main_t->impl->started = true;
            main_t->impl->alive = true;
            main_t->impl->interrupt_flag_ptr = mcj_rt_internal::current_thread_interrupt_flag_ptr();
            main_t->impl->waiting_cv_ptr = mcj_rt_internal::current_thread_waiting_cv_ptr();
        }
        mcj_gc_pin_object(main_t);
        if (is_main) {
            auto& reg = thread_registry();
            std::lock_guard<std::mutex> rlk(reg.mu);
            reg.main_thread = main_t;
        }
        tl_current_thread = main_t;
    }
    return tl_current_thread;
}

void rt_Thread_sleep_JI(int64_t ms, int32_t ns) {
    if (ms < 0) mcj_throw_iae("timeout value is negative");
    if (ns < 0 || ns > 999999) mcj_throw_iae("nanosecond timeout value out of range");
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted("sleep interrupted");
    }
    if (ms == 0 && ns == 0) return;

    auto dur = std::chrono::milliseconds(ms) + std::chrono::nanoseconds(ns);
    std::unique_lock<std::mutex> lk(tl_sleep_mu);
    mcj_rt_internal::thread_set_waiting_cv(&tl_sleep_cv);
    tl_sleep_cv.wait_for(lk, dur, []() {
        return mcj_rt_internal::thread_is_interrupted();
    });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    lk.unlock();
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        mcj_throw_interrupted("sleep interrupted");
    }
}

void rt_Thread_sleep_J(int64_t ms) { rt_Thread_sleep_JI(ms, 0); }
void rt_Thread_yield() { std::this_thread::yield(); }
int32_t rt_Thread_holdsLock(McjObj* obj) {
    mcj_check_null(obj);
    return mcj_monitor_is_held_by_current_thread(obj) ? 1 : 0;
}

namespace {
std::atomic<bool> g_has_custom_ccl{false};
std::mutex& ccl_mu() {
    static std::mutex mu;
    return mu;
}
std::unordered_map<int64_t, McjObj*>& ccl_map() {
    static std::unordered_map<int64_t, McjObj*> m;
    return m;
}
} // namespace

McjObj* rt_Thread_getContextClassLoader(McjObj* self) {
    mcj_check_null(self);
    if (!g_has_custom_ccl.load(std::memory_order_acquire)) {
        return rt_ClassLoader_getSystemClassLoader();
    }
    int64_t tid = rt_Thread_getId(self);
    {
        McjGcDeferGuard _gd;
        std::lock_guard<std::mutex> lk(ccl_mu());
        auto& m = ccl_map();
        auto it = m.find(tid);
        if (it != m.end()) return it->second; // preserves explicit null
    }
    return rt_ClassLoader_getSystemClassLoader();
}

void rt_Thread_setContextClassLoader(McjObj* self, McjObj* cl) {
    mcj_check_null(self);
    McjGcKeep _ks(self), _kc(cl);
    McjObj* sys = rt_ClassLoader_getSystemClassLoader();
    int64_t tid = rt_Thread_getId(self);
    if (cl == sys) {
        if (!g_has_custom_ccl.load(std::memory_order_acquire)) return;
        McjGcDeferGuard _gd;
        std::lock_guard<std::mutex> lk(ccl_mu());
        ccl_map().erase(tid);
        return;
    }
    if (cl) mcj_gc_pin_object(cl);
    {
        McjGcDeferGuard _gd;
        std::lock_guard<std::mutex> lk(ccl_mu());
        ccl_map()[tid] = cl;
        g_has_custom_ccl.store(true, std::memory_order_release);
    }
}

// ===========================================================================
// 2. java.lang.ThreadLocal
// ===========================================================================
McjThreadLocalObj::McjThreadLocalObj(const McjClassInfo* k)
    : McjObj(k), id(g_next_tl_id.fetch_add(1)) {}

McjObj* mcj_new_ThreadLocal() { return mcj_alloc<McjThreadLocalObj>(); }
void rt_ThreadLocal_init(McjObj* self) { mcj_check_null(self); }

McjObj* rt_ThreadLocal_get(McjObj* self) {
    auto* tl = static_cast<McjThreadLocalObj*>(mcj_check_null(self));
    auto& m = get_tl_map();
    auto it = m.find(tl->id);
    if (it != m.end()) return it->second;
    McjObj* init_val = nullptr;
    if (tl->supplier) {
        McjGcKeep _ktl(tl);
        init_val = tl->supplier->j_get();
    } else if (tl->klass && tl->klass->cls_id >= MCJ_CID_USER_BASE) {
        bool found = false;
        for (const McjClassInfo* cur = tl->klass; !found && cur && cur->cls_id >= MCJ_CID_USER_BASE; cur = cur->super_class) {
            for (uint32_t i = 0; i < cur->method_count; ++i) {
                const McjMethodInfo& mi = cur->methods[i];
                if (mi.invoke && std::strcmp(mi.name, "initialValue") == 0 &&
                    std::strcmp(mi.desc, "()Ljava/lang/Object;") == 0) {
                    McjGcKeep _ktl(tl);
                    init_val = mi.invoke(tl, nullptr, 0).r;
                    found = true;
                    break;
                }
            }
        }
    }
    { McjGcDeferGuard _gd; get_tl_map()[tl->id] = init_val; }
    return init_val;
}

void rt_ThreadLocal_set(McjObj* self, McjObj* v) {
    auto* tl = static_cast<McjThreadLocalObj*>(mcj_check_null(self));
    auto& m = get_tl_map();
    { McjGcDeferGuard _gd; m[tl->id] = v; }
}

void rt_ThreadLocal_remove(McjObj* self) {
    auto* tl = static_cast<McjThreadLocalObj*>(mcj_check_null(self));
    if (tl_locals_map) { McjGcDeferGuard _gd; tl_locals_map->erase(tl->id); }
}

McjObj* rt_ThreadLocal_withInitial(McjObj* supplier) {
    mcj_check_null(supplier);
    auto* tl = mcj_alloc<McjThreadLocalObj>();
    tl->supplier = supplier;
    return tl;
}

// ===========================================================================
// 3. java.util.concurrent.atomic.*
// ===========================================================================
struct McjAtomicIntObj : McjNumber {
    std::atomic<int32_t> val{0};
    McjAtomicIntObj() : McjNumber(&MCJ_CLS_java_util_concurrent_atomic_AtomicInteger) {}
    int32_t num_int_value() const override { return val.load(std::memory_order_seq_cst); }
    int64_t num_long_value() const override { return val.load(std::memory_order_seq_cst); }
    float num_float_value() const override { return static_cast<float>(val.load(std::memory_order_seq_cst)); }
    double num_double_value() const override { return static_cast<double>(val.load(std::memory_order_seq_cst)); }
    McjString* j_toString() override { return mcj_val_str_i(val.load(std::memory_order_seq_cst)); }
};

struct McjAtomicLongObj : McjNumber {
    std::atomic<int64_t> val{0};
    McjAtomicLongObj() : McjNumber(&MCJ_CLS_java_util_concurrent_atomic_AtomicLong) {}
    int32_t num_int_value() const override { return static_cast<int32_t>(val.load(std::memory_order_seq_cst)); }
    int64_t num_long_value() const override { return val.load(std::memory_order_seq_cst); }
    float num_float_value() const override { return static_cast<float>(val.load(std::memory_order_seq_cst)); }
    double num_double_value() const override { return static_cast<double>(val.load(std::memory_order_seq_cst)); }
    McjString* j_toString() override { return mcj_val_str_j(val.load(std::memory_order_seq_cst)); }
};

struct McjAtomicBoolObj : McjObj {
    std::atomic<int32_t> val{0};
    McjAtomicBoolObj() : McjObj(&MCJ_CLS_java_util_concurrent_atomic_AtomicBoolean) {}
    McjString* j_toString() override { return mcj_val_str_z(val.load(std::memory_order_seq_cst)); }
};

McjString* McjAtomicRefObj::j_toString() {
    return mcj_val_str_r(val.load(std::memory_order_seq_cst));
}

McjObj* mcj_new_AtomicInteger() { return mcj_alloc<McjAtomicIntObj>(); }
void rt_AtomicInteger_init(McjObj* self) { mcj_check_null(self); }
void rt_AtomicInteger_init_I(McjObj* self, int32_t v) { static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.store(v); }
int32_t rt_AtomicInteger_get(McjObj* self) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.load(); }
void rt_AtomicInteger_set(McjObj* self, int32_t v) { static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.store(v); }
int32_t rt_AtomicInteger_getAndSet(McjObj* self, int32_t v) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.exchange(v); }
int32_t rt_AtomicInteger_compareAndSet(McjObj* self, int32_t exp, int32_t upd) {
    return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.compare_exchange_strong(exp, upd) ? 1 : 0;
}
int32_t rt_AtomicInteger_getAndIncrement(McjObj* self) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_add(1); }
int32_t rt_AtomicInteger_getAndDecrement(McjObj* self) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_sub(1); }
int32_t rt_AtomicInteger_getAndAdd(McjObj* self, int32_t d) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_add(d); }
int32_t rt_AtomicInteger_incrementAndGet(McjObj* self) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_add(1) + 1; }
int32_t rt_AtomicInteger_decrementAndGet(McjObj* self) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_sub(1) - 1; }
int32_t rt_AtomicInteger_addAndGet(McjObj* self, int32_t d) { return static_cast<McjAtomicIntObj*>(mcj_check_null(self))->val.fetch_add(d) + d; }

McjObj* mcj_new_AtomicLong() { return mcj_alloc<McjAtomicLongObj>(); }
void rt_AtomicLong_init(McjObj* self) { mcj_check_null(self); }
void rt_AtomicLong_init_J(McjObj* self, int64_t v) { static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.store(v); }
int64_t rt_AtomicLong_get(McjObj* self) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.load(); }
void rt_AtomicLong_set(McjObj* self, int64_t v) { static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.store(v); }
int64_t rt_AtomicLong_getAndSet(McjObj* self, int64_t v) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.exchange(v); }
int32_t rt_AtomicLong_compareAndSet(McjObj* self, int64_t exp, int64_t upd) {
    return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.compare_exchange_strong(exp, upd) ? 1 : 0;
}
int64_t rt_AtomicLong_getAndIncrement(McjObj* self) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_add(1); }
int64_t rt_AtomicLong_getAndDecrement(McjObj* self) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_sub(1); }
int64_t rt_AtomicLong_getAndAdd(McjObj* self, int64_t d) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_add(d); }
int64_t rt_AtomicLong_incrementAndGet(McjObj* self) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_add(1) + 1; }
int64_t rt_AtomicLong_decrementAndGet(McjObj* self) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_sub(1) - 1; }
int64_t rt_AtomicLong_addAndGet(McjObj* self, int64_t d) { return static_cast<McjAtomicLongObj*>(mcj_check_null(self))->val.fetch_add(d) + d; }

McjObj* mcj_new_AtomicBoolean() { return mcj_alloc<McjAtomicBoolObj>(); }
void rt_AtomicBoolean_init(McjObj* self) { mcj_check_null(self); }
void rt_AtomicBoolean_init_Z(McjObj* self, int32_t v) { static_cast<McjAtomicBoolObj*>(mcj_check_null(self))->val.store(v ? 1 : 0); }
int32_t rt_AtomicBoolean_get(McjObj* self) { return static_cast<McjAtomicBoolObj*>(mcj_check_null(self))->val.load(); }
void rt_AtomicBoolean_set(McjObj* self, int32_t v) { static_cast<McjAtomicBoolObj*>(mcj_check_null(self))->val.store(v ? 1 : 0); }
int32_t rt_AtomicBoolean_getAndSet(McjObj* self, int32_t v) { return static_cast<McjAtomicBoolObj*>(mcj_check_null(self))->val.exchange(v ? 1 : 0); }
int32_t rt_AtomicBoolean_compareAndSet(McjObj* self, int32_t exp, int32_t upd) {
    int32_t e = exp ? 1 : 0;
    return static_cast<McjAtomicBoolObj*>(mcj_check_null(self))->val.compare_exchange_strong(e, upd ? 1 : 0) ? 1 : 0;
}

McjObj* mcj_new_AtomicReference() { return mcj_alloc<McjAtomicRefObj>(); }
void rt_AtomicReference_init(McjObj* self) { mcj_check_null(self); }
void rt_AtomicReference_init_Obj(McjObj* self, McjObj* v) { static_cast<McjAtomicRefObj*>(mcj_check_null(self))->val.store(v); }
McjObj* rt_AtomicReference_get(McjObj* self) { return static_cast<McjAtomicRefObj*>(mcj_check_null(self))->val.load(); }
void rt_AtomicReference_set(McjObj* self, McjObj* v) { static_cast<McjAtomicRefObj*>(mcj_check_null(self))->val.store(v); }
McjObj* rt_AtomicReference_getAndSet(McjObj* self, McjObj* v) { return static_cast<McjAtomicRefObj*>(mcj_check_null(self))->val.exchange(v); }
int32_t rt_AtomicReference_compareAndSet(McjObj* self, McjObj* exp, McjObj* upd) {
    return static_cast<McjAtomicRefObj*>(mcj_check_null(self))->val.compare_exchange_strong(exp, upd) ? 1 : 0;
}

// ===========================================================================
// 4. ReentrantLock, CountDownLatch, Semaphore, TimeUnit, LinkedBlockingQueue
// ===========================================================================
struct McjReentrantLockImpl {
    std::mutex mu;
    std::condition_variable cv;
    std::thread::id owner{};
    int32_t hold_count = 0;
    bool fair = false;
};

McjReentrantLockObj::McjReentrantLockObj(const McjClassInfo* k)
    : McjObj(k), impl(new McjReentrantLockImpl()) {}

McjReentrantLockObj::~McjReentrantLockObj() {
    delete impl;
    impl = nullptr;
}

McjObj* mcj_new_ReentrantLock() { return mcj_alloc<McjReentrantLockObj>(); }
struct McjRWLockObj;
struct McjRWSubLockObj : McjObj {
    McjRWLockObj* parent = nullptr;
    bool is_write = false;
    McjRWSubLockObj(const McjClassInfo* k, McjRWLockObj* p, bool w)
        : McjObj(k), parent(p), is_write(w) {}
    void mcj_trace(McjGcVisitor& v) override;
};

struct McjRWLockObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<std::pair<std::thread::id, int32_t>> reader_holds;
    int32_t total_readers = 0;
    std::thread::id writer_owner{};
    int32_t writer_holds = 0;
    int32_t waiting_writers = 0;
    McjObj* rlock = nullptr;
    McjObj* wlock = nullptr;
    McjRWLockObj() : McjObj(&MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock) {
        McjGcKeep _kself(this);
        rlock = mcj_alloc<McjRWSubLockObj>(
            &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_ReadLock, this, false);
        wlock = mcj_alloc<McjRWSubLockObj>(
            &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_WriteLock, this, true);
    }
    int32_t get_reader_hold_locked(std::thread::id me) const {
        for (const auto& p : reader_holds) {
            if (p.first == me) return p.second;
        }
        return 0;
    }
    void inc_reader_hold_locked(std::thread::id me) {
        for (auto& p : reader_holds) {
            if (p.first == me) {
                ++p.second;
                ++total_readers;
                return;
            }
        }
        { McjGcDeferGuard _gd; reader_holds.push_back({me, 1}); }
        ++total_readers;
    }
    bool dec_reader_hold_locked(std::thread::id me) {
        for (size_t i = 0; i < reader_holds.size(); ++i) {
            if (reader_holds[i].first == me) {
                --reader_holds[i].second;
                --total_readers;
                if (reader_holds[i].second == 0) {
                    McjGcDeferGuard _gd;
                    reader_holds[i] = reader_holds.back();
                    reader_holds.pop_back();
                }
                return true;
            }
        }
        return false;
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(rlock); v.visit(wlock); }
};
void McjRWSubLockObj::mcj_trace(McjGcVisitor& v) { v.visit(parent); }

static bool is_rw_sublock(McjObj* o) {
    return o && (o->klass == &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_ReadLock ||
                 o->klass == &MCJ_CLS_java_util_concurrent_locks_ReentrantReadWriteLock_WriteLock);
}

void rt_ReentrantLock_init(McjObj* self) { mcj_check_null(self); }
void rt_ReentrantLock_init_Z(McjObj* self, int32_t fair) {
    static_cast<McjReentrantLockObj*>(mcj_check_null(self))->impl->fair = (fair != 0);
}
void rt_ReentrantLock_lock(McjObj* self) {
    mcj_check_null(self);
    auto me = std::this_thread::get_id();
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        std::unique_lock<std::mutex> lk(rw->mu);
        if (!sub->is_write) {
            rw->cv.wait(lk, [&]() {
                if (rw->writer_holds > 0) return rw->writer_owner == me;
                return rw->waiting_writers == 0 || rw->get_reader_hold_locked(me) > 0;
            });
            rw->inc_reader_hold_locked(me);
        } else {
            if (rw->writer_holds > 0 && rw->writer_owner == me) {
                ++rw->writer_holds;
                return;
            }
            ++rw->waiting_writers;
            rw->cv.wait(lk, [&]() { return rw->writer_holds == 0 && rw->total_readers == 0; });
            --rw->waiting_writers;
            rw->writer_owner = me;
            rw->writer_holds = 1;
        }
        return;
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    std::unique_lock<std::mutex> lk(rl->mu);
    if (rl->hold_count > 0 && rl->owner == me) {
        ++rl->hold_count;
        return;
    }
    rl->cv.wait(lk, [&]() { return rl->hold_count == 0; });
    rl->owner = me;
    rl->hold_count = 1;
}
int32_t rt_ReentrantLock_tryLock(McjObj* self) {
    mcj_check_null(self);
    auto me = std::this_thread::get_id();
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        std::lock_guard<std::mutex> lk(rw->mu);
        if (!sub->is_write) {
            if (rw->writer_holds == 0 || rw->writer_owner == me) {
                rw->inc_reader_hold_locked(me);
                return 1;
            }
            return 0;
        } else {
            if (rw->writer_holds > 0 && rw->writer_owner == me) {
                ++rw->writer_holds;
                return 1;
            }
            if (rw->writer_holds == 0 && rw->total_readers == 0) {
                rw->writer_owner = me;
                rw->writer_holds = 1;
                return 1;
            }
            return 0;
        }
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    std::lock_guard<std::mutex> lk(rl->mu);
    if (rl->hold_count == 0) {
        rl->owner = me;
        rl->hold_count = 1;
        return 1;
    }
    if (rl->owner == me) {
        ++rl->hold_count;
        return 1;
    }
    return 0;
}
void rt_ReentrantLock_unlock(McjObj* self) {
    mcj_check_null(self);
    auto me = std::this_thread::get_id();
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(rw->mu);
            if (!sub->is_write) {
                if (!rw->dec_reader_hold_locked(me)) {
                    mcj_throw_illegal_monitor_state("attempt to unlock read lock, not locked by current thread");
                }
                if (rw->total_readers == 0) notify = true;
            } else {
                if (rw->writer_holds == 0 || rw->writer_owner != me) {
                    mcj_throw_illegal_monitor_state("current thread is not write lock owner");
                }
                --rw->writer_holds;
                if (rw->writer_holds == 0) {
                    rw->writer_owner = std::thread::id{};
                    notify = true;
                }
            }
        }
        if (notify) rw->cv.notify_all();
        return;
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(rl->mu);
        if (rl->hold_count == 0 || rl->owner != me) {
            mcj_throw_illegal_monitor_state("current thread is not owner");
        }
        --rl->hold_count;
        if (rl->hold_count == 0) {
            rl->owner = std::thread::id{};
            notify = true;
        }
    }
    if (notify) rl->cv.notify_one();
}
int32_t rt_ReentrantLock_isHeldByCurrentThread(McjObj* self) {
    mcj_check_null(self);
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        std::lock_guard<std::mutex> lk(rw->mu);
        return (sub->is_write && rw->writer_holds > 0 && rw->writer_owner == std::this_thread::get_id()) ? 1 : 0;
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    std::lock_guard<std::mutex> lk(rl->mu);
    return (rl->hold_count > 0 && rl->owner == std::this_thread::get_id()) ? 1 : 0;
}
int32_t rt_ReentrantLock_isLocked(McjObj* self) {
    mcj_check_null(self);
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        std::lock_guard<std::mutex> lk(rw->mu);
        return sub->is_write ? (rw->writer_holds > 0 ? 1 : 0) : (rw->total_readers > 0 ? 1 : 0);
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    std::lock_guard<std::mutex> lk(rl->mu);
    return rl->hold_count > 0 ? 1 : 0;
}
int32_t rt_ReentrantLock_getHoldCount(McjObj* self) {
    mcj_check_null(self);
    if (is_rw_sublock(self)) {
        auto* sub = static_cast<McjRWSubLockObj*>(self);
        auto* rw = sub->parent;
        std::lock_guard<std::mutex> lk(rw->mu);
        if (sub->is_write) {
            return (rw->writer_holds > 0 && rw->writer_owner == std::this_thread::get_id()) ? rw->writer_holds : 0;
        }
        return rw->get_reader_hold_locked(std::this_thread::get_id());
    }
    auto* rl = static_cast<McjReentrantLockObj*>(self)->impl;
    std::lock_guard<std::mutex> lk(rl->mu);
    return (rl->hold_count > 0 && rl->owner == std::this_thread::get_id()) ? rl->hold_count : 0;
}
void rt_Lock_lockInterruptibly(McjObj* self) {
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    rt_ReentrantLock_lock(self);
}
int32_t rt_Lock_tryLock_JTU(McjObj* self, int64_t /*time*/, McjObj* unit) {
    mcj_check_null(unit);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    return rt_ReentrantLock_tryLock(self);
}

McjObj* mcj_new_ReentrantReadWriteLock() { return mcj_alloc<McjRWLockObj>(); }
void rt_RRWL_init(McjObj* self) { mcj_check_null(self); }
void rt_RRWL_init_Z(McjObj* self, int32_t /*fair*/) { mcj_check_null(self); }
McjObj* rt_RRWL_readLock(McjObj* self) { return static_cast<McjRWLockObj*>(mcj_check_null(self))->rlock; }
McjObj* rt_RRWL_writeLock(McjObj* self) { return static_cast<McjRWLockObj*>(mcj_check_null(self))->wlock; }
int32_t rt_RRWL_isWriteLocked(McjObj* self) {
    auto* rw = static_cast<McjRWLockObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(rw->mu);
    return rw->writer_holds > 0 ? 1 : 0;
}
int32_t rt_RRWL_isWriteLockedByCurrentThread(McjObj* self) {
    auto* rw = static_cast<McjRWLockObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(rw->mu);
    return (rw->writer_holds > 0 && rw->writer_owner == std::this_thread::get_id()) ? 1 : 0;
}
int32_t rt_RRWL_getWriteHoldCount(McjObj* self) {
    auto* rw = static_cast<McjRWLockObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(rw->mu);
    return (rw->writer_holds > 0 && rw->writer_owner == std::this_thread::get_id()) ? rw->writer_holds : 0;
}
int32_t rt_RRWL_getReadLockCount(McjObj* self) {
    auto* rw = static_cast<McjRWLockObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(rw->mu);
    return rw->total_readers;
}
int32_t rt_RRWL_getReadHoldCount(McjObj* self) {
    auto* rw = static_cast<McjRWLockObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(rw->mu);
    return rw->get_reader_hold_locked(std::this_thread::get_id());
}

struct McjCountDownLatchObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    int32_t count = 0;
    McjCountDownLatchObj() : McjObj(&MCJ_CLS_java_util_concurrent_CountDownLatch) {}
};

McjObj* mcj_new_CountDownLatch() { return mcj_alloc<McjCountDownLatchObj>(); }
void rt_CountDownLatch_init(McjObj* self, int32_t count) {
    auto* l = static_cast<McjCountDownLatchObj*>(mcj_check_null(self));
    if (count < 0) mcj_throw_iae("count < 0");
    l->count = count;
}
void rt_CountDownLatch_await(McjObj* self) {
    auto* l = static_cast<McjCountDownLatchObj*>(mcj_check_null(self));
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    std::unique_lock<std::mutex> lk(l->mu);
    mcj_rt_internal::thread_set_waiting_cv(&l->cv);
    l->cv.wait(lk, [&]() { return l->count <= 0 || mcj_rt_internal::thread_is_interrupted(); });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    bool intr = mcj_rt_internal::thread_check_and_clear_interrupt();
    lk.unlock();
    if (intr) mcj_throw_interrupted();
}
int32_t rt_CountDownLatch_await_JTU(McjObj* self, int64_t timeout, McjObj* unit) {
    auto* l = static_cast<McjCountDownLatchObj*>(mcj_check_null(self));
    mcj_check_null(unit);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    int64_t nanos = timeunit_to_nanos_raw(unit, timeout);
    if (nanos < 0) nanos = 0;
    std::unique_lock<std::mutex> lk(l->mu);
    if (l->count <= 0) return 1;
    mcj_rt_internal::thread_set_waiting_cv(&l->cv);
    auto dur = std::chrono::nanoseconds(nanos);
    bool ok = l->cv.wait_for(lk, dur, [&]() {
        return l->count <= 0 || mcj_rt_internal::thread_is_interrupted();
    });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    bool zero = (l->count <= 0);
    bool intr = mcj_rt_internal::thread_check_and_clear_interrupt();
    lk.unlock();
    if (intr) mcj_throw_interrupted();
    return (ok && zero) ? 1 : 0;
}
void rt_CountDownLatch_countDown(McjObj* self) {
    auto* l = static_cast<McjCountDownLatchObj*>(mcj_check_null(self));
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(l->mu);
        if (l->count > 0) {
            --l->count;
            if (l->count == 0) wake = true;
        }
    }
    if (wake) l->cv.notify_all();
}
int64_t rt_CountDownLatch_getCount(McjObj* self) {
    auto* l = static_cast<McjCountDownLatchObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(l->mu);
    return l->count;
}

struct McjSemaphoreObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    int32_t permits = 0;
    McjSemaphoreObj() : McjObj(&MCJ_CLS_java_util_concurrent_Semaphore) {}
};

McjObj* mcj_new_Semaphore() { return mcj_alloc<McjSemaphoreObj>(); }
void rt_Semaphore_init_I(McjObj* self, int32_t permits) {
    static_cast<McjSemaphoreObj*>(mcj_check_null(self))->permits = permits;
}
void rt_Semaphore_init_IZ(McjObj* self, int32_t permits, int32_t /*fair*/) {
    static_cast<McjSemaphoreObj*>(mcj_check_null(self))->permits = permits;
}
void rt_Semaphore_acquire_I(McjObj* self, int32_t permits) {
    auto* s = static_cast<McjSemaphoreObj*>(mcj_check_null(self));
    if (permits < 0) mcj_throw_iae("permits < 0");
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    std::unique_lock<std::mutex> lk(s->mu);
    mcj_rt_internal::thread_set_waiting_cv(&s->cv);
    s->cv.wait(lk, [&]() { return s->permits >= permits || mcj_rt_internal::thread_is_interrupted(); });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        lk.unlock();
        mcj_throw_interrupted();
    }
    s->permits -= permits;
}
void rt_Semaphore_acquire(McjObj* self) { rt_Semaphore_acquire_I(self, 1); }
int32_t rt_Semaphore_tryAcquire(McjObj* self) {
    auto* s = static_cast<McjSemaphoreObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->permits > 0) {
        --s->permits;
        return 1;
    }
    return 0;
}
void rt_Semaphore_release_I(McjObj* self, int32_t permits) {
    auto* s = static_cast<McjSemaphoreObj*>(mcj_check_null(self));
    if (permits < 0) mcj_throw_iae("permits < 0");
    {
        std::lock_guard<std::mutex> lk(s->mu);
        s->permits += permits;
    }
    s->cv.notify_all();
}
void rt_Semaphore_release(McjObj* self) { rt_Semaphore_release_I(self, 1); }
int32_t rt_Semaphore_availablePermits(McjObj* self) {
    auto* s = static_cast<McjSemaphoreObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(s->mu);
    return s->permits;
}

// TimeUnit enum singletons
McjObj* mcj_time_unit(int32_t ordinal) {
    static std::once_flag once;
    static McjEnumBase* units[7] = {};
    static const char* names[7] = {
        "NANOSECONDS", "MICROSECONDS", "MILLISECONDS", "SECONDS", "MINUTES", "HOURS", "DAYS"
    };
    std::call_once(once, []() {
        for (int32_t i = 0; i < 7; ++i) {
            units[i] = new McjEnumBase(&MCJ_CLS_java_util_concurrent_TimeUnit);
            units[i]->enum_name = mcj_str_from_utf8(names[i]);
            units[i]->enum_ordinal = i;
            mcj_gc_pin_object(units[i]->enum_name);
        }
    });
    if (ordinal < 0 || ordinal >= 7) return units[2];
    return units[ordinal];
}
McjObj* rt_TimeUnit_values() {
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_util_concurrent_TimeUnit, 7);
    for (int32_t i = 0; i < 7; ++i) arr->elems[static_cast<size_t>(i)] = mcj_time_unit(i);
    return arr;
}

int64_t rt_TimeUnit_toNanos(McjObj* self, int64_t d) {
    return timeunit_to_nanos_raw(mcj_check_null(self), d);
}
int64_t rt_TimeUnit_toMicros(McjObj* self, int64_t d) {
    return timeunit_to_nanos_raw(mcj_check_null(self), d) / 1000LL;
}
int64_t rt_TimeUnit_toMillis(McjObj* self, int64_t d) {
    int32_t ord = static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal;
    switch (ord) {
        case 0: return d / 1000000LL;
        case 1: return d / 1000LL;
        case 2: return d;
        case 3: return sat_mul_i64(d, 1000LL);
        case 4: return sat_mul_i64(d, 60000LL);
        case 5: return sat_mul_i64(d, 3600000LL);
        case 6: return sat_mul_i64(d, 86400000LL);
        default: return d;
    }
}
int64_t rt_TimeUnit_toSeconds(McjObj* self, int64_t d) {
    int32_t ord = static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal;
    switch (ord) {
        case 0: return d / 1000000000LL;
        case 1: return d / 1000000LL;
        case 2: return d / 1000LL;
        case 3: return d;
        case 4: return sat_mul_i64(d, 60LL);
        case 5: return sat_mul_i64(d, 3600LL);
        case 6: return sat_mul_i64(d, 86400LL);
        default: return d;
    }
}
static int64_t timeunit_convert_ord(int64_t d, int32_t src, int32_t dst) {
    static constexpr int64_t kScale[7] = {
        1LL, 1000LL, 1000000LL, 1000000000LL,
        60000000000LL, 3600000000000LL, 86400000000000LL
    };
    if (src < 0 || src >= 7 || dst < 0 || dst >= 7 || src == dst) return d;
    if (src > dst) return sat_mul_i64(d, kScale[src] / kScale[dst]);
    return d / (kScale[dst] / kScale[src]);
}
int64_t rt_TimeUnit_toMinutes(McjObj* self, int64_t d) {
    return timeunit_convert_ord(d, static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal, 4);
}
int64_t rt_TimeUnit_toHours(McjObj* self, int64_t d) {
    return timeunit_convert_ord(d, static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal, 5);
}
int64_t rt_TimeUnit_toDays(McjObj* self, int64_t d) {
    return timeunit_convert_ord(d, static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal, 6);
}
int64_t rt_TimeUnit_convert(McjObj* self, int64_t d, McjObj* src) {
    int32_t dst_ord = static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal;
    int32_t src_ord = static_cast<McjEnumBase*>(mcj_check_null(src))->enum_ordinal;
    return timeunit_convert_ord(d, src_ord, dst_ord);
}
void rt_TimeUnit_sleep(McjObj* self, int64_t timeout) {
    if (timeout <= 0) return;
    int64_t ms = rt_TimeUnit_toMillis(self, timeout);
    int64_t ns = 0;
    int32_t ord = static_cast<McjEnumBase*>(mcj_check_null(self))->enum_ordinal;
    if (ord == 0) ns = timeout - ms * 1000000LL;
    else if (ord == 1) ns = (timeout - ms * 1000LL) * 1000LL;
    if (ns < 0) ns = 0;
    if (ns > 999999) ns = 999999;
    rt_Thread_sleep_JI(ms, static_cast<int32_t>(ns));
}

// LinkedBlockingQueue (also backs ArrayBlockingQueue, LinkedBlockingDeque, LinkedTransferQueue, SynchronousQueue)
struct McjLbqObj : McjObj {
    std::mutex mu;
    std::condition_variable not_empty;
    std::condition_variable not_full;
    std::deque<McjObj*> q;
    int32_t capacity = std::numeric_limits<int32_t>::max();
    explicit McjLbqObj(const McjClassInfo* k = &MCJ_CLS_java_util_concurrent_LinkedBlockingQueue) : McjObj(k) {}
    void mcj_trace(McjGcVisitor& v) override {
        for (McjObj* e : q) v.visit(e);
    }
    McjObj* j_iterator() override {
        if (klass && klass->cls_id == MCJ_CID_SYNCHRONOUS_QUEUE) {
            return rt_Collections_emptyIterator();
        }
        auto* l = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
        {
            std::lock_guard<std::mutex> lk(mu);
            McjGcDeferGuard _gd;
            l->items.assign(q.begin(), q.end());
        }
        return l->j_iterator();
    }
    McjString* j_toString() override {
        std::lock_guard<std::mutex> lk(mu);
        std::string out = "[";
        for (size_t i = 0; i < q.size(); ++i) {
            if (i) out += ", ";
            out += mcj_obj_to_utf8(q[i]);
        }
        out += "]";
        return mcj_str_from_utf8(out);
    }
};

McjObj* mcj_new_LinkedBlockingQueue() { return mcj_alloc<McjLbqObj>(&MCJ_CLS_java_util_concurrent_LinkedBlockingQueue); }
McjObj* mcj_new_ArrayBlockingQueue() { return mcj_alloc<McjLbqObj>(&MCJ_CLS_java_util_concurrent_ArrayBlockingQueue); }
McjObj* mcj_new_LinkedBlockingDeque() { return mcj_alloc<McjLbqObj>(&MCJ_CLS_java_util_concurrent_LinkedBlockingDeque); }
McjObj* mcj_new_LinkedTransferQueue() { return mcj_alloc<McjLbqObj>(&MCJ_CLS_java_util_concurrent_LinkedTransferQueue); }
McjObj* mcj_new_SynchronousQueue() {
    auto* sq = mcj_alloc<McjLbqObj>(&MCJ_CLS_java_util_concurrent_SynchronousQueue);
    sq->capacity = 0;
    return sq;
}
void rt_LBQ_init(McjObj* self) { mcj_check_null(self); }
void rt_LBQ_init_Z(McjObj* self, int32_t /*fair*/) { mcj_check_null(self); }
void rt_LBQ_init_I(McjObj* self, int32_t cap) {
    auto* lbq = static_cast<McjLbqObj*>(mcj_check_null(self));
    if (cap <= 0) mcj_throw_iae("capacity must be positive");
    lbq->capacity = cap;
}
void rt_LBQ_init_IZ(McjObj* self, int32_t cap, int32_t /*fair*/) { rt_LBQ_init_I(self, cap); }
namespace mcj_rt_internal {
bool lbq_offer(McjObj* o, McjObj* e);
}
void rt_LBQ_init_Col(McjObj* self, McjObj* col) {
    mcj_check_null(self);
    mcj_check_null(col);
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) {
        McjObj* e = mcj_check_null(it->j_next());
        if (!mcj_rt_internal::lbq_offer(self, e)) mcj_throw_ise("Queue full");
    }
}
void rt_LBQ_init_IZCol(McjObj* self, int32_t cap, int32_t fair, McjObj* col) {
    rt_LBQ_init_IZ(self, cap, fair);
    mcj_check_null(col);
    McjObj* it = col->j_iterator();
    while (it->j_hasNext()) {
        McjObj* e = mcj_check_null(it->j_next());
        if (!mcj_rt_internal::lbq_offer(self, e)) mcj_throw_iae("Collection exceeds capacity");
    }
}
void rt_LBQ_put(McjObj* self, McjObj* e) {
    auto* lbq = static_cast<McjLbqObj*>(mcj_check_null(self));
    mcj_check_null(e);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    std::unique_lock<std::mutex> lk(lbq->mu);
    mcj_rt_internal::thread_set_waiting_cv(&lbq->not_full);
    lbq->not_full.wait(lk, [&]() {
        return static_cast<int32_t>(lbq->q.size()) < lbq->capacity ||
               mcj_rt_internal::thread_is_interrupted();
    });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        lk.unlock();
        mcj_throw_interrupted();
    }
    { McjGcDeferGuard _gd; lbq->q.push_back(e); }
    lk.unlock();
    lbq->not_empty.notify_one();
}
McjObj* rt_LBQ_take(McjObj* self) {
    auto* lbq = static_cast<McjLbqObj*>(mcj_check_null(self));
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    std::unique_lock<std::mutex> lk(lbq->mu);
    mcj_rt_internal::thread_set_waiting_cv(&lbq->not_empty);
    lbq->not_empty.wait(lk, [&]() {
        return !lbq->q.empty() || mcj_rt_internal::thread_is_interrupted();
    });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        lk.unlock();
        mcj_throw_interrupted();
    }
    McjObj* e = lbq->q.front();
    { McjGcDeferGuard _gd; lbq->q.pop_front(); }
    lk.unlock();
    lbq->not_full.notify_one();
    return e;
}

namespace mcj_rt_internal {
bool is_lbq(McjObj* o) {
    if (!o || !o->klass) return false;
    int32_t id = o->klass->cls_id;
    return id == MCJ_CID_LINKED_BLOCKING_QUEUE || id == MCJ_CID_ARRAY_BLOCKING_QUEUE ||
           id == MCJ_CID_LINKED_BLOCKING_DEQUE || id == MCJ_CID_LINKED_TRANSFER_QUEUE ||
           id == MCJ_CID_SYNCHRONOUS_QUEUE;
}
int32_t lbq_size(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    std::lock_guard<std::mutex> lk(lbq->mu);
    return static_cast<int32_t>(lbq->q.size());
}
bool lbq_offer(McjObj* o, McjObj* e) {
    mcj_check_null(e);
    auto* lbq = static_cast<McjLbqObj*>(o);
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        if (static_cast<int32_t>(lbq->q.size()) >= lbq->capacity) return false;
        { McjGcDeferGuard _gd; lbq->q.push_back(e); }
    }
    lbq->not_empty.notify_one();
    return true;
}
bool lbq_offer_first(McjObj* o, McjObj* e) {
    mcj_check_null(e);
    auto* lbq = static_cast<McjLbqObj*>(o);
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        if (static_cast<int32_t>(lbq->q.size()) >= lbq->capacity) return false;
        { McjGcDeferGuard _gd; lbq->q.push_front(e); }
    }
    lbq->not_empty.notify_one();
    return true;
}
McjObj* lbq_poll(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    McjObj* e = nullptr;
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        if (lbq->q.empty()) return nullptr;
        e = lbq->q.front();
        { McjGcDeferGuard _gd; lbq->q.pop_front(); }
    }
    lbq->not_full.notify_one();
    return e;
}
McjObj* lbq_poll_last(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    McjObj* e = nullptr;
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        if (lbq->q.empty()) return nullptr;
        e = lbq->q.back();
        { McjGcDeferGuard _gd; lbq->q.pop_back(); }
    }
    lbq->not_full.notify_one();
    return e;
}
McjObj* lbq_peek(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    std::lock_guard<std::mutex> lk(lbq->mu);
    return lbq->q.empty() ? nullptr : lbq->q.front();
}
McjObj* lbq_peek_last(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    std::lock_guard<std::mutex> lk(lbq->mu);
    return lbq->q.empty() ? nullptr : lbq->q.back();
}
bool lbq_contains(McjObj* o, McjObj* e) {
    if (!e) return false;
    auto* lbq = static_cast<McjLbqObj*>(o);
    std::lock_guard<std::mutex> lk(lbq->mu);
    for (McjObj* x : lbq->q) {
        if (x == e || (x && x->j_equals(e))) return true;
    }
    return false;
}
bool lbq_remove(McjObj* o, McjObj* e) {
    if (!e) return false;
    auto* lbq = static_cast<McjLbqObj*>(o);
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        for (auto it = lbq->q.begin(); it != lbq->q.end(); ++it) {
            if (*it == e || (*it && (*it)->j_equals(e))) {
                { McjGcDeferGuard _gd; lbq->q.erase(it); }
                removed = true;
                break;
            }
        }
    }
    if (removed) lbq->not_full.notify_one();
    return removed;
}
void lbq_clear(McjObj* o) {
    auto* lbq = static_cast<McjLbqObj*>(o);
    {
        std::lock_guard<std::mutex> lk(lbq->mu);
        { McjGcDeferGuard _gd; lbq->q.clear(); }
    }
    lbq->not_full.notify_all();
}
} // namespace mcj_rt_internal

// ===========================================================================
// 5. Executors / ExecutorService / Future
// ===========================================================================
struct McjFutureObj : McjObj {
    // 0 = pending, 1 = completing, 2 = done, 3 = cancelled
    std::atomic<uint8_t> state{0};
    std::atomic<uint32_t> waiters{0};
    std::mutex mu;
    std::condition_variable cv;
    McjObj* result = nullptr;
    McjObj* exception = nullptr;
    McjFutureObj() : McjObj(&MCJ_CLS_java_util_concurrent_Future) {}
    void mcj_trace(McjGcVisitor& v) override {
        v.visit(result);
        v.visit(exception);
    }
};

struct McjExecutorTask {
    McjObj* runnable = nullptr;
    McjObj* callable = nullptr;
    McjFutureObj* future = nullptr;
};

static inline void exec_cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

static inline void exec_lock(std::mutex& mu) {
    if (mu.try_lock()) [[likely]] return;
    for (int i = 0; i < 64; ++i) {
        exec_cpu_relax();
        if (mu.try_lock()) return;
    }
    mu.lock();
}

struct McjExecutorImpl {
    // Let a few workers cover the join-to-submit gap without all racing
    // for the queue on the first submission of the next wave.
    static constexpr int32_t kMaxSpinners = 4;
    static constexpr int kIdleSpins = 2048;
    std::mutex mu;
#if defined(__linux__) || defined(__ANDROID__)
    // Single-word futex sequence avoids pthread_cond_t's internal lock & double-futex
    // wakeup overhead on high-rate short-task fanouts.
    std::atomic<uint32_t> wake_seq{0};
    static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t) &&
                  alignof(std::atomic<uint32_t>) == alignof(uint32_t));
#else
    std::condition_variable cv;
#endif
    std::condition_variable term_cv;
    std::deque<McjExecutorTask> tasks;
    std::vector<std::thread> workers;
    std::vector<McjObj*> factory_threads;
    int32_t core_pool_size = 1;
    int32_t max_workers = 1;
    int32_t active_workers = 0;
    int32_t spawning_workers = 0;
    int32_t idle_workers = 0;
    int32_t pending_wakes = 0;
    std::atomic<int32_t> running_tasks{0};
    int64_t keep_alive_nanos = 0;
    bool allow_core_timeout = false;
    bool shutdown_flag = false;
    bool terminated = false;
    std::atomic<int32_t> spinning_workers{0};
    std::atomic<size_t> pending_tasks{0};
    std::atomic<bool> shutdown_atomic{false};
    McjExecutorObj* owner = nullptr; // owning McjExecutorObj (never a non-owning wrapper)
    McjObj* work_queue = nullptr;
    McjObj* thread_factory = nullptr;
    McjObj* rejected_handler = nullptr;

    explicit McjExecutorImpl(int32_t n)
        : core_pool_size(n > 0 ? n : 1), max_workers(n > 0 ? n : 1) {}

    void bump_wake_locked() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
        wake_seq.fetch_add(1u, std::memory_order_release);
#endif
    }
    void notify_one_unlocked() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
        (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&wake_seq),
                        FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#else
        cv.notify_one();
#endif
    }
    void notify_all_unlocked() noexcept {
#if defined(__linux__) || defined(__ANDROID__)
        (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&wake_seq),
                        FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#else
        cv.notify_all();
#endif
    }
};

McjExecutorObj::McjExecutorObj(const McjClassInfo* k)
    : McjObj(k), impl(new McjExecutorImpl(1)) {
    impl->owner = this;
    ensure_thread_gc_hook();
}

McjExecutorObj::McjExecutorObj(const McjClassInfo* k, int32_t max_workers)
    : McjObj(k), impl(new McjExecutorImpl(max_workers)) {
    impl->owner = this;
    ensure_thread_gc_hook();
}

McjExecutorObj::~McjExecutorObj() {
    if (!impl) return;
    std::vector<std::thread> to_detach;
    {
        std::lock_guard<std::mutex> lk(impl->mu);
        impl->shutdown_flag = true;
        impl->shutdown_atomic.store(true, std::memory_order_release);
        impl->bump_wake_locked();
        to_detach.swap(impl->workers);
    }
    impl->notify_all_unlocked();
    for (auto& w : to_detach) {
        if (w.joinable()) w.detach();
    }
    delete impl;
    impl = nullptr;
}

void McjExecutorObj::mcj_trace(McjGcVisitor& v) {
    if (!impl) return;
    if (impl->work_queue) v.visit(impl->work_queue);
    if (impl->thread_factory) v.visit(impl->thread_factory);
    if (impl->rejected_handler) v.visit(impl->rejected_handler);
    for (McjObj* t : impl->factory_threads) {
        if (t) v.visit(t);
    }
    for (const auto& t : impl->tasks) {
        if (t.runnable) v.visit(t.runnable);
        if (t.callable) v.visit(t.callable);
        if (t.future) v.visit(t.future);
    }
}

static McjObj* invoke_callable(McjObj* callable) {
    if (!callable) mcj_throw_npe();
    for (const McjClassInfo* ci = callable->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && std::strcmp(m.name, "call") == 0 &&
                std::strcmp(m.desc, "()Ljava/lang/Object;") == 0) {
                return m.invoke(callable, nullptr, 0).r;
            }
        }
    }
    return callable->j_get();
}

static McjObj* invoke_thread_factory(McjObj* tf, McjObj* runnable) {
    mcj_check_null(tf);
    for (const McjClassInfo* ci = tf->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, "newThread") == 0 &&
                std::strcmp(m.desc, "(Ljava/lang/Runnable;)Ljava/lang/Thread;") == 0) {
                McjSlot arg{};
                arg.r = runnable;
                return m.invoke(tf, &arg, 1).r;
            }
        }
    }
    if (tf->klass && tf->klass->hooks && tf->klass->hooks->j_apply) {
        return tf->j_apply(runnable);
    }
    mcj_throw_uoe("ThreadFactory.newThread(Runnable) not retained by AOT");
}

[[noreturn]] static void throw_rejected_execution(const char* msg) {
    auto* re = mcj_alloc<McjThrowable>(&MCJ_CLS_java_util_concurrent_RejectedExecutionException,
                                       msg ? mcj_str_from_utf8(msg) : nullptr, nullptr);
    mcj_throw(re);
}

static void invoke_rejected_handler(McjObj* handler, McjObj* runnable, McjObj* executor) {
    if (!handler) throw_rejected_execution("ExecutorService has been shut down");
    for (const McjClassInfo* ci = handler->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, "rejectedExecution") == 0 &&
                std::strcmp(m.desc, "(Ljava/lang/Runnable;Ljava/util/concurrent/ThreadPoolExecutor;)V") == 0) {
                McjSlot args[2]{};
                args[0].r = runnable;
                args[1].r = executor;
                m.invoke(handler, args, 2);
                return;
            }
        }
    }
    if (mcj_instanceof(handler, &MCJ_CLS_java_util_concurrent_ThreadPoolExecutor_CallerRunsPolicy)) {
        if (!rt_ExecutorService_isShutdown(executor)) {
            mcj_check_null(runnable)->j_run();
        }
        return;
    }
    if (handler->klass && handler->klass->hooks && handler->klass->hooks->j_biAccept) {
        handler->j_biAccept(runnable, executor);
        return;
    }
    throw_rejected_execution("Task rejected");
}

static thread_local McjExecutorObj* tl_cur_executor = nullptr;

static void run_executor_task(const McjExecutorTask& task) {
    if (task.future && task.future->state.load(std::memory_order_acquire) != 0) {
        return;
    }
    McjObj* res = nullptr;
    McjObj* err = nullptr;
    try {
        if (task.runnable) {
            task.runnable->j_run();
        } else if (task.callable) {
            res = invoke_callable(task.callable);
        }
    } catch (McjObj* e) {
        err = e;
    } catch (...) {
    }
    if (task.future) {
        McjGcKeep _kr(res);
        McjGcKeep _ke(err);
        uint8_t exp = 0;
        if (task.future->state.compare_exchange_strong(exp, 1, std::memory_order_acq_rel)) {
            task.future->result = res;
            task.future->exception = err;
            // seq_cst pairs with waiters.fetch_add(1, seq_cst) in rt_Future_get.
            task.future->state.store(2, std::memory_order_seq_cst);
            if (task.future->waiters.load(std::memory_order_seq_cst) > 0) [[unlikely]] {
                std::lock_guard<std::mutex> flk(task.future->mu);
                task.future->cv.notify_all();
            }
        }
    } else if (err) {
        mcj_print_uncaught_exception(err);
    }
}

static void run_executor_worker_loop(McjExecutorObj* ex) {
    McjExecutorImpl* imp = ex->impl;
    tl_cur_executor = ex;
    bool erase_from_registry = false;
    while (true) {
        McjExecutorTask task;
        bool have_task = false;
        if (imp->pending_tasks.load(std::memory_order_acquire) == 0 &&
            !imp->shutdown_atomic.load(std::memory_order_acquire)) {
            int32_t sp = imp->spinning_workers.load(std::memory_order_relaxed);
            while (sp < McjExecutorImpl::kMaxSpinners &&
                   !imp->spinning_workers.compare_exchange_weak(
                       sp, sp + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            }
            if (sp < McjExecutorImpl::kMaxSpinners) {
                for (int i = 0; i < McjExecutorImpl::kIdleSpins; ++i) {
                    if (imp->pending_tasks.load(std::memory_order_acquire) > 0 ||
                        imp->shutdown_atomic.load(std::memory_order_acquire)) {
                        break;
                    }
                    exec_cpu_relax();
                }
                imp->spinning_workers.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
        {
            exec_lock(imp->mu);
            std::unique_lock<std::mutex> lk(imp->mu, std::adopt_lock);
            while (imp->tasks.empty() && !imp->shutdown_flag) {
                ++imp->idle_workers;
#if defined(__linux__) || defined(__ANDROID__)
                uint32_t seq = imp->wake_seq.load(std::memory_order_relaxed);
                std::mutex* mp = lk.release();
                mp->unlock();
                (void)::syscall(SYS_futex, reinterpret_cast<uint32_t*>(&imp->wake_seq),
                                FUTEX_WAIT_PRIVATE, seq, nullptr, nullptr, 0);
                exec_lock(*mp);
                lk = std::unique_lock<std::mutex>(*mp, std::adopt_lock);
#else
                imp->cv.wait(lk);
#endif
                --imp->idle_workers;
                if (imp->pending_wakes > 0) --imp->pending_wakes;
            }
            if (imp->tasks.empty() && imp->shutdown_flag) {
                --imp->active_workers;
                if (imp->active_workers == 0 && imp->spawning_workers == 0) {
                    imp->terminated = true;
                    imp->term_cv.notify_all();
                    erase_from_registry = true;
                }
                break;
            }
            task = imp->tasks.front();
            { McjGcDeferGuard _gd; imp->tasks.pop_front(); }
            imp->pending_tasks.store(imp->tasks.size(), std::memory_order_release);
            imp->running_tasks.fetch_add(1, std::memory_order_relaxed);
            have_task = true;
        }
        if (have_task) {
            struct ActiveGuard {
                McjExecutorImpl* imp;
                ~ActiveGuard() { imp->running_tasks.fetch_sub(1, std::memory_order_release); }
            } ag{imp};
            run_executor_task(task);
        }
    }
    tl_cur_executor = nullptr;
    if (erase_from_registry) {
        McjExecutorObj* owner = imp->owner ? imp->owner : ex;
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> rlk(reg.mu);
        reg.live_executors.erase(owner);
    }
}

static const McjClassInfo* const kWorkerRunnableIfaces[] = { &MCJ_CLS_java_lang_Runnable };
static const McjClassInfo kWorkerRunnableCls = {
    0,
    "java/util/concurrent/ThreadPoolExecutor$Worker",
    "java.util.concurrent.ThreadPoolExecutor$Worker",
    MCJ_ACC_FINAL,
    &MCJ_CLS_java_lang_Object,
    kWorkerRunnableIfaces,
    1,
    nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjObj),
    nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr,
};

struct McjExecutorWorkerRunnable : McjObj {
    McjExecutorObj* ex = nullptr;
    std::atomic<bool> entered{false};
    explicit McjExecutorWorkerRunnable(McjExecutorObj* e) : McjObj(&kWorkerRunnableCls), ex(e) {}
    void j_run() override {
        if (!ex || entered.exchange(true, std::memory_order_acq_rel)) return;
        run_executor_worker_loop(ex);
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (ex) v.visit(ex);
    }
};

struct McjRejectedCallableRunnable : McjObj {
    McjObj* callable = nullptr;
    McjFutureObj* future = nullptr;
    McjRejectedCallableRunnable(McjObj* c, McjFutureObj* f)
        : McjObj(&kWorkerRunnableCls), callable(c), future(f) {}
    void j_run() override {
        run_executor_task(McjExecutorTask{nullptr, callable, future});
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (callable) v.visit(callable);
        if (future) v.visit(future);
    }
};

static void finish_factory_spawn(McjExecutorObj* ex, bool started, McjObj* failed_thread) {
    McjExecutorImpl* imp = ex->impl;
    std::lock_guard<std::mutex> lk(imp->mu);
    if (failed_thread) {
        McjGcDeferGuard _gd;
        for (auto it = imp->factory_threads.begin(); it != imp->factory_threads.end(); ++it) {
            if (*it == failed_thread) {
                imp->factory_threads.erase(it);
                break;
            }
        }
    }
    if (!started) {
        --imp->active_workers;
    }
    --imp->spawning_workers;
    if (imp->active_workers == 0 && imp->spawning_workers == 0) {
        if (imp->shutdown_flag && imp->tasks.empty()) {
            imp->terminated = true;
            imp->term_cv.notify_all();
        }
        // Erase under imp->mu (matching imp->mu -> reg.mu order in enqueue_task) so a
        // concurrent enqueue_task on a non-shutdown pool cannot insert before our erase.
        McjExecutorObj* owner = imp->owner ? imp->owner : ex;
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> rlk(reg.mu);
        reg.live_executors.erase(owner);
    }
}

static void spawn_factory_executor_worker(McjExecutorObj* ex, McjObj* tf) {
    McjGcKeep _kex(ex);
    McjGcKeep _ktf(tf);
    McjObj* t = nullptr;
    bool pushed = false;
    bool finished = false;
    try {
        auto* wr = mcj_alloc<McjExecutorWorkerRunnable>(ex);
        McjGcKeep _kwr(wr);
        t = invoke_thread_factory(tf, wr);
        McjGcKeep _kt(t);
        if (!t) {
            finish_factory_spawn(ex, false, nullptr);
            finished = true;
            return;
        }
        if (!mcj_instanceof(t, &MCJ_CLS_java_lang_Thread)) {
            mcj_checkcast(t, &MCJ_CLS_java_lang_Thread);
            finish_factory_spawn(ex, false, nullptr);
            finished = true;
            return;
        }
        {
            std::lock_guard<std::mutex> lk(ex->impl->mu);
            McjGcDeferGuard _gd;
            ex->impl->factory_threads.push_back(t);
            pushed = true;
        }
        rt_Thread_start(t);
        finish_factory_spawn(ex, true, nullptr);
        finished = true;
    } catch (...) {
        if (!finished) {
            finish_factory_spawn(ex, false, pushed ? t : nullptr);
            finished = true;
        }
        throw;
    }
}

static void spawn_executor_worker_locked(McjExecutorObj* ex) {
    McjExecutorImpl* imp = ex->impl;
    McjExecutorObj* owner = imp->owner ? imp->owner : ex;
    mcj_rt_internal::active_threads().fetch_add(1, std::memory_order_acq_rel);
    if (imp->active_workers == 0 && imp->spawning_workers == 0) {
        auto& reg = thread_registry();
        std::lock_guard<std::mutex> rlk(reg.mu);
        reg.live_executors.insert(owner);
    }
    ++imp->active_workers;
    imp->workers.emplace_back([owner]() {
#if MCJ_GC_MODE != 0
        mcj_gc_register_current_thread();
#endif
        run_executor_worker_loop(owner);
        mcj_rt_internal::active_threads().fetch_sub(1, std::memory_order_acq_rel);
#if MCJ_GC_MODE != 0
        mcj_gc_unregister_current_thread();
#endif
    });
}

static McjObj* enqueue_task(McjObj* self, McjObj* runnable, McjObj* callable, bool make_future) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    if (!runnable && !callable) mcj_throw_npe();
    McjGcKeep _kex(ex);
    McjGcKeep _kr(runnable);
    McjGcKeep _kc(callable);
    McjExecutorImpl* imp = ex->impl;
    McjExecutorObj* owner = (imp && imp->owner) ? imp->owner : ex;
    McjGcKeep _kown(owner);
    McjFutureObj* fut = make_future ? mcj_alloc<McjFutureObj>() : nullptr;
    McjGcKeep _kf(fut);
    bool wake = false;
    bool rejected = false;
    McjObj* handler = nullptr;
    McjObj* spawn_tf = nullptr;
    {
        exec_lock(imp->mu);
        std::lock_guard<std::mutex> lk(imp->mu, std::adopt_lock);
        if (imp->shutdown_flag) {
            rejected = true;
            handler = imp->rejected_handler;
        } else {
            { McjGcDeferGuard _gd; imp->tasks.push_back(McjExecutorTask{runnable, callable, fut}); }
            size_t qsz = imp->tasks.size();
            imp->pending_tasks.store(qsz, std::memory_order_release);
            int32_t spin = imp->spinning_workers.load(std::memory_order_acquire);
            if (imp->active_workers < imp->max_workers &&
                static_cast<size_t>(imp->idle_workers + spin) < qsz) {
                if (imp->thread_factory) {
                    if (imp->active_workers == 0 && imp->spawning_workers == 0) {
                        auto& reg = thread_registry();
                        std::lock_guard<std::mutex> rlk(reg.mu);
                        reg.live_executors.insert(owner);
                    }
                    ++imp->active_workers;
                    ++imp->spawning_workers;
                    spawn_tf = imp->thread_factory;
                } else {
                    spawn_executor_worker_locked(owner);
                }
            }
            if (imp->idle_workers > imp->pending_wakes &&
                static_cast<size_t>(spin + imp->pending_wakes) < qsz) {
                ++imp->pending_wakes;
                imp->bump_wake_locked();
                wake = true;
            }
        }
    }
    if (rejected) {
        McjGcKeep _kh(handler);
        McjObj* rej_runnable = runnable;
        if (!rej_runnable && callable) {
            rej_runnable = mcj_alloc<McjRejectedCallableRunnable>(callable, fut);
        }
        McjGcKeep _krr(rej_runnable);
        invoke_rejected_handler(handler, rej_runnable, owner);
        return fut;
    }
    if (wake) imp->notify_one_unlocked();
    if (spawn_tf) {
        spawn_factory_executor_worker(owner, spawn_tf);
    }
    return fut;
}

McjObj* rt_Executors_newFixedThreadPool(int32_t n) {
    if (n <= 0) mcj_throw_iae("nThreads <= 0");
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ExecutorService, n);
}
McjObj* rt_Executors_newSingleThreadExecutor() {
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ExecutorService, 1);
}
McjObj* rt_Executors_newCachedThreadPool() {
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ExecutorService, 32);
}
McjObj* rt_Executors_newFixedThreadPool_ITF(int32_t n, McjObj* tf) {
    if (n <= 0) mcj_throw_iae("nThreads <= 0");
    mcj_check_null(tf);
    McjGcKeep _ktf(tf);
    auto* ex = mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ExecutorService, n);
    ex->impl->thread_factory = tf;
    return ex;
}
McjObj* rt_Executors_newSingleThreadExecutor_TF(McjObj* tf) {
    return rt_Executors_newFixedThreadPool_ITF(1, tf);
}
McjObj* rt_Executors_newCachedThreadPool_TF(McjObj* tf) {
    return rt_Executors_newFixedThreadPool_ITF(32, tf);
}

namespace {
struct McjDefaultThreadFactoryObj;
static McjSlot default_tf_new_thread_tramp(McjObj* self, const McjSlot* args, int32_t nargs);
static const McjClassInfo* const kDefaultTfIfaces[] = { &MCJ_CLS_java_util_concurrent_ThreadFactory };
static const McjMethodInfo kDefaultTfMethods[1] = {
    {"newThread", "(Ljava/lang/Runnable;)Ljava/lang/Thread;", MCJ_ACC_PUBLIC, default_tf_new_thread_tramp},
};
static const McjClassInfo kDefaultThreadFactoryCls = {
    MCJ_CID_DEFAULT_THREAD_FACTORY,
    "java/util/concurrent/Executors$DefaultThreadFactory",
    "java.util.concurrent.Executors$DefaultThreadFactory",
    MCJ_ACC_FINAL,
    &MCJ_CLS_java_lang_Object,
    kDefaultTfIfaces, 1,
    nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjObj),
    nullptr, nullptr,
    nullptr, 0,
    kDefaultTfMethods, 1,
    nullptr, nullptr,
};
struct McjDefaultThreadFactoryObj : McjObj {
    int32_t pool_num = 1;
    std::atomic<int32_t> thread_num{1};
    explicit McjDefaultThreadFactoryObj(int32_t pn) : McjObj(&kDefaultThreadFactoryCls), pool_num(pn) {}
};
static McjSlot default_tf_new_thread_tramp(McjObj* self, const McjSlot* args, int32_t nargs) {
    auto* tf = static_cast<McjDefaultThreadFactoryObj*>(mcj_check_null(self));
    McjObj* runnable = (nargs >= 1 && args) ? args[0].r : nullptr;
    McjGcKeep _ktf(tf);
    McjGcKeep _kr(runnable);
    int32_t tid = tf->thread_num.fetch_add(1, std::memory_order_relaxed);
    std::string nm = "pool-" + std::to_string(tf->pool_num) + "-thread-" + std::to_string(tid);
    McjObj* name_obj = mcj_str_from_utf8(nm);
    McjGcKeep _kn(name_obj);
    McjObj* th = mcj_new_Thread();
    McjGcKeep _kth(th);
    rt_Thread_init_RS(th, runnable, name_obj);
    McjSlot out{};
    out.r = th;
    return out;
}
struct McjRunnableCallableObj : McjObj {
    McjObj* task = nullptr;
    McjObj* result = nullptr;
    McjRunnableCallableObj(McjObj* t, McjObj* r)
        : McjObj(&MCJ_CLS_java_util_concurrent_Callable), task(t), result(r) {}
    McjObj* j_get() override {
        McjGcKeep _kt(task);
        McjGcKeep _kr(result);
        if (task) task->j_run();
        return result;
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (task) v.visit(task);
        if (result) v.visit(result);
    }
};
struct McjUnconfigurableExecutorObj : McjExecutorObj {
    McjExecutorObj* delegate = nullptr;
    explicit McjUnconfigurableExecutorObj(McjExecutorObj* d)
        : McjExecutorObj(&MCJ_CLS_java_util_concurrent_ExecutorService, d ? d->impl : nullptr),
          delegate(d) {}
    ~McjUnconfigurableExecutorObj() override { impl = nullptr; } // delegate owns impl
    void mcj_trace(McjGcVisitor& v) override {
        if (delegate) v.visit(delegate);
    }
};
} // namespace

McjObj* rt_Executors_defaultThreadFactory() {
    static std::atomic<int32_t> g_pool_num{1};
    return mcj_alloc<McjDefaultThreadFactoryObj>(g_pool_num.fetch_add(1, std::memory_order_relaxed));
}
McjObj* rt_Executors_callable_RO(McjObj* task, McjObj* result) {
    mcj_check_null(task);
    McjGcKeep _kt(task);
    McjGcKeep _kr(result);
    return mcj_alloc<McjRunnableCallableObj>(task, result);
}
McjObj* rt_Executors_unconfigurableExecutorService(McjObj* exec) {
    mcj_check_null(exec);
    auto* ex = dynamic_cast<McjExecutorObj*>(exec);
    if (!ex || !ex->impl) {
        mcj_throw_uoe("Executors.unconfigurableExecutorService requires a built-in ExecutorService");
    }
    McjGcKeep _ke(ex);
    return mcj_alloc<McjUnconfigurableExecutorObj>(ex);
}
McjObj* rt_Callable_call(McjObj* self) {
    return invoke_callable(self);
}
McjObj* rt_ThreadFactory_newThread(McjObj* self, McjObj* runnable) {
    return invoke_thread_factory(self, runnable);
}

void rt_ExecutorService_execute(McjObj* self, McjObj* runnable) {
    enqueue_task(self, runnable, nullptr, false);
}
McjObj* rt_ExecutorService_submit_R(McjObj* self, McjObj* runnable) {
    return enqueue_task(self, runnable, nullptr, true);
}
McjObj* rt_ExecutorService_submit_C(McjObj* self, McjObj* callable) {
    return enqueue_task(self, nullptr, callable, true);
}
void rt_ExecutorService_shutdown(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    McjExecutorImpl* imp = ex->impl;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(imp->mu);
        imp->shutdown_flag = true;
        imp->shutdown_atomic.store(true, std::memory_order_release);
        if (imp->active_workers == 0 && imp->spawning_workers == 0 && imp->tasks.empty()) {
            imp->terminated = true;
            imp->term_cv.notify_all();
        }
        wake = (imp->idle_workers > 0);
        if (wake) imp->bump_wake_locked();
    }
    if (wake) imp->notify_all_unlocked();
}
int32_t rt_ExecutorService_awaitTermination(McjObj* self, int64_t timeout, McjObj* unit) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    McjGcKeep _kex(ex);
    McjExecutorImpl* imp = ex->impl;
    mcj_check_null(unit);
    int64_t nanos = timeunit_to_nanos_raw(unit, timeout);
    if (nanos < 0) nanos = 0;
    std::unique_lock<std::mutex> lk(imp->mu);
    mcj_rt_internal::thread_set_waiting_cv(&imp->term_cv);
    imp->term_cv.wait_for(lk, std::chrono::nanoseconds(nanos), [&]() {
        return imp->terminated || mcj_rt_internal::thread_is_interrupted();
    });
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    bool done = imp->terminated;
    bool intr = mcj_rt_internal::thread_check_and_clear_interrupt();
    std::vector<std::thread> to_join;
    if (done) to_join.swap(imp->workers);
    lk.unlock();
    for (auto& w : to_join) {
        if (w.joinable()) w.join();
    }
    if (done && !intr) {
        while (true) {
            McjObj* ft = nullptr;
            {
                std::lock_guard<std::mutex> flk(imp->mu);
                if (imp->factory_threads.empty()) break;
                ft = imp->factory_threads.back();
                McjGcDeferGuard _gd;
                imp->factory_threads.pop_back();
            }
            if (ft && ft != tl_current_thread) {
                McjGcKeep _kft(ft);
                try {
                    rt_Thread_join(ft);
                } catch (McjObj*) {
                    intr = true;
                    break;
                }
            }
        }
    }
    if (intr) mcj_throw_interrupted();
    return done ? 1 : 0;
}
int32_t rt_ExecutorService_isShutdown(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    return ex->impl->shutdown_atomic.load(std::memory_order_acquire) ? 1 : 0;
}
int32_t rt_ExecutorService_isTerminated(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->terminated ? 1 : 0;
}

static int64_t clamp_wait_nanos(int64_t nanos) noexcept {
    if (nanos <= 0) return 0;
    // Cap at 1 year to prevent steady_clock::now() + LLONG_MAX signed overflow.
    constexpr int64_t kMaxWaitNs = int64_t(1000) * 1000 * 1000 * 60 * 60 * 24 * 365;
    return nanos > kMaxWaitNs ? kMaxWaitNs : nanos;
}

McjObj* rt_Future_get(McjObj* self) {
    McjObj* obj = mcj_check_null(self);
    if (auto* ft = dynamic_cast<McjFutureTaskObj*>(obj)) return rt_FutureTask_get(ft);
    auto* f = static_cast<McjFutureObj*>(obj);
    McjGcKeep _kf(f);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    uint8_t st = f->state.load(std::memory_order_acquire);
    // A submitter joining a wave often arrives just before publication. Give
    // short tasks a bounded chance to finish without registering a waiter.
    // Workers must instead help queued tasks immediately (including nesting).
    if (st < 2 && !tl_cur_executor) {
        for (int i = 0; i < 1024; ++i) {
            exec_cpu_relax();
            st = f->state.load(std::memory_order_acquire);
            if (st >= 2) break;
        }
        if (mcj_rt_internal::thread_is_interrupted() &&
            mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    }
    if (st >= 2) {
        if (st == 3) mcj_throw_ise("Task was cancelled");
        if (f->exception) throw_execution_exception(f->exception);
        return f->result;
    }
    // If called on an executor worker (e.g. nested ForkJoinPool submit + awaitFutures),
    // help execute queued tasks from the same pool to prevent thread-starvation deadlock.
    if (McjExecutorObj* ex = tl_cur_executor) {
        McjExecutorImpl* imp = ex->impl;
        while (true) {
            if (f->state.load(std::memory_order_acquire) >= 2) break;
            if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
            McjExecutorTask helped;
            bool got = false;
            if (imp->pending_tasks.load(std::memory_order_acquire) > 0) {
                std::lock_guard<std::mutex> elk(imp->mu);
                if (!imp->tasks.empty()) {
                    helped = imp->tasks.back();
                    { McjGcDeferGuard _gd; imp->tasks.pop_back(); }
                    imp->pending_tasks.store(imp->tasks.size(), std::memory_order_release);
                    got = true;
                }
            }
            if (got) {
                run_executor_task(helped);
                continue;
            }
            std::unique_lock<std::mutex> flk(f->mu);
            f->waiters.fetch_add(1, std::memory_order_seq_cst);
            mcj_rt_internal::thread_set_waiting_cv(&f->cv);
            f->cv.wait_for(flk, std::chrono::milliseconds(1), [&]() {
                return f->state.load(std::memory_order_seq_cst) >= 2 ||
                       mcj_rt_internal::thread_is_interrupted();
            });
            mcj_rt_internal::thread_set_waiting_cv(nullptr);
            f->waiters.fetch_sub(1, std::memory_order_release);
            if (f->state.load(std::memory_order_acquire) >= 2) break;
        }
    }
    st = f->state.load(std::memory_order_acquire);
    if (st < 2) {
        std::unique_lock<std::mutex> lk(f->mu);
        f->waiters.fetch_add(1, std::memory_order_seq_cst);
        mcj_rt_internal::thread_set_waiting_cv(&f->cv);
        f->cv.wait(lk, [&]() {
            return f->state.load(std::memory_order_seq_cst) >= 2 ||
                   mcj_rt_internal::thread_is_interrupted();
        });
        mcj_rt_internal::thread_set_waiting_cv(nullptr);
        f->waiters.fetch_sub(1, std::memory_order_release);
        if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
            lk.unlock();
            mcj_throw_interrupted();
        }
        st = f->state.load(std::memory_order_acquire);
    }
    if (st == 3) mcj_throw_ise("Task was cancelled");
    if (f->exception) throw_execution_exception(f->exception);
    return f->result;
}
McjObj* rt_Future_get_JTU(McjObj* self, int64_t timeout, McjObj* unit) {
    McjObj* obj = mcj_check_null(self);
    if (auto* ft = dynamic_cast<McjFutureTaskObj*>(obj)) return rt_FutureTask_get_JTU(ft, timeout, unit);
    mcj_check_null(unit);
    auto* f = static_cast<McjFutureObj*>(obj);
    McjGcKeep _kf(f);
    uint8_t st = f->state.load(std::memory_order_acquire);
    if (st < 2) {
        if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
        int64_t nanos = clamp_wait_nanos(timeunit_to_nanos_raw(unit, timeout));
        std::unique_lock<std::mutex> lk(f->mu);
        st = f->state.load(std::memory_order_acquire);
        if (st < 2) {
            if (nanos == 0) {
                lk.unlock();
                mcj_throw(mcj_new_TimeoutException());
            }
            f->waiters.fetch_add(1, std::memory_order_seq_cst);
            mcj_rt_internal::thread_set_waiting_cv(&f->cv);
            auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(nanos);
            f->cv.wait_until(lk, deadline, [&]() {
                return f->state.load(std::memory_order_seq_cst) >= 2 ||
                       mcj_rt_internal::thread_is_interrupted();
            });
            mcj_rt_internal::thread_set_waiting_cv(nullptr);
            f->waiters.fetch_sub(1, std::memory_order_release);
            if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
                lk.unlock();
                mcj_throw_interrupted();
            }
            st = f->state.load(std::memory_order_acquire);
            if (st < 2) {
                lk.unlock();
                mcj_throw(mcj_new_TimeoutException());
            }
        }
    }
    if (st == 3) mcj_throw(mcj_new_CancellationException());
    if (f->exception) throw_execution_exception(f->exception);
    return f->result;
}
int32_t rt_Future_isDone(McjObj* self) {
    McjObj* obj = mcj_check_null(self);
    if (auto* ft = dynamic_cast<McjFutureTaskObj*>(obj)) return rt_FutureTask_isDone(ft);
    auto* f = static_cast<McjFutureObj*>(obj);
    return f->state.load(std::memory_order_acquire) >= 2 ? 1 : 0;
}
int32_t rt_Future_isCancelled(McjObj* self) {
    McjObj* obj = mcj_check_null(self);
    if (auto* ft = dynamic_cast<McjFutureTaskObj*>(obj)) return rt_FutureTask_isCancelled(ft);
    auto* f = static_cast<McjFutureObj*>(obj);
    return f->state.load(std::memory_order_acquire) == 3 ? 1 : 0;
}
int32_t rt_Future_cancel(McjObj* self, int32_t may_interrupt) {
    McjObj* obj = mcj_check_null(self);
    if (auto* ft = dynamic_cast<McjFutureTaskObj*>(obj)) return rt_FutureTask_cancel(ft, may_interrupt);
    auto* f = static_cast<McjFutureObj*>(obj);
    uint8_t exp = 0;
    if (f->state.compare_exchange_strong(exp, 3, std::memory_order_seq_cst)) {
        if (f->waiters.load(std::memory_order_seq_cst) > 0) {
            std::lock_guard<std::mutex> lk(f->mu);
            f->cv.notify_all();
        }
        return 1;
    }
    return 0;
}

// java.util.concurrent.FutureTask
namespace {
enum FtState : int32_t {
    FT_NEW = 0,
    FT_COMPLETING = 1,
    FT_NORMAL = 2,
    FT_EXCEPTIONAL = 3,
    FT_CANCELLED = 4,
    FT_INTERRUPTING = 5,
    FT_INTERRUPTED = 6,
};
} // namespace

struct McjFutureTaskImpl {
    std::mutex mu;
    std::condition_variable cv;
    int32_t state = FT_NEW;
    McjObj* callable = nullptr;
    McjObj* outcome = nullptr;
    McjObj* exception = nullptr;
    McjObj* runner = nullptr;
};

McjFutureTaskObj::McjFutureTaskObj(const McjClassInfo* k)
    : McjObj(k), impl(new McjFutureTaskImpl()) {}

McjFutureTaskObj::~McjFutureTaskObj() {
    delete impl;
    impl = nullptr;
}

void McjFutureTaskObj::j_run() {
    if (klass && klass->hooks && klass->hooks->j_run) {
        klass->hooks->j_run(this);
        return;
    }
    rt_FutureTask_run(this);
}

McjString* McjFutureTaskObj::j_toString() {
    if (klass && klass->hooks && klass->hooks->j_toString) {
        return static_cast<McjString*>(klass->hooks->j_toString(this));
    }
    return static_cast<McjString*>(rt_FutureTask_toString(this));
}

void McjFutureTaskObj::mcj_trace(McjGcVisitor& v) {
    if (!impl) return;
    if (impl->callable) v.visit(impl->callable);
    if (impl->outcome) v.visit(impl->outcome);
    if (impl->exception) v.visit(impl->exception);
    if (impl->runner) v.visit(impl->runner);
}

namespace {
static void invoke_future_task_done(McjFutureTaskObj* ft) {
    for (const McjClassInfo* ci = ft->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, "done") == 0 && std::strcmp(m.desc, "()V") == 0) {
                m.invoke(ft, nullptr, 0);
                return;
            }
        }
    }
}

struct FtClearCallableGuard {
    McjFutureTaskObj* ft;
    ~FtClearCallableGuard() {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        ft->impl->callable = nullptr;
    }
};

struct FtRunnerGuard {
    McjFutureTaskObj* ft;
    int32_t* out_state = nullptr;
    bool released = false;
    void release() {
        if (released) return;
        released = true;
        std::unique_lock<std::mutex> lk(ft->impl->mu);
        ft->impl->runner = nullptr;
        ft->impl->cv.wait(lk, [&]() { return ft->impl->state != FT_INTERRUPTING; });
        if (out_state) *out_state = ft->impl->state;
    }
    ~FtRunnerGuard() { release(); }
};

static void finish_future_task(McjFutureTaskObj* ft) {
    McjGcKeep _kft(ft);
    FtClearCallableGuard _ccg{ft};
    invoke_future_task_done(ft);
}

static McjObj* ft_report(int32_t st, McjObj* outcome, McjObj* exception) {
    if (st == FT_NORMAL) return outcome;
    if (st >= FT_CANCELLED) mcj_throw(mcj_new_CancellationException());
    throw_execution_exception(exception);
}

static McjObj* ft_await_and_get(McjFutureTaskObj* ft, bool timed, int64_t nanos) {
    McjGcKeep _kft(ft);
    McjFutureTaskImpl* imp = ft->impl;
    int32_t st = FT_NEW;
    McjObj* out = nullptr;
    McjObj* ex = nullptr;
    {
        std::unique_lock<std::mutex> lk(imp->mu);
        if (imp->state <= FT_COMPLETING) {
            if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
                lk.unlock();
                mcj_throw_interrupted();
            }
            if (!timed) {
                mcj_rt_internal::thread_set_waiting_cv(&imp->cv);
                imp->cv.wait(lk, [&]() {
                    return imp->state > FT_COMPLETING || mcj_rt_internal::thread_is_interrupted();
                });
                mcj_rt_internal::thread_set_waiting_cv(nullptr);
            } else {
                int64_t clamped = clamp_wait_nanos(nanos);
                if (clamped == 0) {
                    lk.unlock();
                    mcj_throw(mcj_new_TimeoutException());
                }
                auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(clamped);
                mcj_rt_internal::thread_set_waiting_cv(&imp->cv);
                imp->cv.wait_until(lk, deadline, [&]() {
                    return imp->state > FT_COMPLETING || mcj_rt_internal::thread_is_interrupted();
                });
                mcj_rt_internal::thread_set_waiting_cv(nullptr);
            }
            if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
                lk.unlock();
                mcj_throw_interrupted();
            }
            if (imp->state <= FT_COMPLETING) {
                lk.unlock();
                mcj_throw(mcj_new_TimeoutException());
            }
        }
        st = imp->state;
        out = imp->outcome;
        ex = imp->exception;
    }
    return ft_report(st, out, ex);
}
} // namespace

McjObj* mcj_new_FutureTask() {
    return mcj_alloc<McjFutureTaskObj>(&MCJ_CLS_java_util_concurrent_FutureTask);
}

void rt_FutureTask_init_C(McjObj* self, McjObj* callable) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    if (!callable) mcj_throw_npe();
    std::lock_guard<std::mutex> lk(ft->impl->mu);
    ft->impl->callable = callable;
    ft->impl->outcome = nullptr;
    ft->impl->exception = nullptr;
    ft->impl->runner = nullptr;
    ft->impl->state = FT_NEW;
}

void rt_FutureTask_init_RO(McjObj* self, McjObj* runnable, McjObj* result) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    if (!runnable) mcj_throw_npe();
    McjGcKeep _kft(ft);
    McjGcKeep _kr(runnable);
    McjGcKeep _kres(result);
    McjObj* c = mcj_alloc<McjRunnableCallableObj>(runnable, result);
    std::lock_guard<std::mutex> lk(ft->impl->mu);
    ft->impl->callable = c;
    ft->impl->outcome = nullptr;
    ft->impl->exception = nullptr;
    ft->impl->runner = nullptr;
    ft->impl->state = FT_NEW;
}

void rt_FutureTask_set(McjObj* self, McjObj* v) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    McjGcKeep _kft(ft);
    McjGcKeep _kv(v);
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        if (ft->impl->state == FT_NEW) {
            ft->impl->outcome = v;
            ft->impl->state = FT_NORMAL;
            ft->impl->cv.notify_all();
            finished = true;
        }
    }
    if (finished) finish_future_task(ft);
}

void rt_FutureTask_setException(McjObj* self, McjObj* t) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    McjGcKeep _kft(ft);
    McjGcKeep _kt(t);
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        if (ft->impl->state == FT_NEW) {
            ft->impl->exception = t;
            ft->impl->state = FT_EXCEPTIONAL;
            ft->impl->cv.notify_all();
            finished = true;
        }
    }
    if (finished) finish_future_task(ft);
}

void rt_FutureTask_done(McjObj* self) {
    mcj_check_null(self);
}

void rt_FutureTask_run(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    McjGcKeep _kft(ft);
    McjObj* cur = rt_Thread_currentThread();
    McjGcKeep _kcur(cur);
    McjObj* c = nullptr;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        if (ft->impl->state != FT_NEW || ft->impl->runner != nullptr) return;
        ft->impl->runner = cur;
        c = ft->impl->callable;
    }
    FtRunnerGuard _rg{ft};
    if (!c) return;
    McjGcKeep _kc(c);
    McjObj* res = nullptr;
    McjObj* err = nullptr;
    bool ran = false;
    try {
        res = invoke_callable(c);
        ran = true;
    } catch (McjObj* e) {
        err = e;
    }
    if (ran) {
        McjGcKeep _kres(res);
        rt_FutureTask_set(ft, res);
    } else if (err) {
        McjGcKeep _kerr(err);
        rt_FutureTask_setException(ft, err);
    }
}

int32_t rt_FutureTask_runAndReset(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    McjGcKeep _kft(ft);
    McjObj* cur = rt_Thread_currentThread();
    McjGcKeep _kcur(cur);
    McjObj* c = nullptr;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        if (ft->impl->state != FT_NEW || ft->impl->runner != nullptr) return 0;
        ft->impl->runner = cur;
        c = ft->impl->callable;
    }
    int32_t end_state = FT_NEW;
    bool ran = false;
    {
        FtRunnerGuard _rg{ft, &end_state};
        if (c) {
            McjGcKeep _kc(c);
            McjObj* err = nullptr;
            try {
                (void)invoke_callable(c);
                ran = true;
            } catch (McjObj* e) {
                err = e;
            }
            if (err) {
                McjGcKeep _kerr(err);
                rt_FutureTask_setException(ft, err);
            }
        }
    }
    return (ran && end_state == FT_NEW) ? 1 : 0;
}

int32_t rt_FutureTask_cancel(McjObj* self, int32_t may_interrupt) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    McjGcKeep _kft(ft);
    McjObj* runner = nullptr;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        if (ft->impl->state != FT_NEW) return 0;
        if (may_interrupt) {
            ft->impl->state = FT_INTERRUPTING;
            runner = ft->impl->runner;
        } else {
            ft->impl->state = FT_CANCELLED;
            ft->impl->cv.notify_all();
        }
    }
    if (may_interrupt) {
        McjGcKeep _krun(runner);
        try {
            if (runner) rt_Thread_interrupt(runner);
        } catch (...) {
            {
                std::lock_guard<std::mutex> lk(ft->impl->mu);
                ft->impl->state = FT_INTERRUPTED;
                ft->impl->cv.notify_all();
            }
            finish_future_task(ft);
            throw;
        }
        {
            std::lock_guard<std::mutex> lk(ft->impl->mu);
            ft->impl->state = FT_INTERRUPTED;
            ft->impl->cv.notify_all();
        }
    }
    finish_future_task(ft);
    return 1;
}

int32_t rt_FutureTask_isCancelled(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ft->impl->mu);
    return ft->impl->state >= FT_CANCELLED ? 1 : 0;
}

int32_t rt_FutureTask_isDone(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ft->impl->mu);
    return ft->impl->state != FT_NEW ? 1 : 0;
}

McjObj* rt_FutureTask_get(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    return ft_await_and_get(ft, false, 0);
}

McjObj* rt_FutureTask_get_JTU(McjObj* self, int64_t timeout, McjObj* unit) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    mcj_check_null(unit);
    return ft_await_and_get(ft, true, timeunit_to_nanos_raw(unit, timeout));
}

McjObj* rt_FutureTask_toString(McjObj* self) {
    auto* ft = static_cast<McjFutureTaskObj*>(mcj_check_null(self));
    int32_t st = FT_NEW;
    McjObj* ex = nullptr;
    {
        std::lock_guard<std::mutex> lk(ft->impl->mu);
        st = ft->impl->state;
        ex = ft->impl->exception;
    }
    McjGcKeep _kft(ft);
    McjGcKeep _kex(ex);
    char hex[32];
    std::snprintf(hex, sizeof(hex), "@%x", static_cast<uint32_t>(rt_System_identityHashCode(ft)));
    std::string out(ft->klass && ft->klass->dot_name ? ft->klass->dot_name : "java.util.concurrent.FutureTask");
    out += hex;
    if (st == FT_NORMAL) {
        out += "[Completed normally]";
    } else if (st == FT_EXCEPTIONAL) {
        out += "[Completed exceptionally: ";
        if (ex) {
            if (McjString* es = ex->j_toString()) out += es->to_utf8();
            else out += "null";
        } else {
            out += "null";
        }
        out += "]";
    } else if (st >= FT_CANCELLED) {
        out += "[Cancelled]";
    } else {
        out += "[Not completed]";
    }
    return mcj_str_from_utf8(out);
}

// ===========================================================================
// 6. Milestone 2: Thread.dumpStack, shutdown join, CyclicBarrier
// ===========================================================================
void rt_Thread_dumpStack() {
    auto* ex = mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_Exception, mcj_str_from_utf8("Stack trace"), nullptr);
    rt_Throwable_printStackTrace(ex);
}

namespace mcj_rt_internal {
void thread_registry_lock() { thread_registry().mu.lock(); }
void thread_registry_unlock() { thread_registry().mu.unlock(); }
void visit_thread_roots_locked(McjGcVisitor& v) {
    auto& reg = thread_registry();
    for (McjObj* t : reg.live_threads) v.visit(t);
    for (McjObj* ex : reg.live_executors) v.visit(ex);
    for (auto* m : reg.local_maps) {
        for (const auto& kv : *m) v.visit(kv.second);
    }
    if (reg.main_thread) v.visit(reg.main_thread);
    for (const auto& kv : reg.sub_thread_groups) {
        if (kv.first) v.visit(kv.first);
        if (kv.second) {
            if (kv.second->name) v.visit(kv.second->name);
            if (kv.second->parent) v.visit(kv.second->parent);
        }
    }
    for (const auto* snap : reg.tg_snapshots) {
        if (!snap) continue;
        for (const auto& p : *snap) {
            if (p.first) v.visit(p.first);
            if (p.second) v.visit(p.second);
        }
    }
    if (reg.default_uncaught_handler) v.visit(reg.default_uncaught_handler);
}
void wait_for_non_daemon_threads() {
    while (true) {
        McjThread* target = nullptr;
        {
            auto& reg = thread_registry();
            std::lock_guard<std::mutex> rlk(reg.mu);
            for (McjObj* obj : reg.live_threads) {
                auto* t = static_cast<McjThread*>(obj);
                if (!t || !t->impl || t == tl_current_thread) continue;
                std::lock_guard<std::mutex> tlk(t->impl->mu);
                if (!t->impl->daemon && t->impl->started && !t->impl->finished) {
                    target = t;
                    break;
                }
            }
        }
        if (!target) break;
        try {
            rt_Thread_join(target);
        } catch (McjObj*) {
            // Continue waiting for other non-daemon threads on shutdown
        }
    }
}
} // namespace mcj_rt_internal

struct McjCyclicBarrierObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    int32_t parties = 1;
    int32_t waiting = 0;
    uint64_t generation = 0;
    bool broken = false;
    McjObj* action = nullptr;
    McjCyclicBarrierObj() : McjObj(&MCJ_CLS_java_util_concurrent_CyclicBarrier) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(action); }
};

McjObj* mcj_new_CyclicBarrier() { return mcj_alloc<McjCyclicBarrierObj>(); }
void rt_CyclicBarrier_init_IR(McjObj* self, int32_t parties, McjObj* action) {
    auto* cb = static_cast<McjCyclicBarrierObj*>(mcj_check_null(self));
    if (parties <= 0) mcj_throw_iae("parties <= 0");
    cb->parties = parties;
    cb->action = action;
}
void rt_CyclicBarrier_init_I(McjObj* self, int32_t parties) { rt_CyclicBarrier_init_IR(self, parties, nullptr); }

static int32_t cb_await_impl(McjCyclicBarrierObj* cb, bool timed, int64_t nanos) {
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) mcj_throw_interrupted();
    std::unique_lock<std::mutex> lk(cb->mu);
    if (cb->broken) mcj_throw(mcj_new_BrokenBarrierException());
    uint64_t gen = cb->generation;
    ++cb->waiting;
    int32_t index = cb->parties - cb->waiting;
    if (index == 0) {
        McjObj* act = cb->action;
        cb->waiting = 0;
        ++cb->generation;
        bool failed = false;
        if (act) {
            try {
                act->j_run();
            } catch (McjObj*) {
                cb->broken = true;
                failed = true;
                cb->cv.notify_all();
                throw;
            }
        }
        if (!failed) cb->cv.notify_all();
        return 0;
    }
    mcj_rt_internal::thread_set_waiting_cv(&cb->cv);
    bool woke = true;
    auto pred = [&]() { return cb->generation != gen || cb->broken || mcj_rt_internal::thread_is_interrupted(); };
    if (!timed) {
        cb->cv.wait(lk, pred);
    } else {
        woke = cb->cv.wait_for(lk, std::chrono::nanoseconds(nanos < 0 ? 0 : nanos), pred);
    }
    mcj_rt_internal::thread_set_waiting_cv(nullptr);
    if (mcj_rt_internal::thread_check_and_clear_interrupt()) {
        cb->broken = true;
        cb->cv.notify_all();
        mcj_throw_interrupted();
    }
    if (!woke && cb->generation == gen) {
        cb->broken = true;
        cb->cv.notify_all();
        mcj_throw(mcj_new_TimeoutException());
    }
    if (cb->broken && cb->generation == gen) {
        mcj_throw(mcj_new_BrokenBarrierException());
    }
    return index;
}
int32_t rt_CyclicBarrier_await(McjObj* self) {
    return cb_await_impl(static_cast<McjCyclicBarrierObj*>(mcj_check_null(self)), false, 0);
}
int32_t rt_CyclicBarrier_await_JTU(McjObj* self, int64_t timeout, McjObj* unit) {
    mcj_check_null(unit);
    return cb_await_impl(static_cast<McjCyclicBarrierObj*>(mcj_check_null(self)), true,
                         timeunit_to_nanos_raw(unit, timeout));
}
void rt_CyclicBarrier_reset(McjObj* self) {
    auto* cb = static_cast<McjCyclicBarrierObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(cb->mu);
    cb->broken = true;
    ++cb->generation;
    cb->waiting = 0;
    cb->broken = false;
    cb->cv.notify_all();
}
int32_t rt_CyclicBarrier_getParties(McjObj* self) { return static_cast<McjCyclicBarrierObj*>(mcj_check_null(self))->parties; }
int32_t rt_CyclicBarrier_getNumberWaiting(McjObj* self) {
    auto* cb = static_cast<McjCyclicBarrierObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(cb->mu);
    return cb->waiting;
}
int32_t rt_CyclicBarrier_isBroken(McjObj* self) {
    auto* cb = static_cast<McjCyclicBarrierObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(cb->mu);
    return cb->broken ? 1 : 0;
}

McjObj* rt_ExecutorService_shutdownNow(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    McjGcKeep _kex(ex);
    McjExecutorImpl* imp = ex->impl;
    McjObj* drained = mcj_new_ArrayList();
    McjGcKeep _kd(drained);
    {
        std::lock_guard<std::mutex> lk(imp->mu);
        imp->shutdown_flag = true;
        imp->shutdown_atomic.store(true, std::memory_order_release);
        while (!imp->tasks.empty()) {
            McjObj* r = imp->tasks.front().runnable;
            { McjGcDeferGuard _gd; imp->tasks.pop_front(); }
            if (r) rt_Collection_add(drained, r);
        }
        imp->pending_tasks.store(0, std::memory_order_release);
        if (imp->active_workers == 0 && imp->spawning_workers == 0) {
            imp->terminated = true;
            imp->term_cv.notify_all();
        }
        imp->bump_wake_locked();
    }
    imp->notify_all_unlocked();
    return drained;
}

McjObj* mcj_new_ThreadPoolExecutor() {
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ThreadPoolExecutor, 1);
}

static void tpe_init_common(McjObj* self, int32_t core, int32_t max_p, int64_t keep_alive,
                            McjObj* unit, McjObj* queue,
                            bool require_factory, McjObj* factory,
                            bool require_handler, McjObj* handler) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    if (core < 0 || max_p <= 0 || max_p < core || keep_alive < 0) {
        mcj_throw_iae("Invalid ThreadPoolExecutor parameters");
    }
    if (!queue || (require_factory && !factory) || (require_handler && !handler) || !unit) {
        mcj_throw_npe();
    }
    int64_t nanos = timeunit_to_nanos_raw(unit, keep_alive);
    if (nanos < 0) nanos = 0;
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    ex->impl->core_pool_size = core;
    ex->impl->max_workers = max_p;
    ex->impl->keep_alive_nanos = nanos;
    ex->impl->work_queue = queue;
    ex->impl->thread_factory = factory;
    ex->impl->rejected_handler = handler;
}

void rt_TPE_init_5(McjObj* self, int32_t core, int32_t max_p, int64_t keep_alive,
                   McjObj* unit, McjObj* queue) {
    tpe_init_common(self, core, max_p, keep_alive, unit, queue, false, nullptr, false, nullptr);
}
void rt_TPE_init_6_TF(McjObj* self, int32_t core, int32_t max_p, int64_t keep_alive,
                      McjObj* unit, McjObj* queue, McjObj* factory) {
    tpe_init_common(self, core, max_p, keep_alive, unit, queue, true, factory, false, nullptr);
}
void rt_TPE_init_6(McjObj* self, int32_t core, int32_t max_p, int64_t keep_alive,
                   McjObj* unit, McjObj* queue, McjObj* handler) {
    tpe_init_common(self, core, max_p, keep_alive, unit, queue, false, nullptr, true, handler);
}
void rt_TPE_init_7(McjObj* self, int32_t core, int32_t max_p, int64_t keep_alive,
                   McjObj* unit, McjObj* queue, McjObj* factory, McjObj* handler) {
    tpe_init_common(self, core, max_p, keep_alive, unit, queue, true, factory, true, handler);
}
void rt_TPE_allowCoreThreadTimeOut(McjObj* self, int32_t value) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    if (value != 0 && ex->impl->keep_alive_nanos <= 0) {
        mcj_throw_iae("Core threads must have nonzero keep alive times");
    }
    ex->impl->allow_core_timeout = (value != 0);
}
int32_t rt_TPE_allowsCoreThreadTimeOut(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->allow_core_timeout ? 1 : 0;
}
McjObj* rt_TPE_getQueue(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->work_queue;
}
void rt_TPE_setRejectedExecutionHandler(McjObj* self, McjObj* handler) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    if (!handler) mcj_throw_npe();
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    ex->impl->rejected_handler = handler;
}
McjObj* rt_TPE_getRejectedExecutionHandler(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->rejected_handler;
}
void rt_TPE_setThreadFactory(McjObj* self, McjObj* factory) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    if (!factory) mcj_throw_npe();
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    ex->impl->thread_factory = factory;
}
McjObj* rt_TPE_getThreadFactory(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->thread_factory;
}
int32_t rt_TPE_getCorePoolSize(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->core_pool_size;
}
void rt_TPE_setCorePoolSize(McjObj* self, int32_t core) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    if (core < 0 || core > ex->impl->max_workers) {
        mcj_throw_iae("corePoolSize out of range");
    }
    ex->impl->core_pool_size = core;
}
int32_t rt_TPE_getMaximumPoolSize(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->max_workers;
}
void rt_TPE_setMaximumPoolSize(McjObj* self, int32_t max_p) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    if (max_p <= 0 || max_p < ex->impl->core_pool_size) {
        mcj_throw_iae("maximumPoolSize out of range");
    }
    ex->impl->max_workers = max_p;
}
int64_t rt_TPE_getKeepAliveTime(McjObj* self, McjObj* unit) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    int32_t dst_ord = static_cast<McjEnumBase*>(mcj_check_null(unit))->enum_ordinal;
    int64_t nanos = 0;
    {
        std::lock_guard<std::mutex> lk(ex->impl->mu);
        nanos = ex->impl->keep_alive_nanos;
    }
    return timeunit_convert_ord(nanos, 0, dst_ord);
}
void rt_TPE_setKeepAliveTime(McjObj* self, int64_t time, McjObj* unit) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    if (time < 0) mcj_throw_iae("keepAliveTime < 0");
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    if (time == 0 && ex->impl->allow_core_timeout) {
        mcj_throw_iae("Core threads must have nonzero keep alive times");
    }
    mcj_check_null(unit);
    int64_t nanos = timeunit_to_nanos_raw(unit, time);
    if (nanos < 0) nanos = 0;
    ex->impl->keep_alive_nanos = nanos;
}
int32_t rt_TPE_getPoolSize(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    return ex->impl->active_workers;
}
int32_t rt_TPE_getActiveCount(McjObj* self) {
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    return ex->impl ? ex->impl->running_tasks.load(std::memory_order_acquire) : 0;
}

namespace {
struct McjFieldUpdaterObj : McjObj {
    const McjClassInfo* tclass = nullptr;
    const McjClassInfo* vclass = nullptr;
    size_t offset = 0;
    McjFieldUpdaterObj(const McjClassInfo* k, const McjClassInfo* tc, const McjClassInfo* vc, size_t off)
        : McjObj(k), tclass(tc), vclass(vc), offset(off) {}
};

[[noreturn]] void throw_updater_cce(const McjClassInfo* from, const McjClassInfo* to) {
    if (!from || !to) {
        mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_ClassCastException, nullptr, nullptr));
    }
    mcj_throw_class_cast(from, to);
}

const McjFieldInfo* resolve_updater_field(McjObj* tclass_obj, McjObj* fname_obj, const McjClassInfo*& tci_out) {
    mcj_check_null(tclass_obj);
    mcj_check_null(fname_obj);
    const McjClassInfo* tci = static_cast<McjClass*>(tclass_obj)->target;
    if (!tci || (tci->flags & MCJ_CLS_PRIMITIVE)) {
        mcj_throw_iae("Must be a reference class");
    }
    std::string fn = static_cast<McjString*>(fname_obj)->to_utf8();
    const McjFieldInfo* found = nullptr;
    for (uint32_t i = 0; i < tci->field_count; ++i) {
        if (tci->fields[i].name && fn == tci->fields[i].name) {
            found = &tci->fields[i];
            break;
        }
    }
    if (!found) {
        mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_lang_RuntimeException,
                                          mcj_str_from_utf8("No such field: " + fn), nullptr));
    }
    if (found->flags & MCJ_ACC_STATIC) mcj_throw_iae("Must not be static");
    if (!(found->flags & MCJ_ACC_VOLATILE)) mcj_throw_iae("Must be volatile type");
    if (found->offset == 0) mcj_throw_iae("Field offset unavailable");
    tci_out = tci;
    return found;
}

inline uint8_t* updater_ptr(McjObj* self, McjObj* obj, McjFieldUpdaterObj*& u_out) {
    auto* u = static_cast<McjFieldUpdaterObj*>(mcj_check_null(self));
    if (!obj || !u->tclass || !mcj_is_assignable_from(u->tclass, obj->klass)) {
        throw_updater_cce(obj ? obj->klass : nullptr, u->tclass);
    }
    u_out = u;
    return reinterpret_cast<uint8_t*>(obj) + u->offset;
}
} // namespace

McjObj* rt_AIFU_newUpdater(McjObj* tclass, McjObj* field_name) {
    const McjClassInfo* tci = nullptr;
    const McjFieldInfo* f = resolve_updater_field(tclass, field_name, tci);
    if (!f->desc || std::strcmp(f->desc, "I") != 0) mcj_throw_iae("Must be integer type");
    return mcj_alloc<McjFieldUpdaterObj>(&MCJ_CLS_java_util_concurrent_atomic_AtomicIntegerFieldUpdater,
                                         tci, nullptr, f->offset);
}
int32_t rt_AIFU_get(McjObj* self, McjObj* obj) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    return static_cast<int32_t>(__atomic_load_n(p, __ATOMIC_SEQ_CST));
}
void rt_AIFU_set(McjObj* self, McjObj* obj, int32_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    __atomic_store_n(p, static_cast<uint32_t>(new_val), __ATOMIC_SEQ_CST);
}
void rt_AIFU_lazySet(McjObj* self, McjObj* obj, int32_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    __atomic_store_n(p, static_cast<uint32_t>(new_val), __ATOMIC_RELEASE);
}
int32_t rt_AIFU_getAndSet(McjObj* self, McjObj* obj, int32_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    return static_cast<int32_t>(__atomic_exchange_n(p, static_cast<uint32_t>(new_val), __ATOMIC_SEQ_CST));
}
int32_t rt_AIFU_compareAndSet(McjObj* self, McjObj* obj, int32_t expect, int32_t update) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    uint32_t exp = static_cast<uint32_t>(expect);
    return __atomic_compare_exchange_n(p, &exp, static_cast<uint32_t>(update), false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int32_t rt_AIFU_getAndAdd(McjObj* self, McjObj* obj, int32_t delta) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    return static_cast<int32_t>(__atomic_fetch_add(p, static_cast<uint32_t>(delta), __ATOMIC_SEQ_CST));
}
int32_t rt_AIFU_addAndGet(McjObj* self, McjObj* obj, int32_t delta) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint32_t*>(updater_ptr(self, obj, u));
    return static_cast<int32_t>(__atomic_add_fetch(p, static_cast<uint32_t>(delta), __ATOMIC_SEQ_CST));
}
int32_t rt_AIFU_getAndIncrement(McjObj* self, McjObj* obj) { return rt_AIFU_getAndAdd(self, obj, 1); }
int32_t rt_AIFU_getAndDecrement(McjObj* self, McjObj* obj) { return rt_AIFU_getAndAdd(self, obj, -1); }
int32_t rt_AIFU_incrementAndGet(McjObj* self, McjObj* obj) { return rt_AIFU_addAndGet(self, obj, 1); }
int32_t rt_AIFU_decrementAndGet(McjObj* self, McjObj* obj) { return rt_AIFU_addAndGet(self, obj, -1); }

McjObj* rt_ALFU_newUpdater(McjObj* tclass, McjObj* field_name) {
    const McjClassInfo* tci = nullptr;
    const McjFieldInfo* f = resolve_updater_field(tclass, field_name, tci);
    if (!f->desc || std::strcmp(f->desc, "J") != 0) mcj_throw_iae("Must be long type");
    return mcj_alloc<McjFieldUpdaterObj>(&MCJ_CLS_java_util_concurrent_atomic_AtomicLongFieldUpdater,
                                         tci, nullptr, f->offset);
}
int64_t rt_ALFU_get(McjObj* self, McjObj* obj) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    return static_cast<int64_t>(__atomic_load_n(p, __ATOMIC_SEQ_CST));
}
void rt_ALFU_set(McjObj* self, McjObj* obj, int64_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    __atomic_store_n(p, static_cast<uint64_t>(new_val), __ATOMIC_SEQ_CST);
}
void rt_ALFU_lazySet(McjObj* self, McjObj* obj, int64_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    __atomic_store_n(p, static_cast<uint64_t>(new_val), __ATOMIC_RELEASE);
}
int64_t rt_ALFU_getAndSet(McjObj* self, McjObj* obj, int64_t new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    return static_cast<int64_t>(__atomic_exchange_n(p, static_cast<uint64_t>(new_val), __ATOMIC_SEQ_CST));
}
int32_t rt_ALFU_compareAndSet(McjObj* self, McjObj* obj, int64_t expect, int64_t update) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    uint64_t exp = static_cast<uint64_t>(expect);
    return __atomic_compare_exchange_n(p, &exp, static_cast<uint64_t>(update), false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
int64_t rt_ALFU_getAndAdd(McjObj* self, McjObj* obj, int64_t delta) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    return static_cast<int64_t>(__atomic_fetch_add(p, static_cast<uint64_t>(delta), __ATOMIC_SEQ_CST));
}
int64_t rt_ALFU_addAndGet(McjObj* self, McjObj* obj, int64_t delta) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<uint64_t*>(updater_ptr(self, obj, u));
    return static_cast<int64_t>(__atomic_add_fetch(p, static_cast<uint64_t>(delta), __ATOMIC_SEQ_CST));
}
int64_t rt_ALFU_getAndIncrement(McjObj* self, McjObj* obj) { return rt_ALFU_getAndAdd(self, obj, 1); }
int64_t rt_ALFU_getAndDecrement(McjObj* self, McjObj* obj) { return rt_ALFU_getAndAdd(self, obj, -1); }
int64_t rt_ALFU_incrementAndGet(McjObj* self, McjObj* obj) { return rt_ALFU_addAndGet(self, obj, 1); }
int64_t rt_ALFU_decrementAndGet(McjObj* self, McjObj* obj) { return rt_ALFU_addAndGet(self, obj, -1); }

McjObj* rt_ARFU_newUpdater(McjObj* tclass, McjObj* vclass, McjObj* field_name) {
    mcj_check_null(vclass);
    const McjClassInfo* vci = static_cast<McjClass*>(vclass)->target;
    if (!vci || (vci->flags & MCJ_CLS_PRIMITIVE)) {
        throw_updater_cce(vci, &MCJ_CLS_java_lang_Object);
    }
    const McjClassInfo* tci = nullptr;
    const McjFieldInfo* f = resolve_updater_field(tclass, field_name, tci);
    if (!f->desc || (f->desc[0] != 'L' && f->desc[0] != '[')) {
        mcj_throw_iae("Must be reference type");
    }
    std::string_view dv(f->desc);
    if (dv.front() == 'L' && dv.size() >= 2 && dv.back() == ';') {
        dv = dv.substr(1, dv.size() - 2);
    }
    if (!vci->name || dv != vci->name) {
        throw_updater_cce(vci, nullptr);
    }
    return mcj_alloc<McjFieldUpdaterObj>(&MCJ_CLS_java_util_concurrent_atomic_AtomicReferenceFieldUpdater,
                                         tci, vci, f->offset);
}
McjObj* rt_ARFU_get(McjObj* self, McjObj* obj) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<McjObj**>(updater_ptr(self, obj, u));
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}
void rt_ARFU_set(McjObj* self, McjObj* obj, McjObj* new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<McjObj**>(updater_ptr(self, obj, u));
    if (new_val && u->vclass && !mcj_is_assignable_from(u->vclass, new_val->klass)) {
        throw_updater_cce(new_val->klass, u->vclass);
    }
    __atomic_store_n(p, new_val, __ATOMIC_SEQ_CST);
}
void rt_ARFU_lazySet(McjObj* self, McjObj* obj, McjObj* new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<McjObj**>(updater_ptr(self, obj, u));
    if (new_val && u->vclass && !mcj_is_assignable_from(u->vclass, new_val->klass)) {
        throw_updater_cce(new_val->klass, u->vclass);
    }
    __atomic_store_n(p, new_val, __ATOMIC_RELEASE);
}
McjObj* rt_ARFU_getAndSet(McjObj* self, McjObj* obj, McjObj* new_val) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<McjObj**>(updater_ptr(self, obj, u));
    if (new_val && u->vclass && !mcj_is_assignable_from(u->vclass, new_val->klass)) {
        throw_updater_cce(new_val->klass, u->vclass);
    }
    return __atomic_exchange_n(p, new_val, __ATOMIC_SEQ_CST);
}
int32_t rt_ARFU_compareAndSet(McjObj* self, McjObj* obj, McjObj* expect, McjObj* update) {
    McjFieldUpdaterObj* u = nullptr;
    auto* p = reinterpret_cast<McjObj**>(updater_ptr(self, obj, u));
    if (update && u->vclass && !mcj_is_assignable_from(u->vclass, update->klass)) {
        throw_updater_cce(update->klass, u->vclass);
    }
    McjObj* exp = expect;
    return __atomic_compare_exchange_n(p, &exp, update, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
void rt_TPE_beforeExecute(McjObj* self, McjObj* /*thread*/, McjObj* /*runnable*/) {
    mcj_check_null(self);
}
void rt_TPE_afterExecute(McjObj* self, McjObj* /*runnable*/, McjObj* /*throwable*/) {
    mcj_check_null(self);
}
void rt_TPE_terminated(McjObj* self) {
    mcj_check_null(self);
}
McjObj* mcj_new_CallerRunsPolicy() {
    return mcj_alloc<McjObj>(&MCJ_CLS_java_util_concurrent_ThreadPoolExecutor_CallerRunsPolicy);
}
void rt_CallerRunsPolicy_rejectedExecution(McjObj* self, McjObj* runnable, McjObj* executor) {
    mcj_check_null(self);
    if (!rt_ExecutorService_isShutdown(executor)) {
        mcj_check_null(runnable)->j_run();
    }
}
void rt_RejectedExecutionHandler_rejectedExecution(McjObj* self, McjObj* runnable, McjObj* executor) {
    mcj_check_null(self);
    invoke_rejected_handler(self, runnable, executor);
}

// java.util.concurrent.Phaser
namespace {
struct McjPhaserObj : McjObj {
    std::mutex mu;
    std::condition_variable cv;
    int32_t phase = 0;
    int32_t parties = 0;
    int32_t arrived = 0;
    bool terminated = false;
    McjPhaserObj() : McjObj(&MCJ_CLS_java_util_concurrent_Phaser) {}
};
} // namespace
McjObj* mcj_new_Phaser() { return mcj_alloc<McjPhaserObj>(); }
void rt_Phaser_init(McjObj* self) { mcj_check_null(self); }
void rt_Phaser_init_I(McjObj* self, int32_t parties) {
    if (parties < 0) mcj_throw_iae("Illegal number of parties");
    static_cast<McjPhaserObj*>(mcj_check_null(self))->parties = parties;
}
int32_t rt_Phaser_register(McjObj* self) {
    auto* p = static_cast<McjPhaserObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(p->mu);
    if (p->terminated) return -1;
    ++p->parties;
    return p->phase;
}
int32_t rt_Phaser_arriveAndDeregister(McjObj* self) {
    auto* p = static_cast<McjPhaserObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(p->mu);
    if (p->terminated) return -1;
    int32_t cur = p->phase;
    if (p->parties > 0) --p->parties;
    if (p->parties == 0) {
        p->terminated = true;
        p->cv.notify_all();
    } else if (p->arrived >= p->parties) {
        p->arrived = 0;
        ++p->phase;
        p->cv.notify_all();
    }
    return cur;
}
int32_t rt_Phaser_arriveAndAwaitAdvance(McjObj* self) {
    auto* p = static_cast<McjPhaserObj*>(mcj_check_null(self));
    std::unique_lock<std::mutex> lk(p->mu);
    if (p->terminated) return -1;
    int32_t cur = p->phase;
    ++p->arrived;
    if (p->arrived >= p->parties) {
        p->arrived = 0;
        ++p->phase;
        p->cv.notify_all();
        return p->phase;
    }
    p->cv.wait(lk, [&]() { return p->terminated || p->phase != cur; });
    return p->terminated ? -1 : p->phase;
}
int32_t rt_Phaser_arrive(McjObj* self) {
    auto* p = static_cast<McjPhaserObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(p->mu);
    if (p->terminated) return -1;
    int32_t cur = p->phase;
    ++p->arrived;
    if (p->arrived >= p->parties) {
        p->arrived = 0;
        ++p->phase;
        p->cv.notify_all();
    }
    return cur;
}
int32_t rt_Phaser_getPhase(McjObj* self) {
    auto* p = static_cast<McjPhaserObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(p->mu);
    return p->terminated ? -1 : p->phase;
}

// SDK-tool Phase B: Thread stack traces & ForkJoinPool
McjObj* rt_Thread_getStackTrace(McjObj* self) {
    mcj_check_null(self);
    return mcj_new_obj_array(&MCJ_CLS_java_lang_StackTraceElement, 0);
}
McjObj* rt_Thread_getAllStackTraces() { return mcj_new_HashMap(); }
McjObj* mcj_new_ForkJoinPool() {
    int n = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ForkJoinPool, n);
}
void rt_FJP_init(McjObj* self) { mcj_check_null(self); }
void rt_FJP_init_I(McjObj* self, int32_t parallelism) {
    if (parallelism <= 0) mcj_throw_iae("parallelism <= 0");
    auto* ex = static_cast<McjExecutorObj*>(mcj_check_null(self));
    std::lock_guard<std::mutex> lk(ex->impl->mu);
    ex->impl->core_pool_size = parallelism;
    ex->impl->max_workers = parallelism;
}
int32_t rt_FJP_getParallelism(McjObj* self) {
    if (auto* ex = dynamic_cast<McjExecutorObj*>(mcj_check_null(self))) {
        std::lock_guard<std::mutex> lk(ex->impl->mu);
        return ex->impl->max_workers;
    }
    return std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
}
McjObj* rt_FJP_commonPool() {
    static std::once_flag once;
    static McjExecutorObj* inst = nullptr;
    std::call_once(once, []() {
        int n = std::max(1, static_cast<int>(std::thread::hardware_concurrency()) - 1);
        inst = new McjExecutorObj(&MCJ_CLS_java_util_concurrent_ForkJoinPool, n);
        mcj_gc_pin_object(inst);
    });
    return inst;
}
McjObj* rt_Executors_newWorkStealingPool_I(int32_t parallelism) {
    if (parallelism <= 0) mcj_throw_iae("parallelism <= 0");
    return mcj_alloc<McjExecutorObj>(&MCJ_CLS_java_util_concurrent_ForkJoinPool, parallelism);
}
McjObj* rt_Executors_newWorkStealingPool() {
    int n = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
    return rt_Executors_newWorkStealingPool_I(n);
}
