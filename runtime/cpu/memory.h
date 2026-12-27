#pragma once

#include "x86_context.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bp {

// Guest virtual memory layout (32-bit flat address space inside 4 GiB mmap reservation):
//   0x00010000 - 0x003FFFFF : Low scratch / PEB / command line / environment strings
//   0x00400000 - 0x012C3000 : BurnoutParadise.exe PE image (loaded from game/BurnoutParadise.exe)
//   0x01400000 - 0x017FFFFF : Synthetic COM vtables & dynamic thunks
//   0x01800000 - 0x01FFFFFF : Per-thread TEBs (8 KiB per thread, up to 1024 threads)
//   0x02000000 - 0x0FFFFFFF : Thread stacks (4 MiB per thread, up to 56 threads)
//   0x10000000 - 0x7FF00000 : Guest VirtualAlloc & HeapAlloc arena (~1.75 GiB)
//   0xFC000000 - 0xFCFFFFFF : Dynamic GetProcAddress thunks
//   0xFD000000 - 0xFDFFFFFF : Synthetic COM method thunks
//   0xFE000000 - 0xFEFFFFFF : IAT import thunks

constexpr uint32_t GUEST_LOW_SCRATCH_BASE  = 0x00020000u;
constexpr uint32_t GUEST_COM_ARENA_BASE    = 0x01400000u;
constexpr uint32_t GUEST_COM_ARENA_END     = 0x01800000u;
constexpr uint32_t GUEST_TEB_BASE          = 0x01800000u;
constexpr uint32_t GUEST_TEB_STRIDE        = 0x00002000u;
constexpr uint32_t GUEST_STACK_ARENA_BASE  = 0x02000000u;
constexpr uint32_t GUEST_STACK_SIZE        = 0x00400000u; // 4 MiB per thread
constexpr uint32_t GUEST_HEAP_BASE         = 0x10000000u;
constexpr uint32_t GUEST_HEAP_END          = 0x7FE00000u;

class GuestMemory {
public:
    static GuestMemory& instance();

    bool init();
    bool load_pe_image(const std::string& exe_path);

    // Commit and zero-initialize a virtual range [va, va + size)
    bool commit_range(uint32_t va, uint32_t size);

    // VirtualAlloc / VirtualFree / HeapAlloc / HeapReAlloc / HeapFree
    uint32_t virtual_alloc(uint32_t preferred_addr, uint32_t size, uint32_t alloc_type, uint32_t protect);
    bool virtual_free(uint32_t addr, uint32_t size, uint32_t free_type);
    uint32_t virtual_query(uint32_t addr, uint32_t& out_base, uint32_t& out_size);

    uint32_t heap_alloc(uint32_t size, bool zero_init = false);
    uint32_t heap_realloc(uint32_t ptr, uint32_t new_size, bool zero_init = false);
    bool heap_free(uint32_t ptr);
    uint32_t heap_size(uint32_t ptr);

    // Bump allocator in COM/vtable arena
    uint32_t alloc_com_mem(uint32_t size, uint32_t align = 16);

    // Allocate / recycle a thread stack + TEB, returns stack top VA (and writes teb_va)
    uint32_t alloc_thread_stack_and_teb(uint32_t tid, uint32_t& out_teb_va, uint32_t stack_size = GUEST_STACK_SIZE);
    void free_thread_stack_and_teb(uint32_t teb_va);

    // Helper to copy a C/UTF-16 string into guest heap or low scratch
    uint32_t alloc_cstr(const std::string& s);
    uint32_t alloc_wstr(const std::u16string& s);

    uint32_t image_base() const { return image_base_; }
    uint32_t size_of_image() const { return size_of_image_; }
    uint32_t rsrc_va() const { return rsrc_va_; }
    uint32_t rsrc_size() const { return rsrc_size_; }
    uint32_t text_va() const { return text_va_; }
    uint32_t text_size() const { return text_size_; }
    uint32_t rdata_va() const { return rdata_va_; }
    uint32_t rdata_size() const { return rdata_size_; }

    // Scan loaded PE .text section for a space-separated hex byte pattern ("??" = wildcard).
    // Returns all matching VAs (+ result_offset), or the single VA iff exactly 1 match exists (else 0).
    std::vector<uint32_t> find_text_pattern_all(const char* pattern, int32_t result_offset = 0) const;
    uint32_t find_text_pattern_unique(const char* pattern, int32_t result_offset = 0) const;

private:
    GuestMemory() = default;

    uint32_t image_base_ = 0x00400000u;
    uint32_t size_of_image_ = 0;
    uint32_t rsrc_va_ = 0;
    uint32_t rsrc_size_ = 0;
    uint32_t text_va_ = 0;
    uint32_t text_size_ = 0;
    uint32_t rdata_va_ = 0;
    uint32_t rdata_size_ = 0;
};

}  // namespace bp
