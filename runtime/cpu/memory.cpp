#include "memory.h"

#include <sys/mman.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
uint8_t* g_mem = nullptr;
volatile uint32_t g_bp_unaligned_atomic_lock = 0;
}

namespace bp {

namespace {

std::mutex g_mem_mtx;

struct AllocBlock {
    uint32_t size;
    bool free;
};

// Simple, thread-safe, coalescing best-fit free-list allocator inside [GUEST_HEAP_BASE, GUEST_HEAP_END)
// backed by on-demand mprotect(PROT_READ|PROT_WRITE) pages inside g_mem.
std::map<uint32_t, AllocBlock> g_heap_blocks;
std::map<uint32_t, uint32_t> g_free_blocks;           // addr -> size
std::multimap<uint32_t, uint32_t> g_free_by_size;     // size -> addr (O(log N) best-fit)
uint32_t g_heap_bump = GUEST_HEAP_BASE;
uint32_t g_com_bump = GUEST_COM_ARENA_BASE;
uint32_t g_stack_next_slot = 0;
std::vector<uint32_t> g_free_teb_slots;
std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> g_teb_alloc_info; // teb_va -> (slot, heap_stack_base_or_0)
std::unordered_map<uint32_t, uint32_t> g_valloc_regions; // base -> size

constexpr uint32_t PAGE_SZ = 0x10000u; // 64 KiB granularity (matches Windows VirtualAlloc)

uint64_t align_up64(uint64_t v, uint64_t a) {
    return (v + a - 1ULL) & ~(a - 1ULL);
}

uint32_t align_up(uint32_t v, uint32_t a) {
    return static_cast<uint32_t>(align_up64(v, a));
}

void free_index_insert(uint32_t addr, uint32_t sz) {
    g_free_blocks[addr] = sz;
    g_free_by_size.emplace(sz, addr);
}

void free_index_erase(uint32_t addr) {
    auto it = g_free_blocks.find(addr);
    if (it == g_free_blocks.end()) return;
    uint32_t sz = it->second;
    g_free_blocks.erase(it);
    auto range = g_free_by_size.equal_range(sz);
    for (auto sit = range.first; sit != range.second; ++sit) {
        if (sit->second == addr) {
            g_free_by_size.erase(sit);
            break;
        }
    }
}

void release_pages_hint(uint32_t addr, uint32_t size) {
    if (!g_mem || size < PAGE_SZ) return;
    uint64_t p0 = align_up64(addr, 0x4000ULL);
    uint64_t p1 = (static_cast<uint64_t>(addr) + size) & ~0x3FFFULL;
    if (p1 > p0 && p1 <= 0x100000000ULL) {
        madvise(g_mem + p0, static_cast<size_t>(p1 - p0), MADV_DONTNEED);
    }
}

void coalesce_and_insert_free_locked(std::map<uint32_t, AllocBlock>::iterator it, bool hint_madvise) {
    it->second.free = true;
    uint32_t merged_addr = it->first;
    uint32_t merged_size = it->second.size;
    auto next = std::next(it);
    if (next != g_heap_blocks.end() && next->second.free &&
        static_cast<uint64_t>(it->first) + it->second.size == next->first) {
        free_index_erase(next->first);
        merged_size += next->second.size;
        it->second.size = merged_size;
        g_heap_blocks.erase(next);
    }
    if (it != g_heap_blocks.begin()) {
        auto prev = std::prev(it);
        if (prev->second.free &&
            static_cast<uint64_t>(prev->first) + prev->second.size == it->first) {
            free_index_erase(prev->first);
            merged_addr = prev->first;
            merged_size = prev->second.size + it->second.size;
            prev->second.size = merged_size;
            g_heap_blocks.erase(it);
        }
    }
    free_index_insert(merged_addr, merged_size);
    if (hint_madvise) release_pages_hint(merged_addr, merged_size);
}

bool ensure_rw(uint32_t va, uint32_t size) {
    if (!g_mem || size == 0) return false;
    uint64_t p0 = va & ~0x3FFFu; // 16 KiB Apple Silicon host page alignment
    uint64_t p1 = ((uint64_t)va + size + 0x3FFFu) & ~0x3FFFu;
    if (p1 > 0x100000000ULL) return false;
    return mprotect(g_mem + p0, static_cast<size_t>(p1 - p0), PROT_READ | PROT_WRITE) == 0;
}

uint16_t rd16(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint16_t>(b[o] | (b[o + 1] << 8));
}
uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint32_t>(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24));
}

}  // namespace

GuestMemory& GuestMemory::instance() {
    static GuestMemory inst;
    return inst;
}

bool GuestMemory::init() {
    if (g_mem != nullptr) return true;
    // Reserve full 4 GiB 32-bit virtual address space as PROT_NONE (zero physical RAM until touched)
    void* p = mmap(nullptr, 0x100000000ULL, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        std::cerr << "GuestMemory: failed to reserve 4 GiB guest arena\n";
        return false;
    }
    g_mem = static_cast<uint8_t*>(p);

    // Commit low scratch & COM arena
    commit_range(GUEST_LOW_SCRATCH_BASE, 0x00100000u);
    commit_range(GUEST_COM_ARENA_BASE, GUEST_COM_ARENA_END - GUEST_COM_ARENA_BASE);
    return true;
}

bool GuestMemory::commit_range(uint32_t va, uint32_t size) {
    return ensure_rw(va, size);
}

bool GuestMemory::load_pe_image(const std::string& exe_path) {
    std::ifstream f(exe_path, std::ios::binary);
    if (!f) {
        std::cerr << "GuestMemory: cannot open PE image " << exe_path << "\n";
        return false;
    }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (raw.size() < 0x200 || raw[0] != 'M' || raw[1] != 'Z') {
        std::cerr << "GuestMemory: invalid PE file\n";
        return false;
    }

    uint32_t pe_off = rd32(raw, 0x3C);
    uint16_t nsect = rd16(raw, pe_off + 6);
    uint16_t opt_sz = rd16(raw, pe_off + 20);
    uint32_t opt = pe_off + 24;
    image_base_ = rd32(raw, opt + 28);
    size_of_image_ = rd32(raw, opt + 56);
    uint32_t size_of_headers = rd32(raw, opt + 60);
    rsrc_va_ = image_base_ + rd32(raw, opt + 96 + 2 * 8);
    rsrc_size_ = rd32(raw, opt + 96 + 2 * 8 + 4);

    if (!commit_range(image_base_, align_up(size_of_image_, 0x10000u))) {
        std::cerr << "GuestMemory: failed to commit PE image range\n";
        return false;
    }
    std::memset(g_mem + image_base_, 0, size_of_image_);
    std::memcpy(g_mem + image_base_, raw.data(), std::min<size_t>(size_of_headers, raw.size()));

    text_va_ = 0;
    text_size_ = 0;
    rdata_va_ = 0;
    rdata_size_ = 0;
    uint32_t sect_off = opt + opt_sz;
    for (uint16_t i = 0; i < nsect; ++i) {
        uint32_t s = sect_off + i * 40;
        char sec_name[9] = {};
        std::memcpy(sec_name, raw.data() + s, 8);
        uint32_t vsz = rd32(raw, s + 8);
        uint32_t rva = rd32(raw, s + 12);
        uint32_t rsz = rd32(raw, s + 16);
        uint32_t roff = rd32(raw, s + 20);
        if (rsz > 0 && roff < raw.size() && rva < size_of_image_) {
            size_t copy_len = std::min<size_t>({rsz, raw.size() - roff, size_of_image_ - rva});
            std::memcpy(g_mem + image_base_ + rva, raw.data() + roff, copy_len);
            uint32_t mapped_len = static_cast<uint32_t>(std::min<size_t>(copy_len, vsz ? vsz : copy_len));
            if (std::strcmp(sec_name, ".text") == 0) {
                text_va_ = image_base_ + rva;
                text_size_ = mapped_len;
            } else if (std::strcmp(sec_name, ".rdata") == 0) {
                rdata_va_ = image_base_ + rva;
                rdata_size_ = mapped_len;
            }
        }
    }
    return true;
}

std::vector<uint32_t> GuestMemory::find_text_pattern_all(const char* pattern, int32_t result_offset) const {
    std::vector<uint32_t> hits;
    if (!g_mem || !pattern || text_va_ == 0 || text_size_ == 0) return hits;

    std::vector<int16_t> bytes;
    const char* p = pattern;
    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (p[0] == '?' && p[1] == '?') {
            bytes.push_back(-1);
            p += 2;
        } else {
            auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex_val(p[0]);
            int lo = p[1] ? hex_val(p[1]) : -1;
            if (hi < 0 || lo < 0) return hits;
            bytes.push_back(static_cast<int16_t>((hi << 4) | lo));
            p += 2;
        }
    }
    if (bytes.empty() || bytes.size() > text_size_) return hits;

    // Anchor on the first non-wildcard byte for fast scanning
    size_t anchor = 0;
    while (anchor < bytes.size() && bytes[anchor] < 0) ++anchor;
    if (anchor == bytes.size()) return hits;
    const uint8_t anchor_byte = static_cast<uint8_t>(bytes[anchor]);

    const uint8_t* base = g_mem + text_va_;
    const size_t n = bytes.size();
    const size_t limit = text_size_ - n;
    for (size_t i = 0; i <= limit; ) {
        const uint8_t* found = static_cast<const uint8_t*>(
            std::memchr(base + i + anchor, anchor_byte, (limit - i) + 1));
        if (!found) break;
        size_t pos = static_cast<size_t>(found - base) - anchor;
        bool ok = true;
        for (size_t k = 0; k < n; ++k) {
            if (bytes[k] >= 0 && base[pos + k] != static_cast<uint8_t>(bytes[k])) {
                ok = false;
                break;
            }
        }
        if (ok) {
            int64_t va = static_cast<int64_t>(text_va_) + static_cast<int64_t>(pos) + result_offset;
            if (va >= 0 && va <= 0xFFFFFFFFLL) {
                hits.push_back(static_cast<uint32_t>(va));
            }
        }
        i = pos + 1;
    }
    return hits;
}

uint32_t GuestMemory::find_text_pattern_unique(const char* pattern, int32_t result_offset) const {
    auto hits = find_text_pattern_all(pattern, result_offset);
    return (hits.size() == 1) ? hits[0] : 0u;
}

uint32_t GuestMemory::virtual_alloc(uint32_t preferred_addr, uint32_t size, uint32_t /*alloc_type*/, uint32_t /*protect*/) {
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    if (size == 0) size = PAGE_SZ;
    uint64_t alloc_sz64 = align_up64(size, PAGE_SZ);
    if (alloc_sz64 == 0 || alloc_sz64 > (GUEST_HEAP_END - GUEST_HEAP_BASE)) {
        std::cerr << "GuestMemory: VirtualAlloc invalid size (" << size << " bytes)\n";
        return 0;
    }
    uint32_t alloc_sz = static_cast<uint32_t>(alloc_sz64);

    // Only commit in-place when preferred_addr lies inside an already-tracked reservation!
    if (preferred_addr != 0) {
        uint64_t commit_sz64 = align_up64(size, 0x1000ULL);
        for (const auto& [rbase, rsz] : g_valloc_regions) {
            if (preferred_addr >= rbase &&
                static_cast<uint64_t>(preferred_addr) + commit_sz64 <= static_cast<uint64_t>(rbase) + rsz) {
                if (ensure_rw(preferred_addr, static_cast<uint32_t>(commit_sz64))) {
                    return preferred_addr;
                }
                return 0;
            }
        }
    }

    uint64_t base64 = align_up64(g_heap_bump, PAGE_SZ);
    if (base64 + alloc_sz64 <= GUEST_HEAP_END) {
        uint32_t base = static_cast<uint32_t>(base64);
        if (!ensure_rw(base, alloc_sz)) return 0;
        std::memset(g_mem + base, 0, alloc_sz);
        g_heap_bump = base + alloc_sz;
        g_valloc_regions[base] = alloc_sz;
        return base;
    }

    // Fallback: search free blocks of size >= alloc_sz for a 64 KiB-aligned block
    for (auto sit = g_free_by_size.lower_bound(alloc_sz); sit != g_free_by_size.end(); ++sit) {
        uint32_t addr = sit->second;
        uint32_t total = sit->first;
        if ((addr & (PAGE_SZ - 1u)) != 0) continue;
        free_index_erase(addr);
        auto hit = g_heap_blocks.find(addr);
        uint32_t region_sz = total;
        if (hit != g_heap_blocks.end()) {
            uint32_t rem = total - alloc_sz;
            if (rem >= PAGE_SZ) {
                hit->second.size = alloc_sz;
                hit->second.free = false;
                region_sz = alloc_sz;
                g_heap_blocks[addr + alloc_sz] = AllocBlock{rem, true};
                free_index_insert(addr + alloc_sz, rem);
            } else {
                hit->second.free = false;
            }
            // Erase from g_heap_blocks since ownership transfers to g_valloc_regions
            g_heap_blocks.erase(hit);
        }
        if (!ensure_rw(addr, region_sz)) return 0;
        std::memset(g_mem + addr, 0, region_sz);
        g_valloc_regions[addr] = region_sz;
        return addr;
    }

    std::cerr << "GuestMemory: VirtualAlloc OOM (" << alloc_sz << " bytes)\n";
    return 0;
}

bool GuestMemory::virtual_free(uint32_t addr, uint32_t size, uint32_t free_type) {
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    if (free_type & 0x8000u) { // MEM_RELEASE
        auto it = g_valloc_regions.find(addr);
        if (it != g_valloc_regions.end()) {
            uint32_t rsz = it->second;
            g_valloc_regions.erase(it);
            auto [bit, _] = g_heap_blocks.insert_or_assign(addr, AllocBlock{rsz, true});
            coalesce_and_insert_free_locked(bit, true);
        }
    } else if (free_type & 0x4000u) { // MEM_DECOMMIT
        uint32_t dsz = size;
        if (dsz == 0) {
            auto it = g_valloc_regions.find(addr);
            if (it != g_valloc_regions.end()) dsz = it->second;
        }
        if (dsz >= PAGE_SZ) release_pages_hint(addr, dsz);
    }
    return true;
}

uint32_t GuestMemory::virtual_query(uint32_t addr, uint32_t& out_base, uint32_t& out_size) {
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    if (addr >= image_base_ && addr < image_base_ + size_of_image_) {
        out_base = image_base_;
        out_size = size_of_image_;
        return 0x1000u; // MEM_COMMIT
    }
    for (const auto& [base, sz] : g_valloc_regions) {
        if (addr >= base && addr < base + sz) {
            out_base = base;
            out_size = sz;
            return 0x1000u;
        }
    }
    out_base = addr & ~0xFFFu;
    out_size = 0x10000u;
    return 0x1000u;
}

uint32_t GuestMemory::heap_alloc(uint32_t size, bool zero_init) {
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    uint64_t req64 = align_up64(std::max<uint64_t>(size, 16ULL), 16ULL);
    if (req64 > (GUEST_HEAP_END - GUEST_HEAP_BASE)) {
        std::cerr << "GuestMemory: HeapAlloc invalid size (" << size << " bytes)\n";
        return 0;
    }
    uint32_t req = static_cast<uint32_t>(req64);

    // O(log N) best-fit over free blocks indexed by size
    auto sit = g_free_by_size.lower_bound(req);
    if (sit != g_free_by_size.end()) {
        uint32_t addr = sit->second;
        uint32_t total = sit->first;
        free_index_erase(addr);
        uint32_t used_sz = total;
        auto hit = g_heap_blocks.find(addr);
        if (hit != g_heap_blocks.end()) {
            uint32_t rem = total - req;
            hit->second.free = false;
            if (rem >= 32u) {
                hit->second.size = req;
                used_sz = req;
                g_heap_blocks[addr + req] = AllocBlock{rem, true};
                free_index_insert(addr + req, rem);
            }
        }
        if (zero_init) std::memset(g_mem + addr, 0, used_sz);
        return addr;
    }

    // Carve new chunk from bump pointer
    uint64_t base64 = align_up64(g_heap_bump, 16ULL);
    if (base64 + req64 > GUEST_HEAP_END) {
        std::cerr << "GuestMemory: HeapAlloc OOM (" << req << " bytes)\n";
        return 0;
    }
    uint32_t base = static_cast<uint32_t>(base64);
    if (!ensure_rw(base, req)) return 0;
    g_heap_bump = base + req;
    g_heap_blocks[base] = AllocBlock{req, false};
    if (zero_init) std::memset(g_mem + base, 0, req);
    return base;
}

uint32_t GuestMemory::heap_realloc(uint32_t ptr, uint32_t new_size, bool zero_init) {
    if (ptr == 0) return heap_alloc(new_size, zero_init);
    uint32_t old_sz = heap_size(ptr);
    if (old_sz >= new_size) return ptr;
    uint32_t np = heap_alloc(new_size, zero_init);
    if (!np) return 0; // Win32 HeapReAlloc: preserve original block on OOM!
    if (old_sz > 0) {
        std::memcpy(g_mem + np, g_mem + ptr, old_sz);
    }
    heap_free(ptr);
    return np;
}

bool GuestMemory::heap_free(uint32_t ptr) {
    if (ptr == 0) return true;
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    auto it = g_heap_blocks.find(ptr);
    if (it == g_heap_blocks.end() || it->second.free) return false;
    coalesce_and_insert_free_locked(it, it->second.size >= PAGE_SZ);
    return true;
}

uint32_t GuestMemory::heap_size(uint32_t ptr) {
    std::lock_guard<std::mutex> lk(g_mem_mtx);
    auto it = g_heap_blocks.find(ptr);
    if (it != g_heap_blocks.end() && !it->second.free) return it->second.size;
    return 0;
}

uint32_t GuestMemory::alloc_com_mem(uint32_t size, uint32_t align) {
    std::unique_lock<std::mutex> lk(g_mem_mtx);
    uint64_t p64 = align_up64(g_com_bump, std::max<uint32_t>(align, 1u));
    if (p64 + size > GUEST_COM_ARENA_END) {
        lk.unlock();
        return heap_alloc(size, true);
    }
    uint32_t p = static_cast<uint32_t>(p64);
    g_com_bump = p + size;
    std::memset(g_mem + p, 0, size);
    return p;
}

uint32_t GuestMemory::alloc_thread_stack_and_teb(uint32_t tid, uint32_t& out_teb_va, uint32_t stack_size) {
    std::unique_lock<std::mutex> lk(g_mem_mtx);
    uint32_t slot = 0;
    if (!g_free_teb_slots.empty()) {
        slot = g_free_teb_slots.back();
        g_free_teb_slots.pop_back();
    } else {
        slot = g_stack_next_slot++;
    }
    uint32_t teb_va = GUEST_TEB_BASE + (slot & 0x3FFu) * GUEST_TEB_STRIDE;
    commit_range(teb_va, GUEST_TEB_STRIDE);
    std::memset(g_mem + teb_va, 0, GUEST_TEB_STRIDE);

    uint32_t sz = align_up(std::max<uint32_t>(stack_size, 0x00100000u), PAGE_SZ);
    uint32_t stack_base = GUEST_STACK_ARENA_BASE + slot * GUEST_STACK_SIZE;
    uint32_t heap_stack_base = 0;
    if (sz > GUEST_STACK_SIZE || static_cast<uint64_t>(stack_base) + sz >= GUEST_HEAP_BASE) {
        lk.unlock();
        stack_base = virtual_alloc(0, sz, 0x3000, 0x04);
        heap_stack_base = stack_base;
        lk.lock();
    } else {
        commit_range(stack_base, sz);
    }
    g_teb_alloc_info[teb_va] = {slot, heap_stack_base};
    uint32_t stack_top = stack_base + sz - 0x1000u;

    // Populate standard Windows 32-bit TEB fields
    mem_w32(teb_va + 0x00u, 0xFFFFFFFFu); // SEH chain head (end of chain)
    mem_w32(teb_va + 0x04u, stack_top);   // StackBase (top)
    mem_w32(teb_va + 0x08u, stack_base);  // StackLimit (bottom)
    mem_w32(teb_va + 0x18u, teb_va);      // Self pointer (NtCurrentTeb)
    mem_w32(teb_va + 0x20u, 1000u);       // ProcessId
    mem_w32(teb_va + 0x24u, tid);         // ThreadId
    mem_w32(teb_va + 0x2Cu, teb_va + 0x800u); // ThreadLocalStoragePointer
    mem_w32(teb_va + 0x30u, GUEST_LOW_SCRATCH_BASE); // PEB pointer
    mem_w32(teb_va + 0x34u, 0u);          // LastErrorValue

    out_teb_va = teb_va;
    return stack_top;
}

void GuestMemory::free_thread_stack_and_teb(uint32_t teb_va) {
    if (!teb_va) return;
    uint32_t heap_stack = 0;
    {
        std::lock_guard<std::mutex> lk(g_mem_mtx);
        auto it = g_teb_alloc_info.find(teb_va);
        if (it == g_teb_alloc_info.end()) return;
        uint32_t slot = it->second.first;
        heap_stack = it->second.second;
        g_teb_alloc_info.erase(it);
        if (slot > 0) g_free_teb_slots.push_back(slot);
    }
    if (heap_stack) {
        virtual_free(heap_stack, 0, 0x8000u);
    }
}

uint32_t GuestMemory::alloc_cstr(const std::string& s) {
    uint32_t p = heap_alloc(static_cast<uint32_t>(s.size() + 1), false);
    if (p) {
        std::memcpy(g_mem + p, s.data(), s.size());
        g_mem[p + s.size()] = 0;
    }
    return p;
}

uint32_t GuestMemory::alloc_wstr(const std::u16string& s) {
    uint32_t bytes = static_cast<uint32_t>((s.size() + 1) * 2);
    uint32_t p = heap_alloc(bytes, false);
    if (p) {
        std::memcpy(g_mem + p, s.data(), s.size() * 2);
        mem_w16(p + static_cast<uint32_t>(s.size() * 2), 0);
    }
    return p;
}

}  // namespace bp
