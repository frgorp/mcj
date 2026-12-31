#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mcj {

struct ZipEntry {
    std::string name;
    uint16_t method = 0; // 0 = stored, 8 = deflated
    uint64_t compressed_size = 0;
    uint64_t uncompressed_size = 0;
    uint64_t local_header_offset = 0;

    bool is_directory() const { return !name.empty() && name.back() == '/'; }
};

class ZipArchive {
public:
    bool open_file(const std::string& path);
    bool open_memory(std::vector<uint8_t> data);

    const std::vector<ZipEntry>& entries() const { return entries_; }
    const std::vector<uint8_t>& bytes() const { return buf_; }
    bool extract_entry(const ZipEntry& e, std::vector<uint8_t>& out) const;
    bool extract_by_name(const std::string& name, std::vector<uint8_t>& out) const;

private:
    bool parse_directory();
    std::vector<uint8_t> buf_;
    size_t zip_base_offset_ = 0; // 4 for .jmod ("JM\x01\x00"), 0 for standard zip/jar/aar
    std::vector<ZipEntry> entries_;
};

} // namespace mcj
