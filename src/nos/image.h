#pragma once

#include <cstdint>
#include <linux/prctl.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/user.h>

// Local, trusted executable images only. No pointers into the launcher's heap
// are valid once we jump to the relocated blob. Persist the populated prefix
// of each table; runtime-only fields (fds, frame pointers) are set on restore.
namespace nos {
using Word = unsigned long;
constexpr int Page = 4096, TidOffset = 720;
constexpr int MaxThreads = 512, StackSize = 16384, Workers = 4;
constexpr int MaxXstate = 16384, MaxFiles = 16384, MaxMaps = 16384, MaxRuns = 262144;
constexpr int MaxFd = 1 << 20;
struct Machine {
    char release[80], boot_id[40];
    Word cpu, vdso, xfeatures, page, xsize;
};
struct Header {
    char magic[8];
    Machine host;
    Word key, bytes, zero_bytes, guard_pages;
    int maps, files, runs, threads;
    unsigned mask;
    char cwd[4096];
    prctl_mm_map mm;
    Word handlers[65][4]; // kernel sigaction 1..64; slot 0 stores guest RLIMIT_NOFILE {cur, max}
};
struct File {
    char path[4096]; // Empty only for a verified closed-peer NIO EOF socket.
    Word dev, ino, size, seconds, nanos, offset;
    int target, flags, fd;
};
enum Kind { Normal, Stack, Vvar, Clock, Vdso, Vsyscall };
struct Map {
    Word start, size, offset;
    Kind kind;
    int prot, file;
    bool shared;
};
constexpr Word Zero = ~0UL, Guard = ~1UL;
struct Run { Word addr, size, offset; };
struct Thread {
    user_regs_struct regs;
    Word clear_tid, robust, robust_size;
    __ptrace_rseq_configuration rseq;
    char name[16];
    // rt_sigreturn expects rsp to point just past a return address.
    Word pretcode;
    ucontext_t context;
    alignas(64) unsigned char xstate[MaxXstate + 4];
};
struct Image {
    Header h;
    File files[MaxFiles];
    Map maps[MaxMaps];
    Run runs[MaxRuns];
    Thread threads[MaxThreads];
};
struct State {
    Image image;
    Map old[MaxMaps];
    Word island_end, next_chunk;
    Word guest_nofile[2];
    int old_count, pages, temp_base, barrier, workers[Workers];
    char cwd[sizeof(Header::cwd)];
    alignas(Page) char bounce[3][16 * Page];
    alignas(16) char stacks[MaxThreads + Workers][StackSize];
};
extern "C" void nos_restore(State*);
extern "C" char nos_begin[], nos_end[];
} // namespace nos
