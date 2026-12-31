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
    string image, socket, key;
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
struct stat private_dir(const string& path) {
    struct stat st{};
    check(lstat(path.c_str(), &st), path);
    require(S_ISDIR(st.st_mode) && st.st_uid == getuid() && (st.st_mode & 0777) == 0700,
            path + " must be an owned private directory (0700)");
    return st;
}
bool same_user(int fd) {
    ucred peer{};
    socklen_t n = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) == 0 && peer.uid == getuid();
}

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
        lock.reset();
    }
    void start(const Config& cfg) {
        string dir = fs::path(cfg.socket).parent_path();
        if (mkdir(dir.c_str(), 0700) < 0 && errno != EEXIST) check(-1, dir);
        lock.reset(check(open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC), dir));
        check(flock(lock.fd, LOCK_EX | LOCK_NB), "pool directory in use");
        struct stat locked{};
        check(fstat(lock.fd, &locked), "stat locked directory");
        auto current = private_dir(dir);
        require(locked.st_dev == current.st_dev && locked.st_ino == current.st_ino,
                "pool directory changed during startup");
        auto addr = address(cfg);
        listener.reset(check(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), "socket"));
        struct stat st{};
        if (!lstat(cfg.socket.c_str(), &st)) {
            require(cfg.socket == cfg.image + "/.pool/control.sock" && S_ISSOCK(st.st_mode) &&
                    st.st_uid == getuid(), "refusing to replace an existing custom endpoint");
            check(unlink(cfg.socket.c_str()), "unlink stale socket");
        }
        check(bind(listener.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), "bind pool");
        path = cfg.socket;
        check(chmod(path.c_str(), 0600), "pool socket mode");
        string pid = path == cfg.image + "/.pool/control.sock" ? dir + "/pid" : path + ".pid";
        if (!lstat(pid.c_str(), &st)) {
            require(path == cfg.image + "/.pool/control.sock" && S_ISREG(st.st_mode) &&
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
    pid_t pid = -1;
    Fd input, output;
    int served = 0;
    Client* job = nullptr;
    Frame response;
    Clock::time_point deadline;
    ~Worker() { stop(); }
    void stop(bool graceful = false) {
        input.reset();
        output.reset();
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
    void fail(const string& reason) {
        if (job) job->error("worker " + to_string(pid) + " " + reason);
        job = nullptr;
        stop();
    }
    void start(const Config& cfg) {
        int stream[2];
        check(pipe2(stream, O_CLOEXEC), "worker stdin");
        Fd in(stream[0]); input.reset(stream[1]);
        check(pipe2(stream, O_CLOEXEC), "worker stdout");
        Fd out(stream[1]); output.reset(stream[0]);
        check(fcntl(input.fd, F_SETFL, O_NONBLOCK), "nonblocking worker stdin");
        check(fcntl(output.fd, F_SETFL, O_NONBLOCK), "nonblocking worker stdout");
        pid_t parent = getpid();
        pid = check(fork(), "start worker");
        if (pid != 0) return;
        // A worker is dedicated to this server. Never retain client sockets
        // or another worker's pipes across exec, even if the server crashes.
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
            dup2(in.fd, STDIN_FILENO) < 0 || dup2(out.fd, STDOUT_FILENO) < 0 ||
            fcntl(STDIN_FILENO, F_SETFD, 0) < 0 || fcntl(STDOUT_FILENO, F_SETFD, 0) < 0)
            _exit(Failed);
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, nullptr);
        signal(SIGPIPE, SIG_DFL);
        execl("/proc/self/exe", "mcj-nos", "restore", cfg.image.c_str(),
              cfg.key.empty() ? nullptr : "--key-file", cfg.key.c_str(), nullptr);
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
    Fd shutdown_client;

    string status() const {
        size_t active = 0, kib = 0;
        for (const auto& w : workers) {
            if (w.job) ++active;
            size_t pages, rss;
            if (std::ifstream(proc(w.pid) + "statm") >> pages >> rss) kib += rss * (Page / 1024);
        }
        return "pid=" + to_string(getpid()) + " workers=" + to_string(workers.size()) +
               " active=" + to_string(active) + " idle=" + to_string(workers.size() - active) +
               " max_workers=" + to_string(cfg.workers) + " jobs=" + to_string(jobs) +
               " queued=" + to_string(queue.size()) + " rss_kib=" + to_string(kib) +
               " uptime_s=" + to_string((Clock::now() - started) / 1s) + "\n";
    }
    void schedule() {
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
            else if (op == Shutdown && !draining) {
                draining = true;
                endpoint.listener.reset();
                shutdown_client.reset(c.socket.fd);
                c.socket.fd = -1;
                c.state = Client::Done;
            } else c.error("invalid pool operation");
        } else if (c.state == Client::Reading) {
            if (!c.frame.receive(c.socket.fd)) c.state = Client::Done;
            else if (c.frame.done()) {
                c.state = Client::Queued;
                queue.push_back(&c);
                last_use = Clock::now();
            }
        }
    }
    void transfer(Worker& w) {
        Client* c = w.job;
        if (!c) { w.stop(); return; } // idle child exited or wrote unsolicited data
        auto& req = c->frame;
        if (req.sent < req.bytes.size()) {
            if (!req.send_to(w.input.fd)) w.fail("failed writing request");
            return;
        }
        if (!w.response.receive(w.output.fd)) { w.fail("exited or sent a malformed reply"); return; }
        if (!w.response.done()) return;
        if (!w.response.valid_reply()) { w.fail("invalid response frame"); return; }
        c->respond(std::move(w.response.bytes));
        w.response = {};
        ++jobs;
        w.job = nullptr;
        if (++w.served == cfg.max_jobs) w.stop(true);
        last_use = Clock::now();
    }
public:
    explicit Pool(const Config& options) : cfg(options) {}
    void serve() {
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
                if (fds[i++].revents) transfer(w);
                if (w.job && now >= w.deadline) w.fail("job timed out");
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

int submit(const Config& cfg, char op, const string& body) {
    private_dir(fs::path(cfg.socket).parent_path());
    auto addr = address(cfg);
    Fd socket_fd(check(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket"));
    blocking_io(socket_fd.fd, POLLOUT, "connect pool", [&] {
        int rc = connect(socket_fd.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
        return rc < 0 && errno == EISCONN ? 0 : rc;
    });
    require(same_user(socket_fd.fd), "pool is not owned by this user");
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
        std::fprintf(stderr, "usage: mcj-nos pool start IMAGE [-W N] [--max-jobs N] [--idle-timeout SEC] [--job-timeout SEC] [--key-file KEY]\n"
                             "       mcj-nos pool run IMAGE [--cwd DIR] [--env K=V]... [-- ARG...]\n"
                             "       mcj-nos pool --status|--shutdown IMAGE\n"
                             "       all commands accept --socket PATH (private pool directory)\n");
        return argc == 3 && !std::strcmp(argv[2], "--help") ? 0 : 2;
    }
    require(getuid() == geteuid() && getgid() == getegid(), "no set-id execution");
    signal(SIGPIPE, SIG_IGN);
    Config cfg;
    cfg.image = fs::absolute(argv[3]).string();
    private_dir(cfg.image);
    cfg.socket = cfg.image + "/.pool/control.sock";
    string action = argv[2];
    bool server = action == "start";
    char op = action == "run" || action == "exec" ? RunJob :
              action == "--status" ? Status : action == "--shutdown" ? Shutdown : 0;
    require(server || op, "unknown pool operation: " + action);
    string cwd = fs::current_path();
    std::vector<string> env;
    int first = -1;
    for (int i = 4; i < argc; ++i) {
        string arg = argv[i];
        if (op == RunJob && arg == "--") { first = i + 1; break; }
        require(i + 1 < argc, "missing value: " + arg);
        string val = argv[++i];
        auto positive = [&] {
            int n;
            auto result = std::from_chars(val.data(), val.data()+val.size(), n);
            require(result.ec == std::errc{} && result.ptr == val.data()+val.size() && n > 0,
                    "expected positive integer: " + arg);
            return n;
        };
        if (arg == "--socket") cfg.socket = fs::absolute(val).string();
        else if (op == RunJob && arg == "--cwd") {
            require(!val.empty() && fs::is_directory(val), "invalid job cwd");
            cwd = fs::canonical(val);
        } else if (op == RunJob && arg == "--env") {
            require(val.find('=') != string::npos && val.front() != '=', "expected --env KEY=VALUE");
            env.push_back(val);
        } else if (server && arg == "--key-file") cfg.key = val;
        else if (server && (arg == "-W" || arg == "--workers")) cfg.workers = positive();
        else if (server && arg == "--max-jobs") cfg.max_jobs = positive();
        else if (server && arg == "--idle-timeout") cfg.idle = positive();
        else if (server && arg == "--job-timeout") cfg.timeout = positive();
        else throw std::runtime_error("unknown pool option: " + arg);
    }
    if (server) {
        require(fs::is_regular_file(cfg.image + "/meta.bin") && fs::is_regular_file(cfg.image + "/pages.bin"),
                "pool requires a checkpoint image");
        Pool(cfg).serve();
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
