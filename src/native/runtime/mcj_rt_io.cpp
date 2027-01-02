#include "mcj_rt.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <io.h>
#include <windows.h>
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#else
#if MCJ_GC_MODE == 0 && (defined(__linux__) || defined(__ANDROID__))
#include <sys/mman.h>
#endif
#include <unistd.h>
#endif
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <zlib.h>

#ifdef MCJ_BAKED_PLUGINS
#include "mcj_rt_bake_hash.h"
extern "C" const char* mcj_baked_plugins();
#endif

#ifdef MCJ_PLUGIN_HOST
#include "mcj_rt_plugin.h"
extern "C" int32_t mcj_host_class_limit();
const McjClassInfo* mcj_find_class_info_exact(const char* name);
#endif

namespace fs = std::filesystem;

static uint16_t rd_u16(const uint8_t* p, bool be);
static void wr_u16(uint8_t* p, uint16_t v, bool be);
static uint32_t rd_u32(const uint8_t* p, bool be);
static void wr_u32(uint8_t* p, uint32_t v, bool be);

namespace {

#ifdef _WIN32
using mcj_io_stat_t = struct __stat64;
static inline int mcj_io_stat(const char* p, mcj_io_stat_t* st) { return ::_stat64(p, st); }
static inline int mcj_io_fstat(int fd, mcj_io_stat_t* st) { return ::_fstat64(fd, st); }
static inline int mcj_io_open(const char* p, int flags, int mode) {
    return ::_open(p, flags | _O_BINARY, mode ? (_S_IREAD | _S_IWRITE) : 0);
}
static inline int mcj_io_close(int fd) { return ::_close(fd); }
static inline int64_t mcj_io_read(int fd, void* buf, size_t len) {
    unsigned int n = len > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<unsigned int>(len);
    return static_cast<int64_t>(::_read(fd, buf, n));
}
static inline int64_t mcj_io_write(int fd, const void* buf, size_t len) {
    unsigned int n = len > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<unsigned int>(len);
    return static_cast<int64_t>(::_write(fd, buf, n));
}
static inline int64_t mcj_io_lseek(int fd, int64_t off, int whence) { return ::_lseeki64(fd, off, whence); }
static inline int mcj_io_ftruncate(int fd, int64_t new_len) {
    errno_t rc = ::_chsize_s(fd, new_len);
    if (rc != 0) { errno = rc; return -1; }
    return 0;
}
static inline int64_t mcj_io_pread_once(int fd, void* dst, size_t len, uint64_t off) {
    if (len == 0) return 0;
    HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFULL);
    ov.OffsetHigh = static_cast<DWORD>(off >> 32);
    DWORD chunk = len > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<DWORD>(len);
    DWORD got = 0;
    if (!ReadFile(h, dst, chunk, &got, &ov)) {
        DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF || err == ERROR_BROKEN_PIPE) return 0;
        errno = EIO;
        return -1;
    }
    return static_cast<int64_t>(got);
}
static inline int64_t mcj_io_pread_preserve_pos(int fd, void* dst, size_t len, uint64_t off) {
    HANDLE h = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    LARGE_INTEGER zero{};
    LARGE_INTEGER saved{};
    bool has_saved = (SetFilePointerEx(h, zero, &saved, FILE_CURRENT) != 0);
    int64_t r = mcj_io_pread_once(fd, dst, len, off);
    int saved_errno = errno;
    if (has_saved) (void)SetFilePointerEx(h, saved, nullptr, FILE_BEGIN);
    errno = saved_errno;
    return r;
}
static std::string win32_temp_dir() {
    char buf[MAX_PATH + 2] = {};
    DWORD n = GetTempPathA(MAX_PATH + 1, buf);
    if (n > 0 && n <= MAX_PATH) return std::string(buf, n);
    if (const char* t = std::getenv("TEMP"); t && *t) return t;
    if (const char* t = std::getenv("TMP"); t && *t) return t;
    return ".";
}
static std::string win32_unique_token() {
    static std::atomic<uint64_t> seq{0};
    uint64_t v = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                 static_cast<uint64_t>(GetTickCount64()) ^
                 (seq.fetch_add(1, std::memory_order_relaxed) * 0x9E3779B97F4A7C15ULL);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(12, '0');
    for (int i = 11; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kHex[v & 0xFu];
        v >>= 4;
    }
    return out;
}
static void win32_filetime_to_unix(const FILETIME& ft, int64_t& sec_out, int32_t& nsec_out) noexcept {
    uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(ft.dwLowDateTime);
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks >= kEpochDiff) {
        uint64_t rel = ticks - kEpochDiff;
        sec_out = static_cast<int64_t>(rel / 10000000ULL);
        nsec_out = static_cast<int32_t>((rel % 10000000ULL) * 100ULL);
    } else {
        uint64_t neg = kEpochDiff - ticks;
        uint64_t q = neg / 10000000ULL;
        uint64_t r = neg % 10000000ULL;
        if (r == 0) {
            sec_out = -static_cast<int64_t>(q);
            nsec_out = 0;
        } else {
            sec_out = -static_cast<int64_t>(q + 1ULL);
            nsec_out = static_cast<int32_t>((10000000ULL - r) * 100ULL);
        }
    }
}
static bool is_abs_os_path(const std::string& p) {
    if (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' &&
        (p[2] == '\\' || p[2] == '/')) {
        return true;
    }
    if (p.size() >= 2 && ((p[0] == '\\' && p[1] == '\\') || (p[0] == '/' && p[1] == '/'))) {
        return true;
    }
    return !p.empty() && p[0] == '/';
}
#else
using mcj_io_stat_t = struct stat;
static inline int mcj_io_stat(const char* p, mcj_io_stat_t* st) { return ::stat(p, st); }
static inline int mcj_io_fstat(int fd, mcj_io_stat_t* st) { return ::fstat(fd, st); }
static inline int mcj_io_open(const char* p, int flags, int mode) { return ::open(p, flags, mode); }
static inline int mcj_io_close(int fd) { return ::close(fd); }
static inline int64_t mcj_io_read(int fd, void* buf, size_t len) { return static_cast<int64_t>(::read(fd, buf, len)); }
static inline int64_t mcj_io_write(int fd, const void* buf, size_t len) {
    return static_cast<int64_t>(::write(fd, buf, len));
}
static inline int64_t mcj_io_lseek(int fd, int64_t off, int whence) {
    return static_cast<int64_t>(::lseek(fd, static_cast<off_t>(off), whence));
}
static inline int mcj_io_ftruncate(int fd, int64_t new_len) {
    return ::ftruncate(fd, static_cast<off_t>(new_len));
}
static inline int64_t mcj_io_pread_once(int fd, void* dst, size_t len, uint64_t off) {
    return static_cast<int64_t>(::pread(fd, dst, len, static_cast<off_t>(off)));
}
static bool is_abs_os_path(const std::string& p) { return !p.empty() && p[0] == '/'; }
#endif

static std::string uppercase_str(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

static bool is_valid_charset_name(const std::string& s) {
    if (s.empty()) return false;
    unsigned char c0 = static_cast<unsigned char>(s[0]);
    if (!std::isalnum(c0)) return false;
    for (unsigned char c : s) {
        if (!std::isalnum(c) && c != '-' && c != '.' && c != ':' && c != '_') return false;
    }
    return true;
}

// Charset object
struct McjCharsetObj : McjObj {
    std::string canonical;
    explicit McjCharsetObj(std::string name)
        : McjObj(&MCJ_CLS_java_nio_charset_Charset), canonical(std::move(name)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(canonical); }
    bool j_equals(McjObj* o) override {
        return o && o->klass->cls_id == MCJ_CID_CHARSET &&
               static_cast<McjCharsetObj*>(o)->canonical == canonical;
    }
    int32_t j_hashCode() override { return mcj_str_from_utf8(canonical)->j_hashCode(); }
};

struct McjByteOrderObj : McjObj {
    bool is_big;
    explicit McjByteOrderObj(bool big) : McjObj(&MCJ_CLS_java_nio_ByteOrder), is_big(big) {}
    McjString* j_toString() override { return mcj_str_from_utf8(is_big ? "BIG_ENDIAN" : "LITTLE_ENDIAN"); }
};

// Concrete InputStreams
struct McjStdInStream : McjInputStream {
    McjStdInStream() : McjInputStream(&MCJ_CLS_java_io_InputStream) {}
    int32_t is_read() override {
        unsigned char c = 0;
        int64_t n;
        do { n = mcj_io_read(0, &c, 1); } while (n < 0 && errno == EINTR);
        return n == 1 ? int32_t(c) : -1;
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (len == 0) return 0;
        int64_t n;
        do { n = mcj_io_read(0, b->elems.data() + off, static_cast<size_t>(len)); } while (n < 0 && errno == EINTR);
        return n > 0 ? static_cast<int32_t>(n) : -1;
    }
};

struct McjFileDescriptorObj : McjObj {
    int32_t fd = -1;
    McjFileDescriptorObj() : McjObj(&MCJ_CLS_java_io_FileDescriptor) {}
    explicit McjFileDescriptorObj(int32_t f) : McjObj(&MCJ_CLS_java_io_FileDescriptor), fd(f) {}
};

struct McjSharedFd {
    int fd = -1;
    bool writable = false;
    std::mutex mu;
    ~McjSharedFd() {
        if (fd >= 0) { mcj_io_close(fd); fd = -1; }
    }
};

struct McjFileIS : McjInputStream {
    std::shared_ptr<McjSharedFd> sfd;
    McjFileDescriptorObj* fd_obj = nullptr;
    McjObj* channel = nullptr;
    McjFileIS() : McjInputStream(&MCJ_CLS_java_io_FileInputStream) {}
    int32_t is_read() override {
        if (!sfd) mcj_throw_ioe("Stream Closed");
        uint8_t byte = 0;
        int64_t r = 0;
        const char* err = nullptr;
        {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd < 0) {
                err = "Stream Closed";
            } else {
                do { r = mcj_io_read(sfd->fd, &byte, 1); } while (r < 0 && errno == EINTR);
                if (r < 0) err = "Read error";
            }
        }
        if (err) mcj_throw_ioe(err);
        return r == 0 ? -1 : static_cast<int32_t>(byte);
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (!sfd) mcj_throw_ioe("Stream Closed");
        int64_t r = 0;
        const char* err = nullptr;
        {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd < 0) {
                err = "Stream Closed";
            } else if (len > 0) {
                do {
                    r = mcj_io_read(sfd->fd, b->elems.data() + off, static_cast<size_t>(len));
                } while (r < 0 && errno == EINTR);
                if (r < 0) err = "Read error";
            }
        }
        if (err) mcj_throw_ioe(err);
        if (len <= 0) return 0;
        return r == 0 ? -1 : static_cast<int32_t>(r);
    }
    int64_t is_skip(int64_t n) override {
        if (!sfd) mcj_throw_ioe("Stream Closed");
        const char* err = nullptr;
        int64_t skipped = -1;
        {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd < 0) {
                err = "Stream Closed";
            } else if (n <= 0) {
                skipped = 0;
            } else {
                int64_t cur = mcj_io_lseek(sfd->fd, 0, SEEK_CUR);
                if (cur >= 0) {
                    int64_t nxt = mcj_io_lseek(sfd->fd, n, SEEK_CUR);
                    if (nxt >= 0) skipped = nxt - cur;
                }
            }
        }
        if (err) mcj_throw_ioe(err);
        if (skipped >= 0) return skipped;
        return McjInputStream::is_skip(n);
    }
    int32_t is_available() override {
        if (!sfd) mcj_throw_ioe("Stream Closed");
        const char* err = nullptr;
        int32_t avail = 0;
        {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd < 0) {
                err = "Stream Closed";
            } else {
                mcj_io_stat_t st{};
                if (mcj_io_fstat(sfd->fd, &st) == 0 && S_ISREG(st.st_mode)) {
                    int64_t cur = mcj_io_lseek(sfd->fd, 0, SEEK_CUR);
                    if (cur >= 0 && static_cast<int64_t>(st.st_size) > cur) {
                        avail = static_cast<int32_t>(
                            std::min<int64_t>(static_cast<int64_t>(st.st_size) - cur, INT32_MAX));
                    }
                }
            }
        }
        if (err) mcj_throw_ioe(err);
        return avail;
    }
    void is_close() override {
        if (sfd) {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd >= 0) { mcj_io_close(sfd->fd); sfd->fd = -1; }
        }
        if (fd_obj) fd_obj->fd = -1;
    }
    void mcj_trace(McjGcVisitor& v) override {
        McjInputStream::mcj_trace(v);
        if (fd_obj) v.visit(fd_obj);
        if (channel) v.visit(channel);
    }
};

struct McjBufferedIS : McjFilterInputStream {
    std::vector<uint8_t> buf;
    size_t pos = 0, count = 0;
    McjBufferedIS() : McjFilterInputStream(&MCJ_CLS_java_io_BufferedInputStream) {}
    void fill() {
        if (!in) mcj_throw_ioe("Stream closed");
        if (buf.empty()) buf.resize(8192);
        auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(buf.size()));
        int32_t n = in->is_read_buf(tmp, 0, tmp->length);
        pos = 0;
        if (n > 0) {
            std::memcpy(buf.data(), tmp->elems.data(), static_cast<size_t>(n));
            count = static_cast<size_t>(n);
        } else {
            count = 0;
        }
    }
    int32_t is_read() override {
        if (pos >= count) {
            fill();
            if (pos >= count) return -1;
        }
        return buf[pos++];
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (len == 0) return 0;
        if (pos >= count) {
            if (!in) return -1;
            if (static_cast<size_t>(len) >= buf.size() && !buf.empty()) return in->is_read_buf(b, off, len);
            fill();
            if (pos >= count) return -1;
        }
        int32_t n = std::min(len, static_cast<int32_t>(count - pos));
        std::memcpy(b->elems.data() + off, buf.data() + pos, static_cast<size_t>(n));
        pos += static_cast<size_t>(n);
        return n;
    }
};

struct McjDataIS : McjFilterInputStream {
    McjDataIS() : McjFilterInputStream(&MCJ_CLS_java_io_DataInputStream) {}
};

// Concrete OutputStreams
struct McjFileOS : McjOutputStream {
    std::shared_ptr<McjSharedFd> sfd;
    McjFileDescriptorObj* fd_obj = nullptr;
    McjObj* channel = nullptr;
    McjFileOS() : McjOutputStream(&MCJ_CLS_java_io_FileOutputStream) {}
    void write_all(const void* data, size_t len) {
        if (!sfd) mcj_throw_ioe("Stream closed");
        const char* err = nullptr;
        {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd < 0) {
                err = "Stream closed";
            } else {
                const auto* p = static_cast<const uint8_t*>(data);
                size_t off = 0;
                while (off < len) {
                    int64_t w = mcj_io_write(sfd->fd, p + off, len - off);
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        err = "Write failed";
                        break;
                    }
                    if (w == 0) {
                        err = "Write failed";
                        break;
                    }
                    off += static_cast<size_t>(w);
                }
            }
        }
        if (err) mcj_throw_ioe(err);
    }
    void os_write(int32_t b) override {
        uint8_t byte = static_cast<uint8_t>(b & 0xFF);
        write_all(&byte, 1);
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (!sfd) mcj_throw_ioe("Stream closed");
        if (len <= 0) {
            bool closed = false;
            {
                std::lock_guard<std::mutex> lk(sfd->mu);
                closed = (sfd->fd < 0);
            }
            if (closed) mcj_throw_ioe("Stream closed");
            return;
        }
        write_all(b->elems.data() + off, static_cast<size_t>(len));
    }
    void os_flush() override {}
    void os_close() override {
        if (sfd) {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd >= 0) { mcj_io_close(sfd->fd); sfd->fd = -1; }
        }
        if (fd_obj) fd_obj->fd = -1;
    }
    void mcj_trace(McjGcVisitor& v) override {
        McjOutputStream::mcj_trace(v);
        if (fd_obj) v.visit(fd_obj);
        if (channel) v.visit(channel);
    }
};

struct McjBufferedOS : McjFilterOutputStream {
    std::vector<int8_t> buf;
    size_t cap = 8192;
    McjBufferedOS() : McjFilterOutputStream(&MCJ_CLS_java_io_BufferedOutputStream) {}
    void flush_buf() {
        McjGcKeep _kself(this);
        if (!buf.empty() && out) {
            auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(buf.size()));
            arr->elems = buf;
            out->os_write_buf(arr, 0, arr->length);
            buf.clear();
        }
    }
    void os_write(int32_t b) override {
        if (buf.size() >= cap) flush_buf();
        buf.push_back(static_cast<int8_t>(b));
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (static_cast<size_t>(len) >= cap) {
            flush_buf();
            if (out) out->os_write_buf(b, off, len);
            return;
        }
        if (buf.size() + static_cast<size_t>(len) > cap) flush_buf();
        buf.insert(buf.end(), b->elems.begin() + off, b->elems.begin() + off + len);
    }
    void os_flush() override { flush_buf(); if (out) out->os_flush(); }
    void os_close() override { flush_buf(); if (out) out->os_close(); }
};

// McjDataOutputStream is defined publicly in mcj_rt.h so user subclasses can access `written`.

// Concrete Readers & Writers
struct McjISR : McjReader {
    McjInputStream* in = nullptr;
    std::string charset = "UTF-8";
    std::u16string pending;
    size_t ppos = 0;
    bool loaded = false;
    explicit McjISR(const McjClassInfo* k = &MCJ_CLS_java_io_InputStreamReader) : McjReader(k) {}
    void ensure_loaded() {
        if (loaded) return;
        loaded = true;
        if (!in) return;
        auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(in));
        McjObj* s = mcj_new_String();
        rt_String_init_BIIS(s, bytes, 0, bytes->length, mcj_str_from_utf8(charset));
        pending = static_cast<McjString*>(s)->data;
    }
    int32_t rdr_read() override {
        ensure_loaded();
        return ppos < pending.size() ? static_cast<uint16_t>(pending[ppos++]) : -1;
    }
    void rdr_close() override { if (in) in->is_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(in); }
};

struct McjBufferedRdr : McjReader {
    McjReader* in = nullptr;
    int32_t pushback = -2;
    McjBufferedRdr() : McjReader(&MCJ_CLS_java_io_BufferedReader) {}
    int32_t next_ch() {
        if (pushback != -2) { int32_t c = pushback; pushback = -2; return c; }
        return in ? in->rdr_read() : -1;
    }
    int32_t rdr_read() override { return next_ch(); }
    McjObj* read_line() {
        int32_t c = next_ch();
        if (c == -1) return nullptr;
        std::u16string line;
        while (c != -1) {
            if (c == '\n') break;
            if (c == '\r') {
                int32_t nxt = next_ch();
                if (nxt != '\n') pushback = nxt;
                break;
            }
            line.push_back(static_cast<char16_t>(c));
            c = next_ch();
        }
        return mcj_str_from_u16(std::move(line));
    }
    void rdr_close() override { if (in) in->rdr_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(in); }
};

struct McjStringRdr : McjReader {
    std::u16string str;
    size_t pos = 0;
    McjStringRdr() : McjReader(&MCJ_CLS_java_io_StringReader) {}
    int32_t rdr_read() override { return pos < str.size() ? static_cast<uint16_t>(str[pos++]) : -1; }
    bool rdr_ready() override { return true; }
};

struct McjOSW : McjWriter {
    McjOutputStream* out = nullptr;
    std::string charset = "UTF-8";
    explicit McjOSW(const McjClassInfo* k = &MCJ_CLS_java_io_OutputStreamWriter) : McjWriter(k) {}
    void wr_write_str(McjString* s, int32_t off, int32_t len) override {
        if (!out) mcj_throw_ioe("Stream closed");
        McjObj* sub = rt_String_substring_II(s, off, off + len);
        auto* bytes = static_cast<McjByteArray*>(rt_String_getBytes_S(sub, mcj_str_from_utf8(charset)));
        out->os_write_buf(bytes, 0, bytes->length);
    }
    void wr_write_char(int32_t c) override {
        std::u16string u(1, static_cast<char16_t>(c & 0xFFFF));
        auto* s = mcj_str_from_u16(std::move(u));
        wr_write_str(s, 0, 1);
    }
    void wr_flush() override { if (out) out->os_flush(); }
    void wr_close() override { if (out) out->os_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(out); }
};

struct McjBufferedWr : McjWriter {
    McjWriter* out = nullptr;
    McjBufferedWr() : McjWriter(&MCJ_CLS_java_io_BufferedWriter) {}
    void wr_write_char(int32_t c) override { if (out) out->wr_write_char(c); }
    void wr_write_buf(McjCharArray* cb, int32_t off, int32_t len) override { if (out) out->wr_write_buf(cb, off, len); }
    void wr_write_str(McjString* s, int32_t off, int32_t len) override { if (out) out->wr_write_str(s, off, len); }
    void wr_flush() override { if (out) out->wr_flush(); }
    void wr_close() override { if (out) out->wr_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(out); }
};

struct McjStringWr : McjWriter {
    std::u16string buf;
    McjStringWr() : McjWriter(&MCJ_CLS_java_io_StringWriter) {}
    void wr_write_char(int32_t c) override { buf.push_back(static_cast<char16_t>(c & 0xFFFF)); }
    void wr_write_str(McjString* s, int32_t off, int32_t len) override {
        buf.append(s->data, static_cast<size_t>(off), static_cast<size_t>(len));
    }
    McjString* j_toString() override { return mcj_str_from_u16(buf); }
};

struct McjCharArrayRdr : McjReader {
    McjCharArray* buf = nullptr;
    int32_t pos = 0;
    int32_t count = 0;
    McjCharArrayRdr() : McjReader(&MCJ_CLS_java_io_CharArrayReader) {}
    int32_t rdr_read() override {
        if (!buf) mcj_throw_ioe("Stream closed");
        return pos < count ? static_cast<uint16_t>(buf->elems[static_cast<size_t>(pos++)]) : -1;
    }
    bool rdr_ready() override { return buf != nullptr; }
    void rdr_close() override { buf = nullptr; }
    void mcj_trace(McjGcVisitor& v) override { v.visit(buf); }
};

struct McjPushbackRdr : McjReader {
    McjReader* in = nullptr;
    std::vector<int32_t> pb;
    int32_t cap = 1;
    McjPushbackRdr() : McjReader(&MCJ_CLS_java_io_PushbackReader) {}
    int32_t rdr_read() override {
        if (!pb.empty()) {
            int32_t c = pb.back();
            pb.pop_back();
            return c & 0xFFFF;
        }
        return in ? in->rdr_read() : -1;
    }
    void rdr_close() override { if (in) in->rdr_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(in); }
};

struct McjCharArrayWr : McjWriter {
    std::u16string buf;
    McjCharArrayWr() : McjWriter(&MCJ_CLS_java_io_CharArrayWriter) {}
    void wr_write_char(int32_t c) override { buf.push_back(static_cast<char16_t>(c & 0xFFFF)); }
    void wr_write_str(McjString* s, int32_t off, int32_t len) override {
        buf.append(s->data, static_cast<size_t>(off), static_cast<size_t>(len));
    }
    McjString* j_toString() override { return mcj_str_from_u16(buf); }
};

struct McjPrintWr : McjWriter {
    McjWriter* out = nullptr;
    bool auto_flush = false;
    McjPrintWr() : McjWriter(&MCJ_CLS_java_io_PrintWriter) {}
    void wr_write_char(int32_t c) override { if (out) out->wr_write_char(c); }
    void wr_write_str(McjString* s, int32_t off, int32_t len) override { if (out) out->wr_write_str(s, off, len); }
    void wr_flush() override { if (out) out->wr_flush(); }
    void wr_close() override { if (out) out->wr_close(); }
    void mcj_trace(McjGcVisitor& v) override { v.visit(out); }
};

// File & Path
struct McjFileObj : McjObj {
    std::string path;
    explicit McjFileObj(std::string p = "") : McjObj(&MCJ_CLS_java_io_File), path(std::move(p)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(path); }
    bool j_equals(McjObj* o) override { return o && o->klass->cls_id == MCJ_CID_FILE && static_cast<McjFileObj*>(o)->path == path; }
    int32_t j_hashCode() override { return mcj_str_from_utf8(path)->j_hashCode() ^ 1234321; }
    int32_t j_compareTo(McjObj* o) override { return path.compare(static_cast<McjFileObj*>(mcj_check_null(o))->path); }
};

struct McjFileSystemObj;

struct McjPathObj : McjObj {
    std::string path;
    McjFileSystemObj* fs_obj = nullptr; // nullptr for default host filesystem
    explicit McjPathObj(std::string p = "", McjFileSystemObj* fs = nullptr)
        : McjObj(&MCJ_CLS_java_nio_file_Path), path(std::move(p)), fs_obj(fs) {}
    McjString* j_toString() override { return mcj_str_from_utf8(path); }
    bool j_equals(McjObj* o) override {
        if (!o || o->klass->cls_id != MCJ_CID_PATH) return false;
        auto* other = static_cast<McjPathObj*>(o);
        return path == other->path && fs_obj == other->fs_obj;
    }
    int32_t j_hashCode() override { return mcj_str_from_utf8(path)->j_hashCode(); }
    void mcj_trace(McjGcVisitor& v) override;
};

// Buffers
struct McjBufferBase : McjObj {
    int32_t mark = -1;
    int32_t pos = 0;
    int32_t lim = 0;
    int32_t cap = 0;
    int32_t offset = 0;
    bool read_only = false;
    bool is_direct = false;
    bool big_endian = true;
    bool has_backing_array = false;
    int64_t address = 0;
    McjBufferBase(const McjClassInfo* k, int32_t c) : McjObj(k), lim(c), cap(c) {}
};
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(McjBufferBase, address) == kMcjBufferAddressOff,
              "McjBufferBase::address offset mismatch");
#pragma GCC diagnostic pop

struct McjByteBufferObj : McjBufferBase {
    McjByteArray* hb; // Managed backing, including allocateDirect().
    uint8_t* raw_ptr; // Borrowed JNI storage when hb is null; never owned or traced.
    McjByteBufferObj(McjByteArray* arr, int32_t off, int32_t c, bool direct, uint8_t* raw = nullptr)
        : McjBufferBase(&MCJ_CLS_java_nio_ByteBuffer, c), hb(arr), raw_ptr(raw) {
        offset = off;
        is_direct = direct;
        has_backing_array = (!direct && arr != nullptr);
        uint8_t* ptr = backing();
        address = (direct && ptr) ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(ptr + off)) : 0;
    }
    // Typed views store absolute byte offsets; ByteBuffer indices are slice-relative.
    uint8_t* backing() const { return hb ? reinterpret_cast<uint8_t*>(hb->elems.data()) : raw_ptr; }
    uint8_t* data() const { return backing() + offset; }
    McjByteBufferObj* view(int32_t index, int32_t length) const {
        auto* b = mcj_alloc<McjByteBufferObj>(hb, offset + index, length, is_direct, raw_ptr);
        b->big_endian = big_endian;
        b->read_only = read_only;
        return b;
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(hb); }
};

struct McjCharBufferObj : McjBufferBase {
    McjCharArray* hb = nullptr;
    McjByteBufferObj* byte_view = nullptr;
    int32_t byte_offset = 0;
    McjCharBufferObj(McjCharArray* arr, int32_t off, int32_t c, bool ro, bool array_backed = true)
        : McjBufferBase(&MCJ_CLS_java_nio_CharBuffer, c), hb(arr) {
        offset = off;
        read_only = ro;
        has_backing_array = (array_backed && arr != nullptr);
    }
    McjCharBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(&MCJ_CLS_java_nio_CharBuffer, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = bb->is_direct;
        read_only = bb->read_only;
        uint8_t* ptr = (is_direct && bb) ? bb->backing() : nullptr;
        address = ptr ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(ptr + boff)) : 0;
    }
    uint16_t get_at(int32_t i) const {
        if (hb) return hb->elems[static_cast<size_t>(offset + i)];
        return rd_u16(byte_view->backing() + byte_offset + i * 2, big_endian);
    }
    void put_at(int32_t i, uint16_t v) {
        if (hb) { hb->elems[static_cast<size_t>(offset + i)] = v; return; }
        wr_u16(byte_view->backing() + byte_offset + i * 2, v, big_endian);
    }
    int32_t j_charSequenceLength() override { return lim - pos; }
    uint16_t j_charSequenceCharAt(int32_t idx) override {
        if (idx < 0 || idx >= lim - pos) mcj_throw_ioobe();
        return get_at(pos + idx);
    }
    McjString* j_toString() override {
        std::u16string s(static_cast<size_t>(lim - pos), u'\0');
        for (int32_t i = 0; i < lim - pos; ++i) s[static_cast<size_t>(i)] = static_cast<char16_t>(get_at(pos + i));
        return mcj_str_from_u16(std::move(s));
    }
    bool j_equals(McjObj* other) override {
        if (this == other) return true;
        auto* o = dynamic_cast<McjCharBufferObj*>(other);
        if (!o) return false;
        int32_t n = lim - pos;
        if (n != o->lim - o->pos) return false;
        for (int32_t i = 0; i < n; ++i) {
            if (get_at(pos + i) != o->get_at(o->pos + i)) return false;
        }
        return true;
    }
    int32_t j_hashCode() override {
        uint32_t h = 1;
        for (int32_t i = lim - 1; i >= pos; --i) h = 31u * h + get_at(i);
        return static_cast<int32_t>(h);
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(hb); v.visit(byte_view); }
};

struct McjIntBufferObj : McjBufferBase {
    McjIntArray* hb = nullptr;
    McjByteBufferObj* byte_view = nullptr;
    int32_t byte_offset = 0;
    McjIntBufferObj(McjIntArray* arr, int32_t off, int32_t c, bool ro)
        : McjBufferBase(&MCJ_CLS_java_nio_IntBuffer, c), hb(arr) {
        offset = off;
        read_only = ro;
        has_backing_array = (arr != nullptr);
    }
    McjIntBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(&MCJ_CLS_java_nio_IntBuffer, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = bb->is_direct;
        read_only = bb->read_only;
        uint8_t* ptr = (is_direct && bb) ? bb->backing() : nullptr;
        address = ptr ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(ptr + boff)) : 0;
    }
    int32_t get_at(int32_t i) const {
        if (hb) return hb->elems[static_cast<size_t>(offset + i)];
        return static_cast<int32_t>(rd_u32(byte_view->backing() + byte_offset + i * 4, big_endian));
    }
    void put_at(int32_t i, int32_t v) {
        if (hb) { hb->elems[static_cast<size_t>(offset + i)] = v; return; }
        wr_u32(byte_view->backing() + byte_offset + i * 4, static_cast<uint32_t>(v), big_endian);
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(hb); v.visit(byte_view); }
};

static std::string normalize_path(const std::string& p) {
    if (p.empty()) return "";
    std::string out = p;
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

static void check_buf_range(int32_t arr_len, int32_t off, int32_t len) {
    if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > arr_len) mcj_throw_ioobe();
}

} // namespace

namespace mcj_rt_internal {
std::string charset_canonical_name(McjObj* cs) {
    if (!cs) return "UTF-8";
    return static_cast<McjCharsetObj*>(cs)->canonical;
}
McjObj* create_default_sys_in() { return new McjStdInStream(); }
McjObj* create_default_sys_out() { return new McjPrintStream(&MCJ_CLS_java_io_PrintStream, nullptr, true, 1); }
McjObj* create_default_sys_err() { return new McjPrintStream(&MCJ_CLS_java_io_PrintStream, nullptr, true, 2); }
} // namespace mcj_rt_internal

// ===========================================================================
// 1. Base InputStream / OutputStream / Reader / Writer / Filter / PrintStream
// ===========================================================================
int32_t McjInputStream::is_read() {
    if (klass && klass->hooks && klass->hooks->is_read) return klass->hooks->is_read(this);
    return -1;
}
int32_t McjInputStream::is_read_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->is_read_buf) return klass->hooks->is_read_buf(this, b, off, len);
    if (len == 0) return 0;
    int32_t c = is_read();
    if (c == -1) return -1;
    b->elems[static_cast<size_t>(off)] = static_cast<int8_t>(c);
    int32_t i = 1;
    for (; i < len; ++i) {
        try { c = is_read(); } catch (McjObj*) { break; }
        if (c == -1) break;
        b->elems[static_cast<size_t>(off + i)] = static_cast<int8_t>(c);
    }
    return i;
}
int64_t McjInputStream::is_skip(int64_t n) {
    if (klass && klass->hooks && klass->hooks->is_skip) return klass->hooks->is_skip(this, n);
    if (n <= 0) return 0;
    int64_t remaining = n;
    auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 2048);
    while (remaining > 0) {
        int32_t nr = is_read_buf(tmp, 0, static_cast<int32_t>(std::min<int64_t>(2048, remaining)));
        if (nr <= 0) break;
        remaining -= nr;
    }
    return n - remaining;
}
int32_t McjInputStream::is_available() {
    if (klass && klass->hooks && klass->hooks->is_available) return klass->hooks->is_available(this);
    return 0;
}
void McjInputStream::is_close() {
    if (klass && klass->hooks && klass->hooks->is_close) { klass->hooks->is_close(this); return; }
}
void McjInputStream::is_mark(int32_t rl) {
    if (klass && klass->hooks && klass->hooks->is_mark) { klass->hooks->is_mark(this, rl); return; }
}
void McjInputStream::is_reset() {
    if (klass && klass->hooks && klass->hooks->is_reset) { klass->hooks->is_reset(this); return; }
    mcj_throw_ioe("mark/reset not supported");
}
bool McjInputStream::is_mark_supported() {
    if (klass && klass->hooks && klass->hooks->is_mark_supported) return klass->hooks->is_mark_supported(this) != 0;
    return false;
}

void McjOutputStream::os_write(int32_t b) {
    if (klass && klass->hooks && klass->hooks->os_write) { klass->hooks->os_write(this, b); return; }
}
void McjOutputStream::os_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->os_write_buf) { klass->hooks->os_write_buf(this, b, off, len); return; }
    for (int32_t i = 0; i < len; ++i) os_write(static_cast<uint8_t>(b->elems[static_cast<size_t>(off + i)]));
}
void McjOutputStream::os_flush() {
    if (klass && klass->hooks && klass->hooks->os_flush) { klass->hooks->os_flush(this); return; }
}
void McjOutputStream::os_close() {
    if (klass && klass->hooks && klass->hooks->os_close) { klass->hooks->os_close(this); return; }
}

int32_t McjReader::rdr_read() {
    if (klass && klass->hooks && klass->hooks->rdr_read) return klass->hooks->rdr_read(this);
    return -1;
}
int32_t McjReader::rdr_read_buf(McjCharArray* cbuf, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->rdr_read_buf) return klass->hooks->rdr_read_buf(this, cbuf, off, len);
    if (len == 0) return 0;
    int32_t c = rdr_read();
    if (c == -1) return -1;
    cbuf->elems[static_cast<size_t>(off)] = static_cast<uint16_t>(c);
    int32_t i = 1;
    for (; i < len; ++i) {
        c = rdr_read();
        if (c == -1) break;
        cbuf->elems[static_cast<size_t>(off + i)] = static_cast<uint16_t>(c);
    }
    return i;
}
bool McjReader::rdr_ready() {
    if (klass && klass->hooks && klass->hooks->rdr_ready) return klass->hooks->rdr_ready(this) != 0;
    return false;
}
void McjReader::rdr_close() {
    if (klass && klass->hooks && klass->hooks->rdr_close) { klass->hooks->rdr_close(this); return; }
}

void McjWriter::wr_write_char(int32_t c) {
    if (klass && klass->hooks && klass->hooks->wr_write_char) { klass->hooks->wr_write_char(this, c); return; }
}
void McjWriter::wr_write_buf(McjCharArray* cbuf, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->wr_write_buf) { klass->hooks->wr_write_buf(this, cbuf, off, len); return; }
    for (int32_t i = 0; i < len; ++i) wr_write_char(cbuf->elems[static_cast<size_t>(off + i)]);
}
void McjWriter::wr_write_str(McjString* s, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->wr_write_str) { klass->hooks->wr_write_str(this, s, off, len); return; }
    for (int32_t i = 0; i < len; ++i) wr_write_char(static_cast<uint16_t>(s->data[static_cast<size_t>(off + i)]));
}
void McjWriter::wr_flush() {
    if (klass && klass->hooks && klass->hooks->wr_flush) { klass->hooks->wr_flush(this); return; }
}
void McjWriter::wr_close() {
    if (klass && klass->hooks && klass->hooks->wr_close) { klass->hooks->wr_close(this); return; }
}

int32_t McjByteArrayIS::bais_read() {
    if (pos >= count) return -1;
    mcj_check_null(buf);
    if (pos < 0 || pos >= buf->length) mcj_throw_aioobe(pos, buf->length);
    return static_cast<uint8_t>(buf->elems[static_cast<size_t>(pos++)]);
}
int32_t McjByteArrayIS::bais_read_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (pos >= count) return -1;
    int64_t avail = static_cast<int64_t>(count) - static_cast<int64_t>(pos);
    int32_t n = static_cast<int32_t>(std::min<int64_t>(len, avail));
    if (n <= 0) return 0;
    mcj_check_null(buf);
    if (pos < 0 || pos > buf->length - n) mcj_throw_aioobe(pos < 0 ? pos : pos + n - 1, buf->length);
    std::memmove(b->elems.data() + off, buf->elems.data() + pos, static_cast<size_t>(n));
    pos += n;
    return n;
}
int64_t McjByteArrayIS::bais_skip(int64_t n) {
    int64_t k = std::max<int64_t>(0, static_cast<int64_t>(count) - static_cast<int64_t>(pos));
    if (n < k) k = (n < 0) ? 0 : n;
    pos = static_cast<int32_t>(static_cast<int64_t>(pos) + k);
    return k;
}
int32_t McjByteArrayIS::bais_available() const {
    int64_t d = static_cast<int64_t>(count) - static_cast<int64_t>(pos);
    return d > 0 ? static_cast<int32_t>(std::min<int64_t>(d, INT32_MAX)) : 0;
}
void McjByteArrayIS::bais_mark(int32_t) { mark_pos = pos; }
void McjByteArrayIS::bais_reset() { pos = mark_pos; }
int32_t McjByteArrayIS::is_read() {
    if (klass && klass->hooks && klass->hooks->is_read) return klass->hooks->is_read(this);
    return bais_read();
}
int32_t McjByteArrayIS::is_read_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->is_read_buf) return klass->hooks->is_read_buf(this, b, off, len);
    return bais_read_buf(b, off, len);
}
int64_t McjByteArrayIS::is_skip(int64_t n) {
    if (klass && klass->hooks && klass->hooks->is_skip) return klass->hooks->is_skip(this, n);
    return bais_skip(n);
}
int32_t McjByteArrayIS::is_available() {
    if (klass && klass->hooks && klass->hooks->is_available) return klass->hooks->is_available(this);
    return bais_available();
}
void McjByteArrayIS::is_mark(int32_t rl) {
    if (klass && klass->hooks && klass->hooks->is_mark) { klass->hooks->is_mark(this, rl); return; }
    bais_mark(rl);
}
void McjByteArrayIS::is_reset() {
    if (klass && klass->hooks && klass->hooks->is_reset) { klass->hooks->is_reset(this); return; }
    bais_reset();
}
bool McjByteArrayIS::is_mark_supported() {
    if (klass && klass->hooks && klass->hooks->is_mark_supported) return klass->hooks->is_mark_supported(this) != 0;
    return true;
}
void McjByteArrayIS::mcj_trace(McjGcVisitor& v) { v.visit(buf); }

void McjByteArrayOS::baos_ensure_capacity(int32_t min_cap) {
    McjGcKeep _ks(this);
    int32_t old_cap = buf ? buf->length : 0;
    if (buf && min_cap <= old_cap) return;
    constexpr int32_t kMaxArr = INT32_MAX - 8;
    if (min_cap < 0) mcj_throw_oom("Requested array size exceeds VM limit");
    int64_t grown = static_cast<int64_t>(old_cap) * 2;
    if (grown < 32 && old_cap == 0) grown = 32;
    if (grown < min_cap) grown = min_cap;
    if (grown > kMaxArr) grown = (min_cap > kMaxArr) ? INT32_MAX : kMaxArr;
    int32_t new_cap = static_cast<int32_t>(grown);
    auto* nb = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, new_cap);
    if (buf && count > 0) {
        int32_t n = std::min(count, buf->length);
        std::memcpy(nb->elems.data(), buf->elems.data(), static_cast<size_t>(n));
    }
    buf = nb;
}
void McjByteArrayOS::baos_write(int32_t b) {
    if (count < 0) mcj_throw_aioobe(count, buf ? buf->length : 0);
    if (count == INT32_MAX) mcj_throw_oom("Requested array size exceeds VM limit");
    baos_ensure_capacity(count + 1);
    buf->elems[static_cast<size_t>(count++)] = static_cast<int8_t>(b);
}
void McjByteArrayOS::baos_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (len == 0) return;
    if (count < 0) mcj_throw_aioobe(count, buf ? buf->length : 0);
    int64_t need = static_cast<int64_t>(count) + static_cast<int64_t>(len);
    if (need > INT32_MAX) mcj_throw_oom("Requested array size exceeds VM limit");
    McjGcKeep _ks(this), _kb(b);
    baos_ensure_capacity(static_cast<int32_t>(need));
    std::memmove(buf->elems.data() + count, b->elems.data() + off, static_cast<size_t>(len));
    count = static_cast<int32_t>(need);
}
void McjByteArrayOS::os_write(int32_t b) {
    if (klass && klass->hooks && klass->hooks->os_write) { klass->hooks->os_write(this, b); return; }
    baos_write(b);
}
void McjByteArrayOS::os_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->os_write_buf) { klass->hooks->os_write_buf(this, b, off, len); return; }
    baos_write_buf(b, off, len);
}
McjString* McjByteArrayOS::baos_to_string() const {
    if (!buf || count <= 0) return mcj_str_literal("", 0);
    size_t n = static_cast<size_t>(std::min(count, buf->length));
    return mcj_str_from_utf8(reinterpret_cast<const char*>(buf->elems.data()), n);
}
McjString* McjByteArrayOS::j_toString() {
    if (klass && klass->hooks && klass->hooks->j_toString) {
        return static_cast<McjString*>(klass->hooks->j_toString(this));
    }
    return baos_to_string();
}
void McjByteArrayOS::mcj_trace(McjGcVisitor& v) { v.visit(buf); }

int32_t McjFilterInputStream::is_read() {
    if (klass && klass->hooks && klass->hooks->is_read) return klass->hooks->is_read(this);
    return in ? in->is_read() : -1;
}
int32_t McjFilterInputStream::is_read_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->is_read_buf) return klass->hooks->is_read_buf(this, b, off, len);
    return in ? in->is_read_buf(b, off, len) : -1;
}
int64_t McjFilterInputStream::is_skip(int64_t n) {
    if (klass && klass->hooks && klass->hooks->is_skip) return klass->hooks->is_skip(this, n);
    return in ? in->is_skip(n) : 0;
}
int32_t McjFilterInputStream::is_available() {
    if (klass && klass->hooks && klass->hooks->is_available) return klass->hooks->is_available(this);
    return in ? in->is_available() : 0;
}
void McjFilterInputStream::is_close() {
    if (klass && klass->hooks && klass->hooks->is_close) { klass->hooks->is_close(this); return; }
    if (in) in->is_close();
}
void McjFilterInputStream::is_mark(int32_t rl) {
    if (klass && klass->hooks && klass->hooks->is_mark) { klass->hooks->is_mark(this, rl); return; }
    if (in) in->is_mark(rl);
}
void McjFilterInputStream::is_reset() {
    if (klass && klass->hooks && klass->hooks->is_reset) { klass->hooks->is_reset(this); return; }
    if (in) in->is_reset();
}
bool McjFilterInputStream::is_mark_supported() {
    if (klass && klass->hooks && klass->hooks->is_mark_supported) return klass->hooks->is_mark_supported(this) != 0;
    return in ? in->is_mark_supported() : false;
}
void McjFilterInputStream::mcj_trace(McjGcVisitor& v) { v.visit(in); }

void McjFilterOutputStream::os_write(int32_t b) {
    if (klass && klass->hooks && klass->hooks->os_write) { klass->hooks->os_write(this, b); return; }
    if (out) out->os_write(b);
}
void McjFilterOutputStream::os_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->os_write_buf) { klass->hooks->os_write_buf(this, b, off, len); return; }
    if (out) out->os_write_buf(b, off, len);
}
void McjFilterOutputStream::os_flush() {
    if (klass && klass->hooks && klass->hooks->os_flush) { klass->hooks->os_flush(this); return; }
    if (out) out->os_flush();
}
void McjFilterOutputStream::os_close() {
    if (klass && klass->hooks && klass->hooks->os_close) { klass->hooks->os_close(this); return; }
    if (out) { out->os_flush(); out->os_close(); }
}
void McjFilterOutputStream::mcj_trace(McjGcVisitor& v) { v.visit(out); }

void McjDataOutputStream::os_write(int32_t b) {
    if (klass && klass->hooks && klass->hooks->os_write) { klass->hooks->os_write(this, b); return; }
    if (out) out->os_write(b);
    if (written < INT32_MAX) ++written;
}
void McjDataOutputStream::os_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->os_write_buf) { klass->hooks->os_write_buf(this, b, off, len); return; }
    if (out) out->os_write_buf(b, off, len);
    int64_t next = static_cast<int64_t>(written) + static_cast<int64_t>(len);
    written = (next > INT32_MAX || next < 0) ? INT32_MAX : static_cast<int32_t>(next);
}

namespace {
std::mutex g_stdout_raw_mu;
std::string g_stdout_raw_buf;
void flush_stdout_raw_buf() {
    std::lock_guard<std::mutex> lk(g_stdout_raw_mu);
    if (!g_stdout_raw_buf.empty()) {
        std::fwrite(g_stdout_raw_buf.data(), 1, g_stdout_raw_buf.size(), stdout);
        g_stdout_raw_buf.clear();
    }
}
} // namespace

void McjPrintStream::os_write(int32_t b) {
    if (klass && klass->hooks && klass->hooks->os_write) { klass->hooks->os_write(this, b); return; }
    // OpenJDK System.out wraps a BufferedOutputStream so single-byte writes stay buffered until newline/flush.
    if (std_fd == 1) {
        if (b == '\n') {
            flush_stdout_raw_buf();
            std::fputc('\n', stdout);
            if (auto_flush) std::fflush(stdout);
        } else {
            std::lock_guard<std::mutex> lk(g_stdout_raw_mu);
            g_stdout_raw_buf.push_back(static_cast<char>(b & 0xFF));
            if (g_stdout_raw_buf.size() >= 8192) {
                std::fwrite(g_stdout_raw_buf.data(), 1, g_stdout_raw_buf.size(), stdout);
                g_stdout_raw_buf.clear();
            }
        }
        return;
    }
    if (std_fd == 2) { std::fputc(b & 0xFF, stderr); if (auto_flush && b == '\n') std::fflush(stderr); return; }
    if (out) { out->os_write(b); if (auto_flush && b == '\n') out->os_flush(); }
}
void McjPrintStream::os_write_buf(McjByteArray* b, int32_t off, int32_t len) {
    if (klass && klass->hooks && klass->hooks->os_write_buf) { klass->hooks->os_write_buf(this, b, off, len); return; }
    if (len <= 0) return;
    if (std_fd == 1) { flush_stdout_raw_buf(); std::fwrite(b->elems.data() + off, 1, static_cast<size_t>(len), stdout); if (auto_flush) std::fflush(stdout); return; }
    if (std_fd == 2) { std::fwrite(b->elems.data() + off, 1, static_cast<size_t>(len), stderr); if (auto_flush) std::fflush(stderr); return; }
    if (out) { out->os_write_buf(b, off, len); if (auto_flush) out->os_flush(); }
}
void McjPrintStream::os_flush() {
    if (klass && klass->hooks && klass->hooks->os_flush) { klass->hooks->os_flush(this); return; }
    if (std_fd == 1) { flush_stdout_raw_buf(); std::fflush(stdout); }
    else if (std_fd == 2) std::fflush(stderr);
    else if (out) out->os_flush();
}
void McjPrintStream::os_close() {
    if (klass && klass->hooks && klass->hooks->os_close) { klass->hooks->os_close(this); return; }
    os_flush();
    if (std_fd == 0 && out) out->os_close();
}
void McjPrintStream::ps_print_utf8(std::string_view sv) {
    if (sv.empty()) return;
    if (std_fd == 1) { flush_stdout_raw_buf(); std::fwrite(sv.data(), 1, sv.size(), stdout); if (auto_flush && sv.find('\n') != std::string_view::npos) std::fflush(stdout); return; }
    if (std_fd == 2) { std::fwrite(sv.data(), 1, sv.size(), stderr); if (auto_flush && sv.find('\n') != std::string_view::npos) std::fflush(stderr); return; }
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(sv.size()));
    std::memcpy(arr->elems.data(), sv.data(), sv.size());
    os_write_buf(arr, 0, arr->length);
}
void McjPrintStream::ps_println_utf8(std::string_view sv) {
    std::string line(sv);
    line.push_back('\n');
    ps_print_utf8(line);
    if (auto_flush) os_flush();
}

// ===========================================================================
// 2. Factories & Static Singletons
// ===========================================================================
McjObj* mcj_new_ByteArrayInputStream() { return mcj_alloc<McjByteArrayIS>(); }
McjObj* mcj_new_ByteArrayOutputStream() { return mcj_alloc<McjByteArrayOS>(); }
McjObj* mcj_new_FileInputStream() { return mcj_alloc<McjFileIS>(); }
McjObj* mcj_new_FileOutputStream() { return mcj_alloc<McjFileOS>(); }
McjObj* mcj_new_FilterInputStream() { return mcj_alloc<McjFilterInputStream>(); }
McjObj* mcj_new_FilterOutputStream() { return mcj_alloc<McjFilterOutputStream>(); }
McjObj* mcj_new_BufferedInputStream() { return mcj_alloc<McjBufferedIS>(); }
McjObj* mcj_new_BufferedOutputStream() { return mcj_alloc<McjBufferedOS>(); }
McjObj* mcj_new_DataInputStream() { return mcj_alloc<McjDataIS>(); }
McjObj* mcj_new_DataOutputStream() { return mcj_alloc<McjDataOutputStream>(); }
McjObj* mcj_new_PrintStream() { return mcj_alloc<McjPrintStream>(); }
McjObj* mcj_new_InputStreamReader() { return mcj_alloc<McjISR>(); }
McjObj* mcj_new_OutputStreamWriter() { return mcj_alloc<McjOSW>(); }
McjObj* mcj_new_BufferedReader() { return mcj_alloc<McjBufferedRdr>(); }
McjObj* mcj_new_BufferedWriter() { return mcj_alloc<McjBufferedWr>(); }
McjObj* mcj_new_StringReader() { return mcj_alloc<McjStringRdr>(); }
McjObj* mcj_new_StringWriter() { return mcj_alloc<McjStringWr>(); }
McjObj* mcj_new_FileReader() { return mcj_alloc<McjISR>(&MCJ_CLS_java_io_FileReader); }
McjObj* mcj_new_FileWriter() { return mcj_alloc<McjOSW>(&MCJ_CLS_java_io_FileWriter); }
McjObj* mcj_new_PrintWriter() { return mcj_alloc<McjPrintWr>(); }
McjObj* mcj_new_File() { return mcj_alloc<McjFileObj>(); }
McjObj* mcj_new_FileDescriptor() { return mcj_alloc<McjFileDescriptorObj>(); }

#ifdef _WIN32
McjObj* mcj_file_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8("\\"); mcj_gc_pin_object(s); } return s; }
McjObj* mcj_file_path_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8(";"); mcj_gc_pin_object(s); } return s; }
#else
McjObj* mcj_file_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8("/"); mcj_gc_pin_object(s); } return s; }
McjObj* mcj_file_path_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8(":"); mcj_gc_pin_object(s); } return s; }
#endif
McjObj* mcj_charset_utf8() { static McjCharsetObj c("UTF-8"); return &c; }
McjObj* mcj_charset_iso8859_1() { static McjCharsetObj c("ISO-8859-1"); return &c; }
McjObj* mcj_charset_us_ascii() { static McjCharsetObj c("US-ASCII"); return &c; }
McjObj* mcj_charset_utf16() { static McjCharsetObj c("UTF-16"); return &c; }
McjObj* mcj_charset_utf16be() { static McjCharsetObj c("UTF-16BE"); return &c; }
McjObj* mcj_charset_utf16le() { static McjCharsetObj c("UTF-16LE"); return &c; }
McjObj* mcj_byte_order_big() { static McjByteOrderObj b(true); return &b; }
McjObj* mcj_byte_order_little() { static McjByteOrderObj b(false); return &b; }

// ===========================================================================
// 3. InputStream / OutputStream / DataStream / PrintStream API
// ===========================================================================
void rt_InputStream_init(McjObj* self) { mcj_check_null(self); }
int32_t rt_InputStream_read(McjObj* self) { return static_cast<McjInputStream*>(mcj_check_null(self))->is_read(); }
int32_t rt_InputStream_read_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    return static_cast<McjInputStream*>(mcj_check_null(self))->is_read_buf(arr, 0, arr->length);
}
int32_t rt_InputStream_read_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    return static_cast<McjInputStream*>(mcj_check_null(self))->is_read_buf(arr, off, len);
}
McjObj* rt_InputStream_readAllBytes(McjObj* self) {
    auto* is = static_cast<McjInputStream*>(mcj_check_null(self));
    std::vector<int8_t> out;
    auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 8192);
    while (true) {
        int32_t n = is->is_read_buf(tmp, 0, tmp->length);
        if (n <= 0) break;
        out.insert(out.end(), tmp->elems.begin(), tmp->elems.begin() + n);
    }
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(out.size()));
    arr->elems = std::move(out);
    return arr;
}
McjObj* rt_InputStream_readNBytes(McjObj* self, int32_t len) {
    if (len < 0) mcj_throw_iae("len < 0");
    auto* is = static_cast<McjInputStream*>(mcj_check_null(self));
    std::vector<int8_t> out;
    auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, std::min(len, 8192));
    while (static_cast<int32_t>(out.size()) < len) {
        int32_t want = std::min<int32_t>(len - static_cast<int32_t>(out.size()), tmp->length);
        int32_t n = is->is_read_buf(tmp, 0, want);
        if (n <= 0) break;
        out.insert(out.end(), tmp->elems.begin(), tmp->elems.begin() + n);
    }
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(out.size()));
    arr->elems = std::move(out);
    return arr;
}
int64_t rt_InputStream_skip(McjObj* self, int64_t n) { return static_cast<McjInputStream*>(mcj_check_null(self))->is_skip(n); }
int32_t rt_InputStream_available(McjObj* self) { return static_cast<McjInputStream*>(mcj_check_null(self))->is_available(); }
void rt_InputStream_close(McjObj* self) { static_cast<McjInputStream*>(mcj_check_null(self))->is_close(); }
void rt_InputStream_mark(McjObj* self, int32_t rl) { static_cast<McjInputStream*>(mcj_check_null(self))->is_mark(rl); }
void rt_InputStream_reset(McjObj* self) { static_cast<McjInputStream*>(mcj_check_null(self))->is_reset(); }
int32_t rt_InputStream_markSupported(McjObj* self) { return static_cast<McjInputStream*>(mcj_check_null(self))->is_mark_supported() ? 1 : 0; }
int64_t rt_InputStream_transferTo(McjObj* self, McjObj* out) {
    auto* is = static_cast<McjInputStream*>(mcj_check_null(self));
    auto* os = static_cast<McjOutputStream*>(mcj_check_null(out));
    auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 8192);
    int64_t total = 0;
    while (true) {
        int32_t n = is->is_read_buf(tmp, 0, tmp->length);
        if (n <= 0) break;
        os->os_write_buf(tmp, 0, n);
        total += n;
    }
    return total;
}

void rt_BAIS_init_B(McjObj* self, McjObj* buf) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf));
    rt_BAIS_init_BII(self, arr, 0, arr->length);
}
void rt_BAIS_init_BII(McjObj* self, McjObj* buf, int32_t off, int32_t len) {
    auto* is = static_cast<McjByteArrayIS*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf));
    is->buf = arr;
    is->pos = off;
    is->mark_pos = off;
    int64_t end = static_cast<int64_t>(off) + static_cast<int64_t>(len);
    end = std::max<int64_t>(end, INT32_MIN);
    is->count = static_cast<int32_t>(std::min<int64_t>(end, arr->length));
}
void rt_FIS_init_S(McjObj* self, McjObj* path) {
    auto* is = static_cast<McjFileIS*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(path))->to_utf8();
    int fd = mcj_io_open(p.c_str(), O_RDONLY, 0);
    if (fd < 0) mcj_throw_fnfe((p + " (No such file or directory)").c_str());
    auto sfd = std::make_shared<McjSharedFd>();
    sfd->fd = fd;
    sfd->writable = false;
    is->sfd = std::move(sfd);
}
void rt_FIS_init_File(McjObj* self, McjObj* file) { rt_FIS_init_S(self, rt_File_getPath(file)); }
McjObj* rt_FIS_getFD(McjObj* self) {
    auto* is = static_cast<McjFileIS*>(mcj_check_null(self));
    int32_t cur_fd = -1;
    if (is->sfd) {
        std::lock_guard<std::mutex> lk(is->sfd->mu);
        cur_fd = static_cast<int32_t>(is->sfd->fd);
    }
    if (!is->fd_obj) {
        McjGcKeep _ki(is);
        is->fd_obj = mcj_alloc<McjFileDescriptorObj>(cur_fd);
    } else {
        is->fd_obj->fd = cur_fd;
    }
    return is->fd_obj;
}
void rt_FilterIS_init(McjObj* self, McjObj* in) { static_cast<McjFilterInputStream*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(in); }
static bool is_direct_filter_is(McjObj* self) {
    if (!self || !self->klass) return false;
    for (const McjClassInfo* p = self->klass; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_FILTER_INPUTSTREAM) return true;
        if (p->cls_id < MCJ_CID_USER_BASE) return false;
    }
    return false;
}
static bool is_direct_filter_os(McjObj* self) {
    if (!self || !self->klass) return false;
    for (const McjClassInfo* p = self->klass; p; p = p->super_class) {
        if (p->cls_id == MCJ_CID_FILTER_OUTPUTSTREAM) return true;
        if (p->cls_id < MCJ_CID_USER_BASE) return false;
    }
    return false;
}
int32_t rt_FilterIS_read(McjObj* self) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) return f->is_read();
    return f->in ? f->in->is_read() : -1;
}
int32_t rt_FilterIS_read_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    return rt_InputStream_read_BII(self, b, 0, arr->length);
}
int32_t rt_FilterIS_read_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    if (!is_direct_filter_is(self)) return f->is_read_buf(arr, off, len);
    return f->in ? f->in->is_read_buf(arr, off, len) : -1;
}
int64_t rt_FilterIS_skip(McjObj* self, int64_t n) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) return f->is_skip(n);
    return f->in ? f->in->is_skip(n) : 0;
}
int32_t rt_FilterIS_available(McjObj* self) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) return f->is_available();
    return f->in ? f->in->is_available() : 0;
}
void rt_FilterIS_close(McjObj* self) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) { f->is_close(); return; }
    if (f->in) f->in->is_close();
}
void rt_FilterIS_mark(McjObj* self, int32_t rl) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) { f->is_mark(rl); return; }
    if (f->in) f->in->is_mark(rl);
}
void rt_FilterIS_reset(McjObj* self) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) { f->is_reset(); return; }
    if (f->in) f->in->is_reset();
}
int32_t rt_FilterIS_markSupported(McjObj* self) {
    auto* f = static_cast<McjFilterInputStream*>(mcj_check_null(self));
    if (!is_direct_filter_is(self)) return f->is_mark_supported() ? 1 : 0;
    return (f->in && f->in->is_mark_supported()) ? 1 : 0;
}
void rt_BIS_init(McjObj* self, McjObj* in) { rt_BIS_init_I(self, in, 8192); }
void rt_BIS_init_I(McjObj* self, McjObj* in, int32_t sz) {
    if (sz <= 0) mcj_throw_iae("Buffer size <= 0");
    auto* b = static_cast<McjBufferedIS*>(mcj_check_null(self));
    b->in = static_cast<McjInputStream*>(in);
    b->buf.resize(static_cast<size_t>(sz));
}
void rt_DIS_init(McjObj* self, McjObj* in) { static_cast<McjFilterInputStream*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(in); }

static uint8_t dis_read_u8(McjObj* self) {
    int32_t c = rt_InputStream_read(self);
    if (c < 0) mcj_throw_eofe();
    return static_cast<uint8_t>(c);
}
void rt_DIS_readFully_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_DIS_readFully_BII(self, arr, 0, arr->length);
}
void rt_DIS_readFully_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    int32_t got = 0;
    while (got < len) {
        int32_t n = rt_InputStream_read_BII(self, arr, off + got, len - got);
        if (n < 0) mcj_throw_eofe();
        got += n;
    }
}
int32_t rt_DIS_readBoolean(McjObj* self) { return dis_read_u8(self) != 0 ? 1 : 0; }
int32_t rt_DIS_readByte(McjObj* self) { return static_cast<int8_t>(dis_read_u8(self)); }
int32_t rt_DIS_readUnsignedByte(McjObj* self) { return dis_read_u8(self); }
int32_t rt_DIS_readShort(McjObj* self) {
    uint16_t v = (uint16_t(dis_read_u8(self)) << 8) | dis_read_u8(self);
    return static_cast<int16_t>(v);
}
int32_t rt_DIS_readUnsignedShort(McjObj* self) {
    return (int32_t(dis_read_u8(self)) << 8) | dis_read_u8(self);
}
int32_t rt_DIS_readChar(McjObj* self) { return rt_DIS_readUnsignedShort(self); }
int32_t rt_DIS_readInt(McjObj* self) {
    uint32_t b0 = dis_read_u8(self), b1 = dis_read_u8(self), b2 = dis_read_u8(self), b3 = dis_read_u8(self);
    return static_cast<int32_t>((b0 << 24) | (b1 << 16) | (b2 << 8) | b3);
}
int64_t rt_DIS_readLong(McjObj* self) {
    uint64_t hi = static_cast<uint32_t>(rt_DIS_readInt(self));
    uint64_t lo = static_cast<uint32_t>(rt_DIS_readInt(self));
    return static_cast<int64_t>((hi << 32) | lo);
}
float rt_DIS_readFloat(McjObj* self) { return mcj_bits_to_float(static_cast<uint32_t>(rt_DIS_readInt(self))); }
double rt_DIS_readDouble(McjObj* self) { return mcj_bits_to_double(static_cast<uint64_t>(rt_DIS_readLong(self))); }
McjObj* rt_DIS_readUTF(McjObj* self) {
    int32_t utflen = rt_DIS_readUnsignedShort(self);
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, utflen);
    rt_DIS_readFully_BII(self, arr, 0, utflen);
    return mcj_str_from_mutf8(reinterpret_cast<const char*>(arr->elems.data()), static_cast<size_t>(utflen));
}
int32_t rt_DIS_skipBytes(McjObj* self, int32_t n) {
    int32_t total = 0;
    while (total < n) {
        int32_t cur = static_cast<int32_t>(rt_InputStream_skip(self, n - total));
        if (cur <= 0) break;
        total += cur;
    }
    return total;
}

void rt_OutputStream_init(McjObj* self) { mcj_check_null(self); }
void rt_OutputStream_write_I(McjObj* self, int32_t b) { static_cast<McjOutputStream*>(mcj_check_null(self))->os_write(b); }
void rt_OutputStream_write_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    static_cast<McjOutputStream*>(mcj_check_null(self))->os_write_buf(arr, 0, arr->length);
}
void rt_OutputStream_write_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    static_cast<McjOutputStream*>(mcj_check_null(self))->os_write_buf(arr, off, len);
}
void rt_OutputStream_flush(McjObj* self) { static_cast<McjOutputStream*>(mcj_check_null(self))->os_flush(); }
void rt_OutputStream_close(McjObj* self) { static_cast<McjOutputStream*>(mcj_check_null(self))->os_close(); }

void rt_BAOS_init(McjObj* self) { rt_BAOS_init_I(self, 32); }
void rt_BAOS_init_I(McjObj* self, int32_t cap) {
    if (cap < 0) mcj_throw_iae("Negative initial size");
    auto* b = static_cast<McjByteArrayOS*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    b->buf = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, cap);
    b->count = 0;
}
McjObj* rt_BAOS_toByteArray(McjObj* self) {
    auto* b = static_cast<McjByteArrayOS*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    int32_t n = (b->buf && b->count > 0) ? std::min(b->count, b->buf->length) : 0;
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, n);
    if (n > 0) std::memcpy(arr->elems.data(), b->buf->elems.data(), static_cast<size_t>(n));
    return arr;
}
int32_t rt_BAOS_size(McjObj* self) { return static_cast<McjByteArrayOS*>(mcj_check_null(self))->count; }
void rt_BAOS_reset(McjObj* self) { static_cast<McjByteArrayOS*>(mcj_check_null(self))->count = 0; }
McjObj* rt_BAOS_toString(McjObj* self) { return static_cast<McjByteArrayOS*>(mcj_check_null(self))->baos_to_string(); }
McjObj* rt_BAOS_toString_Cs(McjObj* self, McjObj* cs) {
    McjGcKeep _kc(cs);
    McjObj* bytes = rt_BAOS_toByteArray(self);
    McjGcKeep _kb(bytes);
    McjObj* s = mcj_new_String();
    McjGcKeep _ks(s);
    rt_String_init_BCs(s, bytes, cs);
    return s;
}
McjObj* rt_BAOS_toString_S(McjObj* self, McjObj* cs_name) {
    McjGcKeep _kc(cs_name);
    McjObj* bytes = rt_BAOS_toByteArray(self);
    McjGcKeep _kb(bytes);
    McjObj* s = mcj_new_String();
    McjGcKeep _ks(s);
    rt_String_init_BS(s, bytes, cs_name);
    return s;
}
McjObj* rt_BAOS_toString_I(McjObj* self, int32_t hibyte) {
    McjObj* bytes = rt_BAOS_toByteArray(self);
    McjGcKeep _kb(bytes);
    McjObj* s = mcj_new_String();
    McjGcKeep _ks(s);
    rt_String_init_BI(s, bytes, hibyte);
    return s;
}
void rt_BAOS_writeTo(McjObj* self, McjObj* out) {
    auto* b = static_cast<McjByteArrayOS*>(mcj_check_null(self));
    mcj_check_null(out);
    McjGcKeep _kb(b), _ko(out);
    if (b->buf && b->count > 0) {
        int32_t n = std::min(b->count, b->buf->length);
        rt_OutputStream_write_BII(out, b->buf, 0, n);
    }
}

void rt_FOS_init_S(McjObj* self, McjObj* path) { rt_FOS_init_SZ(self, path, 0); }
void rt_FOS_init_SZ(McjObj* self, McjObj* path, int32_t append) {
    auto* os = static_cast<McjFileOS*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(path))->to_utf8();
    int flags = O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC);
    int fd = mcj_io_open(p.c_str(), flags, 0644);
    if (fd < 0) mcj_throw_fnfe(p.c_str());
    if (append) (void)mcj_io_lseek(fd, 0, SEEK_END);
    auto sfd = std::make_shared<McjSharedFd>();
    sfd->fd = fd;
    sfd->writable = true;
    os->sfd = std::move(sfd);
}
void rt_FOS_init_File(McjObj* self, McjObj* file) { rt_FOS_init_SZ(self, rt_File_getPath(file), 0); }
void rt_FOS_init_FileZ(McjObj* self, McjObj* file, int32_t append) { rt_FOS_init_SZ(self, rt_File_getPath(file), append); }
McjObj* rt_FOS_getFD(McjObj* self) {
    auto* os = static_cast<McjFileOS*>(mcj_check_null(self));
    int32_t cur_fd = -1;
    if (os->sfd) {
        std::lock_guard<std::mutex> lk(os->sfd->mu);
        cur_fd = os->sfd->fd;
    }
    if (!os->fd_obj) {
        McjGcKeep _ko(os);
        os->fd_obj = mcj_alloc<McjFileDescriptorObj>(cur_fd);
    } else {
        os->fd_obj->fd = cur_fd;
    }
    return os->fd_obj;
}
void rt_FilterOS_init(McjObj* self, McjObj* out) { static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out = static_cast<McjOutputStream*>(out); }
void rt_FilterOS_write_I(McjObj* self, int32_t b) {
    auto* f = static_cast<McjFilterOutputStream*>(mcj_check_null(self));
    if (!is_direct_filter_os(self)) { f->os_write(b); return; }
    if (f->out) f->out->os_write(b);
}
void rt_FilterOS_write_B(McjObj* self, McjObj* b) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    rt_OutputStream_write_BII(self, b, 0, arr->length);
}
void rt_FilterOS_write_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* f = static_cast<McjFilterOutputStream*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    if (!is_direct_filter_os(self)) { f->os_write_buf(arr, off, len); return; }
    if (f->out) f->out->os_write_buf(arr, off, len);
}
void rt_FilterOS_flush(McjObj* self) {
    auto* f = static_cast<McjFilterOutputStream*>(mcj_check_null(self));
    if (!is_direct_filter_os(self)) { f->os_flush(); return; }
    if (f->out) f->out->os_flush();
}
void rt_FilterOS_close(McjObj* self) {
    auto* f = static_cast<McjFilterOutputStream*>(mcj_check_null(self));
    if (!is_direct_filter_os(self)) { f->os_close(); return; }
    if (f->out) { f->out->os_flush(); f->out->os_close(); }
}
void rt_BOS_init(McjObj* self, McjObj* out) { rt_BOS_init_I(self, out, 8192); }
void rt_BOS_init_I(McjObj* self, McjObj* out, int32_t sz) {
    if (sz <= 0) mcj_throw_iae("Buffer size <= 0");
    auto* b = static_cast<McjBufferedOS*>(mcj_check_null(self));
    b->out = static_cast<McjOutputStream*>(out);
    b->cap = static_cast<size_t>(sz);
}
static inline bool dos_try_write_baos_raw(McjOutputStream* self, const uint8_t* data, int32_t len) {
    if (self->klass != &MCJ_CLS_java_io_DataOutputStream) return false;
    auto* dos = static_cast<McjDataOutputStream*>(self);
    if (!dos->out || dos->out->klass != &MCJ_CLS_java_io_ByteArrayOutputStream) return false;
    auto* baos = static_cast<McjByteArrayOS*>(dos->out);
    if (len > 0) {
        if (baos->count < 0) mcj_throw_aioobe(baos->count, baos->buf ? baos->buf->length : 0);
        int64_t need = static_cast<int64_t>(baos->count) + static_cast<int64_t>(len);
        if (need > INT32_MAX) mcj_throw_oom("Requested array size exceeds VM limit");
        McjGcKeep _ks(self), _kb(baos);
        baos->baos_ensure_capacity(static_cast<int32_t>(need));
        std::memcpy(baos->buf->elems.data() + baos->count, data, static_cast<size_t>(len));
        baos->count = static_cast<int32_t>(need);
    }
    int64_t next = static_cast<int64_t>(dos->written) + static_cast<int64_t>(len);
    dos->written = (next > INT32_MAX || next < 0) ? INT32_MAX : static_cast<int32_t>(next);
    return true;
}
void rt_DOS_init(McjObj* self, McjObj* out) { static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out = static_cast<McjOutputStream*>(out); }
void rt_DOS_writeBoolean(McjObj* self, int32_t v) { rt_OutputStream_write_I(self, v ? 1 : 0); }
void rt_DOS_writeByte(McjObj* self, int32_t v) { rt_OutputStream_write_I(self, v & 0xFF); }
void rt_DOS_writeShort(McjObj* self, int32_t v) {
    auto* os = static_cast<McjOutputStream*>(mcj_check_null(self));
    uint8_t b[2] = { static_cast<uint8_t>((v >> 8) & 0xFF), static_cast<uint8_t>(v & 0xFF) };
    if (dos_try_write_baos_raw(os, b, 2)) return;
    os->os_write(b[0]);
    os->os_write(b[1]);
}
void rt_DOS_writeChar(McjObj* self, int32_t v) { rt_DOS_writeShort(self, v); }
void rt_DOS_writeInt(McjObj* self, int32_t v) {
    auto* os = static_cast<McjOutputStream*>(mcj_check_null(self));
    uint32_t u = static_cast<uint32_t>(v);
    uint8_t b[4] = {
        static_cast<uint8_t>((u >> 24) & 0xFFu),
        static_cast<uint8_t>((u >> 16) & 0xFFu),
        static_cast<uint8_t>((u >> 8) & 0xFFu),
        static_cast<uint8_t>(u & 0xFFu),
    };
    if (dos_try_write_baos_raw(os, b, 4)) return;
    for (uint8_t x : b) os->os_write(x);
}
void rt_DOS_writeLong(McjObj* self, int64_t v) {
    auto* os = static_cast<McjOutputStream*>(mcj_check_null(self));
    uint64_t u = static_cast<uint64_t>(v);
    uint8_t b[8] = {
        static_cast<uint8_t>((u >> 56) & 0xFFu),
        static_cast<uint8_t>((u >> 48) & 0xFFu),
        static_cast<uint8_t>((u >> 40) & 0xFFu),
        static_cast<uint8_t>((u >> 32) & 0xFFu),
        static_cast<uint8_t>((u >> 24) & 0xFFu),
        static_cast<uint8_t>((u >> 16) & 0xFFu),
        static_cast<uint8_t>((u >> 8) & 0xFFu),
        static_cast<uint8_t>(u & 0xFFu),
    };
    if (dos_try_write_baos_raw(os, b, 8)) return;
    for (uint8_t x : b) os->os_write(x);
}
void rt_DOS_writeFloat(McjObj* self, float v) { rt_DOS_writeInt(self, rt_Float_floatToIntBits(v)); }
void rt_DOS_writeDouble(McjObj* self, double v) { rt_DOS_writeLong(self, rt_Double_doubleToLongBits(v)); }
void rt_DOS_writeBytes(McjObj* self, McjObj* s) {
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    auto* os = static_cast<McjOutputStream*>(mcj_check_null(self));
    McjGcKeep _kself(os), _ks(str);
    const char16_t* u16 = str->data.data();
    const size_t n = str->data.size();
    if (os->klass == &MCJ_CLS_java_io_DataOutputStream) {
        auto* dos = static_cast<McjDataOutputStream*>(os);
        if (dos->out && dos->out->klass == &MCJ_CLS_java_io_ByteArrayOutputStream) {
            uint8_t chunk[512];
            size_t off = 0;
            while (off < n) {
                size_t k = std::min(n - off, sizeof(chunk));
                for (size_t i = 0; i < k; ++i) chunk[i] = static_cast<uint8_t>(u16[off + i] & 0xFFu);
                if (!dos_try_write_baos_raw(os, chunk, static_cast<int32_t>(k))) {
                    for (size_t i = off; i < n; ++i) os->os_write(u16[i] & 0xFF);
                    return;
                }
                off += k;
            }
            return;
        }
    }
    for (size_t i = 0; i < n; ++i) os->os_write(u16[i] & 0xFF);
}
static size_t encode_mutf8_tail(const char16_t* u16, size_t start, size_t n, uint8_t* dst, size_t p) {
    for (size_t j = start; j < n; ++j) {
        uint16_t c = static_cast<uint16_t>(u16[j]);
        if (c >= 0x0001u && c <= 0x007Fu) {
            dst[p++] = static_cast<uint8_t>(c);
        } else if (c > 0x07FFu) {
            dst[p++] = static_cast<uint8_t>(0xE0u | ((c >> 12) & 0x0Fu));
            dst[p++] = static_cast<uint8_t>(0x80u | ((c >> 6) & 0x3Fu));
            dst[p++] = static_cast<uint8_t>(0x80u | (c & 0x3Fu));
        } else {
            dst[p++] = static_cast<uint8_t>(0xC0u | ((c >> 6) & 0x1Fu));
            dst[p++] = static_cast<uint8_t>(0x80u | (c & 0x3Fu));
        }
    }
    return p;
}
void rt_DOS_writeUTF(McjObj* self, McjObj* s) {
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    auto* out_self = static_cast<McjOutputStream*>(mcj_check_null(self));
    McjGcKeep _kself(out_self), _ks(str);
    const char16_t* u16 = str->data.data();
    const size_t n = str->data.size();
    if (n > 65535u) mcj_throw_utf_data_format("encoded string too long");

    constexpr size_t kStackPayload = 512u;
    uint8_t stack_buf[2u + kStackPayload];
    std::vector<uint8_t> heap_buf;
    uint8_t* dst = stack_buf;
    size_t utflen = 0;

    if (n <= kStackPayload) {
        // Single-pass fast path for non-NUL ASCII strings fitting on the stack.
        size_t i = 0;
        for (; i < n; ++i) {
            uint16_t c = static_cast<uint16_t>(u16[i]);
            if (c == 0u || c > 0x007Fu) break;
            stack_buf[2u + i] = static_cast<uint8_t>(c);
        }
        if (i == n) {
            utflen = n;
        } else {
            utflen = i;
            for (size_t j = i; j < n; ++j) {
                uint16_t c = static_cast<uint16_t>(u16[j]);
                if (c >= 0x0001u && c <= 0x007Fu) utflen += 1u;
                else if (c > 0x07FFu) utflen += 3u;
                else utflen += 2u;
            }
            if (utflen > 65535u) mcj_throw_utf_data_format("encoded string too long");
            if (utflen > kStackPayload) {
                heap_buf.resize(2u + utflen);
                if (i > 0) std::memcpy(heap_buf.data() + 2u, stack_buf + 2u, i);
                dst = heap_buf.data();
            }
            encode_mutf8_tail(u16, i, n, dst, 2u + i);
        }
    } else {
        for (size_t j = 0; j < n; ++j) {
            uint16_t c = static_cast<uint16_t>(u16[j]);
            if (c >= 0x0001u && c <= 0x007Fu) utflen += 1u;
            else if (c > 0x07FFu) utflen += 3u;
            else utflen += 2u;
        }
        if (utflen > 65535u) mcj_throw_utf_data_format("encoded string too long");
        heap_buf.resize(2u + utflen);
        dst = heap_buf.data();
        encode_mutf8_tail(u16, 0u, n, dst, 2u);
    }

    dst[0] = static_cast<uint8_t>((utflen >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(utflen & 0xFFu);
    const int32_t total = static_cast<int32_t>(2u + utflen);
    if (dos_try_write_baos_raw(out_self, dst, total)) return;
    if (out_self->klass == &MCJ_CLS_java_io_ObjectOutputStream) {
        // Preserve BlockDataOutputStream copy=true buffering semantics (no eager
        // direct flush when pos == 0 && total >= 1024) without allocating a byte[].
        for (int32_t k = 0; k < total; ++k) out_self->os_write(dst[k]);
        return;
    }
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, total);
    McjGcKeep _ka(arr);
    std::memcpy(arr->elems.data(), dst, static_cast<size_t>(total));
    out_self->os_write_buf(arr, 0, total);
}
int32_t rt_DOS_size(McjObj* self) { return static_cast<McjDataOutputStream*>(mcj_check_null(self))->written; }
int32_t rt_DOS_get_written(McjObj* self) { return static_cast<McjDataOutputStream*>(mcj_check_null(self))->written; }
void rt_DOS_set_written(McjObj* self, int32_t v) { static_cast<McjDataOutputStream*>(mcj_check_null(self))->written = v; }
McjObj* rt_FilterIS_get_in(McjObj* self) { return static_cast<McjFilterInputStream*>(mcj_check_null(self))->in; }
void rt_FilterIS_set_in(McjObj* self, McjObj* v) { static_cast<McjFilterInputStream*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(v); }
McjObj* rt_FilterOS_get_out(McjObj* self) { return static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out; }
void rt_FilterOS_set_out(McjObj* self, McjObj* v) { static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out = static_cast<McjOutputStream*>(v); }
int32_t rt_BAIS_read(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->bais_read(); }
int32_t rt_BAIS_read_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* is = static_cast<McjByteArrayIS*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    return is->bais_read_buf(arr, off, len);
}
int64_t rt_BAIS_skip(McjObj* self, int64_t n) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->bais_skip(n); }
int32_t rt_BAIS_available(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->bais_available(); }
void rt_BAIS_close(McjObj* self) { mcj_check_null(self); }
void rt_BAIS_mark(McjObj* self, int32_t rl) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->bais_mark(rl); }
void rt_BAIS_reset(McjObj* self) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->bais_reset(); }
int32_t rt_BAIS_markSupported(McjObj* self) { mcj_check_null(self); return 1; }
void rt_BAOS_write_I(McjObj* self, int32_t b) { static_cast<McjByteArrayOS*>(mcj_check_null(self))->baos_write(b); }
void rt_BAOS_write_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    auto* os = static_cast<McjByteArrayOS*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    os->baos_write_buf(arr, off, len);
}
void rt_BAOS_flush(McjObj* self) { mcj_check_null(self); }
void rt_BAOS_close(McjObj* self) { mcj_check_null(self); }
McjObj* rt_BAIS_get_buf(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->buf; }
void rt_BAIS_set_buf(McjObj* self, McjObj* v) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->buf = static_cast<McjByteArray*>(v); }
int32_t rt_BAIS_get_pos(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->pos; }
void rt_BAIS_set_pos(McjObj* self, int32_t v) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->pos = v; }
int32_t rt_BAIS_get_mark(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->mark_pos; }
void rt_BAIS_set_mark(McjObj* self, int32_t v) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->mark_pos = v; }
int32_t rt_BAIS_get_count(McjObj* self) { return static_cast<McjByteArrayIS*>(mcj_check_null(self))->count; }
void rt_BAIS_set_count(McjObj* self, int32_t v) { static_cast<McjByteArrayIS*>(mcj_check_null(self))->count = v; }
McjObj* rt_BAOS_get_buf(McjObj* self) { return static_cast<McjByteArrayOS*>(mcj_check_null(self))->buf; }
void rt_BAOS_set_buf(McjObj* self, McjObj* v) { static_cast<McjByteArrayOS*>(mcj_check_null(self))->buf = static_cast<McjByteArray*>(v); }
int32_t rt_BAOS_get_count(McjObj* self) { return static_cast<McjByteArrayOS*>(mcj_check_null(self))->count; }
void rt_BAOS_set_count(McjObj* self, int32_t v) { static_cast<McjByteArrayOS*>(mcj_check_null(self))->count = v; }

// PrintStream
void rt_PrintStream_init_OS(McjObj* self, McjObj* out) { rt_PrintStream_init_OSZ(self, out, 0); }
void rt_PrintStream_init_OSZ(McjObj* self, McjObj* out, int32_t af) {
    auto* ps = static_cast<McjPrintStream*>(mcj_check_null(self));
    ps->out = static_cast<McjOutputStream*>(mcj_check_null(out));
    ps->auto_flush = (af != 0);
    ps->std_fd = 0;
}
void rt_PrintStream_init_OSZS(McjObj* self, McjObj* out, int32_t af, McjObj*) { rt_PrintStream_init_OSZ(self, out, af); }
void rt_PrintStream_init_OSZCs(McjObj* self, McjObj* out, int32_t af, McjObj*) { rt_PrintStream_init_OSZ(self, out, af); }
void rt_PrintStream_init_S(McjObj* self, McjObj* path) {
    McjObj* fos = mcj_new_FileOutputStream();
    rt_FOS_init_S(fos, path);
    rt_PrintStream_init_OSZ(self, fos, 0);
}
void rt_PrintStream_init_SS(McjObj* self, McjObj* path, McjObj* csn) {
    mcj_check_null(csn);
    rt_PrintStream_init_S(self, path);
}
void rt_PrintStream_init_File(McjObj* self, McjObj* file) { rt_PrintStream_init_S(self, rt_File_getPath(file)); }
void rt_PrintStream_print_Z(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(v ? "true" : "false"); }
void rt_PrintStream_print_C(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(mcj_val_str_c(v)->to_utf8()); }
void rt_PrintStream_print_I(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(std::to_string(v)); }
void rt_PrintStream_print_J(McjObj* self, int64_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(std::to_string(v)); }
void rt_PrintStream_print_F(McjObj* self, float v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(mcj_val_str_f(v)->to_utf8()); }
void rt_PrintStream_print_D(McjObj* self, double v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(mcj_val_str_d(v)->to_utf8()); }
void rt_PrintStream_print_C_arr(McjObj* self, McjObj* arr) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(mcj_obj_to_utf8(rt_String_valueOf_C_arr(arr))); }
void rt_PrintStream_print_S(McjObj* self, McjObj* s) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(s ? static_cast<McjString*>(s)->to_utf8() : "null"); }
void rt_PrintStream_print_Obj(McjObj* self, McjObj* o) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_print_utf8(mcj_obj_to_utf8(o)); }
void rt_PrintStream_println(McjObj* self) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(""); }
void rt_PrintStream_println_Z(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(v ? "true" : "false"); }
void rt_PrintStream_println_C(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(mcj_val_str_c(v)->to_utf8()); }
void rt_PrintStream_println_I(McjObj* self, int32_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(std::to_string(v)); }
void rt_PrintStream_println_J(McjObj* self, int64_t v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(std::to_string(v)); }
void rt_PrintStream_println_F(McjObj* self, float v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(mcj_val_str_f(v)->to_utf8()); }
void rt_PrintStream_println_D(McjObj* self, double v) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(mcj_val_str_d(v)->to_utf8()); }
void rt_PrintStream_println_C_arr(McjObj* self, McjObj* arr) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(mcj_obj_to_utf8(rt_String_valueOf_C_arr(arr))); }
void rt_PrintStream_println_S(McjObj* self, McjObj* s) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(s ? static_cast<McjString*>(s)->to_utf8() : "null"); }
void rt_PrintStream_println_Obj(McjObj* self, McjObj* o) { static_cast<McjPrintStream*>(mcj_check_null(self))->ps_println_utf8(mcj_obj_to_utf8(o)); }
McjObj* rt_PrintStream_printf(McjObj* self, McjObj* fmt, McjObj* args) {
    rt_PrintStream_print_S(self, rt_String_format(fmt, args));
    return self;
}
McjObj* rt_PrintStream_printf_L(McjObj* self, McjObj* loc, McjObj* fmt, McjObj* args) {
    rt_PrintStream_print_S(self, rt_String_format_L(loc, fmt, args));
    return self;
}
McjObj* rt_PrintStream_append_C(McjObj* self, int32_t c) { rt_PrintStream_print_C(self, c); return self; }
McjObj* rt_PrintStream_append_CS(McjObj* self, McjObj* cs) { rt_PrintStream_print_Obj(self, cs); return self; }
int32_t rt_PrintStream_checkError(McjObj* self) {
    auto* ps = static_cast<McjPrintStream*>(mcj_check_null(self));
    ps->os_flush();
    return ps->has_error ? 1 : 0;
}

// ===========================================================================
// 4. Reader, Writer, File
// ===========================================================================
void rt_Reader_init(McjObj* self) { mcj_check_null(self); }
int32_t rt_Reader_read(McjObj* self) { return static_cast<McjReader*>(mcj_check_null(self))->rdr_read(); }
int32_t rt_Reader_read_C(McjObj* self, McjObj* cb) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(cb));
    return static_cast<McjReader*>(mcj_check_null(self))->rdr_read_buf(arr, 0, arr->length);
}
int32_t rt_Reader_read_CII(McjObj* self, McjObj* cb, int32_t off, int32_t len) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(cb));
    check_buf_range(arr->length, off, len);
    return static_cast<McjReader*>(mcj_check_null(self))->rdr_read_buf(arr, off, len);
}
int32_t rt_Reader_ready(McjObj* self) { return static_cast<McjReader*>(mcj_check_null(self))->rdr_ready() ? 1 : 0; }
void rt_Reader_close(McjObj* self) { static_cast<McjReader*>(mcj_check_null(self))->rdr_close(); }
void rt_ISR_init_IS(McjObj* self, McjObj* is) { rt_ISR_init_ISCs(self, is, mcj_charset_utf8()); }
void rt_ISR_init_ISCs(McjObj* self, McjObj* is, McjObj* cs) {
    auto* r = static_cast<McjISR*>(mcj_check_null(self));
    r->in = static_cast<McjInputStream*>(mcj_check_null(is));
    r->charset = mcj_rt_internal::charset_canonical_name(mcj_check_null(cs));
}
void rt_ISR_init_ISS(McjObj* self, McjObj* is, McjObj* cs_name) {
    auto* r = static_cast<McjISR*>(mcj_check_null(self));
    r->in = static_cast<McjInputStream*>(mcj_check_null(is));
    r->charset = static_cast<McjString*>(mcj_check_null(cs_name))->to_utf8();
}
void rt_BR_init(McjObj* self, McjObj* in) { static_cast<McjBufferedRdr*>(mcj_check_null(self))->in = static_cast<McjReader*>(mcj_check_null(in)); }
void rt_BR_init_I(McjObj* self, McjObj* in, int32_t sz) { if (sz <= 0) mcj_throw_iae("Buffer size <= 0"); rt_BR_init(self, in); }
McjObj* rt_BR_readLine(McjObj* self) { return static_cast<McjBufferedRdr*>(mcj_check_null(self))->read_line(); }
void rt_StringReader_init(McjObj* self, McjObj* s) { static_cast<McjStringRdr*>(mcj_check_null(self))->str = static_cast<McjString*>(mcj_check_null(s))->data; }
void rt_FileReader_init_S(McjObj* self, McjObj* path) {
    McjObj* fis = mcj_new_FileInputStream();
    rt_FIS_init_S(fis, path);
    rt_ISR_init_IS(self, fis);
}
void rt_FileReader_init_File(McjObj* self, McjObj* file) { rt_FileReader_init_S(self, rt_File_getPath(file)); }

void rt_Writer_init(McjObj* self) { mcj_check_null(self); }
void rt_Writer_init_L(McjObj* self, McjObj* lock) { mcj_check_null(self); mcj_check_null(lock); }
void rt_Writer_write_I(McjObj* self, int32_t c) { static_cast<McjWriter*>(mcj_check_null(self))->wr_write_char(c); }
void rt_Writer_write_C(McjObj* self, McjObj* cb) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(cb));
    static_cast<McjWriter*>(mcj_check_null(self))->wr_write_buf(arr, 0, arr->length);
}
void rt_Writer_write_CII(McjObj* self, McjObj* cb, int32_t off, int32_t len) {
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(cb));
    check_buf_range(arr->length, off, len);
    static_cast<McjWriter*>(mcj_check_null(self))->wr_write_buf(arr, off, len);
}
void rt_Writer_write_S(McjObj* self, McjObj* s) {
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    static_cast<McjWriter*>(mcj_check_null(self))->wr_write_str(str, 0, str->length());
}
void rt_Writer_write_SII(McjObj* self, McjObj* s, int32_t off, int32_t len) {
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    check_buf_range(str->length(), off, len);
    static_cast<McjWriter*>(mcj_check_null(self))->wr_write_str(str, off, len);
}
McjObj* rt_Writer_append_C(McjObj* self, int32_t c) { rt_Writer_write_I(self, c); return self; }
McjObj* rt_Writer_append_CS(McjObj* self, McjObj* cs) { rt_Writer_write_S(self, mcj_val_str_r(cs)); return self; }
void rt_Writer_flush(McjObj* self) { static_cast<McjWriter*>(mcj_check_null(self))->wr_flush(); }
void rt_Writer_close(McjObj* self) { static_cast<McjWriter*>(mcj_check_null(self))->wr_close(); }
void rt_OSW_init_OS(McjObj* self, McjObj* os) { rt_OSW_init_OSCs(self, os, mcj_charset_utf8()); }
void rt_OSW_init_OSCs(McjObj* self, McjObj* os, McjObj* cs) {
    auto* w = static_cast<McjOSW*>(mcj_check_null(self));
    w->out = static_cast<McjOutputStream*>(mcj_check_null(os));
    w->charset = mcj_rt_internal::charset_canonical_name(mcj_check_null(cs));
}
void rt_OSW_init_OSS(McjObj* self, McjObj* os, McjObj* cs_name) {
    auto* w = static_cast<McjOSW*>(mcj_check_null(self));
    w->out = static_cast<McjOutputStream*>(mcj_check_null(os));
    w->charset = static_cast<McjString*>(mcj_check_null(cs_name))->to_utf8();
}
void rt_BW_init(McjObj* self, McjObj* out) { static_cast<McjBufferedWr*>(mcj_check_null(self))->out = static_cast<McjWriter*>(mcj_check_null(out)); }
void rt_BW_init_I(McjObj* self, McjObj* out, int32_t sz) { if (sz <= 0) mcj_throw_iae("Buffer size <= 0"); rt_BW_init(self, out); }
void rt_BW_newLine(McjObj* self) { rt_Writer_write_I(self, '\n'); }
void rt_StringWriter_init(McjObj* self) { mcj_check_null(self); }
void rt_StringWriter_init_I(McjObj* self, int32_t cap) { if (cap < 0) mcj_throw_iae(); static_cast<McjStringWr*>(mcj_check_null(self))->buf.reserve(static_cast<size_t>(cap)); }
McjObj* rt_StringWriter_toString(McjObj* self) { return static_cast<McjStringWr*>(mcj_check_null(self))->j_toString(); }
void rt_FileWriter_init_S(McjObj* self, McjObj* path) { rt_FileWriter_init_SZ(self, path, 0); }
void rt_FileWriter_init_SZ(McjObj* self, McjObj* path, int32_t append) {
    McjObj* fos = mcj_new_FileOutputStream();
    rt_FOS_init_SZ(fos, path, append);
    rt_OSW_init_OS(self, fos);
}
void rt_FileWriter_init_File(McjObj* self, McjObj* file) { rt_FileWriter_init_SZ(self, rt_File_getPath(file), 0); }
void rt_FileWriter_init_FileZ(McjObj* self, McjObj* file, int32_t append) { rt_FileWriter_init_SZ(self, rt_File_getPath(file), append); }
void rt_PrintWriter_init_W(McjObj* self, McjObj* w) { rt_PrintWriter_init_WZ(self, w, 0); }
void rt_PrintWriter_init_WZ(McjObj* self, McjObj* w, int32_t af) {
    auto* pw = static_cast<McjPrintWr*>(mcj_check_null(self));
    pw->out = static_cast<McjWriter*>(mcj_check_null(w));
    pw->auto_flush = (af != 0);
}
void rt_PrintWriter_init_OS(McjObj* self, McjObj* os) { rt_PrintWriter_init_OSZ(self, os, 0); }
void rt_PrintWriter_init_OSZ(McjObj* self, McjObj* os, int32_t af) {
    McjObj* osw = mcj_new_OutputStreamWriter();
    rt_OSW_init_OS(osw, os);
    rt_PrintWriter_init_WZ(self, osw, af);
}
void rt_PrintWriter_init_S(McjObj* self, McjObj* path) {
    McjObj* fos = mcj_new_FileOutputStream();
    rt_FOS_init_S(fos, path);
    rt_PrintWriter_init_OSZ(self, fos, 0);
}
void rt_PrintWriter_init_File(McjObj* self, McjObj* file) { rt_PrintWriter_init_S(self, rt_File_getPath(file)); }
void rt_PrintWriter_print_S(McjObj* self, McjObj* s) { rt_Writer_write_S(self, s ? s : mcj_str_literal("null", 4)); }
void rt_PrintWriter_print_Obj(McjObj* self, McjObj* o) { rt_Writer_write_S(self, mcj_val_str_r(o)); }
void rt_PrintWriter_print_I(McjObj* self, int32_t v) { rt_Writer_write_S(self, mcj_val_str_i(v)); }
void rt_PrintWriter_print_J(McjObj* self, int64_t v) { rt_Writer_write_S(self, mcj_val_str_j(v)); }
void rt_PrintWriter_print_Z(McjObj* self, int32_t v) { rt_Writer_write_S(self, mcj_val_str_z(v)); }
void rt_PrintWriter_print_C(McjObj* self, int32_t v) { rt_Writer_write_I(self, v); }
void rt_PrintWriter_print_F(McjObj* self, float v) { rt_Writer_write_S(self, mcj_val_str_f(v)); }
void rt_PrintWriter_print_D(McjObj* self, double v) { rt_Writer_write_S(self, mcj_val_str_d(v)); }
void rt_PrintWriter_println(McjObj* self) {
    rt_Writer_write_I(self, '\n');
    auto* pw = static_cast<McjPrintWr*>(self);
    if (pw->auto_flush) pw->wr_flush();
}
void rt_PrintWriter_println_S(McjObj* self, McjObj* s) { rt_PrintWriter_print_S(self, s); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_Obj(McjObj* self, McjObj* o) { rt_PrintWriter_print_Obj(self, o); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_I(McjObj* self, int32_t v) { rt_PrintWriter_print_I(self, v); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_J(McjObj* self, int64_t v) { rt_PrintWriter_print_J(self, v); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_Z(McjObj* self, int32_t v) { rt_PrintWriter_print_Z(self, v); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_C(McjObj* self, int32_t v) { rt_PrintWriter_print_C(self, v); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_F(McjObj* self, float v) { rt_PrintWriter_print_F(self, v); rt_PrintWriter_println(self); }
void rt_PrintWriter_println_D(McjObj* self, double v) { rt_PrintWriter_print_D(self, v); rt_PrintWriter_println(self); }
McjObj* rt_PrintWriter_printf(McjObj* self, McjObj* fmt, McjObj* args) { rt_PrintWriter_print_S(self, rt_String_format(fmt, args)); return self; }

// File
void rt_File_init_S(McjObj* self, McjObj* pathname) {
    static_cast<McjFileObj*>(mcj_check_null(self))->path = normalize_path(static_cast<McjString*>(mcj_check_null(pathname))->to_utf8());
}
void rt_File_init_SS(McjObj* self, McjObj* parent, McjObj* child) {
    std::string c = static_cast<McjString*>(mcj_check_null(child))->to_utf8();
    if (!parent) { static_cast<McjFileObj*>(mcj_check_null(self))->path = normalize_path(c); return; }
    std::string p = static_cast<McjString*>(parent)->to_utf8();
    static_cast<McjFileObj*>(mcj_check_null(self))->path = normalize_path((fs::path(p) / c).string());
}
void rt_File_init_FS(McjObj* self, McjObj* parent, McjObj* child) {
    rt_File_init_SS(self, parent ? rt_File_getPath(parent) : nullptr, child);
}
int32_t rt_File_exists(McjObj* self) { std::error_code ec; return fs::exists(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
int32_t rt_File_isFile(McjObj* self) { std::error_code ec; return fs::is_regular_file(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
int32_t rt_File_isDirectory(McjObj* self) { std::error_code ec; return fs::is_directory(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
int32_t rt_File_isAbsolute(McjObj* self) {
    const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path;
    return is_abs_os_path(p) ? 1 : 0;
}
int64_t rt_File_length(McjObj* self) { std::error_code ec; auto sz = fs::file_size(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec); return ec ? 0 : static_cast<int64_t>(sz); }
int64_t rt_File_lastModified(McjObj* self) {
    mcj_io_stat_t st{};
    if (mcj_io_stat(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), &st) != 0) return 0;
    return static_cast<int64_t>(st.st_mtime) * 1000LL;
}
McjObj* rt_File_getName(McjObj* self) { return mcj_str_from_utf8(fs::path(static_cast<McjFileObj*>(mcj_check_null(self))->path).filename().string()); }
McjObj* rt_File_getParent(McjObj* self) {
    fs::path p(static_cast<McjFileObj*>(mcj_check_null(self))->path);
    if (!p.has_parent_path() || p.parent_path() == p) return nullptr;
    return mcj_str_from_utf8(p.parent_path().string());
}
McjObj* rt_File_getParentFile(McjObj* self) {
    McjObj* p = rt_File_getParent(self);
    return p ? mcj_alloc<McjFileObj>(static_cast<McjString*>(p)->to_utf8()) : nullptr;
}
McjObj* rt_File_getPath(McjObj* self) { return mcj_str_from_utf8(static_cast<McjFileObj*>(mcj_check_null(self))->path); }
McjObj* rt_File_getAbsolutePath(McjObj* self) {
    std::error_code ec;
    return mcj_str_from_utf8(fs::absolute(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec).string());
}
McjObj* rt_File_getAbsoluteFile(McjObj* self) {
    return mcj_alloc<McjFileObj>(static_cast<McjString*>(rt_File_getAbsolutePath(self))->to_utf8());
}
McjObj* rt_File_getCanonicalPath(McjObj* self) {
    std::error_code ec;
    auto c = fs::weakly_canonical(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec);
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_str_from_utf8(c.string());
}
int32_t rt_File_mkdir(McjObj* self) { std::error_code ec; return fs::create_directory(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
int32_t rt_File_mkdirs(McjObj* self) { std::error_code ec; return fs::create_directories(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
int32_t rt_File_delete(McjObj* self) { std::error_code ec; return fs::remove(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec) ? 1 : 0; }
void rt_File_deleteOnExit(McjObj* /*self*/) {}
int32_t rt_File_renameTo(McjObj* self, McjObj* dest) {
    std::error_code ec;
    fs::rename(static_cast<McjFileObj*>(mcj_check_null(self))->path,
               static_cast<McjFileObj*>(mcj_check_null(dest))->path, ec);
    return ec ? 0 : 1;
}
int32_t rt_File_createNewFile(McjObj* self) {
    const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path;
    std::error_code ec;
    if (fs::exists(p, ec)) return 0;
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) mcj_throw_ioe(std::strerror(errno));
    std::fclose(f);
    return 1;
}
McjObj* rt_File_list(McjObj* self) {
    const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path;
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return nullptr;
    std::vector<std::string> names;
    for (const auto& e : fs::directory_iterator(p, ec)) names.push_back(e.path().filename().string());
    if (ec) return nullptr;
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, static_cast<int32_t>(names.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < names.size(); ++i) arr->elems[i] = mcj_str_from_utf8(names[i]);
    return arr;
}
static bool invoke_filename_filter(McjObj* filter, McjObj* dir, McjObj* name) {
    mcj_check_null(filter);
    for (const McjClassInfo* ci = filter->klass; ci; ci = ci->super_class) {
        for (uint32_t i = 0; i < ci->method_count; ++i) {
            const auto& m = ci->methods[i];
            if (m.invoke && !(m.flags & (MCJ_ACC_STATIC | MCJ_ACC_PRIVATE)) &&
                std::strcmp(m.name, "accept") == 0 &&
                std::strcmp(m.desc, "(Ljava/io/File;Ljava/lang/String;)Z") == 0) {
                McjSlot args[2]{};
                args[0].r = dir;
                args[1].r = name;
                return m.invoke(filter, args, 2).i != 0;
            }
        }
    }
    if (filter->klass && filter->klass->hooks && filter->klass->hooks->j_compare &&
        mcj_instanceof(filter, &MCJ_CLS_java_io_FilenameFilter) &&
        !mcj_instanceof(filter, &MCJ_CLS_java_util_Comparator)) {
        return filter->klass->hooks->j_compare(filter, dir, name) != 0;
    }
    mcj_throw_uoe("FilenameFilter.accept(File, String) not retained by AOT");
}
int32_t rt_FilenameFilter_accept(McjObj* self, McjObj* dir, McjObj* name) {
    return invoke_filename_filter(self, dir, name) ? 1 : 0;
}
McjObj* rt_File_list_FF(McjObj* self, McjObj* filter) {
    auto* dir = static_cast<McjFileObj*>(mcj_check_null(self));
    if (!filter) return rt_File_list(dir);
    McjGcKeep _kd(dir);
    McjGcKeep _kf(filter);
    std::string p = dir->path;
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return nullptr;
    std::vector<std::string> names;
    fs::directory_iterator it(p, ec);
    if (ec) return nullptr;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        names.push_back(it->path().filename().string());
    }
    std::vector<std::string> kept;
    kept.reserve(names.size());
    for (const auto& nm : names) {
        McjObj* s = mcj_str_from_utf8(nm);
        McjGcKeep _ks(s);
        if (invoke_filename_filter(filter, dir, s)) kept.push_back(nm);
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, static_cast<int32_t>(kept.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < kept.size(); ++i) arr->elems[i] = mcj_str_from_utf8(kept[i]);
    return arr;
}
McjObj* rt_File_listFiles(McjObj* self) {
    const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path;
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return nullptr;
    std::vector<std::string> paths;
    for (const auto& e : fs::directory_iterator(p, ec)) paths.push_back(e.path().string());
    if (ec) return nullptr;
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_io_File, static_cast<int32_t>(paths.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < paths.size(); ++i) arr->elems[i] = mcj_alloc<McjFileObj>(paths[i]);
    return arr;
}
McjObj* rt_File_listFiles_FF(McjObj* self, McjObj* filter) {
    auto* dir = static_cast<McjFileObj*>(mcj_check_null(self));
    if (!filter) return rt_File_listFiles(dir);
    McjGcKeep _kd(dir);
    McjGcKeep _kf(filter);
    std::string p = dir->path;
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return nullptr;
    std::vector<std::pair<std::string, std::string>> entries;
    fs::directory_iterator it(p, ec);
    if (ec) return nullptr;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        entries.emplace_back(it->path().filename().string(), it->path().string());
    }
    std::vector<std::string> kept;
    kept.reserve(entries.size());
    for (const auto& [nm, full] : entries) {
        McjObj* s = mcj_str_from_utf8(nm);
        McjGcKeep _ks(s);
        if (invoke_filename_filter(filter, dir, s)) kept.push_back(full);
    }
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_io_File, static_cast<int32_t>(kept.size()));
    McjGcKeep _ka(arr);
    for (size_t i = 0; i < kept.size(); ++i) arr->elems[i] = mcj_alloc<McjFileObj>(kept[i]);
    return arr;
}
#ifdef _WIN32
int32_t rt_File_canRead(McjObj* self) { return ::_access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), 4) == 0 ? 1 : 0; }
int32_t rt_File_canWrite(McjObj* self) { return ::_access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), 2) == 0 ? 1 : 0; }
int32_t rt_File_canExecute(McjObj* self) { return ::_access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), 0) == 0 ? 1 : 0; }
static int32_t file_set_perm(McjObj* self, int kind, int32_t enable, int32_t /*owner_only*/) {
    const char* p = static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str();
    DWORD attrs = ::GetFileAttributesA(p);
    if (attrs == INVALID_FILE_ATTRIBUTES) return 0;
    if (kind != 1) return enable ? 1 : 0;
    DWORD na = enable ? (attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY))
                      : (attrs | static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    return ::SetFileAttributesA(p, na) ? 1 : 0;
}
#else
int32_t rt_File_canRead(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), R_OK) == 0 ? 1 : 0; }
int32_t rt_File_canWrite(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), W_OK) == 0 ? 1 : 0; }
int32_t rt_File_canExecute(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), X_OK) == 0 ? 1 : 0; }
static int32_t file_set_perm(McjObj* self, int kind, int32_t enable, int32_t owner_only) {
    const char* p = static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str();
    mcj_io_stat_t st{};
    if (mcj_io_stat(p, &st) != 0) return 0;
    mode_t bits = 0;
    if (kind == 0) bits = owner_only ? S_IRUSR : (S_IRUSR | S_IRGRP | S_IROTH);
    else if (kind == 1) bits = owner_only ? S_IWUSR : (S_IWUSR | S_IWGRP | S_IWOTH);
    else bits = owner_only ? S_IXUSR : (S_IXUSR | S_IXGRP | S_IXOTH);
    mode_t nm = enable ? (st.st_mode | bits) : (st.st_mode & ~bits);
    return ::chmod(p, nm & 07777) == 0 ? 1 : 0;
}
#endif
int32_t rt_File_setReadable_ZZ(McjObj* self, int32_t r, int32_t o) { return file_set_perm(self, 0, r, o); }
int32_t rt_File_setReadable_Z(McjObj* self, int32_t r) { return file_set_perm(self, 0, r, 1); }
int32_t rt_File_setWritable_ZZ(McjObj* self, int32_t w, int32_t o) { return file_set_perm(self, 1, w, o); }
int32_t rt_File_setWritable_Z(McjObj* self, int32_t w) { return file_set_perm(self, 1, w, 1); }
int32_t rt_File_setExecutable_ZZ(McjObj* self, int32_t x, int32_t o) { return file_set_perm(self, 2, x, o); }
int32_t rt_File_setExecutable_Z(McjObj* self, int32_t x) { return file_set_perm(self, 2, x, 1); }

McjObj* mcj_fd_std(int32_t fd) {
    static std::once_flag once;
    static McjFileDescriptorObj* fds[3]{};
    std::call_once(once, []() {
        for (int32_t i = 0; i < 3; ++i) {
            fds[i] = new McjFileDescriptorObj(i);
            mcj_gc_pin_object(fds[i]);
        }
    });
    return (fd >= 0 && fd < 3) ? fds[fd] : nullptr;
}
void rt_FileDescriptor_init(McjObj* self) { mcj_check_null(self); }
void rt_FileDescriptor_init_I(McjObj* self, int32_t fd) {
    static_cast<McjFileDescriptorObj*>(mcj_check_null(self))->fd = fd;
}
int32_t rt_FileDescriptor_valid(McjObj* self) {
    return static_cast<McjFileDescriptorObj*>(mcj_check_null(self))->fd >= 0 ? 1 : 0;
}
void rt_FileDescriptor_sync(McjObj* self) {
    int32_t fd = static_cast<McjFileDescriptorObj*>(mcj_check_null(self))->fd;
    auto throw_sync_failed = []() {
        mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_io_SyncFailedException,
                                          mcj_str_literal("sync failed", 11), nullptr));
    };
    if (fd < 0) throw_sync_failed();
#ifdef _WIN32
    if (::_commit(fd) != 0) throw_sync_failed();
#else
    while (::fsync(fd) < 0) {
        if (errno == EINTR) continue;
        throw_sync_failed();
    }
#endif
}
int32_t rt_FileDescriptor_getInt(McjObj* self) {
    return static_cast<McjFileDescriptorObj*>(mcj_check_null(self))->fd;
}
void rt_FileDescriptor_setInt(McjObj* self, int32_t fd) {
    static_cast<McjFileDescriptorObj*>(mcj_check_null(self))->fd = fd;
}
void rt_FileDescriptor_initIDs() {}
int64_t rt_FileDescriptor_getHandle(int32_t d) {
#ifdef _WIN32
    if (d < 0) return -1;
    intptr_t h = ::_get_osfhandle(d);
    return (h == -1) ? -1 : static_cast<int64_t>(h);
#else
    (void)d;
    return -1;
#endif
}
int32_t rt_FileDescriptor_getAppend(int32_t d) {
#ifdef _WIN32
    (void)d;
    return 0;
#else
    if (d < 0) return 0;
    int fl = ::fcntl(d, F_GETFL);
    return (fl >= 0 && (fl & O_APPEND) != 0) ? 1 : 0;
#endif
}
void rt_FileDescriptor_close0(McjObj* self) {
    auto* fdo = static_cast<McjFileDescriptorObj*>(mcj_check_null(self));
    if (fdo->fd >= 0) {
        int old = fdo->fd;
        fdo->fd = -1;
        if (mcj_io_close(old) != 0) mcj_throw_ioe(std::strerror(errno));
    }
}
McjObj* rt_File_toPath(McjObj* self) { return mcj_alloc<McjPathObj>(static_cast<McjFileObj*>(mcj_check_null(self))->path); }
McjObj* rt_File_createTempFile_SS(McjObj* prefix, McjObj* suffix) { return rt_File_createTempFile_SSF(prefix, suffix, nullptr); }
McjObj* rt_File_createTempFile_SSF(McjObj* prefix, McjObj* suffix, McjObj* dir) {
    std::string pfx = static_cast<McjString*>(mcj_check_null(prefix))->to_utf8();
    if (pfx.size() < 3) mcj_throw_iae("Prefix string too short");
    std::string sfx = suffix ? static_cast<McjString*>(suffix)->to_utf8() : ".tmp";
#ifdef _WIN32
    std::string base = dir ? static_cast<McjFileObj*>(dir)->path : win32_temp_dir();
    for (int attempt = 0; attempt < 256; ++attempt) {
        std::string cand = (fs::path(base) / (pfx + win32_unique_token() + sfx)).string();
        int fd = ::_open(cand.c_str(), _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
        if (fd >= 0) {
            ::_close(fd);
            return mcj_alloc<McjFileObj>(cand);
        }
        if (errno != EEXIST) mcj_throw_ioe(std::strerror(errno));
    }
    mcj_throw_ioe("Unable to create temporary file");
#else
    std::string base = dir ? static_cast<McjFileObj*>(dir)->path : "/tmp";
    std::string tmpl = (fs::path(base) / (pfx + "XXXXXX" + sfx)).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = ::mkstemps(buf.data(), static_cast<int>(sfx.size()));
    if (fd < 0) mcj_throw_ioe(std::strerror(errno));
    ::close(fd);
    return mcj_alloc<McjFileObj>(buf.data());
#endif
}

// ===========================================================================
// 5. Charset, ByteOrder, ByteBuffer, CharBuffer, Paths & Files
// ===========================================================================
McjObj* rt_Charset_forName(McjObj* name) {
    std::string raw = static_cast<McjString*>(mcj_check_null(name))->to_utf8();
    if (!is_valid_charset_name(raw)) mcj_throw_illegal_charset_name(raw.c_str());
    std::string u = uppercase_str(raw);
    if (u == "UTF-8" || u == "UTF8") return mcj_charset_utf8();
    if (u == "ISO-8859-1" || u == "ISO_8859_1" || u == "LATIN1") return mcj_charset_iso8859_1();
    if (u == "US-ASCII" || u == "ASCII") return mcj_charset_us_ascii();
    if (u == "UTF-16" || u == "UTF_16") return mcj_charset_utf16();
    if (u == "UTF-16BE" || u == "UTF_16BE") return mcj_charset_utf16be();
    if (u == "UTF-16LE" || u == "UTF_16LE") return mcj_charset_utf16le();
    mcj_throw_unsupported_charset(raw.c_str());
}
McjObj* rt_Charset_defaultCharset() { return mcj_charset_utf8(); }
McjObj* rt_Charset_name(McjObj* self) { return mcj_str_from_utf8(static_cast<McjCharsetObj*>(mcj_check_null(self))->canonical); }
McjObj* rt_ByteOrder_nativeOrder() {
    if constexpr (std::endian::native == std::endian::big) return mcj_byte_order_big();
    return mcj_byte_order_little();
}
McjObj* rt_ByteOrder_toString(McjObj* self) { return mcj_check_null(self)->j_toString(); }

int32_t rt_Buffer_capacity(McjObj* self) { return static_cast<McjBufferBase*>(mcj_check_null(self))->cap; }
int32_t rt_Buffer_position(McjObj* self) { return static_cast<McjBufferBase*>(mcj_check_null(self))->pos; }
McjObj* rt_Buffer_position_I(McjObj* self, int32_t np) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    if (np < 0 || np > b->lim) mcj_throw_iae("newPosition out of range");
    b->pos = np;
    if (b->mark > np) b->mark = -1;
    return b;
}
int32_t rt_Buffer_limit(McjObj* self) { return static_cast<McjBufferBase*>(mcj_check_null(self))->lim; }
McjObj* rt_Buffer_limit_I(McjObj* self, int32_t nl) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    if (nl < 0 || nl > b->cap) mcj_throw_iae("newLimit out of range");
    b->lim = nl;
    if (b->pos > nl) b->pos = nl;
    if (b->mark > nl) b->mark = -1;
    return b;
}
McjObj* rt_Buffer_mark(McjObj* self) { auto* b = static_cast<McjBufferBase*>(mcj_check_null(self)); b->mark = b->pos; return b; }
McjObj* rt_Buffer_reset(McjObj* self) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    if (b->mark < 0) mcj_throw(mcj_new_InvalidMarkException());
    b->pos = b->mark;
    return b;
}
McjObj* rt_Buffer_clear(McjObj* self) { auto* b = static_cast<McjBufferBase*>(mcj_check_null(self)); b->pos = 0; b->lim = b->cap; b->mark = -1; return b; }
McjObj* rt_Buffer_flip(McjObj* self) { auto* b = static_cast<McjBufferBase*>(mcj_check_null(self)); b->lim = b->pos; b->pos = 0; b->mark = -1; return b; }
McjObj* rt_Buffer_rewind(McjObj* self) { auto* b = static_cast<McjBufferBase*>(mcj_check_null(self)); b->pos = 0; b->mark = -1; return b; }
int32_t rt_Buffer_remaining(McjObj* self) { auto* b = static_cast<McjBufferBase*>(mcj_check_null(self)); return std::max(0, b->lim - b->pos); }
int32_t rt_Buffer_hasRemaining(McjObj* self) { return rt_Buffer_remaining(self) > 0 ? 1 : 0; }
int32_t rt_Buffer_isReadOnly(McjObj* self) { return static_cast<McjBufferBase*>(mcj_check_null(self))->read_only ? 1 : 0; }
int32_t rt_Buffer_hasArray(McjObj* self) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    return (b->has_backing_array && !b->read_only) ? 1 : 0;
}
int32_t rt_Buffer_arrayOffset(McjObj* self) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    if (!b->has_backing_array) mcj_throw_uoe();
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    return b->offset;
}

namespace {
#if MCJ_GC_MODE == 0 && (defined(__linux__) || defined(__ANDROID__))
// In --gc=none mode, McjArrayStorage(cap) calls posix_memalign + memset(0),
// eagerly double-zeroing every page before I/O (e.g. FileChannel.read) overwrites
// it, and then frees each block at shutdown. Serve large ByteBuffers (>= 64 KiB)
// from growing thread-local demand-zeroed anonymous mmap slabs (2 MiB -> 16 MiB),
// touching one byte per page on allocation so page faults happen in parallel
// outside caller I/O locks (such as FileChannelDataSource's synchronized read)
// without a full user-space memset or allocator lock contention. Unused slab tails
// remain untouched (0 RSS), and slabs are reclaimed by the OS on process exit
// (never unmapped from a static destructor so detached threads cannot fault during
// teardown).
struct BbAnonSlab {
    uint8_t* cur = nullptr;
    uint8_t* end = nullptr;
    size_t next_bytes = 2u * 1024u * 1024u;
};
constinit thread_local BbAnonSlab g_bb_anon_slab{nullptr, nullptr, 2u * 1024u * 1024u};

static size_t bb_page_size() noexcept {
    static const size_t kPage = []() {
        long ps = ::sysconf(_SC_PAGESIZE);
        if (ps >= 16) {
            size_t u = static_cast<size_t>(ps);
            if ((u & (u - 1u)) == 0u) return u;
        }
        return size_t(4096);
    }();
    return kPage;
}

static void* bb_mmap_zero(size_t map_sz) noexcept {
    void* p = ::mmap(nullptr, map_sz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
}

static McjByteArray* alloc_byte_buffer_array(int32_t cap) {
    constexpr int32_t kAnonThreshold = 64 * 1024;
    constexpr size_t kMaxSlabBytes = 16u * 1024u * 1024u;
    if (cap >= kAnonThreshold) {
        const size_t ps = bb_page_size();
        const size_t req = static_cast<size_t>(cap);
        const size_t rounded = (req + ps - 1u) & ~(ps - 1u);
        if (rounded >= req) {
            auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, 0);
            void* p = nullptr;
            BbAnonSlab& s = g_bb_anon_slab;
            if (s.cur && static_cast<size_t>(s.end - s.cur) >= rounded) {
                p = s.cur;
                s.cur += rounded;
            } else if (rounded >= kMaxSlabBytes) {
                p = bb_mmap_zero(rounded);
            } else {
                size_t slab_sz = (s.next_bytes >= rounded) ? s.next_bytes : rounded;
                slab_sz = (slab_sz + ps - 1u) & ~(ps - 1u);
                if (slab_sz >= rounded) {
                    p = bb_mmap_zero(slab_sz);
                    if (p) {
                        auto* base = static_cast<uint8_t*>(p);
                        s.cur = base + rounded;
                        s.end = base + slab_sz;
                        if (s.next_bytes < kMaxSlabBytes) s.next_bytes *= 2u;
                    } else {
                        p = bb_mmap_zero(rounded);
                    }
                }
            }
            if (p) {
                volatile uint8_t* vp = static_cast<volatile uint8_t*>(p);
                for (size_t off = 0; off < req; off += ps) vp[off] = 0;
                arr->elems.ptr = static_cast<int8_t*>(p);
                arr->elems.count = req;
                arr->length = cap;
                return arr;
            }
        }
    }
    return mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, cap);
}
#else
static McjByteArray* alloc_byte_buffer_array(int32_t cap) {
    return mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, cap);
}
#endif
} // namespace

McjObj* rt_ByteBuffer_allocate(int32_t cap) {
    if (cap < 0) mcj_throw_iae("capacity < 0");
    auto* arr = alloc_byte_buffer_array(cap);
    return mcj_alloc<McjByteBufferObj>(arr, 0, cap, false);
}
McjObj* rt_ByteBuffer_allocateDirect(int32_t cap) {
    if (cap < 0) mcj_throw_iae("capacity < 0");
    auto* arr = alloc_byte_buffer_array(cap);
    return mcj_alloc<McjByteBufferObj>(arr, 0, cap, true);
}
extern "C" void* mcjc_direct_buffer_address(McjObj* obj) {
    if (!obj || !obj->klass) return nullptr;
    const McjClassInfo* k = obj->klass;
    if (k == &MCJ_CLS_java_nio_ByteBuffer ||
        k == &MCJ_CLS_java_nio_MappedByteBuffer ||
        k == &MCJ_CLS_java_nio_CharBuffer ||
        k == &MCJ_CLS_java_nio_IntBuffer ||
        k == &MCJ_CLS_java_nio_ShortBuffer ||
        k == &MCJ_CLS_java_nio_LongBuffer ||
        k == &MCJ_CLS_java_nio_FloatBuffer ||
        k == &MCJ_CLS_java_nio_DoubleBuffer) {
        auto* b = static_cast<McjBufferBase*>(obj);
        return b->is_direct ? reinterpret_cast<void*>(static_cast<uintptr_t>(b->address)) : nullptr;
    }
    return nullptr;
}
int64_t rt_Buffer_get_address(McjObj* self) {
    mcj_check_null(self);
    return static_cast<int64_t>(reinterpret_cast<uintptr_t>(mcjc_direct_buffer_address(self)));
}
extern "C" McjObj* mcjc_wrap_direct_buffer(void* address, int32_t capacity) {
    if (!address || capacity < 0) return nullptr;
    return mcj_alloc<McjByteBufferObj>(nullptr, 0, capacity, true, static_cast<uint8_t*>(address));
}
McjObj* rt_ByteBuffer_wrap_B(McjObj* arr) {
    auto* a = static_cast<McjByteArray*>(mcj_check_null(arr));
    return rt_ByteBuffer_wrap_BII(a, 0, a->length);
}
McjObj* rt_ByteBuffer_wrap_BII(McjObj* arr, int32_t off, int32_t len) {
    auto* a = static_cast<McjByteArray*>(mcj_check_null(arr));
    check_buf_range(a->length, off, len);
    auto* bb = mcj_alloc<McjByteBufferObj>(a, 0, a->length, false);
    bb->pos = off;
    bb->lim = off + len;
    return bb;
}
McjObj* rt_ByteBuffer_slice(McjObj* self) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    return b->view(b->pos, b->lim - b->pos);
}
McjObj* rt_ByteBuffer_slice_II(McjObj* self, int32_t index, int32_t length) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    if (index < 0 || length < 0 || index > b->lim - length) mcj_throw_ioobe("slice out of bounds");
    return b->view(index, length);
}
McjObj* rt_ByteBuffer_duplicate(McjObj* self) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    auto* d = b->view(0, b->cap);
    d->pos = b->pos; d->lim = b->lim; d->mark = b->mark;
    return d;
}
McjObj* rt_ByteBuffer_compact(McjObj* self) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    int32_t rem = b->lim - b->pos;
    if (rem > 0) {
        std::memmove(b->data(), b->data() + b->pos, static_cast<size_t>(rem));
    }
    b->pos = rem; b->lim = b->cap; b->mark = -1;
    return b;
}
McjObj* rt_CharBuffer_compact(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    int32_t rem = b->lim - b->pos;
    for (int32_t i = 0; i < rem; ++i) b->put_at(i, b->get_at(b->pos + i));
    b->pos = rem; b->lim = b->cap; b->mark = -1;
    return b;
}
McjObj* rt_CharBuffer_put_CB(McjObj* self, McjObj* src_obj) {
    auto* dst = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    auto* src = static_cast<McjCharBufferObj*>(mcj_check_null(src_obj));
    if (src == dst) mcj_throw_iae("The source buffer is this buffer");
    if (dst->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    int32_t n = src->lim - src->pos;
    if (n > dst->lim - dst->pos) mcj_throw_buffer_overflow();
    bool backward = false;
    if (dst->hb && dst->hb == src->hb) {
        backward = (static_cast<int64_t>(dst->offset) + dst->pos) >
                   (static_cast<int64_t>(src->offset) + src->pos);
    } else if (dst->byte_view && src->byte_view &&
               dst->byte_view->backing() != nullptr &&
               dst->byte_view->backing() == src->byte_view->backing()) {
        backward = (static_cast<int64_t>(dst->byte_offset) + static_cast<int64_t>(dst->pos) * 2) >
                   (static_cast<int64_t>(src->byte_offset) + static_cast<int64_t>(src->pos) * 2);
    }
    if (backward) {
        for (int32_t i = n - 1; i >= 0; --i) dst->put_at(dst->pos + i, src->get_at(src->pos + i));
    } else {
        for (int32_t i = 0; i < n; ++i) dst->put_at(dst->pos + i, src->get_at(src->pos + i));
    }
    dst->pos += n;
    src->pos += n;
    return dst;
}
McjObj* rt_ByteBuffer_array(McjObj* self) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    if (!b->has_backing_array) mcj_throw_uoe();
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    return b->hb;
}
McjObj* rt_ByteBuffer_order(McjObj* self) { return static_cast<McjByteBufferObj*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little(); }
McjObj* rt_ByteBuffer_order_BO(McjObj* self, McjObj* bo) {
    static_cast<McjByteBufferObj*>(mcj_check_null(self))->big_endian = static_cast<McjByteOrderObj*>(mcj_check_null(bo))->is_big;
    return self;
}

static uint8_t* bb_ptr(McjByteBufferObj* b, int32_t idx, int32_t sz, bool is_rel, bool is_put) {
    if (is_put && b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    if (is_rel) {
        if (b->lim - b->pos < sz) { if (is_put) mcj_throw_buffer_overflow(); else mcj_throw_buffer_underflow(); }
        int32_t p = b->pos;
        b->pos += sz;
        return b->data() + p;
    }
    if (idx < 0 || b->lim - idx < sz) mcj_throw_ioobe();
    return b->data() + idx;
}

int32_t rt_ByteBuffer_get(McjObj* s) { return static_cast<int8_t>(*bb_ptr(static_cast<McjByteBufferObj*>(mcj_check_null(s)), 0, 1, true, false)); }
int32_t rt_ByteBuffer_get_I(McjObj* s, int32_t i) { return static_cast<int8_t>(*bb_ptr(static_cast<McjByteBufferObj*>(mcj_check_null(s)), i, 1, false, false)); }
McjObj* rt_ByteBuffer_get_B(McjObj* s, McjObj* dst) {
    auto* a = static_cast<McjByteArray*>(mcj_check_null(dst));
    return rt_ByteBuffer_get_BII(s, a, 0, a->length);
}
McjObj* rt_ByteBuffer_get_BII(McjObj* s, McjObj* dst, int32_t off, int32_t len) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s));
    auto* a = static_cast<McjByteArray*>(mcj_check_null(dst));
    check_buf_range(a->length, off, len);
    uint8_t* p = bb_ptr(b, 0, len, true, false);
    if (len > 0) std::memcpy(a->elems.data() + off, p, static_cast<size_t>(len));
    return b;
}
McjObj* rt_ByteBuffer_put_B(McjObj* s, int32_t v) { *bb_ptr(static_cast<McjByteBufferObj*>(mcj_check_null(s)), 0, 1, true, true) = static_cast<uint8_t>(v); return s; }
McjObj* rt_ByteBuffer_put_IB(McjObj* s, int32_t i, int32_t v) { *bb_ptr(static_cast<McjByteBufferObj*>(mcj_check_null(s)), i, 1, false, true) = static_cast<uint8_t>(v); return s; }
McjObj* rt_ByteBuffer_put_B_arr(McjObj* s, McjObj* src) {
    auto* a = static_cast<McjByteArray*>(mcj_check_null(src));
    return rt_ByteBuffer_put_B_arr_II(s, a, 0, a->length);
}
McjObj* rt_ByteBuffer_put_B_arr_II(McjObj* s, McjObj* src, int32_t off, int32_t len) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s));
    auto* a = static_cast<McjByteArray*>(mcj_check_null(src));
    check_buf_range(a->length, off, len);
    uint8_t* p = bb_ptr(b, 0, len, true, true);
    if (len > 0) std::memcpy(p, a->elems.data() + off, static_cast<size_t>(len));
    return b;
}
McjObj* rt_ByteBuffer_put_BB(McjObj* s, McjObj* src) {
    auto* dst = static_cast<McjByteBufferObj*>(mcj_check_null(s));
    auto* sb = static_cast<McjByteBufferObj*>(mcj_check_null(src));
    if (dst == sb) mcj_throw_iae("The source buffer is this buffer");
    int32_t rem = sb->lim - sb->pos;
    uint8_t* dp = bb_ptr(dst, 0, rem, true, true);
    uint8_t* sp = bb_ptr(sb, 0, rem, true, false);
    if (rem > 0) std::memmove(dp, sp, static_cast<size_t>(rem));
    return dst;
}

static uint16_t rd_u16(const uint8_t* p, bool be) { return be ? uint16_t((p[0] << 8) | p[1]) : uint16_t(p[0] | (p[1] << 8)); }
static void wr_u16(uint8_t* p, uint16_t v, bool be) { if (be) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); } else { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); } }
static uint32_t rd_u32(const uint8_t* p, bool be) {
    return be ? ((uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3])
              : (uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}
static void wr_u32(uint8_t* p, uint32_t v, bool be) {
    if (be) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
    else { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
}
static uint64_t rd_u64(const uint8_t* p, bool be) {
    return be ? ((uint64_t(rd_u32(p, true)) << 32) | rd_u32(p + 4, true))
              : (uint64_t(rd_u32(p, false)) | (uint64_t(rd_u32(p + 4, false)) << 32));
}
static void wr_u64(uint8_t* p, uint64_t v, bool be) {
    if (be) { wr_u32(p, uint32_t(v >> 32), true); wr_u32(p + 4, uint32_t(v), true); }
    else { wr_u32(p, uint32_t(v), false); wr_u32(p + 4, uint32_t(v >> 32), false); }
}

int32_t rt_ByteBuffer_getChar(McjObj* s) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return rd_u16(bb_ptr(b, 0, 2, true, false), b->big_endian); }
int32_t rt_ByteBuffer_getChar_I(McjObj* s, int32_t i) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return rd_u16(bb_ptr(b, i, 2, false, false), b->big_endian); }
McjObj* rt_ByteBuffer_putChar(McjObj* s, int32_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u16(bb_ptr(b, 0, 2, true, true), uint16_t(v), b->big_endian); return b; }
McjObj* rt_ByteBuffer_putChar_I(McjObj* s, int32_t i, int32_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u16(bb_ptr(b, i, 2, false, true), uint16_t(v), b->big_endian); return b; }
int32_t rt_ByteBuffer_getShort(McjObj* s) { return static_cast<int16_t>(rt_ByteBuffer_getChar(s)); }
int32_t rt_ByteBuffer_getShort_I(McjObj* s, int32_t i) { return static_cast<int16_t>(rt_ByteBuffer_getChar_I(s, i)); }
McjObj* rt_ByteBuffer_putShort(McjObj* s, int32_t v) { return rt_ByteBuffer_putChar(s, v); }
McjObj* rt_ByteBuffer_putShort_I(McjObj* s, int32_t i, int32_t v) { return rt_ByteBuffer_putChar_I(s, i, v); }
int32_t rt_ByteBuffer_getInt(McjObj* s) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return static_cast<int32_t>(rd_u32(bb_ptr(b, 0, 4, true, false), b->big_endian)); }
int32_t rt_ByteBuffer_getInt_I(McjObj* s, int32_t i) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return static_cast<int32_t>(rd_u32(bb_ptr(b, i, 4, false, false), b->big_endian)); }
McjObj* rt_ByteBuffer_putInt(McjObj* s, int32_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u32(bb_ptr(b, 0, 4, true, true), uint32_t(v), b->big_endian); return b; }
McjObj* rt_ByteBuffer_putInt_I(McjObj* s, int32_t i, int32_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u32(bb_ptr(b, i, 4, false, true), uint32_t(v), b->big_endian); return b; }
int64_t rt_ByteBuffer_getLong(McjObj* s) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return static_cast<int64_t>(rd_u64(bb_ptr(b, 0, 8, true, false), b->big_endian)); }
int64_t rt_ByteBuffer_getLong_I(McjObj* s, int32_t i) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); return static_cast<int64_t>(rd_u64(bb_ptr(b, i, 8, false, false), b->big_endian)); }
McjObj* rt_ByteBuffer_putLong(McjObj* s, int64_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u64(bb_ptr(b, 0, 8, true, true), uint64_t(v), b->big_endian); return b; }
McjObj* rt_ByteBuffer_putLong_I(McjObj* s, int32_t i, int64_t v) { auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(s)); wr_u64(bb_ptr(b, i, 8, false, true), uint64_t(v), b->big_endian); return b; }
float rt_ByteBuffer_getFloat(McjObj* s) { return mcj_bits_to_float(static_cast<uint32_t>(rt_ByteBuffer_getInt(s))); }
float rt_ByteBuffer_getFloat_I(McjObj* s, int32_t i) { return mcj_bits_to_float(static_cast<uint32_t>(rt_ByteBuffer_getInt_I(s, i))); }
McjObj* rt_ByteBuffer_putFloat(McjObj* s, float v) { return rt_ByteBuffer_putInt(s, rt_Float_floatToRawIntBits(v)); }
McjObj* rt_ByteBuffer_putFloat_I(McjObj* s, int32_t i, float v) { return rt_ByteBuffer_putInt_I(s, i, rt_Float_floatToRawIntBits(v)); }
double rt_ByteBuffer_getDouble(McjObj* s) { return mcj_bits_to_double(static_cast<uint64_t>(rt_ByteBuffer_getLong(s))); }
double rt_ByteBuffer_getDouble_I(McjObj* s, int32_t i) { return mcj_bits_to_double(static_cast<uint64_t>(rt_ByteBuffer_getLong_I(s, i))); }
McjObj* rt_ByteBuffer_putDouble(McjObj* s, double v) { return rt_ByteBuffer_putLong(s, rt_Double_doubleToRawLongBits(v)); }
McjObj* rt_ByteBuffer_putDouble_I(McjObj* s, int32_t i, double v) { return rt_ByteBuffer_putLong_I(s, i, rt_Double_doubleToRawLongBits(v)); }

// CharBuffer
McjObj* rt_CharBuffer_allocate(int32_t cap) {
    if (cap < 0) mcj_throw_iae();
    return mcj_alloc<McjCharBufferObj>(mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, cap), 0, cap, false);
}
McjObj* rt_CharBuffer_wrap_C(McjObj* arr) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    return mcj_alloc<McjCharBufferObj>(a, 0, a->length, false);
}
McjObj* rt_CharBuffer_wrap_CS(McjObj* cs) {
    auto* s = mcj_val_str_r(mcj_check_null(cs));
    McjGcKeep _ks(s);
    auto* a = static_cast<McjCharArray*>(rt_String_toCharArray(s));
    McjGcKeep _ka(a);
    return mcj_alloc<McjCharBufferObj>(a, 0, a->length, true, /*array_backed=*/false);
}
McjObj* rt_CharBuffer_wrap_CSII(McjObj* cs, int32_t start, int32_t end) {
    auto* s = mcj_val_str_r(mcj_check_null(cs));
    McjGcKeep _ks(s);
    int32_t n = s->length();
    if (start < 0 || end < start || end > n) mcj_throw_ioobe();
    auto* a = static_cast<McjCharArray*>(rt_String_toCharArray(s));
    McjGcKeep _ka(a);
    auto* b = mcj_alloc<McjCharBufferObj>(a, 0, n, true, /*array_backed=*/false);
    b->pos = start;
    b->lim = end;
    return b;
}
McjObj* rt_CharBuffer_wrap_CII(McjObj* arr, int32_t off, int32_t len) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(arr));
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    auto* b = mcj_alloc<McjCharBufferObj>(a, 0, a->length, false);
    b->pos = off;
    b->lim = off + len;
    return b;
}
int32_t rt_CharBuffer_get(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->pos >= b->lim) mcj_throw_buffer_underflow();
    return b->get_at(b->pos++);
}
int32_t rt_CharBuffer_get_I(McjObj* self, int32_t idx) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (idx < 0 || idx >= b->lim) mcj_throw_ioobe();
    return b->get_at(idx);
}
McjObj* rt_CharBuffer_get_arr_II(McjObj* self, McjObj* dst, int32_t off, int32_t len) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    auto* a = static_cast<McjCharArray*>(mcj_check_null(dst));
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    if (len > b->lim - b->pos) mcj_throw_buffer_underflow();
    for (int32_t i = 0; i < len; ++i) a->elems[static_cast<size_t>(off + i)] = b->get_at(b->pos++);
    return b;
}
McjObj* rt_CharBuffer_get_arr(McjObj* self, McjObj* dst) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(dst));
    return rt_CharBuffer_get_arr_II(self, dst, 0, a->length);
}
McjObj* rt_CharBuffer_put_C(McjObj* self, int32_t c) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (b->pos >= b->lim) mcj_throw_buffer_overflow();
    b->put_at(b->pos++, static_cast<uint16_t>(c));
    return b;
}
McjObj* rt_CharBuffer_put_IC(McjObj* self, int32_t idx, int32_t c) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (idx < 0 || idx >= b->lim) mcj_throw_ioobe();
    b->put_at(idx, static_cast<uint16_t>(c));
    return b;
}
McjObj* rt_CharBuffer_put_arr_II(McjObj* self, McjObj* src, int32_t off, int32_t len) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    auto* a = static_cast<McjCharArray*>(mcj_check_null(src));
    if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    if (len > b->lim - b->pos) mcj_throw_buffer_overflow();
    for (int32_t i = 0; i < len; ++i) b->put_at(b->pos++, a->elems[static_cast<size_t>(off + i)]);
    return b;
}
McjObj* rt_CharBuffer_put_arr(McjObj* self, McjObj* src) {
    auto* a = static_cast<McjCharArray*>(mcj_check_null(src));
    return rt_CharBuffer_put_arr_II(self, src, 0, a->length);
}
McjObj* rt_CharBuffer_put_S(McjObj* self, McjObj* s) {
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (b->lim - b->pos < str->length()) mcj_throw_buffer_overflow();
    for (char16_t c : str->data) b->put_at(b->pos++, static_cast<uint16_t>(c));
    return b;
}
McjObj* rt_CharBuffer_array(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (!b->has_backing_array) mcj_throw_uoe();
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    return b->hb;
}
McjObj* rt_CharBuffer_order(McjObj* self) {
    return static_cast<McjCharBufferObj*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little();
}
McjObj* rt_CharBuffer_slice(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    McjCharBufferObj* d = b->hb
        ? mcj_alloc<McjCharBufferObj>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only, b->has_backing_array)
        : mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset + b->pos * 2, b->lim - b->pos, b->big_endian);
    d->read_only = b->read_only;
    d->big_endian = b->big_endian;
    return d;
}
McjObj* rt_CharBuffer_slice_II(McjObj* self, int32_t index, int32_t length) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (index < 0 || length < 0 || index > b->lim - length) mcj_throw_ioobe("slice out of bounds");
    McjGcKeep _kb(b);
    McjCharBufferObj* d = b->hb
        ? mcj_alloc<McjCharBufferObj>(b->hb, b->offset + index, length, b->read_only, b->has_backing_array)
        : mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset + index * 2, length, b->big_endian);
    d->read_only = b->read_only;
    d->big_endian = b->big_endian;
    return d;
}
McjObj* rt_CharBuffer_duplicate(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    McjCharBufferObj* d = b->hb
        ? mcj_alloc<McjCharBufferObj>(b->hb, b->offset, b->cap, b->read_only, b->has_backing_array)
        : mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset, b->cap, b->big_endian);
    d->pos = b->pos; d->lim = b->lim; d->mark = b->mark;
    d->read_only = b->read_only;
    d->big_endian = b->big_endian;
    return d;
}
McjObj* rt_CharBuffer_asReadOnlyBuffer(McjObj* self) {
    auto* d = static_cast<McjCharBufferObj*>(rt_CharBuffer_duplicate(self));
    d->read_only = true;
    return d;
}
McjObj* rt_CharBuffer_subSequence(McjObj* self, int32_t start, int32_t end) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    int32_t rem = b->lim - b->pos;
    if (start < 0 || end < start || end > rem) mcj_throw_ioobe();
    McjGcKeep _kb(b);
    auto* d = static_cast<McjCharBufferObj*>(rt_CharBuffer_duplicate(self));
    d->pos = b->pos + start;
    d->lim = b->pos + end;
    d->mark = -1;
    return d;
}
McjObj* rt_ByteBuffer_asCharBuffer(McjObj* self) {
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    int32_t sz = (bb->lim - bb->pos) >> 1;
    return mcj_alloc<McjCharBufferObj>(bb, bb->offset + bb->pos, sz, bb->big_endian);
}
McjObj* rt_ByteBuffer_asIntBuffer(McjObj* self) {
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    int32_t sz = (bb->lim - bb->pos) >> 2;
    return mcj_alloc<McjIntBufferObj>(bb, bb->offset + bb->pos, sz, bb->big_endian);
}
McjObj* rt_IntBuffer_allocate(int32_t cap) {
    if (cap < 0) mcj_throw_iae("capacity < 0");
    auto* arr = static_cast<McjIntArray*>(mcj_new_prim_array(10, cap));
    return mcj_alloc<McjIntBufferObj>(arr, 0, cap, false);
}
McjObj* rt_IntBuffer_wrap_III(McjObj* arr, int32_t off, int32_t len) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(arr));
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    auto* b = mcj_alloc<McjIntBufferObj>(a, 0, a->length, false);
    b->pos = off; b->lim = off + len;
    return b;
}
McjObj* rt_IntBuffer_wrap_I(McjObj* arr) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(arr));
    return mcj_alloc<McjIntBufferObj>(a, 0, a->length, false);
}
int32_t rt_IntBuffer_get(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (b->pos >= b->lim) mcj_throw_buffer_underflow();
    return b->get_at(b->pos++);
}
int32_t rt_IntBuffer_get_I(McjObj* self, int32_t idx) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (idx < 0 || idx >= b->lim) mcj_throw_ioobe();
    return b->get_at(idx);
}
McjObj* rt_IntBuffer_put_I(McjObj* self, int32_t v) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    if (b->pos >= b->lim) mcj_throw_buffer_overflow();
    b->put_at(b->pos++, v);
    return b;
}
McjObj* rt_IntBuffer_put_II(McjObj* self, int32_t idx, int32_t v) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    if (idx < 0 || idx >= b->lim) mcj_throw_ioobe();
    b->put_at(idx, v);
    return b;
}
McjObj* rt_IntBuffer_array(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (!b->has_backing_array) mcj_throw_uoe();
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    return b->hb;
}
McjObj* rt_IntBuffer_order(McjObj* self) {
    return static_cast<McjIntBufferObj*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little();
}
McjObj* rt_IntBuffer_slice(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    McjIntBufferObj* d = b->hb ? mcj_alloc<McjIntBufferObj>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only)
                               : mcj_alloc<McjIntBufferObj>(b->byte_view, b->byte_offset + b->pos * 4, b->lim - b->pos, b->big_endian);
    d->read_only = b->read_only;
    d->big_endian = b->big_endian;
    return d;
}
McjObj* rt_IntBuffer_duplicate(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    McjGcKeep _kb(b);
    McjIntBufferObj* d = b->hb ? mcj_alloc<McjIntBufferObj>(b->hb, b->offset, b->cap, b->read_only)
                               : mcj_alloc<McjIntBufferObj>(b->byte_view, b->byte_offset, b->cap, b->big_endian);
    d->pos = b->pos; d->lim = b->lim; d->mark = b->mark;
    d->read_only = b->read_only;
    d->big_endian = b->big_endian;
    return d;
}
McjObj* rt_IntBuffer_asReadOnlyBuffer(McjObj* self) {
    auto* d = static_cast<McjIntBufferObj*>(rt_IntBuffer_duplicate(self));
    d->read_only = true;
    return d;
}
McjObj* rt_IntBuffer_put_arr_II(McjObj* self, McjObj* src, int32_t off, int32_t len) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    auto* a = static_cast<McjIntArray*>(mcj_check_null(src));
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    if (len > b->lim - b->pos) mcj_throw_buffer_overflow();
    for (int32_t i = 0; i < len; ++i) b->put_at(b->pos++, a->elems[static_cast<size_t>(off + i)]);
    return b;
}
McjObj* rt_IntBuffer_put_arr(McjObj* self, McjObj* src) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(src));
    return rt_IntBuffer_put_arr_II(self, src, 0, a->length);
}
McjObj* rt_IntBuffer_get_arr_II(McjObj* self, McjObj* dst, int32_t off, int32_t len) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    auto* a = static_cast<McjIntArray*>(mcj_check_null(dst));
    if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe();
    if (len > b->lim - b->pos) mcj_throw_buffer_underflow();
    for (int32_t i = 0; i < len; ++i) a->elems[static_cast<size_t>(off + i)] = b->get_at(b->pos++);
    return b;
}
McjObj* rt_IntBuffer_get_arr(McjObj* self, McjObj* dst) {
    auto* a = static_cast<McjIntArray*>(mcj_check_null(dst));
    return rt_IntBuffer_get_arr_II(self, dst, 0, a->length);
}

// Forward declarations for jrt:/ virtual filesystem dispatch (defined below with McjFileSystemObj).
static bool path_is_jrt(const McjPathObj* p);
static std::string jrt_abs_path(const std::string& raw);
static std::string path_normalize_str(const std::string& raw);
static std::vector<std::string> path_split_parts(const std::string& raw);
static std::string path_join_str(const std::string& base, const std::string& other);
static bool jrt_stat(McjFileSystemObj* fs_obj, const std::string& raw, bool& is_dir, bool& is_reg, uint64_t& size_out);
static McjObj* jrt_read_all_bytes(McjFileSystemObj* fs_obj, const std::string& raw);
static std::vector<std::string> jrt_list_paths(McjFileSystemObj* fs_obj, const std::string& raw);
static std::vector<std::string> jrt_walk_paths(McjFileSystemObj* fs_obj, const std::string& raw);

// Paths & Files
McjObj* rt_Paths_get(McjObj* first, McjObj* more) {
    fs::path p(static_cast<McjString*>(mcj_check_null(first))->to_utf8());
    if (more) {
        auto* arr = static_cast<McjObjArray*>(more);
        for (McjObj* e : arr->elems) p /= static_cast<McjString*>(mcj_check_null(e))->to_utf8();
    }
    return mcj_alloc<McjPathObj>(p.string());
}
McjObj* rt_Path_of(McjObj* first, McjObj* more) { return rt_Paths_get(first, more); }
McjObj* rt_Path_resolveSibling_S(McjObj* self, McjObj* other) {
    mcj_check_null(self);
    McjGcKeep _ko(other);
    std::string o = static_cast<McjString*>(mcj_check_null(other))->to_utf8();
    McjObj* parent = rt_Path_getParent(self);
    if (!parent) {
        auto* p = static_cast<McjPathObj*>(self);
        return mcj_alloc<McjPathObj>(o, p->fs_obj);
    }
    return rt_Path_resolve(parent, other);
}
McjObj* rt_Path_resolve(McjObj* self, McjObj* other) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string o = static_cast<McjString*>(mcj_check_null(other))->to_utf8();
    if (o.empty()) return self;
    if (o[0] == '/') return mcj_alloc<McjPathObj>(o, p->fs_obj);
    return mcj_alloc<McjPathObj>(path_join_str(p->path, o), p->fs_obj);
}
McjObj* rt_Path_resolve_P(McjObj* self, McjObj* other) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    auto* o = static_cast<McjPathObj*>(mcj_check_null(other));
    if (o->path.empty()) return self;
    if (o->path[0] == '/') return mcj_alloc<McjPathObj>(o->path, p->fs_obj);
    return mcj_alloc<McjPathObj>(path_join_str(p->path, o->path), p->fs_obj);
}
McjObj* rt_Path_getParent(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string s = normalize_path(p->path);
    if (s.empty() || s == "/") return nullptr;
    size_t sl = s.rfind('/');
    if (sl == std::string::npos) return nullptr;
    if (sl == 0) return mcj_alloc<McjPathObj>("/", p->fs_obj);
    return mcj_alloc<McjPathObj>(s.substr(0, sl), p->fs_obj);
}
McjObj* rt_Path_getFileName(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string s = normalize_path(p->path);
    if (s == "/") return nullptr;
    if (s.empty()) return mcj_alloc<McjPathObj>("", p->fs_obj);
    size_t sl = s.rfind('/');
    return mcj_alloc<McjPathObj>(sl == std::string::npos ? s : s.substr(sl + 1), p->fs_obj);
}
McjObj* rt_Path_getRoot(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    return (!p->path.empty() && p->path[0] == '/') ? mcj_alloc<McjPathObj>("/", p->fs_obj) : nullptr;
}
int32_t rt_Path_getNameCount(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    return static_cast<int32_t>(path_split_parts(p->path).size());
}
McjObj* rt_Path_getName(McjObj* self, int32_t index) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    auto parts = path_split_parts(p->path);
    if (index < 0 || static_cast<size_t>(index) >= parts.size()) mcj_throw_iae("Invalid path name index");
    return mcj_alloc<McjPathObj>(parts[static_cast<size_t>(index)], p->fs_obj);
}
McjObj* rt_Path_subpath(McjObj* self, int32_t begin, int32_t end) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    auto parts = path_split_parts(p->path);
    if (begin < 0 || end <= begin || static_cast<size_t>(end) > parts.size()) mcj_throw_iae("Invalid subpath range");
    std::string out;
    for (int32_t i = begin; i < end; ++i) {
        if (i > begin) out.push_back('/');
        out += parts[static_cast<size_t>(i)];
    }
    return mcj_alloc<McjPathObj>(out, p->fs_obj);
}
McjObj* rt_Path_normalize(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    return mcj_alloc<McjPathObj>(path_normalize_str(p->path), p->fs_obj);
}
int32_t rt_Path_isAbsolute(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    return (!p->path.empty() && p->path[0] == '/') ? 1 : 0;
}
int32_t rt_Path_endsWith_S(McjObj* self, McjObj* other_s) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string o = static_cast<McjString*>(mcj_check_null(other_s))->to_utf8();
    if (!o.empty() && o[0] == '/') return normalize_path(p->path) == normalize_path(o) ? 1 : 0;
    auto a_parts = path_split_parts(p->path);
    auto b_parts = path_split_parts(o);
    if (b_parts.size() > a_parts.size()) return 0;
    size_t off = a_parts.size() - b_parts.size();
    for (size_t i = 0; i < b_parts.size(); ++i) {
        if (a_parts[off + i] != b_parts[i]) return 0;
    }
    return 1;
}
McjObj* rt_Path_toFile(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    if (path_is_jrt(p)) mcj_throw_uoe("Path not associated with default file system");
    return mcj_alloc<McjFileObj>(p->path);
}
McjObj* rt_Path_toAbsolutePath(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    if (path_is_jrt(p)) return mcj_alloc<McjPathObj>(jrt_abs_path(p->path), p->fs_obj);
    std::error_code ec;
    return mcj_alloc<McjPathObj>(fs::absolute(p->path, ec).string(), p->fs_obj);
}
McjObj* rt_Files_readAllBytes(McjObj* path) {
    auto* po = static_cast<McjPathObj*>(mcj_check_null(path));
    if (path_is_jrt(po)) return jrt_read_all_bytes(po->fs_obj, po->path);
    const auto& p = po->path;
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) mcj_throw_ioe(p.c_str());
    std::vector<int8_t> data;
    int8_t buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) data.insert(data.end(), buf, buf + n);
    std::fclose(f);
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(data.size()));
    arr->elems = std::move(data);
    return arr;
}
McjObj* rt_Files_readString(McjObj* path) { return rt_Files_readString_Cs(path, mcj_charset_utf8()); }
McjObj* rt_Files_readString_Cs(McjObj* path, McjObj* cs) {
    McjObj* bytes = rt_Files_readAllBytes(path);
    McjObj* s = mcj_new_String();
    rt_String_init_BCs(s, bytes, cs);
    return s;
}
McjObj* rt_Files_readAllLines(McjObj* path) {
    McjObj* content = rt_Files_readString(path);
    McjObj* sr = mcj_new_StringReader();
    rt_StringReader_init(sr, content);
    McjObj* br = mcj_new_BufferedReader();
    rt_BR_init(br, sr);
    auto* list = mcj_alloc<McjListBase>(&MCJ_CLS_java_util_ArrayList);
    McjObj* line;
    while ((line = rt_BR_readLine(br)) != nullptr) { McjGcDeferGuard _gd; list->items.push_back(line); }
    return list;
}
McjObj* rt_Files_write(McjObj* path, McjObj* bytes, McjObj*) {
    const auto& p = static_cast<McjPathObj*>(mcj_check_null(path))->path;
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(bytes));
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) mcj_throw_ioe(p.c_str());
    if (!arr->elems.empty()) std::fwrite(arr->elems.data(), 1, arr->elems.size(), f);
    std::fclose(f);
    return path;
}
McjObj* rt_Files_writeString(McjObj* path, McjObj* cs, McjObj* opts) {
    return rt_Files_write(path, rt_String_getBytes(mcj_val_str_r(mcj_check_null(cs))), opts);
}
int32_t rt_Files_exists(McjObj* path, McjObj*) {
    auto* po = static_cast<McjPathObj*>(mcj_check_null(path));
    if (path_is_jrt(po)) {
        bool is_dir = false, is_reg = false;
        uint64_t sz = 0;
        return jrt_stat(po->fs_obj, po->path, is_dir, is_reg, sz) ? 1 : 0;
    }
    std::error_code ec;
    return fs::exists(po->path, ec) ? 1 : 0;
}
int32_t rt_Files_isDirectory(McjObj* path, McjObj*) {
    auto* po = static_cast<McjPathObj*>(mcj_check_null(path));
    if (path_is_jrt(po)) {
        bool is_dir = false, is_reg = false;
        uint64_t sz = 0;
        return (jrt_stat(po->fs_obj, po->path, is_dir, is_reg, sz) && is_dir) ? 1 : 0;
    }
    std::error_code ec;
    return fs::is_directory(po->path, ec) ? 1 : 0;
}
int32_t rt_Files_isRegularFile(McjObj* path, McjObj*) {
    auto* po = static_cast<McjPathObj*>(mcj_check_null(path));
    if (path_is_jrt(po)) {
        bool is_dir = false, is_reg = false;
        uint64_t sz = 0;
        return (jrt_stat(po->fs_obj, po->path, is_dir, is_reg, sz) && is_reg) ? 1 : 0;
    }
    std::error_code ec;
    return fs::is_regular_file(po->path, ec) ? 1 : 0;
}
McjObj* rt_Files_createDirectories(McjObj* path, McjObj*) {
    std::error_code ec;
    fs::create_directories(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec);
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return path;
}
McjObj* rt_Files_createTempFile(McjObj* prefix, McjObj* suffix, McjObj*) {
    return rt_File_toPath(rt_File_createTempFile_SS(prefix, suffix));
}
McjObj* rt_Files_createTempDirectory(McjObj* prefix, McjObj*) {
    std::string pfx = prefix ? static_cast<McjString*>(prefix)->to_utf8() : "mcj";
#ifdef _WIN32
    std::string base = win32_temp_dir();
    for (int attempt = 0; attempt < 256; ++attempt) {
        std::string cand = (fs::path(base) / (pfx + win32_unique_token())).string();
        if (::_mkdir(cand.c_str()) == 0) return mcj_alloc<McjPathObj>(cand);
        if (errno != EEXIST) mcj_throw_ioe(std::strerror(errno));
    }
    mcj_throw_ioe("Unable to create temporary directory");
#else
    std::string tmpl = "/tmp/" + pfx + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!::mkdtemp(buf.data())) mcj_throw_ioe(std::strerror(errno));
    return mcj_alloc<McjPathObj>(buf.data());
#endif
}
void rt_Files_delete(McjObj* path) {
    std::error_code ec;
    if (!fs::remove(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec)) {
        mcj_throw_ioe(ec ? ec.message().c_str() : "No such file");
    }
}
int32_t rt_Files_deleteIfExists(McjObj* path) {
    std::error_code ec;
    return fs::remove(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec) ? 1 : 0;
}
int64_t rt_Files_size(McjObj* path) {
    auto* po = static_cast<McjPathObj*>(mcj_check_null(path));
    if (path_is_jrt(po)) {
        bool is_dir = false, is_reg = false;
        uint64_t sz = 0;
        if (!jrt_stat(po->fs_obj, po->path, is_dir, is_reg, sz)) {
            McjObj* ex = mcj_new_NoSuchFileException();
            rt_Throwable_init_S(ex, mcj_str_from_utf8(jrt_abs_path(po->path)));
            mcj_throw(ex);
        }
        return static_cast<int64_t>(sz);
    }
    std::error_code ec;
    auto sz = fs::file_size(po->path, ec);
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return static_cast<int64_t>(sz);
}

// ===========================================================================
// Milestone 3: Short/Long/Float/DoubleBuffer, CharsetDecoder/Encoder, URLDecoder
// ===========================================================================
int32_t rt_Buffer_isDirect(McjObj* self) {
    return static_cast<McjBufferBase*>(mcj_check_null(self))->is_direct ? 1 : 0;
}

namespace {
template <typename ElemT, typename ArrT, const McjClassInfo* Cls, size_t Bytes>
struct McjPrimBufferObj : McjBufferBase {
    ArrT* hb = nullptr;
    McjByteBufferObj* byte_view = nullptr;
    int32_t byte_offset = 0;
    McjPrimBufferObj(ArrT* arr, int32_t off, int32_t c, bool ro)
        : McjBufferBase(Cls, c), hb(arr) {
        offset = off;
        read_only = ro;
        has_backing_array = (arr != nullptr);
    }
    McjPrimBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(Cls, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = bb->is_direct;
        read_only = bb->read_only;
        uint8_t* ptr = (is_direct && bb) ? bb->backing() : nullptr;
        address = ptr ? static_cast<int64_t>(reinterpret_cast<uintptr_t>(ptr + boff)) : 0;
    }
    ElemT get_at(int32_t i) const {
        if (hb) return hb->elems[static_cast<size_t>(offset + i)];
        const uint8_t* p = byte_view->backing() + byte_offset + static_cast<size_t>(i) * Bytes;
        uint8_t tmp[8]{};
        if constexpr (Bytes == 2) {
            uint16_t u = rd_u16(p, big_endian);
            std::memcpy(tmp, &u, 2);
        } else if constexpr (Bytes == 4) {
            uint32_t u = rd_u32(p, big_endian);
            std::memcpy(tmp, &u, 4);
        } else {
            uint64_t u = rd_u64(p, big_endian);
            std::memcpy(tmp, &u, 8);
        }
        ElemT out{};
        std::memcpy(&out, tmp, sizeof(ElemT));
        return out;
    }
    void put_at(int32_t i, ElemT v) {
        if (hb) { hb->elems[static_cast<size_t>(offset + i)] = v; return; }
        uint8_t* p = byte_view->backing() + byte_offset + static_cast<size_t>(i) * Bytes;
        if constexpr (Bytes == 2) {
            uint16_t u = 0; std::memcpy(&u, &v, 2); wr_u16(p, u, big_endian);
        } else if constexpr (Bytes == 4) {
            uint32_t u = 0; std::memcpy(&u, &v, 4); wr_u32(p, u, big_endian);
        } else {
            uint64_t u = 0; std::memcpy(&u, &v, 8); wr_u64(p, u, big_endian);
        }
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(hb); v.visit(byte_view); }
};

using McjShortBuf = McjPrimBufferObj<int16_t, McjShortArray, &MCJ_CLS_java_nio_ShortBuffer, 2>;
using McjLongBuf = McjPrimBufferObj<int64_t, McjLongArray, &MCJ_CLS_java_nio_LongBuffer, 8>;
using McjFloatBuf = McjPrimBufferObj<float, McjFloatArray, &MCJ_CLS_java_nio_FloatBuffer, 4>;
using McjDoubleBuf = McjPrimBufferObj<double, McjDoubleArray, &MCJ_CLS_java_nio_DoubleBuffer, 8>;
} // namespace

#define MCJ_DEFINE_PRIM_BUF_API(Name, BufT, ArrT, ElemT, AbiT, AType, Shift, ArrCls) \
    McjObj* rt_ByteBuffer_as##Name##Buffer(McjObj* self) { \
        auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(self)); \
        return mcj_alloc<BufT>(bb, bb->offset + bb->pos, (bb->lim - bb->pos) >> (Shift), bb->big_endian); \
    } \
    McjObj* rt_##Name##Buffer_allocate(int32_t cap) { \
        if (cap < 0) mcj_throw_iae("capacity < 0"); \
        return mcj_alloc<BufT>(mcj_alloc<ArrT>(&ArrCls, cap), 0, cap, false); \
    } \
    McjObj* rt_##Name##Buffer_wrap_II(McjObj* arr, int32_t off, int32_t len) { \
        auto* a = static_cast<ArrT*>(mcj_check_null(arr)); \
        if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe(); \
        auto* b = mcj_alloc<BufT>(a, 0, a->length, false); \
        b->pos = off; b->lim = off + len; return b; \
    } \
    McjObj* rt_##Name##Buffer_wrap(McjObj* arr) { \
        auto* a = static_cast<ArrT*>(mcj_check_null(arr)); \
        return mcj_alloc<BufT>(a, 0, a->length, false); \
    } \
    AbiT rt_##Name##Buffer_get(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (b->pos >= b->lim) mcj_throw_buffer_underflow(); \
        return static_cast<AbiT>(b->get_at(b->pos++)); \
    } \
    AbiT rt_##Name##Buffer_get_I(McjObj* self, int32_t idx) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (idx < 0 || idx >= b->lim) mcj_throw_ioobe(); \
        return static_cast<AbiT>(b->get_at(idx)); \
    } \
    McjObj* rt_##Name##Buffer_get_arr_II(McjObj* self, McjObj* dst, int32_t off, int32_t len) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        auto* a = static_cast<ArrT*>(mcj_check_null(dst)); \
        if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe(); \
        if (len > b->lim - b->pos) mcj_throw_buffer_underflow(); \
        for (int32_t i = 0; i < len; ++i) a->elems[static_cast<size_t>(off + i)] = b->get_at(b->pos++); \
        return b; \
    } \
    McjObj* rt_##Name##Buffer_get_arr(McjObj* self, McjObj* dst) { \
        auto* a = static_cast<ArrT*>(mcj_check_null(dst)); \
        return rt_##Name##Buffer_get_arr_II(self, dst, 0, a->length); \
    } \
    McjObj* rt_##Name##Buffer_put(McjObj* self, AbiT v) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException)); \
        if (b->pos >= b->lim) mcj_throw_buffer_overflow(); \
        b->put_at(b->pos++, static_cast<ElemT>(v)); \
        return b; \
    } \
    McjObj* rt_##Name##Buffer_put_I(McjObj* self, int32_t idx, AbiT v) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException)); \
        if (idx < 0 || idx >= b->lim) mcj_throw_ioobe(); \
        b->put_at(idx, static_cast<ElemT>(v)); \
        return b; \
    } \
    McjObj* rt_##Name##Buffer_put_arr_II(McjObj* self, McjObj* src, int32_t off, int32_t len) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        auto* a = static_cast<ArrT*>(mcj_check_null(src)); \
        if (b->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException)); \
        if (off < 0 || len < 0 || off > a->length - len) mcj_throw_ioobe(); \
        if (len > b->lim - b->pos) mcj_throw_buffer_overflow(); \
        for (int32_t i = 0; i < len; ++i) b->put_at(b->pos++, a->elems[static_cast<size_t>(off + i)]); \
        return b; \
    } \
    McjObj* rt_##Name##Buffer_put_arr(McjObj* self, McjObj* src) { \
        auto* a = static_cast<ArrT*>(mcj_check_null(src)); \
        return rt_##Name##Buffer_put_arr_II(self, src, 0, a->length); \
    } \
    McjObj* rt_##Name##Buffer_array(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (!b->has_backing_array) mcj_throw_uoe(); \
        if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException()); \
        return b->hb; \
    } \
    McjObj* rt_##Name##Buffer_order(McjObj* self) { \
        return static_cast<BufT*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little(); \
    } \
    McjObj* rt_##Name##Buffer_slice(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        McjGcKeep _kb(b); \
        BufT* d = b->hb ? mcj_alloc<BufT>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only) \
                        : mcj_alloc<BufT>(b->byte_view, b->byte_offset + (b->pos << (Shift)), b->lim - b->pos, b->big_endian); \
        d->read_only = b->read_only; d->big_endian = b->big_endian; return d; \
    } \
    McjObj* rt_##Name##Buffer_duplicate(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        McjGcKeep _kb(b); \
        BufT* d = b->hb ? mcj_alloc<BufT>(b->hb, b->offset, b->cap, b->read_only) \
                        : mcj_alloc<BufT>(b->byte_view, b->byte_offset, b->cap, b->big_endian); \
        d->pos = b->pos; d->lim = b->lim; d->mark = b->mark; \
        d->read_only = b->read_only; d->big_endian = b->big_endian; return d; \
    } \
    McjObj* rt_##Name##Buffer_asReadOnlyBuffer(McjObj* self) { \
        auto* d = static_cast<BufT*>(rt_##Name##Buffer_duplicate(self)); \
        d->read_only = true; return d; \
    }

MCJ_DEFINE_PRIM_BUF_API(Short, McjShortBuf, McjShortArray, int16_t, int32_t, 9, 1, MCJ_CLS_ARR_S)
MCJ_DEFINE_PRIM_BUF_API(Long, McjLongBuf, McjLongArray, int64_t, int64_t, 11, 3, MCJ_CLS_ARR_J)
MCJ_DEFINE_PRIM_BUF_API(Float, McjFloatBuf, McjFloatArray, float, float, 6, 2, MCJ_CLS_ARR_F)
MCJ_DEFINE_PRIM_BUF_API(Double, McjDoubleBuf, McjDoubleArray, double, double, 7, 3, MCJ_CLS_ARR_D)
#undef MCJ_DEFINE_PRIM_BUF_API

// CharsetDecoder / CharsetEncoder / CodingErrorAction / CoderResult
namespace {
struct McjCodingErrorActionObj : McjObj {
    const char* name;
    int kind; // 0=IGNORE, 1=REPLACE, 2=REPORT
    McjCodingErrorActionObj(const char* n, int k)
        : McjObj(&MCJ_CLS_java_nio_charset_CodingErrorAction), name(n), kind(k) {}
    McjString* j_toString() override { return mcj_str_from_utf8(name); }
};
struct McjCoderResultObj : McjObj {
    int kind; // 0=UNDERFLOW, 1=OVERFLOW, 2=MALFORMED, 3=UNMAPPABLE
    int32_t len;
    McjCoderResultObj(int k, int32_t l) : McjObj(&MCJ_CLS_java_nio_charset_CoderResult), kind(k), len(l) {}
    McjString* j_toString() override {
        if (kind == 0) return mcj_str_from_utf8("UNDERFLOW");
        if (kind == 1) return mcj_str_from_utf8("OVERFLOW");
        if (kind == 2) return mcj_str_from_utf8("MALFORMED[" + std::to_string(len) + "]");
        return mcj_str_from_utf8("UNMAPPABLE[" + std::to_string(len) + "]");
    }
};
struct McjInputLenEx : McjThrowable {
    int32_t input_len = 0;
    McjInputLenEx(const McjClassInfo* k, int32_t l = 0)
        : McjThrowable(k, mcj_str_from_utf8("Input length = " + std::to_string(l)), nullptr), input_len(l) {}
};
struct McjCharsetDecoderObj : McjObj {
    McjCharsetObj* cs = nullptr;
    int malformed_action = 2; // REPORT
    int unmappable_action = 2;
    std::u16string replacement = u"\uFFFD";
    explicit McjCharsetDecoderObj(McjCharsetObj* c) : McjObj(&MCJ_CLS_java_nio_charset_CharsetDecoder), cs(c) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(cs); }
};
struct McjCharsetEncoderObj : McjObj {
    McjCharsetObj* cs = nullptr;
    int malformed_action = 2; // REPORT
    int unmappable_action = 2;
    std::vector<int8_t> replacement = { '?' };
    explicit McjCharsetEncoderObj(McjCharsetObj* c) : McjObj(&MCJ_CLS_java_nio_charset_CharsetEncoder), cs(c) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(cs); }
};
} // namespace

McjObj* mcj_new_MalformedInputException() { return mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_MalformedInputException, 0); }
McjObj* mcj_new_UnmappableCharacterException() { return mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_UnmappableCharacterException, 0); }
void rt_MalformedInputException_init_I(McjObj* self, int32_t l) {
    auto* e = static_cast<McjInputLenEx*>(mcj_check_null(self));
    e->input_len = l;
    e->detail_message = mcj_str_from_utf8("Input length = " + std::to_string(l));
}
int32_t rt_MalformedInputException_getInputLength(McjObj* self) {
    return static_cast<McjInputLenEx*>(mcj_check_null(self))->input_len;
}

McjObj* mcj_coding_error_ignore() { static McjCodingErrorActionObj a("IGNORE", 0); return &a; }
McjObj* mcj_coding_error_replace() { static McjCodingErrorActionObj a("REPLACE", 1); return &a; }
McjObj* mcj_coding_error_report() { static McjCodingErrorActionObj a("REPORT", 2); return &a; }
McjObj* mcj_coder_result_underflow() { static McjCoderResultObj r(0, 0); return &r; }
McjObj* mcj_coder_result_overflow() { static McjCoderResultObj r(1, 0); return &r; }

int32_t rt_CoderResult_isUnderflow(McjObj* s) { return static_cast<McjCoderResultObj*>(mcj_check_null(s))->kind == 0 ? 1 : 0; }
int32_t rt_CoderResult_isOverflow(McjObj* s) { return static_cast<McjCoderResultObj*>(mcj_check_null(s))->kind == 1 ? 1 : 0; }
int32_t rt_CoderResult_isError(McjObj* s) { return static_cast<McjCoderResultObj*>(mcj_check_null(s))->kind >= 2 ? 1 : 0; }
int32_t rt_CoderResult_isMalformed(McjObj* s) { return static_cast<McjCoderResultObj*>(mcj_check_null(s))->kind == 2 ? 1 : 0; }
int32_t rt_CoderResult_isUnmappable(McjObj* s) { return static_cast<McjCoderResultObj*>(mcj_check_null(s))->kind == 3 ? 1 : 0; }
int32_t rt_CoderResult_length(McjObj* s) {
    auto* r = static_cast<McjCoderResultObj*>(mcj_check_null(s));
    if (r->kind < 2) mcj_throw_uoe();
    return r->len;
}
void rt_CoderResult_throwException(McjObj* s) {
    auto* r = static_cast<McjCoderResultObj*>(mcj_check_null(s));
    if (r->kind == 0) mcj_throw_buffer_underflow();
    if (r->kind == 1) mcj_throw_buffer_overflow();
    if (r->kind == 2) mcj_throw(mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_MalformedInputException, r->len));
    mcj_throw(mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_UnmappableCharacterException, r->len));
}

static bool decode_utf8_strict(const uint8_t* data, size_t len, int action, const std::u16string& repl, std::u16string& out, int32_t& bad_len) {
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = data[i];
        if (b0 < 0x80) {
            out.push_back(static_cast<char16_t>(b0));
            ++i;
            continue;
        }
        uint32_t cp = 0;
        size_t seq = 1;
        bool ok = false;
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 < len && (data[i + 1] & 0xC0) == 0x80) {
                cp = ((uint32_t(b0 & 0x1F) << 6) | uint32_t(data[i + 1] & 0x3F));
                seq = 2; ok = true;
            }
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 < len && (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80) {
                cp = (uint32_t(b0 & 0x0F) << 12) | (uint32_t(data[i + 1] & 0x3F) << 6) | uint32_t(data[i + 2] & 0x3F);
                if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) { seq = 3; ok = true; }
            } else if (i + 1 < len && (data[i + 1] & 0xC0) == 0x80) {
                seq = 2;
            }
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 < len && (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80 && (data[i + 3] & 0xC0) == 0x80) {
                cp = (uint32_t(b0 & 0x07) << 18) | (uint32_t(data[i + 1] & 0x3F) << 12) |
                     (uint32_t(data[i + 2] & 0x3F) << 6) | uint32_t(data[i + 3] & 0x3F);
                if (cp >= 0x10000 && cp <= 0x10FFFF) { seq = 4; ok = true; }
            }
        }
        if (ok) {
            if (cp <= 0xFFFF) {
                out.push_back(static_cast<char16_t>(cp));
            } else {
                cp -= 0x10000;
                out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
                out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            }
            i += seq;
        } else {
            if (action == 2) { bad_len = static_cast<int32_t>(seq); return false; }
            if (action == 1) out += repl;
            i += seq;
        }
    }
    return true;
}

McjObj* rt_Charset_newDecoder(McjObj* self) {
    return mcj_alloc<McjCharsetDecoderObj>(static_cast<McjCharsetObj*>(mcj_check_null(self)));
}
McjObj* rt_Charset_newEncoder(McjObj* self) {
    return mcj_alloc<McjCharsetEncoderObj>(static_cast<McjCharsetObj*>(mcj_check_null(self)));
}
McjObj* rt_Charset_decode(McjObj* self, McjObj* bb) {
    auto* dec = static_cast<McjCharsetDecoderObj*>(rt_Charset_newDecoder(self));
    dec->malformed_action = 1;
    dec->unmappable_action = 1;
    return rt_CharsetDecoder_decode_BB(dec, bb);
}
McjObj* rt_Charset_encode_CB(McjObj* self, McjObj* cb) {
    auto* enc = static_cast<McjCharsetEncoderObj*>(rt_Charset_newEncoder(self));
    enc->malformed_action = 1;
    enc->unmappable_action = 1;
    return rt_CharsetEncoder_encode_CB(enc, cb);
}
McjObj* rt_Charset_encode_S(McjObj* self, McjObj* str) {
    return rt_Charset_encode_CB(self, rt_CharBuffer_wrap_CS(str));
}

McjObj* rt_CharsetDecoder_charset(McjObj* s) { return static_cast<McjCharsetDecoderObj*>(mcj_check_null(s))->cs; }
float rt_CharsetDecoder_averageCharsPerByte(McjObj* s) { mcj_check_null(s); return 1.0f; }
float rt_CharsetDecoder_maxCharsPerByte(McjObj* s) { mcj_check_null(s); return 2.0f; }
McjObj* rt_CharsetDecoder_onMalformedInput(McjObj* s, McjObj* act) {
    auto* d = static_cast<McjCharsetDecoderObj*>(mcj_check_null(s));
    d->malformed_action = static_cast<McjCodingErrorActionObj*>(mcj_check_null(act))->kind;
    return d;
}
McjObj* rt_CharsetDecoder_onUnmappableCharacter(McjObj* s, McjObj* act) {
    auto* d = static_cast<McjCharsetDecoderObj*>(mcj_check_null(s));
    d->unmappable_action = static_cast<McjCodingErrorActionObj*>(mcj_check_null(act))->kind;
    return d;
}
McjObj* rt_CharsetDecoder_replaceWith(McjObj* s, McjObj* r) {
    auto* d = static_cast<McjCharsetDecoderObj*>(mcj_check_null(s));
    d->replacement = static_cast<McjString*>(mcj_check_null(r))->data;
    return d;
}
McjObj* rt_CharsetDecoder_reset(McjObj* s) { return mcj_check_null(s); }
McjObj* rt_CharsetDecoder_flush(McjObj* s, McjObj* out) { mcj_check_null(s); mcj_check_null(out); return mcj_coder_result_underflow(); }
McjObj* rt_CharsetDecoder_decode_BB(McjObj* s, McjObj* bb_obj) {
    auto* d = static_cast<McjCharsetDecoderObj*>(mcj_check_null(s));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    int32_t rem = bb->lim - bb->pos;
    const uint8_t* ptr = bb->data() + bb->pos;
    std::u16string out;
    const std::string& cn = d->cs->canonical;
    if (cn == "UTF-8") {
        int32_t bad_len = 1;
        if (!decode_utf8_strict(ptr, static_cast<size_t>(rem), d->malformed_action, d->replacement, out, bad_len)) {
            mcj_throw(mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_MalformedInputException, bad_len));
        }
    } else if (cn == "US-ASCII") {
        for (int32_t i = 0; i < rem; ++i) {
            if (ptr[i] < 0x80) out.push_back(static_cast<char16_t>(ptr[i]));
            else if (d->malformed_action == 2) mcj_throw(mcj_alloc<McjInputLenEx>(&MCJ_CLS_java_nio_charset_MalformedInputException, 1));
            else if (d->malformed_action == 1) out += d->replacement;
        }
    } else {
        auto* tmp = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, rem);
        if (rem > 0) std::memcpy(tmp->elems.data(), ptr, static_cast<size_t>(rem));
        auto* str = mcj_alloc<McjString>();
        rt_String_init_BCs(str, tmp, d->cs);
        out = std::move(str->data);
    }
    bb->pos = bb->lim;
    auto* arr = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, static_cast<int32_t>(out.size()));
    for (size_t i = 0; i < out.size(); ++i) arr->elems[i] = static_cast<uint16_t>(out[i]);
    return mcj_alloc<McjCharBufferObj>(arr, 0, arr->length, false);
}
McjObj* rt_CharsetDecoder_decode_3(McjObj* s, McjObj* in_obj, McjObj* out_obj, int32_t /*end_of_input*/) {
    auto* d = static_cast<McjCharsetDecoderObj*>(mcj_check_null(s));
    auto* in = static_cast<McjByteBufferObj*>(mcj_check_null(in_obj));
    auto* out = static_cast<McjCharBufferObj*>(mcj_check_null(out_obj));
    int32_t rem = in->lim - in->pos;
    const uint8_t* ptr = in->data() + in->pos;
    std::u16string dec;
    int32_t bad_len = 1;
    if (d->cs->canonical == "UTF-8") {
        if (!decode_utf8_strict(ptr, static_cast<size_t>(rem), d->malformed_action, d->replacement, dec, bad_len)) {
            return mcj_alloc<McjCoderResultObj>(2, bad_len);
        }
    } else {
        for (int32_t i = 0; i < rem; ++i) dec.push_back(static_cast<char16_t>(ptr[i]));
    }
    int32_t avail = out->lim - out->pos;
    if (static_cast<int32_t>(dec.size()) > avail) return mcj_coder_result_overflow();
    for (char16_t c : dec) out->put_at(out->pos++, static_cast<uint16_t>(c));
    in->pos = in->lim;
    return mcj_coder_result_underflow();
}

McjObj* rt_CharsetEncoder_charset(McjObj* s) { return static_cast<McjCharsetEncoderObj*>(mcj_check_null(s))->cs; }
McjObj* rt_CharsetEncoder_onMalformedInput(McjObj* s, McjObj* act) {
    auto* e = static_cast<McjCharsetEncoderObj*>(mcj_check_null(s));
    e->malformed_action = static_cast<McjCodingErrorActionObj*>(mcj_check_null(act))->kind;
    return e;
}
McjObj* rt_CharsetEncoder_onUnmappableCharacter(McjObj* s, McjObj* act) {
    auto* e = static_cast<McjCharsetEncoderObj*>(mcj_check_null(s));
    e->unmappable_action = static_cast<McjCodingErrorActionObj*>(mcj_check_null(act))->kind;
    return e;
}
McjObj* rt_CharsetEncoder_replaceWith(McjObj* s, McjObj* arr) {
    auto* e = static_cast<McjCharsetEncoderObj*>(mcj_check_null(s));
    auto* a = static_cast<McjByteArray*>(mcj_check_null(arr));
    e->replacement = a->elems;
    return e;
}
McjObj* rt_CharsetEncoder_reset(McjObj* s) { return mcj_check_null(s); }
McjObj* rt_CharsetEncoder_flush(McjObj* s, McjObj* out) { mcj_check_null(s); mcj_check_null(out); return mcj_coder_result_underflow(); }
int32_t rt_CharsetEncoder_canEncode_C(McjObj* s, int32_t c) {
    auto* e = static_cast<McjCharsetEncoderObj*>(mcj_check_null(s));
    uint16_t u = static_cast<uint16_t>(c);
    if (e->cs->canonical == "US-ASCII") return u < 0x80 ? 1 : 0;
    if (e->cs->canonical == "ISO-8859-1") return u <= 0xFF ? 1 : 0;
    return (u < 0xD800 || u > 0xDFFF) ? 1 : 0;
}
McjObj* rt_CharsetEncoder_encode_CB(McjObj* s, McjObj* cb_obj) {
    auto* e = static_cast<McjCharsetEncoderObj*>(mcj_check_null(s));
    auto* cb = static_cast<McjCharBufferObj*>(mcj_check_null(cb_obj));
    McjString* str = cb->j_toString();
    cb->pos = cb->lim;
    McjObj* bytes = rt_String_getBytes_Cs(str, e->cs);
    return rt_ByteBuffer_wrap_B(bytes);
}

// URLDecoder.decode
static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}
McjObj* rt_URLDecoder_decode_CS(McjObj* s_obj, McjObj* cs_obj) {
    std::string in = static_cast<McjString*>(mcj_check_null(s_obj))->to_utf8();
    mcj_check_null(cs_obj);
    std::string raw;
    raw.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '+') {
            raw.push_back(' ');
        } else if (in[i] == '%') {
            if (i + 2 >= in.size()) mcj_throw_iae("URLDecoder: Incomplete trailing escape (%) pattern");
            int hi = hex_val(in[i + 1]), lo = hex_val(in[i + 2]);
            if (hi < 0 || lo < 0) mcj_throw_iae("URLDecoder: Illegal hex characters in escape (%) pattern");
            raw.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            raw.push_back(in[i]);
        }
    }
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(raw.size()));
    if (!raw.empty()) std::memcpy(arr->elems.data(), raw.data(), raw.size());
    auto* out = mcj_alloc<McjString>();
    rt_String_init_BCs(out, arr, cs_obj);
    return out;
}
McjObj* rt_URLDecoder_decode_S(McjObj* s_obj, McjObj* enc_obj) {
    return rt_URLDecoder_decode_CS(s_obj, rt_Charset_forName(enc_obj));
}

// ===========================================================================
// SDK-tool Phase A: ByteBuffer internal helpers, RandomAccessFile, FileChannel,
// PushbackInputStream, Console, File.getCanonicalFile, Files.move, URL
// ===========================================================================
namespace mcj_rt_internal {
const uint8_t* bb_readable_ptr(McjObj* bb_obj, int32_t& out_rem) {
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    out_rem = bb->lim - bb->pos;
    if (out_rem <= 0) { out_rem = 0; return nullptr; }
    return bb->data() + bb->pos;
}
void bb_advance(McjObj* bb_obj, int32_t n) {
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    bb->pos += n;
}
} // namespace mcj_rt_internal

McjObj* rt_ByteBuffer_asReadOnlyBuffer(McjObj* self) {
    auto* d = static_cast<McjByteBufferObj*>(rt_ByteBuffer_duplicate(self));
    d->read_only = true;
    return d;
}

McjObj* rt_File_getCanonicalFile(McjObj* self) {
    auto* s = static_cast<McjString*>(rt_File_getCanonicalPath(self));
    return mcj_alloc<McjFileObj>(s->to_utf8());
}

McjObj* mcj_standard_copy_option(int32_t ord) {
    static const char* const kNames[3] = { "REPLACE_EXISTING", "COPY_ATTRIBUTES", "ATOMIC_MOVE" };
    static McjEnumBase* vals[3] = { nullptr, nullptr, nullptr };
    if (ord < 0 || ord >= 3) ord = 0;
    if (!vals[ord]) {
        auto* e = new McjEnumBase(&MCJ_CLS_java_nio_file_StandardCopyOption);
        e->enum_name = mcj_str_literal(kNames[ord], std::strlen(kNames[ord]));
        e->enum_ordinal = ord;
        mcj_gc_pin_object(e);
        vals[ord] = e;
    }
    return vals[ord];
}

McjObj* rt_Files_move(McjObj* src_obj, McjObj* dst_obj, McjObj* opts_obj) {
    const std::string& src = static_cast<McjPathObj*>(mcj_check_null(src_obj))->path;
    const std::string& dst = static_cast<McjPathObj*>(mcj_check_null(dst_obj))->path;
    bool replace = false;
    if (auto* arr = dynamic_cast<McjObjArray*>(opts_obj)) {
        for (int32_t i = 0; i < arr->length; ++i) {
            if (arr->elems[static_cast<size_t>(i)] == mcj_standard_copy_option(0)) replace = true;
        }
    }
    std::error_code ec;
    if (replace) fs::remove(dst, ec);
    ec.clear();
    fs::rename(src, dst, ec);
    if (ec) {
        ec.clear();
        auto cp_opt = replace ? fs::copy_options::overwrite_existing : fs::copy_options::none;
        fs::copy_file(src, dst, cp_opt, ec);
        if (ec) mcj_throw_ioe(ec.message().c_str());
        fs::remove(src, ec);
    }
    return dst_obj;
}
McjObj* rt_Files_getPosixFilePermissions(McjObj* path, McjObj* /*opts*/) {
    mcj_check_null(path);
    return mcj_new_HashSet();
}
McjObj* rt_Files_setPosixFilePermissions(McjObj* path, McjObj* perms) {
    mcj_check_null(path);
    mcj_check_null(perms);
    return path;
}

namespace {
struct McjPushbackIS : McjFilterInputStream {
    std::vector<int32_t> pb;
    explicit McjPushbackIS(McjInputStream* inner = nullptr)
        : McjFilterInputStream(&MCJ_CLS_java_io_PushbackInputStream, inner) {}
    int32_t is_read() override {
        if (!pb.empty()) {
            int32_t b = pb.back();
            pb.pop_back();
            return b & 0xFF;
        }
        return in ? in->is_read() : -1;
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        mcj_check_null(b);
        if (off < 0 || len < 0 || off > b->length - len) mcj_throw_ioobe();
        if (len == 0) return 0;
        int32_t got = 0;
        while (!pb.empty() && got < len) {
            b->elems[static_cast<size_t>(off + got)] = static_cast<int8_t>(pb.back());
            pb.pop_back();
            ++got;
        }
        if (got < len && in) {
            int32_t r = in->is_read_buf(b, off + got, len - got);
            if (r > 0) got += r;
        }
        return got > 0 ? got : -1;
    }
    int32_t is_available() override {
        return static_cast<int32_t>(pb.size()) + (in ? in->is_available() : 0);
    }
};

struct McjFileChannelObj : McjObj {
    std::shared_ptr<McjSharedFd> sfd;
    std::vector<uint8_t> mem_data;
    size_t mem_pos = 0;
    bool is_mem = false;
    bool mem_closed = false;
    explicit McjFileChannelObj(std::shared_ptr<McjSharedFd> f)
        : McjObj(&MCJ_CLS_java_nio_channels_FileChannel), sfd(std::move(f)) {}
    explicit McjFileChannelObj(std::vector<uint8_t> data)
        : McjObj(&MCJ_CLS_java_nio_channels_FileChannel), mem_data(std::move(data)), is_mem(true) {}
    void j_close() override {
        if (is_mem) { mem_closed = true; mem_data.clear(); return; }
        if (!sfd) return;
        std::lock_guard<std::mutex> lk(sfd->mu);
        if (sfd->fd >= 0) { mcj_io_close(sfd->fd); sfd->fd = -1; }
    }
};

struct McjRandomAccessFileObj : McjObj {
    std::shared_ptr<McjSharedFd> sfd;
    McjFileChannelObj* channel = nullptr;
    McjFileDescriptorObj* fd_obj = nullptr;
    McjRandomAccessFileObj() : McjObj(&MCJ_CLS_java_io_RandomAccessFile) {}
    void j_close() override {
        if (sfd) {
            std::lock_guard<std::mutex> lk(sfd->mu);
            if (sfd->fd >= 0) { mcj_io_close(sfd->fd); sfd->fd = -1; }
        }
        if (fd_obj) fd_obj->fd = -1;
    }
    void mcj_trace(McjGcVisitor& v) override {
        if (channel) v.visit(channel);
        if (fd_obj) v.visit(fd_obj);
    }
};

struct McjUrlObj : McjObj {
    std::string spec;
    std::string resource_path;
    McjUrlObj(std::string s, std::string rp)
        : McjObj(&MCJ_CLS_java_net_URL), spec(std::move(s)), resource_path(std::move(rp)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(spec); }
};
} // namespace

McjObj* mcj_new_PushbackInputStream() { return mcj_alloc<McjPushbackIS>(); }
void rt_PushbackIS_init(McjObj* self, McjObj* in) {
    static_cast<McjPushbackIS*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(in);
}
void rt_PushbackIS_init_I(McjObj* self, McjObj* in, int32_t size) {
    if (size <= 0) mcj_throw_iae("size <= 0");
    static_cast<McjPushbackIS*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(in);
}
void rt_PushbackIS_unread_I(McjObj* self, int32_t b) {
    static_cast<McjPushbackIS*>(mcj_check_null(self))->pb.push_back(b & 0xFF);
}
McjObj* mcj_new_CharArrayReader() { return mcj_alloc<McjCharArrayRdr>(); }
void rt_CharArrayReader_init_C(McjObj* self, McjObj* buf) {
    auto* r = static_cast<McjCharArrayRdr*>(mcj_check_null(self));
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(buf));
    r->buf = arr;
    r->pos = 0;
    r->count = arr->length;
}
void rt_CharArrayReader_init_CII(McjObj* self, McjObj* buf, int32_t off, int32_t len) {
    auto* r = static_cast<McjCharArrayRdr*>(mcj_check_null(self));
    auto* arr = static_cast<McjCharArray*>(mcj_check_null(buf));
    if (off < 0 || off > arr->length || len < 0 || static_cast<int64_t>(off) + len < 0) {
        mcj_throw_iae("Invalid CharArrayReader offset/length");
    }
    r->buf = arr;
    r->pos = off;
    int64_t end = static_cast<int64_t>(off) + len;
    r->count = end > arr->length ? arr->length : static_cast<int32_t>(end);
}
McjObj* mcj_new_PushbackReader() { return mcj_alloc<McjPushbackRdr>(); }
void rt_PushbackReader_init(McjObj* self, McjObj* in) { rt_PushbackReader_init_I(self, in, 1); }
void rt_PushbackReader_init_I(McjObj* self, McjObj* in, int32_t size) {
    auto* r = static_cast<McjPushbackRdr*>(mcj_check_null(self));
    auto* inner = static_cast<McjReader*>(mcj_check_null(in));
    if (size <= 0) mcj_throw_iae("size <= 0");
    r->in = inner;
    r->cap = size;
    r->pb.clear();
}
void rt_PushbackReader_unread_I(McjObj* self, int32_t c) {
    auto* r = static_cast<McjPushbackRdr*>(mcj_check_null(self));
    if (static_cast<int32_t>(r->pb.size()) >= r->cap) mcj_throw_ioe("Pushback buffer overflow");
    r->pb.push_back(c & 0xFFFF);
}
McjObj* mcj_new_CharArrayWriter() { return mcj_alloc<McjCharArrayWr>(); }
void rt_CharArrayWriter_init(McjObj* self) { (void)mcj_check_null(self); }
void rt_CharArrayWriter_init_I(McjObj* self, int32_t initialSize) {
    auto* w = static_cast<McjCharArrayWr*>(mcj_check_null(self));
    if (initialSize < 0) mcj_throw_iae("Negative initial size");
    if (initialSize > 0 && initialSize <= (1 << 20)) w->buf.reserve(static_cast<size_t>(initialSize));
}
McjObj* rt_CharArrayWriter_toCharArray(McjObj* self) {
    auto* w = static_cast<McjCharArrayWr*>(mcj_check_null(self));
    int32_t n = static_cast<int32_t>(w->buf.size());
    auto* arr = mcj_alloc<McjCharArray>(&MCJ_CLS_ARR_C, n);
    for (int32_t i = 0; i < n; ++i) arr->elems[static_cast<size_t>(i)] = static_cast<uint16_t>(w->buf[static_cast<size_t>(i)]);
    return arr;
}
int32_t rt_CharArrayWriter_size(McjObj* self) {
    return static_cast<int32_t>(static_cast<McjCharArrayWr*>(mcj_check_null(self))->buf.size());
}
void rt_CharArrayWriter_reset(McjObj* self) {
    static_cast<McjCharArrayWr*>(mcj_check_null(self))->buf.clear();
}

static std::shared_ptr<McjSharedFd> open_raf_fd(const std::string& path, const std::string& mode) {
    int flags = O_RDONLY;
    bool writable = false;
    if (mode == "r") { flags = O_RDONLY; }
    else if (mode == "rw" || mode == "rws" || mode == "rwd") { flags = O_RDWR | O_CREAT; writable = true; }
    else mcj_throw_iae(("Illegal mode \"" + mode + "\"").c_str());
    int fd = mcj_io_open(path.c_str(), flags, 0666);
    if (fd < 0) {
        if (errno == ENOENT) mcj_throw_fnfe(path.c_str());
        mcj_throw_ioe(std::strerror(errno));
    }
    auto sfd = std::make_shared<McjSharedFd>();
    sfd->fd = fd;
    sfd->writable = writable;
    return sfd;
}

McjObj* mcj_new_RandomAccessFile() { return mcj_alloc<McjRandomAccessFileObj>(); }
void rt_RAF_init_FS(McjObj* self, McjObj* file_obj, McjObj* mode_obj) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    const std::string& p = static_cast<McjFileObj*>(mcj_check_null(file_obj))->path;
    std::string m = static_cast<McjString*>(mcj_check_null(mode_obj))->to_utf8();
    raf->sfd = open_raf_fd(p, m);
}
void rt_RAF_init_SS(McjObj* self, McjObj* path_obj, McjObj* mode_obj) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(path_obj))->to_utf8();
    std::string m = static_cast<McjString*>(mcj_check_null(mode_obj))->to_utf8();
    raf->sfd = open_raf_fd(p, m);
}
McjObj* rt_FIS_getChannel(McjObj* self) {
    auto* is = static_cast<McjFileIS*>(mcj_check_null(self));
    if (!is->channel) {
        McjGcKeep _ki(is);
        is->channel = mcj_alloc<McjFileChannelObj>(is->sfd);
    }
    return is->channel;
}
McjObj* rt_FOS_getChannel(McjObj* self) {
    auto* os = static_cast<McjFileOS*>(mcj_check_null(self));
    if (!os->channel) {
        McjGcKeep _ko(os);
        os->channel = mcj_alloc<McjFileChannelObj>(os->sfd);
    }
    return os->channel;
}
McjObj* rt_RAF_getChannel(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->channel) raf->channel = mcj_alloc<McjFileChannelObj>(raf->sfd);
    return raf->channel;
}
McjObj* rt_RAF_getFD(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    int32_t cur_fd = -1;
    if (raf->sfd) {
        std::lock_guard<std::mutex> lk(raf->sfd->mu);
        cur_fd = static_cast<int32_t>(raf->sfd->fd);
    }
    if (!raf->fd_obj) {
        McjGcKeep _kr(raf);
        raf->fd_obj = mcj_alloc<McjFileDescriptorObj>(cur_fd);
    } else if (cur_fd < 0) {
        raf->fd_obj->fd = -1;
    }
    return raf->fd_obj;
}
int64_t rt_RAF_length(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    mcj_io_stat_t st{};
    if (mcj_io_fstat(raf->sfd->fd, &st) != 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(st.st_size);
}
int64_t rt_RAF_getFilePointer(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    int64_t pos = mcj_io_lseek(raf->sfd->fd, 0, SEEK_CUR);
    if (pos < 0) mcj_throw_ioe(std::strerror(errno));
    return pos;
}
void rt_RAF_seek(McjObj* self, int64_t pos) {
    if (pos < 0) mcj_throw_ioe("Negative seek offset");
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    if (mcj_io_lseek(raf->sfd->fd, pos, SEEK_SET) < 0) mcj_throw_ioe(std::strerror(errno));
}
void rt_RAF_setLength(McjObj* self, int64_t new_len) {
    if (new_len < 0) mcj_throw_ioe("Negative length");
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    if (mcj_io_ftruncate(raf->sfd->fd, new_len) != 0) mcj_throw_ioe(std::strerror(errno));
    int64_t cur = mcj_io_lseek(raf->sfd->fd, 0, SEEK_CUR);
    if (cur > new_len) mcj_io_lseek(raf->sfd->fd, new_len, SEEK_SET);
}
int32_t rt_RAF_read_BII(McjObj* self, McjObj* buf_obj, int32_t off, int32_t len) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    if (off < 0 || len < 0 || off > arr->length - len) mcj_throw_ioobe();
    if (len == 0) return 0;
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    int64_t r = mcj_io_read(raf->sfd->fd, arr->elems.data() + off, static_cast<size_t>(len));
    if (r < 0) mcj_throw_ioe(std::strerror(errno));
    return r == 0 ? -1 : static_cast<int32_t>(r);
}
int32_t rt_RAF_read_B(McjObj* self, McjObj* buf_obj) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    return rt_RAF_read_BII(self, buf_obj, 0, arr->length);
}
int32_t rt_RAF_read(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    uint8_t b = 0;
    int64_t r = mcj_io_read(raf->sfd->fd, &b, 1);
    if (r < 0) mcj_throw_ioe(std::strerror(errno));
    return r == 0 ? -1 : static_cast<int32_t>(b);
}
void rt_RAF_write_BII(McjObj* self, McjObj* buf_obj, int32_t off, int32_t len) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    if (off < 0 || len < 0 || off > arr->length - len) mcj_throw_ioobe();
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    int32_t done = 0;
    while (done < len) {
        int64_t w = mcj_io_write(raf->sfd->fd, arr->elems.data() + off + done, static_cast<size_t>(len - done));
        if (w < 0) mcj_throw_ioe(std::strerror(errno));
        done += static_cast<int32_t>(w);
    }
}
void rt_RAF_write_B(McjObj* self, McjObj* buf_obj) {
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    rt_RAF_write_BII(self, buf_obj, 0, arr->length);
}
void rt_RAF_write_I(McjObj* self, int32_t b) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    uint8_t v = static_cast<uint8_t>(b & 0xFF);
    if (mcj_io_write(raf->sfd->fd, &v, 1) != 1) mcj_throw_ioe(std::strerror(errno));
}
void rt_RAF_close(McjObj* self) { mcj_check_null(self)->j_close(); }

int64_t rt_FileChannel_size(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (fc->is_mem) {
        if (fc->mem_closed) mcj_throw_ioe("Channel closed");
        return static_cast<int64_t>(fc->mem_data.size());
    }
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    mcj_io_stat_t st{};
    if (mcj_io_fstat(fc->sfd->fd, &st) != 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(st.st_size);
}
int64_t rt_FileChannel_position(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (fc->is_mem) {
        if (fc->mem_closed) mcj_throw_ioe("Channel closed");
        return static_cast<int64_t>(fc->mem_pos);
    }
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    int64_t p = mcj_io_lseek(fc->sfd->fd, 0, SEEK_CUR);
    if (p < 0) mcj_throw_ioe(std::strerror(errno));
    return p;
}
McjObj* rt_FileChannel_position_J(McjObj* self, int64_t pos) {
    if (pos < 0) mcj_throw_iae("Negative position");
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (fc->is_mem) {
        if (fc->mem_closed) mcj_throw_ioe("Channel closed");
        fc->mem_pos = static_cast<size_t>(pos);
        return fc;
    }
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    if (mcj_io_lseek(fc->sfd->fd, pos, SEEK_SET) < 0) mcj_throw_ioe(std::strerror(errno));
    return fc;
}
int32_t rt_FileChannel_read_BB(McjObj* self, McjObj* bb_obj) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    if (bb->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (fc->is_mem) {
        if (fc->mem_closed) mcj_throw_ioe("Channel closed");
        int32_t rem = bb->lim - bb->pos;
        if (rem <= 0) return 0;
        if (fc->mem_pos >= fc->mem_data.size()) return -1;
        size_t take = std::min(static_cast<size_t>(rem), fc->mem_data.size() - fc->mem_pos);
        std::memcpy(bb->data() + bb->pos, fc->mem_data.data() + fc->mem_pos, take);
        fc->mem_pos += take;
        bb->pos += static_cast<int32_t>(take);
        return static_cast<int32_t>(take);
    }
    if (!fc->sfd) mcj_throw_ioe("Channel closed");
    int32_t rem = bb->lim - bb->pos;
    int64_t r = 0;
    bool closed = false;
    int saved_errno = 0;
    {
        std::lock_guard<std::mutex> lk(fc->sfd->mu);
        if (fc->sfd->fd < 0) {
            closed = true;
        } else if (rem > 0) {
            do {
                r = mcj_io_read(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem));
            } while (r < 0 && errno == EINTR);
            if (r < 0) saved_errno = errno;
        }
    }
    if (closed) mcj_throw_ioe("Channel closed");
    if (saved_errno != 0) mcj_throw_ioe(std::strerror(saved_errno));
    if (rem <= 0) return 0;
    if (r == 0) return -1;
    bb->pos += static_cast<int32_t>(r);
    return static_cast<int32_t>(r);
}
int32_t rt_FileChannel_read_BBJ(McjObj* self, McjObj* bb_obj, int64_t pos) {
    if (pos < 0) mcj_throw_iae("Negative position");
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    if (bb->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    int32_t rem = bb->lim - bb->pos;
    if (rem <= 0) return 0;
#ifdef _WIN32
    std::lock_guard<std::mutex> lk(fc->sfd->mu);
    if (fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    int64_t r = mcj_io_pread_preserve_pos(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem),
                                          static_cast<uint64_t>(pos));
#else
    int64_t r = mcj_io_pread_once(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem),
                                  static_cast<uint64_t>(pos));
#endif
    if (r < 0) mcj_throw_ioe(std::strerror(errno));
    if (r == 0) return -1;
    bb->pos += static_cast<int32_t>(r);
    return static_cast<int32_t>(r);
}
int32_t rt_FileChannel_write_BB(McjObj* self, McjObj* bb_obj) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    if (fc->is_mem) mcj_throw_ioe("Channel not writable");
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    if (!fc->sfd->writable) mcj_throw_ioe("Channel not writable");
    int32_t rem = bb->lim - bb->pos;
    if (rem <= 0) return 0;
    std::lock_guard<std::mutex> lk(fc->sfd->mu);
    int64_t w = mcj_io_write(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem));
    if (w < 0) mcj_throw_ioe(std::strerror(errno));
    bb->pos += static_cast<int32_t>(w);
    return static_cast<int32_t>(w);
}
McjObj* rt_FileChannel_truncate(McjObj* self, int64_t size) {
    if (size < 0) mcj_throw_iae("Negative size");
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (fc->is_mem) mcj_throw_ioe("Channel not writable");
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    if (!fc->sfd->writable) mcj_throw_ioe("Channel not writable");
    std::lock_guard<std::mutex> lk(fc->sfd->mu);
    mcj_io_stat_t st{};
    if (mcj_io_fstat(fc->sfd->fd, &st) != 0) mcj_throw_ioe(std::strerror(errno));
    if (size < static_cast<int64_t>(st.st_size)) {
        if (mcj_io_ftruncate(fc->sfd->fd, size) != 0) mcj_throw_ioe(std::strerror(errno));
    }
    int64_t cur = mcj_io_lseek(fc->sfd->fd, 0, SEEK_CUR);
    if (cur > size) mcj_io_lseek(fc->sfd->fd, size, SEEK_SET);
    return fc;
}
void rt_FileChannel_close(McjObj* self) { mcj_check_null(self)->j_close(); }
int32_t rt_FileChannel_isOpen(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (fc->is_mem) return fc->mem_closed ? 0 : 1;
    return (fc->sfd && fc->sfd->fd >= 0) ? 1 : 0;
}

McjObj* rt_Console_readPassword(McjObj* self, McjObj* /*fmt*/, McjObj* /*args*/) {
    mcj_check_null(self);
    return nullptr;
}

namespace mcj_rt_internal {
McjObj* make_resource_url(const std::string& resource_path) {
    return mcj_alloc<McjUrlObj>("mcj-resource:/" + resource_path, resource_path);
}
McjObj* make_stream_from_list(McjObj* list);
} // namespace mcj_rt_internal

static std::string file_uri_to_path(const std::string& spec);
static std::string url_resource_path_from_spec(const std::string& spec) {
    if (spec.rfind("mcj-resource:/", 0) == 0) return spec.substr(14);
    return "";
}

McjObj* rt_URL_openStream(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    std::string rp = !u->resource_path.empty() ? u->resource_path : url_resource_path_from_spec(u->spec);
    if (!rp.empty()) {
        if (McjObj* is = rt_ClassLoader_getSystemResourceAsStream(mcj_str_from_utf8(rp))) return is;
        mcj_throw_fnfe(u->spec.c_str());
    }
    if (u->spec.rfind("mcj-resource:", 0) == 0) {
        mcj_throw_fnfe(u->spec.c_str());
    }
    std::string fp = file_uri_to_path(u->spec);
    if (!fp.empty()) {
        McjObj* fis = mcj_new_FileInputStream();
        McjGcKeep _kfis(fis);
        rt_FIS_init_S(fis, mcj_str_from_utf8(fp));
        return fis;
    }
    mcj_throw_fnfe(u->spec.c_str());
}

// ===========================================================================
// SDK-tool Phase B: ObjectOutputStream, URI, FileSystem(s), FileChannel.open/map,
// Files.newInputStream/newOutputStream/newBufferedReader/Writer/list/walk,
// Path.relativize/startsWith/toUri, StandardOpenOption/FileVisitResult/MapMode,
// javax.xml.stream.XMLInputFactory/XMLStreamReader
// ===========================================================================
// Java Object Serialization Stream Protocol writer: STREAM_MAGIC/STREAM_VERSION
// followed by OpenJDK BlockDataOutputStream 1024-byte TC_BLOCKDATA /
// TC_BLOCKDATALONG framing for primitive and raw-byte writes.
struct McjObjectOS : McjDataOutputStream {
    static constexpr int32_t kMaxBlockSize = 1024;
    int8_t buf[kMaxBlockSize]{};
    int32_t pos = 0;

    McjObjectOS() : McjDataOutputStream(&MCJ_CLS_java_io_ObjectOutputStream) {}

    void write_raw(const int8_t* data, int32_t len) {
        if (!out || len <= 0) return;
        McjGcKeep _kself(this);
        auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, len);
        McjGcKeep _ka(arr);
        std::memcpy(arr->elems.data(), data, static_cast<size_t>(len));
        out->os_write_buf(arr, 0, len);
    }

    void write_block_header(int32_t len) {
        if (len <= 0xFF) {
            int8_t hdr[2] = {
                static_cast<int8_t>(0x77), // TC_BLOCKDATA
                static_cast<int8_t>(len & 0xFF),
            };
            write_raw(hdr, 2);
        } else {
            uint32_t u = static_cast<uint32_t>(len);
            int8_t hdr[5] = {
                static_cast<int8_t>(0x7A), // TC_BLOCKDATALONG
                static_cast<int8_t>((u >> 24) & 0xFF),
                static_cast<int8_t>((u >> 16) & 0xFF),
                static_cast<int8_t>((u >> 8) & 0xFF),
                static_cast<int8_t>(u & 0xFF),
            };
            write_raw(hdr, 5);
        }
    }

    void drain() {
        if (pos == 0) return;
        McjGcKeep _kself(this);
        int32_t n = pos;
        struct ResetPos {
            int32_t& p;
            ~ResetPos() { p = 0; }
        } reset_pos{pos};
        write_block_header(n);
        write_raw(buf, n);
    }

    void os_write(int32_t b) override {
        if (pos >= kMaxBlockSize) drain();
        buf[pos++] = static_cast<int8_t>(b & 0xFF);
    }

    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        McjGcKeep _kself(this), _kb(b);
        while (len > 0) {
            if (pos >= kMaxBlockSize) drain();
            if (len >= kMaxBlockSize && pos == 0) {
                write_block_header(kMaxBlockSize);
                if (out) out->os_write_buf(b, off, kMaxBlockSize);
                off += kMaxBlockSize;
                len -= kMaxBlockSize;
            } else {
                int32_t wlen = std::min(len, kMaxBlockSize - pos);
                std::memcpy(buf + pos, b->elems.data() + off, static_cast<size_t>(wlen));
                pos += wlen;
                off += wlen;
                len -= wlen;
            }
        }
    }

    void os_flush() override {
        McjGcKeep _kself(this);
        drain();
        if (out) out->os_flush();
    }

    void os_close() override {
        McjGcKeep _kself(this);
        McjOutputStream* inner = out;
        McjGcKeep _kout(inner);
        struct CloseGuard {
            McjOutputStream* o;
            bool closed = false;
            ~CloseGuard() {
                if (o && !closed) {
                    try { o->os_close(); } catch (...) {}
                }
            }
        } guard{inner};
        drain();
        if (inner) {
            inner->os_flush();
            guard.closed = true;
            inner->os_close();
        }
    }
};
#if MCJ_GC_MODE != 0
template <> struct McjGcTrivialPayload<McjObjectOS> : std::true_type {};
#endif

McjObj* mcj_new_ObjectOutputStream() {
    return mcj_alloc<McjObjectOS>();
}
void rt_OOS_init(McjObj* self, McjObj* out) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_io_ObjectOutputStream) {
        mcj_throw_uoe("ObjectOutputStream subclassing not supported");
    }
    auto* oos = static_cast<McjObjectOS*>(self);
    auto* inner = static_cast<McjOutputStream*>(mcj_check_null(out));
    McjGcKeep _kself(oos), _kout(inner);
    oos->out = inner;
    oos->pos = 0;
    static constexpr int8_t kStreamHeader[4] = {
        static_cast<int8_t>(0xAC), static_cast<int8_t>(0xED),
        static_cast<int8_t>(0x00), static_cast<int8_t>(0x05),
    };
    oos->write_raw(kStreamHeader, 4);
}
void rt_OOS_writeChars(McjObj* self, McjObj* s) {
    mcj_check_null(self);
    auto* str = static_cast<McjString*>(mcj_check_null(s));
    McjGcKeep _kself(self), _ks(str);
    for (char16_t c : str->data) rt_DOS_writeShort(self, static_cast<uint16_t>(c));
}

namespace {
struct McjUriObj : McjObj {
    std::string spec;
    explicit McjUriObj(std::string s = "") : McjObj(&MCJ_CLS_java_net_URI), spec(std::move(s)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(spec); }
    int32_t j_hashCode() override { return mcj_str_from_utf8(spec)->j_hashCode(); }
    bool j_equals(McjObj* o) override {
        auto* u = dynamic_cast<McjUriObj*>(o);
        return u && u->spec == spec;
    }
    int32_t j_compareTo(McjObj* o) override {
        return spec.compare(static_cast<McjUriObj*>(mcj_check_null(o))->spec);
    }
};

[[noreturn]] void throw_fs_not_found(const std::string& msg) {
    McjObj* ex = mcj_new_FileSystemNotFoundException();
    rt_Throwable_init_S(ex, mcj_str_from_utf8(msg));
    mcj_throw(ex);
}

[[noreturn]] void throw_closed_fs() {
    McjObj* ex = mcj_new_ClosedFileSystemException();
    rt_Throwable_init(ex);
    mcj_throw(ex);
}

[[noreturn]] void throw_no_such_file(const std::string& path) {
    McjObj* ex = mcj_new_NoSuchFileException();
    rt_Throwable_init_S(ex, mcj_str_from_utf8(path));
    mcj_throw(ex);
}

uint16_t jrt_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
uint32_t jrt_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t jrt_u64(const uint8_t* p) {
    return static_cast<uint64_t>(jrt_u32(p)) | (static_cast<uint64_t>(jrt_u32(p + 4)) << 32);
}

bool jrt_pread_all(int fd, uint8_t* dst, size_t len, uint64_t off) {
    size_t got = 0;
    while (got < len) {
        int64_t r = mcj_io_pread_once(fd, dst + got, len - got, off + got);
        if (r > 0) got += static_cast<size_t>(r);
        else if (r < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

struct JrtEntry {
    uint16_t method = 0;
    uint64_t csize = 0;
    uint64_t usize = 0;
    uint64_t local_off = 0; // includes zip_base_offset (e.g. 4 for JM\x01\x00)
};

struct JrtModule {
    std::string name;
    std::string jmod_path;
    int fd = -1;
    uint64_t file_size = 0;
    bool loaded = false;
    std::unordered_map<std::string, JrtEntry> files;
    std::unordered_set<std::string> dirs;
    std::vector<std::string> sorted_files;
    std::vector<std::string> sorted_dirs;
    ~JrtModule() {
        if (fd >= 0) { mcj_io_close(fd); fd = -1; }
    }
};

struct JrtState {
    std::string jdk_home;
    bool flat_zip = false;
    mutable std::shared_mutex mu;
    bool closed = false;
    bool all_loaded = false;
    bool packages_loaded = false;
    std::unordered_map<std::string, std::shared_ptr<JrtModule>> modules;
    std::vector<std::string> module_names;
    std::unordered_map<std::string, std::vector<std::string>> packages;
    std::vector<std::string> sorted_packages;

    void close() {
        std::unique_lock<std::shared_mutex> lk(mu);
        closed = true;
        for (auto& kv : modules) {
            if (kv.second && kv.second->fd >= 0) {
                mcj_io_close(kv.second->fd);
                kv.second->fd = -1;
            }
        }
    }

    static bool load_module_locked(JrtModule& mod, std::string& err_out, bool require_classes_prefix = true) {
        if (mod.loaded) return true;
#ifdef _WIN32
        int fd = mcj_io_open(mod.jmod_path.c_str(), O_RDONLY, 0);
#else
        int fd = mcj_io_open(mod.jmod_path.c_str(), O_RDONLY | O_CLOEXEC, 0);
#endif
        if (fd < 0) {
            err_out = "cannot open jmod " + mod.jmod_path + ": " + std::strerror(errno);
            return false;
        }
        mcj_io_stat_t st {};
        if (mcj_io_fstat(fd, &st) != 0 || st.st_size < 22) {
            mcj_io_close(fd);
            err_out = "jmod too small: " + mod.jmod_path;
            return false;
        }
        uint64_t fsz = static_cast<uint64_t>(st.st_size);
        uint8_t magic[4] = {};
        if (!jrt_pread_all(fd, magic, 4, 0)) {
            mcj_io_close(fd);
            err_out = "failed to read jmod header: " + mod.jmod_path;
            return false;
        }
        uint64_t base_hint = (fsz > 26 && magic[0] == 'J' && magic[1] == 'M' && magic[2] == 1 && magic[3] == 0) ? 4 : 0;

        size_t tail_len = static_cast<size_t>(std::min<uint64_t>(fsz, 65557));
        uint64_t tail_off = fsz - tail_len;
        std::vector<uint8_t> tail(tail_len);
        if (!jrt_pread_all(fd, tail.data(), tail_len, tail_off)) {
            mcj_io_close(fd);
            err_out = "failed to read jmod EOCD: " + mod.jmod_path;
            return false;
        }
        int64_t eocd_pos = -1;
        int64_t fallback_eocd = -1;
        for (int64_t i = static_cast<int64_t>(tail_len) - 22; i >= 0; --i) {
            if (jrt_u32(tail.data() + i) == 0x06054b50u) {
                uint16_t clen = jrt_u16(tail.data() + i + 20);
                if (static_cast<size_t>(i) + 22 + clen == tail_len) { eocd_pos = i; break; }
                if (fallback_eocd < 0) fallback_eocd = i;
            }
        }
        if (eocd_pos < 0) eocd_pos = fallback_eocd;
        if (eocd_pos < 0) {
            mcj_io_close(fd);
            err_out = "jmod EOCD not found: " + mod.jmod_path;
            return false;
        }
        uint64_t eocd_abs = tail_off + static_cast<uint64_t>(eocd_pos);
        uint64_t cd_size = jrt_u32(tail.data() + eocd_pos + 12);
        uint64_t cd_off = jrt_u32(tail.data() + eocd_pos + 16);
        uint64_t cd_end_ref = eocd_abs;

        if ((cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu) && eocd_pos >= 20 &&
            jrt_u32(tail.data() + eocd_pos - 20) == 0x07064b50u) {
            uint64_t rel_z64 = jrt_u64(tail.data() + eocd_pos - 12);
            auto try_z64 = [&](uint64_t cand) -> bool {
                uint8_t z64[56];
                if (cand <= fsz && fsz - cand >= 56 && jrt_pread_all(fd, z64, 56, cand) &&
                    jrt_u32(z64) == 0x06064b50u) {
                    cd_end_ref = cand;
                    if (cd_size == 0xFFFFFFFFu) cd_size = jrt_u64(z64 + 40);
                    if (cd_off == 0xFFFFFFFFu) cd_off = jrt_u64(z64 + 48);
                    return true;
                }
                return false;
            };
            if (!(rel_z64 <= fsz - base_hint && try_z64(base_hint + rel_z64))) {
                (void)try_z64(rel_z64);
            }
        }

        auto has_cd_sig = [&](uint64_t p) -> bool {
            if (cd_size > fsz || p > fsz - cd_size) return false;
            if (cd_size == 0) return true;
            uint8_t sig[4];
            return cd_size >= 4 && jrt_pread_all(fd, sig, 4, p) && jrt_u32(sig) == 0x02014b50u;
        };

        uint64_t zip_base = base_hint;
        uint64_t cd_abs = UINT64_MAX;
        if (cd_off <= fsz - base_hint && has_cd_sig(base_hint + cd_off)) {
            cd_abs = base_hint + cd_off;
            zip_base = base_hint;
        } else if (has_cd_sig(cd_off)) {
            cd_abs = cd_off;
            zip_base = 0;
        } else if (cd_size <= cd_end_ref && has_cd_sig(cd_end_ref - cd_size) && cd_end_ref - cd_size >= cd_off) {
            cd_abs = cd_end_ref - cd_size;
            zip_base = cd_abs - cd_off;
        }
        if (cd_abs == UINT64_MAX || cd_size > 256ULL * 1024 * 1024) {
            mcj_io_close(fd);
            err_out = "invalid jmod central directory bounds: " + mod.jmod_path;
            return false;
        }

        std::vector<uint8_t> cd(static_cast<size_t>(cd_size));
        if (cd_size > 0 && !jrt_pread_all(fd, cd.data(), cd.size(), cd_abs)) {
            mcj_io_close(fd);
            err_out = "failed to read jmod central directory: " + mod.jmod_path;
            return false;
        }

        size_t pos = 0;
        while (pos + 46 <= cd.size() && jrt_u32(cd.data() + pos) == 0x02014b50u) {
            uint16_t method = jrt_u16(cd.data() + pos + 10);
            uint64_t csize = jrt_u32(cd.data() + pos + 20);
            uint64_t usize = jrt_u32(cd.data() + pos + 24);
            uint16_t nlen = jrt_u16(cd.data() + pos + 28);
            uint16_t elen = jrt_u16(cd.data() + pos + 30);
            uint16_t clen = jrt_u16(cd.data() + pos + 32);
            uint64_t local_off = jrt_u32(cd.data() + pos + 42);
            if (pos + 46 + nlen + elen + clen > cd.size()) break;
            if (usize == 0xFFFFFFFFu || csize == 0xFFFFFFFFu || local_off == 0xFFFFFFFFu) {
                size_t ep = pos + 46 + nlen, eend = ep + elen;
                while (ep + 4 <= eend) {
                    uint16_t eid = jrt_u16(cd.data() + ep);
                    uint16_t esz = jrt_u16(cd.data() + ep + 2);
                    ep += 4;
                    if (eid == 0x0001u && ep + esz <= eend) {
                        size_t zp = ep;
                        if (usize == 0xFFFFFFFFu && zp + 8 <= ep + esz) { usize = jrt_u64(cd.data() + zp); zp += 8; }
                        if (csize == 0xFFFFFFFFu && zp + 8 <= ep + esz) { csize = jrt_u64(cd.data() + zp); zp += 8; }
                        if (local_off == 0xFFFFFFFFu && zp + 8 <= ep + esz) { local_off = jrt_u64(cd.data() + zp); }
                    }
                    ep += esz;
                }
            }
            std::string_view name(reinterpret_cast<const char*>(cd.data() + pos + 46), nlen);
            pos += 46 + nlen + elen + clen;

            std::string rel;
            if (require_classes_prefix) {
                if (name.rfind("classes/", 0) != 0) continue;
                rel.assign(name.substr(8));
            } else {
                rel.assign(name);
            }
            if (rel.empty()) continue;
            if (rel.back() == '/') {
                while (!rel.empty() && rel.back() == '/') rel.pop_back();
                if (!rel.empty()) {
                    size_t sl = rel.find('/');
                    while (sl != std::string::npos) {
                        mod.dirs.insert(rel.substr(0, sl));
                        sl = rel.find('/', sl + 1);
                    }
                    mod.dirs.insert(rel);
                }
            } else if (local_off <= fsz - zip_base) {
                mod.files.emplace(rel, JrtEntry{method, csize, usize, zip_base + local_off});
                size_t sl = rel.find('/');
                while (sl != std::string::npos) {
                    mod.dirs.insert(rel.substr(0, sl));
                    sl = rel.find('/', sl + 1);
                }
            }
        }

        mod.sorted_dirs.assign(mod.dirs.begin(), mod.dirs.end());
        std::sort(mod.sorted_dirs.begin(), mod.sorted_dirs.end());
        mod.sorted_files.reserve(mod.files.size());
        for (const auto& kv : mod.files) mod.sorted_files.push_back(kv.first);
        std::sort(mod.sorted_files.begin(), mod.sorted_files.end());

        mod.fd = fd;
        mod.file_size = fsz;
        mod.loaded = true;
        return true;
    }

    std::shared_ptr<JrtModule> ensure_module(const std::string& mod_name) {
        {
            std::shared_lock<std::shared_mutex> lk(mu);
            if (closed) throw_closed_fs();
            auto it = modules.find(mod_name);
            if (it == modules.end()) return nullptr;
            if (it->second->loaded) return it->second;
        }
        std::unique_lock<std::shared_mutex> lk(mu);
        if (closed) throw_closed_fs();
        auto it = modules.find(mod_name);
        if (it == modules.end()) return nullptr;
        std::string err;
        if (!load_module_locked(*it->second, err)) mcj_throw_ioe(err.c_str());
        return it->second;
    }

    void ensure_all_loaded() {
        {
            std::shared_lock<std::shared_mutex> lk(mu);
            if (closed) throw_closed_fs();
            if (all_loaded) return;
        }
        std::unique_lock<std::shared_mutex> lk(mu);
        if (closed) throw_closed_fs();
        if (all_loaded) return;
        std::string err;
        for (const auto& mn : module_names) {
            if (!load_module_locked(*modules[mn], err)) mcj_throw_ioe(err.c_str());
        }
        all_loaded = true;
    }

    void ensure_packages_loaded() {
        ensure_all_loaded();
        {
            std::shared_lock<std::shared_mutex> lk(mu);
            if (closed) throw_closed_fs();
            if (packages_loaded) return;
        }
        std::unique_lock<std::shared_mutex> lk(mu);
        if (closed) throw_closed_fs();
        if (packages_loaded) return;
        for (const auto& mn : module_names) {
            const auto& mod = *modules[mn];
            for (const auto& d : mod.sorted_dirs) {
                std::string pkg = d;
                std::replace(pkg.begin(), pkg.end(), '/', '.');
                packages[pkg].push_back(mn);
            }
        }
        sorted_packages.reserve(packages.size());
        for (auto& kv : packages) {
            std::sort(kv.second.begin(), kv.second.end());
            kv.second.erase(std::unique(kv.second.begin(), kv.second.end()), kv.second.end());
            sorted_packages.push_back(kv.first);
        }
        std::sort(sorted_packages.begin(), sorted_packages.end());
        packages_loaded = true;
    }
};

#ifndef MCJ_PLUGIN_HOST
#ifdef MCJ_BAKED_PLUGINS
struct McjBakedJar {
    std::string_view digest;
    std::unordered_set<std::string_view> classes;
    std::vector<std::pair<std::string_view, std::string_view>> services;
};
#endif

struct McjUrlClassLoaderObj : McjObj {
#ifdef MCJ_BAKED_PLUGINS
    std::once_flag resolve_baked;
    std::vector<const McjBakedJar*> baked;
#endif
    McjObjArray* urls = nullptr;
    bool closed = false;
    McjUrlClassLoaderObj() : McjObj(&MCJ_CLS_java_net_URLClassLoader) {}
    void j_close() override { closed = true; }
    void mcj_trace(McjGcVisitor& v) override { v.visit(urls); }
};
#endif

struct McjDirectoryStreamObj : McjObj {
    McjObj* list = nullptr;
    bool closed = false;
    explicit McjDirectoryStreamObj(McjObj* l) : McjObj(&MCJ_CLS_java_nio_file_DirectoryStream), list(l) {}
    McjObj* j_iterator() override { return list ? list->j_iterator() : mcj_new_ArrayList()->j_iterator(); }
    void j_close() override { closed = true; }
    void mcj_trace(McjGcVisitor& v) override { v.visit(list); }
};

struct McjFileTimeObj : McjObj {
    int64_t seconds = 0;
    int32_t nanos = 0;
    McjFileTimeObj(int64_t s, int32_t n)
        : McjObj(&MCJ_CLS_java_nio_file_attribute_FileTime), seconds(s), nanos(n) {}
    bool j_equals(McjObj* o) override {
        auto* other = dynamic_cast<McjFileTimeObj*>(o);
        return other && other->seconds == seconds && other->nanos == nanos;
    }
    int32_t j_hashCode() override {
        uint64_t s = static_cast<uint64_t>(seconds);
        uint32_t h = static_cast<uint32_t>(s ^ (s >> 32)) + 51u * static_cast<uint32_t>(nanos);
        return static_cast<int32_t>(h);
    }
    int32_t j_compareTo(McjObj* o) override {
        mcj_check_null(o);
        if (!o->klass || o->klass->cls_id != 604) {
            mcj_throw_class_cast(o->klass, &MCJ_CLS_java_nio_file_attribute_FileTime);
        }
        const auto* b = static_cast<const McjFileTimeObj*>(o);
        if (seconds != b->seconds) return seconds < b->seconds ? -1 : 1;
        if (nanos != b->nanos) return nanos < b->nanos ? -1 : 1;
        return 0;
    }
    McjString* j_toString() override {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%lld.%09ds",
                      static_cast<long long>(seconds), static_cast<int>(nanos));
        return mcj_str_from_utf8(buf);
    }
};

struct McjBasicFileAttrsObj : McjObj {
    bool is_reg = false;
    bool is_dir = false;
    bool is_sym = false;
    bool has_file_key = false;
    int64_t size = 0;
    uint64_t dev = 0;
    uint64_t ino = 0;
    int64_t mtime_sec = 0;
    int32_t mtime_nsec = 0;
    McjBasicFileAttrsObj(bool r, bool d, bool s, int64_t sz,
                         bool fk = false, uint64_t dv = 0, uint64_t in = 0,
                         int64_t ms = 0, int32_t mns = 0)
        : McjObj(&MCJ_CLS_java_nio_file_attribute_BasicFileAttributes),
          is_reg(r), is_dir(d), is_sym(s), has_file_key(fk), size(sz),
          dev(dv), ino(in), mtime_sec(ms), mtime_nsec(mns) {}
};
#if MCJ_GC_MODE != 0
} // namespace
template <> struct McjGcTrivialPayload<McjFileTimeObj> : std::true_type {};
template <> struct McjGcTrivialPayload<McjBasicFileAttrsObj> : std::true_type {};
namespace {
#endif

struct McjFileSystemObj : McjObj {
    std::string root;
    std::shared_ptr<JrtState> jrt;
    bool closable = true;
    bool closed = false;
    explicit McjFileSystemObj(std::string r = "", std::shared_ptr<JrtState> j = nullptr, bool can_close = true)
        : McjObj(&MCJ_CLS_java_nio_file_FileSystem), root(std::move(r)), jrt(std::move(j)), closable(can_close) {}
    bool is_jrt() const { return jrt != nullptr; }
    void j_close() override {
        if (!closable) mcj_throw_uoe("Cannot close default file system");
        if (jrt) jrt->close();
        closed = true;
    }
};

void McjPathObj::mcj_trace(McjGcVisitor& v) { v.visit(fs_obj); }

struct XmlAttr {
    std::string ns;
    std::string local;
    std::string val;
};
struct XmlEvent {
    int32_t type = 8; // 1=START_ELEMENT, 2=END_ELEMENT, 4=CHARACTERS, 8=END_DOCUMENT
    std::string name;
    std::string text;
    std::vector<XmlAttr> attrs;
};

struct McjXmlStreamReaderObj : McjObj {
    std::vector<XmlEvent> events;
    int32_t idx = -1; // before first event
    McjXmlStreamReaderObj() : McjObj(&MCJ_CLS_javax_xml_stream_XMLStreamReader) {}
    void parse(const std::string& src) {
        std::vector<std::vector<std::pair<std::string, std::string>>> ns_stack;
        auto lookup_ns = [&](const std::string& pfx) -> std::string {
            if (pfx == "xml") return "http://www.w3.org/XML/1998/namespace";
            for (auto it = ns_stack.rbegin(); it != ns_stack.rend(); ++it) {
                for (const auto& kv : *it) if (kv.first == pfx) return kv.second;
            }
            return pfx;
        };
        size_t i = 0, n = src.size();
        while (i < n) {
            if (src[i] == '<') {
                if (i + 4 <= n && src.compare(i, 4, "<!--") == 0) {
                    size_t e = src.find("-->", i + 4);
                    i = (e == std::string::npos) ? n : e + 3;
                } else if (i + 2 <= n && (src[i + 1] == '?' || src[i + 1] == '!')) {
                    size_t e = src.find('>', i + 2);
                    i = (e == std::string::npos) ? n : e + 1;
                } else if (i + 2 <= n && src[i + 1] == '/') {
                    size_t s = i + 2;
                    size_t e = src.find('>', s);
                    std::string tag = (e == std::string::npos) ? src.substr(s) : src.substr(s, e - s);
                    while (!tag.empty() && std::isspace(static_cast<unsigned char>(tag.back()))) tag.pop_back();
                    size_t col = tag.rfind(':');
                    if (col != std::string::npos) tag = tag.substr(col + 1);
                    events.push_back(XmlEvent{2, tag, "", {}});
                    if (!ns_stack.empty()) ns_stack.pop_back();
                    i = (e == std::string::npos) ? n : e + 1;
                } else {
                    ++i;
                    size_t ts = i;
                    while (i < n && !std::isspace(static_cast<unsigned char>(src[i])) && src[i] != '>' && src[i] != '/') ++i;
                    std::string tag = src.substr(ts, i - ts);
                    size_t col = tag.rfind(':');
                    if (col != std::string::npos) tag = tag.substr(col + 1);
                    std::vector<std::pair<std::string, std::string>> raw_attrs;
                    std::vector<std::pair<std::string, std::string>> frame_ns;
                    bool self_close = false;
                    while (i < n) {
                        while (i < n && std::isspace(static_cast<unsigned char>(src[i]))) ++i;
                        if (i >= n) break;
                        if (src[i] == '>') { ++i; break; }
                        if (src[i] == '/') {
                            self_close = true; ++i;
                            if (i < n && src[i] == '>') ++i;
                            break;
                        }
                        size_t as = i;
                        while (i < n && src[i] != '=' && !std::isspace(static_cast<unsigned char>(src[i])) && src[i] != '>') ++i;
                        std::string aname = src.substr(as, i - as);
                        while (i < n && std::isspace(static_cast<unsigned char>(src[i]))) ++i;
                        std::string aval;
                        if (i < n && src[i] == '=') {
                            ++i;
                            while (i < n && std::isspace(static_cast<unsigned char>(src[i]))) ++i;
                            if (i < n && (src[i] == '"' || src[i] == '\'')) {
                                char q = src[i++];
                                size_t vs = i;
                                while (i < n && src[i] != q) ++i;
                                aval = src.substr(vs, i - vs);
                                if (i < n) ++i;
                            }
                        }
                        if (aname == "xmlns") {
                            frame_ns.emplace_back("", std::move(aval));
                        } else if (aname.rfind("xmlns:", 0) == 0) {
                            frame_ns.emplace_back(aname.substr(6), std::move(aval));
                        } else if (!aname.empty()) {
                            raw_attrs.emplace_back(std::move(aname), std::move(aval));
                        }
                    }
                    ns_stack.push_back(std::move(frame_ns));
                    XmlEvent ev{1, tag, "", {}};
                    for (auto& kv : raw_attrs) {
                        size_t ac = kv.first.find(':');
                        if (ac != std::string::npos) {
                            ev.attrs.push_back(XmlAttr{lookup_ns(kv.first.substr(0, ac)), kv.first.substr(ac + 1), std::move(kv.second)});
                        } else {
                            ev.attrs.push_back(XmlAttr{"", std::move(kv.first), std::move(kv.second)});
                        }
                    }
                    events.push_back(std::move(ev));
                    if (self_close) {
                        events.push_back(XmlEvent{2, tag, "", {}});
                        ns_stack.pop_back();
                    }
                }
            } else {
                size_t s = i;
                while (i < n && src[i] != '<') ++i;
                events.push_back(XmlEvent{4, "", src.substr(s, i - s), {}});
            }
        }
        events.push_back(XmlEvent{8, "", "", {}});
    }
    const XmlEvent& cur() const {
        static const XmlEvent kEnd{8, "", "", {}};
        if (idx < 0 || static_cast<size_t>(idx) >= events.size()) return kEnd;
        return events[static_cast<size_t>(idx)];
    }
};
} // namespace

static std::string file_uri_to_path(const std::string& spec) {
    std::string raw;
    if (spec.rfind("file://", 0) == 0) {
        raw = spec.substr(7);
        if (raw.rfind("localhost/", 0) == 0) raw = raw.substr(9);
    } else if (spec.rfind("file:/", 0) == 0) {
        raw = spec.substr(5);
    } else {
        return "";
    }
    size_t q = raw.find_first_of("?#");
    if (q != std::string::npos) raw.resize(q);
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            int hi = hex(raw[i + 1]), lo = hex(raw[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

static bool path_is_jrt(const McjPathObj* p) {
    return p && p->fs_obj && p->fs_obj->is_jrt();
}

static std::string path_join_str(const std::string& base, const std::string& other) {
    if (base.empty()) return other;
    if (other.empty()) return base;
    if (base.back() == '/') return base + other;
    return base + "/" + other;
}

static std::vector<std::string> path_split_parts(const std::string& raw) {
    std::vector<std::string> parts;
    if (raw.empty()) {
        parts.push_back("");
        return parts;
    }
    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && raw[i] == '/') ++i;
        size_t s = i;
        while (i < n && raw[i] != '/') ++i;
        if (i > s) parts.emplace_back(raw.substr(s, i - s));
    }
    return parts;
}

static std::string path_normalize_str(const std::string& raw) {
    bool abs = !raw.empty() && raw[0] == '/';
    std::vector<std::string> stack;
    size_t i = 0, n = raw.size();
    while (i < n) {
        while (i < n && raw[i] == '/') ++i;
        size_t s = i;
        while (i < n && raw[i] != '/') ++i;
        if (i == s) break;
        std::string_view seg(raw.data() + s, i - s);
        if (seg == ".") continue;
        if (seg == "..") {
            if (!stack.empty() && stack.back() != "..") stack.pop_back();
            else if (!abs) stack.emplace_back("..");
        } else {
            stack.emplace_back(seg);
        }
    }
    if (stack.empty()) return abs ? "/" : "";
    std::string out = abs ? "/" : "";
    for (size_t k = 0; k < stack.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += stack[k];
    }
    return out;
}

static std::string jrt_abs_path(const std::string& raw) {
    if (raw.empty() || raw[0] == '/') return path_normalize_str(raw.empty() ? "/" : raw);
    return path_normalize_str("/" + raw);
}

static std::shared_ptr<JrtState> open_jrt_state(const std::string& jdk_home) {
    if (jdk_home.empty()) {
        throw_fs_not_found("jrt:/ filesystem requires java.home, JAVA_HOME, or a jrt-fs.jar URLClassLoader");
    }
    std::error_code ec;
    fs::path jmods_dir = fs::path(jdk_home) / "jmods";
    if (!fs::is_directory(jmods_dir, ec)) {
        throw_fs_not_found("jrt:/ filesystem requires jmods/ directory under JDK home (missing: " +
                           jmods_dir.string() + ")");
    }
    auto state = std::make_shared<JrtState>();
    state->jdk_home = jdk_home;
    for (const auto& entry : fs::directory_iterator(jmods_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::string fname = entry.path().filename().string();
        if (fname.size() <= 5 || fname.compare(fname.size() - 5, 5, ".jmod") != 0) continue;
        std::string mod_name = fname.substr(0, fname.size() - 5);
        auto mod = std::make_shared<JrtModule>();
        mod->name = mod_name;
        mod->jmod_path = entry.path().string();
        state->modules.emplace(mod_name, std::move(mod));
        state->module_names.push_back(std::move(mod_name));
    }
    if (state->module_names.empty()) {
        throw_fs_not_found("jrt:/ filesystem requires .jmod files under jmods/ (none found in: " +
                           jmods_dir.string() + ")");
    }
    std::sort(state->module_names.begin(), state->module_names.end());
    return state;
}

static std::string resolve_jrt_jdk_home(McjObj* env_obj, McjObj* cl_obj) {
    if (env_obj) {
        McjObj* v = rt_Map_get(env_obj, mcj_str_literal("java.home", 9));
        if (v) {
            std::string s = mcj_val_str_r(v)->to_utf8();
            if (!s.empty()) return s;
        }
    }
    if (auto* ucl = dynamic_cast<McjUrlClassLoaderObj*>(cl_obj)) {
        if (ucl->urls) {
            std::string fallback_dir;
            std::error_code ec;
            for (McjObj* elem : ucl->urls->elems) {
                auto* u = dynamic_cast<McjUrlObj*>(elem);
                if (!u) continue;
                std::string p = file_uri_to_path(u->spec);
                if (p.empty()) continue;
                fs::path jp(p);
                if (jp.filename() == "jrt-fs.jar" && jp.parent_path().filename() == "lib") {
                    return jp.parent_path().parent_path().string();
                }
                if (fallback_dir.empty() && fs::is_directory(jp / "jmods", ec)) {
                    fallback_dir = jp.string();
                }
            }
            if (!fallback_dir.empty()) return fallback_dir;
        }
    }
    if (McjObj* prop = rt_System_getProperty(mcj_str_literal("java.home", 9))) {
        std::string s = static_cast<McjString*>(prop)->to_utf8();
        if (!s.empty()) return s;
    }
    if (const char* eh = std::getenv("JAVA_HOME"); eh && *eh) {
        return eh;
    }
    return "";
}

static McjFileSystemObj* default_host_fs() {
    static std::once_flag once;
    static McjFileSystemObj* inst = nullptr;
    std::call_once(once, []() {
        inst = new McjFileSystemObj("", nullptr, /*can_close=*/false);
        mcj_gc_pin_object(inst);
    });
    return inst;
}

static McjFileSystemObj* default_jrt_fs() {
    static std::mutex mu;
    static McjFileSystemObj* inst = nullptr;
    std::lock_guard<std::mutex> lk(mu);
    if (inst) return inst;
    auto state = open_jrt_state(resolve_jrt_jdk_home(nullptr, nullptr));
    inst = new McjFileSystemObj("/", std::move(state), /*can_close=*/false);
    mcj_gc_pin_object(inst);
    return inst;
}

// Parse /modules/<mod>[/<rel>] -> returns true if under /modules/ with non-empty mod.
static bool split_jrt_modules_path(const std::string& norm, std::string& mod, std::string& rel) {
    if (norm.rfind("/modules/", 0) != 0) return false;
    size_t sl = norm.find('/', 9);
    if (sl == std::string::npos) {
        mod = norm.substr(9);
        rel.clear();
    } else {
        mod = norm.substr(9, sl - 9);
        rel = norm.substr(sl + 1);
    }
    return !mod.empty();
}

static std::shared_ptr<JrtState> open_zip_fs_state(const std::string& zip_path) {
    std::error_code ec;
    if (!fs::is_regular_file(zip_path, ec)) throw_no_such_file(zip_path);
    auto state = std::make_shared<JrtState>();
    state->jdk_home = zip_path;
    state->flat_zip = true;
    auto mod = std::make_shared<JrtModule>();
    mod->name = "";
    mod->jmod_path = zip_path;
    std::string err;
    if (!JrtState::load_module_locked(*mod, err, /*require_classes_prefix=*/false)) {
        mcj_throw_ioe(err.c_str());
    }
    state->modules.emplace("", std::move(mod));
    state->module_names.push_back("");
    return state;
}

static bool jrt_stat(McjFileSystemObj* fs_obj, const std::string& raw, bool& is_dir, bool& is_reg, uint64_t& size_out) {
    auto state = fs_obj->jrt;
    std::string norm = jrt_abs_path(raw);
    is_dir = false;
    is_reg = false;
    size_out = 0;
    {
        std::shared_lock<std::shared_mutex> lk(state->mu);
        if (state->closed) throw_closed_fs();
    }
    if (state->flat_zip) {
        if (norm == "/") { is_dir = true; return true; }
        auto mod = state->ensure_module("");
        if (!mod) return false;
        std::string rel = norm.substr(1);
        auto fit = mod->files.find(rel);
        if (fit != mod->files.end()) { is_reg = true; size_out = fit->second.usize; return true; }
        if (mod->dirs.count(rel)) { is_dir = true; return true; }
        return false;
    }
    if (norm == "/" || norm == "/modules" || norm == "/packages") {
        is_dir = true;
        return true;
    }
    std::string mod_name, rel;
    if (split_jrt_modules_path(norm, mod_name, rel)) {
        auto mod = state->ensure_module(mod_name);
        if (!mod) return false;
        if (rel.empty()) { is_dir = true; return true; }
        auto fit = mod->files.find(rel);
        if (fit != mod->files.end()) {
            is_reg = true;
            size_out = fit->second.usize;
            return true;
        }
        if (mod->dirs.count(rel)) {
            is_dir = true;
            return true;
        }
        return false;
    }
    if (norm.rfind("/packages/", 0) == 0) {
        state->ensure_packages_loaded();
        size_t sl = norm.find('/', 10);
        std::string pkg = (sl == std::string::npos) ? norm.substr(10) : norm.substr(10, sl - 10);
        std::shared_lock<std::shared_mutex> lk(state->mu);
        if (state->closed) throw_closed_fs();
        auto pit = state->packages.find(pkg);
        if (pit == state->packages.end()) return false;
        if (sl == std::string::npos) { is_dir = true; return true; }
        std::string rest = norm.substr(sl + 1);
        size_t sl2 = rest.find('/');
        std::string mn = (sl2 == std::string::npos) ? rest : rest.substr(0, sl2);
        if (std::find(pit->second.begin(), pit->second.end(), mn) == pit->second.end()) return false;
        if (sl2 == std::string::npos) { is_dir = true; return true; }
        return false;
    }
    return false;
}

static McjObj* jrt_read_all_bytes(McjFileSystemObj* fs_obj, const std::string& raw) {
    auto state = fs_obj->jrt;
    std::string norm = jrt_abs_path(raw);
    std::string mod_name, rel;
    if (state->flat_zip) {
        if (norm == "/") throw_no_such_file(norm);
        mod_name = "";
        rel = norm.substr(1);
    } else if (!split_jrt_modules_path(norm, mod_name, rel) || rel.empty()) {
        throw_no_such_file(norm);
    }
    auto mod = state->ensure_module(mod_name);
    if (!mod) throw_no_such_file(norm);
    auto fit = mod->files.find(rel);
    if (fit == mod->files.end()) throw_no_such_file(norm);
    const JrtEntry entry = fit->second;
    if (entry.usize > static_cast<uint64_t>(INT32_MAX)) mcj_throw_ioe("jrt entry too large");

    std::vector<uint8_t> raw_bytes;
    {
        std::shared_lock<std::shared_mutex> lk(state->mu);
        if (state->closed || mod->fd < 0) throw_closed_fs();
        if (entry.local_off > mod->file_size || mod->file_size - entry.local_off < 30) {
            mcj_throw_ioe("invalid jmod local header offset");
        }
        uint8_t lhdr[30];
        if (!jrt_pread_all(mod->fd, lhdr, 30, entry.local_off) || jrt_u32(lhdr) != 0x04034b50u) {
            mcj_throw_ioe("invalid jmod local file header");
        }
        uint64_t hdr_len = 30 + static_cast<uint64_t>(jrt_u16(lhdr + 26)) + static_cast<uint64_t>(jrt_u16(lhdr + 28));
        uint64_t data_off = entry.local_off + hdr_len;
        uint64_t to_read = (entry.method == 0) ? entry.usize : entry.csize;
        if (data_off > mod->file_size || to_read > mod->file_size - data_off) {
            mcj_throw_ioe("jmod entry exceeds file size");
        }
        raw_bytes.resize(static_cast<size_t>(to_read));
        if (to_read > 0 && !jrt_pread_all(mod->fd, raw_bytes.data(), raw_bytes.size(), data_off)) {
            mcj_throw_ioe("failed to read jmod entry payload");
        }
    }

    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(entry.usize)));
    if (entry.usize == 0) return arr;
    if (entry.method == 0) {
        std::memcpy(arr->elems.data(), raw_bytes.data(), static_cast<size_t>(entry.usize));
        return arr;
    }
    if (entry.method == 8) {
        z_stream zs {};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) mcj_throw_ioe("inflateInit2 failed for jmod entry");
        zs.next_in = raw_bytes.data();
        zs.avail_in = static_cast<uInt>(raw_bytes.size());
        zs.next_out = reinterpret_cast<Bytef*>(arr->elems.data());
        zs.avail_out = static_cast<uInt>(entry.usize);
        int rc = inflate(&zs, Z_FINISH);
        uLong produced = zs.total_out;
        inflateEnd(&zs);
        if ((rc != Z_STREAM_END && rc != Z_OK) || produced != entry.usize) {
            mcj_throw_ioe("inflate failed for jmod entry");
        }
        return arr;
    }
    mcj_throw_ioe("unsupported jmod compression method");
}

static std::vector<std::string> jrt_list_paths(McjFileSystemObj* fs_obj, const std::string& raw) {
    auto state = fs_obj->jrt;
    std::string norm = jrt_abs_path(raw);
    {
        std::shared_lock<std::shared_mutex> lk(state->mu);
        if (state->closed) throw_closed_fs();
    }
    if (state->flat_zip) {
        auto mod = state->ensure_module("");
        if (!mod) throw_no_such_file(norm);
        std::string rel = (norm == "/") ? "" : norm.substr(1);
        if (!rel.empty() && !mod->dirs.count(rel)) {
            if (mod->files.count(rel)) mcj_throw_ioe(("Not a directory: " + norm).c_str());
            throw_no_such_file(norm);
        }
        std::string pfx = rel.empty() ? "" : (rel + "/");
        std::vector<std::string> out;
        auto collect_direct = [&](const std::vector<std::string>& items) {
            for (const auto& it : items) {
                if (!pfx.empty() && it.compare(0, pfx.size(), pfx) != 0) continue;
                if (it.find('/', pfx.size()) == std::string::npos) out.push_back("/" + it);
            }
        };
        collect_direct(mod->sorted_dirs);
        collect_direct(mod->sorted_files);
        std::sort(out.begin(), out.end());
        return out;
    }
    if (norm == "/") return {"/modules", "/packages"};
    if (norm == "/modules") {
        std::vector<std::string> out;
        out.reserve(state->module_names.size());
        for (const auto& mn : state->module_names) out.push_back("/modules/" + mn);
        return out;
    }
    std::string mod_name, rel;
    if (split_jrt_modules_path(norm, mod_name, rel)) {
        auto mod = state->ensure_module(mod_name);
        if (!mod) throw_no_such_file(norm);
        if (!rel.empty() && !mod->dirs.count(rel)) {
            if (mod->files.count(rel)) mcj_throw_ioe(("Not a directory: " + norm).c_str());
            throw_no_such_file(norm);
        }
        std::string pfx = rel.empty() ? "" : (rel + "/");
        std::string base = "/modules/" + mod_name + "/";
        std::vector<std::string> out;
        auto collect_direct = [&](const std::vector<std::string>& items) {
            for (const auto& it : items) {
                if (!pfx.empty() && it.compare(0, pfx.size(), pfx) != 0) continue;
                if (it.find('/', pfx.size()) == std::string::npos) out.push_back(base + it);
            }
        };
        collect_direct(mod->sorted_dirs);
        collect_direct(mod->sorted_files);
        std::sort(out.begin(), out.end());
        return out;
    }
    if (norm == "/packages") {
        state->ensure_packages_loaded();
        std::vector<std::string> out;
        for (const auto& pkg : state->sorted_packages) out.push_back("/packages/" + pkg);
        return out;
    }
    if (norm.rfind("/packages/", 0) == 0 && norm.find('/', 10) == std::string::npos) {
        state->ensure_packages_loaded();
        std::string pkg = norm.substr(10);
        auto pit = state->packages.find(pkg);
        if (pit == state->packages.end()) throw_no_such_file(norm);
        std::vector<std::string> out;
        for (const auto& mn : pit->second) out.push_back("/packages/" + pkg + "/" + mn);
        return out;
    }
    throw_no_such_file(norm);
}

static void append_jrt_module_walk(const JrtModule& mod, const std::string& rel, std::vector<std::string>& out) {
    std::string base = "/modules/" + mod.name;
    if (rel.empty()) {
        out.push_back(base);
        out.reserve(out.size() + mod.sorted_dirs.size() + mod.sorted_files.size());
        for (const auto& d : mod.sorted_dirs) out.push_back(base + "/" + d);
        for (const auto& f : mod.sorted_files) out.push_back(base + "/" + f);
    } else {
        out.push_back(base + "/" + rel);
        std::string pfx = rel + "/";
        for (const auto& d : mod.sorted_dirs) {
            if (d.compare(0, pfx.size(), pfx) == 0) out.push_back(base + "/" + d);
        }
        for (const auto& f : mod.sorted_files) {
            if (f.compare(0, pfx.size(), pfx) == 0) out.push_back(base + "/" + f);
        }
    }
}

static std::vector<std::string> jrt_walk_paths(McjFileSystemObj* fs_obj, const std::string& raw) {
    auto state = fs_obj->jrt;
    std::string norm = jrt_abs_path(raw);
    std::vector<std::string> out;
    if (state->flat_zip) {
        auto mod = state->ensure_module("");
        if (!mod) throw_no_such_file(norm);
        std::string rel = (norm == "/") ? "" : norm.substr(1);
        if (!rel.empty() && !mod->dirs.count(rel)) {
            if (mod->files.count(rel)) { out.push_back(norm); return out; }
            throw_no_such_file(norm);
        }
        out.push_back(norm);
        std::string pfx = rel.empty() ? "" : (rel + "/");
        for (const auto& d : mod->sorted_dirs) {
            if (pfx.empty() || d.compare(0, pfx.size(), pfx) == 0) out.push_back("/" + d);
        }
        for (const auto& f : mod->sorted_files) {
            if (pfx.empty() || f.compare(0, pfx.size(), pfx) == 0) out.push_back("/" + f);
        }
        return out;
    }
    if (norm == "/") {
        state->ensure_packages_loaded();
        out.push_back("/");
        out.push_back("/modules");
        for (const auto& mn : state->module_names) append_jrt_module_walk(*state->modules[mn], "", out);
        out.push_back("/packages");
        for (const auto& pkg : state->sorted_packages) {
            out.push_back("/packages/" + pkg);
            for (const auto& mn : state->packages[pkg]) out.push_back("/packages/" + pkg + "/" + mn);
        }
        return out;
    }
    if (norm == "/modules") {
        state->ensure_all_loaded();
        out.push_back("/modules");
        for (const auto& mn : state->module_names) append_jrt_module_walk(*state->modules[mn], "", out);
        return out;
    }
    std::string mod_name, rel;
    if (split_jrt_modules_path(norm, mod_name, rel)) {
        auto mod = state->ensure_module(mod_name);
        if (!mod) throw_no_such_file(norm);
        if (rel.empty() || mod->dirs.count(rel)) {
            append_jrt_module_walk(*mod, rel, out);
            return out;
        }
        if (mod->files.count(rel)) {
            out.push_back(norm);
            return out;
        }
        throw_no_such_file(norm);
    }
    if (norm == "/packages") {
        state->ensure_packages_loaded();
        out.push_back("/packages");
        for (const auto& pkg : state->sorted_packages) {
            out.push_back("/packages/" + pkg);
            for (const auto& mn : state->packages[pkg]) out.push_back("/packages/" + pkg + "/" + mn);
        }
        return out;
    }
    if (norm.rfind("/packages/", 0) == 0 && norm.find('/', 10) == std::string::npos) {
        state->ensure_packages_loaded();
        std::string pkg = norm.substr(10);
        auto pit = state->packages.find(pkg);
        if (pit == state->packages.end()) throw_no_such_file(norm);
        out.push_back(norm);
        for (const auto& mn : pit->second) out.push_back(norm + "/" + mn);
        return out;
    }
    throw_no_such_file(norm);
}

McjObj* mcj_new_URI() { return mcj_alloc<McjUriObj>(); }
void rt_URI_init_S(McjObj* self, McjObj* s) {
    static_cast<McjUriObj*>(mcj_check_null(self))->spec = static_cast<McjString*>(mcj_check_null(s))->to_utf8();
}
void rt_URI_init_SSS(McjObj* self, McjObj* scheme, McjObj* ssp, McjObj* frag) {
    std::string out;
    if (scheme) out += static_cast<McjString*>(scheme)->to_utf8() + ":";
    if (ssp) out += static_cast<McjString*>(ssp)->to_utf8();
    if (frag) out += "#" + static_cast<McjString*>(frag)->to_utf8();
    static_cast<McjUriObj*>(mcj_check_null(self))->spec = std::move(out);
}
static size_t uri_scheme_colon(const std::string& sp) {
    size_t c = sp.find(':');
    if (c == std::string::npos || c == 0) return std::string::npos;
    size_t delim = sp.find_first_of("/?#");
    if (delim != std::string::npos && c >= delim) return std::string::npos;
    unsigned char first = static_cast<unsigned char>(sp[0]);
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'))) return std::string::npos;
    for (size_t i = 1; i < c; ++i) {
        unsigned char ch = static_cast<unsigned char>(sp[i]);
        bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '.';
        if (!ok) return std::string::npos;
    }
    return c;
}
int32_t rt_URI_isAbsolute(McjObj* self) {
    const std::string& sp = static_cast<McjUriObj*>(mcj_check_null(self))->spec;
    return uri_scheme_colon(sp) != std::string::npos ? 1 : 0;
}
McjObj* rt_URI_getSchemeSpecificPart(McjObj* self) {
    const std::string& sp = static_cast<McjUriObj*>(mcj_check_null(self))->spec;
    size_t c = uri_scheme_colon(sp);
    size_t f = sp.find('#');
    size_t s = (c == std::string::npos) ? 0 : c + 1;
    size_t e = (f == std::string::npos || f < s) ? sp.size() : f;
    return mcj_str_from_utf8(sp.substr(s, e - s));
}
McjObj* rt_URI_normalize(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    if (u->spec.rfind("file://", 0) == 0) {
        return mcj_alloc<McjUriObj>("file://" + path_normalize_str(u->spec.substr(7)));
    }
    if (u->spec.rfind("jrt:/", 0) == 0) {
        return mcj_alloc<McjUriObj>("jrt:" + path_normalize_str(u->spec.substr(4)));
    }
    return u;
}
McjObj* rt_Path_of_URI(McjObj* uri_obj) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(uri_obj));
    if (u->spec.rfind("jrt:/", 0) == 0) {
        return mcj_alloc<McjPathObj>(jrt_abs_path(u->spec.substr(4)), default_jrt_fs());
    }
    std::string fp = file_uri_to_path(u->spec);
    if (!fp.empty()) return mcj_alloc<McjPathObj>(fp);
    mcj_throw_iae(("Unsupported URI scheme: " + u->spec).c_str());
}
McjObj* rt_URI_create(McjObj* s) {
    return mcj_alloc<McjUriObj>(static_cast<McjString*>(mcj_check_null(s))->to_utf8());
}
[[noreturn]] static void throw_malformed_url(const std::string& msg) {
    if (const McjClassInfo* ci = mcj_find_class_info("java/net/MalformedURLException")) {
        if (ci->new_instance_fn) {
            McjString* ms = mcj_str_from_utf8(msg);
            McjGcKeep _km(ms);
            McjObj* ex = ci->new_instance_fn();
            McjGcKeep _ke(ex);
            rt_Throwable_init_S(ex, ms);
            mcj_throw(ex);
        }
    }
    mcj_throw_ioe(msg.c_str());
}
static std::string resolve_uri_spec(const std::string& base, const std::string& rel) {
    if (rel.empty()) return base;
    if (uri_scheme_colon(rel) != std::string::npos) return rel;
    size_t bc = uri_scheme_colon(base);
    if (bc == std::string::npos) return rel;
    if (rel[0] == '/') {
        size_t after = bc + 1;
        if (base.compare(after, 2, "//") == 0) {
            size_t ps = base.find('/', after + 2);
            return (ps == std::string::npos ? base : base.substr(0, ps)) + rel;
        }
        return base.substr(0, after) + rel;
    }
    size_t qf = base.find_first_of("?#");
    std::string bno = (qf == std::string::npos) ? base : base.substr(0, qf);
    size_t sl = bno.rfind('/');
    if (sl == std::string::npos || sl < bc) return base.substr(0, bc + 1) + rel;
    return bno.substr(0, sl + 1) + rel;
}
static void url_validate_and_set(McjUrlObj* u, const std::string& sp) {
    size_t c = uri_scheme_colon(sp);
    if (c == std::string::npos) throw_malformed_url("no protocol: " + sp);
    std::string proto = sp.substr(0, c);
    for (char& ch : proto) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (proto != "mcj-resource" && proto != "file" && proto != "jar" &&
        proto != "jrt" && proto != "http" && proto != "https") {
        throw_malformed_url("unknown protocol: " + proto);
    }
    u->spec = sp;
    u->resource_path = url_resource_path_from_spec(sp);
}
McjObj* mcj_new_URL() { return mcj_alloc<McjUrlObj>("", ""); }
void rt_URL_init_S(McjObj* self, McjObj* s) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    if (!s) throw_malformed_url("null");
    url_validate_and_set(u, static_cast<McjString*>(s)->to_utf8());
}
void rt_URL_init_US(McjObj* self, McjObj* ctx, McjObj* s) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    if (!s) throw_malformed_url("null");
    std::string sp = static_cast<McjString*>(s)->to_utf8();
    if (ctx && uri_scheme_colon(sp) == std::string::npos) {
        sp = resolve_uri_spec(static_cast<McjUrlObj*>(ctx)->spec, sp);
    }
    url_validate_and_set(u, sp);
}
McjObj* rt_URI_resolve_U(McjObj* self, McjObj* other) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    auto* o = static_cast<McjUriObj*>(mcj_check_null(other));
    return mcj_alloc<McjUriObj>(resolve_uri_spec(u->spec, o->spec));
}
McjObj* rt_URI_toURL(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    return mcj_alloc<McjUrlObj>(u->spec, url_resource_path_from_spec(u->spec));
}
McjObj* rt_URI_getPath(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    std::string fp = file_uri_to_path(u->spec);
    if (!fp.empty()) return mcj_str_from_utf8(fp);
    if (u->spec.rfind("jrt:/", 0) == 0) return mcj_str_from_utf8(u->spec.substr(4));
    return mcj_str_from_utf8(u->spec);
}
McjObj* rt_URI_getScheme(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    size_t c = u->spec.find(':');
    return c == std::string::npos ? nullptr : mcj_str_from_utf8(u->spec.substr(0, c));
}
McjObj* rt_URL_toURI(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    return mcj_alloc<McjUriObj>(u->spec);
}
McjObj* rt_URL_getProtocol(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    size_t c = u->spec.find(':');
    return mcj_str_from_utf8(c == std::string::npos ? "" : u->spec.substr(0, c));
}
McjObj* rt_URL_getPath(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    std::string fp = file_uri_to_path(u->spec);
    if (!fp.empty()) return mcj_str_from_utf8(fp);
    if (u->spec.rfind("jrt:/", 0) == 0) return mcj_str_from_utf8(u->spec.substr(4));
    size_t c = u->spec.find(':');
    return mcj_str_from_utf8(c == std::string::npos ? u->spec : u->spec.substr(c + 1));
}
McjObj* rt_File_toURI(McjObj* self) {
    auto* f = static_cast<McjFileObj*>(mcj_check_null(self));
    std::error_code ec;
    fs::path ap = fs::absolute(f->path, ec);
    std::string s = ec ? f->path : ap.string();
    if (fs::is_directory(s, ec) && !s.empty() && s.back() != '/') s.push_back('/');
    return mcj_alloc<McjUriObj>("file://" + s);
}

#ifdef MCJ_BAKED_PLUGINS
// Strings are views into the compiler's private NUL-delimited index; no
// resource ZIP, dynamic linker, subprocess or writable cache is needed.
// Service-only manifests carry a non-hex prefix. Both encodings use the
// same runtime archive; ordinary baked diagnostics remain unchanged.
static bool sealed_services_only() { return *mcj_baked_plugins() == '!'; }

static const std::vector<McjBakedJar>& baked_jars() {
    static const auto jars = [] {
        std::vector<McjBakedJar> result;
        const char* p = mcj_baked_plugins();
        if (sealed_services_only()) ++p;
        auto take = [&] {
            std::string_view value(p);
            p += value.size() + 1;
            return value;
        };
        while (*p) {
            auto& jar = result.emplace_back();
            jar.digest = take();
            while (*p) jar.classes.insert(take());
            ++p;
            while (*p) {
                auto path = take();
                jar.services.emplace_back(path, take());
            }
            ++p;
        }
        return result;
    }();
    return jars;
}

// Stat-keyed SHA-256 cache for sealed plugin JARs (bounded to 256 entries).
// Key includes both mtime and ctime (nanoseconds) so in-place writes and
// utimensat timestamp resets invalidate; misses hash from the same fstat'd FD
// and verify fstat is unchanged before inserting.
namespace {
struct BakedStatKey {
    uint64_t dev = 0;
    uint64_t ino = 0;
    int64_t size = 0;
    int64_t mtime_sec = 0;
    int64_t mtime_nsec = 0;
    int64_t ctime_sec = 0;
    int64_t ctime_nsec = 0;
    bool operator==(const BakedStatKey&) const = default;
};
struct BakedStatKeyHash {
    size_t operator()(const BakedStatKey& k) const noexcept {
        uint64_t h = k.dev;
        auto mix = [&](uint64_t v) {
            h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        mix(k.ino);
        mix(static_cast<uint64_t>(k.size));
        mix(static_cast<uint64_t>(k.mtime_sec));
        mix(static_cast<uint64_t>(k.mtime_nsec));
        mix(static_cast<uint64_t>(k.ctime_sec));
        mix(static_cast<uint64_t>(k.ctime_nsec));
        return static_cast<size_t>(h);
    }
};
BakedStatKey baked_key_from_stat(const mcj_io_stat_t& st) noexcept {
#ifdef _WIN32
    return BakedStatKey{
        static_cast<uint64_t>(st.st_dev),
        static_cast<uint64_t>(st.st_ino),
        static_cast<int64_t>(st.st_size),
        static_cast<int64_t>(st.st_mtime),
        0,
        static_cast<int64_t>(st.st_ctime),
        0,
    };
#elif defined(__APPLE__)
    return BakedStatKey{
        static_cast<uint64_t>(st.st_dev),
        static_cast<uint64_t>(st.st_ino),
        static_cast<int64_t>(st.st_size),
        static_cast<int64_t>(st.st_mtimespec.tv_sec),
        static_cast<int64_t>(st.st_mtimespec.tv_nsec),
        static_cast<int64_t>(st.st_ctimespec.tv_sec),
        static_cast<int64_t>(st.st_ctimespec.tv_nsec),
    };
#else
    return BakedStatKey{
        static_cast<uint64_t>(st.st_dev),
        static_cast<uint64_t>(st.st_ino),
        static_cast<int64_t>(st.st_size),
        static_cast<int64_t>(st.st_mtim.tv_sec),
        static_cast<int64_t>(st.st_mtim.tv_nsec),
        static_cast<int64_t>(st.st_ctim.tv_sec),
        static_cast<int64_t>(st.st_ctim.tv_nsec),
    };
#endif
}
std::mutex& baked_sha_mu() {
    static std::mutex mu;
    return mu;
}
std::unordered_map<BakedStatKey, std::string, BakedStatKeyHash>& baked_sha_cache() {
    static std::unordered_map<BakedStatKey, std::string, BakedStatKeyHash> m;
    return m;
}
bool baked_sha_lookup(const BakedStatKey& key, std::string& out) {
    McjGcDeferGuard _gd;
    std::lock_guard<std::mutex> lk(baked_sha_mu());
    auto& c = baked_sha_cache();
    auto it = c.find(key);
    if (it == c.end()) return false;
    out = it->second;
    return true;
}
std::string baked_file_sha256_cached(const std::string& path, bool& is_dir_out) {
    is_dir_out = false;
    mcj_io_stat_t st{};
    if (mcj_io_stat(path.c_str(), &st) != 0) return {};
    if (S_ISDIR(st.st_mode)) {
        is_dir_out = true;
        return {};
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) return {};
    std::string cached;
    if (baked_sha_lookup(baked_key_from_stat(st), cached)) return cached;
#if MCJ_HAS_OPENSSL
#ifdef _WIN32
    int fd = mcj_io_open(path.c_str(), O_RDONLY, 0);
#else
    int fd = mcj_io_open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0);
#endif
    if (fd < 0) return {};
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) mcj_io_close(fd); }
    } guard{fd};
    mcj_io_stat_t fst{};
    if (mcj_io_fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_size < 0) return {};
    BakedStatKey fkey = baked_key_from_stat(fst);
    if (baked_sha_lookup(fkey, cached)) return cached;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) return {};
    unsigned char buf[65536];
    uint64_t total = 0;
    for (;;) {
        int64_t n = mcj_io_read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (EVP_DigestUpdate(ctx.get(), buf, static_cast<size_t>(n)) != 1) return {};
            total += static_cast<uint64_t>(n);
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            return {};
        }
    }
    unsigned char raw[EVP_MAX_MD_SIZE];
    if (EVP_DigestFinal_ex(ctx.get(), raw, nullptr) != 1) return {};
    std::string digest = mcj::sha256_hex(raw);
    mcj_io_stat_t fst2{};
    if (total == static_cast<uint64_t>(fst.st_size) &&
        mcj_io_fstat(fd, &fst2) == 0 && S_ISREG(fst2.st_mode) && baked_key_from_stat(fst2) == fkey) {
        constexpr size_t kMaxBakedShaEntries = 256;
        McjGcDeferGuard _gd;
        std::lock_guard<std::mutex> lk(baked_sha_mu());
        auto& c = baked_sha_cache();
        if (c.size() >= kMaxBakedShaEntries) c.clear();
        c.emplace(fkey, digest);
    }
    return digest;
#else
    return {};
#endif
}
} // namespace

// Bind once on first use. Validate every URL before publishing any result,
// including when a class of the requested name already exists in the host.
static void resolve_baked_jars(McjUrlClassLoaderObj* loader) {
    std::call_once(loader->resolve_baked, [&] {
        std::vector<const McjBakedJar*> selected;
        if (!loader->urls) return;
        for (auto* elem : loader->urls->elems) {
            auto* url = dynamic_cast<McjUrlObj*>(mcj_check_null(elem));
            auto path = url ? file_uri_to_path(url->spec) : std::string{};
            std::string digest;
            bool is_dir = false;
            if (path.starts_with('/') && path.find('\0') == std::string::npos)
                digest = baked_file_sha256_cached(path, is_dir);
            if (sealed_services_only() && is_dir) {
                std::error_code sec;
                fs::file_status sst = fs::symlink_status(fs::path(path) / "META-INF" / "services", sec);
                if (sec ? (sec != std::errc::no_such_file_or_directory && sec != std::errc::not_a_directory)
                        : fs::exists(sst)) {
                    mcj_throw_cnfe((std::string("Unsealed plugin directory: ") + url->spec +
                                    "; rebuild with --seal-plugins <jar>").c_str());
                }
                continue; // ignore default/plain directories without services (no classes loaded from them)
            }
            const auto& jars = baked_jars();
            auto it = std::find_if(jars.begin(), jars.end(), [&](const auto& jar) { return jar.digest == digest; });
            if (it == jars.end()) {
                if (sealed_services_only()) {
                    mcj_throw_cnfe((std::string("Unsealed plugin JAR: ") + (url ? url->spec : "invalid URL") +
                                    "; rebuild with --seal-plugins <jar>").c_str());
                }
                mcj_throw_cnfe((std::string("JAR not baked into sealed executable: ") +
                                (url ? url->spec : "invalid URL")).c_str());
            }
            selected.push_back(&*it);
        }
        loader->baked = std::move(selected);
    });
}

static McjObj* baked_load_class(McjObj* self, McjObj* name, bool parent_first) {
    auto* loader = static_cast<McjUrlClassLoaderObj*>(mcj_check_null(self));
    McjGcKeep keep(loader), keep_name(mcj_check_null(name));
    auto dot = static_cast<McjString*>(name)->to_utf8();
    std::string internal = dot;
    std::replace(internal.begin(), internal.end(), '.', '/');
    if (!loader->closed) {
        resolve_baked_jars(loader);
        for (const auto* jar : loader->baked) {
            if (jar->classes.contains(internal)) return rt_Class_forName_ZCL(name, 0, nullptr);
        }
    }
    if (parent_first) {
        // Only host and builtin classes may fall through to the global table.
        for (const auto& jar : baked_jars()) {
            if (jar.classes.contains(internal)) mcj_throw_cnfe(dot.c_str());
        }
        return rt_Class_forName_ZCL(name, 0, nullptr);
    }
    mcj_throw_cnfe(dot.c_str());
}

bool mcj_plugin_services(McjObj* cl, const std::string& path, std::string& text) {
    auto* loader = dynamic_cast<McjUrlClassLoaderObj*>(cl);
    if (!loader) return false; // use the normal merged classpath descriptors
    if (loader->closed) return true;
    resolve_baked_jars(loader);
    for (const auto* jar : loader->baked) {
        for (const auto& [resource, provider] : jar->services) {
            if (resource == path) text.append(provider).push_back('\n');
        }
    }
    return true;
}
#endif

#ifdef MCJ_PLUGIN_HOST
namespace {
static std::string local_plugin_jar(McjObj* elem) {
    auto* url = dynamic_cast<McjUrlObj*>(elem);
    if (!url) return {};
    auto jar = file_uri_to_path(url->spec);
    std::error_code ec;
    if (jar.empty() || jar[0] != '/' || !jar.ends_with(".jar") || jar.find('\0') != std::string::npos ||
        !fs::is_regular_file(jar, ec)) return {};
    return jar;
}

// Both the host registry and the GC keep pointers into registered DSOs. Keep
// their defining loaders resident too: a pointer reused after GC must never
// accidentally acquire another loader's class identity. Serialize all changes
// (including addURL) with first load and registration.
struct LoaderState {
    McjObj* parent = nullptr; // explicit parent of a non-URL ClassLoader
    std::vector<McjPluginLayer> layers;
};
static std::mutex plugin_mu;
static std::unordered_map<McjObj*, LoaderState> plugin_loaders;
static std::unordered_map<const McjClassInfo*, McjObj*> defining_loaders;

static LoaderState& retain_loader(McjObj* loader) {
    auto [it, inserted] = plugin_loaders.try_emplace(loader);
    if (inserted) mcj_gc_pin_object(loader);
    return it->second;
}

static std::vector<McjObj*> loader_chain(McjObj* loader) {
    std::vector<McjObj*> chain;
    while (loader) {
        chain.push_back(loader);
        if (auto* ucl = dynamic_cast<McjUrlClassLoaderObj*>(loader)) loader = ucl->parent;
        else if (auto it = plugin_loaders.find(loader); it != plugin_loaders.end()) loader = it->second.parent;
        else break;
    }
    std::reverse(chain.begin(), chain.end());
    return chain;
}

static std::vector<std::string> loader_jars(McjUrlClassLoaderObj* ucl) {
    std::vector<std::string> jars;
    if (ucl && !ucl->closed && ucl->urls) {
        for (auto* elem : ucl->urls->elems) {
            auto jar = local_plugin_jar(elem);
            if (!jar.empty() && std::find(jars.begin(), jars.end(), jar) == jars.end())
                jars.push_back(std::move(jar));
        }
    }
    return jars;
}

static const McjPluginLayer& add_layer(McjObj* loader, McjPluginLayer layer) {
    for (const auto& entry : layer.classes) defining_loaders.emplace(entry.second, loader);
    return retain_loader(loader).layers.emplace_back(std::move(layer));
}

// Materialize ancestors in delegation order. A lookup satisfied by a parent
// does not freeze the child's URLs. findClass still needs the parent manifests
// for linking, but only returns a class from its own loader.
static const McjClassInfo* load_layers(McjObj* self, std::vector<std::string>& manifests,
                                       const std::string* name, bool parent_first) {
    for (auto* loader : loader_chain(self)) {
        auto it = plugin_loaders.find(loader);
        if (it == plugin_loaders.end()) {
            auto jars = loader_jars(dynamic_cast<McjUrlClassLoaderObj*>(loader));
            if (jars.empty()) continue;
            add_layer(loader, mcj_load_plugin(manifests, jars));
            it = plugin_loaders.find(loader);
        }
        for (const auto& layer : it->second.layers) {
            if (name && (parent_first || loader == self)) {
                auto found = layer.classes.find(*name);
                if (found != layer.classes.end()) return found->second;
            }
            manifests.push_back(layer.manifest);
        }
    }
    return nullptr;
}

static McjObj* plugin_load_class(McjObj* self, McjObj* name, bool parent_first) {
    McjGcKeep keep(mcj_check_null(self));
    auto dot = static_cast<McjString*>(mcj_check_null(name))->to_utf8();
    std::string internal = dot;
    std::replace(internal.begin(), internal.end(), '.', '/');
    if (parent_first) {
        auto* ci = mcj_find_class_info_exact(internal.c_str());
        // Primitive descriptor aliases (e.g. B and C) are also legal class names.
        if (ci && ci->prim_kind == MCJ_PRIM_REF && ci->cls_id < mcj_host_class_limit())
            return mcj_get_class_obj(ci);
    }
    std::lock_guard<std::mutex> lock(plugin_mu);
    std::vector<std::string> manifests;
    if (auto* ci = load_layers(self, manifests, &internal, parent_first)) return mcj_get_class_obj(ci);
    mcj_throw_cnfe(dot.c_str());
}
} // namespace

McjObj* mcj_plugin_defining_loader(const McjClassInfo* ci) {
    std::lock_guard<std::mutex> lock(plugin_mu);
    auto it = defining_loaders.find(ci);
    return it != defining_loaders.end() ? it->second : nullptr;
}

bool mcj_has_plugin_classes(McjObj* loader) {
    std::lock_guard<std::mutex> lock(plugin_mu);
    return plugin_loaders.count(loader) != 0;
}

extern "C" McjObj* rt_ClassLoader_defineClass(McjObj* self, McjObj* name, McjObj* bytes,
                                              int32_t off, int32_t len) {
    McjGcKeep keep_loader(mcj_check_null(self)), keep_bytes(mcj_check_null(bytes));
    const auto& data = static_cast<McjByteArray*>(bytes)->elems;
    if (off < 0 || len < 0 || static_cast<size_t>(off) + len > data.size()) mcj_throw_ioobe();
    if (!len) mcj_throw(mcj_new_ClassFormatError());
    std::string_view definition(reinterpret_cast<const char*>(data.data() + off), len);
    std::string internal = name ? static_cast<McjString*>(name)->to_utf8() : "";
    std::replace(internal.begin(), internal.end(), '.', '/');
    std::lock_guard<std::mutex> lock(plugin_mu);
    std::vector<std::string> manifests;
    if (load_layers(self, manifests, name ? &internal : nullptr, false)) mcj_throw(mcj_new_LinkageError());
    const auto& layer = add_layer(self, mcj_load_plugin(manifests, {}, &definition, name ? &internal : nullptr));
    return mcj_get_class_obj(layer.classes.begin()->second);
}

extern "C" void rt_URLClassLoader_addURL(McjObj* self, McjObj* url) {
    auto* ucl = static_cast<McjUrlClassLoaderObj*>(mcj_check_null(self));
    McjGcKeep keep_loader(ucl), keep_url(url);
    std::lock_guard<std::mutex> lock(plugin_mu);
    if (ucl->closed || !url) return;
    auto& urls = mcj_check_null(ucl->urls)->elems;
    for (auto* elem : urls) {
        if (elem && static_cast<McjUrlObj*>(elem)->spec == static_cast<McjUrlObj*>(url)->spec) return;
    }
    if (plugin_loaders.count(self)) mcj_throw_uoe("Cannot addURL after plugin bundle has loaded");
    auto* copy = mcj_new_obj_array(&MCJ_CLS_java_net_URL, static_cast<int32_t>(urls.size() + 1));
    std::copy(urls.begin(), urls.end(), copy->elems.begin());
    copy->elems[urls.size()] = url;
    ucl->urls = copy;
}

// Read descriptors from this loader chain, never the process-wide registry
// where unrelated plugins may have registered the same META-INF/services path.
bool mcj_plugin_services(McjObj* cl, const std::string& path, std::string& text) {
    McjGcKeep keep(cl);
    std::vector<std::string> jars;
    {
        std::lock_guard<std::mutex> lock(plugin_mu);
        if (!dynamic_cast<McjUrlClassLoaderObj*>(cl) && !plugin_loaders.count(cl)) return false;
        for (auto* loader : loader_chain(cl)) {
            auto paths = loader_jars(dynamic_cast<McjUrlClassLoaderObj*>(loader));
            jars.insert(jars.end(), paths.begin(), paths.end());
        }
    }
    for (const auto& jar : jars) {
        auto* zip = mcj_new_ZipFile();
        McjGcKeep keep_zip(zip);
        rt_ZipFile_init_S(zip, mcj_str_from_utf8(jar));
        struct CloseZip { McjObj* zip; ~CloseZip() { rt_ZipFile_close(zip); } } close{zip};
        auto* entry = rt_ZipFile_getEntry(zip, mcj_str_from_utf8(path));
        if (!entry) continue;
        auto* in = rt_ZipFile_getInputStream(zip, entry);
        auto* bytes = static_cast<McjByteArray*>(rt_InputStream_readAllBytes(in));
        if (!bytes->elems.empty()) text.append(reinterpret_cast<const char*>(bytes->elems.data()), bytes->elems.size());
        text += '\n';
    }
    return true;
}
#endif

namespace {
struct ClassLoaderParentState {
    std::mutex mu;
    std::unordered_map<McjObj*, McjObj*> parents;
};

ClassLoaderParentState& cl_parent_state() {
    static auto* st = new ClassLoaderParentState();
    return *st;
}

void set_classloader_parent(McjObj* self, McjObj* parent) {
    // Pin before taking the leaf mutex so GC heap_mu never nests inside st.mu
    // and GC slot reuse cannot alias a stale parent onto a new ClassLoader.
    mcj_gc_pin_object(self);
    if (parent && parent != self) mcj_gc_pin_object(parent);
    auto& st = cl_parent_state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.parents[self] = parent;
}

void init_url_classloader(McjObj* self, McjObj* urls_obj, McjObj* parent) {
    auto* ucl = static_cast<McjUrlClassLoaderObj*>(mcj_check_null(self));
    auto* src = static_cast<McjObjArray*>(mcj_check_null(urls_obj));
    McjGcKeep _ku(ucl);
    McjGcKeep _ks(src);
    McjGcKeep _kp(parent);
    auto* copy = mcj_new_obj_array(&MCJ_CLS_java_net_URL, static_cast<int32_t>(src->elems.size()));
    for (size_t i = 0; i < src->elems.size(); ++i) copy->elems[i] = src->elems[i];
    ucl->urls = copy;
    set_classloader_parent(ucl, parent);
}
} // namespace

#ifndef MCJ_PLUGIN_HOST
extern "C" void rt_ClassLoader_init(McjObj* self);
extern "C" void rt_ClassLoader_init_CL(McjObj* self, McjObj* parent);
#endif
extern "C" McjObj* rt_ClassLoader_getParent(McjObj* self);

extern "C" void rt_ClassLoader_init(McjObj* self) {
    McjGcKeep keep(mcj_check_null(self));
    set_classloader_parent(self, rt_ClassLoader_getSystemClassLoader());
}
extern "C" void rt_ClassLoader_init_CL(McjObj* self, McjObj* parent) {
    McjGcKeep keep_self(mcj_check_null(self));
    McjGcKeep keep_parent(parent);
    set_classloader_parent(self, parent);
#ifdef MCJ_PLUGIN_HOST
    if (parent) {
        std::lock_guard<std::mutex> lock(plugin_mu);
        retain_loader(self).parent = parent;
    }
#endif
}
extern "C" McjObj* rt_ClassLoader_getParent(McjObj* self) {
    mcj_check_null(self);
    auto& st = cl_parent_state();
    std::lock_guard<std::mutex> lock(st.mu);
    auto it = st.parents.find(self);
    return it != st.parents.end() ? it->second : nullptr;
}

McjObj* mcj_new_URLClassLoader() { return mcj_alloc<McjUrlClassLoaderObj>(); }
void rt_URLClassLoader_init_U(McjObj* self, McjObj* urls_obj) {
    McjGcKeep _ks(self);
    McjGcKeep _ku(urls_obj);
    init_url_classloader(self, urls_obj, rt_ClassLoader_getSystemClassLoader());
}
void rt_URLClassLoader_init_UCL(McjObj* self, McjObj* urls_obj, McjObj* parent) {
    McjGcKeep _kp(parent);
    init_url_classloader(self, urls_obj, parent);
#ifdef MCJ_PLUGIN_HOST
    static_cast<McjUrlClassLoaderObj*>(self)->parent = parent;
#endif
}
McjObj* rt_URLClassLoader_getURLs(McjObj* self) {
    auto* ucl = static_cast<McjUrlClassLoaderObj*>(mcj_check_null(self));
    McjGcKeep _ku(ucl);
#ifdef MCJ_PLUGIN_HOST
    std::lock_guard<std::mutex> lock(plugin_mu);
#endif
    if (!ucl->urls) return mcj_new_obj_array(&MCJ_CLS_java_net_URL, 0);
    auto* copy = mcj_new_obj_array(&MCJ_CLS_java_net_URL, static_cast<int32_t>(ucl->urls->elems.size()));
    for (size_t i = 0; i < ucl->urls->elems.size(); ++i) copy->elems[i] = ucl->urls->elems[i];
    return copy;
}
void rt_URLClassLoader_close(McjObj* self) { mcj_check_null(self)->j_close(); }
McjObj* rt_URLClassLoader_findClass(McjObj* self, McjObj* name) {
#ifdef MCJ_PLUGIN_HOST
    return plugin_load_class(self, name, false);
#elif defined(MCJ_BAKED_PLUGINS)
    return baked_load_class(self, name, false);
#else
    mcj_check_null(self);
    std::string n = name ? static_cast<McjString*>(name)->to_utf8() : "null";
    mcj_throw_cnfe(n.c_str());
#endif
}
McjObj* rt_URLClassLoader_loadClass(McjObj* self, McjObj* name) {
#ifdef MCJ_PLUGIN_HOST
    return plugin_load_class(self, name, true);
#elif defined(MCJ_BAKED_PLUGINS)
    return baked_load_class(self, name, true);
#else
    return rt_URLClassLoader_findClass(self, name);
#endif
}
McjObj* rt_URLClassLoader_loadClass_Z(McjObj* self, McjObj* name, int32_t /*resolve*/) {
#if defined(MCJ_PLUGIN_HOST) || defined(MCJ_BAKED_PLUGINS)
    return rt_URLClassLoader_loadClass(self, name);
#else
    return rt_URLClassLoader_findClass(self, name);
#endif
}

McjObj* mcj_standard_open_option(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[6] = {};
    std::call_once(once, []() {
        static const char* const kNames[6] = { "READ", "WRITE", "APPEND", "TRUNCATE_EXISTING", "CREATE", "CREATE_NEW" };
        for (int i = 0; i < 6; ++i) {
            vals[i] = new McjEnumBase(&MCJ_CLS_java_nio_file_StandardOpenOption);
            vals[i]->enum_name = mcj_str_literal(kNames[i], std::strlen(kNames[i]));
            vals[i]->enum_ordinal = i;
            mcj_gc_pin_object(vals[i]);
        }
    });
    if (ord < 0 || ord >= 6) ord = 0;
    return vals[ord];
}
McjObj* mcj_file_visit_option(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* val = nullptr;
    std::call_once(once, []() {
        val = new McjEnumBase(&MCJ_CLS_java_nio_file_FileVisitOption);
        val->enum_name = mcj_str_literal("FOLLOW_LINKS", 12);
        val->enum_ordinal = 0;
        mcj_gc_pin_object(val);
    });
    (void)ord;
    return val;
}
McjObj* mcj_link_option(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* val = nullptr;
    std::call_once(once, []() {
        val = new McjEnumBase(&MCJ_CLS_java_nio_file_LinkOption);
        val->enum_name = mcj_str_literal("NOFOLLOW_LINKS", 14);
        val->enum_ordinal = 0;
        mcj_gc_pin_object(val);
    });
    (void)ord;
    return val;
}
McjObj* mcj_file_visit_result(int32_t ord) {
    static std::once_flag once;
    static McjEnumBase* vals[4] = {};
    std::call_once(once, []() {
        static const char* const kNames[4] = { "CONTINUE", "TERMINATE", "SKIP_SUBTREE", "SKIP_SIBLINGS" };
        for (int i = 0; i < 4; ++i) {
            vals[i] = new McjEnumBase(&MCJ_CLS_java_nio_file_FileVisitResult);
            vals[i]->enum_name = mcj_str_literal(kNames[i], std::strlen(kNames[i]));
            vals[i]->enum_ordinal = i;
            mcj_gc_pin_object(vals[i]);
        }
    });
    if (ord < 0 || ord >= 4) ord = 0;
    return vals[ord];
}
McjObj* mcj_map_mode(int32_t ord) {
    static std::once_flag once;
    static McjObj* vals[3] = {};
    std::call_once(once, []() {
        for (int i = 0; i < 3; ++i) {
            vals[i] = new McjObj(&MCJ_CLS_java_nio_channels_FileChannel_MapMode);
            mcj_gc_pin_object(vals[i]);
        }
    });
    if (ord < 0 || ord >= 3) ord = 0;
    return vals[ord];
}

McjObj* rt_FileSystems_getDefault() { return default_host_fs(); }
McjObj* rt_FileSystems_getFileSystem(McjObj* uri_obj) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(uri_obj));
    if (u->spec.rfind("jrt:", 0) == 0) return default_jrt_fs();
    if (u->spec.rfind("file:", 0) == 0) return default_host_fs();
    throw_fs_not_found("Unsupported FileSystem URI: " + u->spec);
}
McjObj* rt_FileSystems_newFileSystem_2(McjObj* uri_obj, McjObj* env) {
    return rt_FileSystems_newFileSystem_3(uri_obj, env, nullptr);
}
McjObj* rt_FileSystems_newFileSystem_Path(McjObj* path_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) mcj_throw_uoe("Nested zip filesystem on virtual path unsupported");
    auto state = open_zip_fs_state(p->path);
    return mcj_alloc<McjFileSystemObj>("/", std::move(state), /*can_close=*/true);
}
McjObj* rt_FileSystems_newFileSystem_Path_CL(McjObj* path_obj, McjObj* /*cl*/) {
    return rt_FileSystems_newFileSystem_Path(path_obj);
}

struct McjFsProviderObj : McjObj {
    std::string scheme;
    explicit McjFsProviderObj(std::string s)
        : McjObj(&MCJ_CLS_java_nio_file_spi_FileSystemProvider), scheme(std::move(s)) {}
};

static McjFsProviderObj* as_fs_provider(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_nio_file_spi_FileSystemProvider) {
        mcj_throw_uoe("FileSystemProvider subclass not supported");
    }
    return static_cast<McjFsProviderObj*>(self);
}

static McjObj* fs_provider_for_scheme(int idx) {
    static std::once_flag once;
    static McjFsProviderObj* provs[3] = {};
    std::call_once(once, []() {
        static const char* kSchemes[3] = { "file", "jar", "jrt" };
        for (int i = 0; i < 3; ++i) {
            provs[i] = new McjFsProviderObj(kSchemes[i]);
            mcj_gc_pin_object(provs[i]);
        }
    });
    return provs[(idx >= 0 && idx < 3) ? idx : 0];
}

McjObj* rt_FileSystem_provider(McjObj* self) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    if (fs_obj->jrt) return fs_provider_for_scheme(fs_obj->jrt->flat_zip ? 1 : 2);
    return fs_provider_for_scheme(0);
}
McjObj* rt_FileSystemProvider_installedProviders() {
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    rt_Collection_add(list, fs_provider_for_scheme(0));
    rt_Collection_add(list, fs_provider_for_scheme(1));
    rt_Collection_add(list, fs_provider_for_scheme(2));
    return rt_Collections_unmodifiableList(list);
}
McjObj* rt_FileSystemProvider_getScheme(McjObj* self) {
    std::string s = as_fs_provider(self)->scheme;
    return mcj_str_from_utf8(s);
}
McjObj* rt_FileSystemProvider_newFileSystem_URI(McjObj* self, McjObj* uri_obj, McjObj* env) {
    as_fs_provider(self);
    return rt_FileSystems_newFileSystem_3(uri_obj, env, nullptr);
}
McjObj* rt_FileSystemProvider_newFileSystem_Path(McjObj* self, McjObj* path_obj, McjObj* /*env*/) {
    std::string sc = as_fs_provider(self)->scheme;
    if (sc != "jar") mcj_throw_uoe("newFileSystem(Path, Map) only supported for jar provider");
    return rt_FileSystems_newFileSystem_Path(path_obj);
}
McjObj* rt_FileSystemProvider_getFileSystem(McjObj* self, McjObj* uri_obj) {
    as_fs_provider(self);
    return rt_FileSystems_getFileSystem(uri_obj);
}
McjObj* rt_FileSystemProvider_getPath(McjObj* self, McjObj* uri_obj) {
    as_fs_provider(self);
    return rt_Path_of_URI(uri_obj);
}
McjObj* rt_DefaultFileSystemProvider_instance() { return fs_provider_for_scheme(0); }
McjObj* rt_DefaultFileSystemProvider_theFileSystem() { return default_host_fs(); }
McjObj* rt_FileSystems_newFileSystem_3(McjObj* uri_obj, McjObj* env, McjObj* cl) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(uri_obj));
    if (u->spec.rfind("jrt:", 0) == 0) {
        std::string jdk_home = resolve_jrt_jdk_home(env, cl);
        auto state = open_jrt_state(jdk_home);
        return mcj_alloc<McjFileSystemObj>("/", std::move(state), /*can_close=*/true);
    }
    if (u->spec.rfind("jar:", 0) == 0) {
        std::string inner = u->spec.substr(4);
        size_t bang = inner.find("!/");
        if (bang != std::string::npos) inner.resize(bang);
        std::string fp = file_uri_to_path(inner);
        if (fp.empty()) mcj_throw_iae(("Unsupported jar URI: " + u->spec).c_str());
        auto state = open_zip_fs_state(fp);
        return mcj_alloc<McjFileSystemObj>("/", std::move(state), /*can_close=*/true);
    }
    std::string r = u->spec;
    std::string fp = file_uri_to_path(r);
    if (!fp.empty()) r = fp;
    return mcj_alloc<McjFileSystemObj>(r);
}
McjObj* rt_FileSystem_getPath(McjObj* self, McjObj* first, McjObj* more) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    McjGcKeep _kf(fs_obj);
    std::string p = static_cast<McjString*>(mcj_check_null(first))->to_utf8();
    if (more) {
        auto* arr = static_cast<McjObjArray*>(more);
        for (size_t i = 0; i < arr->elems.size(); ++i) {
            if (arr->elems[i]) {
                std::string part = static_cast<McjString*>(arr->elems[i])->to_utf8();
                p = path_join_str(p, part);
            }
        }
    }
    if (fs_obj->is_jrt()) {
        return mcj_alloc<McjPathObj>(path_normalize_str(p), fs_obj);
    }
    if (!fs_obj->root.empty() && !p.empty() && p[0] != '/') p = fs_obj->root + "/" + p;
    return mcj_alloc<McjPathObj>(p, fs_obj == default_host_fs() ? nullptr : fs_obj);
}
McjObj* rt_FileSystem_getRootDirectories(McjObj* self) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    McjGcKeep _kf(fs_obj);
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    rt_Collection_add(list, mcj_alloc<McjPathObj>("/", fs_obj->is_jrt() ? fs_obj : nullptr));
    return list;
}
void rt_FileSystem_close(McjObj* self) { mcj_check_null(self)->j_close(); }
int32_t rt_FileSystem_isOpen(McjObj* self) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    if (fs_obj->jrt) {
        std::shared_lock<std::shared_mutex> lk(fs_obj->jrt->mu);
        return fs_obj->jrt->closed ? 0 : 1;
    }
    return fs_obj->closed ? 0 : 1;
}
int32_t rt_FileSystem_isReadOnly(McjObj* self) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    return fs_obj->is_jrt() ? 1 : 0;
}
McjObj* rt_FileSystem_getSeparator(McjObj* self) {
    mcj_check_null(self);
    return mcj_str_literal("/", 1);
}
McjObj* rt_Path_getFileSystem(McjObj* self) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    return p->fs_obj ? p->fs_obj : default_host_fs();
}

static void parse_open_options(McjObj* opts_obj, bool& read, bool& write, bool& append, bool& trunc, bool& create, bool& create_new) {
    if (!opts_obj) return;
    auto* arr = static_cast<McjObjArray*>(opts_obj);
    for (size_t i = 0; i < arr->elems.size(); ++i) {
        auto* e = dynamic_cast<McjEnumBase*>(arr->elems[i]);
        if (!e || e->klass != &MCJ_CLS_java_nio_file_StandardOpenOption) continue;
        switch (e->enum_ordinal) {
            case 0: read = true; break;
            case 1: write = true; break;
            case 2: append = true; write = true; break;
            case 3: trunc = true; break;
            case 4: create = true; break;
            case 5: create_new = true; break;
            default: break;
        }
    }
}

McjObj* rt_FileChannel_open(McjObj* path_obj, McjObj* opts_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    bool r = false, w = false, ap = false, tr = false, cr = false, cn = false;
    parse_open_options(opts_obj, r, w, ap, tr, cr, cn);
    if (path_is_jrt(p)) {
        if (w || ap || tr || cr || cn) mcj_throw_ioe("Read-only file system");
        auto* arr = static_cast<McjByteArray*>(jrt_read_all_bytes(p->fs_obj, p->path));
        std::vector<uint8_t> data(reinterpret_cast<const uint8_t*>(arr->elems.data()),
                                  reinterpret_cast<const uint8_t*>(arr->elems.data() + arr->length));
        return mcj_alloc<McjFileChannelObj>(std::move(data));
    }
    if (!r && !w) r = true;
    int flags = (r && w) ? O_RDWR : (w ? O_WRONLY : O_RDONLY);
    if (ap) flags |= O_APPEND;
    if (tr) flags |= O_TRUNC;
    if (cr) flags |= O_CREAT;
    if (cn) flags |= (O_CREAT | O_EXCL);
    int fd = mcj_io_open(p->path.c_str(), flags, 0644);
    if (fd < 0) {
        if (errno == ENOENT) {
            McjObj* ex = mcj_new_NoSuchFileException();
            rt_Throwable_init_S(ex, mcj_str_from_utf8(p->path));
            mcj_throw(ex);
        }
        mcj_throw_ioe(std::strerror(errno));
    }
    auto sfd = std::make_shared<McjSharedFd>();
    sfd->fd = fd;
    sfd->writable = w;
    return mcj_alloc<McjFileChannelObj>(std::move(sfd));
}

McjObj* rt_FileChannel_map(McjObj* self, McjObj* mode, int64_t pos, int64_t size) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    mcj_check_null(mode);
    if (pos < 0 || size < 0 || size > INT32_MAX) mcj_throw_iae("Invalid map range");
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    bool is_ro = (mode == mcj_map_mode(0));
    if (!is_ro && !fc->sfd->writable) mcj_throw_ioe("Channel not writable");
    McjGcKeep _kfc(fc);
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(size)));
    McjGcKeep _karr(arr);
    size_t got = 0;
#ifdef _WIN32
    {
        std::lock_guard<std::mutex> lk(fc->sfd->mu);
        if (fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
        while (got < static_cast<size_t>(size)) {
            int64_t r = mcj_io_pread_preserve_pos(
                fc->sfd->fd, arr->elems.data() + got, static_cast<size_t>(size) - got,
                static_cast<uint64_t>(pos) + static_cast<uint64_t>(got));
            if (r < 0) mcj_throw_ioe(std::strerror(errno));
            if (r == 0) break;
            got += static_cast<size_t>(r);
        }
    }
#else
    while (got < static_cast<size_t>(size)) {
        int64_t r = mcj_io_pread_once(fc->sfd->fd, arr->elems.data() + got, static_cast<size_t>(size) - got,
                                      static_cast<uint64_t>(pos) + static_cast<uint64_t>(got));
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) mcj_throw_ioe(std::strerror(errno));
        if (r == 0) break;
        got += static_cast<size_t>(r);
    }
#endif
    auto* bb = mcj_alloc<McjByteBufferObj>(arr, 0, static_cast<int32_t>(size), true);
    bb->klass = &MCJ_CLS_java_nio_MappedByteBuffer;
    if (is_ro) bb->read_only = true;
    return bb;
}

McjObj* rt_Files_newByteChannel_Arr(McjObj* path_obj, McjObj* opts_obj) {
    return rt_FileChannel_open(path_obj, opts_obj);
}
McjObj* rt_Files_newByteChannel_Set(McjObj* path_obj, McjObj* opts_set, McjObj* /*attrs*/) {
    mcj_check_null(path_obj);
    mcj_check_null(opts_set);
    McjGcKeep _kp(path_obj);
    McjGcKeep _ks(opts_set);
    int32_t n = rt_Collection_size(opts_set);
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_nio_file_OpenOption, n);
    McjGcKeep _ka(arr);
    McjObj* it = opts_set->j_iterator();
    McjGcKeep _ki(it);
    int32_t i = 0;
    while (it->j_hasNext() && i < n) mcj_aastore(arr, i++, it->j_next());
    return rt_FileChannel_open(path_obj, arr);
}

namespace {
struct McjChannelInputStreamObj : McjInputStream {
    McjFileChannelObj* ch = nullptr;
    explicit McjChannelInputStreamObj(McjFileChannelObj* c)
        : McjInputStream(&MCJ_CLS_java_io_InputStream), ch(c) {}
    int32_t is_read() override {
        auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, 1));
        McjGcKeep _ka(arr);
        int32_t n = is_read_buf(arr, 0, 1);
        return n <= 0 ? -1 : static_cast<int32_t>(static_cast<uint8_t>(arr->elems[0]));
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        mcj_check_null(b);
        if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > b->length) mcj_throw_ioobe();
        if (len == 0) return 0;
        McjGcKeep _kb(b);
        auto* bb = mcj_alloc<McjByteBufferObj>(b, off, len, false);
        return rt_FileChannel_read_BB(ch, bb);
    }
    int32_t is_available() override {
        if (!ch || !rt_FileChannel_isOpen(ch)) return 0;
        int64_t rem = rt_FileChannel_size(ch) - rt_FileChannel_position(ch);
        if (rem <= 0) return 0;
        return rem > INT32_MAX ? INT32_MAX : static_cast<int32_t>(rem);
    }
    void is_close() override {
        if (ch) ch->j_close();
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(ch); }
};

struct McjChannelOutputStreamObj : McjOutputStream {
    McjFileChannelObj* ch = nullptr;
    explicit McjChannelOutputStreamObj(McjFileChannelObj* c)
        : McjOutputStream(&MCJ_CLS_java_io_OutputStream), ch(c) {}
    void os_write(int32_t b) override {
        auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, 1));
        arr->elems[0] = static_cast<int8_t>(b & 0xFF);
        os_write_buf(arr, 0, 1);
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        mcj_check_null(b);
        if (off < 0 || len < 0 || static_cast<int64_t>(off) + len > b->length) mcj_throw_ioobe();
        if (len == 0) return;
        McjGcKeep _kb(b);
        auto* bb = mcj_alloc<McjByteBufferObj>(b, off, len, false);
        while (bb->pos < bb->lim) {
            int32_t w = rt_FileChannel_write_BB(ch, bb);
            if (w <= 0) mcj_throw_ioe("Channel write returned 0");
        }
    }
    void os_close() override {
        if (ch) ch->j_close();
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(ch); }
};
} // namespace

McjObj* rt_Channels_newInputStream(McjObj* ch_obj) {
    auto* fc = dynamic_cast<McjFileChannelObj*>(mcj_check_null(ch_obj));
    if (!fc) mcj_throw_uoe("Channels.newInputStream: unsupported channel type");
    return mcj_alloc<McjChannelInputStreamObj>(fc);
}
McjObj* rt_Channels_newOutputStream(McjObj* ch_obj) {
    auto* fc = dynamic_cast<McjFileChannelObj*>(mcj_check_null(ch_obj));
    if (!fc) mcj_throw_uoe("Channels.newOutputStream: unsupported channel type");
    return mcj_alloc<McjChannelOutputStreamObj>(fc);
}

McjObj* rt_Files_newInputStream(McjObj* path_obj, McjObj* /*opts*/) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) {
        McjObj* arr = jrt_read_all_bytes(p->fs_obj, p->path);
        McjGcKeep _ka(arr);
        McjObj* bais = mcj_new_ByteArrayInputStream();
        rt_BAIS_init_B(bais, arr);
        return bais;
    }
    McjObj* fis = mcj_new_FileInputStream();
    rt_FIS_init_S(fis, mcj_str_from_utf8(p->path));
    return fis;
}
McjObj* rt_Files_newOutputStream(McjObj* path_obj, McjObj* opts_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    bool r = false, w = false, ap = false, tr = false, cr = false, cn = false;
    parse_open_options(opts_obj, r, w, ap, tr, cr, cn);
    McjObj* fos = mcj_new_FileOutputStream();
    rt_FOS_init_SZ(fos, mcj_str_from_utf8(p->path), ap ? 1 : 0);
    return fos;
}
McjObj* rt_Files_newBufferedReader_2(McjObj* path_obj, McjObj* cs_obj) {
    McjObj* fis = rt_Files_newInputStream(path_obj, nullptr);
    McjObj* isr = mcj_new_InputStreamReader();
    rt_ISR_init_ISCs(isr, fis, cs_obj ? cs_obj : mcj_charset_utf8());
    McjObj* br = mcj_new_BufferedReader();
    rt_BR_init(br, isr);
    return br;
}
McjObj* rt_Files_newBufferedReader_1(McjObj* path_obj) {
    return rt_Files_newBufferedReader_2(path_obj, mcj_charset_utf8());
}
McjObj* rt_Files_newBufferedWriter_2(McjObj* path_obj, McjObj* opts_obj) {
    return rt_Files_newBufferedWriter(path_obj, mcj_charset_utf8(), opts_obj);
}
int32_t rt_Files_isSameFile(McjObj* p1, McjObj* p2) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(p1));
    auto* b = static_cast<McjPathObj*>(mcj_check_null(p2));
    if (path_is_jrt(a) || path_is_jrt(b)) {
        if (!path_is_jrt(a) || !path_is_jrt(b)) return 0;
        if (a->fs_obj != b->fs_obj) return 0;
        return jrt_abs_path(a->path) == jrt_abs_path(b->path) ? 1 : 0;
    }
    if (a->path == b->path) return 1;
    std::error_code ec;
    bool eq = fs::equivalent(a->path, b->path, ec);
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return eq ? 1 : 0;
}
int32_t rt_Files_isSymbolicLink(McjObj* path_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) return 0;
    std::error_code ec;
    return fs::is_symlink(p->path, ec) && !ec ? 1 : 0;
}
McjObj* rt_Files_createSymbolicLink(McjObj* link_obj, McjObj* target_obj, McjObj* /*attrs*/) {
    auto* l = static_cast<McjPathObj*>(mcj_check_null(link_obj));
    auto* t = static_cast<McjPathObj*>(mcj_check_null(target_obj));
    if (path_is_jrt(l) || path_is_jrt(t)) mcj_throw_uoe("Symbolic links unsupported on virtual filesystem");
#ifdef _WIN32
    DWORD tattr = GetFileAttributesA(t->path.c_str());
    DWORD flags = (tattr != INVALID_FILE_ATTRIBUTES && (tattr & FILE_ATTRIBUTE_DIRECTORY))
                      ? SYMBOLIC_LINK_FLAG_DIRECTORY
                      : 0;
    constexpr DWORD kAllowUnpriv = 0x2u; // SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
    if (!CreateSymbolicLinkA(l->path.c_str(), t->path.c_str(), flags | kAllowUnpriv)) {
        DWORD err = GetLastError();
        if (err == ERROR_INVALID_PARAMETER && CreateSymbolicLinkA(l->path.c_str(), t->path.c_str(), flags)) {
            return link_obj;
        }
        mcj_throw_ioe(("CreateSymbolicLinkA failed (Win32 error " + std::to_string(err) + ")").c_str());
    }
#else
    if (::symlink(t->path.c_str(), l->path.c_str()) != 0) mcj_throw_ioe(std::strerror(errno));
#endif
    return link_obj;
}
int32_t rt_Files_notExists(McjObj* path_obj, McjObj* opts) {
    return rt_Files_exists(path_obj, opts) ? 0 : 1;
}
int32_t rt_InputStream_readNBytes_BII(McjObj* self, McjObj* b, int32_t off, int32_t len) {
    mcj_check_null(self);
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(b));
    check_buf_range(arr->length, off, len);
    McjGcKeep _ks(self);
    McjGcKeep _kb(b);
    int32_t total = 0;
    while (total < len) {
        int32_t n = rt_InputStream_read_BII(self, b, off + total, len - total);
        if (n < 0) break;
        total += n;
    }
    return total;
}
McjObj* rt_Files_newBufferedWriter(McjObj* path_obj, McjObj* cs_obj, McjObj* opts_obj) {
    McjObj* fos = rt_Files_newOutputStream(path_obj, opts_obj);
    McjObj* osw = mcj_new_OutputStreamWriter();
    rt_OSW_init_OSCs(osw, fos, cs_obj ? cs_obj : mcj_charset_utf8());
    McjObj* bw = mcj_new_BufferedWriter();
    rt_BW_init(bw, osw);
    return bw;
}
McjObj* rt_Files_list(McjObj* path_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) {
        McjFileSystemObj* fs_obj = p->fs_obj;
        McjGcKeep _kf(fs_obj);
        auto entries = jrt_list_paths(fs_obj, p->path);
        McjObj* list = mcj_new_ArrayList();
        McjGcKeep _kl(list);
        for (const auto& s : entries) rt_Collection_add(list, mcj_alloc<McjPathObj>(s, fs_obj));
        return mcj_rt_internal::make_stream_from_list(list);
    }
    std::error_code ec;
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    for (const auto& e : fs::directory_iterator(p->path, ec)) {
        rt_Collection_add(list, mcj_alloc<McjPathObj>(e.path().string()));
    }
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_rt_internal::make_stream_from_list(list);
}
McjObj* rt_Files_walk(McjObj* path_obj, McjObj* /*opts*/) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) {
        McjFileSystemObj* fs_obj = p->fs_obj;
        McjGcKeep _kf(fs_obj);
        auto entries = jrt_walk_paths(fs_obj, p->path);
        McjObj* list = mcj_new_ArrayList();
        McjGcKeep _kl(list);
        for (const auto& s : entries) rt_Collection_add(list, mcj_alloc<McjPathObj>(s, fs_obj));
        return mcj_rt_internal::make_stream_from_list(list);
    }
    std::error_code ec;
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    rt_Collection_add(list, mcj_alloc<McjPathObj>(p->path));
    if (fs::is_directory(p->path, ec)) {
        for (const auto& e : fs::recursive_directory_iterator(p->path, ec)) {
            rt_Collection_add(list, mcj_alloc<McjPathObj>(e.path().string()));
        }
    }
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_rt_internal::make_stream_from_list(list);
}
McjObj* rt_Files_newDirectoryStream(McjObj* dir_obj) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(dir_obj));
    if (path_is_jrt(p)) {
        McjFileSystemObj* fs_obj = p->fs_obj;
        McjGcKeep _kf(fs_obj);
        auto entries = jrt_list_paths(fs_obj, p->path);
        McjObj* list = mcj_new_ArrayList();
        McjGcKeep _kl(list);
        for (const auto& s : entries) rt_Collection_add(list, mcj_alloc<McjPathObj>(s, fs_obj));
        return mcj_alloc<McjDirectoryStreamObj>(list);
    }
    std::error_code ec;
    McjObj* list = mcj_new_ArrayList();
    McjGcKeep _kl(list);
    for (const auto& e : fs::directory_iterator(p->path, ec)) {
        rt_Collection_add(list, mcj_alloc<McjPathObj>(e.path().string()));
    }
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_alloc<McjDirectoryStreamObj>(list);
}
static const McjMethodInfo* io_find_method(const McjClassInfo* ci, const char* name, const char* desc) {
    for (const McjClassInfo* cur = ci; cur != nullptr; cur = cur->super_class) {
        for (uint32_t i = 0; i < cur->method_count; ++i) {
            const McjMethodInfo& m = cur->methods[i];
            if (m.invoke && std::strcmp(m.name, name) == 0 && std::strcmp(m.desc, desc) == 0) return &m;
        }
    }
    return nullptr;
}
McjObj* rt_Files_newDirectoryStream_Filter(McjObj* dir_obj, McjObj* filter_obj) {
    mcj_check_null(dir_obj);
    mcj_check_null(filter_obj);
    McjGcKeep _kf(filter_obj);
    McjObj* ds = rt_Files_newDirectoryStream(dir_obj);
    McjGcKeep _kds(ds);
    McjObj* out = mcj_new_ArrayList();
    McjGcKeep _ko(out);
    McjObj* it = rt_DirectoryStream_iterator(ds);
    McjGcKeep _ki(it);
    const McjMethodInfo* accept = io_find_method(filter_obj->klass, "accept", "(Ljava/lang/Object;)Z");
    if (!accept) accept = io_find_method(filter_obj->klass, "accept", "(Ljava/nio/file/Path;)Z");
    while (rt_Iterator_hasNext(it)) {
        McjObj* entry = rt_Iterator_next(it);
        McjGcKeep _ke(entry);
        if (!accept) {
            rt_Collection_add(out, entry);
        } else {
            McjSlot arg{};
            arg.r = entry;
            if (accept->invoke(filter_obj, &arg, 1).i != 0) rt_Collection_add(out, entry);
        }
    }
    return mcj_alloc<McjDirectoryStreamObj>(out);
}
static McjBasicFileAttrsObj* read_attrs_impl(McjObj* path_obj, bool follow, bool fallback_broken_link) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    if (path_is_jrt(p)) {
        bool is_dir = false, is_reg = false;
        uint64_t sz = 0;
        if (!jrt_stat(p->fs_obj, p->path, is_dir, is_reg, sz)) throw_no_such_file(jrt_abs_path(p->path));
        return mcj_alloc<McjBasicFileAttrsObj>(is_reg, is_dir, false, static_cast<int64_t>(sz));
    }
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(p->path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) throw_no_such_file(p->path);
        mcj_throw_ioe(("GetFileAttributesA failed (Win32 error " + std::to_string(err) + ")").c_str());
    }
    bool is_reparse = (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    bool open_reparse = (!follow && is_reparse);
    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (open_reparse ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
    HANDLE h = CreateFileA(p->path.c_str(), 0, share, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE && follow && fallback_broken_link && is_reparse) {
        open_reparse = true;
        h = CreateFileA(p->path.c_str(), 0, share, nullptr, OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) throw_no_such_file(p->path);
        mcj_throw_ioe(("CreateFileA failed (Win32 error " + std::to_string(err) + ")").c_str());
    }
    BY_HANDLE_FILE_INFORMATION info{};
    BOOL ok = GetFileInformationByHandle(h, &info);
    DWORD info_err = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok) {
        mcj_throw_ioe(("GetFileInformationByHandle failed (Win32 error " + std::to_string(info_err) + ")").c_str());
    }
    bool is_link = open_reparse && ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
    bool is_dir = !is_link && ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    bool is_reg = !is_link && !is_dir;
    int64_t fsize = is_dir ? 0
                           : static_cast<int64_t>((static_cast<uint64_t>(info.nFileSizeHigh) << 32) |
                                                  static_cast<uint64_t>(info.nFileSizeLow));
    uint64_t dev = static_cast<uint64_t>(info.dwVolumeSerialNumber);
    uint64_t ino = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) |
                   static_cast<uint64_t>(info.nFileIndexLow);
    int64_t m_sec = 0;
    int32_t m_nsec = 0;
    win32_filetime_to_unix(info.ftLastWriteTime, m_sec, m_nsec);
    return mcj_alloc<McjBasicFileAttrsObj>(is_reg, is_dir, is_link, fsize, ino != 0, dev, ino, m_sec, m_nsec);
#else
    struct stat st {};
    int rc = follow ? ::stat(p->path.c_str(), &st) : ::lstat(p->path.c_str(), &st);
    if (rc != 0 && follow && fallback_broken_link && errno == ENOENT) {
        struct stat lst {};
        if (::lstat(p->path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode)) {
            st = lst;
            rc = 0;
        }
    }
    if (rc != 0) {
        if (errno == ENOENT) throw_no_such_file(p->path);
        mcj_throw_ioe(std::strerror(errno));
    }
#if defined(__APPLE__)
    int64_t m_sec = static_cast<int64_t>(st.st_mtimespec.tv_sec);
    int32_t m_nsec = static_cast<int32_t>(st.st_mtimespec.tv_nsec);
#else
    int64_t m_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    int32_t m_nsec = static_cast<int32_t>(st.st_mtim.tv_nsec);
#endif
    return mcj_alloc<McjBasicFileAttrsObj>(S_ISREG(st.st_mode), S_ISDIR(st.st_mode), S_ISLNK(st.st_mode),
                                           static_cast<int64_t>(st.st_size), true,
                                           static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino),
                                           m_sec, m_nsec);
#endif
}
static McjObj* make_walk_ioe(const std::string& msg) {
    McjString* ms = mcj_str_from_utf8(msg);
    McjGcKeep _km(ms);
    McjObj* ex = mcj_new_IOException();
    McjGcKeep _ke(ex);
    rt_Throwable_init_S(ex, ms);
    return ex;
}
static int32_t walk_file_tree_rec(McjObj* cur_path, int32_t depth, int32_t max_depth, bool follow,
                                  McjObj* visitor,
                                  const McjMethodInfo* pre_dir, const McjMethodInfo* visit_file,
                                  const McjMethodInfo* post_dir, const McjMethodInfo* visit_failed,
                                  std::vector<std::pair<uint64_t, uint64_t>>& ancestors) {
    McjGcKeep _kp(cur_path);
    auto fvr_ord = [](McjObj* r) -> int32_t {
        if (!r || r->klass != &MCJ_CLS_java_nio_file_FileVisitResult) return 0;
        return static_cast<McjEnumBase*>(r)->enum_ordinal;
    };
    McjBasicFileAttrsObj* attrs = nullptr;
    try {
        attrs = read_attrs_impl(cur_path, follow, /*fallback_broken_link=*/true);
    } catch (McjObj* ex) {
        if (!mcj_instanceof(ex, &MCJ_CLS_java_io_IOException) || !visit_failed) mcj_throw(ex);
        McjGcKeep _ke(ex);
        McjSlot args[2]{};
        args[0].r = cur_path;
        args[1].r = ex;
        return fvr_ord(visit_failed->invoke(visitor, args, 2).r);
    }
    McjGcKeep _ka(attrs);
    bool is_dir = attrs->is_dir;
    bool has_key = attrs->has_file_key;
    uint64_t dev = attrs->dev;
    uint64_t ino = attrs->ino;
    if (!is_dir || depth >= max_depth) {
        if (!visit_file) return 0;
        McjSlot args[2]{};
        args[0].r = cur_path;
        args[1].r = attrs;
        return fvr_ord(visit_file->invoke(visitor, args, 2).r);
    }
    if (follow && has_key) {
        for (const auto& anc : ancestors) {
            if (anc.first == dev && anc.second == ino) {
                McjObj* loop_ex = make_walk_ioe("File system loop");
                if (!visit_failed) mcj_throw(loop_ex);
                McjGcKeep _ke(loop_ex);
                McjSlot args[2]{};
                args[0].r = cur_path;
                args[1].r = loop_ex;
                return fvr_ord(visit_failed->invoke(visitor, args, 2).r);
            }
        }
    }
    if (pre_dir) {
        McjSlot args[2]{};
        args[0].r = cur_path;
        args[1].r = attrs;
        int32_t r = fvr_ord(pre_dir->invoke(visitor, args, 2).r);
        if (r == 1) return 1; // TERMINATE
        if (r == 2) return 0; // SKIP_SUBTREE
        if (r == 3) return 3; // SKIP_SIBLINGS
    }
    bool pushed = false;
    struct AncestorPop {
        std::vector<std::pair<uint64_t, uint64_t>>& vec;
        bool& active;
        ~AncestorPop() {
            if (active) vec.pop_back();
        }
    } pop_guard{ancestors, pushed};
    if (follow && has_key) {
        ancestors.emplace_back(dev, ino);
        pushed = true;
    }
    McjObj* io_err = nullptr;
    McjObj* ds = nullptr;
    try {
        ds = rt_Files_newDirectoryStream(cur_path);
    } catch (McjObj* ex) {
        if (!mcj_instanceof(ex, &MCJ_CLS_java_io_IOException)) mcj_throw(ex);
        io_err = ex;
    }
    McjGcKeep _kds(ds);
    if (!io_err && ds) {
        struct DsCloser {
            McjObj* stream;
            void close() {
                if (!stream) return;
                McjObj* s = stream;
                stream = nullptr;
                try {
                    rt_DirectoryStream_close(s);
                } catch (...) {
                }
            }
            ~DsCloser() { close(); }
        } ds_closer{ds};
        McjObj* it = nullptr;
        try {
            it = rt_DirectoryStream_iterator(ds);
        } catch (McjObj* ex) {
            if (!mcj_instanceof(ex, &MCJ_CLS_java_io_IOException)) mcj_throw(ex);
            io_err = ex;
        }
        McjGcKeep _ki(it);
        while (!io_err && it) {
            bool has_next = false;
            McjObj* child = nullptr;
            try {
                has_next = rt_Iterator_hasNext(it) != 0;
                if (has_next) child = rt_Iterator_next(it);
            } catch (McjObj* ex) {
                if (!mcj_instanceof(ex, &MCJ_CLS_java_io_IOException)) mcj_throw(ex);
                io_err = ex;
                break;
            }
            if (!has_next) break;
            int32_t cr = walk_file_tree_rec(child, depth + 1, max_depth, follow, visitor,
                                            pre_dir, visit_file, post_dir, visit_failed, ancestors);
            if (cr == 1) return 1;
            if (cr == 3) break;
        }
        if (io_err) {
            McjGcKeep _ke_close(io_err);
            ds_closer.close();
        }
    }
    McjGcKeep _ke(io_err);
    if (post_dir) {
        McjSlot args[2]{};
        args[0].r = cur_path;
        args[1].r = io_err;
        int32_t r = fvr_ord(post_dir->invoke(visitor, args, 2).r);
        // OpenJDK Files.walkFileTree converts SKIP_SIBLINGS from postVisitDirectory to CONTINUE.
        if (r == 1) return 1;
    } else if (io_err) {
        mcj_throw(io_err);
    }
    return 0;
}
McjObj* rt_Files_walkFileTree_4(McjObj* start, McjObj* opts, int32_t max_depth, McjObj* visitor) {
    mcj_check_null(start);
    mcj_check_null(opts);
    mcj_check_null(visitor);
    if (max_depth < 0) mcj_throw_iae("maxDepth is negative");
    McjGcKeep _ks(start);
    McjGcKeep _ko(opts);
    McjGcKeep _kv(visitor);
    bool follow = rt_Collection_contains(opts, mcj_file_visit_option(0)) != 0;
    auto find2 = [&](const char* nm, const char* d1, const char* d2) {
        const McjMethodInfo* m = io_find_method(visitor->klass, nm, d1);
        return m ? m : io_find_method(visitor->klass, nm, d2);
    };
    const McjMethodInfo* pre_dir = find2("preVisitDirectory",
        "(Ljava/lang/Object;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;",
        "(Ljava/nio/file/Path;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;");
    const McjMethodInfo* visit_file = find2("visitFile",
        "(Ljava/lang/Object;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;",
        "(Ljava/nio/file/Path;Ljava/nio/file/attribute/BasicFileAttributes;)Ljava/nio/file/FileVisitResult;");
    const McjMethodInfo* post_dir = find2("postVisitDirectory",
        "(Ljava/lang/Object;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;",
        "(Ljava/nio/file/Path;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;");
    const McjMethodInfo* visit_failed = find2("visitFileFailed",
        "(Ljava/lang/Object;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;",
        "(Ljava/nio/file/Path;Ljava/io/IOException;)Ljava/nio/file/FileVisitResult;");
    std::vector<std::pair<uint64_t, uint64_t>> ancestors;
    walk_file_tree_rec(start, 0, max_depth, follow, visitor,
                       pre_dir, visit_file, post_dir, visit_failed, ancestors);
    return start;
}
McjObj* rt_DirectoryStream_iterator(McjObj* self) {
    return mcj_check_null(self)->j_iterator();
}
void rt_DirectoryStream_close(McjObj* self) {
    mcj_check_null(self)->j_close();
}
McjObj* rt_Files_readAttributes(McjObj* path_obj, McjObj* /*type*/, McjObj* /*opts*/) {
    return read_attrs_impl(path_obj, /*follow=*/true, /*fallback_broken_link=*/false);
}
int32_t rt_BasicFileAttributes_isRegularFile(McjObj* self) {
    return static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self))->is_reg ? 1 : 0;
}
int32_t rt_BasicFileAttributes_isDirectory(McjObj* self) {
    return static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self))->is_dir ? 1 : 0;
}
int32_t rt_BasicFileAttributes_isSymbolicLink(McjObj* self) {
    return static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self))->is_sym ? 1 : 0;
}
int32_t rt_BasicFileAttributes_isOther(McjObj* self) {
    auto* a = static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self));
    return (!a->is_reg && !a->is_dir && !a->is_sym) ? 1 : 0;
}
int64_t rt_BasicFileAttributes_size(McjObj* self) {
    return static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self))->size;
}
McjObj* rt_BasicFileAttributes_fileKey(McjObj* self) {
    auto* a = static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self));
    if (!a->has_file_key) return nullptr;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "(dev=%llx,ino=%llu)",
                  static_cast<unsigned long long>(a->dev),
                  static_cast<unsigned long long>(a->ino));
    return mcj_str_from_utf8(buf);
}
McjObj* rt_BasicFileAttributes_lastModifiedTime(McjObj* self) {
    auto* a = static_cast<McjBasicFileAttrsObj*>(mcj_check_null(self));
    return mcj_alloc<McjFileTimeObj>(a->mtime_sec, a->mtime_nsec);
}
McjObj* rt_Files_getLastModifiedTime(McjObj* path_obj, McjObj* opts) {
    McjObj* attrs = rt_Files_readAttributes(path_obj, nullptr, opts);
    return rt_BasicFileAttributes_lastModifiedTime(attrs);
}
McjObj* rt_Path_toRealPath(McjObj* self, McjObj* /*opts*/) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(self));
    if (path_is_jrt(p)) return mcj_alloc<McjPathObj>(jrt_abs_path(p->path), p->fs_obj);
    std::error_code ec;
    fs::path real = fs::canonical(p->path, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) throw_no_such_file(p->path);
        mcj_throw_ioe(ec.message().c_str());
    }
    return mcj_alloc<McjPathObj>(real.string(), p->fs_obj);
}
McjObj* rt_FileTime_from_Instant(McjObj* inst) {
    mcj_check_null(inst);
    return mcj_alloc<McjFileTimeObj>(rt_Instant_getEpochSecond(inst), rt_Instant_getNano(inst));
}
McjObj* rt_FileTime_fromMillis(int64_t ms) {
    int64_t sec = ms / 1000;
    int64_t rem = ms % 1000;
    if (rem < 0) { rem += 1000; --sec; }
    return mcj_alloc<McjFileTimeObj>(sec, static_cast<int32_t>(rem * 1000000LL));
}
McjObj* rt_FileTime_toInstant(McjObj* self) {
    auto* ft = static_cast<McjFileTimeObj*>(mcj_check_null(self));
    return rt_Instant_ofEpochSecond_JJ(ft->seconds, ft->nanos);
}
int64_t rt_FileTime_toMillis(McjObj* self) {
    auto* ft = static_cast<McjFileTimeObj*>(mcj_check_null(self));
    __int128 ms = static_cast<__int128>(ft->seconds) * 1000 + static_cast<__int128>(ft->nanos / 1000000);
    if (ms > INT64_MAX) return INT64_MAX;
    if (ms < INT64_MIN) return INT64_MIN;
    return static_cast<int64_t>(ms);
}
int32_t rt_FileTime_compareTo(McjObj* self, McjObj* other_obj) {
    return mcj_check_null(self)->j_compareTo(other_obj);
}
McjObj* rt_Path_relativize(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    auto* b = static_cast<McjPathObj*>(mcj_check_null(other));
    std::error_code ec;
    fs::path rel = fs::relative(b->path, a->path, ec);
    return mcj_alloc<McjPathObj>(ec ? b->path : rel.string(), a->fs_obj);
}
int32_t rt_Path_startsWith_S(McjObj* self, McjObj* other_s) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string b = static_cast<McjString*>(mcj_check_null(other_s))->to_utf8();
    if (a->path == b) return 1;
    if (b.empty() || a->path.size() <= b.size()) return 0;
    if (a->path.compare(0, b.size(), b) != 0) return 0;
    return (b.back() == '/' || a->path[b.size()] == '/') ? 1 : 0;
}
int32_t rt_Path_startsWith_P(McjObj* self, McjObj* other_p) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    auto* b = static_cast<McjPathObj*>(mcj_check_null(other_p));
    if (a->fs_obj != b->fs_obj) return 0;
    if (a->path == b->path) return 1;
    if (b->path.empty() || a->path.size() <= b->path.size()) return 0;
    if (a->path.compare(0, b->path.size(), b->path) != 0) return 0;
    return (b->path.back() == '/' || a->path[b->path.size()] == '/') ? 1 : 0;
}
int32_t rt_Path_compareTo_P(McjObj* self, McjObj* other_p) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    auto* b = static_cast<McjPathObj*>(mcj_check_null(other_p));
    return a->path.compare(b->path);
}
McjObj* rt_Path_toUri(McjObj* self) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    if (path_is_jrt(a)) {
        std::string norm = jrt_abs_path(a->path);
        if (a->fs_obj->jrt->flat_zip) {
            return mcj_alloc<McjUriObj>("jar:file://" + a->fs_obj->jrt->jdk_home + "!" + norm);
        }
        if (norm == "/modules") return mcj_alloc<McjUriObj>("jrt:/");
        if (norm.rfind("/modules/", 0) == 0) return mcj_alloc<McjUriObj>("jrt:" + norm.substr(8));
        return mcj_alloc<McjUriObj>("jrt:" + norm);
    }
    std::error_code ec;
    fs::path ap = fs::absolute(a->path, ec);
    return mcj_alloc<McjUriObj>("file://" + (ec ? a->path : ap.string()));
}

McjObj* rt_XMLInputFactory_newInstance() { return mcj_alloc<McjObj>(&MCJ_CLS_javax_xml_stream_XMLInputFactory); }
McjObj* rt_XMLInputFactory_createXMLStreamReader_R(McjObj* self, McjObj* rdr_obj) {
    mcj_check_null(self);
    auto* rdr = static_cast<McjReader*>(mcj_check_null(rdr_obj));
    std::string src;
    int32_t c = 0;
    while ((c = rdr->rdr_read()) >= 0) {
        if (c < 0x80) src.push_back(static_cast<char>(c));
        else if (c < 0x800) { src.push_back(static_cast<char>(0xC0 | (c >> 6))); src.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else { src.push_back(static_cast<char>(0xE0 | (c >> 12))); src.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F))); src.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
    }
    auto* xr = mcj_alloc<McjXmlStreamReaderObj>();
    xr->parse(src);
    return xr;
}
int32_t rt_XMLSR_next(McjObj* self) {
    auto* xr = static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self));
    if (xr->idx + 1 < static_cast<int32_t>(xr->events.size())) ++xr->idx;
    return xr->cur().type;
}
int32_t rt_XMLSR_isStartElement(McjObj* self) {
    return static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().type == 1 ? 1 : 0;
}
int32_t rt_XMLSR_getEventType(McjObj* self) {
    return static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().type;
}
McjObj* rt_XMLSR_getLocalName(McjObj* self) {
    return mcj_str_from_utf8(static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().name);
}
int32_t rt_XMLSR_getAttributeCount(McjObj* self) {
    return static_cast<int32_t>(static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().attrs.size());
}
McjObj* rt_XMLSR_getAttributeLocalName(McjObj* self, int32_t i) {
    const auto& attrs = static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().attrs;
    if (i < 0 || static_cast<size_t>(i) >= attrs.size()) return mcj_str_from_utf8("");
    return mcj_str_from_utf8(attrs[static_cast<size_t>(i)].local);
}
McjObj* rt_XMLSR_getAttributeNamespace(McjObj* self, int32_t i) {
    const auto& attrs = static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().attrs;
    if (i < 0 || static_cast<size_t>(i) >= attrs.size()) return nullptr;
    const std::string& ns = attrs[static_cast<size_t>(i)].ns;
    return ns.empty() ? nullptr : mcj_str_from_utf8(ns);
}
McjObj* rt_XMLSR_getAttributeValue_I(McjObj* self, int32_t i) {
    const auto& attrs = static_cast<McjXmlStreamReaderObj*>(mcj_check_null(self))->cur().attrs;
    if (i < 0 || static_cast<size_t>(i) >= attrs.size()) return nullptr;
    return mcj_str_from_utf8(attrs[static_cast<size_t>(i)].val);
}

const McjClassInfo MCJ_CLS_java_nio_file_spi_FileSystemProvider = {
    629, "java/nio/file/spi/FileSystemProvider", "java.nio.file.spi.FileSystemProvider",
    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjFsProviderObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_sun_nio_fs_DefaultFileSystemProvider = {
    630, "sun/nio/fs/DefaultFileSystemProvider", "sun.nio.fs.DefaultFileSystemProvider",
    MCJ_ACC_PUBLIC, &MCJ_CLS_java_lang_Object,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};

namespace {
struct McjUrlConnObj : McjObj {
    McjUrlObj* url = nullptr;
    explicit McjUrlConnObj(McjUrlObj* u) : McjObj(&MCJ_CLS_java_net_URLConnection), url(u) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(url); }
};
McjUrlConnObj* as_url_conn(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_net_URLConnection) {
        mcj_throw_uoe("Unsupported URLConnection subclass");
    }
    return static_cast<McjUrlConnObj*>(self);
}
} // namespace

const McjClassInfo MCJ_CLS_java_net_URLConnection = {
    635, "java/net/URLConnection", "java.net.URLConnection",
    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjUrlConnObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_net_HttpURLConnection = {
    636, "java/net/HttpURLConnection", "java.net.HttpURLConnection",
    MCJ_ACC_PUBLIC | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_net_URLConnection,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    sizeof(McjUrlConnObj), nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};
const McjClassInfo MCJ_CLS_java_lang_Readable = {
    637, "java/lang/Readable", "java.lang.Readable",
    MCJ_ACC_PUBLIC | MCJ_ACC_INTERFACE | MCJ_ACC_ABSTRACT, &MCJ_CLS_java_lang_Object,
    nullptr, 0, nullptr, nullptr, 0, MCJ_PRIM_REF,
    0, nullptr, nullptr, nullptr, 0, nullptr, 0, nullptr, nullptr
};

McjObj* rt_URL_getHost(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    size_t c = uri_scheme_colon(u->spec);
    if (c == std::string::npos || u->spec.compare(c + 1, 2, "//") != 0) return mcj_str_from_utf8("");
    size_t start = c + 3;
    size_t end = u->spec.find_first_of(":/?#", start);
    if (end == std::string::npos) end = u->spec.size();
    return mcj_str_from_utf8(u->spec.substr(start, end - start));
}
McjObj* rt_URL_openConnection(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_net_URL) mcj_throw_uoe("Unsupported URL subclass");
    McjGcKeep _ks(self);
    return mcj_alloc<McjUrlConnObj>(static_cast<McjUrlObj*>(self));
}
McjObj* rt_URLConnection_getURL(McjObj* self) { return as_url_conn(self)->url; }
McjObj* rt_URLConnection_getInputStream(McjObj* self) {
    return rt_URL_openStream(as_url_conn(self)->url);
}
McjObj* rt_URLConnection_getOutputStream(McjObj* self) {
    as_url_conn(self);
    mcj_throw_ioe("protocol doesn't support output");
}
void rt_URLConnection_connect(McjObj* self) { as_url_conn(self); }
void rt_URLConnection_setDoInput(McjObj* self, int32_t) { as_url_conn(self); }
void rt_URLConnection_setDoOutput(McjObj* self, int32_t) { as_url_conn(self); }
void rt_URLConnection_setUseCaches(McjObj* self, int32_t) { as_url_conn(self); }
void rt_URLConnection_setRequestProperty(McjObj* self, McjObj*, McjObj*) { as_url_conn(self); }
McjObj* rt_URLConnection_getContentType(McjObj* self) { as_url_conn(self); return nullptr; }
McjObj* rt_URLConnection_getContentEncoding(McjObj* self) { as_url_conn(self); return nullptr; }
int32_t rt_URLConnection_getContentLength(McjObj* self) { as_url_conn(self); return -1; }
McjObj* rt_URLConnection_getHeaderField_S(McjObj* self, McjObj*) { as_url_conn(self); return nullptr; }
void rt_HttpURLConnection_setRequestMethod(McjObj* self, McjObj*) { as_url_conn(self); }
void rt_HttpURLConnection_setInstanceFollowRedirects(McjObj* self, int32_t) { as_url_conn(self); }
int32_t rt_HttpURLConnection_getResponseCode(McjObj* self) {
    as_url_conn(self);
    mcj_throw_ioe("HTTP URLConnection unsupported in standalone AOT");
}

namespace {
struct McjObjectStreamFieldObj : McjObj {
    McjObj* name = nullptr;
    McjObj* type = nullptr;
    bool unshared = false;
    McjObjectStreamFieldObj() : McjObj(&MCJ_CLS_java_io_ObjectStreamField) {}
    void mcj_trace(McjGcVisitor& v) override { v.visit(name); v.visit(type); }
};
McjObjectStreamFieldObj* as_osf(McjObj* self) {
    mcj_check_null(self);
    if (self->klass != &MCJ_CLS_java_io_ObjectStreamField) {
        mcj_throw_uoe("Unsupported ObjectStreamField subclass");
    }
    return static_cast<McjObjectStreamFieldObj*>(self);
}
} // namespace

McjObj* mcj_new_ObjectStreamField() { return mcj_alloc<McjObjectStreamFieldObj>(); }
void rt_ObjectStreamField_init_SCZ(McjObj* self, McjObj* name, McjObj* type, int32_t unshared) {
    auto* f = as_osf(self);
    mcj_check_null(name);
    mcj_check_null(type);
    f->name = name;
    f->type = type;
    f->unshared = (unshared != 0);
}
void rt_ObjectStreamField_init_SC(McjObj* self, McjObj* name, McjObj* type) {
    rt_ObjectStreamField_init_SCZ(self, name, type, 0);
}
McjObj* rt_ObjectStreamField_getName(McjObj* self) { return as_osf(self)->name; }
McjObj* rt_ObjectStreamField_getType(McjObj* self) { return as_osf(self)->type; }
int32_t rt_ObjectStreamField_isUnshared(McjObj* self) { return as_osf(self)->unshared ? 1 : 0; }
