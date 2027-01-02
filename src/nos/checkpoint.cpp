// Checkpoint only a cooperative child we launched, never an arbitrary PID.
#include "host.h"
#include <chrono>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <elf.h>
#include <linux/futex.h>
#include <sstream>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unordered_map>
#include <vector>

namespace nos {
namespace {
int add_file(Image& im, const string& path, bool mapping,
             std::unordered_map<std::string_view, int>* index = nullptr) {
    if (mapping) {
        if (index) {
            auto it = index->find(path);
            if (it != index->end()) return it->second;
        } else {
            for (int i = 0; i < im.h.files; ++i)
                if ((im.files[i].target < 0 || (im.files[i].flags & O_ACCMODE) == O_RDONLY) &&
                    path == im.files[i].path)
                    return i;
        }
    }
    require(im.h.files < MaxFiles, "too many files");
    int i = im.h.files++;
    im.files[i] = describe(path);
    im.files[i].target = -1;
    if (index) index->emplace(im.files[i].path, i);
    return i;
}
} // namespace

int maps(int pid, Map* out, Image* image) {
    std::unordered_map<std::string_view, int> file_index;
    if (image) {
        file_index.reserve(size_t(image->h.files) + 256);
        for (int i = 0; i < image->h.files; ++i) {
            const auto& f = image->files[i];
            if (!f.path[0]) continue;
            if (f.target < 0 || (f.flags & O_ACCMODE) == O_RDONLY) {
                file_index.emplace(f.path, i);
            }
        }
    }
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
            m.file = add_file(*image, path, true, &file_index);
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
// OpenJDK NIO holds one end of an AF_UNIX socketpair with its peer
// immediately closed, for FileDispatcherImpl.preClose. This is a permanent
// EOF source, not a live connection. Reject anything else.
void check_eof(int pid, int fd) {
    int process = check(syscall(SYS_pidfd_open, pid, 0), "pidfd_open");
    int s = check(syscall(SYS_pidfd_getfd, process, fd, 0), "pidfd_getfd");
    close(process);
    sockaddr addr{};
    socklen_t n = sizeof addr;
    int type = 0, bytes = -1;
    socklen_t len = sizeof type;
    ucred peer{};
    socklen_t size = sizeof peer;
    pollfd p{s, POLLIN, 0};
    require(!getsockname(s, &addr, &n) && addr.sa_family == AF_UNIX && n == sizeof(sa_family_t) &&
            !getsockopt(s, SOL_SOCKET, SO_TYPE, &type, &len) && type == SOCK_STREAM &&
            !getsockopt(s, SOL_SOCKET, SO_PEERCRED, &peer, &size) && peer.pid == pid &&
            peer.uid == getuid() && peer.gid == getgid() && poll(&p, 1, 0) == 1 &&
            (p.revents & POLLHUP) && !ioctl(s, FIONREAD, &bytes) && !bytes,
            "unsupported live socket");
    close(s);
}
void descriptors(int pid, Image& im) {
    string root = proc(pid);
    for (auto& e : fs::directory_iterator(root + "fd")) {
        string name = e.path().filename();
        int num = stoi(name);
        if (num < 3) continue;
        require(num < MaxFd, "unsupported high descriptor: " + name);
        string path = fs::read_symlink(e.path());
        if (path.starts_with("socket:[")) {
            check_eof(pid, num);
            require(im.h.files < MaxFiles, "too many files");
            auto& f = im.files[im.h.files++];
            f.target = num;
            f.flags = stoi(line(root + "fdinfo/" + name, "flags:").substr(6), nullptr, 8);
            require((f.flags & ~O_CLOEXEC) == O_RDWR, "unsupported NIO EOF fd flags");
            continue; // empty path indicates a verified EOF source
        }
        auto& f = im.files[add_file(im, path, false)];
        struct stat st;
        check(stat(e.path().c_str(), &st), path);
        require(st.st_ino == f.ino && st.st_dev == f.dev, "replaced descriptor: " + path);
        string info = root + "fdinfo/" + name;
        f.offset = stoul(line(info, "pos:").substr(4));
        f.flags = stoi(line(info, "flags:").substr(6), nullptr, 8);
        f.target = num;
        // Linux reports O_LARGEFILE even though glibc defines it as 0 on LP64, and
        // mcj-nos restore reopens descriptors with O_NOFOLLOW (reported in fdinfo).
        constexpr int allowed = O_ACCMODE | O_CLOEXEC | O_APPEND | O_NONBLOCK | O_NOFOLLOW | 0100000;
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
    // pages.bin has no header or byte-sized records. It starts at offset 0,
    // and both the packed write cursor and the run cursor advance by Page.
    // Never coalesce across VMAs: permissions can differ at their boundary.
    int first_run = 0;
    auto add = [&](Word addr, Word off) {
        if (im.h.runs > first_run) {
            Run& last = im.runs[im.h.runs - 1];
            Word next = last.offset >= Guard ? last.offset : last.offset + last.size;
            if (last.addr + last.size == addr && next == off) {
                last.size += Page;
                return;
            }
        }
        require(im.h.runs < MaxRuns, "too many page runs");
        require(off >= Guard || off % Page == 0, "unaligned checkpoint run");
        im.runs[im.h.runs++] = {addr, Page, off};
    };
    for (int i = 0; i < im.h.maps; ++i) {
        const auto& m = im.maps[i];
        if (m.kind >= Vvar || m.shared) continue;
        first_run = im.h.runs;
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
                    if (entries[j] & (1UL << 58)) {
                        add(addr, Guard);
                        ++im.h.guard_pages;
                    }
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
                    if (empty) im.h.zero_bytes += Page;
                    else {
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

bool sleep_call(long nr) {
    return nr == SYS_nanosleep || nr == SYS_clock_nanosleep || nr == SYS_rt_sigtimedwait;
}

void thread(int pid, int tid, Thread& t, Header& h, int& readers) {
    copy(t.name, line(proc(tid) + "comm"));
    auto& r = t.regs;
    check(ptrace(PTRACE_GETREGS, tid, 0, &r), "getregs");
    require(peek<uint16_t>(pid, r.rip - 2) == 0x050f, string(t.name) + " not parked at syscall");
    const long result = long(r.rax);
    const bool restart = result == -512 || result == -513 || result == -514 || result == -516;
    if (r.orig_rax == SYS_read) {
        ++readers;
        require(!r.rdi && r.rdx && restart && readers == 1,
                "expected one restartable read on stdin");
    } else {
        int op = r.rsi & FUTEX_CMD_MASK;
        bool futex = r.orig_rax == SYS_futex && (op == FUTEX_WAIT || op == FUTEX_WAIT_BITSET);
        require((futex && restart) || (sleep_call(r.orig_rax) && (restart || result == -EINTR)),
                string(t.name) + " unsupported syscall " + to_string(long(r.orig_rax)) +
                " return " + to_string(result));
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
    // Replay the interrupted instruction. In particular, read(0, ...) uses
    // the restore caller's stdin, never the checkpoint pipe.
    r.rax = r.orig_rax;
    r.rip -= 2;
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
    rlimit nofile{};
    check(prlimit(pid, RLIMIT_NOFILE, nullptr, &nofile), "prlimit(RLIMIT_NOFILE)");
    h.handlers[0][0] = nofile.rlim_cur;
    h.handlers[0][1] = nofile.rlim_max;
}
std::vector<int> tasks(int pid) {
    std::vector<int> ids;
    for (auto& e : fs::directory_iterator(proc(pid) + "task")) ids.push_back(std::stoi(e.path().filename().string()));
    std::sort(ids.begin(), ids.end());
    return ids;
}
// A warmed JVM can still have active compiler and GC threads. Check for
// quiescence before seizing, then validate again from the stopped registers.
bool parked(int pid) {
    int readers = 0;
    for (int tid : tasks(pid)) {
        int nr;
        Word fd;
        std::ifstream in(proc(tid) + "syscall");
        if (!(in >> nr >> std::hex >> fd)) return false;
        if (nr == SYS_read && fd == 0) ++readers;
        else if (nr != SYS_futex && !sleep_call(nr)) return false;
    }
    return readers == 1;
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
    using namespace std::chrono;
    string stdin_data;
    if (!opt.stdin_file.empty()) {
        int fd = check(open(opt.stdin_file.c_str(), O_RDONLY | O_CLOEXEC), opt.stdin_file);
        char buf[16384];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n > 0) stdin_data.append(buf, static_cast<size_t>(n));
            else if (n == 0) break;
            else if (errno != EINTR) {
                int err = errno;
                close(fd);
                errno = err;
                check(-1, opt.stdin_file);
            }
        }
        close(fd);
    }
    std::vector<string> forbid;
    for (const auto& raw_p : opt.forbid_prefixes) {
        std::error_code ec;
        fs::path cp = fs::weakly_canonical(raw_p, ec);
        string s = ec ? fs::path(raw_p).lexically_normal().string() : cp.string();
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        if (!s.empty()) forbid.push_back(std::move(s));
    }
    auto is_forbidden = [&](const string& path) -> bool {
        for (const auto& pre : forbid) {
            if (pre == "/") return true;
            if (path == pre || (path.size() > pre.size() &&
                                path.compare(0, pre.size(), pre) == 0 &&
                                path[pre.size()] == '/')) {
                return true;
            }
        }
        return false;
    };

    // Default to C.UTF-8 so checkpoints stay UTF-8 without pinning a host's
    // mutable /usr/lib/locale/locale-archive in meta.bin. On glibc, setting a
    // non-empty LOCPATH when unpacked C.utf8 exists skips probing locale-archive
    // altogether. Build argv/envp before fork so the child does no allocation.
    string lc_all = "LC_ALL=C.UTF-8";
    string locpath = "LOCPATH=/usr/lib/locale";
    std::vector<char*> child_env;
    if (!opt.keep_locale) {
        std::error_code ec;
        bool use_locpath = fs::is_directory("/usr/lib/locale/C.utf8", ec) ||
                           fs::is_directory("/usr/lib/locale/C.UTF-8", ec);
        bool has_locpath = false;
        if (environ) {
            for (char** e = environ; *e; ++e) {
                std::string_view sv(*e);
                if (sv.starts_with("LC_ALL=")) continue;
                if (use_locpath && sv.starts_with("LOCPATH=")) {
                    if (sv.size() == 8 || has_locpath) continue;
                    has_locpath = true;
                }
                child_env.push_back(*e);
            }
        }
        child_env.push_back(lc_all.data());
        if (use_locpath && !has_locpath) child_env.push_back(locpath.data());
        child_env.push_back(nullptr);
    }

    int input[2];
    check(pipe2(input, O_CLOEXEC), "checkpoint stdin pipe");
    Child child{int(check(fork(), "fork"))};
    int p = child.pid;
    if (!p) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || dup2(input[0], STDIN_FILENO) < 0 ||
            fcntl(STDIN_FILENO, F_SETFD, 0) || syscall(SYS_close_range, 3, ~0u, 0)) _exit(125);
        if (!child_env.empty()) environ = child_env.data();
        execvp(opt.cmd[0], opt.cmd);
        perror(opt.cmd[0]);
        _exit(127);
    }
    close(input[0]);
    struct FdGuard {
        int fd;
        void reset() { if (fd >= 0) { close(fd); fd = -1; } }
        ~FdGuard() { reset(); }
    } stdin_writer{input[1]};

    size_t stdin_off = 0;
    bool stdin_broken = false;
    if (!stdin_data.empty()) {
        check(fcntl(stdin_writer.fd, F_SETFL, O_NONBLOCK), "nonblock stdin pipe");
        signal(SIGPIPE, SIG_IGN);
    }

    auto deadline = steady_clock::now() + milliseconds(opt.timeout);
    auto settle = steady_clock::time_point::max();
    for (;;) {
        while (!stdin_broken && stdin_off < stdin_data.size()) {
            ssize_t w = write(stdin_writer.fd, stdin_data.data() + stdin_off,
                              stdin_data.size() - stdin_off);
            if (w > 0) {
                stdin_off += static_cast<size_t>(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                stdin_broken = true;
                break;
            }
        }
        int st;
        if (check(waitpid(p, &st, WNOHANG), "wait for checkpoint")) {
            child.pid = 0;
            throw std::runtime_error("child exited before checkpoint: status " + to_string(st));
        }
        auto now = steady_clock::now();
        require(now < deadline, "checkpoint timed out");
        if (settle == steady_clock::time_point::max() && fs::is_regular_file(opt.marker)) {
            require(stdin_off == stdin_data.size(), "ready marker appeared before stdin payload was consumed");
            settle = now + milliseconds(50);
        }
        if (now >= settle) {
            if (parked(p)) break;
            require(now - settle < seconds(2), "expected one blocked read(0) and idle threads");
        }
        if (!stdin_broken && stdin_off < stdin_data.size()) {
            pollfd pfd{stdin_writer.fd, POLLOUT, 0};
            poll(&pfd, 1, 10);
        } else {
            usleep(10000);
        }
    }
    auto ids = tasks(p);
    require(!ids.empty() && ids.size() <= MaxThreads, "unsupported thread count");
    auto leader = std::find(ids.begin(), ids.end(), p);
    require(leader != ids.end(), "missing leader");
    for (int t : ids) {
        check(ptrace(PTRACE_SEIZE, t, 0, PTRACE_O_EXITKILL), "seize");
        check(ptrace(PTRACE_INTERRUPT, t, 0, 0), "interrupt");
    }
    for (int t : ids) stopped(t, SIGTRAP);
    require(ids == tasks(p), "thread list changed during freeze");
    std::iter_swap(ids.begin(), leader);
    process(p, im.h);
    int readers = 0;
    for (int t : ids) thread(p, t, im.threads[im.h.threads++], im.h, readers);
    require(readers == 1, "missing stdin wait");
    stdin_writer.reset();
    descriptors(p, im);
    im.h.maps = maps(p, im.maps, &im);
    if (!forbid.empty()) {
        require(!is_forbidden(im.h.cwd), string("forbidden mutable cwd in checkpoint: ") + im.h.cwd);
        for (int i = 0; i < im.h.files; ++i) {
            if (im.files[i].path[0] && is_forbidden(im.files[i].path)) {
                throw std::runtime_error(string("forbidden mutable file in checkpoint: ") + im.files[i].path);
            }
        }
    }
    dump_pages(p, im, pages);
}
} // namespace nos
