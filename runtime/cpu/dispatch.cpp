#include "dispatch.h"
#include "memory.h"
#include "recomp_funcs.h"

#include <mach/mach_time.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bp {

namespace {

constexpr uint32_t THUNK_DYN_BASE = 0xFC000000u;
constexpr uint32_t THUNK_COM_BASE = 0xFD000000u;
constexpr uint32_t THUNK_IAT_BASE = 0xFE000000u;

std::string lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string make_key(const std::string& dll, const std::string& func) {
    return lower_str(dll) + "!" + func;
}

// Compact L2-resident open-addressed hash table over .text (131072 slots = 2 MiB, ~25% load for 32.9K funcs)
constexpr uint32_t kTextHashSize = 131072u;
constexpr uint32_t kTextHashMask = kTextHashSize - 1u;
struct TextHashSlot {
    uint32_t va;
    BpFunc fn;
};
TextHashSlot g_text_hash[kTextHashSize];
uint32_t g_text_base = 0;
uint32_t g_text_span = 0;

struct ThunkRecord {
    std::string name;
    BpFunc raw_fn = nullptr;
    ThunkHandler handler = nullptr;
};

constexpr uint32_t kMaxComThunks = 4096u;
constexpr uint32_t kMaxDynThunks = 2048u;

std::mutex g_thunk_mtx;
std::unordered_map<std::string, ThunkHandler> g_import_handlers;
std::unordered_map<std::string, BpFunc> g_import_raw_handlers;
std::vector<ThunkRecord> g_iat_thunks;
BpFunc g_com_raw_fns[kMaxComThunks] = {};
ThunkRecord g_com_thunks[kMaxComThunks];
std::atomic<uint32_t> g_com_thunk_count{0};
ThunkRecord g_dyn_thunks[kMaxDynThunks];
std::atomic<uint32_t> g_dyn_thunk_count{0};
std::unordered_map<std::string, uint32_t> g_dyn_cache;
std::mutex g_dyn_func_mtx;
std::unordered_map<uint32_t, BpFunc> g_dyn_funcs;

// Lock-free seqlocked 256-entry direct-mapped cache for hot relocated AEMS audio DSP functions
constexpr uint32_t kDynCacheMask = 255u;
struct DynCacheEntry {
    std::atomic<uint64_t> seq{0};
    std::atomic<uint32_t> va{0};
    std::atomic<BpFunc> fn{nullptr};
};
DynCacheEntry g_dyn_cache_fast[256];

static inline void dyn_cache_publish(uint32_t va, BpFunc fn) {
    uint32_t slot = ((va >> 4) ^ (va >> 12)) & kDynCacheMask;
    auto& e = g_dyn_cache_fast[slot];
    // Serialize writers via g_dyn_func_mtx or atomic odd-increment; callers hold g_dyn_func_mtx.
    uint64_t s = e.seq.load(std::memory_order_relaxed);
    e.seq.store(s + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    e.va.store(va, std::memory_order_relaxed);
    e.fn.store(fn, std::memory_order_relaxed);
    e.seq.store(s + 2u, std::memory_order_release);
}

bool g_audit_enabled = false;

void audit_log_once(const char* kind, const std::string& name, uint32_t caller_va) {
    static std::mutex s_audit_mtx;
    static std::unordered_set<std::string> s_seen;
    std::lock_guard<std::mutex> lk(s_audit_mtx);
    if (s_seen.insert(name).second) {
        std::fprintf(stderr, "[AUDIT] %s: %s (caller=0x%08X)\n", kind, name.c_str(), caller_va);
    }
}

void default_unimpl_import(X86Context* ctx, const char* name) {
    static std::mutex log_mtx;
    static std::unordered_map<std::string, int> counts;
    std::lock_guard<std::mutex> lk(log_mtx);
    int c = ++counts[name];
    if (c <= 5) {
        uint32_t ret_va = mem_r32(ctx->esp);
        std::fprintf(stderr, "[WARN] Unimplemented import %s called from 0x%08X (eax=0x%08X)\n",
                     name, ret_va, ctx->eax);
    }
    ctx->eax = 0;
    ctx->esp += 4u; // Pop return address (cdecl-safe fallback)
}

}  // namespace

Dispatch& Dispatch::instance() {
    static Dispatch inst;
    return inst;
}

void Dispatch::register_import_fn(const std::string& dll, const std::string& func, ThunkHandler handler) {
    std::lock_guard<std::mutex> lk(g_thunk_mtx);
    std::string k = make_key(dll, func);
    g_import_handlers[k] = std::move(handler);
    g_import_raw_handlers.erase(k);
}

void Dispatch::register_import_raw(const std::string& dll, const std::string& func, BpFunc raw_fn) {
    std::lock_guard<std::mutex> lk(g_thunk_mtx);
    std::string k = make_key(dll, func);
    g_import_raw_handlers[k] = raw_fn;
    g_import_handlers[k] = raw_fn;
}

void Dispatch::init() {
    if (const char* env = std::getenv("BP_AUDIT")) {
        g_audit_enabled = (env[0] != '\0' && env[0] != '0');
        if (g_audit_enabled) {
            std::fprintf(stderr, "[AUDIT] Runtime IAT/COM call telemetry enabled (BP_AUDIT=1)\n");
        }
    }
    // 1. Build L2-resident open-addressed dispatch hash table covering [g_recomp_text_start, g_recomp_text_end)
    g_text_base = g_recomp_text_start;
    g_text_span = g_recomp_text_end - g_recomp_text_start;
    std::memset(g_text_hash, 0, sizeof(g_text_hash));
    for (size_t i = 0; i < g_recomp_func_count; ++i) {
        uint32_t va = g_recomp_funcs[i].va;
        BpFunc fn = g_recomp_funcs[i].fn;
        if (va >= g_text_base && va < g_text_base + g_text_span && fn) {
            uint32_t h = (va * 0x9E3779B1u) >> 15;
            while (g_text_hash[h & kTextHashMask].va != 0u && g_text_hash[h & kTextHashMask].va != va) {
                ++h;
            }
            g_text_hash[h & kTextHashMask] = {va, fn};
        }
    }

    // 2. Wire all IAT slots in guest memory to synthetic 0xFE000000+idx thunks
    g_iat_thunks.clear();
    g_iat_thunks.resize(g_recomp_import_count);
    size_t bound = 0;
    for (size_t i = 0; i < g_recomp_import_count; ++i) {
        const auto& imp = g_recomp_imports[i];
        uint32_t idx = imp.thunk_id - THUNK_IAT_BASE;
        if (idx >= g_iat_thunks.size()) g_iat_thunks.resize(idx + 1);
        std::string key = make_key(imp.dll_name, imp.func_name);
        ThunkRecord rec;
        rec.name = std::string(imp.dll_name) + "!" + imp.func_name;
        auto rit = g_import_raw_handlers.find(key);
        if (rit != g_import_raw_handlers.end()) {
            rec.raw_fn = rit->second;
            rec.handler = rit->second;
            bound++;
        } else {
            auto it = g_import_handlers.find(key);
            if (it != g_import_handlers.end()) {
                rec.handler = it->second;
                bound++;
            }
        }
        g_iat_thunks[idx] = std::move(rec);
        mem_w32(imp.iat_va, imp.thunk_id);
    }
    std::fprintf(stderr, "[Dispatch] Registered %zu functions, bound %zu/%zu IAT imports\n",
                 g_recomp_func_count, bound, g_recomp_import_count);
}

uint32_t Dispatch::register_com_thunk_fn(const std::string& name, ThunkHandler handler) {
    std::lock_guard<std::mutex> lk(g_thunk_mtx);
    uint32_t idx = g_com_thunk_count.load(std::memory_order_relaxed);
    if (idx >= kMaxComThunks) {
        std::fprintf(stderr, "[FATAL] COM thunk table overflow (%u)\n", idx);
        return 0;
    }
    g_com_raw_fns[idx] = nullptr;
    g_com_thunks[idx] = ThunkRecord{name, nullptr, std::move(handler)};
    g_com_thunk_count.store(idx + 1u, std::memory_order_release);
    return THUNK_COM_BASE + idx;
}

uint32_t Dispatch::register_com_thunk_raw(const std::string& name, BpFunc raw_fn) {
    std::lock_guard<std::mutex> lk(g_thunk_mtx);
    uint32_t idx = g_com_thunk_count.load(std::memory_order_relaxed);
    if (idx >= kMaxComThunks) {
        std::fprintf(stderr, "[FATAL] COM thunk table overflow (%u)\n", idx);
        return 0;
    }
    g_com_raw_fns[idx] = raw_fn;
    g_com_thunks[idx] = ThunkRecord{name, raw_fn, nullptr};
    g_com_thunk_count.store(idx + 1u, std::memory_order_release);
    return THUNK_COM_BASE + idx;
}

uint32_t Dispatch::get_or_create_proc_thunk(const std::string& dll, const std::string& func) {
    std::lock_guard<std::mutex> lk(g_thunk_mtx);
    std::string key = make_key(dll, func);
    auto cit = g_dyn_cache.find(key);
    if (cit != g_dyn_cache.end()) return cit->second;
    auto rit = g_import_raw_handlers.find(key);
    if (rit != g_import_raw_handlers.end()) {
        uint32_t idx = g_dyn_thunk_count.load(std::memory_order_relaxed);
        if (idx >= kMaxDynThunks) return 0;
        g_dyn_thunks[idx] = ThunkRecord{dll + "!" + func, rit->second, nullptr};
        g_dyn_thunk_count.store(idx + 1u, std::memory_order_release);
        uint32_t va = THUNK_DYN_BASE + idx;
        g_dyn_cache[key] = va;
        return va;
    }
    auto hit = g_import_handlers.find(key);
    if (hit == g_import_handlers.end()) return 0; // Not found -> GetProcAddress returns NULL
    uint32_t idx = g_dyn_thunk_count.load(std::memory_order_relaxed);
    if (idx >= kMaxDynThunks) return 0;
    g_dyn_thunks[idx] = ThunkRecord{dll + "!" + func, nullptr, hit->second};
    g_dyn_thunk_count.store(idx + 1u, std::memory_order_release);
    uint32_t va = THUNK_DYN_BASE + idx;
    g_dyn_cache[key] = va;
    return va;
}

uint32_t Dispatch::create_com_vtable(const std::vector<uint32_t>& method_thunks) {
    uint32_t bytes = static_cast<uint32_t>(method_thunks.size() * 4u);
    uint32_t vt = GuestMemory::instance().alloc_com_mem(bytes, 16u);
    for (size_t i = 0; i < method_thunks.size(); ++i) {
        mem_w32(vt + static_cast<uint32_t>(i * 4u), method_thunks[i]);
    }
    return vt;
}

void Dispatch::register_dynamic_func(uint32_t va, BpFunc fn) {
    if (!fn) return;
    std::lock_guard<std::mutex> lk(g_dyn_func_mtx);
    g_dyn_funcs[va] = fn;
    dyn_cache_publish(va, fn);
}

BpFunc Dispatch::lookup_func(uint32_t va) const {
    if (va >= g_text_base && va < g_text_base + g_text_span) {
        uint32_t h = (va * 0x9E3779B1u) >> 15;
        for (;;) {
            const TextHashSlot& s = g_text_hash[h & kTextHashMask];
            if (s.va == va) return s.fn;
            if (s.va == 0u) return nullptr;
            ++h;
        }
    }
    std::lock_guard<std::mutex> lk(g_dyn_func_mtx);
    auto it = g_dyn_funcs.find(va);
    return (it != g_dyn_funcs.end()) ? it->second : nullptr;
}

BpFunc Dispatch::override_text_func(uint32_t va, BpFunc replacement) {
    if (!replacement || va < g_text_base || va >= g_text_base + g_text_span) return nullptr;
    uint32_t h = (va * 0x9E3779B1u) >> 15;
    for (;;) {
        TextHashSlot& s = g_text_hash[h & kTextHashMask];
        if (s.va == va) {
            BpFunc prev = s.fn;
            s.fn = replacement;
            return prev;
        }
        if (s.va == 0u) return nullptr;
        ++h;
    }
}

static inline void dispatch_call_fast(X86Context* ctx, uint32_t va) {
    // 1. Recompiled game function (hottest path: L2-resident 2 MiB open-addressed hash table)
    uint32_t text_off = va - g_text_base;
    if (__builtin_expect(text_off < g_text_span, 1)) {
        uint32_t h = (va * 0x9E3779B1u) >> 15;
        for (;;) {
            const TextHashSlot& s = g_text_hash[h & kTextHashMask];
            if (__builtin_expect(s.va == va, 1)) {
                s.fn(ctx);
                return;
            }
            if (__builtin_expect(s.va == 0u, 1)) break;
            ++h;
        }
        uint32_t ret_va = mem_r32(ctx->esp);
        std::fprintf(stderr, "[FATAL] Indirect call to unmapped .text VA 0x%08X (from 0x%08X)\n", va, ret_va);
        ctx->esp += 4u;
        return;
    }

    // 2. Synthetic COM vtable method thunk (second hottest path: dense 32 KiB raw_fn table)
    uint32_t com_idx = va - THUNK_COM_BASE;
    if (__builtin_expect(com_idx < g_com_thunk_count.load(std::memory_order_acquire), 1)) {
        if (__builtin_expect(!g_audit_enabled, 1)) {
            BpFunc rfn = g_com_raw_fns[com_idx];
            if (__builtin_expect(rfn != nullptr, 1)) {
                rfn(ctx);
                return;
            }
        }
        const auto& rec = g_com_thunks[com_idx];
        if (__builtin_expect(g_audit_enabled, 0)) {
            audit_log_once("COM", rec.name, mem_r32(ctx->esp));
        }
        if (__builtin_expect(rec.raw_fn != nullptr, 1)) {
            rec.raw_fn(ctx);
        } else if (rec.handler) {
            rec.handler(ctx);
        } else {
            default_unimpl_import(ctx, rec.name.c_str());
        }
        return;
    }

    // 3. Synthetic IAT thunk
    uint32_t iat_idx = va - THUNK_IAT_BASE;
    if (iat_idx < g_iat_thunks.size()) {
        const auto& rec = g_iat_thunks[iat_idx];
        if (__builtin_expect(g_audit_enabled, 0)) {
            audit_log_once("IAT", rec.name, mem_r32(ctx->esp));
        }
        if (rec.raw_fn) {
            rec.raw_fn(ctx);
        } else if (rec.handler) {
            rec.handler(ctx);
        } else {
            default_unimpl_import(ctx, rec.name.c_str());
        }
        return;
    }

    // 4. Dynamic GetProcAddress thunk
    uint32_t dyn_idx = va - THUNK_DYN_BASE;
    if (dyn_idx < g_dyn_thunk_count.load(std::memory_order_acquire)) {
        const auto& rec = g_dyn_thunks[dyn_idx];
        if (__builtin_expect(g_audit_enabled, 0)) {
            audit_log_once("DYN", rec.name, mem_r32(ctx->esp));
        }
        if (rec.raw_fn) {
            rec.raw_fn(ctx);
        } else if (rec.handler) {
            rec.handler(ctx);
        } else {
            default_unimpl_import(ctx, rec.name.c_str());
        }
        return;
    }

    // 5. Statically recompiled relocated code modules (e.g. AEMS audio DSP banks)
    {
        uint32_t slot = ((va >> 4) ^ (va >> 12)) & kDynCacheMask;
        auto& e = g_dyn_cache_fast[slot];
        uint64_t s1 = e.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) == 0u) {
            uint32_t cva = e.va.load(std::memory_order_relaxed);
            BpFunc dyn_fn = e.fn.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (e.seq.load(std::memory_order_relaxed) == s1 && cva == va && dyn_fn) {
                dyn_fn(ctx);
                return;
            }
        }
        BpFunc dyn_fn = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_dyn_func_mtx);
            auto it = g_dyn_funcs.find(va);
            if (it != g_dyn_funcs.end()) {
                dyn_fn = it->second;
                dyn_cache_publish(va, dyn_fn);
            }
        }
        if (dyn_fn) {
            dyn_fn(ctx);
            return;
        }
    }

    uint32_t ret_va = mem_r32(ctx->esp);
    std::fprintf(stderr, "[FATAL] Call to invalid VA 0x%08X (from 0x%08X, esp=0x%08X)\n", va, ret_va, ctx->esp);
    ctx->esp += 4u;
}

void Dispatch::call_va(X86Context* ctx, uint32_t va) {
    dispatch_call_fast(ctx, va);
}

void Dispatch::jmp_va(X86Context* ctx, uint32_t va) {
    dispatch_call_fast(ctx, va);
}

}  // namespace bp

extern "C" {

void bp_call_indirect(X86Context* ctx, uint32_t target_va) {
    bp::dispatch_call_fast(ctx, target_va);
}

void bp_jmp_indirect(X86Context* ctx, uint32_t target_va) {
    bp::dispatch_call_fast(ctx, target_va);
}

void bp_sort_u64_16(uint32_t first_va, uint32_t last_va) {
    if (last_va <= first_va) return;
    size_t n = static_cast<size_t>(last_va - first_va) >> 4;
    if (n <= 1) return;
    struct Item16 { uint64_t key; uint64_t payload; };
    auto* first = reinterpret_cast<Item16*>(g_mem + first_va);
    if (n < 128) {
        std::sort(first, first + n, [](const Item16& a, const Item16& b) {
            return a.key < b.key;
        });
        return;
    }
    // O(N) LSD radix sort skipping invariant key bytes (zero allocs after warmup)
    uint64_t ref_k = first[0].key;
    uint64_t diff_mask = 0;
    for (size_t i = 1; i < n; ++i) diff_mask |= (first[i].key ^ ref_k);
    if (diff_mask == 0) return;

    thread_local std::vector<Item16> scratch;
    if (scratch.size() < n) scratch.resize(n);
    Item16* src = first;
    Item16* dst = scratch.data();
    for (int pass = 0; pass < 8; ++pass) {
        int shift = pass * 8;
        if (((diff_mask >> shift) & 0xFFu) == 0u) continue;
        uint32_t counts[256] = {};
        for (size_t i = 0; i < n; ++i) counts[(src[i].key >> shift) & 0xFFu]++;
        uint32_t sum = 0;
        for (int b = 0; b < 256; ++b) { uint32_t c = counts[b]; counts[b] = sum; sum += c; }
        for (size_t i = 0; i < n; ++i) dst[counts[(src[i].key >> shift) & 0xFFu]++] = src[i];
        std::swap(src, dst);
    }
    if (src != first) {
        std::memcpy(first, src, n * sizeof(Item16));
    }
}

void bp_cpuid(X86Context* ctx) {
    uint32_t leaf = ctx->eax;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756E6547u; // "Genu"
        ctx->edx = 0x49656E69u; // "ineI"
        ctx->ecx = 0x6C65746Eu; // "ntel"
    } else if (leaf == 1) {
        ctx->eax = 0x0001067Au; // Core 2 / Penryn family
        ctx->ebx = 0x00080800u; // 8 logical CPUs, 64B cacheline
        ctx->ecx = 0x0000E3BDu; // SSE3, SSSE3, SSE4.1, etc.
        ctx->edx = 0xBFEBFBFFu; // Standard Intel Penryn feature mask (FPU..DE..MMX..FXSR..SSE..SSE2)
    } else if (leaf == 0x80000000u) {
        ctx->eax = 0x80000004u;
        ctx->ebx = ctx->ecx = ctx->edx = 0;
    } else if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
        const char brand[49] = "Apple Silicon Native Recomp (Burnout Paradise)  ";
        uint32_t off = (leaf - 0x80000002u) * 16u;
        std::memcpy(&ctx->eax, brand + off + 0, 4);
        std::memcpy(&ctx->ebx, brand + off + 4, 4);
        std::memcpy(&ctx->ecx, brand + off + 8, 4);
        std::memcpy(&ctx->edx, brand + off + 12, 4);
    } else {
        ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    }
}

void bp_rdtsc(X86Context* ctx) {
#if defined(__aarch64__)
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
#else
    uint64_t t = mach_absolute_time();
#endif
    ctx->eax = static_cast<uint32_t>(t);
    ctx->edx = static_cast<uint32_t>(t >> 32);
}

void bp_int(X86Context* /*ctx*/, uint32_t int_num, uint32_t va) {
    std::fprintf(stderr, "[CPU] int 0x%02X at 0x%08X\n", int_num, va);
}

void bp_unimplemented(X86Context* /*ctx*/, uint32_t va, const char* desc) {
    std::fprintf(stderr, "[CPU] UNIMPLEMENTED at 0x%08X: %s\n", va, desc);
}

}  // extern "C"
