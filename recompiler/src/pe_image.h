#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace bp {

struct PESection {
    std::string name;
    uint32_t va;            // Absolute virtual address (ImageBase + RVA)
    uint32_t virtual_size;
    uint32_t raw_offset;
    uint32_t raw_size;
    uint32_t characteristics;

    bool is_exec() const { return (characteristics & 0x20000000u) != 0; }
    bool is_read() const { return (characteristics & 0x40000000u) != 0; }
    bool is_write() const { return (characteristics & 0x80000000u) != 0; }
    bool contains_va(uint32_t addr) const {
        return addr >= va && addr < va + std::max(virtual_size, raw_size);
    }
};

struct ImportEntry {
    uint32_t iat_va;
    std::string dll_name;
    std::string func_name;  // For ordinals: "Ordinal_<N>"
    uint16_t ordinal = 0;
    bool is_ordinal = false;
    uint32_t thunk_id = 0;  // Synthetic VA: 0xFE000000 + index
};

struct ExportEntry {
    uint32_t va;
    std::string name;
    uint16_t ordinal = 0;
};

class PEImage {
public:
    bool load(const std::string& path);

    uint32_t image_base() const { return image_base_; }
    uint32_t size_of_image() const { return size_of_image_; }
    uint32_t entry_point_va() const { return entry_point_va_; }
    uint32_t text_start() const { return text_start_; }
    uint32_t text_end() const { return text_end_; }

    const std::vector<PESection>& sections() const { return sections_; }
    const std::vector<ImportEntry>& imports() const { return imports_; }
    const std::unordered_map<uint32_t, ImportEntry>& iat_map() const { return iat_map_; }
    const std::vector<ExportEntry>& exports() const { return exports_; }
    const std::unordered_map<uint32_t, std::string>& export_names() const { return export_names_; }

    bool is_in_text(uint32_t va) const { return va >= text_start_ && va < text_end_; }
    bool is_valid_va(uint32_t va) const;
    bool is_iat_va(uint32_t va) const { return iat_map_.find(va) != iat_map_.end(); }
    bool is_in_pe_metadata(uint32_t va) const;

    const uint8_t* ptr_at_va(uint32_t va, size_t* avail_out = nullptr) const;
    bool read_u8(uint32_t va, uint8_t& out) const;
    bool read_u16(uint32_t va, uint16_t& out) const;
    bool read_u32(uint32_t va, uint32_t& out) const;

    // Inject additional static x86 code (e.g. AEMS audio modules) into the virtual image for lifting
    void inject_code(uint32_t va, const std::vector<uint8_t>& bytes) {
        if (va < image_base_) return;
        uint32_t rva = va - image_base_;
        uint32_t end = rva + static_cast<uint32_t>(bytes.size());
        if (end > size_of_image_) {
            size_of_image_ = (end + 0xFFFu) & ~0xFFFu;
            image_.resize(size_of_image_, 0);
        }
        std::memcpy(image_.data() + rva, bytes.data(), bytes.size());
    }

private:
    bool rva_to_offset(uint32_t rva, uint32_t& out_off) const;
    std::string read_cstr_offset(uint32_t off) const;

    std::vector<uint8_t> raw_;
    std::vector<uint8_t> image_;  // Flat virtual image [0 .. size_of_image_)
    uint32_t image_base_ = 0;
    uint32_t size_of_image_ = 0;
    uint32_t entry_point_va_ = 0;
    uint32_t text_start_ = 0;
    uint32_t text_end_ = 0;

    std::vector<PESection> sections_;
    std::vector<ImportEntry> imports_;
    std::unordered_map<uint32_t, ImportEntry> iat_map_;
    std::vector<ExportEntry> exports_;
    std::unordered_map<uint32_t, std::string> export_names_;
    std::vector<std::pair<uint32_t, uint32_t>> pe_metadata_ranges_;
};

}  // namespace bp
