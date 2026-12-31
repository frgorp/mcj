// Regression test for FR-26 / #453:
// MarkVisitor::visit_conservative and ParMarkVisitor::visit_conservative returned
// early whenever a stack word fell inside [heap_lo, heap_hi), skipping
// gc_find_large_interior_locked() for GcLargeObj mmaps placed in the VA gap
// between two GC arenas.
#ifndef MCJ_GC_MODE
#define MCJ_GC_MODE 1
#endif
#include "mcj_rt.h"
#include "mcj_rt_api.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>

struct HugeObj : McjObj {
    uint64_t pad[16384]; // 128 KiB -> GcLargeObj (> kMcjGcMaxSmall = 8192)
    HugeObj() : McjObj(&MCJ_CLS_java_lang_Object) {}
};

struct SlabPadObj : McjObj {
    uint64_t pad[512]; // 4 KiB slab slot
    SlabPadObj() : McjObj(&MCJ_CLS_java_lang_Object) {}
};

static McjObj* g_arr_root = nullptr;

__attribute__((noinline))
static void check_once(int iter, int n_slabs) {
    // Carve at least 1 slab in Arena 0 so [heap_lo, heap_hi) covers Arena 0.
    McjObjArray* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_Object, n_slabs);
    g_arr_root = arr;
    arr->elems[0] = mcj_alloc<SlabPadObj>();

    // Allocate a >8 KiB GcLargeObj kept ONLY on the native stack / register.
    HugeObj* only_stack = mcj_alloc<HugeObj>();
    only_stack->pad[0] = 0x1122334455667788ULL ^ uint64_t(iter);
    only_stack->pad[16383] = 0x99AABBCCDDEEFF00ULL ^ uint64_t(iter);
    uintptr_t lo_addr = reinterpret_cast<uintptr_t>(only_stack);

    // Force Arena 1/2 (with --mcj-gc-arena=2M) to map below only_stack (top-down mmap).
    for (int i = 1; i < n_slabs; ++i) {
        arr->elems[i] = mcj_alloc<SlabPadObj>();
    }
    uintptr_t min_s = reinterpret_cast<uintptr_t>(arr->elems[0]);
    uintptr_t max_s = min_s;
    for (int i = 1; i < n_slabs; ++i) {
        uintptr_t a = reinterpret_cast<uintptr_t>(arr->elems[i]);
        if (a < min_s) min_s = a;
        if (a > max_s) max_s = a;
    }

    mcj_gc_collect();

    uint64_t got = only_stack->pad[0] ^ only_stack->pad[16383];
    uint64_t want = (0x1122334455667788ULL ^ 0x99AABBCCDDEEFF00ULL);
    if (got != want) {
        std::fprintf(stderr, "FAIL iter=%d: got=%#llx want=%#llx\n",
                     iter, (unsigned long long)got, (unsigned long long)want);
        std::exit(2);
    }
    bool between = (lo_addr >= min_s && lo_addr < max_s);
    if (iter == 0 || iter == 5) {
        std::printf("iter=%d n_slabs=%d between_arenas=%d lo=%#lx slabs=[%#lx,%#lx) OK\n",
                    iter, n_slabs, int(between), (unsigned long)lo_addr,
                    (unsigned long)min_s, (unsigned long)max_s);
        std::fflush(stdout);
    }
    g_arr_root = nullptr;
}

int main() {
    char arg0[] = "test_large_between_arenas";
    char arg1[] = "--mcj-gc-arena=2M";
    char* argv[] = {arg0, arg1};
    mcj_rt_init(2, argv);
    mcj_register_static_root(&g_arr_root);
    // Cover both smaller single-threaded and larger multi-arena heaps (ParMarkVisitor).
    for (int i = 0; i < 10; ++i) {
        check_once(i, i >= 5 ? 6000 : 1200);
    }
    std::printf("LARGE_BETWEEN_ARENAS_OK\n");
    return 0;
}
