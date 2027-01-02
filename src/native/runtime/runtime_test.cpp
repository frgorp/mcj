#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

void check_impl(bool cond, const char* expr, int line) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
    }
}

#define CHECK(expr) check_impl(static_cast<bool>(expr), #expr, __LINE__)
#define CHECK_EQ_STR(obj, expected)                                                      \
    do {                                                                                 \
        McjObj* _o = (obj);                                                              \
        std::string _got = _o ? static_cast<McjString*>(_o)->to_utf8() : "<null>";       \
        std::string _exp = (expected);                                                   \
        if (_got == _exp) {                                                              \
            ++g_passed;                                                                  \
        } else {                                                                         \
            ++g_failed;                                                                  \
            std::fprintf(stderr, "FAIL [line %d]: %s => \"%s\", expected \"%s\"\n",      \
                         __LINE__, #obj, _got.c_str(), _exp.c_str());                    \
        }                                                                                \
    } while (0)

#define CHECK_THROWS(cid, stmt)                                                          \
    do {                                                                                 \
        bool _caught = false;                                                            \
        int32_t _got_cid = -1;                                                           \
        try {                                                                            \
            stmt;                                                                        \
        } catch (McjObj* _ex) {                                                          \
            _caught = true;                                                              \
            _got_cid = _ex && _ex->klass ? _ex->klass->cls_id : -1;                      \
        }                                                                                \
        if (_caught && _got_cid == (cid)) {                                              \
            ++g_passed;                                                                  \
        } else {                                                                         \
            ++g_failed;                                                                  \
            std::fprintf(stderr, "FAIL [line %d]: expected cid=%d, caught=%d cid=%d\n",  \
                         __LINE__, (int)(cid), (int)_caught, (int)_got_cid);             \
        }                                                                                \
    } while (0)

static McjString* S(const char* s) { return mcj_str_from_utf8(s); }

void test_arithmetic_and_slots() {
    CHECK(sizeof(McjSlot) == 8);
    CHECK(mcj_idiv(INT32_MIN, -1) == INT32_MIN);
    CHECK(mcj_irem(INT32_MIN, -1) == 0);
    CHECK(mcj_ldiv(INT64_MIN, -1) == INT64_MIN);
    CHECK(mcj_lrem(INT64_MIN, -1) == 0);
    CHECK_THROWS(MCJ_CID_ARITHMETIC_EXCEPTION, (void)mcj_idiv(1, 0));
    CHECK_THROWS(MCJ_CID_ARITHMETIC_EXCEPTION, (void)mcj_lrem(1, 0));
    CHECK(mcj_f2i(NAN) == 0);
    CHECK(mcj_f2i(INFINITY) == INT32_MAX);
    CHECK(mcj_f2i(-INFINITY) == INT32_MIN);
    CHECK(mcj_d2l(NAN) == 0);
    CHECK(mcj_d2l(INFINITY) == INT64_MAX);
    CHECK(mcj_d2l(-INFINITY) == INT64_MIN);
    CHECK(mcj_fcmpl(NAN, 1.0f) == -1);
    CHECK(mcj_fcmpg(NAN, 1.0f) == 1);
    CHECK(mcj_dcmpl(1.0, NAN) == -1);
    CHECK(mcj_dcmpg(1.0, NAN) == 1);
}

void test_strings_and_builders() {
    // True UTF-16 length & surrogate pairs (😀 = U+1F600 -> D83D DE00)
    McjString* emoji = mcj_str_from_utf8("A\xF0\x9F\x98\x80Z");
    CHECK(rt_String_length(emoji) == 4);
    CHECK(rt_String_charAt(emoji, 0) == 'A');
    CHECK(rt_String_charAt(emoji, 1) == 0xD83D);
    CHECK(rt_String_charAt(emoji, 2) == 0xDE00);
    CHECK(rt_String_charAt(emoji, 3) == 'Z');
    CHECK(rt_String_codePointAt(emoji, 1) == 0x1F600);
    CHECK(rt_String_codePointCount(emoji, 0, 4) == 3);

    // JLS String.hashCode
    CHECK(rt_String_hashCode(S("hello")) == 99162322);
    CHECK(rt_String_hashCode(S("")) == 0);

    // Interning
    McjString* s1 = S("intern-me-42");
    McjString* s2 = S("intern-me-42");
    CHECK(s1 != s2);
    CHECK(rt_String_intern(s1) == rt_String_intern(s2));

    // Methods
    CHECK_EQ_STR(rt_String_substring_II(S("abcdef"), 1, 4), "bcd");
    CHECK_THROWS(MCJ_CID_STRING_INDEX_OUT_OF_BOUNDS_EXCEPTION, rt_String_charAt(S("hi"), 2));
    CHECK(rt_String_equalsIgnoreCase(S("AbC"), S("aBc")) == 1);
    CHECK_EQ_STR(rt_String_replace_CC(S("banana"), 'a', 'o'), "bonono");
    CHECK_EQ_STR(rt_String_replace_CS(S("foo bar foo"), S("foo"), S("baz")), "baz bar baz");
    CHECK_EQ_STR(rt_String_repeat(S("ab"), 3), "ababab");
    CHECK(rt_String_isBlank(S("  \t\n ")) == 1);
    CHECK(rt_String_isBlank(S(" x ")) == 0);

    // String.format
    McjObjArray* fargs = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 3);
    mcj_aastore(fargs, 0, S("pi"));
    mcj_aastore(fargs, 1, rt_Integer_valueOf_I(42));
    mcj_aastore(fargs, 2, rt_Double_valueOf_D(3.14159));
    CHECK_EQ_STR(rt_String_format(S("%s=%04d %.2f"), fargs), "pi=0042 3.14");

    // StringBuilder surrogate-preserving reverse
    McjObj* sb = mcj_new_StringBuilder();
    rt_SB_init(sb);
    rt_SB_append_S(sb, emoji);
    rt_SB_reverse(sb);
    McjString* rev = static_cast<McjString*>(rt_SB_toString(sb));
    CHECK(rt_String_length(rev) == 4);
    CHECK(rt_String_charAt(rev, 0) == 'Z');
    CHECK(rt_String_charAt(rev, 1) == 0xD83D);
    CHECK(rt_String_charAt(rev, 2) == 0xDE00);
    CHECK(rt_String_charAt(rev, 3) == 'A');
}

void test_arrays_and_types() {
    McjObjArray* sa = mcj_new_obj_array(&MCJ_CLS_java_lang_String, 3);
    const McjClassInfo* oa_cls = mcj_array_class(&MCJ_CLS_java_lang_Object);
    CHECK(mcj_instanceof(sa, oa_cls) == 1);
    CHECK(mcj_instanceof(sa, &MCJ_CLS_java_lang_Cloneable) == 1);
    CHECK(mcj_instanceof(sa, &MCJ_CLS_java_io_Serializable) == 1);
    mcj_aastore(sa, 0, S("ok"));
    mcj_aastore(sa, 1, nullptr);
    CHECK_THROWS(MCJ_CID_ARRAY_STORE_EXCEPTION, mcj_aastore(sa, 2, rt_Integer_valueOf_I(7)));
    CHECK_THROWS(MCJ_CID_NEGATIVE_ARRAY_SIZE_EXCEPTION, mcj_new_prim_array(10, -1));
    CHECK_THROWS(MCJ_CID_ARRAY_INDEX_OUT_OF_BOUNDS_EXCEPTION, mcj_aaload(sa, 3));

    // boolean[] masking
    McjObj* za = mcj_new_prim_array(4, 2);
    mcj_bastore(za, 0, 5);
    mcj_bastore(za, 1, 2);
    CHECK(mcj_baload(za, 0) == 1);
    CHECK(mcj_baload(za, 1) == 0);

    // multianewarray validates all dims before allocating
    int32_t bad_dims[2] = {2, -3};
    const McjClassInfo* ii_cls = mcj_array_class(&MCJ_CLS_ARR_I);
    CHECK_THROWS(MCJ_CID_NEGATIVE_ARRAY_SIZE_EXCEPTION, mcj_multianewarray(ii_cls, bad_dims, 2));

    int32_t dims[2] = {2, 3};
    McjObj* mat = mcj_multianewarray(ii_cls, dims, 2);
    CHECK(mcj_array_length(mat) == 2);
    McjObj* row1 = mcj_aaload(mat, 1);
    CHECK(mcj_array_length(row1) == 3);
    mcj_iastore(row1, 2, 99);
    CHECK(mcj_iaload(row1, 2) == 99);

    // Overlapping arraycopy
    McjObj* ia = mcj_new_prim_array(10, 5);
    for (int i = 0; i < 5; ++i) mcj_iastore(ia, i, i + 1);
    rt_System_arraycopy(ia, 0, ia, 2, 3);
    CHECK(mcj_iaload(ia, 0) == 1 && mcj_iaload(ia, 1) == 2 && mcj_iaload(ia, 2) == 1 &&
          mcj_iaload(ia, 3) == 2 && mcj_iaload(ia, 4) == 3);

    // Arrays.sort & binarySearch & float NaN/-0.0
    McjObj* da = mcj_new_prim_array(7, 4);
    mcj_dastore(da, 0, NAN);
    mcj_dastore(da, 1, 0.0);
    mcj_dastore(da, 2, -0.0);
    mcj_dastore(da, 3, -1.0);
    rt_Arrays_sort_D(da);
    CHECK(mcj_daload(da, 0) == -1.0);
    CHECK(std::signbit(mcj_daload(da, 1)) == true);
    CHECK(std::signbit(mcj_daload(da, 2)) == false);
    CHECK(std::isnan(mcj_daload(da, 3)) == true);
}

void test_primitives_and_math() {
    // Integer cache -128..127
    CHECK(rt_Integer_valueOf_I(127) == rt_Integer_valueOf_I(127));
    CHECK(rt_Integer_valueOf_I(-128) == rt_Integer_valueOf_I(-128));
    CHECK(rt_Integer_valueOf_I(128) != rt_Integer_valueOf_I(128));
    CHECK(rt_Integer_parseInt_I(S("ff"), 16) == 255);
    CHECK_EQ_STR(rt_Integer_toHexString(-1), "ffffffff");
    CHECK(rt_Integer_bitCount(0b101101) == 4);
    CHECK(rt_Integer_numberOfLeadingZeros(1) == 31);
    CHECK(rt_Integer_numberOfTrailingZeros(8) == 3);
    CHECK(rt_Integer_rotateLeft(1, 31) == INT32_MIN);

    // Float/Double MIN_VALUE exact Java formatting
    CHECK_EQ_STR(rt_Float_toString_F(std::numeric_limits<float>::denorm_min()), "1.4E-45");
    CHECK_EQ_STR(rt_Double_toString_D(std::numeric_limits<double>::denorm_min()), "4.9E-324");
    CHECK_EQ_STR(rt_Double_toString_D(1.0), "1.0");
    CHECK_EQ_STR(rt_Double_toString_D(-0.0), "-0.0");
    CHECK(rt_Double_compare(-0.0, 0.0) < 0);
    CHECK(rt_Double_compare(NAN, NAN) == 0);
    CHECK(rt_Double_compare(NAN, INFINITY) > 0);

    // Math
    CHECK(rt_Math_floorDiv_I(-3, 2) == -2);
    CHECK(rt_Math_floorMod_I(-3, 2) == 1);
    CHECK_THROWS(MCJ_CID_ARITHMETIC_EXCEPTION, rt_Math_addExact_I(INT32_MAX, 1));
    CHECK_THROWS(MCJ_CID_ARITHMETIC_EXCEPTION, rt_Math_multiplyExact_I(100000, 100000));
    CHECK(rt_Math_round_D(-1.5) == -1);
    CHECK(rt_Math_round_D(2.5) == 3);
    CHECK(rt_Math_round_D(0.5) == 1);
    CHECK(rt_Math_round_D(-0.5) == 0);
    CHECK(rt_Math_round_D(0.49999999999999994) == 0);
    CHECK(rt_Math_round_F(0.49999997f) == 0);
    CHECK(rt_Math_round_F(0.5f) == 1);
    CHECK(rt_Math_round_F(-0.5f) == 0);
    CHECK(rt_Math_round_F(-0.5000001f) == -1);
    CHECK(std::signbit(rt_Math_max_D(-0.0, 0.0)) == false);
    CHECK(std::signbit(rt_Math_min_D(-0.0, 0.0)) == true);
}

static McjClinitState g_test_clinit_ok;
static int g_test_clinit_runs = 0;
static void test_clinit_ok_body() {
    ++g_test_clinit_runs;
    // Re-entrant call from same thread must not deadlock
    mcj_clinit_exec(&g_test_clinit_ok, &MCJ_CLS_java_lang_Object, test_clinit_ok_body);
}

static McjClinitState g_test_clinit_fail;
static void test_clinit_fail_body() {
    mcj_throw_iae("boom");
}

static void recurse_stack_frames(int depth) {
    static const McjMethodMeta meta{"Test", "recurse", "Test.java", nullptr, 0};
    McjStackFrame frame(&meta, nullptr);
    if (depth > 0) recurse_stack_frames(depth - 1);
}

void test_monitors_clinit_stack() {
    McjObj* lock = mcj_new_Object();
    // wait without monitor -> IllegalMonitorStateException("current thread is not owner")
    try {
        rt_Object_wait(lock);
        CHECK(false);
    } catch (McjObj* ex) {
        CHECK(ex->klass->cls_id == MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION);
        CHECK_EQ_STR(rt_Throwable_getMessage(ex), "current thread is not owner");
    }

    // Reentrant monitor + wait/notify across threads
    bool signaled = false;
    std::thread notifier([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        McjMonitorGuard g(lock);
        signaled = true;
        rt_Object_notify(lock);
    });
    {
        McjMonitorGuard g1(lock);
        McjMonitorGuard g2(lock);
        CHECK(rt_Thread_holdsLock(lock) == 1);
        while (!signaled) rt_Object_wait_J(lock, 1000);
        CHECK(rt_Thread_holdsLock(lock) == 1);
    }
    CHECK(rt_Thread_holdsLock(lock) == 0);
    notifier.join();

    // <clinit>
    mcj_clinit_exec(&g_test_clinit_ok, &MCJ_CLS_java_lang_Object, test_clinit_ok_body);
    mcj_clinit_exec(&g_test_clinit_ok, &MCJ_CLS_java_lang_Object, test_clinit_ok_body);
    CHECK(g_test_clinit_runs == 1);
    CHECK_THROWS(MCJ_CID_EXCEPTION_IN_INITIALIZER_ERROR,
                 mcj_clinit_exec(&g_test_clinit_fail, &MCJ_CLS_java_lang_Object, test_clinit_fail_body));
    CHECK_THROWS(MCJ_CID_NO_CLASS_DEF_FOUND_ERROR,
                 mcj_clinit_exec(&g_test_clinit_fail, &MCJ_CLS_java_lang_Object, test_clinit_fail_body));

    // StackOverflowError guard
    CHECK_THROWS(MCJ_CID_STACK_OVERFLOW_ERROR, recurse_stack_frames(5000));

    // b6b-2: Contended 8-thread thin-lock monitor stress (mutual exclusion,
    // recursion, waiter-gated wakeups, IllegalMonitorStateException, wait/notifyAll).
    {
        McjObj* mlock = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
        McjGcKeep _km(mlock);
        CHECK(rt_Thread_holdsLock(mlock) == 0);
        CHECK_THROWS(MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION, mcj_monitorexit(mlock));
        CHECK_THROWS(MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION, rt_Object_notify(mlock));
        CHECK_THROWS(MCJ_CID_ILLEGAL_MONITOR_STATE_EXCEPTION, rt_Object_notifyAll(mlock));

        constexpr int kThreads = 8;
        constexpr int kIters = 10000;
        int64_t counter = 0;
        int64_t in_cs = 0;
        std::atomic<int> overlap{0};
        std::atomic<int> bad_exit{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&]() {
                for (int i = 0; i < kIters; ++i) {
                    mcj_monitorenter(mlock);
                    if ((i & 7) == 0) mcj_monitorenter(mlock);
                    if (in_cs != 0) overlap.fetch_add(1, std::memory_order_relaxed);
                    ++in_cs;
                    ++counter;
                    --in_cs;
                    if ((i & 7) == 0) {
                        if (!rt_Thread_holdsLock(mlock)) bad_exit.fetch_add(1);
                        mcj_monitorexit(mlock);
                        if (!rt_Thread_holdsLock(mlock)) bad_exit.fetch_add(1);
                    }
                    mcj_monitorexit(mlock);
                }
            });
        }
        for (auto& w : workers) w.join();
        CHECK(counter == static_cast<int64_t>(kThreads) * kIters);
        CHECK(overlap.load() == 0);
        CHECK(bad_exit.load() == 0);
        CHECK(rt_Thread_holdsLock(mlock) == 0);

        // 8-thread wait/notifyAll wave with recursion depth preserved across wait.
        McjObj* wlock = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
        McjGcKeep _kw(wlock);
        int ready = 0;
        bool go = false;
        int woke = 0;
        std::atomic<int> rec_ok{0};
        workers.clear();
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&]() {
                mcj_monitorenter(wlock);
                mcj_monitorenter(wlock);
                mcj_monitorenter(wlock);
                ++ready;
                if (ready == kThreads) rt_Object_notifyAll(wlock);
                while (!go) rt_Object_wait(wlock);
                ++woke;
                mcj_monitorexit(wlock);
                bool still1 = rt_Thread_holdsLock(wlock) != 0;
                mcj_monitorexit(wlock);
                bool still2 = rt_Thread_holdsLock(wlock) != 0;
                mcj_monitorexit(wlock);
                bool still3 = rt_Thread_holdsLock(wlock) != 0;
                if (still1 && still2 && !still3) rec_ok.fetch_add(1);
            });
        }
        {
            McjMonitorGuard g(wlock);
            while (ready < kThreads) rt_Object_wait(wlock);
            go = true;
            rt_Object_notifyAll(wlock);
        }
        for (auto& w : workers) w.join();
        CHECK(woke == kThreads);
        CHECK(rec_ok.load() == kThreads);
        CHECK(rt_Thread_holdsLock(wlock) == 0);
    }
}

void test_collections_and_utils() {
    // ArrayList + sort
    McjObj* list = mcj_new_ArrayList();
    rt_List_init(list);
    rt_Collection_add(list, rt_Integer_valueOf_I(30));
    rt_Collection_add(list, rt_Integer_valueOf_I(10));
    rt_Collection_add(list, rt_Integer_valueOf_I(20));
    rt_Collections_sort(list);
    CHECK(rt_Number_intValue(rt_List_get(list, 0)) == 10);
    CHECK(rt_Number_intValue(rt_List_get(list, 2)) == 30);

    // Unmodifiable wrapper
    McjObj* ulist = rt_Collections_unmodifiableList(list);
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Collection_add(ulist, rt_Integer_valueOf_I(40)));

    // LinkedHashMap accessOrder
    McjObj* lhm = mcj_new_LinkedHashMap();
    rt_Map_init_IFZ(lhm, 16, 0.75f, 1);
    rt_Map_put(lhm, S("a"), rt_Integer_valueOf_I(1));
    rt_Map_put(lhm, S("b"), rt_Integer_valueOf_I(2));
    rt_Map_put(lhm, S("c"), rt_Integer_valueOf_I(3));
    (void)rt_Map_get(lhm, S("a")); // moves 'a' to end
    McjObj* ks = rt_Map_keySet(lhm);
    McjObj* it = rt_Iterable_iterator(ks);
    CHECK_EQ_STR(rt_Iterator_next(it), "b");
    CHECK_EQ_STR(rt_Iterator_next(it), "c");
    CHECK_EQ_STR(rt_Iterator_next(it), "a");

    // TreeMap
    McjObj* tm = mcj_new_TreeMap();
    rt_Map_init(tm);
    rt_Map_put(tm, S("c"), rt_Integer_valueOf_I(3));
    rt_Map_put(tm, S("a"), rt_Integer_valueOf_I(1));
    rt_Map_put(tm, S("b"), rt_Integer_valueOf_I(2));
    CHECK_EQ_STR(rt_Map_firstKey(tm), "a");
    CHECK_EQ_STR(rt_Map_lastKey(tm), "c");

    // PriorityQueue
    McjObj* pq = mcj_new_PriorityQueue();
    rt_List_init(pq);
    rt_Collection_add(pq, rt_Integer_valueOf_I(5));
    rt_Collection_add(pq, rt_Integer_valueOf_I(1));
    rt_Collection_add(pq, rt_Integer_valueOf_I(3));
    CHECK(rt_Number_intValue(rt_Deque_poll(pq)) == 1);
    CHECK(rt_Number_intValue(rt_Deque_poll(pq)) == 3);
    CHECK(rt_Number_intValue(rt_Deque_poll(pq)) == 5);

    // WeakHashMap
    McjObj* whm = mcj_new_WeakHashMap();
    rt_Map_init(whm);
    McjObj* wk = S("wk");
    rt_Map_put(whm, wk, rt_Integer_valueOf_I(77));
    CHECK(rt_Number_intValue(rt_Map_get(whm, wk)) == 77);

    // Exact OpenJDK java.util.Random(42) sequence
    McjObj* rnd = mcj_new_Random();
    rt_Random_init_J(rnd, 42);
    CHECK(rt_Random_nextInt(rnd) == -1170105035);
    CHECK(rt_Random_nextInt_I(rnd, 100) == 63);

    // Base64
    McjObj* raw = rt_String_getBytes(S("Hello, mcj!"));
    McjObj* enc = rt_Base64Encoder_encodeToString(rt_Base64_getEncoder(), raw);
    CHECK_EQ_STR(enc, "SGVsbG8sIG1jaiE=");
    McjObj* dec = rt_Base64Decoder_decode_S(rt_Base64_getDecoder(), enc);
    McjObj* dec_s = mcj_new_String();
    rt_String_init_B(dec_s, dec);
    CHECK_EQ_STR(dec_s, "Hello, mcj!");

    // Pattern / Matcher
    McjObj* pat = rt_Pattern_compile(S("(\\w+)=(\\d+)"));
    McjObj* mat = rt_Pattern_matcher(pat, S("x=12 y=34"));
    CHECK(rt_Matcher_find(mat) == 1);
    CHECK_EQ_STR(rt_Matcher_group_I(mat, 1), "x");
    CHECK_EQ_STR(rt_Matcher_group_I(mat, 2), "12");
    CHECK(rt_Matcher_find(mat) == 1);
    CHECK_EQ_STR(rt_Matcher_group_I(mat, 1), "y");
    CHECK_EQ_STR(rt_Matcher_group_I(mat, 2), "34");
}

void test_io_and_nio() {
    // DataOutputStream / DataInputStream + skipBytes
    McjObj* baos = mcj_new_ByteArrayOutputStream();
    rt_BAOS_init(baos);
    McjObj* dos = mcj_new_DataOutputStream();
    rt_DOS_init(dos, baos);
    rt_DOS_writeInt(dos, 0x12345678);
    rt_DOS_writeLong(dos, 0x0102030405060708LL);
    rt_DOS_writeUTF(dos, S("hi-utf"));
    McjObj* bytes = rt_BAOS_toByteArray(baos);

    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, bytes);
    McjObj* dis = mcj_new_DataInputStream();
    rt_DIS_init(dis, bais);
    CHECK(rt_DIS_readInt(dis) == 0x12345678);
    CHECK(rt_DIS_skipBytes(dis, 8) == 8);
    CHECK_EQ_STR(rt_DIS_readUTF(dis), "hi-utf");

    // ByteBuffer direct hasArray == false (OpenJDK parity) & endianness
    McjObj* dbb = rt_ByteBuffer_allocateDirect(16);
    CHECK(rt_Buffer_hasArray(dbb) == 0);
    McjObj* bb = rt_ByteBuffer_allocate(16);
    CHECK(rt_Buffer_hasArray(bb) == 1);
    rt_ByteBuffer_order_BO(bb, mcj_byte_order_little());
    rt_ByteBuffer_putInt(bb, 0x01020304);
    rt_Buffer_flip(bb);
    CHECK(rt_ByteBuffer_get(bb) == 0x04);
    CHECK(rt_ByteBuffer_get(bb) == 0x03);

    // Charset exceptions
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_CHARSET_EXCEPTION, rt_Charset_forName(S("NO-SUCH-CHARSET-XYZ")));
}

struct CounterRunnable : McjObj {
    std::atomic<int>* counter;
    McjObj* latch;
    CounterRunnable(std::atomic<int>* c, McjObj* l)
        : McjObj(&MCJ_CLS_java_lang_Object), counter(c), latch(l) {}
    void j_run() override {
        for (int i = 0; i < 1000; ++i) counter->fetch_add(1, std::memory_order_relaxed);
        rt_CountDownLatch_countDown(latch);
    }
};

void test_concurrency() {
    McjObj* ai = mcj_new_AtomicInteger();
    rt_AtomicInteger_init_I(ai, 10);
    CHECK(rt_AtomicInteger_compareAndSet(ai, 10, 20) == 1);
    CHECK(rt_AtomicInteger_addAndGet(ai, 5) == 25);
    CHECK(rt_Number_intValue(ai) == 25);

    std::atomic<int> counter{0};
    McjObj* latch = mcj_new_CountDownLatch();
    rt_CountDownLatch_init(latch, 4);
    std::vector<McjObj*> threads;
    for (int i = 0; i < 4; ++i) {
        McjObj* t = mcj_new_Thread();
        rt_Thread_init_R(t, mcj_alloc<CounterRunnable>(&counter, latch));
        threads.push_back(t);
        rt_Thread_start(t);
    }
    CHECK(rt_CountDownLatch_await_JTU(latch, 5, mcj_time_unit(3)) == 1);
    for (McjObj* t : threads) rt_Thread_join(t);
    CHECK(counter.load() == 4000);

    // ThreadLocal
    McjObj* tl = mcj_new_ThreadLocal();
    rt_ThreadLocal_init(tl);
    CHECK(rt_ThreadLocal_get(tl) == nullptr);
    rt_ThreadLocal_set(tl, S("main-val"));
    CHECK_EQ_STR(rt_ThreadLocal_get(tl), "main-val");

    // LinkedBlockingQueue
    McjObj* lbq = mcj_new_LinkedBlockingQueue();
    rt_LBQ_init_I(lbq, 2);
    CHECK(rt_Deque_offer(lbq, S("one")) == 1);
    CHECK(rt_Deque_offer(lbq, S("two")) == 1);
    CHECK(rt_Deque_offer(lbq, S("three")) == 0);
    CHECK(rt_Collection_size(lbq) == 2);
    CHECK_EQ_STR(rt_LBQ_take(lbq), "one");
    CHECK_EQ_STR(rt_Deque_poll(lbq), "two");

    // ExecutorService
    McjObj* pool = rt_Executors_newFixedThreadPool(2);
    std::atomic<int> ec{0};
    McjObj* elatch = mcj_new_CountDownLatch();
    rt_CountDownLatch_init(elatch, 2);
    McjObj* f1 = rt_ExecutorService_submit_R(pool, mcj_alloc<CounterRunnable>(&ec, elatch));
    McjObj* f2 = rt_ExecutorService_submit_R(pool, mcj_alloc<CounterRunnable>(&ec, elatch));
    rt_Future_get(f1);
    rt_Future_get(f2);
    CHECK(ec.load() == 2000);
    rt_ExecutorService_shutdown(pool);
    CHECK(rt_ExecutorService_awaitTermination(pool, 5, mcj_time_unit(3)) == 1);
}

void test_math_and_zip() {
    // BigInteger
    McjObj* a = mcj_new_BigInteger();
    rt_BigInteger_init_S(a, S("123456789012345678901234567890"));
    McjObj* b = mcj_new_BigInteger();
    rt_BigInteger_init_S(b, S("987654321098765432109876543210"));
    CHECK_EQ_STR(rt_BigInteger_toString(rt_BigInteger_add(a, b)), "1111111110111111111011111111100");
    CHECK_EQ_STR(rt_BigInteger_toString(rt_BigInteger_divide(b, a)), "8");
    CHECK_EQ_STR(rt_BigInteger_toString(rt_BigInteger_remainder(b, a)), "9000000000900000000090");

    // Negative two's complement bitLength / bitCount / shiftRight / mod
    McjObj* m1 = rt_BigInteger_valueOf(-1);
    McjObj* m4 = rt_BigInteger_valueOf(-4);
    McjObj* m5 = rt_BigInteger_valueOf(-5);
    CHECK(rt_BigInteger_bitLength(m1) == 0);
    CHECK(rt_BigInteger_bitCount(m1) == 0);
    CHECK(rt_BigInteger_bitLength(m4) == 2);
    CHECK(rt_BigInteger_bitLength(m5) == 3);
    CHECK(rt_BigInteger_intValueExact(rt_BigInteger_shiftRight(m5, 1)) == -3);
    CHECK(rt_BigInteger_intValueExact(rt_BigInteger_mod(m5, rt_BigInteger_valueOf(3))) == 1);

    // Prime & modPow & modInverse
    McjObj* p = rt_BigInteger_valueOf(1000000007LL);
    CHECK(rt_BigInteger_isProbablePrime(p, 20) == 1);
    CHECK(rt_BigInteger_isProbablePrime(rt_BigInteger_valueOf(1000000009LL), 20) == 1);
    CHECK(rt_BigInteger_isProbablePrime(rt_BigInteger_valueOf(1000000005LL), 20) == 0);
    McjObj* inv = rt_BigInteger_modInverse(rt_BigInteger_valueOf(3), rt_BigInteger_valueOf(11));
    CHECK(rt_BigInteger_intValueExact(inv) == 4);

    // BigDecimal
    McjObj* d1 = rt_BigDecimal_valueOf_D(0.1);
    McjObj* d2 = rt_BigDecimal_valueOf_D(0.2);
    CHECK_EQ_STR(rt_BigDecimal_toPlainString(rt_BigDecimal_add(d1, d2)), "0.3");
    McjObj* exact = mcj_new_BigDecimal();
    rt_BigDecimal_init_D(exact, 0.5);
    CHECK_EQ_STR(rt_BigDecimal_toPlainString(exact), "0.5");
    CHECK_EQ_STR(rt_BigDecimal_toPlainString(rt_BigDecimal_divide_IRM(
                     rt_BigDecimal_valueOf_J(1), rt_BigDecimal_valueOf_J(3), 4, mcj_rounding_mode(4))),
                 "0.3333");
    CHECK_THROWS(MCJ_CID_ARITHMETIC_EXCEPTION,
                 rt_BigDecimal_divide(rt_BigDecimal_valueOf_J(1), rt_BigDecimal_valueOf_J(3)));

    // CRC32 / Adler32
    McjObj* crc = mcj_new_CRC32();
    rt_CRC32_update_B(crc, rt_String_getBytes(S("123456789")));
    CHECK(rt_CRC32_getValue(crc) == 0xCBF43926LL);

    // GZIP round-trip
    const char* payload = "The quick brown fox jumps over the lazy dog! The quick brown fox!";
    McjObj* gbaos = mcj_new_ByteArrayOutputStream();
    rt_BAOS_init(gbaos);
    McjObj* gos = mcj_new_GZIPOutputStream();
    rt_GZIPOS_init(gos, gbaos);
    rt_OutputStream_write_B(gos, rt_String_getBytes(S(payload)));
    rt_OutputStream_close(gos);

    McjObj* gbais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(gbais, rt_BAOS_toByteArray(gbaos));
    McjObj* gis = mcj_new_GZIPInputStream();
    rt_GZIPIS_init(gis, gbais);
    McjObj* gout = rt_InputStream_readAllBytes(gis);
    rt_InputStream_close(gis);
    McjObj* gout_s = mcj_new_String();
    rt_String_init_B(gout_s, gout);
    CHECK_EQ_STR(gout_s, payload);

    // ZIP round-trip
    McjObj* zbaos = mcj_new_ByteArrayOutputStream();
    rt_BAOS_init(zbaos);
    McjObj* zos = mcj_new_ZipOutputStream();
    rt_ZipOS_init(zos, zbaos);
    McjObj* ze1 = mcj_new_ZipEntry();
    rt_ZipEntry_init_S(ze1, S("a.txt"));
    rt_ZipOS_putNextEntry(zos, ze1);
    rt_OutputStream_write_B(zos, rt_String_getBytes(S("alpha")));
    rt_ZipOS_closeEntry(zos);
    McjObj* ze2 = mcj_new_ZipEntry();
    rt_ZipEntry_init_S(ze2, S("b.txt"));
    rt_ZipEntry_setMethod(ze2, 0); // STORED
    rt_ZipOS_putNextEntry(zos, ze2);
    rt_OutputStream_write_B(zos, rt_String_getBytes(S("beta")));
    rt_ZipOS_closeEntry(zos);
    rt_OutputStream_close(zos);

    McjObj* zbais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(zbais, rt_BAOS_toByteArray(zbaos));
    McjObj* zis = mcj_new_ZipInputStream();
    rt_ZipIS_init(zis, zbais);
    McjObj* r1 = rt_ZipIS_getNextEntry(zis);
    CHECK(r1 != nullptr);
    CHECK_EQ_STR(rt_ZipEntry_getName(r1), "a.txt");
    McjObj* r1_s = mcj_new_String();
    rt_String_init_B(r1_s, rt_InputStream_readAllBytes(zis));
    CHECK_EQ_STR(r1_s, "alpha");
    McjObj* r2 = rt_ZipIS_getNextEntry(zis);
    CHECK(r2 != nullptr);
    CHECK_EQ_STR(rt_ZipEntry_getName(r2), "b.txt");
    McjObj* r2_s = mcj_new_String();
    rt_String_init_B(r2_s, rt_InputStream_readAllBytes(zis));
    CHECK_EQ_STR(r2_s, "beta");
    CHECK(rt_ZipIS_getNextEntry(zis) == nullptr);
}

void test_reflection_and_resources() {
    McjObj* s_cls = rt_Class_forName(S("java.lang.String"));
    CHECK(s_cls == mcj_get_class_obj(&MCJ_CLS_java_lang_String));
    CHECK_EQ_STR(rt_Object_toString(s_cls), "class java.lang.String");
    CHECK_EQ_STR(rt_Class_getSimpleName(s_cls), "String");
    CHECK_EQ_STR(rt_Object_toString(mcj_get_class_obj(&MCJ_CLS_PRIM_I)), "int");
    CHECK_THROWS(MCJ_CID_CLASS_NOT_FOUND_EXCEPTION, rt_Class_forName(S("no.such.Class")));

    // Embedded resource
    static const uint8_t res_bytes[] = "hello-resource";
    static const McjResourceEntry res_entries[] = {
        {"com/example/msg.txt", res_bytes, sizeof(res_bytes) - 1}
    };
    mcj_register_resources(res_entries, 1);
    McjObj* is = rt_ClassLoader_getSystemResourceAsStream(S("com/example/msg.txt"));
    CHECK(is != nullptr);
    McjObj* rs = mcj_new_String();
    rt_String_init_B(rs, rt_InputStream_readAllBytes(is));
    CHECK_EQ_STR(rs, "hello-resource");
    CHECK(rt_Class_getResourceAsStream(s_cls, S("/com/example/msg.txt")) != nullptr);
    CHECK(rt_Class_getResourceAsStream(s_cls, S("/missing.txt")) == nullptr);

    // Reflect Array
    McjObj* arr = rt_ReflectArray_newInstance_I(mcj_get_class_obj(&MCJ_CLS_PRIM_I), 3);
    rt_ReflectArray_setInt(arr, 1, 123);
    CHECK(rt_Number_intValue(rt_ReflectArray_get(arr, 1)) == 123);
    // JLS widening checks on Reflect Array
    McjObj* carr = rt_ReflectArray_newInstance_I(mcj_get_class_obj(&MCJ_CLS_PRIM_C), 2);
    rt_ReflectArray_setChar(carr, 0, 'A');
    CHECK(rt_ReflectArray_getInt(carr, 0) == 'A');
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_ReflectArray_setShort(carr, 0, 1));
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_ReflectArray_setInt(carr, 0, 1));

    // Package & ObjectStreamClass
    McjObj* pkg = rt_Class_getPackage(s_cls);
    CHECK(pkg != nullptr);
    CHECK_EQ_STR(rt_Package_getName(pkg), "java.lang");
    McjObj* osc = rt_ObjectStreamClass_lookup(s_cls);
    CHECK(osc != nullptr);
    CHECK(rt_ObjectStreamClass_forClass(osc) == s_cls);
}

void test_milestone2_fixes() {
    // IllegalCharsetNameException(null).getMessage() == "null" (interned)
    McjObj* icne = mcj_new_IllegalCharsetNameException();
    rt_IllegalCharsetNameException_init_S(icne, nullptr);
    CHECK(rt_Throwable_getMessage(icne) == mcj_str_literal("null", 4));

    // new String(byte[], int hibyte) masks hibyte & 0xFF
    McjObj* ba = mcj_new_prim_array(8, 2);
    mcj_bastore(ba, 0, 0x34);
    mcj_bastore(ba, 1, 0x56);
    McjObj* hs = mcj_new_String();
    rt_String_init_BI(hs, ba, 0x123412);
    CHECK(rt_String_charAt(hs, 0) == 0x1234);
    CHECK(rt_String_charAt(hs, 1) == 0x1256);

    // toLowerCase/toUpperCase same-instance when unchanged
    McjObj* lo = S("already lower 123");
    CHECK(rt_String_toLowerCase(lo) == lo);
    McjObj* hi = S("ALREADY UPPER 123");
    CHECK(rt_String_toUpperCase(hi) == hi);

    // equalsIgnoreCase asymmetric Unicode pairs
    CHECK(rt_String_equalsIgnoreCase(mcj_str_from_utf16(reinterpret_cast<const uint16_t*>(u"\u0130"), 1),
                                     mcj_str_from_utf16(reinterpret_cast<const uint16_t*>(u"\u0131"), 1)) == 1);
    CHECK(rt_String_equalsIgnoreCase(mcj_str_from_utf16(reinterpret_cast<const uint16_t*>(u"\u03D1"), 1),
                                     mcj_str_from_utf16(reinterpret_cast<const uint16_t*>(u"\u03F4"), 1)) == 1);

    // String.repeat OOM guard
    CHECK_THROWS(MCJ_CID_OUT_OF_MEMORY_ERROR, rt_String_repeat(S("ab"), INT32_MAX));

    // Integer/Long/Byte/Short decode(null) -> NPE
    CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_Integer_decode(nullptr));
    CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_Long_decode(nullptr));
    CHECK(rt_Number_byteValue(rt_Byte_decode(S("0x10"))) == 16);
    CHECK(rt_Number_shortValue(rt_Short_decode(S("#100"))) == 256);

    // BigDecimal.toPlainString OOM guard
    McjObj* huge = mcj_new_BigDecimal();
    rt_BigDecimal_init_S(huge, S("1E-2147483647"));
    CHECK_THROWS(MCJ_CID_OUT_OF_MEMORY_ERROR, rt_BigDecimal_toPlainString(huge));

    // Self-referential set hashCode -> StackOverflowError (no SIGSEGV)
    McjObj* s = mcj_new_HashSet();
    rt_Set_init(s);
    rt_Collection_add(s, s);
    CHECK_THROWS(MCJ_CID_STACK_OVERFLOW_ERROR, rt_Object_hashCode(s));

    // EmptyMapIterator fail-fast CME
    McjObj* hm = mcj_new_HashMap();
    rt_Map_init(hm);
    McjObj* it = rt_Iterable_iterator(rt_Map_entrySet(hm));
    rt_Map_put(hm, S("k"), S("v"));
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_Iterator_next(it));

    // SubList modCount CME (incl. nested subList)
    McjObj* root = mcj_new_ArrayList();
    rt_List_init(root);
    McjObj* sub = rt_List_subList(root, 0, 0);
    rt_Collection_add(root, S("x"));
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_Collection_size(sub));
    McjObj* subsub = rt_List_subList(sub, 0, 0);
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_Collection_size(subsub));
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_Collection_add(subsub, S("y")));

    // Pattern \p{InCombiningDiacriticalMarks}+
    McjObj* pat = rt_Pattern_compile(S("\\p{InCombiningDiacriticalMarks}+"));
    CHECK(pat != nullptr);

    // WeakReference & CyclicBarrier
    McjObj* wr = mcj_new_WeakReference();
    McjObj* target = S("kept");
    rt_Reference_init_O(wr, target);
    CHECK(rt_Reference_get(wr) == target);
    rt_Reference_clear(wr);
    CHECK(rt_Reference_get(wr) == nullptr);

    McjObj* cb = mcj_new_CyclicBarrier();
    rt_CyclicBarrier_init_I(cb, 2);
    int32_t idx_t = -1;
    std::thread bt([&]() { idx_t = rt_CyclicBarrier_await(cb); });
    int32_t idx_m = rt_CyclicBarrier_await(cb);
    bt.join();
    CHECK((idx_t == 0 && idx_m == 1) || (idx_t == 1 && idx_m == 0));

    // IntBuffer view over ByteBuffer
    McjObj* bb = rt_ByteBuffer_allocate(8);
    McjObj* ib = rt_ByteBuffer_asIntBuffer(bb);
    rt_IntBuffer_put_I(ib, 0x11223344);
    CHECK(rt_ByteBuffer_getInt_I(bb, 0) == 0x11223344);
}

void test_milestone3_fixes() {
    // 1. Objects.requireNonNullElse / requireNonNullElseGet exact NPE messages
    try { rt_Objects_requireNonNullElse(nullptr, nullptr); CHECK(false); }
    catch (McjObj* ex) { CHECK(static_cast<McjThrowable*>(ex)->detail_message->to_utf8() == "defaultObj"); }
    try { rt_Objects_requireNonNullElseGet(nullptr, nullptr); CHECK(false); }
    catch (McjObj* ex) { CHECK(static_cast<McjThrowable*>(ex)->detail_message->to_utf8() == "supplier"); }

    // 2. Character.UnicodeBlock & negative code points
    CHECK(rt_Character_UnicodeBlock_of_C(0xFFFE) == mcj_unicode_block_specials());
    CHECK(rt_Character_UnicodeBlock_of_C(0xFFFF) == mcj_unicode_block_specials());
    CHECK(rt_Character_UnicodeBlock_of_I('A') == mcj_unicode_block_basic_latin());
    CHECK(rt_Character_isUnicodeIdentifierStart(-1) == 0);
    CHECK(rt_Character_isUnicodeIdentifierPart(0x110000) == 0);
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_Character_UnicodeBlock_of_I(-1));

    // 3. Primitive ByteBuffer views & CharBuffer.slice(II) / equals
    McjObj* bb = rt_ByteBuffer_allocate(16);
    McjObj* sb = rt_ByteBuffer_asShortBuffer(bb);
    rt_ShortBuffer_put_I(sb, 0, 0x1234);
    CHECK(rt_ByteBuffer_getShort_I(bb, 0) == 0x1234);
    McjObj* lb = rt_ByteBuffer_asLongBuffer(bb);
    rt_LongBuffer_put_I(lb, 1, 0x0102030405060708LL);
    CHECK(rt_LongBuffer_get_I(lb, 1) == 0x0102030405060708LL);
    McjObj* cb = rt_CharBuffer_wrap_CS(S("0123test89"));
    McjObj* sl = rt_CharBuffer_slice_II(cb, 4, 4);
    CHECK(sl->j_toString()->to_utf8() == "test");
    CHECK(sl->j_equals(rt_CharBuffer_wrap_CS(S("test"))));
    CHECK_THROWS(MCJ_CID_INDEX_OUT_OF_BOUNDS_EXCEPTION, rt_CharBuffer_slice_II(cb, 8, 5));

    // 4. CharsetDecoder / URLDecoder
    McjObj* dec = rt_Charset_newDecoder(mcj_charset_utf8());
    rt_CharsetDecoder_onMalformedInput(dec, mcj_coding_error_report());
    McjObj* raw_b = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 2);
    static_cast<McjByteArray*>(raw_b)->elems = {'h', 'i'};
    McjObj* dec_cb = rt_CharsetDecoder_decode_BB(dec, rt_ByteBuffer_wrap_B(raw_b));
    CHECK(dec_cb->j_toString()->to_utf8() == "hi");
    McjObj* bad_b = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 1);
    static_cast<McjByteArray*>(bad_b)->elems = {static_cast<int8_t>(0xFF)};
    CHECK_THROWS(MCJ_CID_MALFORMED_INPUT_EXCEPTION, rt_CharsetDecoder_decode_BB(dec, rt_ByteBuffer_wrap_B(bad_b)));
    CHECK(static_cast<McjString*>(rt_URLDecoder_decode_S(S("a+b%21"), S("UTF-8")))->to_utf8() == "a b!");

    // 5. EnumMap, live Map.values(), entrySet().equals(), TreeMap CASE_INSENSITIVE_ORDER
    McjObj* em = mcj_new_EnumMap();
    rt_EnumMap_init_Cls(em, mcj_get_class_obj(&MCJ_CLS_java_math_RoundingMode));
    rt_Map_put(em, mcj_rounding_mode(0), S("up"));
    CHECK(rt_Map_size(em) == 1);
    McjObj* hm1 = mcj_new_HashMap();
    McjObj* hm2 = mcj_new_HashMap();
    rt_Map_put(hm1, S("k"), S("v"));
    rt_Map_put(hm2, S("k"), S("v"));
    CHECK(rt_Map_entrySet(hm1)->j_equals(rt_Map_entrySet(hm2)));
    McjObj* rm_list = mcj_new_ArrayList();
    rt_Collection_add(rm_list, S("v"));
    rt_Collection_removeAll(rt_Map_values(hm1), rm_list);
    CHECK(rt_Map_isEmpty(hm1) == 1);
    McjObj* tm = mcj_new_TreeMap();
    rt_TreeMap_init_Cmp(tm, mcj_string_case_insensitive_order());
    CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_Map_put(tm, nullptr, S("x")));
    CHECK_THROWS(MCJ_CID_CLASS_CAST_EXCEPTION, rt_Map_put(tm, mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object), S("x")));

    // 6. Collections empty singletons, Hashtable.keys/elements, asLifoQueue, Base64.wrap
    CHECK(rt_Collections_emptyIterator() == rt_Collections_emptyListIterator());
    CHECK(rt_Collections_emptyEnumeration() == rt_Collections_emptyEnumeration());
    CHECK(rt_Collections_emptyEnumeration()->klass == &MCJ_CLS_java_util_Enumeration);
    CHECK(rt_Enumeration_hasMoreElements(rt_Collections_emptyEnumeration()) == 0);
    CHECK_THROWS(MCJ_CID_NO_SUCH_ELEMENT_EXCEPTION, rt_Enumeration_nextElement(rt_Collections_emptyEnumeration()));
    McjObj* ht = mcj_new_Hashtable();
    CHECK(rt_Hashtable_keys(ht) == rt_Collections_emptyEnumeration());
    CHECK(rt_Hashtable_elements(ht) == rt_Collections_emptyEnumeration());
    McjObj* lbd = mcj_new_LinkedBlockingDeque();
    rt_LBQ_init_I(lbd, 2);
    McjObj* lifo = rt_Collections_asLifoQueue(lbd);
    CHECK(rt_Deque_offer(lifo, S("a")) == 1);
    CHECK(rt_Deque_offer(lifo, S("b")) == 1);
    CHECK(rt_Deque_offer(lifo, S("c")) == 0);
    CHECK(static_cast<McjString*>(rt_Deque_poll(lifo))->to_utf8() == "b");
    McjObj* sep = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 3);
    static_cast<McjByteArray*>(sep)->elems = {'$', '$', '$'};
    McjObj* b64e = rt_Base64_getMimeEncoder_IB(2, sep); // rounds down to 0 -> no separator
    McjObj* baos = mcj_new_ByteArrayOutputStream();
    McjObj* wos = rt_Base64Encoder_wrap(b64e, baos);
    static_cast<McjOutputStream*>(wos)->os_write_buf(static_cast<McjByteArray*>(raw_b), 0, 2);
    static_cast<McjOutputStream*>(wos)->os_close();
    CHECK(static_cast<McjString*>(rt_BAOS_toString(baos))->to_utf8() == "aGk=");

    // 7. Pattern.namedGroups & Matcher.toMatchResult
    McjObj* pat = rt_Pattern_compile(S("(?<first>[a-z]+)-(?<num>[0-9]+)"));
    CHECK(rt_Map_size(rt_Pattern_namedGroups(pat)) == 2);
    McjObj* mat = rt_Pattern_matcher(pat, S("abc-42"));
    CHECK(rt_Matcher_matches(mat) == 1);
    McjObj* mr = rt_Matcher_toMatchResult(mat);
    CHECK(static_cast<McjString*>(rt_MatchResult_group_S(mr, S("first")))->to_utf8() == "abc");
    CHECK(static_cast<McjString*>(rt_MatchResult_group_S(mr, S("num")))->to_utf8() == "42");

    // 8. List.sort subList modCount (JDK-8340572) & ReentrantLock as Lock
    McjObj* lst = mcj_new_ArrayList();
    rt_Collection_add(lst, rt_Integer_valueOf_I(2));
    rt_Collection_add(lst, rt_Integer_valueOf_I(1));
    McjObj* sub = rt_List_subList(lst, 0, 2);
    rt_List_sort(sub, nullptr); // does not throw or invalidate root
    rt_List_sort(lst, nullptr); // increments root modCount
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_List_sort(sub, nullptr));
    McjObj* rl = mcj_new_ReentrantLock();
    CHECK(mcj_instanceof(rl, &MCJ_CLS_java_util_concurrent_locks_Lock));
    McjObj* rrwl = mcj_new_ReentrantReadWriteLock();
    CHECK(mcj_instanceof(rt_RRWL_readLock(rrwl), &MCJ_CLS_java_util_concurrent_locks_Lock));
    CHECK(mcj_instanceof(rt_RRWL_writeLock(rrwl), &MCJ_CLS_java_util_concurrent_locks_Lock));

    // 9. List.of/String.intern literal vs dynamic pinning
    McjString* lit = mcj_str_literal("m3_pinned_lit", 13);
    CHECK((lit->gc_bits_load() & MCJ_GC_PINNED) != 0);

    // 10. Runtime annotation registry (direct, @Inherited, @Repeatable, Method/Field/Ctor)
    static const McjClassInfo ci_ann_a{19001, "AnnA", "AnnA", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_ANNOTATION, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_ann_b{19002, "AnnB", "AnnB", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_ANNOTATION, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_ann_bs{19003, "AnnBs", "AnnBs", MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT | MCJ_ACC_ANNOTATION, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, 0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjFieldInfo f_test{"x", "I", MCJ_ACC_PUBLIC, 0, nullptr};
    static const McjMethodInfo m_test{"run", "()V", MCJ_ACC_PUBLIC, nullptr};
    static const McjMethodInfo c_test{"<init>", "()V", MCJ_ACC_PUBLIC, nullptr};
    static const McjMethodInfo m_arr[2] = {m_test, c_test};
    static const McjClassInfo ci_base{19004, "AnnBase", "AnnBase", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, &f_test, 1, m_arr, 2, nullptr};
    static const McjClassInfo ci_sub{19005, "AnnSub", "AnnSub", MCJ_ACC_PUBLIC, &ci_base, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo* const kAnnAIface[] = {&ci_ann_a, &MCJ_CLS_java_lang_annotation_Annotation};
    static const McjClassInfo* const kAnnBIface[] = {&ci_ann_b, &MCJ_CLS_java_lang_annotation_Annotation};
    static const McjClassInfo* const kAnnBsIface[] = {&ci_ann_bs, &MCJ_CLS_java_lang_annotation_Annotation};
    static const McjClassInfo ci_proxy_a{19006, "ProxyA", "ProxyA", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kAnnAIface, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_proxy_b{19007, "ProxyB", "ProxyB", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kAnnBIface, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_proxy_bs{19008, "ProxyBs", "ProxyBs", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, kAnnBsIface, 2, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    auto mk_a = +[]() -> McjObj* { return mcj_alloc<McjObj>(&ci_proxy_a); };
    auto mk_bs = +[]() -> McjObj* { return mcj_alloc<McjObj>(&ci_proxy_bs); };
    auto ext_bs = +[](McjObj*) -> McjObj* {
        auto* a = mcj_new_obj_array(&ci_ann_b, 2);
        a->elems[0] = mcj_alloc<McjObj>(&ci_proxy_b);
        a->elems[1] = mcj_alloc<McjObj>(&ci_proxy_b);
        return a;
    };
    mcj_register_inherited_annotation(&ci_ann_a);
    mcj_register_inherited_annotation(&ci_ann_b);
    mcj_register_repeatable_annotation(&ci_ann_b, &ci_ann_bs, ext_bs);
    mcj_register_annotation(&ci_base, &ci_ann_a, mk_a);
    mcj_register_annotation(&ci_base, &ci_ann_bs, mk_bs);
    mcj_register_annotation(&f_test, &ci_ann_a, mk_a);
    mcj_register_annotation(&m_arr[0], &ci_ann_a, mk_a);
    mcj_register_annotation(&m_arr[1], &ci_ann_a, mk_a);
    McjObj* cls_sub = mcj_get_class_obj(&ci_sub);
    McjObj* cls_base = mcj_get_class_obj(&ci_base);
    McjObj* got_a = rt_Class_getAnnotation(cls_sub, mcj_get_class_obj(&ci_ann_a));
    CHECK(got_a != nullptr);
    CHECK(rt_Annotation_annotationType(got_a) == mcj_get_class_obj(&ci_ann_a));
    CHECK(rt_Class_getDeclaredAnnotation(cls_sub, mcj_get_class_obj(&ci_ann_a)) == nullptr);
    CHECK(static_cast<McjObjArray*>(rt_Class_getAnnotations(cls_sub))->length == 1);
    CHECK(static_cast<McjObjArray*>(rt_Class_getDeclaredAnnotations(cls_base))->length == 2);
    CHECK(static_cast<McjObjArray*>(rt_Class_getAnnotationsByType(cls_sub, mcj_get_class_obj(&ci_ann_b)))->length == 2);
    CHECK(static_cast<McjObjArray*>(rt_Class_getDeclaredAnnotationsByType(cls_sub, mcj_get_class_obj(&ci_ann_b)))->length == 0);
    McjObj* rf = static_cast<McjObjArray*>(rt_Class_getDeclaredFields(cls_base))->elems[0];
    CHECK(rt_Field_isAnnotationPresent(rf, mcj_get_class_obj(&ci_ann_a)) == 1);
    CHECK(static_cast<McjObjArray*>(rt_Field_getAnnotations(rf))->length == 1);
    McjObj* rm = rt_Class_getDeclaredMethod(cls_base, S("run"), mcj_new_obj_array(&MCJ_CLS_java_lang_Class, 0));
    CHECK(rt_Method_isAnnotationPresent(rm, mcj_get_class_obj(&ci_ann_a)) == 1);
    CHECK(static_cast<McjObjArray*>(rt_Method_getAnnotations(rm))->length == 1);
    McjObj* rc = rt_Class_getDeclaredConstructor(cls_base, mcj_new_obj_array(&MCJ_CLS_java_lang_Class, 0));
    CHECK(rt_Constructor_isAnnotationPresent(rc, mcj_get_class_obj(&ci_ann_a)) == 1);
    CHECK(static_cast<McjObjArray*>(rt_Constructor_getAnnotations(rc))->length == 1);

    // 11. TreeSet.descendingIterator()
    McjObj* ts = mcj_new_TreeSet();
    rt_Collection_add(ts, S("a"));
    rt_Collection_add(ts, S("b"));
    rt_Collection_add(ts, S("c"));
    McjObj* dit = rt_Collection_descendingIterator(ts);
    CHECK(static_cast<McjString*>(dit->j_next())->to_utf8() == "c");
    rt_Iterator_remove(dit);
    CHECK(static_cast<McjString*>(dit->j_next())->to_utf8() == "b");
    CHECK(rt_Collection_size(ts) == 2);

    // 12. Nested-class introspection, reflect.Type, ConcurrentMap, Method.equals
    static const McjClassInfo ci_outer{19010, "Outer", "Outer", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_mem{19011, "Outer$Member", "Outer$Member", MCJ_ACC_PUBLIC | MCJ_ACC_STATIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_anon{19012, "Outer$1", "Outer$1", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    static const McjClassInfo ci_loc{19013, "Outer$1Local", "Outer$1Local", MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr};
    mcj_register_class(&ci_outer);
    CHECK(rt_Class_isMemberClass(mcj_get_class_obj(&ci_mem)) == 1);
    CHECK(rt_Class_isAnonymousClass(mcj_get_class_obj(&ci_anon)) == 1);
    CHECK(rt_Class_isLocalClass(mcj_get_class_obj(&ci_loc)) == 1);
    CHECK(rt_Class_getEnclosingClass(mcj_get_class_obj(&ci_mem)) == mcj_get_class_obj(&ci_outer));
    CHECK(rt_Class_getDeclaringClass(mcj_get_class_obj(&ci_anon)) == nullptr);
    CHECK(mcj_instanceof(mcj_get_class_obj(&ci_outer), &MCJ_CLS_java_lang_reflect_Type));
    CHECK(mcj_instanceof(mcj_new_ConcurrentHashMap(), &MCJ_CLS_java_util_concurrent_ConcurrentMap));
    McjObj* rm2 = rt_Class_getDeclaredMethod(cls_base, S("run"), mcj_new_obj_array(&MCJ_CLS_java_lang_Class, 0));
    CHECK(rm->j_equals(rm2) && rm->j_hashCode() == rm2->j_hashCode());

    // 13. Runtime memory stats & GC-mode allocator (stw vs none TLAB block allocator)
    McjObj* rt = rt_Runtime_getRuntime();
    int64_t tot_mem = rt_Runtime_totalMemory(rt);
    int64_t free_mem = rt_Runtime_freeMemory(rt);
    int64_t max_mem = rt_Runtime_maxMemory(rt);
    CHECK(tot_mem > 0 && free_mem >= 0 && free_mem <= tot_mem && max_mem >= tot_mem);

    // Alignment, zero-init of mcj_alloc_bytes, and TLAB-backed arrays
    for (int i = 0; i < 64; ++i) {
        McjObj* o = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
        CHECK((reinterpret_cast<uintptr_t>(o) & (alignof(McjObj) - 1u)) == 0u);
    }
    void* zbuf = mcj_alloc_bytes(137);
    CHECK(zbuf != nullptr);
    bool all_zero = true;
    for (size_t i = 0; i < 137; ++i) {
        if (static_cast<const uint8_t*>(zbuf)[i] != 0) { all_zero = false; break; }
    }
    CHECK(all_zero);
    mcj_free_bytes(zbuf);

    auto* ia = static_cast<McjIntArray*>(mcj_new_prim_array(10, 128));
    CHECK(ia->length == 128 && ia->elems[0] == 0 && ia->elems[127] == 0);
    ia->elems[42] = 999;
    auto* ia_clone = static_cast<McjIntArray*>(mcj_array_clone(ia));
    CHECK(ia_clone->length == 128 && ia_clone->elems[42] == 999);
    ia_clone->elems[42] = 1;
    CHECK(ia->elems[42] == 999);

#if MCJ_GC_MODE == 0
    // Verify 16-byte/32-byte alignment, slab growth across >256 KB, oversized direct block,
    // System.gc() no-op, and multi-threaded TLAB isolation.
    struct alignas(32) AlignedObj : McjObj {
        uint64_t payload[4]{1, 2, 3, 4};
        AlignedObj() : McjObj(&MCJ_CLS_java_lang_Object) {}
    };
    AlignedObj* ao = mcj_alloc<AlignedObj>();
    CHECK((reinterpret_cast<uintptr_t>(ao) & 31u) == 0u);

    size_t blocks_before = mcj_arena_block_count();
    size_t slabs_before = mcj_arena_total_slab_bytes();
    for (int i = 0; i < 10000; ++i) {
        (void)mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
    }
    CHECK(mcj_arena_block_count() > blocks_before);
    CHECK(mcj_arena_total_slab_bytes() > slabs_before);

    // Oversized allocation (> 4 MB / 2) goes to a direct block without clobbering active TLAB
    size_t blocks_pre_big = mcj_arena_block_count();
    uint8_t* tlab_cur_before = g_mcj_tlab.cur;
    void* big = mcj_alloc_bytes(3u * 1024u * 1024u);
    CHECK(big != nullptr && (reinterpret_cast<uintptr_t>(big) & 15u) == 0u);
    CHECK(mcj_arena_block_count() == blocks_pre_big + 1);
    CHECK(g_mcj_tlab.cur == tlab_cur_before);

    // System.gc() is a no-op (slab bytes & live object unchanged)
    size_t slabs_pre_gc = mcj_arena_total_slab_bytes();
    rt_Runtime_gc(rt);
    CHECK(mcj_arena_total_slab_bytes() == slabs_pre_gc);
    CHECK(ao->payload[3] == 4);

    // Multi-threaded TLAB isolation: 8 threads allocate disjoint objects concurrently
    struct TlabTaggedObj : McjObj {
        uint32_t tag = 0;
        TlabTaggedObj() : McjObj(&MCJ_CLS_java_lang_Object) {}
    };
    constexpr int kThreads = 8;
    constexpr int kPerThread = 2000;
    std::vector<std::vector<uintptr_t>> addrs(kThreads);
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            addrs[t].reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i) {
                auto* o = mcj_alloc<TlabTaggedObj>();
                o->tag = static_cast<uint32_t>((t << 20) | i);
                addrs[t].push_back(reinterpret_cast<uintptr_t>(o));
            }
        });
    }
    for (auto& w : workers) w.join();
    std::vector<uintptr_t> all_addrs;
    all_addrs.reserve(kThreads * kPerThread);
    bool hashes_ok = true;
    for (int t = 0; t < kThreads; ++t) {
        for (int i = 0; i < kPerThread; ++i) {
            auto* o = reinterpret_cast<TlabTaggedObj*>(addrs[t][static_cast<size_t>(i)]);
            if (o->tag != static_cast<uint32_t>((t << 20) | i)) hashes_ok = false;
            all_addrs.push_back(addrs[t][static_cast<size_t>(i)]);
        }
    }
    std::sort(all_addrs.begin(), all_addrs.end());
    CHECK(hashes_ok);
    CHECK(std::unique(all_addrs.begin(), all_addrs.end()) == all_addrs.end());
#else
    // 24-byte McjObj header, 24/40/56 B slab classes, alignment, and concurrent monitor_bits safety.
    static_assert(sizeof(McjObj) == 24 && alignof(McjObj) == 8);
    struct Obj24 : McjObj { Obj24() : McjObj(&MCJ_CLS_java_lang_Object) {} };
    struct Obj32 : McjObj { uint64_t a = 1; Obj32() : McjObj(&MCJ_CLS_java_lang_Object) {} };
    struct Obj40 : McjObj { uint64_t a = 1, b = 2; Obj40() : McjObj(&MCJ_CLS_java_lang_Object) {} };
    struct Obj56 : McjObj { uint64_t a[4]{1, 2, 3, 4}; Obj56() : McjObj(&MCJ_CLS_java_lang_Object) {} };
    struct alignas(16) Obj48A16 : McjObj { uint64_t a = 1, b = 2, c = 3; Obj48A16() : McjObj(&MCJ_CLS_java_lang_Object) {} };
    static_assert(sizeof(Obj24) == 24 && sizeof(Obj32) == 32 && sizeof(Obj40) == 40 &&
                  sizeof(Obj56) == 56 && sizeof(Obj48A16) == 48);
    McjObj* p24 = mcj_alloc<Obj24>();
    McjObj* p40 = mcj_alloc<Obj40>();
    McjObj* p56 = mcj_alloc<Obj56>();
    Obj48A16* pa16 = mcj_alloc<Obj48A16>();
    CHECK((reinterpret_cast<uintptr_t>(p24) & 7u) == 0u);
    CHECK((reinterpret_cast<uintptr_t>(p40) & 7u) == 0u);
    CHECK((reinterpret_cast<uintptr_t>(p56) & 7u) == 0u);
    CHECK((reinterpret_cast<uintptr_t>(pa16) & 15u) == 0u);
    CHECK(pa16->a == 1 && pa16->c == 3);
    McjObj* c24 = mcjc_new_obj_24(&MCJ_CLS_java_lang_Object);
    McjObj* c40 = mcjc_new_obj_40(&MCJ_CLS_java_lang_Object);
    McjObj* c56 = mcjc_new_obj_56(&MCJ_CLS_java_lang_Object);
    CHECK(c24->klass == &MCJ_CLS_java_lang_Object && c40->klass == &MCJ_CLS_java_lang_Object &&
          c56->klass == &MCJ_CLS_java_lang_Object);
    auto* empty_ba = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 0);
    auto* small_ba = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 8);
    CHECK(empty_ba->length == 0 && small_ba->length == 8);
    CHECK((reinterpret_cast<uintptr_t>(small_ba->elems.data()) & 15u) == 0u);

    // Concurrent monitor installation, gc_bits pinning, mark_needs_dtor, and GC on the same object.
    McjObj* shared = mcj_alloc<Obj32>();
    McjGcKeep _ks(shared);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int64_t> counter{0};
    std::vector<std::thread> mworkers;
    for (int t = 0; t < 4; ++t) {
        mworkers.emplace_back([&, t]() {
            mcj_gc_register_current_thread();
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 200; ++i) {
                mcj_monitorenter(shared);
                counter.fetch_add(1, std::memory_order_relaxed);
                if (i == 50) mcj_gc_mark_needs_dtor(shared);
                if (t == 0 && i == 100) mcj_gc_pin_object(shared);
                mcj_monitorexit(shared);
                if (t == 1 && (i & 63) == 0) mcj_gc_collect();
            }
            mcj_gc_unregister_current_thread();
        });
    }
    while (ready.load(std::memory_order_acquire) < 4) {}
    go.store(true, std::memory_order_release);
    for (auto& w : mworkers) w.join();
    CHECK(counter.load() == 800);
    CHECK(shared->monitor_load() != nullptr);
    CHECK((reinterpret_cast<uintptr_t>(shared->monitor_load()) & McjObj::kGcBitsMask) == 0u);
    CHECK((shared->gc_bits_load() & (MCJ_GC_MANAGED | MCJ_GC_PINNED)) ==
          (MCJ_GC_MANAGED | MCJ_GC_PINNED));
#endif
}

void test_phase_a_apksigner() {
    // OptionalInt / OptionalLong
    CHECK(!rt_OptionalInt_isPresent(rt_OptionalInt_empty()));
    CHECK(rt_OptionalInt_orElse(rt_OptionalInt_empty(), 42) == 42);
    CHECK(rt_OptionalInt_getAsInt(rt_OptionalInt_of(7)) == 7);
    CHECK(rt_OptionalLong_getAsLong(rt_OptionalLong_of(99LL)) == 99LL);
    CHECK(rt_OptionalLong_orElse(rt_OptionalLong_empty(), -1LL) == -1LL);

    // LongStream & IntStream.min
    CHECK(rt_LongStream_sum(rt_LongStream_range(1, 5)) == 10LL);
    CHECK(rt_LongStream_sum(rt_LongStream_rangeClosed(1, 5)) == 15LL);
    CHECK(rt_OptionalInt_getAsInt(rt_IntStream_min(rt_IntStream_range(3, 8))) == 3);
    CHECK(!rt_OptionalInt_isPresent(rt_IntStream_min(rt_IntStream_range(5, 5))));

    // MessageFormat & Instant & Logger & Type
    auto* mf_args = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 2);
    mf_args->elems[0] = mcj_str_from_utf8("v3");
    mf_args->elems[1] = rt_Integer_valueOf_I(2026);
    CHECK(static_cast<McjString*>(rt_MessageFormat_format(mcj_str_from_utf8("APK ''{0}'' ({1,number})"), mf_args))->to_utf8()
          == "APK 'v3' (2026)");
    CHECK(rt_Instant_getEpochSecond(rt_Instant_now()) > 1700000000LL);
    CHECK(rt_Instant_getEpochSecond(rt_Instant_ofEpochMilli(-1)) == -1LL);
    CHECK(rt_Instant_getNano(rt_Instant_ofEpochMilli(-1)) == 999000000);
    CHECK(rt_Logger_isLoggable(rt_Logger_getLogger(mcj_str_from_utf8("test")), mcj_log_level(3)) == 0);
    CHECK(static_cast<McjString*>(rt_Type_getTypeName(mcj_get_class_obj(&MCJ_CLS_java_lang_String)))->to_utf8()
          == "java.lang.String");

    // jar.Manifest & Attributes (case-insensitive Name + continuation line)
    const char* mf_txt = "Manifest-Version: 1.0\r\nCreated-By: mcj\r\n -test\r\n\r\nName: a.txt\r\nSHA-256-Digest: abc\r\n\r\n";
    auto* mf_bytes = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(std::strlen(mf_txt))));
    std::memcpy(mf_bytes->elems.data(), mf_txt, std::strlen(mf_txt));
    McjObj* bais = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais, mf_bytes);
    McjObj* mf = mcj_new_JarManifest();
    rt_JarManifest_init_IS(mf, bais);
    McjObj* ma = rt_JarManifest_getMainAttributes(mf);
    CHECK(mcj_obj_to_utf8(rt_JarAttributes_getValue_Name(ma, mcj_attr_name(0))) == "1.0");
    CHECK(mcj_obj_to_utf8(rt_JarAttributes_getValue_S(ma, mcj_str_from_utf8("created-by"))) == "mcj-test");
    McjObj* ea = rt_JarManifest_getAttributes(mf, mcj_str_from_utf8("a.txt"));
    CHECK(ea != nullptr && mcj_obj_to_utf8(rt_JarAttributes_getValue_S(ea, mcj_str_from_utf8("SHA-256-Digest"))) == "abc");

    // PushbackInputStream
    McjObj* bais2 = mcj_new_ByteArrayInputStream();
    rt_BAIS_init_B(bais2, mf_bytes);
    McjObj* pbis = mcj_new_PushbackInputStream();
    rt_PushbackIS_init(pbis, bais2);
    CHECK(rt_InputStream_read(pbis) == 'M');
    rt_PushbackIS_unread_I(pbis, 'Z');
    CHECK(rt_InputStream_read(pbis) == 'Z');
    CHECK(rt_InputStream_read(pbis) == 'a');

    // Phaser
    McjObj* ph = mcj_new_Phaser();
    rt_Phaser_init_I(ph, 1);
    CHECK(rt_Phaser_arriveAndAwaitAdvance(ph) == 1);
    CHECK(rt_Phaser_arriveAndDeregister(ph) == 1);
    CHECK(rt_Phaser_getPhase(ph) == -1);

    // RandomAccessFile & FileChannel
    std::string tmp_path = "/tmp/mcj_rt_raf_test_" + std::to_string(rt_Instant_getEpochSecond(rt_Instant_now())) + ".bin";
    McjObj* raf = mcj_new_RandomAccessFile();
    rt_RAF_init_SS(raf, mcj_str_from_utf8(tmp_path), mcj_str_from_utf8("rw"));
    auto* wbuf = static_cast<McjByteArray*>(mcj_new_prim_array(8, 5));
    std::memcpy(wbuf->elems.data(), "hello", 5);
    rt_RAF_write_BII(raf, wbuf, 0, 5);
    CHECK(rt_RAF_length(raf) == 5);
    McjObj* ch = rt_RAF_getChannel(raf);
    CHECK(rt_FileChannel_size(ch) == 5);
    rt_FileChannel_position_J(ch, 1);
    McjObj* bb = rt_ByteBuffer_allocate(3);
    CHECK(rt_FileChannel_read_BB(ch, bb) == 3);
    rt_Buffer_flip(bb);
    CHECK(rt_ByteBuffer_get(bb) == 'e' && rt_ByteBuffer_get(bb) == 'l' && rt_ByteBuffer_get(bb) == 'l');
    McjObj* ro = rt_ByteBuffer_asReadOnlyBuffer(bb);
    CHECK(rt_Buffer_isReadOnly(ro) == 1);
    rt_RAF_setLength(raf, 2);
    CHECK(rt_RAF_length(raf) == 2);
    rt_RAF_close(raf);
    std::remove(tmp_path.c_str());

    // Conscrypt stub throws UnsatisfiedLinkError
    bool caught_ule = false;
    try { rt_NativeCrypto_clinit(); } catch (McjObj* ex) {
        caught_ule = mcj_instanceof(ex, &MCJ_CLS_java_lang_UnsatisfiedLinkError) != 0;
    }
    CHECK(caught_ule);

#if (!defined(MCJ_HAS_OPENSSL) || MCJ_HAS_OPENSSL) && defined(__has_include) && !defined(MCJ_RT_NO_OPENSSL) && !defined(__ANDROID__)
#  if __has_include(<openssl/evp.h>)
    // SHA-256("abc") = ba7816bf... + clone()
    McjObj* md = rt_MessageDigest_getInstance(mcj_str_from_utf8("SHA-256"));
    CHECK(rt_MessageDigest_getDigestLength(md) == 32);
    auto* abc = static_cast<McjByteArray*>(mcj_new_prim_array(8, 2));
    abc->elems[0] = 'a'; abc->elems[1] = 'b';
    rt_MessageDigest_update_Ba(md, abc);
    McjObj* md2 = rt_MessageDigest_clone(md);
    rt_MessageDigest_update_B(md, 'c');
    rt_MessageDigest_update_B(md2, 'c');
    auto* d1 = static_cast<McjByteArray*>(rt_MessageDigest_digest(md));
    auto* d2 = static_cast<McjByteArray*>(rt_MessageDigest_digest(md2));
    CHECK(d1->elems.size() == 32 && static_cast<uint8_t>(d1->elems[0]) == 0xba && static_cast<uint8_t>(d1->elems[1]) == 0x78);
    CHECK(rt_MessageDigest_isEqual(d1, d2) == 1);

    // KeyStore + X509Certificate + Signature using ~/.android/debug.keystore if present
    const char* home = std::getenv("HOME");
    if (home) {
        std::string ks_path = std::string(home) + "/.android/debug.keystore";
        if (FILE* f = std::fopen(ks_path.c_str(), "rb")) {
            std::fclose(f);
            McjObj* ks = rt_KeyStore_getInstance_S(mcj_str_from_utf8("PKCS12"));
            McjObj* fis = mcj_new_FileInputStream();
            rt_FIS_init_S(fis, mcj_str_from_utf8(ks_path));
            auto* pw = static_cast<McjCharArray*>(mcj_new_prim_array(5, 7));
            const char* pws = "android";
            for (int i = 0; i < 7; ++i) pw->elems[static_cast<size_t>(i)] = static_cast<uint16_t>(pws[i]);
            rt_KeyStore_load(ks, fis, pw);
            rt_InputStream_close(fis);
            CHECK(rt_KeyStore_isKeyEntry(ks, mcj_str_from_utf8("androiddebugkey")) == 1);
            McjObj* priv = rt_KeyStore_getKey(ks, mcj_str_from_utf8("androiddebugkey"), pw);
            auto* chain = static_cast<McjObjArray*>(rt_KeyStore_getCertificateChain(ks, mcj_str_from_utf8("androiddebugkey")));
            CHECK(priv != nullptr && chain != nullptr && chain->elems.size() >= 1);
            McjObj* cert = chain->elems[0];
            int32_t cver = rt_X509Cert_getVersion(cert);
            CHECK(cver == 1 || cver == 3);
            McjObj* pub = rt_X509Cert_getPublicKey(cert);
            CHECK(mcj_instanceof(pub, &MCJ_CLS_java_security_interfaces_RSAKey) != 0);
            rt_X509Cert_verify_PK(cert, pub);
            McjObj* sig = rt_Signature_getInstance(mcj_str_from_utf8("SHA256withRSA"));
            rt_Signature_initSign(sig, priv);
            rt_Signature_update_Ba(sig, abc);
            McjObj* sbytes = rt_Signature_sign(sig);
            rt_Signature_initVerify_PK(sig, pub);
            rt_Signature_update_Ba(sig, abc);
            CHECK(rt_Signature_verify(sig, sbytes) == 1);
            // Round-trip DER through CertificateFactory + KeyFactory X509EncodedKeySpec
            McjObj* der = rt_X509Cert_getEncoded(cert);
            McjObj* cf = rt_CertFactory_getInstance(mcj_str_from_utf8("X.509"));
            McjObj* cbais = mcj_new_ByteArrayInputStream();
            rt_BAIS_init_B(cbais, der);
            McjObj* cert2 = rt_CertFactory_generateCertificate(cf, cbais);
            CHECK(cert->j_equals(cert2));
            McjObj* kf = rt_KeyFactory_getInstance(mcj_str_from_utf8("RSA"));
            McjObj* xspec = mcj_new_X509EncodedKeySpec();
            rt_EncodedKeySpec_init_B(xspec, rt_Key_getEncoded(pub));
            McjObj* pub2 = rt_KeyFactory_generatePublic(kf, xspec);
            CHECK(pub->j_equals(pub2));
        }
    }
#  endif
#endif
}

static McjObj* hook_test_toString(McjObj* /*o*/) { return mcj_str_from_utf8("HOOKED"); }
static int32_t hook_test_hashCode(McjObj* /*o*/) { return 0x1234; }
static int32_t hook_test_equals(McjObj* /*a*/, McjObj* b) { return b != nullptr ? 1 : 0; }
static int32_t hook_test_num_int(McjObj* /*o*/) { return 77; }
static int32_t hook_test_is_read(McjObj* /*o*/) { return 0x5A; }
static int32_t hook_test_remove_eldest(McjObj* m, McjObj* /*e*/) { return rt_Map_size(m) > 1 ? 1 : 0; }
static McjObj* hook_test_throwable_ts(McjObj* /*o*/) { return mcj_str_from_utf8("HOOK_EX"); }
static McjObj* hook_test_enum_ts(McjObj* /*o*/) { return mcj_str_from_utf8("HOOK_ENUM"); }

void test_llvm_cabi_and_hooks() {
    static_assert(sizeof(McjObjHooks) == 384);
    CHECK(mcjc_mcjobj_ptr_typeinfo() != nullptr);

    // 1. McjObj subclass via mcjc_new_subobj + hooks + non-recursing base calls + clone
    static const uint32_t kTailOff = static_cast<uint32_t>((sizeof(McjObj) + 7u) & ~size_t(7u));
    static const uint32_t kRefOffs[1] = { kTailOff + 8u };
    static McjObjHooks obj_hooks{};
    obj_hooks.base_kind = MCJ_BASE_OBJ;
    obj_hooks.ref_offset_count = 1;
    obj_hooks.ref_offsets = kRefOffs;
    obj_hooks.j_toString = hook_test_toString;
    obj_hooks.j_hashCode = hook_test_hashCode;
    obj_hooks.j_equals = hook_test_equals;
    static const McjClassInfo* const kCloneIf[] = { &MCJ_CLS_java_lang_Cloneable };
    static McjClassInfo ci_obj = {
        9901, "test/HookObj", "test.HookObj", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Object, kCloneIf, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
        kTailOff + 16u, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &obj_hooks
    };
    McjObj* o = mcjc_new_subobj(&ci_obj, MCJ_BASE_OBJ, kTailOff + 16u);
    CHECK(o->klass == &ci_obj);
    uint64_t val = 0;
    std::memcpy(&val, reinterpret_cast<uint8_t*>(o) + kTailOff, 8);
    CHECK(val == 0);
    val = 0xCAFEBABE12345678ULL;
    std::memcpy(reinterpret_cast<uint8_t*>(o) + kTailOff, &val, 8);
    McjObj* tag = mcj_str_from_utf8("kept");
    std::memcpy(reinterpret_cast<uint8_t*>(o) + kTailOff + 8u, &tag, sizeof(tag));

    CHECK(mcj_obj_to_utf8(mcjc_obj_virt_toString(o)) == "HOOKED");
    CHECK(mcjc_obj_virt_hashCode(o) == 0x1234);
    CHECK(mcjc_obj_virt_equals(o, tag) == 1);
    // Base calls MUST NOT recurse into hooks->j_toString / j_hashCode / j_equals
    CHECK(mcj_obj_to_utf8(mcjc_obj_base_toString(o)) == "test.HookObj@1234");
    CHECK(mcjc_obj_base_hashCode(o) != 0);
    CHECK(mcjc_obj_base_equals(o, o) == 1 && mcjc_obj_base_equals(o, tag) == 0);

    // Clone copies trailing user payload
    McjObj* c = mcjc_obj_base_clone(o);
    CHECK(c != o && c->klass == &ci_obj);
    uint64_t cval = 0;
    std::memcpy(&cval, reinterpret_cast<uint8_t*>(c) + kTailOff, 8);
    CHECK(cval == 0xCAFEBABE12345678ULL);
    McjObj* ctag = nullptr;
    std::memcpy(&ctag, reinterpret_cast<uint8_t*>(c) + kTailOff + 8u, sizeof(ctag));
    CHECK(ctag == tag);

    // 2. McjNumber hook
    static McjObjHooks num_hooks{};
    num_hooks.base_kind = MCJ_BASE_NUMBER;
    num_hooks.num_int_value = hook_test_num_int;
    static McjClassInfo ci_num = {
        9902, "test/HookNum", "test.HookNum", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Number, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjNumber), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &num_hooks
    };
    McjObj* num = mcjc_new_subobj(&ci_num, MCJ_BASE_NUMBER, sizeof(McjNumber));
    CHECK(mcjc_unbox_int(num) == 77);

    // 3. McjInputStream hook
    static McjObjHooks is_hooks{};
    is_hooks.base_kind = MCJ_BASE_INPUT_STREAM;
    is_hooks.is_read = hook_test_is_read;
    static McjClassInfo ci_is = {
        9903, "test/HookIS", "test.HookIS", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_io_InputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjInputStream), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &is_hooks
    };
    McjObj* is = mcjc_new_subobj(&ci_is, MCJ_BASE_INPUT_STREAM, sizeof(McjInputStream));
    CHECK(rt_InputStream_read(is) == 0x5A);

    // 4. McjThrowable / McjEnumBase / McjMapBase hooks + clone
    static McjObjHooks ex_hooks{};
    ex_hooks.base_kind = MCJ_BASE_THROWABLE;
    ex_hooks.j_toString = hook_test_throwable_ts;
    static McjClassInfo ci_ex = {
        9904, "test/HookEx", "test.HookEx", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Exception, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjThrowable), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &ex_hooks
    };
    CHECK(mcj_obj_to_utf8(mcjc_obj_virt_toString(mcjc_new_subobj(&ci_ex, MCJ_BASE_THROWABLE, sizeof(McjThrowable)))) == "HOOK_EX");

    static McjObjHooks en_hooks{};
    en_hooks.base_kind = MCJ_BASE_ENUM;
    en_hooks.j_toString = hook_test_enum_ts;
    static McjClassInfo ci_en = {
        9905, "test/HookEnum", "test.HookEnum", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjEnumBase), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &en_hooks
    };
    CHECK(mcj_obj_to_utf8(mcjc_obj_virt_toString(mcjc_new_subobj(&ci_en, MCJ_BASE_ENUM, sizeof(McjEnumBase)))) == "HOOK_ENUM");

    static McjObjHooks map_hooks{};
    map_hooks.base_kind = MCJ_BASE_MAP;
    map_hooks.j_removeEldestEntry = hook_test_remove_eldest;
    static McjClassInfo ci_map = {
        9906, "test/HookMap", "test.HookMap", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_util_LinkedHashMap, kCloneIf, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjMapBase) + 8u, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &map_hooks
    };
    McjObj* mp = mcjc_new_subobj(&ci_map, MCJ_BASE_MAP, sizeof(McjMapBase) + 8u);
    rt_Map_put(mp, mcj_str_from_utf8("k1"), mcj_str_from_utf8("v1"));
    CHECK(static_cast<McjMapBase*>(mp)->j_removeEldestEntry(nullptr) == false);
    rt_Map_put(mp, mcj_str_from_utf8("k"), mcj_str_from_utf8("v"));
    CHECK(rt_Map_size(mp) == 1 && mcj_obj_to_utf8(rt_Map_get(mp, mcj_str_from_utf8("k"))) == "v");
    McjObj* mpc = mcjc_clone_subobj(mp);
    CHECK(mpc != mp && mcj_obj_to_utf8(rt_Map_get(mpc, mcj_str_from_utf8("k"))) == "v");

    // 5. Frame push/pop, class cast throw, string/array/math shims
    alignas(McjStackFrame) uint8_t fbuf[sizeof(McjStackFrame)];
    static const McjMethodMeta meta = { "test.Foo", "bar", "Foo.java", nullptr, 0 };
    int32_t pc = 0;
    mcjc_frame_push(reinterpret_cast<McjStackFrame*>(fbuf), &meta, &pc);
    mcjc_frame_pop(reinterpret_cast<McjStackFrame*>(fbuf));
    bool caught_cce = false;
    try { mcjc_throw_class_cast("bad cast"); } catch (McjObj* ex) {
        caught_cce = mcjc_instanceof(ex, &MCJ_CLS_java_lang_ClassCastException) != 0;
    }
    CHECK(caught_cce);
    McjObj* iarr = mcjc_new_prim_array(10, 2);
    mcjc_iastore(iarr, 0, 11);
    mcjc_iastore(iarr, 1, 22);
    CHECK(mcjc_array_length(iarr) == 2 && mcjc_iaload(iarr, 1) == 22);
    McjObj* parts[2] = { mcjc_str_literal("hi-", 3), mcjc_val_str_i(42) };
    CHECK(mcj_obj_to_utf8(mcjc_str_concat(parts, 2)) == "hi-42");
    CHECK(mcjc_Objects_equals(mcjc_box_int(5), mcjc_box_int(5)) == 1);
    CHECK(mcjc_frem(7.5f, 2.0f) == 1.5f && mcjc_drem(7.5, 2.0) == 1.5);
}

static void test_phase_b_d8() {
    auto S = [](const char* s) -> McjObj* { return mcj_str_from_utf8(s); };
    auto U = [](McjObj* o) -> std::string { return o ? static_cast<McjString*>(o)->to_utf8() : std::string("<null>"); };

    // RetentionPolicy & RoundingMode.values()
    auto* rp_vals = static_cast<McjObjArray*>(rt_RetentionPolicy_values());
    CHECK(rp_vals && rp_vals->length == 3);
    CHECK(rt_RetentionPolicy_valueOf(S("RUNTIME")) == mcj_retention_policy(2));
    auto* rm_vals = static_cast<McjObjArray*>(rt_RoundingMode_values());
    CHECK(rm_vals && rm_vals->length == 8);

    // Appendable
    McjObj* sb = mcj_new_StringBuilder();
    rt_SB_init(sb);
    rt_Appendable_append_CS(sb, S("ab"));
    rt_Appendable_append_C(sb, 'c');
    CHECK(U(rt_SB_toString(sb)) == "abc");

    // sun.misc.Unsafe array & field access
    McjObj* unsafe_cls = mcj_get_class_obj(&MCJ_CLS_sun_misc_Unsafe);
    McjObj* f_the = rt_Class_getDeclaredField(unsafe_cls, S("theUnsafe"));
    McjObj* u = rt_Field_get(f_the, nullptr);
    CHECK(u != nullptr && mcj_instanceof(u, &MCJ_CLS_sun_misc_Unsafe));
    McjObj* barr = mcj_new_prim_array(8, 16);
    int32_t base = rt_Unsafe_arrayBaseOffset(u, mcj_get_class_obj(&MCJ_CLS_ARR_B));
    CHECK(rt_Unsafe_arrayIndexScale(u, mcj_get_class_obj(&MCJ_CLS_ARR_B)) == 1);
    rt_Unsafe_putByte(u, barr, base + 0, 0x12);
    rt_Unsafe_putInt(u, barr, base + 4, 0x12345678);
    rt_Unsafe_putLong(u, barr, base + 8, 0x0102030405060708LL);
    CHECK(rt_Unsafe_getByte(u, barr, base + 0) == 0x12);
    CHECK(rt_Unsafe_getInt(u, barr, base + 4) == 0x12345678);
    CHECK(rt_Unsafe_getLong(u, barr, base + 8) == 0x0102030405060708LL);

    // ZipFile (STORED + DEFLATED) via ZipOutputStream
    std::string zpath = "/tmp/mcj_rt_test_pb_" + std::to_string(static_cast<long>(getpid())) + ".zip";
    {
        McjObj* fos = mcj_new_FileOutputStream();
        rt_FOS_init_S(fos, S(zpath.c_str()));
        McjObj* zos = mcj_new_ZipOutputStream();
        rt_ZipOS_init(zos, fos);
        McjObj* e1 = mcj_new_ZipEntry();
        rt_ZipEntry_init_S(e1, S("a.txt"));
        rt_ZipEntry_setTime(e1, 1700000000000LL);
        CHECK(rt_ZipEntry_getTime(e1) == 1700000000000LL);
        rt_ZipOS_putNextEntry(zos, e1);
        std::string payload1 = "hello phase b zip deflated payload! hello phase b zip!";
        auto* b1 = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(payload1.size())));
        std::memcpy(b1->elems.data(), payload1.data(), payload1.size());
        rt_OutputStream_write_B(zos, b1);
        rt_ZipOS_closeEntry(zos);
        McjObj* e2 = mcj_new_ZipEntry();
        rt_ZipEntry_init_S(e2, S("dir/b.txt"));
        rt_ZipEntry_setMethod(e2, 0);
        rt_ZipEntry_setSize(e2, 5);
        rt_ZipEntry_setCrc(e2, 0x3610a686LL); // "hello" CRC-32
        rt_ZipOS_putNextEntry(zos, e2);
        auto* b2 = static_cast<McjByteArray*>(mcj_new_prim_array(8, 5));
        std::memcpy(b2->elems.data(), "hello", 5);
        rt_OutputStream_write_B(zos, b2);
        rt_ZipOS_closeEntry(zos);
        rt_OutputStream_close(zos);
    }
    {
        McjObj* zf = mcj_new_ZipFile();
        rt_ZipFile_init_S(zf, S(zpath.c_str()));
        CHECK(rt_ZipFile_size(zf) == 2);
        CHECK(U(rt_ZipFile_getName(zf)) == zpath);
        McjObj* en = rt_ZipFile_entries(zf);
        int cnt = 0;
        while (rt_Enumeration_hasMoreElements(en)) { (void)rt_Enumeration_nextElement(en); ++cnt; }
        CHECK(cnt == 2);
        McjObj* ze1 = rt_ZipFile_getEntry(zf, S("a.txt"));
        CHECK(ze1 != nullptr);
        McjObj* is1 = rt_ZipFile_getInputStream(zf, ze1);
        auto* rb1 = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is1));
        CHECK(std::string(reinterpret_cast<const char*>(rb1->elems.data()), rb1->elems.size()) ==
              "hello phase b zip deflated payload! hello phase b zip!");
        McjObj* ze2 = rt_ZipFile_getEntry(zf, S("dir/b.txt"));
        CHECK(ze2 != nullptr);
        McjObj* is2 = rt_ZipFile_getInputStream(zf, ze2);
        auto* rb2 = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(is2));
        CHECK(std::string(reinterpret_cast<const char*>(rb2->elems.data()), rb2->elems.size()) == "hello");
        CHECK(rt_ZipFile_getEntry(zf, S("missing")) == nullptr);
        rt_ZipFile_close(zf);
    }
    std::remove(zpath.c_str());

    // URI, Path.relativize/startsWith/toUri, Files.newBufferedWriter/Reader/list/walk, FileChannel.open/map
    std::string dpath = "/tmp/mcj_rt_dir_pb_" + std::to_string(static_cast<long>(getpid()));
    std::string fpath = dpath + "/sub.txt";
    {
        auto* empty_str_arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, 0);
        McjObj* dp = rt_Paths_get(S(dpath.c_str()), empty_str_arr);
        McjObj* fp = rt_Paths_get(S(fpath.c_str()), empty_str_arr);
        rt_Files_createDirectories(dp, mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 0));
        auto* opts = mcj_new_obj_array(&MCJ_CLS_java_nio_file_OpenOption, 2);
        opts->elems[0] = mcj_standard_open_option(4); // CREATE
        opts->elems[1] = mcj_standard_open_option(3); // TRUNCATE_EXISTING
        McjObj* bw = rt_Files_newBufferedWriter(fp, mcj_charset_utf8(), opts);
        rt_Writer_write_S(bw, S("line1\nline2\n"));
        rt_Writer_close(bw);
        McjObj* br = rt_Files_newBufferedReader_1(fp);
        CHECK(U(rt_BR_readLine(br)) == "line1");
        CHECK(U(rt_BR_readLine(br)) == "line2");
        rt_Reader_close(br);

        CHECK(rt_Path_startsWith_S(fp, S(dpath.c_str())) == 1);
        CHECK(U(rt_Object_toString(rt_Path_relativize(dp, fp))) == "sub.txt");
        McjObj* uri = rt_Path_toUri(fp);
        CHECK(U(rt_URI_getScheme(uri)) == "file");
        McjObj* u2 = rt_URI_create(S("file:///tmp/x"));
        CHECK(U(rt_URI_getPath(u2)) == "/tmp/x");

        auto* ropts = mcj_new_obj_array(&MCJ_CLS_java_nio_file_OpenOption, 1);
        ropts->elems[0] = mcj_standard_open_option(0); // READ
        McjObj* fc = rt_FileChannel_open(fp, ropts);
        CHECK(rt_FileChannel_size(fc) == 12);
        McjObj* mbb = rt_FileChannel_map(fc, mcj_map_mode(0), 0, 5);
        CHECK(rt_ByteBuffer_get(mbb) == 'l');
        rt_FileChannel_close(fc);

        McjObj* ls = rt_Files_list(dp);
        CHECK(rt_Stream_count(ls) == 1);
        McjObj* ws = rt_Files_walk(dp, mcj_new_obj_array(&MCJ_CLS_java_nio_file_FileVisitOption, 0));
        CHECK(rt_Stream_count(ws) == 2); // dir + file
    }
    std::remove(fpath.c_str());
    rmdir(dpath.c_str());

    // XMLInputFactory / XMLStreamReader
    {
        McjObj* fac = rt_XMLInputFactory_newInstance();
        McjObj* sr = mcj_new_StringReader();
        rt_StringReader_init(sr, S("<root xmlns:a=\"urn:a\" a:k=\"v1\" plain=\"v2\"><child/></root>"));
        McjObj* xr = rt_XMLInputFactory_createXMLStreamReader_R(fac, sr);
        CHECK(rt_XMLSR_next(xr) == 1 && rt_XMLSR_isStartElement(xr) == 1);
        CHECK(U(rt_XMLSR_getLocalName(xr)) == "root");
        CHECK(rt_XMLSR_getAttributeCount(xr) == 2);
        CHECK(U(rt_XMLSR_getAttributeLocalName(xr, 0)) == "k");
        CHECK(U(rt_XMLSR_getAttributeNamespace(xr, 0)) == "urn:a");
        CHECK(U(rt_XMLSR_getAttributeValue_I(xr, 0)) == "v1");
        CHECK(U(rt_XMLSR_getAttributeLocalName(xr, 1)) == "plain");
        CHECK(U(rt_XMLSR_getAttributeValue_I(xr, 1)) == "v2");
        CHECK(rt_XMLSR_next(xr) == 1 && U(rt_XMLSR_getLocalName(xr)) == "child");
        CHECK(rt_XMLSR_next(xr) == 2 && U(rt_XMLSR_getLocalName(xr)) == "child");
        CHECK(rt_XMLSR_next(xr) == 2 && U(rt_XMLSR_getLocalName(xr)) == "root");
        CHECK(rt_XMLSR_next(xr) == 8);
    }

    // Functional combinators, Comparator, Stream, Collectors, Spliterators, StreamSupport
    struct AddIntFn : McjObj {
        int32_t d;
        explicit AddIntFn(int32_t delta) : McjObj(&MCJ_CLS_java_util_function_Function), d(delta) {}
        McjObj* j_apply(McjObj* x) override { return rt_Integer_valueOf_I(rt_Number_intValue(x) + d); }
    };
    struct GtPred : McjObj {
        int32_t th;
        explicit GtPred(int32_t t) : McjObj(&MCJ_CLS_java_util_function_Predicate), th(t) {}
        bool j_test(McjObj* x) override { return rt_Number_intValue(x) > th; }
    };
    struct ModFn : McjObj {
        ModFn() : McjObj(&MCJ_CLS_java_util_function_Function) {}
        McjObj* j_apply(McjObj* x) override { return rt_Integer_valueOf_I(rt_Number_intValue(x) % 2); }
    };
    struct StrLenFn : McjObj {
        StrLenFn() : McjObj(&MCJ_CLS_java_util_function_Function) {}
        McjObj* j_apply(McjObj* x) override { return rt_Integer_valueOf_I(rt_String_length(x)); }
    };
    struct StrArrGen : McjObj {
        StrArrGen() : McjObj(&MCJ_CLS_java_util_function_Function) {}
        McjObj* j_apply(McjObj* n) override { return mcj_new_obj_array(&MCJ_CLS_java_lang_String, rt_Number_intValue(n)); }
    };
    struct SumBiOp : McjObj {
        SumBiOp() : McjObj(&MCJ_CLS_java_util_function_BinaryOperator) {}
        McjObj* j_biApply(McjObj* a, McjObj* b) override {
            return rt_Integer_valueOf_I(rt_Number_intValue(a) + rt_Number_intValue(b));
        }
    };
    struct FlagRun : McjObj {
        int* flag;
        explicit FlagRun(int* f) : McjObj(&MCJ_CLS_java_lang_Runnable), flag(f) {}
        void j_run() override { ++(*flag); }
    };

    McjObj* id = rt_Function_identity();
    CHECK(rt_Number_intValue(rt_Function_apply(id, rt_Integer_valueOf_I(7))) == 7);
    auto* f1 = mcj_alloc<AddIntFn>(3);
    auto* f2 = mcj_alloc<AddIntFn>(4);
    CHECK(rt_Number_intValue(rt_Function_apply(rt_Function_andThen(f1, f2), rt_Integer_valueOf_I(10))) == 17);
    auto* p1 = mcj_alloc<GtPred>(5);
    auto* p2 = mcj_alloc<GtPred>(10);
    CHECK(rt_Predicate_test(rt_Predicate_and(p1, rt_Predicate_not(p2)), rt_Integer_valueOf_I(7)) == 1);
    CHECK(rt_Predicate_test(rt_Predicate_or(p1, p2), rt_Integer_valueOf_I(3)) == 0);

    auto* sarr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, 3);
    sarr->elems[0] = S("bb"); sarr->elems[1] = S("a"); sarr->elems[2] = S("aa");
    auto* len_fn = mcj_alloc<StrLenFn>();
    McjObj* cmp = rt_Comparator_thenComparing_Fn(rt_Comparator_comparingInt(len_fn), id);
    McjObj* st = rt_Stream_sorted_Cmp(rt_Stream_of_arr(sarr), cmp);
    int closed = 0;
    rt_Stream_onClose(st, mcj_alloc<FlagRun>(&closed));
    auto* sorted_arr = static_cast<McjObjArray*>(rt_Stream_toArray_Fn(st, mcj_alloc<StrArrGen>()));
    CHECK(sorted_arr->length == 3 && U(sorted_arr->elems[0]) == "a" && U(sorted_arr->elems[1]) == "aa" && U(sorted_arr->elems[2]) == "bb");
    rt_Stream_close(st);
    CHECK(closed == 1);

    McjObj* ls = rt_LongStream_boxed(rt_LongStream_range(1, 5));
    CHECK(rt_Number_intValue(rt_Stream_reduce_2(ls, rt_Integer_valueOf_I(0), mcj_alloc<SumBiOp>())) == 10);
    McjObj* ls2 = rt_LongStream_boxed(rt_LongStream_range(1, 6));
    McjObj* grp = rt_Stream_collect(ls2, rt_Collectors_groupingBy_2(mcj_alloc<ModFn>(), rt_Collectors_counting()));
    CHECK(rt_Number_longValue(rt_Map_get(grp, rt_Integer_valueOf_I(1))) == 3);
    CHECK(rt_Number_longValue(rt_Map_get(grp, rt_Integer_valueOf_I(0))) == 2);

    McjObj* spl = rt_Spliterators_spliterator_ArrI(sarr, 0x10);
    CHECK(rt_Spliterator_hasCharacteristics(spl, 0x10) == 1);
    CHECK(rt_Stream_count(rt_StreamSupport_stream(spl, 0)) == 3);

    // TreeMap floorEntry/descendingMap/navigableKeySet, CHM KeySetView, ForkJoinPool
    McjObj* tm = mcj_new_TreeMap();
    rt_Map_init(tm);
    rt_Map_put(tm, rt_Integer_valueOf_I(10), S("ten"));
    rt_Map_put(tm, rt_Integer_valueOf_I(20), S("twenty"));
    CHECK(U(rt_MapEntry_getValue(rt_Map_floorEntry(tm, rt_Integer_valueOf_I(15)))) == "ten");
    CHECK(rt_Number_intValue(rt_Map_firstKey(rt_Map_descendingMap(tm))) == 20);
    CHECK(rt_Collection_size(rt_Map_navigableKeySet(tm)) == 2);

    McjObj* ksv = rt_CHM_newKeySet();
    rt_Collection_add(ksv, S("x"));
    CHECK(rt_Collection_contains(ksv, S("x")) == 1 && mcj_instanceof(ksv, &MCJ_CLS_java_util_Set));
    McjObj* fjp = rt_FJP_commonPool();
    CHECK(rt_FJP_getParallelism(fjp) >= 1);
    McjObj* wsp = rt_Executors_newWorkStealingPool_I(2);
    CHECK(mcj_instanceof(wsp, &MCJ_CLS_java_util_concurrent_ForkJoinPool));
    CHECK(rt_FJP_getParallelism(wsp) == 2);
    rt_ExecutorService_shutdown(wsp);

    // LongStream.mapToObj
    McjObj* lmo = rt_LongStream_mapToObj(rt_LongStream_range(1, 4), id);
    CHECK(rt_Stream_count(lmo) == 3);

    // Enum.compareTo must stay final and never recurse into hooks->j_compareTo
    static int enum_hook_calls = 0;
    static McjObjHooks bad_enum_hooks = []() {
        McjObjHooks h{};
        h.j_compareTo = [](McjObj*, McjObj*) -> int32_t { ++enum_hook_calls; return 999; };
        return h;
    }();
    static const McjClassInfo enum_ci = {
        MCJ_CID_USER_BASE + 9901, "TestFinalEnum", "TestFinalEnum", MCJ_ACC_PUBLIC | MCJ_ACC_FINAL | MCJ_ACC_ENUM,
        &MCJ_CLS_java_lang_Enum, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjEnumBase),
        nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &bad_enum_hooks
    };
    auto* ea = mcj_alloc<McjEnumBase>(&enum_ci); ea->enum_ordinal = 1; ea->enum_name = mcj_str_from_utf8("A");
    auto* eb = mcj_alloc<McjEnumBase>(&enum_ci); eb->enum_ordinal = 3; eb->enum_name = mcj_str_from_utf8("B");
    CHECK(rt_Enum_compareTo(ea, eb) == -2 && enum_hook_calls == 0);

    // Collections.empty* type checks & OpenJDK no-op clear()/remove() vs List/Set/Map.of() UOE
    McjObj* el = rt_Collections_emptyList();
    McjObj* es = rt_Collections_emptySet();
    McjObj* em = rt_Collections_emptyMap();
    CHECK(!mcj_instanceof(el, &MCJ_CLS_java_util_ArrayList) && mcj_instanceof(el, &MCJ_CLS_java_util_List));
    CHECK(!mcj_instanceof(es, &MCJ_CLS_java_util_HashSet) && mcj_instanceof(es, &MCJ_CLS_java_util_Set));
    CHECK(!mcj_instanceof(em, &MCJ_CLS_java_util_HashMap) && mcj_instanceof(em, &MCJ_CLS_java_util_Map));
    rt_Collection_clear(el); rt_Collection_clear(es); rt_Map_clear(em);
    CHECK(rt_Collection_remove_Obj(el, S("x")) == 0 && rt_Collection_remove_Obj(es, S("x")) == 0);
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Collection_clear(rt_List_of_0()));
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Collection_clear(rt_Set_of_0()));
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Map_clear(rt_Map_of_0()));

    // O(1) live unmodifiableList & unmodifiableSet views + entrySet.containsAll + TreeSet(SortedSet)
    McjObj* backing_l = mcj_new_ArrayList(); rt_List_init(backing_l);
    rt_Collection_add(backing_l, S("a"));
    McjObj* ul = rt_Collections_unmodifiableList(backing_l);
    CHECK(!mcj_instanceof(ul, &MCJ_CLS_java_util_ArrayList) && rt_Collection_size(ul) == 1);
    rt_Collection_add(backing_l, S("b"));
    CHECK(rt_Collection_size(ul) == 2 && mcj_obj_to_utf8(ul) == "[a, b]");
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Collection_add(ul, S("c")));

    McjObj* backing_s = mcj_new_HashSet(); rt_Set_init(backing_s);
    McjObj* us = rt_Collections_unmodifiableSet(backing_s);
    rt_Collection_add(backing_s, S("k1"));
    CHECK(rt_Collection_size(us) == 1 && rt_Collection_contains(us, S("k1")) == 1);
    CHECK_THROWS(MCJ_CID_UNSUPPORTED_OPERATION_EXCEPTION, rt_Collection_add(us, S("k2")));

    McjObj* m1 = mcj_new_HashMap(); rt_Map_init(m1); rt_Map_put(m1, S("k"), S("v"));
    McjObj* m2 = mcj_new_HashMap(); rt_Map_init(m2); rt_Map_put(m2, S("k"), S("v"));
    CHECK(rt_Collection_containsAll(rt_Map_entrySet(m1), rt_Map_entrySet(m2)) == 1);

    McjObj* ts1 = mcj_new_TreeSet(); rt_TreeSet_init_Cmp(ts1, rt_Comparator_reverseOrder());
    rt_Collection_add(ts1, S("a")); rt_Collection_add(ts1, S("c")); rt_Collection_add(ts1, S("b"));
    McjObj* ts2 = mcj_new_TreeSet(); rt_TreeSet_init_SortedSet(ts2, ts1);
    CHECK_EQ_STR(rt_SortedSet_first(ts2), "c");
    CHECK(rt_Collection_size(ts2) == 3);

    // FilterInputStream super-dispatch does not recurse into user hooks
    static int fis_hook_calls = 0;
    static McjObjHooks bad_fis_hooks = []() {
        McjObjHooks h{};
        h.is_read = [](McjObj*) -> int32_t { ++fis_hook_calls; return -99; };
        return h;
    }();
    static const McjClassInfo fis_ci = {
        MCJ_CID_USER_BASE + 9902, "TestFilterIS", "TestFilterIS", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_io_FilterInputStream, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(McjFilterInputStream),
        nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, &bad_fis_hooks
    };
    auto* raw_b = static_cast<McjByteArray*>(mcj_new_prim_array(8, 2));
    raw_b->elems[0] = 0x41; raw_b->elems[1] = 0x42;
    McjObj* bais = mcj_new_ByteArrayInputStream(); rt_BAIS_init_B(bais, raw_b);
    auto* ufis = mcj_alloc<McjFilterInputStream>(&fis_ci);
    rt_FilterIS_init(ufis, bais);
    CHECK(rt_FilterIS_read(ufis) == 0x41 && fis_hook_calls == 0);

    // Phase B2: TreeMap O(log N) std::map index + navigable & range ops
    McjObj* tm2 = mcj_new_TreeMap(); rt_Map_init(tm2);
    for (int i = 0; i < 200; i += 2) {
        rt_Map_put(tm2, mcj_box_int(i), mcj_box_int(i * 10));
    }
    CHECK(rt_Map_size(tm2) == 100);
    CHECK(mcj_unbox_int(rt_Map_put(tm2, mcj_box_int(50), mcj_box_int(999))) == 500);
    CHECK(rt_Map_size(tm2) == 100 && mcj_unbox_int(rt_Map_get(tm2, mcj_box_int(50))) == 999);
    CHECK(mcj_unbox_int(rt_Map_floorKey(tm2, mcj_box_int(51))) == 50);
    CHECK(mcj_unbox_int(rt_Map_lowerKey(tm2, mcj_box_int(50))) == 48);
    CHECK(mcj_unbox_int(rt_Map_ceilingKey(tm2, mcj_box_int(49))) == 50);
    CHECK(mcj_unbox_int(rt_Map_higherKey(tm2, mcj_box_int(50))) == 52);
    CHECK(rt_Map_lowerKey(tm2, mcj_box_int(0)) == nullptr);
    CHECK(rt_Map_higherKey(tm2, mcj_box_int(198)) == nullptr);
    McjObj* fe = rt_Map_floorEntry(tm2, mcj_box_int(51));
    CHECK(fe != nullptr && mcj_unbox_int(rt_MapEntry_getKey(fe)) == 50 && mcj_unbox_int(rt_MapEntry_getValue(fe)) == 999);
    CHECK(rt_Map_floorEntry(tm2, mcj_box_int(-1)) == nullptr);
    CHECK(rt_Map_size(rt_Map_subMap(tm2, mcj_box_int(10), mcj_box_int(20))) == 5);
    CHECK(rt_Map_size(rt_Map_headMap(tm2, mcj_box_int(10))) == 5);
    CHECK(rt_Map_size(rt_Map_tailMap(tm2, mcj_box_int(190))) == 5);
    CHECK(mcj_unbox_int(rt_Map_remove(tm2, mcj_box_int(50))) == 999 && rt_Map_size(tm2) == 99);
    CHECK(rt_Map_containsKey(tm2, mcj_box_int(50)) == 0);
    CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_Map_floorEntry(tm2, nullptr));
    rt_Map_clear(tm2);
    CHECK(rt_Map_size(tm2) == 0 && rt_Map_floorKey(tm2, mcj_box_int(0)) == nullptr);

    // Custom comparator TreeMap
    McjObj* tmr = mcj_new_TreeMap(); rt_TreeMap_init_Cmp(tmr, rt_Comparator_reverseOrder());
    rt_Map_put(tmr, S("a"), S("1")); rt_Map_put(tmr, S("c"), S("3")); rt_Map_put(tmr, S("b"), S("2"));
    CHECK_EQ_STR(rt_Map_firstKey(tmr), "c");
    CHECK_EQ_STR(rt_Map_lastKey(tmr), "a");
    CHECK_EQ_STR(rt_Map_floorKey(tmr, S("b")), "b");
    CHECK_EQ_STR(rt_Map_higherKey(tmr, S("b")), "a");

    // AbstractSet / AbstractMap equals & hashCode + Map.entrySet().hashCode()
    McjObj* hm = mcj_new_HashMap(); rt_Map_init(hm);
    rt_Map_put(hm, S("k1"), S("v1")); rt_Map_put(hm, S("k2"), S("v2"));
    int32_t expected_eh = (S("k1")->j_hashCode() ^ S("v1")->j_hashCode()) +
                          (S("k2")->j_hashCode() ^ S("v2")->j_hashCode());
    CHECK(rt_Map_entrySet(hm)->j_hashCode() == expected_eh);

    struct TestAbsSet : McjObj {
        McjObj* backing = nullptr;
        TestAbsSet(const McjClassInfo* ci, McjObj* b) : McjObj(ci), backing(b) {}
        void mcj_trace(McjGcVisitor& v) override { v.visit(backing); }
    };
    static McjObjHooks abs_set_hooks = []() {
        McjObjHooks h{};
        h.j_iterator = [](McjObj* s) -> McjObj* { return static_cast<TestAbsSet*>(s)->backing->j_iterator(); };
        return h;
    }();
    static const McjMethodInfo abs_set_methods[] = {
        {"size", "()I", MCJ_ACC_PUBLIC,
         [](McjObj* s, const McjSlot*, int32_t) -> McjSlot { McjSlot r{}; r.i = rt_Collection_size(static_cast<TestAbsSet*>(s)->backing); return r; }},
        {"contains", "(Ljava/lang/Object;)Z", MCJ_ACC_PUBLIC,
         [](McjObj* s, const McjSlot* a, int32_t) -> McjSlot { McjSlot r{}; r.i = rt_Collection_contains(static_cast<TestAbsSet*>(s)->backing, a[0].r); return r; }},
    };
    static const McjClassInfo abs_set_ci = {
        MCJ_CID_USER_BASE + 9903, "TestAbsSet", "TestAbsSet", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_util_AbstractSet, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(TestAbsSet),
        nullptr, nullptr, nullptr, 0, abs_set_methods, 2, nullptr, &abs_set_hooks
    };
    McjObj* hs = mcj_new_HashSet(); rt_Set_init(hs);
    rt_Collection_add(hs, S("alpha")); rt_Collection_add(hs, S("beta"));
    auto* as1 = mcj_alloc<TestAbsSet>(&abs_set_ci, hs);
    auto* as2 = mcj_alloc<TestAbsSet>(&abs_set_ci, hs);
    CHECK(as1->j_hashCode() == hs->j_hashCode());
    CHECK(as1->j_equals(as2) && as1->j_equals(hs) && hs->j_equals(as1));
    CHECK(rt_AbstractSet_hashCode(mcj_collections_empty_set()) == 0);

    // AbstractMap (entrySet-only) size/containsKey/get + equals/hashCode
    struct TestAbsMap : McjObj {
        McjObj* backing = nullptr;
        TestAbsMap(const McjClassInfo* ci, McjObj* b) : McjObj(ci), backing(b) {}
        void mcj_trace(McjGcVisitor& v) override { v.visit(backing); }
    };
    static const McjMethodInfo abs_map_methods[] = {
        {"entrySet", "()Ljava/util/Set;", MCJ_ACC_PUBLIC,
         [](McjObj* m, const McjSlot*, int32_t) -> McjSlot { McjSlot r{}; r.r = rt_Map_entrySet(static_cast<TestAbsMap*>(m)->backing); return r; }},
    };
    static const McjClassInfo abs_map_ci = {
        MCJ_CID_USER_BASE + 9904, "TestAbsMap", "TestAbsMap", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_util_AbstractMap, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(TestAbsMap),
        nullptr, nullptr, nullptr, 0, abs_map_methods, 1, nullptr, nullptr
    };
    auto* am = mcj_alloc<TestAbsMap>(&abs_map_ci, hm);
    CHECK(rt_Map_size(am) == 2 && rt_Map_containsKey(am, S("k1")) == 1 && rt_Map_containsKey(am, S("nope")) == 0);
    CHECK_EQ_STR(rt_Map_get(am, S("k2")), "v2");
    CHECK(am->j_hashCode() == expected_eh && am->j_equals(hm));

    // User Map.Entry equals & McjMapEntrySetObj.contains
    struct TestEntry : McjObj {
        McjObj* k = nullptr;
        McjObj* v = nullptr;
        TestEntry(const McjClassInfo* ci, McjObj* k_, McjObj* v_) : McjObj(ci), k(k_), v(v_) {}
        void mcj_trace(McjGcVisitor& vis) override { vis.visit(k); vis.visit(v); }
    };
    static const McjClassInfo* entry_ifaces[] = { &MCJ_CLS_java_util_Map_Entry };
    static const McjMethodInfo entry_methods[] = {
        {"getKey", "()Ljava/lang/Object;", MCJ_ACC_PUBLIC,
         [](McjObj* e, const McjSlot*, int32_t) -> McjSlot { McjSlot r{}; r.r = static_cast<TestEntry*>(e)->k; return r; }},
        {"getValue", "()Ljava/lang/Object;", MCJ_ACC_PUBLIC,
         [](McjObj* e, const McjSlot*, int32_t) -> McjSlot { McjSlot r{}; r.r = static_cast<TestEntry*>(e)->v; return r; }},
    };
    static const McjClassInfo entry_ci = {
        MCJ_CID_USER_BASE + 9905, "TestEntry", "TestEntry", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Object, entry_ifaces, 1, nullptr, nullptr, 0, MCJ_PRIM_REF, sizeof(TestEntry),
        nullptr, nullptr, nullptr, 0, entry_methods, 2, nullptr, nullptr
    };
    auto* ue = mcj_alloc<TestEntry>(&entry_ci, S("k1"), S("v1"));
    CHECK(rt_Collection_contains(rt_Map_entrySet(hm), ue) == 1);
    McjObj* se = mcj_new_SimpleEntry(); rt_SimpleEntry_init(se, S("k1"), S("v1"));
    CHECK(se->j_equals(ue));

    // ConcurrentHashMap cross-map compute + get (must NOT deadlock) & per-key atomicity
    McjObj* chmA = mcj_new_ConcurrentHashMap(); rt_Map_init(chmA);
    McjObj* chmB = mcj_new_ConcurrentHashMap(); rt_Map_init(chmB);
    rt_Map_put(chmA, S("x"), S("fromA"));
    rt_Map_put(chmB, S("y"), S("fromB"));
    std::atomic<int> entered{0};
    struct CrossBiFn : McjObj {
        McjObj* other_map;
        McjObj* other_key;
        std::atomic<int>* entered;
        CrossBiFn(McjObj* m, McjObj* k, std::atomic<int>* e)
            : McjObj(&MCJ_CLS_java_lang_Object), other_map(m), other_key(k), entered(e) {}
        McjObj* j_biApply(McjObj*, McjObj*) override {
            entered->fetch_add(1, std::memory_order_acq_rel);
            while (entered->load(std::memory_order_acquire) < 2) {
                std::this_thread::yield();
            }
            return rt_Map_get(other_map, other_key);
        }
    };
    auto* fnAB = mcj_alloc<CrossBiFn>(chmB, S("y"), &entered);
    auto* fnBA = mcj_alloc<CrossBiFn>(chmA, S("x"), &entered);
    std::thread t1([&]() { rt_Map_compute(chmA, S("resA"), fnAB); });
    std::thread t2([&]() { rt_Map_compute(chmB, S("resB"), fnBA); });
    t1.join();
    t2.join();
    CHECK_EQ_STR(rt_Map_get(chmA, S("resA")), "fromB");
    CHECK_EQ_STR(rt_Map_get(chmB, S("resB")), "fromA");

    // Per-key atomicity on ConcurrentHashMap.compute
    struct IncBiFn : McjObj {
        IncBiFn() : McjObj(&MCJ_CLS_java_lang_Object) {}
        McjObj* j_biApply(McjObj*, McjObj* old_v) override {
            int32_t cur = old_v ? mcj_unbox_int(old_v) : 0;
            return mcj_box_int(cur + 1);
        }
    };
    auto* inc_fn = mcj_alloc<IncBiFn>();
    std::vector<std::thread> incs;
    for (int t = 0; t < 4; ++t) {
        incs.emplace_back([&]() {
            for (int i = 0; i < 200; ++i) rt_Map_compute(chmA, S("cnt"), inc_fn);
        });
    }
    for (auto& th : incs) th.join();
    CHECK(mcj_unbox_int(rt_Map_get(chmA, S("cnt"))) == 800);
}

#if MCJ_GC_MODE != 0
__attribute__((noinline)) void alloc_gc_garbage_frame(int count) {
    for (int i = 0; i < count; ++i) {
        volatile McjObj* o = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
        volatile McjObj* s = mcj_str_from_utf8("transient-gc-string-" + std::to_string(i));
        (void)o;
        (void)s;
    }
}

__attribute__((noinline)) McjObj* make_weak_to_ephemeral() {
    McjObj* target = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
    McjObj* wr = mcj_new_WeakReference();
    rt_Reference_init_O(wr, target);
    return wr;
}

__attribute__((noinline)) void alloc_large_garbage_frame() {
    for (int i = 0; i < 64; ++i) {
        volatile McjObj* big = mcjc_new_subobj(&MCJ_CLS_java_lang_Object, 0, 16384);
        (void)big;
    }
}

struct GcStressRunnable : McjObj {
    int tid;
    std::atomic<int>* ready;
    std::atomic<int>* ok;
    GcStressRunnable(int id, std::atomic<int>* r, std::atomic<int>* o)
        : McjObj(&MCJ_CLS_java_lang_Object), tid(id), ready(r), ok(o) {}
    void j_run() override {
        // Keep a rooted list of sentinel objects on this thread's stack.
        McjObj* kept = mcj_new_ArrayList();
        rt_List_init(kept);
        for (int i = 0; i < 64; ++i) {
            rt_Collection_add(kept, mcj_str_from_utf8("t" + std::to_string(tid) + "-k" + std::to_string(i)));
        }
        ready->fetch_add(1, std::memory_order_acq_rel);
        for (int i = 0; i < 15000; ++i) {
            McjObj* o = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
            McjObj* s = mcj_str_from_utf8("tmp-" + std::to_string(i));
            if ((i & 31) == 0) {
                McjObj* m = mcj_new_HashMap();
                rt_Map_init(m);
                rt_Map_put(m, s, o);
                McjObj* l = mcj_new_ArrayList();
                rt_List_init(l);
                rt_Collection_add(l, m);
            }
            if ((i & 1023) == 0) {
                volatile McjObj* ba = mcj_new_prim_array(8, 8192);
                (void)ba;
            }
        }
        bool intact = (rt_Collection_size(kept) == 64);
        for (int i = 0; i < 64 && intact; ++i) {
            McjObj* e = rt_List_get(kept, i);
            std::string exp = "t" + std::to_string(tid) + "-k" + std::to_string(i);
            if (!e || mcj_obj_to_utf8(e) != exp) intact = false;
        }
        if (intact) ok->fetch_add(1, std::memory_order_acq_rel);
    }
};
#endif

void test_phase_b3_gc() {
#if defined(__has_feature)
#define MCJ_TEST_ASAN __has_feature(address_sanitizer)
#elif defined(__SANITIZE_ADDRESS__)
#define MCJ_TEST_ASAN 1
#else
#define MCJ_TEST_ASAN 0
#endif

    // Default arena size is 100 MiB (unless overridden by --mcj-gc-arena)
    CHECK(mcj_gc_arena_size() == 100ULL * 1024ULL * 1024ULL);

#if MCJ_GC_MODE != 0
    CHECK(mcj_gc_arena_count() >= 1);
    size_t cycles_before = mcj_gc_cycle_count();
    mcj_gc_collect();
#if !MCJ_TEST_ASAN
    CHECK(mcj_gc_cycle_count() >= cycles_before + 1);
#else
    (void)cycles_before;
#endif
    size_t base_live = mcj_gc_live_object_count();

    alloc_gc_garbage_frame(20000);
    alloc_large_garbage_frame();
    McjObj* wr = make_weak_to_ephemeral();
    size_t peak_live = mcj_gc_live_object_count();
    CHECK(peak_live >= base_live + 30000);

    mcj_gc_collect();
#if !MCJ_TEST_ASAN
    size_t after_live = mcj_gc_live_object_count();
    CHECK(after_live < base_live + 2000);
    CHECK(rt_Reference_get(wr) == nullptr);
#else
    (void)wr;
#endif

    // Multi-threaded STW GC stress test: 8 worker threads allocating concurrently while
    // main triggers repeated STW collections.
    constexpr int kWorkers = 8;
    std::atomic<int> ready{0};
    std::atomic<int> ok{0};
    McjObj* workers = mcj_new_ArrayList();
    rt_List_init(workers);
    for (int t = 0; t < kWorkers; ++t) {
        McjObj* th = mcj_new_Thread();
        rt_Thread_init_R(th, mcj_alloc<GcStressRunnable>(t, &ready, &ok));
        rt_Collection_add(workers, th);
        rt_Thread_start(th);
    }
    while (ready.load(std::memory_order_acquire) < kWorkers) {
        std::this_thread::yield();
    }
    size_t mt_cycles_before = mcj_gc_cycle_count();
    for (int c = 0; c < 12; ++c) {
        mcj_gc_collect();
        std::this_thread::yield();
    }
    for (int t = 0; t < kWorkers; ++t) {
        rt_Thread_join(rt_List_get(workers, t));
    }
    CHECK(ok.load(std::memory_order_acquire) == kWorkers);
#if !MCJ_TEST_ASAN
    CHECK(mcj_gc_cycle_count() >= mt_cycles_before + 12);
#else
    (void)mt_cycles_before;
#endif
    // Primary arena is never munmapped.
    CHECK(mcj_gc_arena_count() >= 1);

    // Regression: keep temporary McjListBase snapshots and medium malloc-backed McjObjArrays
    // pinned across GC-triggering callbacks inside collection/stream/array loops.
    {
        auto gc_and_churn = []() {
            mcj_gc_collect();
            void* bufs[32];
            for (int i = 0; i < 32; ++i) {
                size_t sz = (i < 16) ? 256u : 16384u;
                bufs[i] = std::malloc(sz);
                if (bufs[i]) std::memset(bufs[i], 0x5a, sz);
            }
            for (int i = 0; i < 32; ++i) std::free(bufs[i]);
        };
        constexpr int kSnapN = 32; // > McjListVec inline cap (4) -> calloc buffer
        McjObj* src_map = mcj_new_LinkedHashMap();
        rt_Map_init(src_map);
        for (int i = 0; i < kSnapN; ++i) {
            rt_Map_put(src_map, mcj_str_from_utf8("k" + std::to_string(i)), mcj_bool_true());
        }
        McjGcKeep _ksrc(src_map);

        struct GcTriggerCol : McjObj {
            McjObj* seen = nullptr;
            int count = 0;
            bool trigger = true;
            void (*churn)() = nullptr;
            GcTriggerCol(const McjClassInfo* ci, McjObj* s, void (*fn)())
                : McjObj(ci), seen(s), churn(fn) {}
            void mcj_trace(McjGcVisitor& v) override { v.visit(seen); }
        };
        static const McjMethodInfo gc_col_methods[] = {
            {"add", "(Ljava/lang/Object;)Z", MCJ_ACC_PUBLIC,
             [](McjObj* self, const McjSlot* a, int32_t) -> McjSlot {
                 auto* c = static_cast<GcTriggerCol*>(self);
                 McjGcKeep _ks(c), _ke(a[0].r);
                 rt_Collection_add(c->seen, a[0].r);
                 if (c->trigger && c->count == 0) c->churn();
                 ++c->count;
                 McjSlot r{}; r.i = 1; return r;
             }},
        };
        static const McjClassInfo gc_col_ci = {
            MCJ_CID_USER_BASE + 9951, "GcTriggerCol", "GcTriggerCol", MCJ_ACC_PUBLIC,
            &MCJ_CLS_java_util_AbstractSet, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
            sizeof(GcTriggerCol), nullptr, nullptr, nullptr, 0, gc_col_methods, 1, nullptr, nullptr
        };
        static const McjMethodInfo gc_list_methods[] = {
            {"add", "(ILjava/lang/Object;)V", MCJ_ACC_PUBLIC,
             [](McjObj* self, const McjSlot* a, int32_t) -> McjSlot {
                 auto* c = static_cast<GcTriggerCol*>(self);
                 McjGcKeep _ks(c), _ke(a[1].r);
                 rt_Collection_add(c->seen, a[1].r);
                 if (c->trigger && c->count == 0) c->churn();
                 ++c->count;
                 return McjSlot{};
             }},
        };
        static const McjClassInfo gc_list_ci = {
            MCJ_CID_USER_BASE + 9952, "GcTriggerList", "GcTriggerList", MCJ_ACC_PUBLIC,
            &MCJ_CLS_java_util_AbstractList, nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
            sizeof(GcTriggerCol), nullptr, nullptr, nullptr, 0, gc_list_methods, 1, nullptr, nullptr
        };

        auto check_keys = [&](McjObj* list) {
            CHECK(rt_Collection_size(list) == kSnapN);
            for (int i = 0; i < kSnapN; ++i) {
                CHECK_EQ_STR(rt_List_get(list, i), "k" + std::to_string(i));
            }
        };

        // rt_Collection_addAll fallback snapshot loop (Map.keySet is non-builtin set)
        McjObj* seen1 = mcj_new_ArrayList(); rt_List_init(seen1);
        auto* dst1 = mcj_alloc<GcTriggerCol>(&gc_col_ci, seen1, gc_and_churn);
        CHECK(rt_Collection_addAll(dst1, rt_Map_keySet(src_map)) == 1);
        check_keys(seen1);

        // rt_List_addAll_I fallback snapshot loop (no listIterator/addAll override)
        McjObj* seen2 = mcj_new_ArrayList(); rt_List_init(seen2);
        auto* dst2 = mcj_alloc<GcTriggerCol>(&gc_list_ci, seen2, gc_and_churn);
        CHECK(rt_List_addAll_I(dst2, 0, rt_Map_keySet(src_map)) == 1);
        check_keys(seen2);

        // rt_Collection_toArray_T / rt_List_toArray_Fn snapshot loops
        struct GcArrGen : McjObj {
            void (*churn)();
            explicit GcArrGen(void (*fn)()) : McjObj(&MCJ_CLS_java_lang_Object), churn(fn) {}
            McjObj* j_apply(McjObj* arg) override {
                churn();
                return mcj_new_obj_array(&MCJ_CLS_java_lang_Object, rt_Number_intValue(arg));
            }
        };
        auto* small_arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, 0);
        auto* to_a1 = static_cast<McjObjArray*>(rt_Collection_toArray_T(rt_Map_keySet(src_map), small_arr));
        CHECK(to_a1->length == kSnapN);
        for (int i = 0; i < kSnapN; ++i) CHECK_EQ_STR(to_a1->elems[static_cast<size_t>(i)], "k" + std::to_string(i));
        auto* to_a2 = static_cast<McjObjArray*>(rt_List_toArray_Fn(rt_Map_keySet(src_map), mcj_alloc<GcArrGen>(gc_and_churn)));
        CHECK(to_a2->length == kSnapN);
        for (int i = 0; i < kSnapN; ++i) CHECK_EQ_STR(to_a2->elems[static_cast<size_t>(i)], "k" + std::to_string(i));

        // McjStreamObj::j_close snapshot loop
        struct GcCloseRun : McjObj {
            int idx;
            int* ran;
            void (*churn)();
            GcCloseRun(int i, int* r, void (*fn)())
                : McjObj(&MCJ_CLS_java_lang_Object), idx(i), ran(r), churn(fn) {}
            void j_run() override {
                if (idx == 0) churn();
                ++(*ran);
            }
        };
        int close_ran = 0;
        McjObj* st = rt_Stream_empty();
        for (int i = 0; i < kSnapN; ++i) {
            st = rt_Stream_onClose(st, mcj_alloc<GcCloseRun>(i, &close_ran, gc_and_churn));
        }
        rt_Stream_close(st);
        CHECK(close_ran == kSnapN);

        // Medium malloc-backed McjObjArray (2048 elems = 16 KiB) returned without caller pin
        constexpr int kMedN = 2048;
        struct GcHashElem : McjObj {
            int id;
            void (*churn)();
            GcHashElem(int i, void (*fn)()) : McjObj(&MCJ_CLS_java_lang_Object), id(i), churn(fn) {}
            int32_t j_hashCode() override {
                if (id == 0 && churn) churn();
                return id * 31 + 7;
            }
            bool j_equals(McjObj* o) override { return o == this; }
        };
        struct MedMaker {
            [[gnu::noinline]] static McjObj* make_strings(int n) {
                auto* a = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
                McjGcKeep _ka(a);
                for (int i = 0; i < n; ++i) a->elems[static_cast<size_t>(i)] = mcj_str_from_utf8("m" + std::to_string(i));
                return a;
            }
            [[gnu::noinline]] static McjObj* make_hash_elems(int n, void (*fn)()) {
                auto* a = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n);
                McjGcKeep _ka(a);
                for (int i = 0; i < n; ++i) a->elems[static_cast<size_t>(i)] = mcj_alloc<GcHashElem>(i, fn);
                return a;
            }
        };
        McjObj* seen3 = mcj_new_ArrayList(); rt_List_init(seen3);
        auto* dst3 = mcj_alloc<GcTriggerCol>(&gc_col_ci, seen3, gc_and_churn);
        CHECK(rt_Collections_addAll(dst3, MedMaker::make_strings(kMedN)) == 1);
        CHECK(rt_Collection_size(seen3) == kMedN);
        CHECK_EQ_STR(rt_List_get(seen3, 0), "m0");
        CHECK_EQ_STR(rt_List_get(seen3, kMedN - 1), "m2047");

        McjObj* set_med = rt_Set_of_arr(MedMaker::make_hash_elems(kMedN, gc_and_churn));
        CHECK(rt_Collection_size(set_med) == kMedN);

        int32_t expected_hc = 1;
        for (int i = 0; i < kMedN; ++i) expected_hc = static_cast<int32_t>(31u * static_cast<uint32_t>(expected_hc) + static_cast<uint32_t>(i * 31 + 7));
        CHECK(rt_Arrays_hashCode_Obj(MedMaker::make_hash_elems(kMedN, gc_and_churn)) == expected_hc);
        CHECK(rt_Arrays_deepHashCode(MedMaker::make_hash_elems(kMedN, gc_and_churn)) == expected_hc);
    }
#else
    CHECK(mcj_gc_arena_count() == 0);
    CHECK(mcj_gc_cycle_count() == 0);
    CHECK(mcj_gc_munmap_count() == 0);
#endif
#undef MCJ_TEST_ASAN
}

void test_phase_b4() {
    // 1. Flat open-addressing HashMap / IdentityHashMap / HashSet
    McjObj* hm = mcj_new_HashMap(); rt_Map_init_I(hm, 16);
    for (int i = 0; i < 2000; ++i) {
        McjObj* prev = rt_Map_put(hm, mcj_str_from_utf8("k" + std::to_string(i)), mcj_box_int(i));
        CHECK(prev == nullptr);
    }
    CHECK(rt_Map_size(hm) == 2000);
    // Null key & null value
    CHECK(rt_Map_put(hm, nullptr, nullptr) == nullptr);
    CHECK(rt_Map_containsKey(hm, nullptr) == 1);
    CHECK(rt_Map_get(hm, nullptr) == nullptr);
    CHECK(rt_Map_putIfAbsent(hm, nullptr, S("nv")) == nullptr);
    CHECK_EQ_STR(rt_Map_get(hm, nullptr), "nv");
    CHECK_EQ_STR(rt_Map_putIfAbsent(hm, nullptr, S("nv2")), "nv");
    CHECK(rt_Map_replace_KVV(hm, nullptr, S("wrong"), S("x")) == 0);
    CHECK(rt_Map_replace_KVV(hm, nullptr, S("nv"), S("nv3")) == 1);
    CHECK(rt_Map_remove_KV(hm, nullptr, S("wrong")) == 0);
    CHECK(rt_Map_remove_KV(hm, nullptr, S("nv3")) == 1);
    CHECK(rt_Map_size(hm) == 2000);
    // Tombstone churn + re-insert
    for (int i = 0; i < 1500; ++i) {
        McjObj* old = rt_Map_remove(hm, mcj_str_from_utf8("k" + std::to_string(i)));
        CHECK(old && mcj_unbox_int(old) == i);
    }
    CHECK(rt_Map_size(hm) == 500);
    for (int i = 0; i < 1500; ++i) {
        rt_Map_put(hm, mcj_str_from_utf8("k" + std::to_string(i)), mcj_box_int(i + 10));
    }
    CHECK(rt_Map_size(hm) == 2000);
    CHECK(mcj_unbox_int(rt_Map_get(hm, S("k42"))) == 52);
    CHECK(mcj_unbox_int(rt_Map_get(hm, S("k1999"))) == 1999);
    // McjFastIter remove() on flat map + CME check
    int removed = 0;
    McjObj* kit = rt_Map_keySet(hm)->j_iterator();
    while (rt_Iterator_hasNext(kit)) {
        McjObj* k = rt_Iterator_next(kit);
        if (mcj_obj_to_utf8(k) == "k10" || mcj_obj_to_utf8(k) == "k20") {
            rt_Iterator_remove(kit);
            ++removed;
        }
    }
    CHECK(removed == 2);
    CHECK(rt_Map_size(hm) == 1998);
    CHECK(rt_Map_containsKey(hm, S("k10")) == 0);
    McjObj* cme_it = rt_Map_keySet(hm)->j_iterator();
    rt_Map_put(hm, S("brand_new"), mcj_box_int(999));
    CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, rt_Iterator_next(cme_it));
    // Updating existing key (entry.setValue / put) at exact 3/4 load factor must NOT rehash or throw CME
    McjObj* fm = mcj_new_HashMap(); rt_Map_init_I(fm, 8);
    for (int i = 0; i < 6; ++i) rt_Map_put(fm, mcj_box_int(i), mcj_box_int(i));
    McjObj* fit = rt_Map_entrySet(fm)->j_iterator();
    int seen = 0;
    while (rt_Iterator_hasNext(fit)) {
        McjObj* e = rt_Iterator_next(fit);
        int32_t k = mcj_unbox_int(rt_MapEntry_getKey(e));
        rt_MapEntry_setValue(e, mcj_box_int(k + 100));
        rt_Map_put(fm, mcj_box_int(k), mcj_box_int(k + 200));
        ++seen;
    }
    CHECK(seen == 6);
    CHECK(mcj_unbox_int(rt_Map_get(fm, mcj_box_int(3))) == 203);
    rt_Map_clear(hm);
    CHECK(rt_Map_isEmpty(hm) == 1);

    // IdentityHashMap distinguishes equal-but-distinct String objects
    McjObj* ihm = mcj_new_IdentityHashMap(); rt_Map_init(ihm);
    McjObj* s1 = S("same");
    McjObj* s2 = S("same");
    CHECK(s1 != s2);
    rt_Map_put(ihm, s1, S("v1"));
    rt_Map_put(ihm, s2, S("v2"));
    CHECK(rt_Map_size(ihm) == 2);
    CHECK_EQ_STR(rt_Map_get(ihm, s1), "v1");
    CHECK_EQ_STR(rt_Map_get(ihm, s2), "v2");

    // McjFastIter on ArrayList
    McjObj* al = mcj_new_ArrayList(); rt_List_init(al);
    rt_Collection_add(al, S("a"));
    rt_Collection_add(al, S("b"));
    rt_Collection_add(al, S("c"));
    McjObj* ait = al->j_iterator();
    CHECK_EQ_STR(rt_Iterator_next(ait), "a");
    rt_Iterator_remove(ait);
    CHECK(rt_Collection_size(al) == 2);
    CHECK_EQ_STR(rt_Iterator_next(ait), "b");

    // Duplicate detection in Map.of / Set.of
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_Set_of_2(S("dup"), S("dup")));
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_Map_of_3(S("a"), S("1"), S("a"), S("2"), S("b"), S("3")));

    // 2. EnumSet ordinal-order iteration & complementOf (using java.util.concurrent.TimeUnit)
    McjObj* tu_cls = mcj_get_class_obj(&MCJ_CLS_java_util_concurrent_TimeUnit);
    McjObj* es_empty = rt_EnumSet_noneOf(tu_cls);
    CHECK(rt_Collection_isEmpty(es_empty) == 1);
    McjObj* es_all = rt_EnumSet_complementOf(es_empty);
    McjObj* tu_vals = rt_Class_getEnumConstants(tu_cls);
    int32_t tu_n = tu_vals ? static_cast<McjObjArray*>(tu_vals)->length : 0;
    CHECK(tu_n == 7);
    CHECK(rt_Collection_size(es_all) == 7);
    // Insert out of order -> must iterate strictly in ordinal order
    McjObj* es_pair = rt_EnumSet_of_2(mcj_time_unit(4), mcj_time_unit(1));
    McjObj* eit = es_pair->j_iterator();
    CHECK(static_cast<McjEnumBase*>(rt_Iterator_next(eit))->enum_ordinal == 1);
    CHECK(static_cast<McjEnumBase*>(rt_Iterator_next(eit))->enum_ordinal == 4);
    McjObj* es_comp = rt_EnumSet_complementOf(es_pair);
    CHECK(rt_Collection_size(es_comp) == 5);
    CHECK(rt_Collection_contains(es_comp, mcj_time_unit(1)) == 0);
    CHECK(rt_Collection_contains(es_comp, mcj_time_unit(4)) == 0);
    CHECK(rt_Collection_contains(es_comp, mcj_time_unit(0)) == 1);
    // copyOf empty EnumSet succeeds & preserves element type; empty ArrayList throws IAE
    McjObj* es_copy_empty = rt_EnumSet_copyOf(es_empty);
    CHECK(rt_Collection_size(rt_EnumSet_complementOf(es_copy_empty)) == 7);
    McjObj* empty_list = mcj_new_ArrayList(); rt_List_init(empty_list);
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_EnumSet_copyOf(empty_list));
    // clone preserves element type
    McjObj* es_cloned = es_empty->j_clone();
    CHECK(rt_Collection_size(rt_EnumSet_complementOf(es_cloned)) == 7);

    // 3. The 5 missing constructors from #207
    McjObj* rng = mcj_new_Random(); rt_Random_init_J(rng, 12345LL);
    McjObj* bi0 = mcj_new_BigInteger(); rt_BigInteger_init_IR(bi0, 0, rng);
    CHECK_EQ_STR(bi0->j_toString(), "0");
    McjObj* bi64 = mcj_new_BigInteger(); rt_BigInteger_init_IR(bi64, 64, rng);
    CHECK(rt_BigInteger_signum(bi64) >= 0);
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_BigInteger_init_IR(mcj_new_BigInteger(), -1, rng));
    CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_BigInteger_init_IR(mcj_new_BigInteger(), 16, nullptr));

    McjObj* chars = rt_String_toCharArray(S("hi!"));
    McjObj* car = mcj_new_CharArrayReader(); rt_CharArrayReader_init_C(car, chars);
    CHECK(rt_Reader_read(car) == 'h');
    CHECK(rt_Reader_read(car) == 'i');
    CHECK(rt_Reader_read(car) == '!');
    CHECK(rt_Reader_read(car) == -1);
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_CharArrayReader_init_CII(mcj_new_CharArrayReader(), chars, -1, 1));

    McjObj* car2 = mcj_new_CharArrayReader(); rt_CharArrayReader_init_C(car2, chars);
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_PushbackReader_init_I(mcj_new_PushbackReader(), car2, -1));
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_PushbackReader_init_I(mcj_new_PushbackReader(), car2, 0));
    McjObj* pbr = mcj_new_PushbackReader(); rt_PushbackReader_init_I(pbr, car2, 2);
    CHECK(rt_Reader_read(pbr) == 'h');
    rt_PushbackReader_unread_I(pbr, 'Z');
    CHECK(rt_Reader_read(pbr) == 'Z');
    CHECK(rt_Reader_read(pbr) == 'i');

    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_PushbackIS_init_I(mcj_new_PushbackInputStream(), nullptr, -1));

    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_CharArrayWriter_init_I(mcj_new_CharArrayWriter(), -1));
    McjObj* caw = mcj_new_CharArrayWriter(); rt_CharArrayWriter_init_I(caw, 8);
    rt_Writer_write_S(caw, S("ok"));
    CHECK(rt_CharArrayWriter_size(caw) == 2);
    CHECK_EQ_STR(caw->j_toString(), "ok");
    auto* caw_arr = static_cast<McjCharArray*>(rt_CharArrayWriter_toCharArray(caw));
    CHECK(caw_arr->length == 2 && caw_arr->elems[0] == 'o' && caw_arr->elems[1] == 'k');
    rt_CharArrayWriter_reset(caw);
    CHECK(rt_CharArrayWriter_size(caw) == 0);
}

void test_phase_b5() {
    // 1. Inline-tail arrays across all 4 size tiers (0, <=8128 inline slab, 8129..65536 calloc, >65536 mmap)
    const int32_t lens[] = {0, 1, 8, 63, 64, 8128, 8129, 8192, 65536, 65537, 131072};
    for (int32_t n : lens) {
        auto* ba = static_cast<McjByteArray*>(mcj_new_prim_array(8, n));
        CHECK(ba->length == n);
        CHECK(static_cast<int32_t>(ba->elems.size()) == n);
        if (n > 0) {
            CHECK(ba->elems[0] == 0);
            CHECK(ba->elems[static_cast<size_t>(n - 1)] == 0);
            CHECK((reinterpret_cast<uintptr_t>(ba->elems.data()) & 7u) == 0u);
#if MCJ_GC_MODE != 0
            bool expect_heap = (n > 8128 && n <= 65536);
            CHECK(ba->elems.owns_heap == expect_heap);
            if (!expect_heap) {
                CHECK(ba->elems.data() == reinterpret_cast<int8_t*>(reinterpret_cast<uint8_t*>(ba) + 64));
            }
#endif
            ba->elems[0] = 42;
            if (n > 1) ba->elems[static_cast<size_t>(n - 1)] = -17;
        }
        auto* cl = static_cast<McjByteArray*>(mcj_array_clone(ba));
        CHECK(cl->length == n);
        if (n > 0) {
            CHECK(cl->elems[0] == 42 && (n == 1 || cl->elems[static_cast<size_t>(n - 1)] == -17));
            CHECK(cl->elems.data() != ba->elems.data());
        }
    }
    // Object arrays across tiers + GC tracing + interior pointer survival
    const int32_t olens[] = {0, 1, 16, 1016, 1017, 4096, 10000};
    for (int32_t n : olens) {
        auto* oa = mcj_new_obj_array(&MCJ_CLS_java_lang_String, n);
        CHECK(oa->length == n);
        if (n > 0) {
            oa->elems[0] = S("first");
            if (n > 1) oa->elems[static_cast<size_t>(n - 1)] = S("last");
        }
        mcj_gc_collect();
        if (n > 0) {
            CHECK_EQ_STR(static_cast<McjString*>(oa->elems[0]), "first");
            if (n > 1) CHECK_EQ_STR(static_cast<McjString*>(oa->elems[static_cast<size_t>(n - 1)]), "last");
        }
    }
    // Same-size and mismatched-size operator= fallback + stack-allocated array (ASan leak check)
    {
        auto* ia = mcj_alloc<McjIntArray>(&MCJ_CLS_ARR_I, 4);
        std::vector<int32_t> v4 = {10, 20, 30, 40};
        ia->elems = v4;
        CHECK(ia->elems[0] == 10 && ia->elems[3] == 40);
#if MCJ_GC_MODE != 0
        CHECK(!ia->elems.owns_heap);
#endif
        std::vector<int32_t> v7 = {1, 2, 3, 4, 5, 6, 7};
        ia->elems = v7;
        CHECK(ia->elems.size() == 7 && ia->elems[6] == 7);
#if MCJ_GC_MODE != 0
        CHECK(ia->elems.owns_heap);
#endif
        McjByteArray stack_arr(&MCJ_CLS_ARR_B, 128);
        stack_arr.elems[127] = 99;
        CHECK(stack_arr.elems[127] == 99);
    }
    // Sweep churn on inline arrays (must not crash or leak under ASan)
    for (int i = 0; i < 4000; ++i) {
        auto* tmp = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, (i % 1300));
        if (tmp->length > 0) tmp->elems[0] = mcj_box_int(i);
    }
    mcj_gc_collect();

    // 1b. Interior-pointer survival across GC for inline-tail slab & large arrays
    {
        auto* sa = static_cast<McjIntArray*>(mcj_new_prim_array(10, 128));
        sa->elems[64] = 0x1234567;
        int32_t* volatile inner_s = &sa->elems[64];
        sa = nullptr;
        mcj_gc_collect();
        CHECK(*inner_s == 0x1234567);

        auto* la = static_cast<McjIntArray*>(mcj_new_prim_array(10, 20000));
        la->elems[15000] = 0x7654321;
        int32_t* volatile inner_l = &la->elems[15000];
        la = nullptr;
        mcj_gc_collect();
        CHECK(*inner_l == 0x7654321);
    }

    // 2. McjListVec SBO (<=4), ring-buffer wrap-around (addFirst/pollFirst/addLast/pollLast), linearize, sort
    {
        auto* dq = static_cast<McjListBase*>(mcj_new_ArrayDeque());
        CHECK(!dq->items.has_heap());
        for (int i = 0; i < 4; ++i) rt_Deque_addFirst(dq, mcj_box_int(i));
        CHECK(!dq->items.has_heap());
        CHECK(rt_Collection_size(dq) == 4);
        CHECK(mcj_unbox_int(rt_Deque_pollFirst(dq)) == 3);
        CHECK(mcj_unbox_int(rt_Deque_pollLast(dq)) == 0);
        // Wrap-around past initial heap capacity 8
        for (int i = 10; i < 40; ++i) rt_Deque_addLast(dq, mcj_box_int(i));
        CHECK(dq->items.has_heap());
        for (int i = 0; i < 20; ++i) (void)rt_Deque_pollFirst(dq);
        for (int i = 100; i < 120; ++i) rt_Deque_addFirst(dq, mcj_box_int(i));
        CHECK(mcj_unbox_int(rt_Deque_peekFirst(dq)) == 119);
        CHECK(mcj_unbox_int(rt_Deque_peekLast(dq)) == 39);
        mcj_gc_collect();
        // Force linearize via sort / toArray
        auto* arr = static_cast<McjObjArray*>(rt_Collection_toArray(dq));
        CHECK(arr->length == rt_Collection_size(dq));
        CHECK(mcj_unbox_int(arr->elems[0]) == 119);
        rt_List_sort(dq, nullptr);
        CHECK(mcj_unbox_int(rt_List_get(dq, 0)) == 28);
        CHECK(mcj_unbox_int(rt_List_get(dq, rt_Collection_size(dq) - 1)) == 119);
        // shrink_to_fit returns to inline when <= 4
        while (rt_Collection_size(dq) > 2) (void)rt_Deque_pollLast(dq);
        dq->items.shrink_to_fit();
#if MCJ_GC_MODE != 0
        CHECK(!dq->items.has_heap());
#endif
        CHECK(mcj_unbox_int(rt_List_get(dq, 0)) == 28 && mcj_unbox_int(rt_List_get(dq, 1)) == 29);
    }

    // 3. McjFastIter ListIterator operations (next/previous/set/add/remove/index)
    {
        McjObj* l = mcj_new_ArrayList();
        rt_Collection_add(l, S("a"));
        rt_Collection_add(l, S("b"));
        rt_Collection_add(l, S("c"));
        McjObj* it = rt_List_listIterator_I(l, 1);
        CHECK(mcj_instanceof(it, &MCJ_CLS_java_util_ListIterator) == 1);
        CHECK(rt_ListIterator_hasPrevious(it) == 1);
        CHECK(rt_ListIterator_previousIndex(it) == 0);
        CHECK(rt_ListIterator_nextIndex(it) == 1);
        CHECK_EQ_STR(static_cast<McjString*>(rt_Iterator_next(it)), "b");
        rt_ListIterator_set(it, S("B"));
        rt_ListIterator_add(it, S("X"));
        CHECK_EQ_STR(static_cast<McjString*>(rt_ListIterator_previous(it)), "X");
        rt_Iterator_remove(it);
        CHECK(rt_Collection_size(l) == 3);
        CHECK_EQ_STR(static_cast<McjString*>(rt_List_get(l, 1)), "B");
    }

    // 4. Inline McjMapImpl & rt_Collection_addAll fast paths (incl. self & subList)
    {
        auto* hm = static_cast<McjMapBase*>(mcj_new_HashMap());
        auto* ihm = static_cast<McjMapBase*>(mcj_new_IdentityHashMap());
        CHECK(reinterpret_cast<uint8_t*>(hm->impl) == hm->impl_storage);
        CHECK(reinterpret_cast<uint8_t*>(ihm->impl) == ihm->impl_storage);
#if MCJ_GC_MODE != 0 && defined(__GLIBCXX__)
        CHECK(!hm->gc_needs_dtor());
        CHECK(!ihm->gc_needs_dtor());
#endif
        McjObj* k1 = S("k1");
        rt_Map_put(hm, k1, mcj_box_int(7));
        rt_Map_put(ihm, k1, mcj_box_int(9));
#if MCJ_GC_MODE != 0 && defined(__GLIBCXX__)
        CHECK(!hm->gc_needs_dtor());
        CHECK(!ihm->gc_needs_dtor());
        CHECK(!S("short")->gc_needs_dtor());
        CHECK(!S("a much longer heap-allocated string for test")->gc_needs_dtor());
        {
            std::string s_inline(4076, 'a');
            std::string s_med(5000, 'b');
            std::string s_large(40000, 'c');
            CHECK(!mcj_str_from_utf8(s_inline)->gc_needs_dtor());
            CHECK(mcj_str_from_utf8(s_med)->gc_needs_dtor());
            CHECK(!mcj_str_from_utf8(s_large)->gc_needs_dtor());
            static_assert(sizeof(McjString) == sizeof(McjObj) + 16u, "McjString must be 40 bytes");
        }
#endif
        CHECK(mcj_unbox_int(rt_Map_get(hm, S("k1"))) == 7);
        CHECK(mcj_unbox_int(rt_Map_get(ihm, k1)) == 9);
        mcj_gc_collect();
        CHECK(mcj_unbox_int(rt_Map_get(hm, S("k1"))) == 7);

        McjObj* s1 = mcj_new_HashSet();
        McjObj* s2 = mcj_new_HashSet();
        rt_Collection_add(s1, S("x"));
        rt_Collection_add(s2, S("x"));
        rt_Collection_add(s2, S("y"));
        CHECK(rt_Collection_addAll(s1, s2) == 1);
        CHECK(rt_Collection_size(s1) == 2);
        CHECK(rt_Collection_addAll(s1, s2) == 0);
        CHECK(rt_Collection_addAll(s1, s1) == 0);

        McjObj* l = mcj_new_ArrayList();
        rt_Collection_add(l, S("1"));
        rt_Collection_add(l, S("2"));
        rt_Collection_addAll(l, rt_List_subList(l, 0, 2));
        CHECK(rt_Collection_size(l) == 4);
    }

    // 5. mcj_array_class TLS cache
    {
        const McjClassInfo* a1 = mcj_array_class(&MCJ_CLS_java_lang_String);
        const McjClassInfo* a2 = mcj_array_class(&MCJ_CLS_java_lang_String);
        CHECK(a1 == a2 && a1 != nullptr && a1->array_dims == 1);
    }
    // ConcurrentLinkedQueue O(N) offer/poll FIFO & McjListVec::linearize_slow wrap-around
    {
        auto* clq = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_concurrent_ConcurrentLinkedQueue);
        clq->synchronized_ops = true;
        constexpr int kPrime = 10000;
        constexpr int kChurn = 100000;
        auto* nums_arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Integer, 1024);
        McjGcKeep _kn(nums_arr), _kc(clq);
        for (int i = 0; i < 1024; ++i) nums_arr->elems[static_cast<size_t>(i)] = rt_Integer_valueOf_I(i);
        McjObj* const* nums = nums_arr->elems.data();
        for (int i = 0; i < kPrime; ++i) {
            rt_Deque_offer(clq, nums[static_cast<size_t>(i & 1023)]);
        }
        auto t0 = std::chrono::steady_clock::now();
        bool fifo_ok = true;
        for (int i = 0; i < kChurn; ++i) {
            McjObj* v = rt_Deque_pollFirst(clq);
            if (v != nums[static_cast<size_t>(i & 1023)]) { fifo_ok = false; break; }
            rt_Deque_offer(clq, nums[static_cast<size_t>((kPrime + i) & 1023)]);
        }
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        CHECK(fifo_ok);
        CHECK(rt_Collection_size(clq) == kPrime);
        // Must stay O(N), not O(N^2) (100k * 10k = 1e9 swaps would take seconds).
        CHECK(elapsed_ms < 5000);
        // Drain to 50 elements with wrapped head_ and verify linearize_slow() preserves order.
        for (int i = 0; i < kPrime - 50; ++i) {
            McjObj* v = rt_Deque_pollFirst(clq);
            if (v != nums[static_cast<size_t>((kChurn + i) & 1023)]) { fifo_ok = false; break; }
        }
        CHECK(fifo_ok);
        McjObj** raw = clq->items.data();
        for (int i = 0; i < 50; ++i) {
            if (raw[i] != nums[static_cast<size_t>((kChurn + kPrime - 50 + i) & 1023)]) { fifo_ok = false; break; }
        }
        CHECK(fifo_ok);
        // Also test overlapping non-wrapped (h < n, h + n <= c) and wrapped n <= h & n > h linearize.
        for (uint32_t h : {1u, 3u, 5u, 7u}) {
            for (uint32_t n : {0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u}) {
                auto* vl = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
                McjListVec& v = vl->items;
                v.reserve(8u);
                v.head_ = h;
                for (uint32_t i = 0; i < n; ++i) v.push_back(nums[i]);
                McjObj** p = v.data();
                bool ok = (v.head_ == 0u && v.size() == n);
                for (uint32_t i = 0; i < n && ok; ++i) ok = (p[i] == nums[i]);
                CHECK(ok);
            }
        }
    }

    // b6b-3: lazy OrderedData, StringBuilder/StringBuffer dynamic dtor, BitSet SBO
    {
        // Empty LinkedHashMap / TreeMap start with gc_needs_dtor() == false and stay dtor-free
        // for compact small TreeMap (<= 64), spilling only when TreeMap promotes above 64 entries.
        auto* tm = static_cast<McjMapBase*>(mcj_new_TreeMap());
        auto* lhm = static_cast<McjMapBase*>(mcj_new_LinkedHashMap());
        McjGcKeep _ktm(tm), _klhm(lhm);
        if constexpr (std::is_trivially_destructible_v<std::recursive_mutex>) {
            CHECK(!tm->gc_needs_dtor());
            CHECK(!lhm->gc_needs_dtor());
        }
        CHECK(rt_Map_get(tm, S("k")) == nullptr);
        CHECK(rt_Map_containsKey(tm, S("k")) == 0);
        CHECK(rt_Map_remove(tm, S("k")) == nullptr);
        CHECK(rt_Map_ceilingKey(tm, S("k")) == nullptr);
        CHECK(rt_Map_floorKey(tm, S("k")) == nullptr);
        CHECK(rt_Map_higherKey(tm, S("k")) == nullptr);
        CHECK(rt_Map_lowerKey(tm, S("k")) == nullptr);
        CHECK(rt_Map_floorEntry(tm, S("k")) == nullptr);
        CHECK(rt_Map_firstEntry(tm) == nullptr);
        CHECK(rt_Map_lastEntry(tm) == nullptr);
        CHECK(rt_Map_pollFirstEntry(tm) == nullptr);
        CHECK(rt_Map_pollLastEntry(tm) == nullptr);
        CHECK_THROWS(MCJ_CID_NULL_POINTER_EXCEPTION, rt_Map_get(tm, nullptr));
        CHECK_THROWS(MCJ_CID_NO_SUCH_ELEMENT_EXCEPTION, rt_Map_firstKey(tm));
        // Empty-map iterator still reports fail-fast CME after subsequent put.
        McjObj* it_empty = rt_Map_keySet(tm)->j_iterator();
        McjGcKeep _kie(it_empty);
        CHECK(!it_empty->j_hasNext());
        CHECK_THROWS(MCJ_CID_NO_SUCH_ELEMENT_EXCEPTION, it_empty->j_next());
        rt_Map_put(tm, S("a"), S("1"));
        CHECK(!tm->gc_needs_dtor());
        CHECK(!it_empty->j_hasNext());
        CHECK_THROWS(MCJ_CID_CONCURRENT_MODIFICATION_EXCEPTION, it_empty->j_next());
        for (int i = 0; i < 63; ++i) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "k%02d", i);
            rt_Map_put(tm, S(buf), S("v"));
        }
        CHECK(rt_Map_size(tm) == 64);
        CHECK(!tm->gc_needs_dtor());
        rt_Map_put(tm, S("k64"), S("v"));
        CHECK(rt_Map_size(tm) == 65);
        CHECK(tm->gc_needs_dtor());
        rt_Map_put(lhm, S("x"), S("9"));
        CHECK(!lhm->gc_needs_dtor());
        CHECK_EQ_STR(rt_Map_get(lhm, S("x")), "9");

        // StringBuilder / StringBuffer: inline (<= 12) -> GC-managed McjCharArray (always zero dtor)
        auto* sb = static_cast<McjStringBuilder*>(mcj_new_StringBuilder());
        auto* sbuf = static_cast<McjStringBuffer*>(mcj_new_StringBuffer());
        McjGcKeep _ksb(sb), _ksbuf(sbuf);
        rt_SB_init(sb);
        rt_SB_append_S(sb, S("hi"));
        CHECK(!sb->buf.is_heap_);
        CHECK(!sb->gc_needs_dtor());
        rt_SB_append_S(sb, S("0123456789012345678901234567890123456789"));
        CHECK(sb->buf.is_heap_);
        CHECK(!sb->gc_needs_dtor());
        rt_SB_init(sbuf);
        CHECK(!sbuf->buf.is_heap_);
        CHECK(!sbuf->gc_needs_dtor());
        rt_SB_init_I(sbuf, 64);
        CHECK(sbuf->buf.is_heap_);
        CHECK(!sbuf->gc_needs_dtor());

        // BitSet inline (<= 256 bits) -> heap (> 256 bits)
        McjObj* bs1 = mcj_new_BitSet();
        McjObj* bs2 = mcj_new_BitSet();
        McjGcKeep _kbs1(bs1), _kbs2(bs2);
        rt_BitSet_init_I(bs1, 128);
        rt_BitSet_set_I(bs1, 0);
        rt_BitSet_set_I(bs1, 63);
        rt_BitSet_set_I(bs1, 255);
        CHECK(rt_BitSet_cardinality(bs1) == 3);
        CHECK(rt_BitSet_length(bs1) == 256);
        CHECK(rt_BitSet_nextSetBit(bs1, 1) == 63);
        CHECK(rt_BitSet_previousSetBit(bs1, 254) == 63);
        CHECK(rt_BitSet_nextClearBit(bs1, 0) == 1);
        rt_BitSet_set_I(bs2, 63);
        rt_BitSet_set_I(bs2, 513);
        CHECK(rt_BitSet_intersects(bs1, bs2) == 1);
        McjObj* bs_clone = bs1->j_clone();
        CHECK(bs_clone->j_equals(bs1));
        rt_BitSet_or(bs1, bs2);
        CHECK(rt_BitSet_cardinality(bs1) == 4);
        CHECK(rt_BitSet_length(bs1) == 514);
        CHECK(rt_BitSet_previousSetBit(bs1, 1000) == 513);
        McjObj* la = rt_BitSet_toLongArray(bs1);
        McjObj* bs3 = rt_BitSet_valueOf_J(la);
        CHECK(bs3->j_equals(bs1));
        rt_BitSet_andNot(bs1, bs2);
        CHECK(rt_BitSet_cardinality(bs1) == 2);
        CHECK(rt_BitSet_get_I(bs1, 513) == 0);
        CHECK(rt_BitSet_get_I(bs1, 255) == 1);
        // Exercise parallel Step 11 GC dtor path with >512 dead heap-backed StringBuilders.
        for (int i = 0; i < 2000; ++i) {
            McjObj* tmp = mcj_new_StringBuilder();
            rt_SB_init_I(tmp, 128);
            rt_SB_append_I(tmp, i);
        }
        rt_System_gc();
    }

    // b6b-4: 16-thread stress for IdentityHashMap seqlock reads, sharded ConcurrentHashMap,
    // CHM.newKeySet(), and ConcurrentKeyGuard waiter-gated computeIfAbsent/merge under GC.
    {
        struct CountingFn : McjObj {
            std::atomic<int> calls{0};
            CountingFn() : McjObj(&MCJ_CLS_java_util_function_Function) {}
            McjObj* j_apply(McjObj* k) override {
                calls.fetch_add(1, std::memory_order_relaxed);
                return k;
            }
        };
        struct SumBiFn : McjObj {
            SumBiFn() : McjObj(&MCJ_CLS_java_util_function_BiFunction) {}
            McjObj* j_biApply(McjObj* a, McjObj* b) override {
                return rt_Integer_valueOf_I(rt_Number_intValue(a) + rt_Number_intValue(b));
            }
        };
        struct ReentrantKey : McjObj {
            McjObj* map = nullptr;
            int32_t id = 0;
            ReentrantKey(McjObj* m, int32_t i) : McjObj(&MCJ_CLS_java_lang_Object), map(m), id(i) {}
            int32_t j_hashCode() override { return 42; } // force hash collision on same shard
            bool j_equals(McjObj* o) override {
                if (this == o) return true;
                auto* rk = dynamic_cast<ReentrantKey*>(o);
                if (!rk) return false;
                // Re-entrant read of same map inside equals must never deadlock.
                (void)rt_Map_containsKey(map, S("other"));
                return id == rk->id;
            }
            void mcj_trace(McjGcVisitor& v) override { v.visit(map); }
        };

        constexpr int kThreads = 16;
        constexpr int kKeys = 256;
        auto* id_keys = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, kKeys);
        auto* id_vals = mcj_new_obj_array(&MCJ_CLS_java_lang_Integer, kKeys);
        McjObj* ihm = mcj_new_IdentityHashMap();
        McjObj* ihm_set = rt_Collections_newSetFromMap(mcj_new_IdentityHashMap());
        McjObj* chm = mcj_new_ConcurrentHashMap();
        McjObj* kset = rt_CHM_newKeySet();
        auto* cfn = mcj_alloc<CountingFn>();
        auto* sfn = mcj_alloc<SumBiFn>();
        McjObj* def_obj = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
        McjObj* hot_key = S("hot-key");
        McjGcKeep _kik(id_keys), _kiv(id_vals), _kihm(ihm), _kihms(ihm_set),
                  _kchm(chm), _kks(kset), _kcfn(cfn), _ksfn(sfn), _kdef(def_obj), _khk(hot_key);
        for (int i = 0; i < kKeys; ++i) {
            id_keys->elems[static_cast<size_t>(i)] = mcj_alloc<McjObj>(&MCJ_CLS_java_lang_Object);
            id_vals->elems[static_cast<size_t>(i)] = rt_Integer_valueOf_I(1000 + i);
        }
        // Null key support in IdentityHashMap via seqlock read.
        rt_Map_put(ihm, nullptr, id_vals->elems[0]);
        CHECK(rt_Map_get(ihm, nullptr) == id_vals->elems[0]);
        CHECK(rt_Map_containsKey(ihm, nullptr) == 1);
        CHECK(rt_Map_getOrDefault(ihm, def_obj, def_obj) == def_obj);
        rt_Map_remove(ihm, nullptr);

        // Re-entrant equals + collision on sharded CHM.
        auto* rk1 = mcj_alloc<ReentrantKey>(chm, 1);
        auto* rk2 = mcj_alloc<ReentrantKey>(chm, 2);
        auto* rk1b = mcj_alloc<ReentrantKey>(chm, 1);
        McjGcKeep _kr1(rk1), _kr2(rk2), _kr1b(rk1b);
        rt_Map_put(chm, rk1, S("v1"));
        rt_Map_put(chm, rk2, S("v2"));
        CHECK_EQ_STR(rt_Map_get(chm, rk1b), "v1");
        CHECK_EQ_STR(rt_Map_get(chm, rk2), "v2");
        rt_Map_remove(chm, rk1);
        rt_Map_remove(chm, rk2);

        std::atomic<int> err{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                // IdentityHashMap: 2 writers + 14 concurrent seqlock readers
                for (int r = 0; r < 800; ++r) {
                    int idx = (r * 7 + t) & (kKeys - 1);
                    McjObj* k = id_keys->elems[static_cast<size_t>(idx)];
                    McjObj* v = id_vals->elems[static_cast<size_t>(idx)];
                    if (t < 2) {
                        if ((r & 3) == 0) {
                            rt_Map_remove(ihm, k);
                        } else {
                            rt_Map_put(ihm, k, v);
                            rt_Collection_add(ihm_set, k);
                        }
                    } else {
                        McjObj* got = rt_Map_get(ihm, k);
                        if (got != nullptr && got != v) err.fetch_add(1);
                        (void)rt_Map_containsKey(ihm, k);
                        McjObj* gd = rt_Map_getOrDefault(ihm, k, def_obj);
                        if (gd != def_obj && gd != v) err.fetch_add(1);
                        (void)rt_Collection_contains(ihm_set, k);
                    }
                }
                // Contended computeIfAbsent on a single hot key across all 16 threads
                McjObj* hv = rt_Map_computeIfAbsent(chm, hot_key, cfn);
                if (!hv || !hv->j_equals(hot_key)) err.fetch_add(1);

                // Sharded CHM: disjoint string-key put/get/remove + fresh-String lookup + merge
                for (int i = 0; i < 400; ++i) {
                    std::string ks = "k-" + std::to_string(t) + "-" + std::to_string(i);
                    McjObj* k1 = mcj_str_from_utf8(ks);
                    McjObj* k2 = mcj_str_from_utf8(ks); // distinct McjString instance (tests j_equals path)
                    McjObj* v = rt_Integer_valueOf_I(t * 1000 + i);
                    rt_Map_put(chm, k1, v);
                    McjObj* got = rt_Map_get(chm, k2);
                    if (!got || rt_Number_intValue(got) != t * 1000 + i) err.fetch_add(1);
                    if (rt_Map_containsKey(chm, k2) != 1) err.fetch_add(1);
                    rt_Collection_add(kset, k1);
                    if (rt_Collection_contains(kset, k2) != 1) err.fetch_add(1);
                    if (i >= 200) {
                        rt_Map_remove(chm, k2);
                        if (rt_Map_get(chm, k1) != nullptr) err.fetch_add(1);
                        rt_Collection_remove_Obj(kset, k2);
                    }
                }
                // Concurrent merge on 8 shared buckets across all 16 threads (100 adds each)
                for (int i = 0; i < 100; ++i) {
                    McjObj* mk = mcj_str_from_utf8("m-" + std::to_string(i & 7));
                    rt_Map_merge(chm, mk, rt_Integer_valueOf_I(1), sfn);
                }
                // Concurrent snapshot iteration & size
                (void)rt_Map_size(chm);
                McjObj* it = rt_Map_entrySet(chm)->j_iterator();
                int seen = 0;
                while (it->j_hasNext()) { (void)it->j_next(); ++seen; }
                if (seen == 0) err.fetch_add(1);
                if (t == 0) rt_System_gc();
            });
        }
        for (auto& th : threads) th.join();
        CHECK(err.load() == 0);
        CHECK(cfn->calls.load() == 1);
        // 1 hot_key + 16*200 kept disjoint keys + 8 merge keys = 3209
        CHECK(rt_Map_size(chm) == 1 + kThreads * 200 + 8);
        CHECK(rt_Collection_size(kset) == kThreads * 200);
        int merge_sum = 0;
        for (int b = 0; b < 8; ++b) {
            McjObj* mk = mcj_str_from_utf8("m-" + std::to_string(b));
            McjObj* mv = rt_Map_get(chm, mk);
            CHECK(mv != nullptr);
            merge_sum += rt_Number_intValue(mv);
        }
        CHECK(merge_sum == kThreads * 100);
        // Clone & equals & clear on sharded CHM
        McjObj* chm_copy = chm->j_clone();
        CHECK(chm_copy->j_equals(chm));
        rt_Map_clear(chm);
        CHECK(rt_Map_size(chm) == 0);
        CHECK(rt_Map_get(chm, hot_key) == nullptr);
    }
}

McjSlot custom_entry_get_key(McjObj*, const McjSlot*, int32_t) { McjSlot r{}; r.r = mcj_str_from_utf8("ck"); return r; }
McjSlot custom_entry_get_val(McjObj*, const McjSlot*, int32_t) { McjSlot r{}; r.r = mcj_str_from_utf8("cv"); return r; }
McjSlot custom_map_get(McjObj*, const McjSlot*, int32_t) { McjSlot r{}; r.r = mcj_str_from_utf8("cmv"); return r; }
McjSlot custom_map_contains(McjObj*, const McjSlot*, int32_t) { McjSlot r{}; r.i = 1; return r; }
McjSlot custom_map_size(McjObj*, const McjSlot*, int32_t) { McjSlot r{}; r.i = 7; return r; }

void test_util_vptr_and_map_fastpaths() {
    auto S = [](const char* s) -> McjObj* { return mcj_str_from_utf8(s); };
    // 1. Plain-McjObj user Map$Entry & Map (hooks == nullptr) must NOT be mis-cast via vptr.
    static const McjClassInfo* const kEntryIf[] = { &MCJ_CLS_java_util_Map_Entry };
    static const McjMethodInfo kEntryMethods[] = {
        { "getKey", "()Ljava/lang/Object;", MCJ_ACC_PUBLIC, custom_entry_get_key },
        { "getValue", "()Ljava/lang/Object;", MCJ_ACC_PUBLIC, custom_entry_get_val },
    };
    static McjClassInfo ci_entry = {
        9951, "test/CustomEntry", "test.CustomEntry", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Object, kEntryIf, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjObj), nullptr, nullptr, nullptr, 0, kEntryMethods, 2, nullptr, nullptr
    };
    McjObj* ce = mcjc_new_subobj(&ci_entry, MCJ_BASE_OBJ, sizeof(McjObj));
    McjGcKeep _kce(ce);
    CHECK_EQ_STR(rt_MapEntry_getKey(ce), "ck");
    CHECK_EQ_STR(rt_MapEntry_getValue(ce), "cv");

    McjObj* se = mcj_new_SimpleEntry();
    McjGcKeep _kse(se);
    rt_SimpleEntry_init(se, S("sk"), S("sv"));
    CHECK_EQ_STR(rt_MapEntry_getKey(se), "sk");
    CHECK_EQ_STR(rt_MapEntry_getValue(se), "sv");
    CHECK_EQ_STR(rt_MapEntry_setValue(se, S("sv2")), "sv");
    CHECK_EQ_STR(rt_MapEntry_getValue(se), "sv2");

    static const McjClassInfo* const kMapIf[] = { &MCJ_CLS_java_util_Map };
    static const McjMethodInfo kMapMethods[] = {
        { "get", "(Ljava/lang/Object;)Ljava/lang/Object;", MCJ_ACC_PUBLIC, custom_map_get },
        { "containsKey", "(Ljava/lang/Object;)Z", MCJ_ACC_PUBLIC, custom_map_contains },
        { "size", "()I", MCJ_ACC_PUBLIC, custom_map_size },
    };
    static McjClassInfo ci_map = {
        9952, "test/CustomMap", "test.CustomMap", MCJ_ACC_PUBLIC,
        &MCJ_CLS_java_lang_Object, kMapIf, 1, nullptr, nullptr, 0, MCJ_PRIM_REF,
        sizeof(McjObj), nullptr, nullptr, nullptr, 0, kMapMethods, 3, nullptr, nullptr
    };
    McjObj* cm = mcjc_new_subobj(&ci_map, MCJ_BASE_OBJ, sizeof(McjObj));
    McjGcKeep _kcm(cm);
    CHECK_EQ_STR(rt_Map_get(cm, S("x")), "cmv");
    CHECK(rt_Map_containsKey(cm, S("x")) == 1);
    CHECK(rt_Map_size(cm) == 7);
    CHECK(rt_Map_isEmpty(cm) == 0);

    // 2. Views (newSetFromMap, synchronizedSet, keySet, entrySet, values, asLifoQueue).
    McjObj* ihm = mcj_new_IdentityHashMap();
    McjObj* id_set = rt_Collections_newSetFromMap(ihm);
    McjObj* id_a = S("dup");
    McjObj* id_b = S("dup");
    McjGcKeep _kihm(ihm), _kids(id_set), _kida(id_a), _kidb(id_b);
    CHECK(rt_Collection_contains(id_set, id_a) == 0);
    CHECK(rt_Collection_add(id_set, id_a) == 1);
    CHECK(rt_Collection_add(id_set, id_a) == 0);
    CHECK(rt_Collection_contains(id_set, id_a) == 1);
    CHECK(rt_Collection_contains(id_set, id_b) == 0);
    McjObj* sync_id_set = rt_Collections_synchronizedSet(id_set);
    McjGcKeep _ksids(sync_id_set);
    CHECK(rt_Collection_contains(sync_id_set, id_a) == 1);
    CHECK(rt_Collection_contains(sync_id_set, id_b) == 0);
    CHECK(rt_Collection_remove_Obj(sync_id_set, id_a) == 1);
    CHECK(rt_Collection_contains(sync_id_set, id_a) == 0);

    McjObj* hm = mcj_new_HashMap();
    McjGcKeep _khm(hm);
    // Empty HashMap must not invoke key.hashCode() on get/containsKey.
    struct ThrowHashKey : McjObj {
        int calls = 0;
        ThrowHashKey() : McjObj(&MCJ_CLS_java_lang_Object) {}
        int32_t j_hashCode() override { ++calls; return 42; }
    };
    auto* thk = mcj_alloc<ThrowHashKey>();
    McjGcKeep _kthk(thk);
    CHECK(rt_Map_get(hm, thk) == nullptr);
    CHECK(rt_Map_containsKey(hm, thk) == 0);
    CHECK_EQ_STR(rt_Map_getOrDefault(hm, thk, S("d")), "d");
    CHECK(thk->calls == 0);
    // String fast path with both uncached and cached hashes, plus null value / zero-hash string.
    McjObj* z1 = S("pollinating sandboxes");
    McjObj* z2 = S("pollinating sandboxes");
    McjGcKeep _kz1(z1), _kz2(z2);
    CHECK(z1->j_hashCode() == 0);
    rt_Map_put(hm, z1, nullptr);
    CHECK(rt_Map_containsKey(hm, z2) == 1);
    CHECK(rt_Map_getOrDefault(hm, z2, S("def")) == nullptr);
    rt_Map_put(hm, S("alpha"), S("one"));
    CHECK_EQ_STR(rt_Map_get(hm, S("alpha")), "one");
    McjObj* ks = rt_Map_keySet(hm);
    McjObj* es = rt_Map_entrySet(hm);
    McjObj* vs = rt_Map_values(hm);
    McjGcKeep _kks(ks), _kes(es), _kvs(vs);
    CHECK(rt_Collection_contains(ks, S("alpha")) == 1);
    CHECK(rt_Collection_contains(vs, S("one")) == 1);
    bool threw_uoe = false;
    try { rt_Collection_add(ks, S("nope")); } catch (McjObj*) { threw_uoe = true; }
    CHECK(threw_uoe);
    CHECK(rt_Collection_containsAll(ks, ks) == 1);
    CHECK(rt_Collection_contains(es, ce) == 0);
    CHECK(!hm->j_equals(cm));
    CHECK(rt_Collection_size(rt_Collections_asLifoQueue(mcj_new_ArrayDeque())) == 0);

    // 3. Final-class j_equals / j_compareTo vptr checks.
    McjObj* oi1 = rt_OptionalInt_of(7);
    McjObj* oi2 = rt_OptionalInt_of(7);
    McjObj* ol1 = rt_OptionalLong_of(7);
    McjObj* ins1 = rt_Instant_ofEpochSecond(100);
    McjObj* ins2 = rt_Instant_ofEpochSecond(100);
    McjObj* dur1 = rt_Duration_ofSeconds(5);
    McjObj* ldt1 = rt_LocalDateTime_of_6(2025, 1, 2, 3, 4, 5);
    McjObj* ldt2 = rt_LocalDateTime_of_6(2025, 1, 2, 3, 4, 6);
    McjGcKeep _koi1(oi1), _koi2(oi2), _kol1(ol1), _kins1(ins1), _kins2(ins2), _kdur1(dur1), _kldt1(ldt1), _kldt2(ldt2);
    CHECK(oi1->j_equals(oi2) && !oi1->j_equals(ol1) && !oi1->j_equals(nullptr));
    CHECK(ol1->j_equals(rt_OptionalLong_of(7)) && !ol1->j_equals(oi1));
    CHECK(ins1->j_equals(ins2) && !ins1->j_equals(dur1) && !ins1->j_equals(nullptr));
    CHECK(dur1->j_equals(rt_Duration_ofSeconds(5)) && !dur1->j_equals(ins1));
    CHECK(!ldt1->j_equals(ldt2) && ldt1->j_compareTo(ldt2) < 0);

    // 4. List/Map fast iterators across ArrayList, ArrayDeque, LinkedList, subList, emptyList.
    McjObj* al = mcj_new_ArrayList();
    McjGcKeep _kal(al);
    for (int i = 0; i < 4; ++i) rt_Collection_add(al, rt_Integer_valueOf_I(i));
    McjObj* it = al->j_iterator();
    McjGcKeep _kit(it);
    int sum = 0;
    while (it->j_hasNext()) sum += rt_Number_intValue(it->j_next());
    CHECK(sum == 6);
    McjObj* sub = rt_List_subList(al, 1, 3);
    McjGcKeep _ksub(sub);
    McjObj* sit = sub->j_iterator();
    McjGcKeep _ksit(sit);
    int ssum = 0;
    while (sit->j_hasNext()) ssum += rt_Number_intValue(sit->j_next());
    CHECK(ssum == 3);
    CHECK(!rt_Collections_emptyList()->j_iterator()->j_hasNext());
    McjObj* lit = rt_List_listIterator(al);
    McjGcKeep _klit(lit);
    CHECK(rt_ListIterator_nextIndex(lit) == 0);
    CHECK(rt_Number_intValue(lit->j_next()) == 0);
    CHECK(rt_ListIterator_hasPrevious(lit) == 1);
    CHECK(rt_Number_intValue(rt_ListIterator_previous(lit)) == 0);

    // 5. TreeMap small -> promoted put_tree boundary & IdentityHashMap concurrent rehash under STW GC.
    McjObj* tm = mcj_new_TreeMap();
    McjGcKeep _ktm(tm);
    for (int i = 0; i < 80; ++i) rt_Map_put(tm, rt_Integer_valueOf_I(79 - i), rt_Integer_valueOf_I(i));
    CHECK(rt_Map_size(tm) == 80);
    CHECK(rt_Number_intValue(rt_Map_get(tm, rt_Integer_valueOf_I(0))) == 79);

    constexpr int kN = 1024;
    McjObj* rmap = mcj_new_IdentityHashMap();
    auto* rkeys = mcj_alloc<McjObjArray>(&MCJ_CLS_ARR_OBJECT, kN);
    auto* rvals = mcj_alloc<McjObjArray>(&MCJ_CLS_ARR_OBJECT, kN);
    McjGcKeep _krm(rmap), _krk(rkeys), _krv(rvals);
    for (int i = 0; i < kN; ++i) {
        rkeys->elems[static_cast<size_t>(i)] = mcj_str_from_utf8("rk-" + std::to_string(i));
        rvals->elems[static_cast<size_t>(i)] = rt_Integer_valueOf_I(i + 1);
    }
    std::atomic<bool> done{false};
    std::atomic<int> rerr{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
#if MCJ_GC_MODE != 0
            mcj_gc_register_current_thread();
            struct Unreg { ~Unreg() { mcj_gc_unregister_current_thread(); } } _unreg;
#endif
            uint32_t idx = static_cast<uint32_t>(t);
            while (!done.load(std::memory_order_acquire)) {
                size_t i = (idx += 13u) & (kN - 1u);
                McjObj* got = rt_Map_get(rmap, rkeys->elems[i]);
                if (got && got != rvals->elems[i]) rerr.fetch_add(1);
                if (rt_Map_containsKey(rmap, rkeys->elems[i]) < 0) rerr.fetch_add(1);
            }
        });
    }
    for (int round = 0; round < 3; ++round) {
        for (int i = 0; i < kN; ++i) {
            rt_Map_put(rmap, rkeys->elems[static_cast<size_t>(i)], rvals->elems[static_cast<size_t>(i)]);
            if ((i & 255) == 255) rt_System_gc();
        }
        rt_Map_clear(rmap);
        rt_System_gc();
    }
    done.store(true, std::memory_order_release);
    for (auto& th : readers) th.join();
    CHECK(rerr.load() == 0);
}

} // namespace

extern "C" void* mcjc_direct_buffer_address(McjObj* obj);

namespace {
void test_large_byte_buffer() {
    const int32_t sizes[] = { 65535, 65536, 65549, 131072, 1048576, 4194304, 16 * 1024 * 1024 + 3 };
    constexpr int32_t kNumSizes = static_cast<int32_t>(sizeof(sizes) / sizeof(sizes[0]));
    auto* live = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, kNumSizes * 2);
    McjGcKeep _klive(live);
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
    int32_t slot = 0;
    for (int32_t sz : sizes) {
        McjObj* hb = rt_ByteBuffer_allocate(sz);
        McjGcKeep _kh(hb);
        mcj_aastore(live, slot++, hb);
        CHECK(rt_Buffer_hasArray(hb) == 1);
        CHECK(rt_Buffer_capacity(hb) == sz);
        auto* arr = static_cast<McjByteArray*>(rt_ByteBuffer_array(hb));
        CHECK(arr->length == sz);
        CHECK(rt_ByteBuffer_get_I(hb, 0) == 0);
        CHECK(rt_ByteBuffer_get_I(hb, sz / 2) == 0);
        CHECK(rt_ByteBuffer_get_I(hb, sz - 1) == 0);
        rt_ByteBuffer_put_IB(hb, 0, 0x5A);
        rt_ByteBuffer_put_IB(hb, sz - 1, 0x3C);
        CHECK(static_cast<uint8_t>(arr->elems[0]) == 0x5A);
        CHECK(static_cast<uint8_t>(arr->elems[static_cast<size_t>(sz - 1)]) == 0x3C);
        uintptr_t p0 = reinterpret_cast<uintptr_t>(arr->elems.data());
        ranges.emplace_back(p0, p0 + static_cast<size_t>(sz));

        McjObj* db = rt_ByteBuffer_allocateDirect(sz);
        McjGcKeep _kd(db);
        mcj_aastore(live, slot++, db);
        CHECK(rt_Buffer_hasArray(db) == 0);
        CHECK(rt_Buffer_capacity(db) == sz);
        void* dptr = mcjc_direct_buffer_address(db);
        CHECK(dptr != nullptr);
        CHECK((reinterpret_cast<uintptr_t>(dptr) & 15u) == 0u);
        CHECK(rt_ByteBuffer_get_I(db, 0) == 0);
        CHECK(rt_ByteBuffer_get_I(db, sz / 2) == 0);
        CHECK(rt_ByteBuffer_get_I(db, sz - 1) == 0);
        rt_ByteBuffer_put_IB(db, sz - 1, 0x7E);
        CHECK(rt_ByteBuffer_get_I(db, sz - 1) == 0x7E);
        uintptr_t p1 = reinterpret_cast<uintptr_t>(dptr);
        ranges.emplace_back(p1, p1 + static_cast<size_t>(sz));
    }
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_ByteBuffer_allocate(-1));
    CHECK_THROWS(MCJ_CID_ILLEGAL_ARGUMENT_EXCEPTION, rt_ByteBuffer_allocateDirect(-1));
    // Verify all live consecutive large allocations (spanning slab growth > 2 MiB & >= 16 MiB) stay disjoint.
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 1; i < ranges.size(); ++i) {
        CHECK(ranges[i - 1].second <= ranges[i].first);
    }
    // Concurrent large allocations across 4 threads stay zero-initialized and disjoint while live.
    constexpr int kThreads = 4;
    constexpr int32_t kSz = 512 * 1024 + 17;
    auto* t_live = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, kThreads * 2);
    McjGcKeep _ktlive(t_live);
    std::vector<std::pair<uintptr_t, uintptr_t>> t_ranges(kThreads * 2);
    std::atomic<int> errs{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
#if MCJ_GC_MODE != 0
            mcj_gc_register_current_thread();
            struct Unreg { ~Unreg() { mcj_gc_unregister_current_thread(); } } _unreg;
#endif
            McjObj* a = rt_ByteBuffer_allocate(kSz);
            McjGcKeep _ka(a);
            t_live->elems[static_cast<size_t>(t * 2)] = a;
            McjObj* b = rt_ByteBuffer_allocateDirect(kSz);
            McjGcKeep _kb(b);
            t_live->elems[static_cast<size_t>(t * 2 + 1)] = b;
            if (rt_ByteBuffer_get_I(a, 0) != 0 || rt_ByteBuffer_get_I(a, kSz - 1) != 0 ||
                rt_ByteBuffer_get_I(b, 0) != 0 || rt_ByteBuffer_get_I(b, kSz - 1) != 0) {
                errs.fetch_add(1);
            }
            auto* aa = static_cast<McjByteArray*>(rt_ByteBuffer_array(a));
            uintptr_t pa = reinterpret_cast<uintptr_t>(aa->elems.data());
            uintptr_t pb = reinterpret_cast<uintptr_t>(mcjc_direct_buffer_address(b));
            t_ranges[static_cast<size_t>(t * 2)] = {pa, pa + static_cast<size_t>(kSz)};
            t_ranges[static_cast<size_t>(t * 2 + 1)] = {pb, pb + static_cast<size_t>(kSz)};
        });
    }
    for (auto& th : workers) th.join();
    CHECK(errs.load() == 0);
    std::sort(t_ranges.begin(), t_ranges.end());
    for (size_t i = 1; i < t_ranges.size(); ++i) {
        CHECK(t_ranges[i - 1].second <= t_ranges[i].first);
    }
}

} // namespace

int main(int argc, char** argv) {
    mcj_rt_init(argc, argv);
    try {
        test_arithmetic_and_slots();
        test_strings_and_builders();
        test_arrays_and_types();
        test_primitives_and_math();
        test_monitors_clinit_stack();
        test_collections_and_utils();
        test_io_and_nio();
        test_concurrency();
        test_math_and_zip();
        test_reflection_and_resources();
        test_milestone2_fixes();
        test_milestone3_fixes();
        test_phase_a_apksigner();
        test_llvm_cabi_and_hooks();
        test_phase_b_d8();
        test_phase_b3_gc();
        test_phase_b4();
        test_phase_b5();
        test_util_vptr_and_map_fastpaths();
        test_large_byte_buffer();
    } catch (McjObj* ex) {
        mcj_print_uncaught_exception(ex);
        return 2;
    }
    mcj_rt_shutdown();

    std::printf("runtime_test: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
