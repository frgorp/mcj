// Opt-in foreground pool. One poll loop owns every pipe, socket and child PID.
// No process is started until a fully framed request has been received.
#include "pool.h"
#include "host.h"

#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <climits>
#include <deque>
#include <list>
#include <string_view>
#include <poll.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

namespace nos {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr size_t MaxFrame = 64u << 20;
constexpr int Failed = 125;
constexpr char RunJob = 'R', Status = 'S', Shutdown = 'Q';

struct Config {
    string image, socket, key, executable;
    std::vector<const char*> exec_args;
    bool custom_socket = false, inherit_cwd = false, autostart = false;
    int workers = std::clamp<int>(sysconf(_SC_NPROCESSORS_ONLN) / 2, 1, 8);
    int max_jobs = 100, idle = 60, timeout = 300;
};
struct Fd {
    int fd = -1;
    explicit Fd(int n = -1) : fd(n) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    void reset(int n = -1) { if (fd >= 0) close(fd); fd = n; }
};

// The client may inherit nonblocking stdio from a build orchestrator. Only
// wait here for blocking operations; the server uses its central poll loop.
long blocking_io(int fd, short events, const char* label, auto operation) {
    for (;;) {
        long n = operation();
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno != EAGAIN) return check(-1, label);
        pollfd ready{fd, events, 0};
        int rc;
        do { rc = poll(&ready, 1, -1); } while (rc < 0 && errno == EINTR);
        check(rc, label);
    }
}
void write_all(int fd, const char* data, size_t len) {
    while (len) {
        auto n = blocking_io(fd, POLLOUT, "write", [&] { return write(fd, data, len); });
        require(n > 0, "short write");
        data += n;
        len -= n;
    }
}

void number(string& s, uint32_t n) {
    uint32_t be = htonl(n);
    s.append(reinterpret_cast<const char*>(&be), sizeof be);
}
uint32_t value(const char* p) {
    uint32_t be;
    std::memcpy(&be, p, sizeof be);
    return ntohl(be);
}
void field(string& s, const string& data) {
    number(s, data.size());
    s += data;
}
string reply(int code, const string& out, const string& err = {}) {
    string frame;
    number(frame, 8 + out.size() + err.size());
    number(frame, code);
    field(frame, out);
    frame += err;
    return frame;
}

// Grow incrementally, not by the length supplied by a peer. At most one
// frame is in flight per client and worker. Never read into the next frame.
struct Frame {
    string bytes;
    size_t sent = 0;
    bool done() const { return bytes.size() >= 4 && bytes.size() == size_t(4) + value(bytes.data()); }
    bool receive(int fd) {
        char buf[32768];
        size_t wanted = bytes.size() < 4 ? 4 : size_t(4) + value(bytes.data());
        ssize_t n = read(fd, buf, std::min(sizeof buf, wanted - bytes.size()));
        if (n <= 0) return n < 0 && (errno == EAGAIN || errno == EINTR);
        bytes.append(buf, n);
        return bytes.size() < 4 || value(bytes.data()) <= MaxFrame;
    }
    bool send_to(int fd) {
        ssize_t n = write(fd, bytes.data() + sent, bytes.size() - sent);
        if (n <= 0) return n < 0 && (errno == EAGAIN || errno == EINTR);
        sent += n;
        return true;
    }
    bool valid_reply() const {
        return bytes.size() >= 12 && value(bytes.data()+4) <= 255 &&
               value(bytes.data()+8) <= bytes.size() - 12;
    }
};

sockaddr_un address(const Config& cfg) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    require(cfg.socket.size() < sizeof addr.sun_path, "pool socket path too long; use --socket PATH");
    copy(addr.sun_path, cfg.socket);
    return addr;
}
struct stat private_dir(const string& path, int fd = -1) {
    struct stat st{};
    check(fd < 0 ? lstat(path.c_str(), &st) : fstat(fd, &st), path);
    require(S_ISDIR(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 0777) == 0700,
            path + " must be an owned private directory (0700)");
    return st;
}
bool same_user(int fd) {
    ucred peer{};
    socklen_t n = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) == 0 && peer.uid == getuid();
}

// Endpoints may share an owned private parent. Reject symlinks even when
// a same-named directory already exists in the shared temporary directory.
void ensure_private(const string& dir, bool create) {
    if (create && mkdir(dir.c_str(), 0700) < 0 && errno != EEXIST) check(-1, dir);
    struct stat st{};
    if (!create && lstat(dir.c_str(), &st) < 0 && errno == ENOENT) return;
    private_dir(dir);
}

string default_socket(const string& image, bool create) {
    string path = image + "/.pool/control.sock";
    if (path.size() < sizeof(sockaddr_un::sun_path)) return path;

    // Use a stable hash of the canonical image path, not a PID or the cwd.
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : image) hash = (hash ^ c) * 1099511628211ULL;
    const string suffix = "/" + to_string(hash) + "/control.sock";
    string base = "/tmp/mcj-nos-" + to_string(getuid());
    // A scrubbed build action and a login shell must reach the same pool.
    ensure_private(base, create);
    return base + suffix;
}

// Return false only when no listener is present. Never autostart on a
// permission, identity or protocol error, nor replay a request after a send.
bool connect_pool(const Config& cfg, Fd& fd) {
    auto addr = address(cfg);
    const string dir = fs::path(cfg.socket).parent_path();
    struct stat st{};
    if (lstat(dir.c_str(), &st) < 0 && errno == ENOENT) return false;
    private_dir(dir);
    if (lstat(cfg.socket.c_str(), &st) < 0) {
        if (errno == ENOENT) return false;
        check(-1, "stat pool socket");
    }
    require(S_ISSOCK(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 0777) == 0600,
            "invalid pool socket owner, type or mode");
    fd.reset(check(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket"));
    bool connected = blocking_io(fd.fd, POLLOUT, "connect pool", [&] {
        int rc = connect(fd.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        if (rc == 0 || errno == EISCONN) return 1;
        return errno == ECONNREFUSED || errno == ENOENT ? 0 : -1;
    });
    if (!connected) { fd.reset(); return false; }
    require(same_user(fd.fd), "pool is not owned by this user");
    return true;
}

constexpr char SocketBusy[] = "pool socket in use";

struct Endpoint {
    Fd lock, listener;
    string path, pidfile;
    ~Endpoint() { close_endpoint(); }
    void close_endpoint() {
        listener.reset();
        if (!path.empty()) unlink(path.c_str());
        if (!pidfile.empty()) unlink(pidfile.c_str());
        path.clear();
        pidfile.clear();
        // Keep the lock inode across restarts. Unlinking it could leave a
        // concurrent starter holding a lock on a different, unlinked inode.
        lock.reset();
    }
    void start(const Config& cfg) {
        auto addr = address(cfg);
        const fs::path endpoint(cfg.socket);
        const string dir = endpoint.parent_path();
        ensure_private(dir, true);
        Fd parent(check(open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC), dir));
        const auto opened = private_dir(dir, parent.fd);
        const string name = endpoint.filename().string() + ".lock";
        const string lock_path = cfg.socket + ".lock";
        lock.reset(check(openat(parent.fd, name.c_str(),
                                O_CREAT | O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600), lock_path));
        if (flock(lock.fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno == EWOULDBLOCK) throw std::runtime_error(string(SocketBusy) + ": " + cfg.socket);
            check(-1, "lock pool socket");
        }
        struct stat held{};
        check(fstat(lock.fd, &held), lock_path);
        require(S_ISREG(held.st_mode) && held.st_uid == getuid() && held.st_nlink == 1 &&
                (held.st_mode & 07777) == 0600 && held.st_size == 0, "invalid pool socket lock");
        auto current = private_dir(dir);
        require(opened.st_dev == current.st_dev && opened.st_ino == current.st_ino,
                "pool directory changed during startup");
        struct stat named{};
        check(lstat(lock_path.c_str(), &named), lock_path);
        require(held.st_dev == named.st_dev && held.st_ino == named.st_ino,
                "pool socket lock changed during startup");
        listener.reset(check(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), "socket"));
        struct stat st{};
        bool stale = !lstat(cfg.socket.c_str(), &st);
        if (stale) {
            require(S_ISSOCK(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 0777) == 0600,
                    "invalid stale pool socket");
            // The socket lock excludes other servers on this endpoint. A custom path
            // may also belong to an unrelated service; never displace it.
            Fd probe(check(socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), "socket"));
            require(connect(probe.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 &&
                    errno == ECONNREFUSED, "pool socket still in use");
            check(unlink(cfg.socket.c_str()), "unlink stale socket");
        }
        // Concurrent clients may observe the path between bind and listen.
        // Create it private from the outset, not only after chmod.
        umask(0177);
        check(bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), "bind pool");
        umask(0077);
        path = cfg.socket;
        check(chmod(path.c_str(), 0600), "pool socket mode");
        string pid = cfg.custom_socket ? path + ".pid" : dir + "/pid";
        if (!lstat(pid.c_str(), &st)) {
            require((stale || !cfg.custom_socket) && S_ISREG(st.st_mode) &&
                    st.st_uid == getuid() && st.st_nlink == 1 &&
                    st.st_size <= 12 && (st.st_mode & 0777) == 0600, "invalid pool pidfile");
            check(unlink(pid.c_str()), "unlink stale pidfile");
        }
        Fd file(check(open(pid.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600), pid));
        pidfile = pid;
        string text = to_string(getpid()) + "\n";
        write_all(file.fd, text.data(), text.size());
        check(listen(listener.fd, 256), "listen");
    }
};

struct Client {
    enum State { Opcode, Reading, Queued, Running, Reply, Done } state = Opcode;
    Fd socket;
    Frame frame;
    Clock::time_point deadline = Clock::now() + 10s;
    explicit Client(int fd) : socket(fd) {}
    void respond(string data) {
        frame = {std::move(data), 0};
        state = Reply;
        deadline = Clock::now() + 30s;
    }
    void error(const string& reason) {
        respond(reply(Failed, {}, "mcj-nos: " + reason + "\n"));
    }
};

struct Worker {
    static constexpr size_t MaxDiag = 16384;
    pid_t pid = -1;
    Fd input, output, error;
    bool direct = false;
    int served = 0;
    Client* job = nullptr;
    Frame response;
    string stderr_buf;
    Clock::time_point deadline;
    ~Worker() { stop(); }
    void drain_error() {
        if (error.fd < 0) return;
        char buf[4096];
        for (;;) {
            ssize_t n = read(error.fd, buf, sizeof buf);
            if (n > 0) {
                if (!direct && served == 0 && stderr_buf.size() < MaxDiag) {
                    size_t take = std::min(static_cast<size_t>(n), MaxDiag - stderr_buf.size());
                    stderr_buf.append(buf, take);
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                error.reset();
                break;
            }
        }
    }
    void stop(bool graceful = false) {
        input.reset();
        output.reset();
        error.reset();
        if (pid > 0) {
            // EOF lets cooperative tools release resources; never let an
            // unresponsive or crashed child wedge shutdown or recycling.
            if (graceful) {
                Fd child(syscall(SYS_pidfd_open, pid, 0));
                pollfd ended{child.fd, POLLIN, 0};
                if (child.fd >= 0) {
                    auto end = Clock::now() + 100ms;
                    while (auto ms = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count()) {
                        if (ms < 0 || poll(&ended, 1, ms) >= 0 || errno != EINTR) break;
                    }
                }
            }
            pid_t done;
            do { done = waitpid(pid, nullptr, WNOHANG); } while (done < 0 && errno == EINTR);
            if (!done) {
                kill(pid, SIGKILL);
                while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
            pid = -1;
        }
    }
    void fail(const string& reason, bool reap_status = false, string* stale_out = nullptr) {
        pid_t saved_pid = pid;
        input.reset();
        output.reset();
        bool check_stale = reap_status && !direct && served == 0 && response.bytes.empty() && pid > 0;
        int status = 0;
        bool exited = false;
        if (check_stale) {
            // Wait briefly for restore to finish exiting and flush its diagnostic line.
            drain_error();
            Fd child(syscall(SYS_pidfd_open, pid, 0));
            auto end = Clock::now() + 500ms;
            for (;;) {
                if (!exited) {
                    pid_t done;
                    do { done = waitpid(pid, &status, WNOHANG); } while (done < 0 && errno == EINTR);
                    if (done == pid) { exited = true; pid = -1; }
                }
                drain_error();
                if (exited && error.fd < 0) break;
                auto ms = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
                if (ms <= 0) break;
                pollfd pfds[2] = {
                    {exited || child.fd < 0 ? -1 : child.fd, POLLIN, 0},
                    {error.fd, POLLIN, 0},
                };
                int wait_ms = (exited || child.fd >= 0) ? static_cast<int>(std::min<int64_t>(ms, 500))
                                                        : static_cast<int>(std::min<int64_t>(ms, 10));
                int rc = poll(pfds, 2, wait_ms);
                if (rc < 0 && errno != EINTR) break;
            }
        }
        stop();
        bool has_nos_diag = stderr_buf.starts_with("mcj-nos: ") ||
                            stderr_buf.find("\nmcj-nos: ") != string::npos;
        if (check_stale && exited && WIFEXITED(status) && WEXITSTATUS(status) == Stale &&
            has_nos_diag) {
            string diag = stderr_buf;
            if (!diag.empty() && diag.back() != '\n') diag.push_back('\n');
            if (stale_out) *stale_out = diag;
            if (job) job->respond(reply(Stale, {}, diag));
            job = nullptr;
            return;
        }
        if (job) job->error("worker " + to_string(saved_pid) + " " + reason);
        job = nullptr;
    }
    void start(const Config& cfg) {
        direct = !cfg.executable.empty();
        stderr_buf.clear();
        int stream[2];
        check(pipe2(stream, O_CLOEXEC), "worker stdin");
        Fd in(stream[0]); input.reset(stream[1]);
        check(pipe2(stream, O_CLOEXEC), "worker stdout");
        Fd out(stream[1]); output.reset(stream[0]);
        Fd err_write;
        if (!direct) {
            check(pipe2(stream, O_CLOEXEC), "worker stderr");
            err_write.reset(stream[1]);
            error.reset(stream[0]);
            check(fcntl(error.fd, F_SETFL, O_NONBLOCK), "nonblocking worker stderr");
        }
        check(fcntl(input.fd, F_SETFL, O_NONBLOCK), "nonblocking worker stdin");
        check(fcntl(output.fd, F_SETFL, O_NONBLOCK), "nonblocking worker stdout");
        pid_t parent = getpid();
        pid = check(fork(), "start worker");
        if (pid != 0) return;
        // A worker is dedicated to this server. Never retain client sockets
        // or another worker's pipes across exec, even if the server crashes.
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
            dup2(in.fd, STDIN_FILENO) < 0 || dup2(out.fd, STDOUT_FILENO) < 0 ||
            fcntl(STDIN_FILENO, F_SETFD, 0) < 0 || fcntl(STDOUT_FILENO, F_SETFD, 0) < 0 ||
            (!direct && (dup2(err_write.fd, STDERR_FILENO) < 0 ||
                         fcntl(STDERR_FILENO, F_SETFD, 0) < 0)))
            _exit(Failed);
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGPIPE, SIG_DFL);
        if (direct) {
            // Direct workers already inherit the supervisor's cwd. Close
            // inherited orchestrator descriptors as restore would do.
            if (syscall(SYS_close_range, 3, ~0u, 0)) _exit(Failed);
            execv(cfg.executable.c_str(), const_cast<char* const*>(cfg.exec_args.data()));
            _exit(Failed);
        }
        const char* args[7] = {"mcj-nos", "restore", cfg.image.c_str()};
        int n = 3;
        if (!cfg.key.empty()) { args[n++] = "--key-file"; args[n++] = cfg.key.c_str(); }
        if (cfg.inherit_cwd) args[n++] = "--inherit-cwd";
        execv("/proc/self/exe", const_cast<char* const*>(args));
        _exit(Failed);
    }
};

class Pool {
    const Config& cfg;
    Endpoint endpoint;
    Fd signals;
    Clock::time_point started = Clock::now(), last_use = started;
    std::list<Client> clients;
    std::deque<Client*> queue;
    std::list<Worker> workers;
    uint64_t jobs = 0;
    bool draining = false;
    string stale_diag;
    Fd shutdown_client;

    string status() const {
        auto threads = [](pid_t pid) -> size_t {
            std::ifstream in(proc(pid) + "status");
            for (string text; std::getline(in, text);) {
                if (text.starts_with("Threads:")) return std::strtoul(text.c_str() + 8, nullptr, 10);
            }
            return 0; // worker exited while sampling
        };
        size_t active = 0, kib = 0, total_threads = threads(getpid());
        for (const auto& w : workers) {
            if (w.job) ++active;
            total_threads += threads(w.pid);
            size_t pages, rss;
            if (std::ifstream(proc(w.pid) + "statm") >> pages >> rss) kib += rss * (Page / 1024);
        }
        return "pid=" + to_string(getpid()) + " workers=" + to_string(workers.size()) +
               " active=" + to_string(active) + " idle=" + to_string(workers.size() - active) +
               " max_workers=" + to_string(cfg.workers) + " jobs=" + to_string(jobs) +
               " queued=" + to_string(queue.size()) + " rss_kib=" + to_string(kib) +
               " threads=" + to_string(total_threads) + " uptime_s=" + to_string((Clock::now() - started) / 1s) + "\n";
    }
    void mark_stale(const string& diag) {
        if (stale_diag.empty()) stale_diag = diag;
        if (!draining) {
            draining = true;
            if (endpoint.listener.fd >= 0) {
                // Accept already-connected clients (bounded against floods) so they get 42 instead of ECONNRESET.
                for (int accepted = 0; accepted < 512; ++accepted) {
                    int fd = accept4(endpoint.listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (fd < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (same_user(fd) && clients.size() < 512) clients.emplace_back(fd);
                    else close(fd);
                }
                endpoint.listener.reset();
            }
        }
        while (!queue.empty()) {
            Client* q = queue.front();
            queue.pop_front();
            q->respond(reply(Stale, {}, stale_diag));
        }
    }
    void fail_worker(Worker& w, const string& reason, bool reap_status = false) {
        string stale;
        w.fail(reason, reap_status, &stale);
        if (!stale.empty()) mark_stale(stale);
    }
    void schedule() {
        if (!stale_diag.empty()) {
            mark_stale(stale_diag);
            return;
        }
        while (!queue.empty()) {
            auto slot = std::find_if(workers.begin(), workers.end(), [](const Worker& w) { return !w.job; });
            if (slot == workers.end()) {
                if (workers.size() >= size_t(cfg.workers)) break;
                slot = workers.emplace(workers.end());
            }
            auto* job = queue.front();
            queue.pop_front();
            slot->job = job;
            job->state = Client::Running;
            slot->deadline = Clock::now() + std::chrono::seconds(cfg.timeout);
            if (slot->pid < 0) {
                try { slot->start(cfg); }
                catch (const std::exception& e) { slot->fail(e.what()); workers.erase(slot); }
            }
        }
    }
    void handle(Client& c) {
        if (c.state == Client::Reply) {
            if (!c.frame.send_to(c.socket.fd) || c.frame.sent == c.frame.bytes.size()) c.state = Client::Done;
        } else if (c.state == Client::Opcode) {
            char op;
            ssize_t n = read(c.socket.fd, &op, 1);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
            if (n != 1) { c.state = Client::Done; return; }
            if (op == RunJob) c.state = Client::Reading;
            else if (op == Status) c.respond(reply(0, status()));
            else if (op == Shutdown && shutdown_client.fd < 0) {
                draining = true;
                endpoint.listener.reset();
                shutdown_client.reset(c.socket.fd);
                c.socket.fd = -1;
                c.state = Client::Done;
            } else c.error("invalid pool operation");
        } else if (c.state == Client::Reading) {
            if (!c.frame.receive(c.socket.fd)) c.state = Client::Done;
            else if (c.frame.done()) {
                if (!stale_diag.empty()) {
                    c.respond(reply(Stale, {}, stale_diag));
                } else {
                    c.state = Client::Queued;
                    queue.push_back(&c);
                    last_use = Clock::now();
                }
            }
        }
    }
    void transfer(Worker& w) {
        Client* c = w.job;
        if (!c) { w.stop(); return; } // idle child exited or wrote unsolicited data
        auto& req = c->frame;
        if (req.sent < req.bytes.size()) {
            if (!req.send_to(w.input.fd)) fail_worker(w, "failed writing request", true);
            return;
        }
        if (!w.response.receive(w.output.fd)) { fail_worker(w, "exited or sent a malformed reply", true); return; }
        if (!w.response.done()) return;
        if (!w.response.valid_reply()) { fail_worker(w, "invalid response frame", false); return; }
        c->respond(std::move(w.response.bytes));
        w.response = {};
        ++jobs;
        w.job = nullptr;
        if (++w.served == 1) {
            w.stderr_buf.clear();
            w.stderr_buf.shrink_to_fit();
        }
        if (w.served == cfg.max_jobs || !stale_diag.empty()) w.stop(true);
        last_use = Clock::now();
    }
public:
    explicit Pool(const Config& options) : cfg(options) {}
    void serve(Fd* ready = nullptr) {
        umask(0077);
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        check(sigprocmask(SIG_BLOCK, &mask, nullptr), "block pool signals");
        // A shell may have ignored SIGINT in a background job. Consume it
        // through signalfd, and always own our children until waitpid().
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        signals.reset(check(signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC), "signalfd"));
        endpoint.start(cfg);
        if (ready) {
            write_all(ready->fd, "1", 1); // bind, chmod, pidfile and listen succeeded
            ready->reset();
        }
        auto accept_at = Clock::time_point::min();
        bool interrupted = false;
        for (;;) {
            schedule();
            auto now = Clock::now();
            auto idle_end = last_use + std::chrono::seconds(cfg.idle);
            if (clients.empty() && (draining || now >= idle_end)) break;
            std::vector<pollfd> fds;
            auto watch = [&](int fd, short events) { fds.push_back({fd, events, 0}); };
            watch(signals.fd, POLLIN);
            watch(now < accept_at ? -1 : endpoint.listener.fd, POLLIN);
            auto deadline = clients.empty() ? idle_end : now + 30s;
            if (now < accept_at) deadline = std::min(deadline, accept_at);
            for (auto& c : clients) {
                if (c.state == Client::Opcode || c.state == Client::Reading || c.state == Client::Reply) {
                    deadline = std::min(deadline, c.deadline);
                    watch(c.socket.fd, c.state == Client::Reply ? POLLOUT : POLLIN);
                } else watch(-1, 0);
            }
            for (auto& w : workers) {
                bool writing = w.job && w.job->frame.sent < w.job->frame.bytes.size();
                watch(writing ? w.input.fd : w.output.fd, writing ? POLLOUT : POLLIN);
                watch(w.error.fd, POLLIN);
                if (w.job) deadline = std::min(deadline, w.deadline);
            }
            auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            if (poll(fds.data(), fds.size(), std::clamp<long>(ms, 0, INT_MAX)) < 0) {
                if (errno == EINTR) continue;
                check(-1, "poll pool");
            }
            now = Clock::now();
            if (fds[0].revents) { interrupted = true; break; } // SIGTERM or SIGINT
            size_t i = 2;
            for (auto& c : clients) {
                auto& event = fds[i++];
                if (event.fd >= 0 && now >= c.deadline) c.state = Client::Done;
                else if (event.revents) handle(c);
            }
            for (auto& w : workers) {
                short io_revents = fds[i++].revents;
                short err_revents = fds[i++].revents;
                if (err_revents) w.drain_error();
                if (io_revents) transfer(w);
                if (w.job && now >= w.deadline) fail_worker(w, "job timed out", false);
            }
            workers.remove_if([](auto& w) { return w.pid < 0; });
            clients.remove_if([](auto& c) { return c.state == Client::Done; });
            if (!draining && fds[1].revents) {
                int fd = accept4(endpoint.listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (fd >= 0) {
                    if (same_user(fd) && clients.size() < 512) clients.emplace_back(fd);
                    else close(fd);
                } else if (errno == EMFILE || errno == ENFILE) {
                    // Keep servicing active jobs while descriptors are scarce.
                    accept_at = now + 100ms;
                } else if (errno != EINTR && errno != EAGAIN && errno != ECONNABORTED && errno != EPROTO) {
                    check(-1, "accept client");
                }
            }
        }
        // Start all EOF shutdowns together; waitpid every child before ack.
        for (auto& w : workers) w.input.reset();
        for (auto& w : workers) w.stop(!w.job);
        endpoint.close_endpoint();
        if (shutdown_client.fd >= 0) {
            auto ack = interrupted ? reply(Failed, {}, "mcj-nos: shutdown interrupted\n") : reply(0, {});
            while (send(shutdown_client.fd, ack.data(), ack.size(), MSG_NOSIGNAL) < 0 && errno == EINTR) {}
        }
    }
};

// Share one monotonic deadline across startup lock contention and readiness.
int startup_ms(Clock::time_point deadline) {
    auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
    require(ms > 0, "pool startup timed out");
    return static_cast<int>(ms);
}

// A single fork is sufficient: setsid detaches the server, it never opens a
// terminal, and the client waits for an explicit success byte or diagnostic.
void daemonize(const Config& cfg, Clock::time_point deadline) {
    int pipe[2];
    check(pipe2(pipe, O_CLOEXEC), "readiness pipe");
    Fd reader(pipe[0]), writer(pipe[1]);
    pid_t pid = check(fork(), "start pool");
    if (!pid) {
        reader.reset();
        try {
            check(setsid(), "setsid");
            // Keep only fd 3 for startup. Do not retain an orchestrator's
            // pipes, directory locks, log files or jobserver descriptors.
            if (writer.fd != 3) {
                check(dup3(writer.fd, 3, O_CLOEXEC), "move readiness pipe");
                writer.reset(3);
            }
            check(syscall(SYS_close_range, 4, ~0u, 0), "close daemon descriptors");
            int devnull = check(open("/dev/null", O_RDWR), "open /dev/null");
            for (int n = 0; n <= 2; ++n) check(dup2(devnull, n), "redirect pool stdio");
            if (devnull > 2) close(devnull);
            Pool(cfg).serve(&writer);
            _exit(0);
        } catch (const std::exception& e) {
            if (writer.fd >= 0) {
                // A short startup error fits in one pipe write.
                string error = "!" + string(e.what()).substr(0, 1024);
                while (write(writer.fd, error.data(), error.size()) < 0 && errno == EINTR) {}
            }
            _exit(Failed);
        }
    }
    writer.reset();
    char message[1026];
    try {
        pollfd ready{reader.fd, POLLIN, 0};
        for (;;) {
            int rc = poll(&ready, 1, startup_ms(deadline));
            if (rc < 0 && errno == EINTR) continue;
            require(check(rc, "poll pool readiness") != 0, "pool startup timed out");
            ssize_t n = read(reader.fd, message, sizeof message);
            if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            check(n, "read pool readiness");
            if (n == 1 && message[0] == '1') return;
            throw std::runtime_error(n > 1 ? string(message + 1, n - 1) : "pool exited during startup");
        }
    } catch (...) {
        // Don't leave a stalled child or its inherited startup lock behind.
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        throw;
    }
}

int submit(const Config& cfg, char op, const string& body) {
    Fd socket_fd;
    if (!connect_pool(cfg, socket_fd)) {
        if (op == Shutdown) return 0;
        require(cfg.autostart, "no pool listening at " + cfg.socket);
        // Direct workers have no image metadata. Their startup lock lives in
        // the private state directory and is never unlinked under waiters.
        const bool direct = !cfg.executable.empty();
        const string lock = cfg.image + (direct ? "/lock" : "/meta.bin");
        int mode = direct ? O_CREAT | O_RDWR | O_NONBLOCK : O_RDONLY;
        Fd startup(check(open(lock.c_str(), mode | O_CLOEXEC | O_NOFOLLOW, 0600), lock));
        if (direct) {
            struct stat st{};
            check(fstat(startup.fd, &st), lock);
            require(S_ISREG(st.st_mode) && st.st_uid == getuid() && st.st_nlink == 1 &&
                    (st.st_mode & 0777) == 0600, "invalid pool startup lock");
        }
        const auto deadline = Clock::now() + 15s;
        while (flock(startup.fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno != EINTR && errno != EWOULDBLOCK) check(-1, "lock pool startup");
            int rc = poll(nullptr, 0, std::min(20, startup_ms(deadline)));
            if (rc < 0 && errno != EINTR) check(-1, "wait for pool startup");
        }
        int backoff_ms = 20;
        while (!connect_pool(cfg, socket_fd)) {
            try {
                daemonize(cfg, deadline);
            } catch (const std::runtime_error& e) {
                // A manual start or a draining pool may still hold this socket's lock.
                if (!std::string_view(e.what()).starts_with(SocketBusy)) throw;
                poll(nullptr, 0, std::min(backoff_ms, startup_ms(deadline)));
                backoff_ms = std::min(backoff_ms * 2, 200);
                continue;
            }
            if (socket_fd.fd >= 0 || connect_pool(cfg, socket_fd)) break;
            throw std::runtime_error("pool exited before accepting request");
        }
    }
    write_all(socket_fd.fd, &op, 1);
    if (op == RunJob) {
        string frame;
        field(frame, body);
        write_all(socket_fd.fd, frame.data(), frame.size());
    }
    Frame answer;
    while (!answer.done()) require(answer.receive(socket_fd.fd), "pool closed without a response");
    require(answer.valid_reply(), "invalid pool response");
    auto* data = answer.bytes.data();
    uint32_t n = value(data+8);
    write_all(1, data+12, n);
    write_all(2, data+12+n, answer.bytes.size()-12-n);
    return value(data+4);
}
} // namespace

int pool_main(int argc, char** argv) {
    if (argc < 4 || !std::strcmp(argv[2], "--help")) {
        std::fprintf(stderr, "usage: mcj-nos pool start IMAGE [--daemon] [pool options]\n"
                             "       mcj-nos pool run IMAGE [--autostart [pool options]] [--cwd DIR] [--env K=V]... [-- ARG...]\n"
                             "       mcj-nos pool --status|--shutdown IMAGE\n"
                             "       pool options: [-W N] [--max-jobs N] [--idle-timeout SEC] [--job-timeout SEC] [--key-file KEY] [--inherit-cwd]\n"
                             "       use a private state directory instead of IMAGE with --exec PATH [--exec-arg ARG]...\n"
                             "       all commands accept --socket PATH (private directory; PATH.lock persists)\n");
        return argc == 3 && !std::strcmp(argv[2], "--help") ? 0 : 2;
    }
    require(getuid() == geteuid() && getgid() == getegid(), "no set-id execution");
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL); // own a daemon child through the readiness handshake
    Config cfg;
    cfg.image = fs::absolute(argv[3]).string();
    private_dir(cfg.image);
    cfg.image = fs::canonical(cfg.image);
    string action = argv[2];
    bool server = action == "start", daemon = false, server_options = false;
    char op = action == "run" || action == "exec" ? RunJob :
              action == "--status" ? Status : action == "--shutdown" ? Shutdown : 0;
    require(server || op, "unknown pool operation: " + action);
    string cwd = fs::current_path();
    std::vector<string> env;
    int first = -1;
    for (int i = 4; i < argc; ++i) {
        string arg = argv[i];
        if (op == RunJob && arg == "--") { first = i + 1; break; }
        if (server && arg == "--daemon") { daemon = true; continue; }
        if (op == RunJob && arg == "--autostart") { cfg.autostart = true; continue; }
        if (arg == "--inherit-cwd") { cfg.inherit_cwd = server_options = true; continue; }
        require(i + 1 < argc, "missing value: " + arg);
        string val = argv[++i];
        auto positive = [&] {
            int n = 0;
            auto result = std::from_chars(val.data(), val.data()+val.size(), n);
            require(result.ec == std::errc{} && result.ptr == val.data()+val.size() && n > 0,
                    "expected positive integer: " + arg);
            return n;
        };
        if (arg == "--socket") {
            require(!val.empty(), "empty --socket path");
            cfg.custom_socket = true;
            cfg.socket = fs::absolute(val).string();
        } else if (op == RunJob && arg == "--cwd") {
            require(!val.empty() && fs::is_directory(val), "invalid job cwd");
            cwd = fs::canonical(val);
        } else if (op == RunJob && arg == "--env") {
            require(val.find('=') != string::npos && val.front() != '=', "expected --env KEY=VALUE");
            env.push_back(val);
        } else {
            server_options = true;
            if (arg == "--exec") {
                require(!val.empty() && cfg.executable.empty(), "expected a single --exec PATH");
                cfg.executable = fs::absolute(val);
            } else if (arg == "--exec-arg") cfg.exec_args.push_back(argv[i]);
            else if (arg == "--key-file") cfg.key = val;
            else if (arg == "-W" || arg == "--workers") cfg.workers = positive();
            else if (arg == "--max-jobs") cfg.max_jobs = positive();
            else if (arg == "--idle-timeout") cfg.idle = positive();
            else if (arg == "--job-timeout") cfg.timeout = positive();
            else throw std::runtime_error("unknown pool option: " + arg);
        }
    }
    require(!server_options || server || cfg.autostart, "pool options require start or run --autostart");
    require(cfg.exec_args.empty() || !cfg.executable.empty(), "--exec-arg requires --exec");
    if (!cfg.executable.empty()) {
        require(cfg.key.empty(), "cannot combine --exec and --key-file");
        struct stat st{};
        check(stat(cfg.executable.c_str(), &st), cfg.executable);
        require(S_ISREG(st.st_mode) && !(st.st_mode & (S_ISUID | S_ISGID)),
                "--exec requires a regular non-set-id executable");
        check(access(cfg.executable.c_str(), X_OK), cfg.executable);
        cfg.exec_args.insert(cfg.exec_args.begin(), cfg.executable.c_str());
        cfg.exec_args.push_back(nullptr);
    } else if (server || cfg.autostart) {
        require(fs::is_regular_file(cfg.image + "/meta.bin") && fs::is_regular_file(cfg.image + "/pages.bin"),
                "pool requires a checkpoint image");
    }
    if (!cfg.custom_socket) cfg.socket = default_socket(cfg.image, server || cfg.autostart);
    if (server) {
        if (daemon) daemonize(cfg, Clock::now() + 15s);
        else Pool(cfg).serve();
        return 0;
    }
    string body;
    if (op == RunJob) {
        field(body, cwd);
        number(body, env.size());
        for (const auto& pair : env) field(body, pair);
        if (first >= 0) {
            for (int i = first; i < argc; ++i) body.append(argv[i]).push_back('\0');
        } else {
            char buf[32768];
            for (;;) {
                auto n = blocking_io(0, POLLIN, "read stdin", [&] { return read(0, buf, sizeof buf); });
                if (!n) break;
                body.append(buf, n);
                require(body.size() <= MaxFrame, "job exceeds 64 MiB");
            }
        }
        require(body.size() <= MaxFrame, "job exceeds 64 MiB");
    }
    return submit(cfg, op, body);
}
} // namespace nos
