#include "pe_image.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>

namespace bp {

namespace {
uint16_t rd16(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint16_t>(b[o] | (b[o + 1] << 8));
}
uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint32_t>(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24));
}
}  // namespace

bool PEImage::rva_to_offset(uint32_t rva, uint32_t& out_off) const {
    for (const auto& s : sections_) {
        uint32_t sec_rva = s.va - image_base_;
        uint32_t span = std::max(s.virtual_size, s.raw_size);
        if (rva >= sec_rva && rva < sec_rva + span) {
            uint32_t delta = rva - sec_rva;
            if (delta < s.raw_size) {
                out_off = s.raw_offset + delta;
                return true;
            }
            return false;
        }
    }
    return false;
}

std::string PEImage::read_cstr_offset(uint32_t off) const {
    if (off >= raw_.size()) return {};
    size_t end = off;
    while (end < raw_.size() && raw_[end] != 0 && end - off < 512) ++end;
    return std::string(reinterpret_cast<const char*>(raw_.data() + off), end - off);
}

bool PEImage::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::cerr << "PEImage: failed to open " << path << "\n";
        return false;
    }
    raw_.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw_.size() < 0x100 || raw_[0] != 'M' || raw_[1] != 'Z') {
        std::cerr << "PEImage: invalid MZ header\n";
        return false;
    }

    uint32_t pe_off = rd32(raw_, 0x3C);
    if (pe_off + 24 >= raw_.size() || std::memcmp(&raw_[pe_off], "PE\0\0", 4) != 0) {
        std::cerr << "PEImage: invalid PE signature\n";
        return false;
    }

    uint32_t coff = pe_off + 4;
    uint16_t machine = rd16(raw_, coff);
    if (machine != 0x014C) {
        std::cerr << "PEImage: expected x86 (0x014C), got 0x" << std::hex << machine << std::dec << "\n";
        return false;
    }
    uint16_t nsect = rd16(raw_, coff + 2);
    uint16_t opt_sz = rd16(raw_, coff + 16);

    uint32_t opt = coff + 20;
    uint16_t opt_magic = rd16(raw_, opt);
    if (opt_magic != 0x010B) {
        std::cerr << "PEImage: expected PE32 (0x010B)\n";
        return false;
    }

    uint32_t entry_rva = rd32(raw_, opt + 16);
    image_base_ = rd32(raw_, opt + 28);
    size_of_image_ = rd32(raw_, opt + 56);
    uint32_t size_of_headers = rd32(raw_, opt + 60);
    uint32_t num_dd = std::min<uint32_t>(rd32(raw_, opt + 92), 16);
    entry_point_va_ = image_base_ + entry_rva;

    uint32_t dd_off = opt + 96;
    uint32_t export_rva = (num_dd > 0) ? rd32(raw_, dd_off + 0) : 0;
    uint32_t import_rva = (num_dd > 1) ? rd32(raw_, dd_off + 8) : 0;

    // Record PE data directories that contain RVAs or metadata structures (not runtime code VAs)
    // so speculative pointer scans in .rdata/.data never misinterpret PE RVAs as .text addresses.
    pe_metadata_ranges_.clear();
    auto add_meta_range = [&](uint32_t va, uint32_t size) {
        if (size == 0) return;
        uint32_t end = (va <= UINT32_MAX - size) ? (va + size) : UINT32_MAX;
        pe_metadata_ranges_.emplace_back(va, end);
    };
    for (uint32_t dir_idx : {0u, 1u, 6u, 10u, 11u, 12u, 13u, 14u}) {
        if (dir_idx < num_dd) {
            uint32_t drva = rd32(raw_, dd_off + dir_idx * 8);
            uint32_t dsz = rd32(raw_, dd_off + dir_idx * 8 + 4);
            if (drva != 0 && dsz != 0) {
                add_meta_range(image_base_ + drva, dsz);
            }
        }
    }

    // Load sections
    uint32_t sect_off = opt + opt_sz;
    sections_.clear();
    image_.assign(size_of_image_, 0);
    if (size_of_headers <= raw_.size() && size_of_headers <= image_.size()) {
        std::memcpy(image_.data(), raw_.data(), size_of_headers);
    }

    for (uint16_t i = 0; i < nsect; ++i) {
        uint32_t s = sect_off + i * 40;
        char nm[9] = {};
        std::memcpy(nm, &raw_[s], 8);
        PESection sec;
        sec.name = nm;
        sec.virtual_size = rd32(raw_, s + 8);
        uint32_t sec_rva = rd32(raw_, s + 12);
        sec.va = image_base_ + sec_rva;
        sec.raw_size = rd32(raw_, s + 16);
        sec.raw_offset = rd32(raw_, s + 20);
        sec.characteristics = rd32(raw_, s + 36);
        sections_.push_back(sec);

        if (sec.raw_size > 0 && sec.raw_offset < raw_.size() && sec_rva < image_.size()) {
            size_t copy_len = std::min<size_t>({sec.raw_size, raw_.size() - sec.raw_offset, image_.size() - sec_rva});
            std::memcpy(image_.data() + sec_rva, raw_.data() + sec.raw_offset, copy_len);
        }

        if (sec.name == ".text") {
            text_start_ = sec.va;
            text_end_ = sec.va + std::min(sec.virtual_size, sec.raw_size);
        }
    }

    // Parse Imports
    if (import_rva != 0) {
        uint32_t imp_off = 0;
        if (rva_to_offset(import_rva, imp_off)) {
            uint32_t thunk_counter = 0;
            for (uint32_t idx = 0;; ++idx) {
                uint32_t desc = imp_off + idx * 20;
                if (desc + 20 > raw_.size()) break;
                uint32_t ilt_rva = rd32(raw_, desc + 0);
                uint32_t name_rva = rd32(raw_, desc + 12);
                uint32_t iat_rva = rd32(raw_, desc + 16);
                if (ilt_rva == 0 && name_rva == 0 && iat_rva == 0) break;

                uint32_t dll_off = 0;
                std::string dll_name = rva_to_offset(name_rva, dll_off) ? read_cstr_offset(dll_off) : "UNKNOWN.dll";

                uint32_t thunk_rva = ilt_rva ? ilt_rva : iat_rva;
                uint32_t thunk_off = 0;
                if (!rva_to_offset(thunk_rva, thunk_off)) continue;

                uint32_t slot = 0;
                for (;; ++slot) {
                    if (thunk_off + slot * 4 + 4 > raw_.size()) break;
                    uint32_t val = rd32(raw_, thunk_off + slot * 4);
                    if (val == 0) break;

                    ImportEntry ent;
                    ent.iat_va = image_base_ + iat_rva + slot * 4;
                    ent.dll_name = dll_name;
                    ent.thunk_id = 0xFE000000u + (thunk_counter++);
                    if (val & 0x80000000u) {
                        ent.is_ordinal = true;
                        ent.ordinal = static_cast<uint16_t>(val & 0xFFFFu);
                        ent.func_name = "Ordinal_" + std::to_string(ent.ordinal);
                    } else {
                        uint32_t hoff = 0;
                        if (rva_to_offset(val, hoff) && hoff + 2 < raw_.size()) {
                            ent.func_name = read_cstr_offset(hoff + 2);
                        }
                    }
                    imports_.push_back(ent);
                    iat_map_[ent.iat_va] = ent;
                }
                if (ilt_rva != 0) add_meta_range(image_base_ + ilt_rva, (slot + 1) * 4);
                if (iat_rva != 0) add_meta_range(image_base_ + iat_rva, (slot + 1) * 4);
            }
        }
    }

    // Parse Exports
    if (export_rva != 0) {
        uint32_t eo = 0;
        if (rva_to_offset(export_rva, eo) && eo + 40 <= raw_.size()) {
            uint32_t ord_base = rd32(raw_, eo + 16);
            uint32_t num_funcs = rd32(raw_, eo + 20);
            uint32_t num_names = rd32(raw_, eo + 24);
            uint32_t funcs_rva = rd32(raw_, eo + 28);
            uint32_t names_rva = rd32(raw_, eo + 32);
            uint32_t ords_rva = rd32(raw_, eo + 36);
            if (funcs_rva != 0) add_meta_range(image_base_ + funcs_rva, num_funcs * 4);
            if (names_rva != 0) add_meta_range(image_base_ + names_rva, num_names * 4);
            if (ords_rva != 0) add_meta_range(image_base_ + ords_rva, num_names * 2);

            uint32_t fo = 0, no = 0, oo = 0;
            if (rva_to_offset(funcs_rva, fo) && rva_to_offset(names_rva, no) && rva_to_offset(ords_rva, oo)) {
                for (uint32_t i = 0; i < num_names; ++i) {
                    uint32_t nrva = rd32(raw_, no + i * 4);
                    uint16_t ord_idx = rd16(raw_, oo + i * 2);
                    uint32_t frva = rd32(raw_, fo + ord_idx * 4);
                    uint32_t name_off = 0;
                    if (rva_to_offset(nrva, name_off)) {
                        ExportEntry ee;
                        ee.va = image_base_ + frva;
                        ee.name = read_cstr_offset(name_off);
                        ee.ordinal = static_cast<uint16_t>(ord_base + ord_idx);
                        exports_.push_back(ee);
                        if (is_in_text(ee.va)) {
                            export_names_[ee.va] = ee.name;
                        }
                    }
                }
            }
        }
    }

    return text_start_ != 0;
}

bool PEImage::is_valid_va(uint32_t va) const {
    return va >= image_base_ && (va - image_base_) < size_of_image_;
}

bool PEImage::is_in_pe_metadata(uint32_t va) const {
    for (const auto& [start, end] : pe_metadata_ranges_) {
        if (va >= start && va < end) return true;
    }
    return false;
}

const uint8_t* PEImage::ptr_at_va(uint32_t va, size_t* avail_out) const {
    if (!is_valid_va(va)) return nullptr;
    uint32_t rva = va - image_base_;
    if (avail_out) *avail_out = size_of_image_ - rva;
    return image_.data() + rva;
}

bool PEImage::read_u8(uint32_t va, uint8_t& out) const {
    if (!is_valid_va(va)) return false;
    out = image_[va - image_base_];
    return true;
}

bool PEImage::read_u16(uint32_t va, uint16_t& out) const {
    if (!is_valid_va(va) || !is_valid_va(va + 1)) return false;
    uint32_t r = va - image_base_;
    out = static_cast<uint16_t>(image_[r] | (image_[r + 1] << 8));
    return true;
}

bool PEImage::read_u32(uint32_t va, uint32_t& out) const {
    if (!is_valid_va(va) || !is_valid_va(va + 3)) return false;
    uint32_t r = va - image_base_;
    out = static_cast<uint32_t>(image_[r] | (image_[r + 1] << 8) | (image_[r + 2] << 16) | (image_[r + 3] << 24));
    return true;
}

}  // namespace bp
