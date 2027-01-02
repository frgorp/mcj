// Freestanding from here on: the launcher (including its libc and TLS) goes
// away. All code/data references must be relative to this object or State.
#include "image.h"
#include <asm/prctl.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#ifndef MADV_GUARD_INSTALL
#define MADV_GUARD_INSTALL 102
#endif

namespace nos {
namespace {
long raw(long nr, Word a=0, Word b=0, Word c=0, Word d=0, Word e=0, Word f=0) {
    register Word r10 asm("r10") = d, r8 asm("r8") = e, r9 asm("r9") = f;
    asm volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return nr;
}
void print(const char* msg) {
    Word n = 0;
    while (msg[n]) ++n;
    raw(SYS_write, 2, Word(msg), n);
}
[[noreturn]] void fail(const char* msg, long rc, const char* detail = nullptr) {
    print("mcj-nos: restore: ");
    print(msg);
    if (detail) {
        print(" (");
        print(detail);
        print(")");
    }
    char number[24];
    char* p = number + sizeof number;
    *--p = 0; *--p = '\n';
    Word n = -rc;
    do { *--p = '0' + n % 10; n /= 10; } while (n);
    *--p = ' ';
    print(p);
    raw(SYS_exit_group, 42);
    __builtin_unreachable();
}
void ok(long rc, const char* name) {
    if (rc < 0) fail(name, rc);
}
void clear(Word addr, Word bytes) {
    asm volatile("rep stosb" : "+D"(addr), "+c"(bytes) : "a"(0) : "memory");
}
void remap(Word from, Word to, Word size) {
    ok(raw(SYS_mremap, from, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, to), "mremap");
}
void layout(State* s) {
    auto& im = s->image;
    for (int i = 0; i < s->old_count; ++i) {
        auto& m = s->old[i];
        if (m.kind == Vsyscall) continue;
        if (m.kind >= Vvar) {
            remap(m.start, Word(s->bounce[m.kind - Vvar]), m.size);
        } else if (m.start + m.size <= Word(s) || m.start >= s->island_end) {
            ok(raw(SYS_munmap, m.start, m.size), "munmap");
        }
    }
    for (int i = 0; i < im.h.maps; ++i) {
        const auto& m = im.maps[i];
        if (m.kind == Vsyscall) continue;
        if (m.kind >= Vvar) {
            remap(Word(s->bounce[m.kind - Vvar]), m.start, m.size);
            continue;
        }
        int flags = MAP_FIXED | (m.shared ? MAP_SHARED : MAP_PRIVATE);
        if (m.kind == Stack) flags |= MAP_STACK | MAP_GROWSDOWN;
        int fd = -1;
        if (m.file < 0) flags |= MAP_ANONYMOUS;
        else fd = im.files[m.file].fd;
        int prot = (m.shared || m.prot == PROT_NONE) ? m.prot : PROT_READ | PROT_WRITE;
        ok(raw(SYS_mmap, m.start, m.size, prot, flags, fd, m.offset), "mmap");
    }
}

constexpr long Flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                       CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
using Entry = void (*)(State*, int);
// A child's stack has no caller frame. Stay in assembly through the call to
// its nonreturning C++ entry, passing the two arguments in preserved registers.
void spawn(State* s, int index, Entry entry, Word tid, Word tls, Word clear_tid) {
    Word top = Word(s->stacks[index]) + StackSize;
    register Word ctid asm("r10") = clear_tid, fs asm("r8") = tls;
    register State* state asm("r12") = s;
    register long slot asm("r13") = index;
    long result = SYS_clone;
    asm volatile("syscall; test %%rax, %%rax; jnz 1f; "
                 "mov %%r12, %%rdi; mov %%r13, %%rsi; call *%%rbx; ud2; 1:"
                 : "+a"(result) : "D"(Flags), "S"(top), "d"(tid), "r"(ctid),
                   "r"(fs), "r"(state), "r"(slot), "b"(entry) : "rcx", "r11", "memory", "cc");
    ok(result, "clone");
}
// v3 runs can span hundreds of MiB of contiguous heap. Distribute bounded
// chunks rather than whole runs so even one large region uses all workers.
void load(State* s) {
    constexpr Word Chunk = 1 << 20;
    const auto& im = s->image;
    Word index = __atomic_fetch_add(&s->next_chunk, 1, __ATOMIC_RELAXED);
    Word base = 0;
    for (int i = 0; i < im.h.runs; ++i) {
        const Run& r = im.runs[i];
        if (r.offset == Guard) continue;
        Word limit = base + (r.size + Chunk - 1) / Chunk;
        while (index < limit) {
            Word off = (index - base) * Chunk;
            Word end = off + Chunk < r.size ? off + Chunk : r.size;
            if (r.offset == Zero) {
                clear(r.addr + off, end - off);
            } else {
                while (off < end) {
                    long n = raw(SYS_pread64, s->pages, r.addr + off, end - off, r.offset + off);
                    if (n <= 0) fail("pread", n);
                    off += n;
                }
            }
            index = __atomic_fetch_add(&s->next_chunk, 1, __ATOMIC_RELAXED);
        }
        base = limit;
    }
}
void worker(State* s, int) {
    load(s);
    raw(SYS_exit, 0);
    __builtin_unreachable();
}
void pages(State* s) {
    // The launcher is the fourth worker. CLONE_CHILD_CLEARTID clears and
    // wakes a shared futex on exit, before closing the FD or changing VMAs.
    for (int i = 1; i < Workers; ++i) {
        Word tid = Word(&s->workers[i]);
        spawn(s, MaxThreads + i, worker, tid, 0, tid);
    }
    load(s);
    for (int i = 1; i < Workers; ++i)
        while (int tid = __atomic_load_n(&s->workers[i], __ATOMIC_ACQUIRE))
            raw(SYS_futex, Word(&s->workers[i]), FUTEX_WAIT, tid);
    ok(raw(SYS_close, s->pages), "close pages");
    const auto& im = s->image;
    for (int i = 0; i < im.h.maps; ++i) {
        const auto& m = im.maps[i];
        if (m.kind < Vvar && !m.shared && m.prot != PROT_NONE && m.prot != (PROT_READ | PROT_WRITE))
            ok(raw(SYS_mprotect, m.start, m.size, m.prot), "mprotect");
    }
    for (int i = 0; i < im.h.runs; ++i) {
        const auto& r = im.runs[i];
        if (r.offset == Guard)
            ok(raw(SYS_madvise, r.addr, r.size, MADV_GUARD_INSTALL), "guard");
    }
}

[[noreturn]] void resume(State* s, int index) {
    auto& t = s->image.threads[index];
    if (!index) {
        ok(raw(SYS_arch_prctl, ARCH_SET_FS, t.regs.fs_base), "set FS");
        long id = raw(SYS_set_tid_address, t.clear_tid);
        ok(id, "set_tid_address");
        *reinterpret_cast<int*>(t.regs.fs_base + TidOffset) = id;
    }
    ok(raw(SYS_arch_prctl, ARCH_SET_GS, t.regs.gs_base), "set GS");
    ok(raw(SYS_prctl, PR_SET_NAME, Word(t.name)), "thread name");
    if (t.robust) ok(raw(SYS_set_robust_list, t.robust, t.robust_size), "robust list");
    auto& q = t.rseq;
    if (q.rseq_abi_pointer) {
        clear(q.rseq_abi_pointer, q.rseq_abi_size);
        *reinterpret_cast<int*>(q.rseq_abi_pointer + 4) = -1;
        ok(raw(SYS_rseq, q.rseq_abi_pointer, q.rseq_abi_size, q.flags, q.signature), "rseq");
    }
    // No application code can run until every pthread has its new TID.
    int count = s->image.h.threads;
    if (__atomic_add_fetch(&s->barrier, 1, __ATOMIC_ACQ_REL) == count)
        raw(SYS_futex, Word(&s->barrier), FUTEX_WAKE_PRIVATE, count);
    else for (;;) {
        int seen = __atomic_load_n(&s->barrier, __ATOMIC_ACQUIRE);
        if (seen == count) break;
        raw(SYS_futex, Word(&s->barrier), FUTEX_WAIT_PRIVATE, seen);
    }
    // This atomically installs the saved altstack and sigmask, too.
    asm volatile("mov %0, %%rsp; syscall; ud2" :: "r"(&t.context), "a"(SYS_rt_sigreturn) : "memory");
    __builtin_unreachable();
}
} // namespace

extern "C" void nos_restore(State* s) {
    auto& im = s->image;
    auto& h = im.h;
    layout(s);
    pages(s);
    for (int i = 0; i < h.files; ++i) {
        auto& f = im.files[i];
        if (f.target >= 0) ok(raw(SYS_dup3, f.fd, f.target, f.flags & O_CLOEXEC), "dup3");
        raw(SYS_close, f.fd);
    }
    ok(raw(SYS_close_range, Word(static_cast<unsigned int>(s->temp_base)), Word(~0U), 0), "close_range");
    ok(raw(SYS_prlimit64, 0, RLIMIT_NOFILE, Word(s->guest_nofile), 0), "prlimit64");
    for (int sig = 1; sig <= 64; ++sig) if (sig != SIGKILL && sig != SIGSTOP)
        ok(raw(SYS_rt_sigaction, sig, Word(h.handlers[sig]), 0, 8), "sigaction");
    ok(raw(SYS_prctl, PR_SET_MM, PR_SET_MM_MAP, Word(&h.mm), sizeof h.mm), "PR_SET_MM_MAP");
    const char* cwd = s->cwd[0] ? s->cwd : h.cwd;
    if (long rc = raw(SYS_chdir, Word(cwd)); rc < 0) fail("chdir", rc, cwd);
    raw(SYS_umask, h.mask);
    for (int i = 1; i < h.threads; ++i) {
        auto& t = im.threads[i];
        spawn(s, i, resume, t.regs.fs_base + TidOffset, t.regs.fs_base, t.clear_tid);
    }
    resume(s, 0);
}
} // namespace nos
