// Checkpoint only a cooperative child we launched, never an arbitrary PID.
#include "host.h"
#include <chrono>
#include <elf.h>
#include <linux/futex.h>
#include <sstream>
#include <sys/prctl.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <vector>

namespace nos {
namespace {
int add_file(Image& im, const string& path, bool mapping) {
    if (mapping) for (int i = 0; i < im.h.files; ++i)
        if (im.files[i].target < 0 && path == im.files[i].path) return i;
    require(im.h.files < MaxFiles, "too many files");
    int i = im.h.files++;
    im.files[i] = describe(path);
    im.files[i].target = -1;
    return i;
}
} // namespace

int maps(int pid, Map* out, Image* image) {
    std::ifstream in(proc(pid) + "maps");
    int n = 0;
    for (string s; getline(in, s);) {
        require(n < MaxMaps, "too many mappings");
        auto& m = out[n++];
        Word end, ino;
        unsigned major, minor;
        char p[5];
        int pos = 0;
        require(sscanf(s.c_str(), "%lx-%lx %4s %lx %x:%x %lu %n", &m.start, &end, p,
                       &m.offset, &major, &minor, &ino, &pos) == 7, "bad maps line");
        m.size = end - m.start;
        m.prot = (p[0]=='r' ? PROT_READ : 0) | (p[1]=='w' ? PROT_WRITE : 0) |
                 (p[2]=='x' ? PROT_EXEC : 0);
        m.shared = p[3]=='s';
        m.file = -1;
        string path = s.substr(pos);
        m.kind = path == "[stack]" ? Stack : path == "[vvar]" ? Vvar :
                 path == "[vvar_vclock]" ? Clock : path == "[vdso]" ? Vdso :
                 path == "[vsyscall]" ? Vsyscall : Normal;
        if (!image || m.kind != Normal) continue;
        if (ino && path.starts_with('/')) {
            m.file = add_file(*image, path, true);
            auto& f = image->files[m.file];
            require(f.ino == ino && f.dev == makedev(major, minor) && !path.starts_with("/dev/"), "unsupported mapped file: " + path);
        } else {
            require(!ino && (path.empty() || path == "[heap]" || path.starts_with("[anon:")),
                    "unsupported mapping: " + s);
        }
        require(!m.shared || (m.prot == PROT_READ && m.file >= 0),
                "unsupported shared mapping (use -XX:-UsePerfData): " + s);
    }
    require(n && in.eof(), "cannot read maps");
    return n;
}

namespace {
void descriptors(int pid, Image& im) {
    string root = proc(pid);
    for (auto& e : fs::directory_iterator(root + "fd")) {
        string name = e.path().filename();
        int num = stoi(name);
        if (num < 3) continue;
        require(num < 1020, "unsupported high descriptor: " + name);
        string path = fs::read_symlink(e.path());
        auto& f = im.files[add_file(im, path, false)];
        struct stat st;
        check(stat(e.path().c_str(), &st), path);
        require(st.st_ino == f.ino && st.st_dev == f.dev, "replaced descriptor: " + path);
        string info = root + "fdinfo/" + name;
        f.offset = stoul(line(info, "pos:").substr(4));
        f.flags = stoi(line(info, "flags:").substr(6), nullptr, 8);
        f.target = num;
        // Linux reports O_LARGEFILE even though glibc defines it as 0 on LP64.
        constexpr int allowed = O_ACCMODE | O_CLOEXEC | O_APPEND | O_NONBLOCK | 0100000;
        require(!(f.flags & ~allowed), "unsupported open flags: " + path);
    }
}

void memory(int pid, Word addr, void* data, size_t size, bool write = false) {
    iovec local{data, size}, remote{reinterpret_cast<void*>(addr), size};
    long n = write ? process_vm_writev(pid, &local, 1, &remote, 1, 0) :
                     process_vm_readv(pid, &local, 1, &remote, 1, 0);
    if (n != long(size)) {
        check(n, "child memory at " + to_string(addr));
        throw std::runtime_error("short child memory transfer");
    }
}
template<typename T> T peek(int pid, Word addr) {
    T value;
    memory(pid, addr, &value, sizeof value);
    return value;
}

void dump_pages(int pid, Image& im, int fd) {
    int pm = check(open((proc(pid) + "pagemap").c_str(), O_RDONLY), "open pagemap");
    static Word entries[65536];
    static char data[256 * Page];
    static const char zero[Page]{};
    auto add = [&](Word addr, Word off) {
        if (im.h.runs) {
            Run& last = im.runs[im.h.runs - 1];
            Word next = last.offset >= Guard ? last.offset : last.offset + last.size;
            if (last.addr + last.size == addr && next == off && last.size < sizeof data) {
                last.size += Page;
                return;
            }
        }
        require(im.h.runs < MaxRuns, "too many page runs");
        im.runs[im.h.runs++] = {addr, Page, off};
    };
    for (int i = 0; i < im.h.maps; ++i) {
        const auto& m = im.maps[i];
        if (m.kind >= Vvar || m.shared) continue;
        // Clean file pages come from the validated file. Private COW pages
        // must override it even when zero. Absent anonymous pages stay lazy.
        auto needed = [&](Word bits) {
            if (bits & (1UL << 58)) return false; // guard also sets swap bit
            if (bits & (1UL << 62)) return true;
            return (bits >> 63) && !(m.file >= 0 && (bits & (1UL << 61)));
        };
        for (Word a = m.start; a < m.start + m.size;) {
            Word n = std::min(std::size(entries), (m.start + m.size - a) / Page);
            long bytes = n * sizeof(Word);
            require(check(pread(pm, entries, bytes, a / Page * sizeof(Word)), "pagemap") == bytes,
                    "short pagemap read");
            for (Word j = 0; j < n;) {
                Word addr = a + j * Page;
                if (!needed(entries[j])) {
                    if (entries[j] & (1UL << 58)) add(addr, Guard);
                    ++j;
                    continue;
                }
                Word k = j + 1;
                while (k < n && k-j < sizeof data / Page && needed(entries[k])) ++k;
                require(m.prot & PROT_READ, "unreadable private pages");
                memory(pid, addr, data, (k-j) * Page);
                Word used = 0;
                for (Word b = 0; j < k; ++j, b += Page) {
                    bool empty = !memcmp(data+b, zero, Page);
                    // Anonymous zero pages are implicit in a fresh mapping.
                    if (!empty || m.file >= 0) add(a + j*Page, empty ? Zero : im.h.bytes + used);
                    if (!empty) {
                        if (used != b) memcpy(data+used, data+b, Page);
                        used += Page;
                    }
                }
                put(fd, data, used);
                im.h.bytes += used;
            }
            a += n * Page;
        }
    }
    close(pm);
}

void stopped(int tid, int signal) {
    int st;
    check(waitpid(tid, &st, __WALL), "wait for thread");
    require(WIFSTOPPED(st) && WSTOPSIG(st) == signal, "unexpected thread stop: " + to_string(st));
}

// One syscall instruction at the parked PC, with output in a saved word
// range below the red zone. The child is never continued after dumping.
long query(int tid, const user_regs_struct& saved, long nr, Word a=0, Word b=0,
           Word c=0, Word d=0) {
    auto r = saved;
    r.rax = nr;
    r.orig_rax = -1;
    r.rip -= 2;
    r.rdi = a; r.rsi = b; r.rdx = c; r.r10 = d;
    check(ptrace(PTRACE_SETREGS, tid, 0, &r), "setregs");
    check(ptrace(PTRACE_SINGLESTEP, tid, 0, 0), "single step");
    stopped(tid, SIGTRAP);
    check(ptrace(PTRACE_GETREGS, tid, 0, &r), "getregs");
    require(r.rip == saved.rip && long(r.rax) >= 0,
            "kernel query " + to_string(nr) + " returned " + to_string(long(r.rax)));
    return r.rax;
}

void thread(int pid, int tid, Thread& t, Header& h, bool stop) {
    copy(t.name, line(proc(tid) + "comm"));
    auto& r = t.regs;
    check(ptrace(PTRACE_GETREGS, tid, 0, &r), "getregs");
    require(peek<uint16_t>(pid, r.rip - 2) == 0x050f, string(t.name) + " not parked at syscall");
    if (r.orig_rax == SYS_rt_sigtimedwait && !stop) {
        require(!h.siginfo && r.rsi && r.r10 == 8 && !r.rdx &&
                peek<Word>(pid, r.rdi) == 1UL << (Notify - 1), "unexpected signal wait");
        h.siginfo = r.rsi;
        r.rax = Notify;
    } else if (stop && tid == pid) {
        require(r.orig_rax == SYS_tgkill && r.rdx == SIGSTOP && !r.rax, "expected raise(SIGSTOP)");
    } else {
        int op = r.rsi & FUTEX_CMD_MASK;
        require(r.orig_rax == SYS_futex && (op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET) &&
                long(r.rax) <= -512 && long(r.rax) >= -516,
                string(t.name) + " unsupported syscall " + to_string(long(r.orig_rax)) +
                " return " + to_string(long(r.rax)));
    }
    auto& uc = t.context;
    check(ptrace(PTRACE_GETSIGMASK, tid, 8, &uc.uc_sigmask), "sigmask");
    iovec xs{t.xstate, MaxXstate};
    check(ptrace(PTRACE_GETREGSET, tid, NT_X86_XSTATE, &xs), "XSTATE");
    require(xs.iov_len == h.host.xsize, "XSTATE length mismatch");
    check(ptrace(PTRACE_GET_RSEQ_CONFIGURATION, tid, sizeof t.rseq, &t.rseq), "rseq");
    check(syscall(SYS_get_robust_list, tid, &t.robust, &t.robust_size), "get_robust_list");
    if (t.robust) {
        auto list = peek<robust_list_head>(pid, t.robust);
        require(Word(list.list.next) == t.robust && !list.list_op_pending, "held robust mutex");
    }
    Word buf = (r.rsp - 512) & ~15UL, backup[4];
    memory(pid, buf, backup, sizeof backup);
    query(tid, r, SYS_sigaltstack, 0, buf);
    uc.uc_stack = peek<stack_t>(pid, buf);
    query(tid, r, SYS_prctl, PR_GET_TID_ADDRESS, buf);
    // glibc 2.43: the kernel clear-on-exit futex can be separate from
    // pthread::tid. Preserve the actual futex, patch only the TID field.
    t.clear_tid = peek<Word>(pid, buf);
    require(t.clear_tid && peek<int>(pid, r.fs_base + TidOffset) == tid,
            string(t.name) + " glibc pthread TID mismatch (expected FS+720; clear offset " +
            to_string(long(t.clear_tid - r.fs_base)) + ", FS+720 value " +
            to_string(peek<int>(pid, r.fs_base + TidOffset)) + ", tid " + to_string(tid) + ")");
    if (tid == pid) {
        h.mm.brk = query(tid, r, SYS_brk);
        for (int s = 1; s <= 64; ++s) {
            query(tid, r, SYS_rt_sigaction, s, 0, buf, 8);
            memory(pid, buf, h.handlers[s], sizeof backup);
        }
    }
    memory(pid, buf, backup, sizeof backup, true);
    if (r.orig_rax == SYS_futex) {
        r.rax = r.orig_rax;
        r.rip -= 2;
    }
}

void process(int pid, Header& h) {
    string root = proc(pid);
    copy(h.cwd, fs::read_symlink(root + "cwd").string());
    h.mask = stoul(line(root + "status", "Umask:").substr(6), nullptr, 8);
    string stat = line(root + "stat");
    std::istringstream in(stat.substr(stat.rfind(')') + 2));
    Word v[52]{};
    for (int i = 3; i <= 51; ++i) {
        string item;
        in >> item;
        if (i >= 26) v[i] = stoul(item);
    }
    auto& m = h.mm;
    m.start_code = v[26]; m.end_code = v[27]; m.start_stack = v[28];
    m.start_data = v[45]; m.end_data = v[46]; m.start_brk = v[47];
    m.arg_start = v[48]; m.arg_end = v[49]; m.env_start = v[50]; m.env_end = v[51];
    m.exe_fd = -1;
}
std::vector<int> tasks(int pid) {
    std::vector<int> ids;
    for (auto& e : fs::directory_iterator(proc(pid) + "task")) ids.push_back(std::stoi(e.path().filename().string()));
    std::sort(ids.begin(), ids.end());
    return ids;
}
bool ready(int pid) {
    for (int tid : tasks(pid)) {
        string name;
        getline(std::ifstream(proc(tid) + "comm"), name);
        if (tid != pid && name != "VM Thread") continue;
        int nr;
        Word set;
        if (std::ifstream(proc(tid) + "syscall") >> nr >> std::hex >> set && nr == SYS_rt_sigtimedwait &&
            peek<Word>(pid, set) == 1UL << (Notify - 1)) return true;
    }
    return false;
}
struct Child {
    int pid;
    ~Child() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        while (waitpid(-1, nullptr, __WALL) != -1 || errno == EINTR) {}
    }
};
} // namespace

void capture(const Options& opt, Image& im, int pages) {
    Child child{int(check(fork(), "fork"))};
    int p = child.pid;
    if (!p) {
        if (syscall(SYS_close_range, 3, ~0u, 0)) _exit(125);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || (opt.stop && ptrace(PTRACE_TRACEME))) _exit(125);
        execvp(opt.cmd[0], opt.cmd);
        perror(opt.cmd[0]);
        _exit(127);
    }
    using namespace std::chrono;
    auto start = steady_clock::now();
    bool exec = false;
    for (;;) {
        int st;
        if (check(waitpid(p, &st, WNOHANG), "wait for checkpoint")) {
            if (!WIFSTOPPED(st)) {
                child.pid = 0;
                throw std::runtime_error("child exited before checkpoint: status " + to_string(st));
            }
            if (opt.stop && exec && WSTOPSIG(st) == SIGSTOP) break;
            require(opt.stop && !exec && WSTOPSIG(st) == SIGTRAP, "unexpected child signal");
            exec = true;
            check(ptrace(PTRACE_CONT, p, 0, 0), "continue");
        } else if (!opt.stop && ready(p)) break;
        require(steady_clock::now() - start < milliseconds(opt.timeout), "checkpoint timed out");
        usleep(10000);
    }
    auto ids = tasks(p);
    require(!ids.empty() && ids.size() <= MaxThreads, "unsupported thread count");
    auto leader = std::find(ids.begin(), ids.end(), p);
    require(leader != ids.end(), "missing leader");
    int first = opt.stop ? p : -1;
    for (int t : ids) if (t != first) {
        check(ptrace(PTRACE_SEIZE, t, 0, PTRACE_O_EXITKILL), "seize");
        check(ptrace(PTRACE_INTERRUPT, t, 0, 0), "interrupt");
    }
    for (int t : ids) if (t != first) stopped(t, SIGTRAP);
    require(ids == tasks(p), "thread list changed during freeze");
    std::iter_swap(ids.begin(), leader);
    process(p, im.h);
    for (int t : ids) thread(p, t, im.threads[im.h.threads++], im.h, opt.stop);
    require(opt.stop || im.h.siginfo, "missing CRaC wait");
    descriptors(p, im);
    im.h.maps = maps(p, im.maps, &im);
    dump_pages(p, im, pages);
}
} // namespace nos
