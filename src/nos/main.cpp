// mcj-nos ("New Old Stock" / N2O) — local cooperative checkpoints.
#include "host.h"
#include "pool.h"
#include <cpuid.h>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <sys/auxv.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/rseq.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>

namespace nos {
File describe(const string& path, int fd) {
    require(path.starts_with('/'), "unsupported descriptor: " + path);
    struct stat st;
    check(fd < 0 ? stat(path.c_str(), &st) : fstat(fd, &st), path);
    require(S_ISREG(st.st_mode) || (S_ISCHR(st.st_mode) &&
            (path == "/dev/null" || path == "/dev/random" || path == "/dev/urandom")),
            "unsupported file: " + path);
    File f{};
    copy(f.path, path);
    f.dev = st.st_dev; f.ino = st.st_ino; f.size = st.st_size;
    f.seconds = st.st_mtim.tv_sec; f.nanos = st.st_mtim.tv_nsec;
    return f;
}
namespace {
constexpr char Magic[] = "MCJNOS\0\3";
static_assert(sizeof(Header) == 6504, "Header layout must stay v3-compatible");
static_assert(sizeof(File) == 4160, "File layout must stay v3-compatible");
static_assert(offsetof(Header, maps) == 200, "Header::maps offset must stay v3-compatible");
static_assert(offsetof(Header, cwd) == 220, "Header::cwd offset must stay v3-compatible");
static_assert(sizeof(State) % Page == 0, "State must be page-aligned for blob placement");
static_assert(sizeof(rlimit) == sizeof(State::guest_nofile), "rlimit64 ABI mismatch");
constexpr Word Seed = 14695981039346656037UL;
Word hash(const void* data, size_t size, Word h = Seed) {
    auto p = static_cast<const unsigned char*>(data);
    while (size--) h = (h ^ *p++) * 1099511628211UL;
    return h;
}
Word key(const string& path) {
    if (path.empty()) return 0;
    int fd = check(open(path.c_str(), O_RDONLY | O_CLOEXEC), path);
    Word h = Seed;
    char buf[16384];
    while (long n = check(read(fd, buf, sizeof buf), path)) h = hash(buf, n, h);
    close(fd);
    return h;
}
Machine machine() {
    Machine m{};
    utsname u;
    check(uname(&u), "uname");
    copy(m.release, u.release);
    copy(m.boot_id, line("/proc/sys/kernel/random/boot_id"));
    m.page = getauxval(AT_PAGESZ);
    require(m.page == Page, "requires 4K pages");
    unsigned a, b, c, d;
    require(__get_cpuid(1, &a, &b, &c, &d) && (c & bit_OSXSAVE), "XSAVE required");
    asm("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    m.xfeatures = Word(d) << 32 | a;
    __cpuid_count(13, 0, a, b, c, d);
    require(b >= 576 && b <= MaxXstate && b % 8 == 0, "unsupported XSTATE size");
    m.xsize = b;
    string cpu = line("/proc/cpuinfo", "model name") + line("/proc/cpuinfo", "flags");
    m.cpu = hash(cpu.data(), cpu.size());
    static Map current[MaxMaps];
    int n = maps(getpid(), current);
    for (int i = 0; i < n; ++i) if (current[i].kind == Vdso)
        m.vdso = hash(reinterpret_cast<void*>(current[i].start), current[i].size);
    require(m.vdso, "missing vDSO");
    return m;
}

void metadata(int fd, Image& im, bool save) {
    Word sum = Seed;
    auto block = [&](void* buf, Word size) {
        if (save) put(fd, buf, size);
        else require(check(read(fd, buf, size), "read image") == long(size), "short metadata");
        sum = hash(buf, size, sum);
    };
    Header& h = im.h;
    block(&h, sizeof h);
    require(!memcmp(h.magic, Magic, sizeof h.magic), "bad image signature");
    require(h.threads > 0 && h.threads <= MaxThreads && h.files >= 0 && h.files <= MaxFiles &&
            h.maps > 0 && h.maps <= MaxMaps && h.runs > 0 && h.runs <= MaxRuns, "bad image sizes");
    block(im.files, h.files * sizeof(File));
    block(im.maps, h.maps * sizeof(Map));
    block(im.runs, h.runs * sizeof(Run));
    block(im.threads, h.threads * sizeof(Thread));
    if (save) put(fd, &sum, sizeof sum);
    else {
        Word expected;
        require(read(fd, &expected, sizeof expected) == sizeof expected && expected == sum,
                "corrupt image metadata");
    }
}
void validate_runs(const Image& im, int pages);
void checkpoint(const Options& opt) {
    static Image image;
    auto& h = image.h;
    memcpy(h.magic, Magic, sizeof h.magic);
    h.host = machine();
    h.key = key(opt.key);
    string temp = opt.dir + ".tmp.XXXXXX";
    require(mkdtemp(temp.data()), "cannot create temporary image: " + temp);
    try {
        check(chmod(temp.c_str(), 0700), "image mode");
        constexpr int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
        int pages = check(open((temp+"/pages.bin").c_str(), flags, 0600), "pages.bin");
        check(fchmod(pages, 0600), "pages mode");
        capture(opt, image, pages);
        validate_runs(image, pages);
        check(close(pages), "close pages");
        int meta = check(open((temp+"/meta.bin").c_str(), flags, 0600), "meta.bin");
        check(fchmod(meta, 0600), "metadata mode");
        metadata(meta, image, true);
        check(close(meta), "close metadata");
        check(renameat2(AT_FDCWD, temp.c_str(), AT_FDCWD, opt.dir.c_str(), RENAME_NOREPLACE),
              "publish image");
        fprintf(stderr, "mcj-nos: saved %d threads, %d mappings, %lu bytes "
                        "(%lu zero bytes skipped, %lu guard pages)\n",
                h.threads, h.maps, h.bytes, h.zero_bytes, h.guard_pages);
    } catch (...) {
        fs::remove_all(temp);
        throw;
    }
}

int pin(int fd, int min) {
    int high = check(fcntl(fd, F_DUPFD_CLOEXEC, min), "reserve temporary fd");
    close(fd);
    return high;
}
int image_fd(int dir, const char* name) {
    int fd = check(openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC), name);
    struct stat st;
    check(fstat(fd, &st), name);
    require(S_ISREG(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 0777) == 0600,
            "image files must be private (0600)");
    return fd;
}
void files(State& s, int temp_base) {
    auto& im = s.image;
    // Pin each checked inode at >= temp_base (strictly above max_guest_fd).
    for (int i = 0; i < im.h.files; ++i) {
        auto& f = im.files[i];
        if (!f.path[0]) {
            int pair[2];
            check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), "NIO EOF fd");
            close(pair[1]);
            f.fd = pin(pair[0], temp_base);
            continue;
        }
        require(memchr(f.path, 0, sizeof f.path), "bad image file path");
        int fd = open(f.path, f.flags | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            int err = errno;
            throw std::runtime_error(string("stale backing file: ") + f.path +
                                     " (" + strerror(err) + ")");
        }
        File now = describe(f.path, fd);
        if (f.dev != now.dev || f.ino != now.ino || f.seconds != now.seconds ||
            f.nanos != now.nanos || f.size != now.size) {
            string why;
            auto add = [&](const char* what) {
                if (!why.empty()) why += '/';
                why += what;
            };
            if (f.dev != now.dev) add("dev");
            if (f.ino != now.ino) add("inode");
            if (f.size != now.size) add("size");
            if (f.seconds != now.seconds || f.nanos != now.nanos) add("mtime");
            close(fd);
            throw std::runtime_error(string("stale backing file: ") + f.path +
                                     " (" + why + " changed)");
        }
        if (f.target >= 0) require(lseek(fd, f.offset, SEEK_SET) == off_t(f.offset), "bad file offset");
        f.fd = pin(fd, temp_base);
    }
}
void frame(Thread& t, Word len) {
    const auto& r = t.regs;
    auto& uc = t.context;
    uc.uc_flags = 7; // UC_FP_XSTATE | UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS
    auto& g = uc.uc_mcontext.gregs;
    g[REG_R8] = r.r8; g[REG_R9] = r.r9; g[REG_R10] = r.r10; g[REG_R11] = r.r11;
    g[REG_R12] = r.r12; g[REG_R13] = r.r13; g[REG_R14] = r.r14; g[REG_R15] = r.r15;
    g[REG_RDI] = r.rdi; g[REG_RSI] = r.rsi; g[REG_RBP] = r.rbp; g[REG_RBX] = r.rbx;
    g[REG_RDX] = r.rdx; g[REG_RAX] = r.rax; g[REG_RCX] = r.rcx; g[REG_RSP] = r.rsp;
    g[REG_RIP] = r.rip; g[REG_EFL] = r.eflags;
    g[REG_CSGSFS] = r.cs | (r.gs << 16) | (r.fs << 32) | (r.ss << 48);
    uc.uc_mcontext.fpregs = reinterpret_cast<fpregset_t>(t.xstate);
    _fpx_sw_bytes sw{};
    memcpy(&sw.xstate_bv, t.xstate + 464, 8); // NT_X86_XSTATE's enabled features
    sw.magic1 = FP_XSTATE_MAGIC1;
    sw.extended_size = len + 4;
    sw.xstate_size = len;
    memcpy(t.xstate + 464, &sw, sizeof sw);
    uint32_t end = FP_XSTATE_MAGIC2;
    memcpy(t.xstate + len, &end, 4);
}

// Find a scratch island free in *both* layouts. MAP_FIXED_NOREPLACE is the
// final check, including anything recently allocated by the C++ launcher.
State* island(const Image& im, Word size) {
    for (Word a = 0x1000000000UL; a < 0x500000000000UL; a += size) {
        bool free = true;
        for (int i = 0; i < im.h.maps; ++i) {
            const Map& m = im.maps[i];
            if (m.start < a + size && a < m.start + m.size) { free = false; break; }
        }
        if (!free) continue;
        void* ptr = mmap(reinterpret_cast<void*>(a), size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (Word(ptr) == a) return static_cast<State*>(ptr);
        require(ptr == MAP_FAILED && errno == EEXIST, "cannot map scratch island");
    }
    throw std::runtime_error("no disjoint scratch island");
}
// Validate once before the launcher is unmapped. Eagerly copying bytes into
// writable memory must still honor the backing filesystem's noexec policy.
void validate_runs(const Image& im, int pages) {
    struct statvfs fs;
    check(fstatvfs(pages, &fs), "pages.bin filesystem");
    int run = 0;
    for (int i = 0; i < im.h.maps; ++i) {
        const auto& m = im.maps[i];
        if (m.kind >= Vvar || m.shared) continue;
        Word start = m.start;
        const Word end = m.start + m.size;
        while (run < im.h.runs && im.runs[run].addr < end) {
            const Run& r = im.runs[run++];
            require(r.addr >= start && r.size && r.size <= end - r.addr, "invalid image run");
            require(r.offset == Guard || (m.prot & PROT_READ), "unreadable image run");
            if (r.offset < Guard)
                require(r.offset <= im.h.bytes && r.size <= im.h.bytes - r.offset,
                        "image run outside pages.bin");
            require(!(m.prot & PROT_EXEC) || !(fs.f_flag & ST_NOEXEC),
                    "executable image pages on a noexec filesystem");
            start = r.addr + r.size;
        }
    }
    require(run == im.h.runs, "unmapped image run");
}
string resolve_cwd(const Options& opt) {
    if (opt.inherit_cwd) {
        char buf[sizeof(Header::cwd)];
        if (!getcwd(buf, sizeof buf)) {
            int err = errno;
            if (err == ERANGE)
                throw std::runtime_error("--inherit-cwd: current working directory exceeds maximum length");
            throw std::runtime_error(string("getcwd: ") + strerror(err));
        }
        require(buf[0] == '/', "invalid current working directory");
        return buf;
    }
    if (!opt.has_cwd) return {};
    require(!opt.cwd.empty(), "--cwd path must not be empty");
    require(opt.cwd.size() < sizeof(Header::cwd), "--cwd path exceeds maximum length");
    const string label = "--cwd " + opt.cwd;
    std::unique_ptr<char, decltype(&free)> real(realpath(opt.cwd.c_str(), nullptr), free);
    if (!real) check(-1, label);
    string dir(real.get());
    require(dir.size() < sizeof(Header::cwd), "--cwd path exceeds maximum length");
    struct stat st;
    check(stat(dir.c_str(), &st), label);
    require(S_ISDIR(st.st_mode), label + ": Not a directory");
    check(access(dir.c_str(), X_OK), label);
    return dir;
}
void restore(const Options& opt) {
    string target_cwd = resolve_cwd(opt);
    check(syscall(SYS_close_range, 3, ~0u, 0), "close_range");
    rlimit limit;
    check(getrlimit(RLIMIT_NOFILE, &limit), "getrlimit");
    const Word orig_cur = limit.rlim_cur;
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < 16) {
        require(limit.rlim_max == RLIM_INFINITY || limit.rlim_max >= 16,
                "RLIMIT_NOFILE hard limit too low (need at least 16 fd slots)");
        rlimit bump{limit.rlim_max == RLIM_INFINITY ? 64 : std::min<Word>(limit.rlim_max, 64),
                    limit.rlim_max};
        check(setrlimit(RLIMIT_NOFILE, &bump), "setrlimit(RLIMIT_NOFILE)");
        limit = bump;
    }
    int dir = check(open(opt.dir.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), opt.dir);
    struct stat st;
    check(fstat(dir, &st), opt.dir);
    require(st.st_uid == getuid() && (st.st_mode & 0777) == 0700, "image directory must be private (0700)");
    int meta = image_fd(dir, "meta.bin"), pages = image_fd(dir, "pages.bin");
    close(dir);
    static Image saved;
    metadata(meta, saved, false);
    close(meta);
    const auto& h = saved.h;
    require(memchr(h.cwd, 0, sizeof h.cwd), "bad image cwd");
    Machine host = machine();
    require(!memcmp(&host, &h.host, sizeof host), "boot ID, kernel, vDSO, CPU or XSTATE mismatch");
    require(key(opt.key) == h.key, "image key mismatch");
    check(fstat(pages, &st), "pages.bin");
    require(Word(st.st_size) == h.bytes, "incorrect pages.bin length");
    validate_runs(saved, pages);

    int max_guest_fd = 2;
    std::vector<uint8_t> seen_targets;
    for (int i = 0; i < h.files; ++i) {
        int n = saved.files[i].target;
        if (n < 0) continue;
        require(n >= 3 && n < MaxFd, "invalid target descriptor");
        if (size_t(n) >= seen_targets.size()) seen_targets.resize(size_t(n) + 1, 0);
        require(!seen_targets[n], "duplicate target descriptor");
        seen_targets[n] = 1;
        max_guest_fd = std::max(max_guest_fd, n);
    }

    // Reserve all temporary restore FDs (pages.bin + opened backing files)
    // strictly above max_guest_fd so dup3 never collides with any guest FD.
    const int min_temp_base = std::max(5, max_guest_fd + 1);
    const Word min_nofile = Word(min_temp_base) + Word(h.files) + 1;
    const int pref_temp_base = std::max(1024, max_guest_fd + 16);
    const Word pref_nofile = std::max<Word>(Word(max_guest_fd) + 64,
                                            Word(pref_temp_base) + Word(h.files) + 16);
    const bool hard_inf = (limit.rlim_max == RLIM_INFINITY);
    if (!hard_inf && limit.rlim_max < min_nofile) {
        throw std::runtime_error("RLIMIT_NOFILE hard limit (" + to_string(limit.rlim_max) +
                                 ") too low; need at least " + to_string(min_nofile) +
                                 " fd slots (max guest fd " + to_string(max_guest_fd) +
                                 ", " + to_string(h.files) + " files)");
    }
    const bool use_pref = hard_inf || limit.rlim_max >= pref_nofile;
    const int temp_base = use_pref ? pref_temp_base : min_temp_base;
    const Word restore_nofile = use_pref
        ? pref_nofile
        : std::min<Word>(limit.rlim_max, std::max<Word>(min_nofile, Word(max_guest_fd) + 64));
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < restore_nofile) {
        rlimit raised{restore_nofile, limit.rlim_max};
        check(setrlimit(RLIMIT_NOFILE, &raised), "setrlimit(RLIMIT_NOFILE)");
        limit = raised;
    }

    // Restore saved guest soft RLIMIT_NOFILE (clamped to current hard limit,
    // and at least max_guest_fd + 1) after closing temporary restore FDs.
    const Word saved_cur = h.handlers[0][0];
    const Word min_guest_cur = Word(max_guest_fd) + 1;
    Word guest_cur = saved_cur ? saved_cur : orig_cur;
    if (guest_cur != RLIM_INFINITY && guest_cur < min_guest_cur) guest_cur = min_guest_cur;
    if (!hard_inf && (guest_cur == RLIM_INFINITY || guest_cur > limit.rlim_max)) {
        guest_cur = limit.rlim_max;
    }

    Word code_size = Word(nos_end) - Word(nos_begin);
    Word total = sizeof(State) + ((code_size + Page-1) & -Word(Page));
    State* s = island(saved, total);
    s->island_end = Word(s) + total;
    s->temp_base = temp_base;
    s->guest_nofile[0] = guest_cur;
    s->guest_nofile[1] = limit.rlim_max;
    // Copy only the validated, populated prefixes. The remainder of the
    // scratch island consumes no physical memory.
    s->image.h = h;
    memcpy(s->image.maps, saved.maps, h.maps * sizeof(Map));
    memcpy(s->image.files, saved.files, h.files * sizeof(File));
    memcpy(s->image.runs, saved.runs, h.runs * sizeof(Run));
    memcpy(s->image.threads, saved.threads, h.threads * sizeof(Thread));
    if (!target_cwd.empty()) copy(s->cwd, target_cwd);
    else s->cwd[0] = 0;
    s->pages = pin(pages, temp_base);
    files(*s, temp_base);
    for (int i = 0; i < h.threads; ++i) frame(s->image.threads[i], host.xsize);
    char* code = reinterpret_cast<char*>(s+1);
    memcpy(code, nos_begin, code_size);
    check(mprotect(code, code_size, PROT_READ | PROT_EXEC), "protect restorer");
    s->old_count = maps(getpid(), s->old);
    for (int i = 0; i < h.maps; ++i) {
        const auto& m = saved.maps[i];
        if (m.kind < Vvar || m.kind == Vsyscall) continue;
        bool found = false;
        for (int j = 0; j < s->old_count; ++j) {
            auto& old = s->old[j];
            if (old.kind == m.kind && old.size == m.size && m.size <= sizeof s->bounce[0]) found = true;
        }
        require(found, "incompatible vDSO layout");
    }
    Word all = ~0UL;
    check(syscall(SYS_rt_sigprocmask, SIG_SETMASK, &all, nullptr, 8), "block signals");
    // No kernel reference to libc's rseq area may survive its unmapping.
    if (__rseq_size) {
        auto area = static_cast<char*>(__builtin_thread_pointer()) + __rseq_offset;
        check(syscall(SYS_rseq, area, std::max(__rseq_size, 32u), RSEQ_FLAG_UNREGISTER,
                      RSEQ_SIG), "unregister launcher rseq");
    }
    auto entry = code + (Word(nos_restore) - Word(nos_begin));
    asm volatile("mov %0, %%rsp; call *%1; ud2" :: "r"(s->stacks[0]+StackSize),
                 "r"(entry), "D"(s) : "memory");
    __builtin_unreachable();
}
} // namespace
} // namespace nos

int main(int argc, char** argv) {
    using namespace nos;
    bool save = argc > 1 && !strcmp(argv[1], "checkpoint");
    bool load = argc > 1 && !strcmp(argv[1], "restore");
    bool pool = argc > 1 && !strcmp(argv[1], "pool");
    if (!pool && (argc < 3 || (!save && !load))) {
        fprintf(stderr, "usage: mcj-nos checkpoint DIR --wait-stdin READY_FILE [--stdin-file FILE] [--forbid-prefix DIR]... [--keep-locale] [--key-file FILE] [--timeout-ms N] -- CMD ...\n"
                        "       mcj-nos restore DIR [--key-file FILE] [--cwd DIR | --inherit-cwd]\n"
                        "       mcj-nos pool --help\n");
        return 2;
    }
    try {
        if (pool) return pool_main(argc, argv);
        Options opt;
        opt.dir = argv[2];
        for (int i = 3; i < argc; ++i) {
            string arg(argv[i]);
            if (arg == "--key-file" && i+1 < argc) opt.key = argv[++i];
            else if (load && arg == "--cwd" && i+1 < argc) {
                opt.cwd = argv[++i];
                require(!opt.cwd.empty(), "--cwd path must not be empty");
                require(opt.cwd.size() < sizeof(Header::cwd), "--cwd path exceeds maximum length");
                opt.has_cwd = true;
            } else if (load && arg.starts_with("--cwd=")) {
                opt.cwd = arg.substr(6);
                require(!opt.cwd.empty(), "--cwd path must not be empty");
                require(opt.cwd.size() < sizeof(Header::cwd), "--cwd path exceeds maximum length");
                opt.has_cwd = true;
            } else if (load && arg == "--inherit-cwd") {
                opt.inherit_cwd = true;
            }
            else if (save && arg == "--timeout-ms" && i+1 < argc) opt.timeout = std::stoi(argv[++i]);
            else if (save && arg == "--wait-stdin" && i+1 < argc) opt.marker = argv[++i];
            else if (save && arg == "--stdin-file" && i+1 < argc) opt.stdin_file = argv[++i];
            else if (save && arg == "--forbid-prefix" && i+1 < argc) {
                string p = argv[++i];
                require(!p.empty() && p[0] == '/', "--forbid-prefix must be an absolute path");
                opt.forbid_prefixes.push_back(std::move(p));
            }
            else if (save && arg == "--keep-locale") opt.keep_locale = true;
            else if (save && arg == "--" && i+1 < argc) { opt.cmd = argv+i+1; break; }
            else throw std::runtime_error("unknown or incomplete option: " + arg);
        }
        require(!(opt.has_cwd && opt.inherit_cwd), "cannot combine --cwd and --inherit-cwd");
        require(getuid() == geteuid() && getgid() == getegid(), "no set-id execution");
        if (save) {
            require(opt.cmd && opt.timeout > 0, "checkpoint requires a command and positive timeout");
            require(!opt.marker.empty() && !fs::exists(opt.marker),
                    "checkpoint requires --wait-stdin with an absent ready file");
            checkpoint(opt);
        } else restore(opt);
        return 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "mcj-nos: %s\n", e.what());
        return load ? Stale : 1;
    }
}
