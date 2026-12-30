#include "classpath/zip_reader.h"
#include "common/util.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <zlib.h>

namespace mcj {

static inline uint16_t rd16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

static inline uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static inline uint64_t rd64(const uint8_t* p) {
    return uint64_t(rd32(p)) | (uint64_t(rd32(p + 4)) << 32);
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

    // JMOD header hint: "JM\x01\x00"
    if (buf_.size() > 26 && buf_[0] == 'J' && buf_[1] == 'M' && buf_[2] == 1 && buf_[3] == 0) {
        zip_base_offset_ = 4;
    }

    // Locate End of Central Directory (0x06054b50), verifying comment length reaches EOF.
    size_t max_search = std::min<size_t>(buf_.size(), 65557);
    size_t eocd = std::string::npos;
    size_t fallback_eocd = std::string::npos;
    for (size_t i = buf_.size() - 22; ; --i) {
        if (rd32(buf_.data() + i) == 0x06054b50U) {
            uint16_t comment_len = rd16(buf_.data() + i + 20);
            if (i + 22 + size_t(comment_len) == buf_.size()) {
                eocd = i;
                break;
            }
            if (fallback_eocd == std::string::npos) fallback_eocd = i;
        }
        if (i == 0 || buf_.size() - i >= max_search) break;
    }
    if (eocd == std::string::npos) eocd = fallback_eocd;
    if (eocd == std::string::npos) return false;

    uint64_t total_entries = rd16(buf_.data() + eocd + 10);
    uint64_t cd_size = rd32(buf_.data() + eocd + 12);
    uint64_t cd_offset = rd32(buf_.data() + eocd + 16);

    // Optional ZIP64 End of Central Directory Locator (0x07064b50) immediately before EOCD
    bool has_zip64_eocd = false;
    size_t zip64_eocd_pos = 0;
    if (eocd >= 20 && rd32(buf_.data() + eocd - 20) == 0x07064b50U) {
        uint64_t rel_z64 = rd64(buf_.data() + eocd - 12);
        auto try_z64 = [&](size_t cand) -> bool {
            if (cand + 56 <= buf_.size() && rd32(buf_.data() + cand) == 0x06064b50U) {
                has_zip64_eocd = true;
                zip64_eocd_pos = cand;
                if (total_entries == 0xFFFFU) total_entries = rd64(buf_.data() + cand + 32);
                if (cd_size == 0xFFFFFFFFU) cd_size = rd64(buf_.data() + cand + 40);
                if (cd_offset == 0xFFFFFFFFU) cd_offset = rd64(buf_.data() + cand + 48);
                return true;
            }
            return false;
        };
        if (rel_z64 <= buf_.size() - zip_base_offset_) {
            if (!try_z64(size_t(zip_base_offset_ + rel_z64)) && rel_z64 <= buf_.size()) {
                try_z64(size_t(rel_z64));
            }
        }
    }

    // Locate Central Directory and resolve zip_base_offset_ (handles JMOD and self-extracting JAR preambles)
    auto valid_cd = [&](size_t p) -> bool {
        if (cd_size > buf_.size() || p > buf_.size() - cd_size) return false;
        if (cd_size == 0) return true;
        return p + 4 <= buf_.size() && rd32(buf_.data() + p) == 0x02014b50U;
    };

    size_t pos = std::string::npos;
    if (cd_offset <= buf_.size() - zip_base_offset_ && valid_cd(size_t(zip_base_offset_ + cd_offset))) {
        pos = size_t(zip_base_offset_ + cd_offset);
    } else {
        // Compute CD start directly before ZIP64 EOCD or EOCD (works for arbitrary prepended preambles)
        size_t cd_end_ref = has_zip64_eocd ? zip64_eocd_pos : eocd;
        if (cd_size <= cd_end_ref) {
            size_t cand = size_t(cd_end_ref - cd_size);
            if (valid_cd(cand)) {
                pos = cand;
                zip_base_offset_ = (cand >= cd_offset) ? size_t(cand - cd_offset) : 0;
            }
        }
        if (pos == std::string::npos && cd_offset <= buf_.size() && valid_cd(size_t(cd_offset))) {
            pos = size_t(cd_offset);
            zip_base_offset_ = 0;
        }
    }
    if (pos == std::string::npos) return false;

    if (total_entries < 1000000) entries_.reserve(size_t(total_entries));
    size_t end_pos = pos + size_t(cd_size);
    while (pos + 46 <= end_pos) {
        if (rd32(buf_.data() + pos) != 0x02014b50U) break;
        ZipEntry e;
        e.method = rd16(buf_.data() + pos + 10);
        uint32_t csize32 = rd32(buf_.data() + pos + 20);
        uint32_t usize32 = rd32(buf_.data() + pos + 24);
        uint16_t name_len = rd16(buf_.data() + pos + 28);
        uint16_t extra_len = rd16(buf_.data() + pos + 30);
        uint16_t comment_len = rd16(buf_.data() + pos + 32);
        uint32_t lho32 = rd32(buf_.data() + pos + 42);

        e.compressed_size = csize32;
        e.uncompressed_size = usize32;
        e.local_header_offset = lho32;

        size_t record_len = 46 + size_t(name_len) + size_t(extra_len) + size_t(comment_len);
        if (record_len > end_pos - pos) break;
        e.name.assign(reinterpret_cast<const char*>(buf_.data() + pos + 46), name_len);

        // Parse ZIP64 Extended Information Extra Field (0x0001) when any 32-bit field is saturated
        if (usize32 == 0xFFFFFFFFU || csize32 == 0xFFFFFFFFU || lho32 == 0xFFFFFFFFU) {
            size_t ep = pos + 46 + name_len;
            size_t eend = ep + extra_len;
            while (ep + 4 <= eend) {
                uint16_t hdr_id = rd16(buf_.data() + ep);
                uint16_t data_sz = rd16(buf_.data() + ep + 2);
                ep += 4;
                if (data_sz > eend - ep) break;
                if (hdr_id == 0x0001U) {
                    size_t fpos = ep;
                    size_t fend = ep + data_sz;
                    if (usize32 == 0xFFFFFFFFU && fpos + 8 <= fend) {
                        e.uncompressed_size = rd64(buf_.data() + fpos);
                        fpos += 8;
                    }
                    if (csize32 == 0xFFFFFFFFU && fpos + 8 <= fend) {
                        e.compressed_size = rd64(buf_.data() + fpos);
                        fpos += 8;
                    }
                    if (lho32 == 0xFFFFFFFFU && fpos + 8 <= fend) {
                        e.local_header_offset = rd64(buf_.data() + fpos);
                        fpos += 8;
                    }
                    break;
                }
                ep += data_sz;
            }
        }

        entries_.push_back(std::move(e));
        pos += record_len;
    }
    return true;
}

bool ZipArchive::extract_entry(const ZipEntry& e, std::vector<uint8_t>& out) const {
    if (e.local_header_offset > buf_.size() || zip_base_offset_ > buf_.size() - e.local_header_offset) {
        return false;
    }
    size_t lho = zip_base_offset_ + size_t(e.local_header_offset);
    if (lho + 30 > buf_.size()) return false;
    if (rd32(buf_.data() + lho) != 0x04034b50U) return false;
    uint16_t name_len = rd16(buf_.data() + lho + 26);
    uint16_t extra_len = rd16(buf_.data() + lho + 28);
    size_t hdr_total = 30 + size_t(name_len) + size_t(extra_len);
    if (hdr_total > buf_.size() - lho) return false;
    size_t data_off = lho + hdr_total;
    if (e.compressed_size > buf_.size() - data_off) return false;

    if (e.method == 0) {
        if (e.uncompressed_size > buf_.size() - data_off) return false;
        out.resize(size_t(e.uncompressed_size));
        if (e.uncompressed_size > 0) {
            std::memcpy(out.data(), buf_.data() + data_off, size_t(e.uncompressed_size));
        }
        return true;
    } else if (e.method == 8) {
        if (e.uncompressed_size == 0) {
            out.clear();
            if (e.compressed_size == 0) return false;
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            constexpr uint64_t MAX_CHUNK = std::numeric_limits<uInt>::max();
            uint8_t dummy = 0;
            uint64_t in_rem = e.compressed_size;
            const uint8_t* in_ptr = buf_.data() + data_off;
            int ret = Z_OK;
            while (ret == Z_OK) {
                if (zs.avail_in == 0 && in_rem > 0) {
                    uInt chunk = static_cast<uInt>(std::min(in_rem, MAX_CHUNK));
                    zs.next_in = const_cast<Bytef*>(in_ptr);
                    zs.avail_in = chunk;
                    in_ptr += chunk;
                    in_rem -= chunk;
                }
                zs.next_out = &dummy;
                zs.avail_out = 1;
                ret = inflate(&zs, in_rem == 0 ? Z_FINISH : Z_NO_FLUSH);
                if (zs.avail_out == 0) {
                    ret = Z_DATA_ERROR;
                    break;
                }
            }
            inflateEnd(&zs);
            return ret == Z_STREAM_END;
        }

        // Guard against corrupt ZIPs claiming absurd uncompressed sizes (RFC 1951 max ratio ~1032:1)
        constexpr uint64_t kMaxEntrySize = 1ULL << 30; // 1 GiB
        constexpr uint64_t kMaxDeflateRatio = 1032ULL;
        if (e.compressed_size == 0 || e.uncompressed_size > kMaxEntrySize) return false;
        if (e.uncompressed_size > 1024ULL &&
            (e.uncompressed_size - 1024ULL) / kMaxDeflateRatio > e.compressed_size) {
            return false;
        }

        out.resize(size_t(e.uncompressed_size));
        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            out.clear();
            return false;
        }

        constexpr uint64_t MAX_CHUNK = std::numeric_limits<uInt>::max();
        uint64_t in_rem = e.compressed_size;
        uint64_t out_rem = e.uncompressed_size;
        uint64_t total_out = 0;
        const uint8_t* in_ptr = buf_.data() + data_off;
        uint8_t* out_ptr = out.data();
        int ret = Z_OK;

        while (ret == Z_OK) {
            if (zs.avail_in == 0 && in_rem > 0) {
                uInt chunk = static_cast<uInt>(std::min(in_rem, MAX_CHUNK));
                zs.next_in = const_cast<Bytef*>(in_ptr);
                zs.avail_in = chunk;
                in_ptr += chunk;
                in_rem -= chunk;
            }
            if (zs.avail_out == 0 && out_rem > 0) {
                uInt chunk = static_cast<uInt>(std::min(out_rem, MAX_CHUNK));
                zs.next_out = out_ptr;
                zs.avail_out = chunk;
                out_ptr += chunk;
                out_rem -= chunk;
            }
            uInt prev_out = zs.avail_out;
            int flush = (in_rem == 0 && out_rem == 0) ? Z_FINISH : Z_NO_FLUSH;
            ret = inflate(&zs, flush);
            total_out += (prev_out - zs.avail_out);
            if (ret == Z_STREAM_END) break;
        }
        inflateEnd(&zs);
        if (ret != Z_STREAM_END || total_out != e.uncompressed_size) {
            out.clear();
            return false;
        }
        return true;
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
