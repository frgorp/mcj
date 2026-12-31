#include "mcj_rt.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

static uint16_t rd_u16(const uint8_t* p, bool be);
static void wr_u16(uint8_t* p, uint16_t v, bool be);
static uint32_t rd_u32(const uint8_t* p, bool be);
static void wr_u32(uint8_t* p, uint32_t v, bool be);

namespace {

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
        ssize_t n = ::read(STDIN_FILENO, &c, 1);
        return n == 1 ? int32_t(c) : -1;
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (len == 0) return 0;
        ssize_t n = ::read(STDIN_FILENO, b->elems.data() + off, static_cast<size_t>(len));
        return n > 0 ? static_cast<int32_t>(n) : -1;
    }
};

struct McjByteArrayIS : McjInputStream {
    McjByteArray* buf = nullptr;
    int32_t pos = 0;
    int32_t mark_pos = 0;
    int32_t count = 0;
    McjByteArrayIS() : McjInputStream(&MCJ_CLS_java_io_ByteArrayInputStream) {}
    int32_t is_read() override {
        if (!buf || pos >= count) return -1;
        return static_cast<uint8_t>(buf->elems[static_cast<size_t>(pos++)]);
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (!buf || pos >= count) return -1;
        int32_t avail = count - pos;
        int32_t n = std::min(len, avail);
        if (n <= 0) return 0;
        std::memcpy(b->elems.data() + off, buf->elems.data() + pos, static_cast<size_t>(n));
        pos += n;
        return n;
    }
    int64_t is_skip(int64_t n) override {
        if (n <= 0) return 0;
        int64_t avail = count - pos;
        int64_t k = std::min(n, avail);
        pos += static_cast<int32_t>(k);
        return k;
    }
    int32_t is_available() override { return std::max(0, count - pos); }
    void is_mark(int32_t) override { mark_pos = pos; }
    void is_reset() override { pos = mark_pos; }
    bool is_mark_supported() override { return true; }
    void mcj_trace(McjGcVisitor& v) override { v.visit(buf); }
};

struct McjFileIS : McjInputStream {
    FILE* fp = nullptr;
    McjFileIS() : McjInputStream(&MCJ_CLS_java_io_FileInputStream) {}
    ~McjFileIS() override { if (fp) std::fclose(fp); }
    int32_t is_read() override {
        if (!fp) mcj_throw_ioe("Stream Closed");
        int c = std::fgetc(fp);
        return c == EOF ? -1 : c;
    }
    int32_t is_read_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (!fp) mcj_throw_ioe("Stream Closed");
        if (len == 0) return 0;
        size_t n = std::fread(b->elems.data() + off, 1, static_cast<size_t>(len), fp);
        if (n == 0) return -1;
        return static_cast<int32_t>(n);
    }
    int64_t is_skip(int64_t n) override {
        if (!fp) mcj_throw_ioe("Bad file descriptor");
        if (n <= 0) return 0;
        long cur = std::ftell(fp);
        if (cur >= 0 && std::fseek(fp, static_cast<long>(n), SEEK_CUR) == 0) {
            return std::ftell(fp) - cur;
        }
        return McjInputStream::is_skip(n);
    }
    int32_t is_available() override {
        if (!fp) mcj_throw_ioe("Stream Closed");
        struct stat st{};
        if (fstat(fileno(fp), &st) == 0 && S_ISREG(st.st_mode)) {
            long cur = std::ftell(fp);
            if (cur >= 0 && st.st_size > cur) return static_cast<int32_t>(std::min<int64_t>(st.st_size - cur, INT32_MAX));
        }
        return 0;
    }
    void is_close() override {
        if (fp) { std::fclose(fp); fp = nullptr; }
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
struct McjByteArrayOS : McjOutputStream {
    std::vector<int8_t> buf;
    McjByteArrayOS() : McjOutputStream(&MCJ_CLS_java_io_ByteArrayOutputStream) {}
    void os_write(int32_t b) override { buf.push_back(static_cast<int8_t>(b)); }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        buf.insert(buf.end(), b->elems.begin() + off, b->elems.begin() + off + len);
    }
    McjString* j_toString() override {
        return mcj_str_from_utf8(reinterpret_cast<const char*>(buf.data()), buf.size());
    }
};

struct McjFileOS : McjOutputStream {
    FILE* fp = nullptr;
    McjFileOS() : McjOutputStream(&MCJ_CLS_java_io_FileOutputStream) {}
    ~McjFileOS() override { if (fp) std::fclose(fp); }
    void os_write(int32_t b) override {
        if (!fp) mcj_throw_ioe("Stream closed");
        if (std::fputc(b & 0xFF, fp) == EOF) mcj_throw_ioe("Write failed");
    }
    void os_write_buf(McjByteArray* b, int32_t off, int32_t len) override {
        if (!fp) mcj_throw_ioe("Stream closed");
        if (len > 0 && std::fwrite(b->elems.data() + off, 1, static_cast<size_t>(len), fp) != static_cast<size_t>(len)) {
            mcj_throw_ioe("Write failed");
        }
    }
    void os_flush() override { if (fp) std::fflush(fp); }
    void os_close() override { if (fp) { std::fclose(fp); fp = nullptr; } }
};

struct McjBufferedOS : McjFilterOutputStream {
    std::vector<int8_t> buf;
    size_t cap = 8192;
    McjBufferedOS() : McjFilterOutputStream(&MCJ_CLS_java_io_BufferedOutputStream) {}
    void flush_buf() {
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

struct McjPathObj : McjObj {
    std::string path;
    explicit McjPathObj(std::string p = "") : McjObj(&MCJ_CLS_java_nio_file_Path), path(std::move(p)) {}
    McjString* j_toString() override { return mcj_str_from_utf8(path); }
    bool j_equals(McjObj* o) override { return o && o->klass->cls_id == MCJ_CID_PATH && static_cast<McjPathObj*>(o)->path == path; }
    int32_t j_hashCode() override { return mcj_str_from_utf8(path)->j_hashCode(); }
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
    McjBufferBase(const McjClassInfo* k, int32_t c) : McjObj(k), lim(c), cap(c) {}
};

struct McjByteBufferObj : McjBufferBase {
    McjByteArray* hb; // Managed backing, including allocateDirect().
    uint8_t* raw_ptr; // Borrowed JNI storage when hb is null; never owned or traced.
    McjByteBufferObj(McjByteArray* arr, int32_t off, int32_t c, bool direct, uint8_t* raw = nullptr)
        : McjBufferBase(&MCJ_CLS_java_nio_ByteBuffer, c), hb(arr), raw_ptr(raw) {
        offset = off;
        is_direct = direct;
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
    McjCharBufferObj(McjCharArray* arr, int32_t off, int32_t c, bool ro)
        : McjBufferBase(&MCJ_CLS_java_nio_CharBuffer, c), hb(arr) {
        offset = off;
        read_only = ro;
    }
    McjCharBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(&MCJ_CLS_java_nio_CharBuffer, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = bb->is_direct;
        read_only = bb->read_only;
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
    }
    McjIntBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(&MCJ_CLS_java_nio_IntBuffer, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = true; // hide backing int[] array for view buffer
        read_only = bb->read_only;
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

McjObj* mcj_file_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8("/"); mcj_gc_pin_object(s); } return s; }
McjObj* mcj_file_path_separator() { static McjString* s = nullptr; if (!s) { s = mcj_str_from_utf8(":"); mcj_gc_pin_object(s); } return s; }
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
    is->count = std::min(off + len, arr->length);
}
void rt_FIS_init_S(McjObj* self, McjObj* path) {
    auto* is = static_cast<McjFileIS*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(path))->to_utf8();
    is->fp = std::fopen(p.c_str(), "rb");
    if (!is->fp) mcj_throw_fnfe((p + " (No such file or directory)").c_str());
}
void rt_FIS_init_File(McjObj* self, McjObj* file) { rt_FIS_init_S(self, rt_File_getPath(file)); }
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
    static_cast<McjByteArrayOS*>(mcj_check_null(self))->buf.reserve(static_cast<size_t>(cap));
}
McjObj* rt_BAOS_toByteArray(McjObj* self) {
    auto* b = static_cast<McjByteArrayOS*>(mcj_check_null(self));
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, static_cast<int32_t>(b->buf.size()));
    arr->elems = b->buf;
    return arr;
}
int32_t rt_BAOS_size(McjObj* self) { return static_cast<int32_t>(static_cast<McjByteArrayOS*>(mcj_check_null(self))->buf.size()); }
void rt_BAOS_reset(McjObj* self) { static_cast<McjByteArrayOS*>(mcj_check_null(self))->buf.clear(); }
McjObj* rt_BAOS_toString(McjObj* self) { return static_cast<McjByteArrayOS*>(mcj_check_null(self))->j_toString(); }
McjObj* rt_BAOS_toString_Cs(McjObj* self, McjObj* cs) {
    McjObj* s = mcj_new_String();
    rt_String_init_BCs(s, rt_BAOS_toByteArray(self), cs);
    return s;
}
McjObj* rt_BAOS_toString_S(McjObj* self, McjObj* cs_name) {
    McjObj* s = mcj_new_String();
    rt_String_init_BS(s, rt_BAOS_toByteArray(self), cs_name);
    return s;
}
McjObj* rt_BAOS_toString_I(McjObj* self, int32_t hibyte) {
    McjObj* s = mcj_new_String();
    rt_String_init_BI(s, rt_BAOS_toByteArray(self), hibyte);
    return s;
}
void rt_BAOS_writeTo(McjObj* self, McjObj* out) { rt_OutputStream_write_B(out, rt_BAOS_toByteArray(self)); }

void rt_FOS_init_S(McjObj* self, McjObj* path) { rt_FOS_init_SZ(self, path, 0); }
void rt_FOS_init_SZ(McjObj* self, McjObj* path, int32_t append) {
    auto* os = static_cast<McjFileOS*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(path))->to_utf8();
    os->fp = std::fopen(p.c_str(), append ? "ab" : "wb");
    if (!os->fp) mcj_throw_fnfe(p.c_str());
}
void rt_FOS_init_File(McjObj* self, McjObj* file) { rt_FOS_init_SZ(self, rt_File_getPath(file), 0); }
void rt_FOS_init_FileZ(McjObj* self, McjObj* file, int32_t append) { rt_FOS_init_SZ(self, rt_File_getPath(file), append); }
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
void rt_DOS_init(McjObj* self, McjObj* out) { static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out = static_cast<McjOutputStream*>(out); }
void rt_DOS_writeBoolean(McjObj* self, int32_t v) { rt_OutputStream_write_I(self, v ? 1 : 0); }
void rt_DOS_writeByte(McjObj* self, int32_t v) { rt_OutputStream_write_I(self, v & 0xFF); }
void rt_DOS_writeShort(McjObj* self, int32_t v) { rt_OutputStream_write_I(self, (v >> 8) & 0xFF); rt_OutputStream_write_I(self, v & 0xFF); }
void rt_DOS_writeChar(McjObj* self, int32_t v) { rt_DOS_writeShort(self, v); }
void rt_DOS_writeInt(McjObj* self, int32_t v) {
    uint32_t u = static_cast<uint32_t>(v);
    rt_OutputStream_write_I(self, int32_t((u >> 24) & 0xFF));
    rt_OutputStream_write_I(self, int32_t((u >> 16) & 0xFF));
    rt_OutputStream_write_I(self, int32_t((u >> 8) & 0xFF));
    rt_OutputStream_write_I(self, int32_t(u & 0xFF));
}
void rt_DOS_writeLong(McjObj* self, int64_t v) {
    uint64_t u = static_cast<uint64_t>(v);
    rt_DOS_writeInt(self, static_cast<int32_t>(u >> 32));
    rt_DOS_writeInt(self, static_cast<int32_t>(u & 0xFFFFFFFFULL));
}
void rt_DOS_writeFloat(McjObj* self, float v) { rt_DOS_writeInt(self, rt_Float_floatToIntBits(v)); }
void rt_DOS_writeDouble(McjObj* self, double v) { rt_DOS_writeLong(self, rt_Double_doubleToLongBits(v)); }
void rt_DOS_writeBytes(McjObj* self, McjObj* s) {
    const auto& u16 = static_cast<McjString*>(mcj_check_null(s))->data;
    for (char16_t c : u16) rt_OutputStream_write_I(self, c & 0xFF);
}
void rt_DOS_writeUTF(McjObj* self, McjObj* s) {
    const auto& u16 = static_cast<McjString*>(mcj_check_null(s))->data;
    std::vector<uint8_t> enc;
    for (char16_t ch : u16) {
        uint16_t c = static_cast<uint16_t>(ch);
        if (c >= 0x0001 && c <= 0x007F) {
            enc.push_back(static_cast<uint8_t>(c));
        } else if (c > 0x07FF) {
            enc.push_back(static_cast<uint8_t>(0xE0 | ((c >> 12) & 0x0F)));
            enc.push_back(static_cast<uint8_t>(0x80 | ((c >> 6) & 0x3F)));
            enc.push_back(static_cast<uint8_t>(0x80 | (c & 0x3F)));
        } else {
            enc.push_back(static_cast<uint8_t>(0xC0 | ((c >> 6) & 0x1F)));
            enc.push_back(static_cast<uint8_t>(0x80 | (c & 0x3F)));
        }
    }
    if (enc.size() > 65535) mcj_throw_utf_data_format("encoded string too long");
    rt_DOS_writeShort(self, static_cast<int32_t>(enc.size()));
    for (uint8_t b : enc) rt_OutputStream_write_I(self, b);
}
int32_t rt_DOS_size(McjObj* self) { return static_cast<McjDataOutputStream*>(mcj_check_null(self))->written; }
int32_t rt_DOS_get_written(McjObj* self) { return static_cast<McjDataOutputStream*>(mcj_check_null(self))->written; }
void rt_DOS_set_written(McjObj* self, int32_t v) { static_cast<McjDataOutputStream*>(mcj_check_null(self))->written = v; }
McjObj* rt_FilterIS_get_in(McjObj* self) { return static_cast<McjFilterInputStream*>(mcj_check_null(self))->in; }
void rt_FilterIS_set_in(McjObj* self, McjObj* v) { static_cast<McjFilterInputStream*>(mcj_check_null(self))->in = static_cast<McjInputStream*>(v); }
McjObj* rt_FilterOS_get_out(McjObj* self) { return static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out; }
void rt_FilterOS_set_out(McjObj* self, McjObj* v) { static_cast<McjFilterOutputStream*>(mcj_check_null(self))->out = static_cast<McjOutputStream*>(v); }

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
int32_t rt_File_isAbsolute(McjObj* self) { const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path; return (!p.empty() && p[0] == '/') ? 1 : 0; }
int64_t rt_File_length(McjObj* self) { std::error_code ec; auto sz = fs::file_size(static_cast<McjFileObj*>(mcj_check_null(self))->path, ec); return ec ? 0 : static_cast<int64_t>(sz); }
int64_t rt_File_lastModified(McjObj* self) {
    struct stat st{};
    if (stat(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), &st) != 0) return 0;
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
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_lang_String, static_cast<int32_t>(names.size()));
    for (size_t i = 0; i < names.size(); ++i) arr->elems[i] = mcj_str_from_utf8(names[i]);
    return arr;
}
McjObj* rt_File_listFiles(McjObj* self) {
    const auto& p = static_cast<McjFileObj*>(mcj_check_null(self))->path;
    std::error_code ec;
    if (!fs::is_directory(p, ec)) return nullptr;
    std::vector<std::string> paths;
    for (const auto& e : fs::directory_iterator(p, ec)) paths.push_back(e.path().string());
    auto* arr = mcj_new_obj_array(&MCJ_CLS_java_io_File, static_cast<int32_t>(paths.size()));
    for (size_t i = 0; i < paths.size(); ++i) arr->elems[i] = mcj_alloc<McjFileObj>(paths[i]);
    return arr;
}
int32_t rt_File_canRead(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), R_OK) == 0 ? 1 : 0; }
int32_t rt_File_canWrite(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), W_OK) == 0 ? 1 : 0; }
int32_t rt_File_canExecute(McjObj* self) { return ::access(static_cast<McjFileObj*>(mcj_check_null(self))->path.c_str(), X_OK) == 0 ? 1 : 0; }
McjObj* rt_File_toPath(McjObj* self) { return mcj_alloc<McjPathObj>(static_cast<McjFileObj*>(mcj_check_null(self))->path); }
McjObj* rt_File_createTempFile_SS(McjObj* prefix, McjObj* suffix) { return rt_File_createTempFile_SSF(prefix, suffix, nullptr); }
McjObj* rt_File_createTempFile_SSF(McjObj* prefix, McjObj* suffix, McjObj* dir) {
    std::string pfx = static_cast<McjString*>(mcj_check_null(prefix))->to_utf8();
    if (pfx.size() < 3) mcj_throw_iae("Prefix string too short");
    std::string sfx = suffix ? static_cast<McjString*>(suffix)->to_utf8() : ".tmp";
    std::string base = dir ? static_cast<McjFileObj*>(dir)->path : "/tmp";
    std::string tmpl = (fs::path(base) / (pfx + "XXXXXX" + sfx)).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    int fd = ::mkstemps(buf.data(), static_cast<int>(sfx.size()));
    if (fd < 0) mcj_throw_ioe(std::strerror(errno));
    ::close(fd);
    return mcj_alloc<McjFileObj>(buf.data());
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
    // Match OpenJDK: direct buffers have hasArray() == false
    return (!b->read_only && !b->is_direct) ? 1 : 0;
}
int32_t rt_Buffer_arrayOffset(McjObj* self) {
    auto* b = static_cast<McjBufferBase*>(mcj_check_null(self));
    if (b->read_only || b->is_direct) mcj_throw_uoe();
    return b->offset;
}

McjObj* rt_ByteBuffer_allocate(int32_t cap) {
    if (cap < 0) mcj_throw_iae("capacity < 0");
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, cap);
    return mcj_alloc<McjByteBufferObj>(arr, 0, cap, false);
}
McjObj* rt_ByteBuffer_allocateDirect(int32_t cap) {
    if (cap < 0) mcj_throw_iae("capacity < 0");
    auto* arr = mcj_alloc<McjByteArray>(&MCJ_CLS_ARR_B, cap);
    return mcj_alloc<McjByteBufferObj>(arr, 0, cap, true);
}
extern "C" void* mcjc_direct_buffer_address(McjObj* obj) {
    if (!obj || (obj->klass != &MCJ_CLS_java_nio_ByteBuffer &&
                 obj->klass != &MCJ_CLS_java_nio_MappedByteBuffer)) return nullptr;
    auto* b = static_cast<McjByteBufferObj*>(obj);
    return b->is_direct ? b->data() : nullptr;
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
McjObj* rt_ByteBuffer_array(McjObj* self) {
    auto* b = static_cast<McjByteBufferObj*>(mcj_check_null(self));
    if (b->is_direct) mcj_throw_uoe();
    if (b->read_only) mcj_throw_uoe("ReadOnlyBufferException");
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
    auto* a = static_cast<McjCharArray*>(rt_String_toCharArray(s));
    return mcj_alloc<McjCharBufferObj>(a, 0, a->length, true);
}
McjObj* rt_CharBuffer_wrap_CSII(McjObj* cs, int32_t start, int32_t end) {
    auto* s = mcj_val_str_r(mcj_check_null(cs));
    int32_t n = s->length();
    if (start < 0 || end < start || end > n) mcj_throw_ioobe();
    auto* a = static_cast<McjCharArray*>(rt_String_toCharArray(s));
    auto* b = mcj_alloc<McjCharBufferObj>(a, 0, n, true);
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
    if (b->read_only || !b->hb) mcj_throw_uoe();
    return b->hb;
}
McjObj* rt_CharBuffer_order(McjObj* self) {
    return static_cast<McjCharBufferObj*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little();
}
McjObj* rt_CharBuffer_slice(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (b->hb) return mcj_alloc<McjCharBufferObj>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only);
    return mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset + b->pos * 2, b->lim - b->pos, b->big_endian);
}
McjObj* rt_CharBuffer_slice_II(McjObj* self, int32_t index, int32_t length) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    if (index < 0 || length < 0 || index > b->lim - length) mcj_throw_ioobe("slice out of bounds");
    if (b->hb) return mcj_alloc<McjCharBufferObj>(b->hb, b->offset + index, length, b->read_only);
    return mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset + index * 2, length, b->big_endian);
}
McjObj* rt_CharBuffer_duplicate(McjObj* self) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    McjCharBufferObj* d = b->hb ? mcj_alloc<McjCharBufferObj>(b->hb, b->offset, b->cap, b->read_only)
                                : mcj_alloc<McjCharBufferObj>(b->byte_view, b->byte_offset, b->cap, b->big_endian);
    d->pos = b->pos; d->lim = b->lim; d->mark = b->mark;
    return d;
}
McjObj* rt_CharBuffer_subSequence(McjObj* self, int32_t start, int32_t end) {
    auto* b = static_cast<McjCharBufferObj*>(mcj_check_null(self));
    int32_t rem = b->lim - b->pos;
    if (start < 0 || end < start || end > rem) mcj_throw_ioobe();
    auto* d = static_cast<McjCharBufferObj*>(rt_CharBuffer_duplicate(self));
    d->pos = b->pos + start;
    d->lim = b->pos + end;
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
    if (b->read_only) mcj_throw(mcj_new_ReadOnlyBufferException());
    if (!b->hb || b->is_direct) mcj_throw_uoe();
    return b->hb;
}
McjObj* rt_IntBuffer_order(McjObj* self) {
    return static_cast<McjIntBufferObj*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little();
}
McjObj* rt_IntBuffer_slice(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    if (b->hb) return mcj_alloc<McjIntBufferObj>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only);
    return mcj_alloc<McjIntBufferObj>(b->byte_view, b->byte_offset + b->pos * 4, b->lim - b->pos, b->big_endian);
}
McjObj* rt_IntBuffer_duplicate(McjObj* self) {
    auto* b = static_cast<McjIntBufferObj*>(mcj_check_null(self));
    McjIntBufferObj* d = b->hb ? mcj_alloc<McjIntBufferObj>(b->hb, b->offset, b->cap, b->read_only)
                               : mcj_alloc<McjIntBufferObj>(b->byte_view, b->byte_offset, b->cap, b->big_endian);
    d->pos = b->pos; d->lim = b->lim; d->mark = b->mark;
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
McjObj* rt_Path_resolve(McjObj* self, McjObj* other) {
    return mcj_alloc<McjPathObj>((fs::path(static_cast<McjPathObj*>(mcj_check_null(self))->path) /
                                  static_cast<McjString*>(mcj_check_null(other))->to_utf8()).string());
}
McjObj* rt_Path_getParent(McjObj* self) {
    fs::path p(static_cast<McjPathObj*>(mcj_check_null(self))->path);
    return (p.has_parent_path() && p.parent_path() != p) ? mcj_alloc<McjPathObj>(p.parent_path().string()) : nullptr;
}
McjObj* rt_Path_getFileName(McjObj* self) {
    fs::path p(static_cast<McjPathObj*>(mcj_check_null(self))->path);
    return mcj_alloc<McjPathObj>(p.filename().string());
}
McjObj* rt_Path_toFile(McjObj* self) { return mcj_alloc<McjFileObj>(static_cast<McjPathObj*>(mcj_check_null(self))->path); }
McjObj* rt_Path_toAbsolutePath(McjObj* self) {
    std::error_code ec;
    return mcj_alloc<McjPathObj>(fs::absolute(static_cast<McjPathObj*>(mcj_check_null(self))->path, ec).string());
}
McjObj* rt_Files_readAllBytes(McjObj* path) {
    const auto& p = static_cast<McjPathObj*>(mcj_check_null(path))->path;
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
int32_t rt_Files_exists(McjObj* path, McjObj*) { std::error_code ec; return fs::exists(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec) ? 1 : 0; }
int32_t rt_Files_isDirectory(McjObj* path, McjObj*) { std::error_code ec; return fs::is_directory(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec) ? 1 : 0; }
int32_t rt_Files_isRegularFile(McjObj* path, McjObj*) { std::error_code ec; return fs::is_regular_file(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec) ? 1 : 0; }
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
    std::string tmpl = "/tmp/" + pfx + "XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (!::mkdtemp(buf.data())) mcj_throw_ioe(std::strerror(errno));
    return mcj_alloc<McjPathObj>(buf.data());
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
    std::error_code ec;
    auto sz = fs::file_size(static_cast<McjPathObj*>(mcj_check_null(path))->path, ec);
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
    }
    McjPrimBufferObj(McjByteBufferObj* bb, int32_t boff, int32_t c, bool be)
        : McjBufferBase(Cls, c), byte_view(bb), byte_offset(boff) {
        big_endian = be;
        is_direct = bb->is_direct;
        read_only = bb->read_only;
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
        if (b->read_only || !b->hb) mcj_throw_uoe(); \
        return b->hb; \
    } \
    McjObj* rt_##Name##Buffer_order(McjObj* self) { \
        return static_cast<BufT*>(mcj_check_null(self))->big_endian ? mcj_byte_order_big() : mcj_byte_order_little(); \
    } \
    McjObj* rt_##Name##Buffer_slice(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        if (b->hb) return mcj_alloc<BufT>(b->hb, b->offset + b->pos, b->lim - b->pos, b->read_only); \
        return mcj_alloc<BufT>(b->byte_view, b->byte_offset + (b->pos << (Shift)), b->lim - b->pos, b->big_endian); \
    } \
    McjObj* rt_##Name##Buffer_duplicate(McjObj* self) { \
        auto* b = static_cast<BufT*>(mcj_check_null(self)); \
        BufT* d = b->hb ? mcj_alloc<BufT>(b->hb, b->offset, b->cap, b->read_only) \
                        : mcj_alloc<BufT>(b->byte_view, b->byte_offset, b->cap, b->big_endian); \
        d->pos = b->pos; d->lim = b->lim; d->mark = b->mark; return d; \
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

struct McjSharedFd {
    int fd = -1;
    bool writable = false;
    std::mutex mu;
    ~McjSharedFd() {
        if (fd >= 0) { ::close(fd); fd = -1; }
    }
};

struct McjFileChannelObj : McjObj {
    std::shared_ptr<McjSharedFd> sfd;
    explicit McjFileChannelObj(std::shared_ptr<McjSharedFd> f)
        : McjObj(&MCJ_CLS_java_nio_channels_FileChannel), sfd(std::move(f)) {}
    void j_close() override {
        if (!sfd) return;
        std::lock_guard<std::mutex> lk(sfd->mu);
        if (sfd->fd >= 0) { ::close(sfd->fd); sfd->fd = -1; }
    }
};

struct McjRandomAccessFileObj : McjObj {
    std::shared_ptr<McjSharedFd> sfd;
    McjFileChannelObj* channel = nullptr;
    McjRandomAccessFileObj() : McjObj(&MCJ_CLS_java_io_RandomAccessFile) {}
    void j_close() override {
        if (!sfd) return;
        std::lock_guard<std::mutex> lk(sfd->mu);
        if (sfd->fd >= 0) { ::close(sfd->fd); sfd->fd = -1; }
    }
    void mcj_trace(McjGcVisitor& v) override { v.visit(channel); }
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
    int fd = ::open(path.c_str(), flags, 0666);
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
McjObj* rt_RAF_getChannel(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->channel) raf->channel = mcj_alloc<McjFileChannelObj>(raf->sfd);
    return raf->channel;
}
int64_t rt_RAF_length(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    struct stat st{};
    if (::fstat(raf->sfd->fd, &st) != 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(st.st_size);
}
int64_t rt_RAF_getFilePointer(McjObj* self) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    off_t pos = ::lseek(raf->sfd->fd, 0, SEEK_CUR);
    if (pos < 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(pos);
}
void rt_RAF_seek(McjObj* self, int64_t pos) {
    if (pos < 0) mcj_throw_ioe("Negative seek offset");
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    if (::lseek(raf->sfd->fd, static_cast<off_t>(pos), SEEK_SET) < 0) mcj_throw_ioe(std::strerror(errno));
}
void rt_RAF_setLength(McjObj* self, int64_t new_len) {
    if (new_len < 0) mcj_throw_ioe("Negative length");
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    if (::ftruncate(raf->sfd->fd, static_cast<off_t>(new_len)) != 0) mcj_throw_ioe(std::strerror(errno));
    off_t cur = ::lseek(raf->sfd->fd, 0, SEEK_CUR);
    if (cur > static_cast<off_t>(new_len)) ::lseek(raf->sfd->fd, static_cast<off_t>(new_len), SEEK_SET);
}
int32_t rt_RAF_read_BII(McjObj* self, McjObj* buf_obj, int32_t off, int32_t len) {
    auto* raf = static_cast<McjRandomAccessFileObj*>(mcj_check_null(self));
    auto* arr = static_cast<McjByteArray*>(mcj_check_null(buf_obj));
    if (off < 0 || len < 0 || off > arr->length - len) mcj_throw_ioobe();
    if (len == 0) return 0;
    if (!raf->sfd || raf->sfd->fd < 0) mcj_throw_ioe("Stream Closed");
    ssize_t r = ::read(raf->sfd->fd, arr->elems.data() + off, static_cast<size_t>(len));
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
    ssize_t r = ::read(raf->sfd->fd, &b, 1);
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
        ssize_t w = ::write(raf->sfd->fd, arr->elems.data() + off + done, static_cast<size_t>(len - done));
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
    if (::write(raf->sfd->fd, &v, 1) != 1) mcj_throw_ioe(std::strerror(errno));
}
void rt_RAF_close(McjObj* self) { mcj_check_null(self)->j_close(); }

int64_t rt_FileChannel_size(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    struct stat st{};
    if (::fstat(fc->sfd->fd, &st) != 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(st.st_size);
}
int64_t rt_FileChannel_position(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    off_t p = ::lseek(fc->sfd->fd, 0, SEEK_CUR);
    if (p < 0) mcj_throw_ioe(std::strerror(errno));
    return static_cast<int64_t>(p);
}
McjObj* rt_FileChannel_position_J(McjObj* self, int64_t pos) {
    if (pos < 0) mcj_throw_iae("Negative position");
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    if (::lseek(fc->sfd->fd, static_cast<off_t>(pos), SEEK_SET) < 0) mcj_throw_ioe(std::strerror(errno));
    return fc;
}
int32_t rt_FileChannel_read_BB(McjObj* self, McjObj* bb_obj) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    if (bb->read_only) mcj_throw(mcj_alloc<McjThrowable>(&MCJ_CLS_java_nio_ReadOnlyBufferException));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    int32_t rem = bb->lim - bb->pos;
    if (rem <= 0) return 0;
    std::lock_guard<std::mutex> lk(fc->sfd->mu);
    ssize_t r = ::read(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem));
    if (r < 0) mcj_throw_ioe(std::strerror(errno));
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
    ssize_t r = ::pread(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem), static_cast<off_t>(pos));
    if (r < 0) mcj_throw_ioe(std::strerror(errno));
    if (r == 0) return -1;
    bb->pos += static_cast<int32_t>(r);
    return static_cast<int32_t>(r);
}
int32_t rt_FileChannel_write_BB(McjObj* self, McjObj* bb_obj) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
    auto* bb = static_cast<McjByteBufferObj*>(mcj_check_null(bb_obj));
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    int32_t rem = bb->lim - bb->pos;
    if (rem <= 0) return 0;
    std::lock_guard<std::mutex> lk(fc->sfd->mu);
    ssize_t w = ::write(fc->sfd->fd, bb->data() + bb->pos, static_cast<size_t>(rem));
    if (w < 0) mcj_throw_ioe(std::strerror(errno));
    bb->pos += static_cast<int32_t>(w);
    return static_cast<int32_t>(w);
}
void rt_FileChannel_close(McjObj* self) { mcj_check_null(self)->j_close(); }
int32_t rt_FileChannel_isOpen(McjObj* self) {
    auto* fc = static_cast<McjFileChannelObj*>(mcj_check_null(self));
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

McjObj* rt_URL_openStream(McjObj* self) {
    auto* u = static_cast<McjUrlObj*>(mcj_check_null(self));
    if (!u->resource_path.empty()) {
        if (McjObj* is = rt_ClassLoader_getSystemResourceAsStream(mcj_str_from_utf8(u->resource_path))) return is;
    }
    if (u->spec.rfind("file://", 0) == 0) {
        McjObj* fis = mcj_new_FileInputStream();
        rt_FIS_init_S(fis, mcj_str_from_utf8(u->spec.substr(7)));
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
McjObj* mcj_new_ObjectOutputStream() {
    return mcj_alloc<McjDataOutputStream>(&MCJ_CLS_java_io_ObjectOutputStream);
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

struct McjFileSystemObj : McjObj {
    std::string root;
    explicit McjFileSystemObj(std::string r = "") : McjObj(&MCJ_CLS_java_nio_file_FileSystem), root(std::move(r)) {}
    void j_close() override {}
};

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

McjObj* rt_URI_create(McjObj* s) {
    return mcj_alloc<McjUriObj>(static_cast<McjString*>(mcj_check_null(s))->to_utf8());
}
McjObj* rt_URI_toURL(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    return mcj_alloc<McjUrlObj>(u->spec, "");
}
McjObj* rt_URI_getPath(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    if (u->spec.rfind("file://", 0) == 0) return mcj_str_from_utf8(u->spec.substr(7));
    return mcj_str_from_utf8(u->spec);
}
McjObj* rt_URI_getScheme(McjObj* self) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(self));
    size_t c = u->spec.find(':');
    return c == std::string::npos ? nullptr : mcj_str_from_utf8(u->spec.substr(0, c));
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

McjObj* rt_FileSystems_newFileSystem_3(McjObj* uri_obj, McjObj* /*env*/, McjObj* /*cl*/) {
    auto* u = static_cast<McjUriObj*>(mcj_check_null(uri_obj));
    std::string r = u->spec;
    if (r.rfind("file://", 0) == 0) r = r.substr(7);
    return mcj_alloc<McjFileSystemObj>(r);
}
McjObj* rt_FileSystem_getPath(McjObj* self, McjObj* first, McjObj* more) {
    auto* fs_obj = static_cast<McjFileSystemObj*>(mcj_check_null(self));
    std::string p = static_cast<McjString*>(mcj_check_null(first))->to_utf8();
    if (more) {
        auto* arr = static_cast<McjObjArray*>(more);
        for (size_t i = 0; i < arr->elems.size(); ++i) {
            if (arr->elems[i]) {
                std::string part = static_cast<McjString*>(arr->elems[i])->to_utf8();
                if (!p.empty() && p.back() != '/' && !part.empty() && part[0] != '/') p.push_back('/');
                p += part;
            }
        }
    }
    if (!fs_obj->root.empty() && !p.empty() && p[0] != '/') p = fs_obj->root + "/" + p;
    return mcj_alloc<McjPathObj>(p);
}
void rt_FileSystem_close(McjObj* self) { mcj_check_null(self); }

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
    if (!r && !w) r = true;
    int flags = (r && w) ? O_RDWR : (w ? O_WRONLY : O_RDONLY);
    if (ap) flags |= O_APPEND;
    if (tr) flags |= O_TRUNC;
    if (cr) flags |= O_CREAT;
    if (cn) flags |= (O_CREAT | O_EXCL);
    int fd = ::open(p->path.c_str(), flags, 0644);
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
    if (pos < 0 || size < 0 || size > INT32_MAX) mcj_throw_iae("Invalid map range");
    if (!fc->sfd || fc->sfd->fd < 0) mcj_throw_ioe("Channel closed");
    auto* arr = static_cast<McjByteArray*>(mcj_new_prim_array(8, static_cast<int32_t>(size)));
    size_t got = 0;
    while (got < static_cast<size_t>(size)) {
        ssize_t r = ::pread(fc->sfd->fd, arr->elems.data() + got, static_cast<size_t>(size) - got,
                            static_cast<off_t>(pos + static_cast<int64_t>(got)));
        if (r < 0) mcj_throw_ioe(std::strerror(errno));
        if (r == 0) break;
        got += static_cast<size_t>(r);
    }
    auto* bb = mcj_alloc<McjByteBufferObj>(arr, 0, static_cast<int32_t>(size), true);
    bb->klass = &MCJ_CLS_java_nio_MappedByteBuffer;
    if (mode == mcj_map_mode(0)) bb->read_only = true;
    return bb;
}

McjObj* rt_Files_newInputStream(McjObj* path_obj, McjObj* /*opts*/) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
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
    std::error_code ec;
    McjObj* list = mcj_new_ArrayList();
    for (const auto& e : fs::directory_iterator(p->path, ec)) {
        rt_Collection_add(list, mcj_alloc<McjPathObj>(e.path().string()));
    }
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_rt_internal::make_stream_from_list(list);
}
McjObj* rt_Files_walk(McjObj* path_obj, McjObj* /*opts*/) {
    auto* p = static_cast<McjPathObj*>(mcj_check_null(path_obj));
    std::error_code ec;
    McjObj* list = mcj_new_ArrayList();
    rt_Collection_add(list, mcj_alloc<McjPathObj>(p->path));
    if (fs::is_directory(p->path, ec)) {
        for (const auto& e : fs::recursive_directory_iterator(p->path, ec)) {
            rt_Collection_add(list, mcj_alloc<McjPathObj>(e.path().string()));
        }
    }
    if (ec) mcj_throw_ioe(ec.message().c_str());
    return mcj_rt_internal::make_stream_from_list(list);
}
McjObj* rt_Path_relativize(McjObj* self, McjObj* other) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    auto* b = static_cast<McjPathObj*>(mcj_check_null(other));
    std::error_code ec;
    fs::path rel = fs::relative(b->path, a->path, ec);
    return mcj_alloc<McjPathObj>(ec ? b->path : rel.string());
}
int32_t rt_Path_startsWith_S(McjObj* self, McjObj* other_s) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
    std::string b = static_cast<McjString*>(mcj_check_null(other_s))->to_utf8();
    if (a->path == b) return 1;
    if (b.empty() || a->path.size() <= b.size()) return 0;
    if (a->path.compare(0, b.size(), b) != 0) return 0;
    return (b.back() == '/' || a->path[b.size()] == '/') ? 1 : 0;
}
McjObj* rt_Path_toUri(McjObj* self) {
    auto* a = static_cast<McjPathObj*>(mcj_check_null(self));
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
