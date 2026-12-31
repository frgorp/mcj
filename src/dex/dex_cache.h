#pragma once

// Local app DEX cache. One immutable index snapshot references an append-only
// record file. Data added before an interrupted index rename is unreachable;
// compaction replaces the record file first, so old offsets must pass CRCs.
#include "common/util.h"
#include "dex/dex_record.h"
#include <cstdio>
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <zlib.h>

namespace mcj::dex_cache {
using Bytes = std::span<const uint8_t>;
using Buffer = std::vector<uint8_t>;
inline uint32_t checksum(Bytes bytes) {
    return ::crc32_z(0, bytes.data(), bytes.size());
}
struct Record {
    uint64_t hash, offset;
    uint32_t input_size, size, crc, methods;
};
static_assert(sizeof(Record) == 32);
struct Entry {
    Record record{};
    Bytes old;
    Buffer replacement;
    size_t position = SIZE_MAX;
    size_t method_start = 0;
};

class Cache {
    static constexpr char magic[] = "MCJDEX\0\1";
    static constexpr uint32_t version = kDexRecordVersion;
    std::string index_path, data_path;
    int lock = -1;
    Bytes mapped;
    std::unordered_map<std::string, Entry> entries;

    bool read_index(Buffer& dex, std::vector<uint32_t>& offsets) {
        Buffer buf;
        if (!read_file_bytes(index_path, buf) || buf.size() < 28) return false;
        Bytes data(buf);
        uint32_t crc;
        std::memcpy(&crc, data.data() + data.size() - 4, 4);
        data = data.first(data.size() - 4);
        if (std::memcmp(data.data(), magic, 8) || checksum(data) != crc) return false;
        data = data.subspan(8);
        auto get = [&](auto& value) {
            if (sizeof value > data.size()) return false;
            std::memcpy(&value, data.data(), sizeof value);
            data = data.subspan(sizeof value);
            return true;
        };
        uint32_t format, count, code_count, dex_size;
        if (!get(format) || format != version || !get(count) || !get(code_count) || !get(dex_size) ||
            count > data.size() / sizeof(Record)) return false;
        int fd = open(data_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st{};
        if (fstat(fd, &st) == 0 && st.st_size > 0 && S_ISREG(st.st_mode)) {
            void* p = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p != MAP_FAILED) mapped = Bytes(static_cast<const uint8_t*>(p), st.st_size);
        }
        close(fd);
        entries.reserve(count);
        size_t methods = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t len;
            Record rec;
            if (!get(rec) || !get(len) || len > data.size() || !rec.size || rec.offset > mapped.size() ||
                rec.size > mapped.size() - rec.offset) return false;
            std::string key(reinterpret_cast<const char*>(data.data()), len);
            data = data.subspan(len);
            auto& e = entries[std::move(key)];
            e.record = rec;
            e.position = i;
            e.method_start = methods;
            e.old = mapped.subspan(rec.offset, rec.size);
            methods += rec.methods;
        }
        if (entries.size() != count || data.size() != size_t(code_count) * 4 + dex_size ||
            (dex_size && (dex_size < 112 || methods != code_count))) return false;
        offsets.resize(code_count);
        if (code_count) std::memcpy(offsets.data(), data.data(), code_count * 4);
        dex.assign(data.end() - dex_size, data.end());
        return true;
    }

    // Either append new records to an existing data file or atomically publish
    // a complete replacement. Cache errors never prevent emitting a valid DEX.
    static bool write(const std::string& path, bool append, auto emit) {
        std::string temp = path + ".tmp.XXXXXX";
        int fd = append ? open(path.c_str(), O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC)
                        : mkstemp(temp.data());
        if (fd < 0) return false;
        FILE* fp = fdopen(fd, append ? "ab" : "wb");
        bool ok = fp && emit([&](Bytes b) {
            return b.empty() || std::fwrite(b.data(), 1, b.size(), fp) == b.size();
        });
        if (fp ? std::fclose(fp) : close(fd)) ok = false;
        if (!append) {
            if (ok && std::rename(temp.c_str(), path.c_str()) == 0) return true;
            unlink(temp.c_str());
            return false;
        }
        return ok;
    }
public:
    Cache(const std::string& dir, Buffer& dex, std::vector<uint32_t>& offsets) {
        dex.clear();
        if (dir.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) return;
        lock = open(dir.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (lock < 0) return;
        if (flock(lock, LOCK_EX | LOCK_NB)) { close(lock); lock = -1; return; }
        index_path = dir + "/index.bin";
        data_path = dir + "/records.bin";
        if (!read_index(dex, offsets)) entries.clear();
    }
    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;
    ~Cache() {
        if (!mapped.empty()) munmap(const_cast<uint8_t*>(mapped.data()), mapped.size());
        if (lock >= 0) close(lock);
    }
    bool enabled() const { return lock >= 0; }
    size_t count() const { return entries.size(); }
    Entry lookup(const std::string& name) const {
        auto i = entries.find(name);
        if (i == entries.end() || checksum(i->second.old) != i->second.record.crc) return {};
        return i->second;
    }
    void publish(const auto& files, std::vector<Entry>& next, Bytes dex,
                 const std::vector<uint32_t>& offsets) const {
        if (!enabled()) return;
        size_t live = 0, added = 0;
        for (const auto& e : next) {
            if (!e.record.size || (e.replacement.empty() && e.old.empty())) return;
            live += e.record.size;
            added += e.replacement.size();
        }
        bool compact = entries.empty() || mapped.size() + added > live + (live / 2) + (1u << 20);
        if (compact || added) {
            size_t pos = compact ? 0 : mapped.size();
            if (!write(data_path, !compact, [&](auto put) {
                for (auto& e : next) {
                    if (!compact && e.replacement.empty()) continue;
                    e.record.offset = pos;
                    Bytes bytes = e.replacement.empty() ? e.old : Bytes(e.replacement);
                    if (!put(bytes)) return false;
                    pos += bytes.size();
                }
                return true;
            })) return;
        }
        // The layout snapshot is usable only with exactly the same ordered
        // class set and unchanged symbolic references. Empty = IR cache only.
        Buffer index;
        index.reserve(24 + files.size() * 128 + offsets.size() * 4);
        auto append = [&](const void* p, size_t n) {
            if (!n) return;
            const auto* start = static_cast<const uint8_t*>(p);
            index.insert(index.end(), start, start + n);
        };
        auto u32 = [&](uint32_t v) { append(&v, 4); };
        append(magic, 8);
        u32(version);
        u32(next.size());
        u32(offsets.size());
        u32(dex.size());
        for (size_t i = 0; i < next.size(); ++i) {
            append(&next[i].record, sizeof(Record));
            const auto& key = files[i].relative_path;
            u32(key.size());
            append(key.data(), key.size());
        }
        append(offsets.data(), offsets.size() * 4);
        uint32_t crc = checksum(index);
        if (!dex.empty()) crc = ::crc32_z(crc, dex.data(), dex.size());
        write(index_path, false, [&](auto put) {
            return put(index) && put(dex) && put(Bytes(reinterpret_cast<uint8_t*>(&crc), 4));
        });
    }
};
} // namespace mcj::dex_cache
