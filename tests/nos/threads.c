#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

static _Atomic int ready, release, signal_tid;
static char alternate[65536];
static int old_tid;
static uintptr_t guard;
static void handler(int sig) {
    char local;
    if (sig == SIGUSR1 && (uintptr_t)&local - (uintptr_t)alternate < sizeof alternate)
        signal_tid = gettid();
}
static int guarded(void) {
    int fd = open("/proc/self/pagemap", O_RDONLY);
    uint64_t entry;
    assert(fd >= 0 && pread(fd, &entry, 8, guard / 4096 * 8) == 8);
    close(fd);
    return (entry >> 58) & 1;
}
static void *worker(void *arg) {
    pthread_attr_t attr;
    void *stack;
    size_t size;
    assert(!pthread_getattr_np(pthread_self(), &attr));
    assert(!pthread_attr_getstack(&attr, &stack, &size));
    pthread_attr_destroy(&attr);
    guard = (uintptr_t)stack - 4096;
    stack_t alt = {.ss_sp = alternate, .ss_size = sizeof alternate};
    assert(!sigaltstack(&alt, NULL));
    old_tid = gettid();
    ready = 1;
    long result = SYS_futex;
    unsigned mask;
    // Keep a known value live in the upper half of YMM13 across the wait.
    asm volatile("vpcmpeqd %%ymm13, %%ymm13, %%ymm13; xor %%r10d, %%r10d; syscall; "
                 "vpmovmskb %%ymm13, %1; vzeroupper"
                 : "+a"(result), "=r"(mask) : "D"(&release), "S"(FUTEX_WAIT_PRIVATE), "d"(0)
                 : "memory", "cc", "rcx", "r10", "r11", "ymm13");
    assert(mask == UINT32_MAX && gettid() != old_tid);
    assert(signal_tid == gettid());
    return arg;
}
// The primordial thread must be inside pthread_join during checkpoint,
// just like the Java launcher thread.
static void *checkpoint(void *arg) {
    assert(!close(open(arg, O_WRONLY | O_EXCL | O_CREAT, 0600)));
    char c;
    assert(read(0, &c, 1) == 1 && c == 'x');
    return arg;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    struct sigaction sa = {.sa_handler = handler, .sa_flags = SA_ONSTACK};
    assert(!sigaction(SIGUSR1, &sa, NULL));
    pthread_t t;
    assert(!pthread_create(&t, NULL, worker, alternate));
    while (!ready) usleep(1000);
    usleep(10000);
    int before = guarded();
    pthread_t vm;
    assert(!pthread_create(&vm, NULL, checkpoint, argv[1]));
    void *joined;
    assert(!pthread_join(vm, &joined) && joined == argv[1]);
    assert(before == guarded());
    assert(mallopt(M_MMAP_MAX, 0));
    void *brk = sbrk(0);
    volatile char *p = malloc(8 << 20);
    assert(p && (uintptr_t)sbrk(0) > (uintptr_t)brk);
    p[(8 << 20)-1] = 1;
    free((void*)p);
    assert(!pthread_kill(t, SIGUSR1));
    void *value;
    assert(!pthread_join(t, &value) && value == alternate);
    printf("threads pid=%d tid=%d old=%d guard=%d AVX2 join kill brk OK\n",
           getpid(), signal_tid, old_tid, before);
}
