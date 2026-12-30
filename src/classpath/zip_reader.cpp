#include "classpath/zip_reader.h"
#include "common/util.h"
#include <cstring>
#include <zlib.h>

namespace mcj {

static inline uint16_t rd16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

static inline uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool ZipArchive::open_file(const std::string& path) {
    if (!read_file_bytes(path, buf_)) return false;
    return parse_directory();
}

bool ZipArchive::open_memory(std::vector<uint8_t> data) {
    buf_ = std::move(data);
    return parse_directory();
}

bool ZipArchive::parse_directory() {
    entries_.clear();
    zip_base_offset_ = 0;
    if (buf_.size() < 22) return false;

    // JMOD header check: "JM\x01\x00"
    if (buf_.size() > 26 && buf_[0] == 'J' && buf_[1] == 'M' && buf_[2] == 1 && buf_[3] == 0) {
        zip_base_offset_ = 4;
    }

    // Locate End of Central Directory (0x06054b50)
    size_t max_search = std::min<size_t>(buf_.size(), 65557);
    size_t eocd = std::string::npos;
    for (size_t i = buf_.size() - 22; ; --i) {
        if (rd32(buf_.data() + i) == 0x06054b50U) {
            eocd = i;
            break;
        }
        if (i == 0 || buf_.size() - i >= max_search) break;
    }
    if (eocd == std::string::npos) return false;

    uint16_t total_entries = rd16(buf_.data() + eocd + 10);
    uint32_t cd_size = rd32(buf_.data() + eocd + 12);
    uint32_t cd_offset = rd32(buf_.data() + eocd + 16);

    size_t pos = zip_base_offset_ + cd_offset;
    if (pos + cd_size > buf_.size()) {
        // Fallback: maybe cd_offset is already absolute from file start
        pos = cd_offset;
        zip_base_offset_ = 0;
        if (pos + cd_size > buf_.size()) return false;
    }

    entries_.reserve(total_entries);
    size_t end_pos = pos + cd_size;
    while (pos + 46 <= end_pos) {
        if (rd32(buf_.data() + pos) != 0x02014b50U) break;
        ZipEntry e;
        e.method = rd16(buf_.data() + pos + 10);
        e.compressed_size = rd32(buf_.data() + pos + 20);
        e.uncompressed_size = rd32(buf_.data() + pos + 24);
        uint16_t name_len = rd16(buf_.data() + pos + 28);
        uint16_t extra_len = rd16(buf_.data() + pos + 30);
        uint16_t comment_len = rd16(buf_.data() + pos + 32);
        e.local_header_offset = rd32(buf_.data() + pos + 42);
        if (pos + 46 + name_len > end_pos) break;
        e.name.assign(reinterpret_cast<const char*>(buf_.data() + pos + 46), name_len);
        entries_.push_back(std::move(e));
        pos += 46 + name_len + extra_len + comment_len;
    }
    return true;
}

bool ZipArchive::extract_entry(const ZipEntry& e, std::vector<uint8_t>& out) const {
    size_t lho = zip_base_offset_ + e.local_header_offset;
    if (lho + 30 > buf_.size()) return false;
    if (rd32(buf_.data() + lho) != 0x04034b50U) return false;
    uint16_t name_len = rd16(buf_.data() + lho + 26);
    uint16_t extra_len = rd16(buf_.data() + lho + 28);
    size_t data_off = lho + 30 + name_len + extra_len;
    if (data_off + e.compressed_size > buf_.size()) return false;

    if (e.method == 0) {
        out.resize(e.uncompressed_size);
        if (e.uncompressed_size > 0) {
            std::memcpy(out.data(), buf_.data() + data_off, e.uncompressed_size);
        }
        return true;
    } else if (e.method == 8) {
        out.resize(e.uncompressed_size);
        if (e.uncompressed_size == 0) return true;
        z_stream zs{};
        zs.next_in = const_cast<Bytef*>(buf_.data() + data_off);
        zs.avail_in = e.compressed_size;
        zs.next_out = out.data();
        zs.avail_out = e.uncompressed_size;
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
        int ret = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        return (ret == Z_STREAM_END || ret == Z_OK);
    }
    return false;
}

bool ZipArchive::extract_by_name(const std::string& name, std::vector<uint8_t>& out) const {
    for (const auto& e : entries_) {
        if (e.name == name) return extract_entry(e, out);
    }
    return false;
}

} // namespace mcj
