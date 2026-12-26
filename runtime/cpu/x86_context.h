#pragma once

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Flat 4 GiB guest virtual address space (host base pointer)
extern uint8_t* g_mem;

typedef float    bp_v4f   __attribute__((vector_size(16)));
typedef double   bp_v2d   __attribute__((vector_size(16)));
typedef uint32_t bp_v4u32 __attribute__((vector_size(16)));
typedef int32_t  bp_v4i32 __attribute__((vector_size(16)));
typedef uint64_t bp_v2u64 __attribute__((vector_size(16)));
typedef uint16_t bp_v8u16 __attribute__((vector_size(16)));
typedef int16_t  bp_v8i16 __attribute__((vector_size(16)));
typedef uint8_t  bp_v16u8 __attribute__((vector_size(16)));
typedef int8_t   bp_v16i8 __attribute__((vector_size(16)));

typedef union {
    float    f[4];
    double   d[2];
    uint64_t u64[2];
    int64_t  i64[2];
    uint32_t u32[4];
    int32_t  i32[4];
    uint16_t u16[8];
    int16_t  i16[8];
    uint8_t  u8[16];
    int8_t   i8[16];
    bp_v4f   vf;
    bp_v2d   vd;
    bp_v4u32 vu32;
    bp_v4i32 vi32;
    bp_v2u64 vu64;
    bp_v8u16 vu16;
    bp_v8i16 vi16;
    bp_v16u8 vu8;
    bp_v16i8 vi8;
} XmmReg;

typedef union {
    uint64_t u64;
    int64_t  i64;
    uint32_t u32[2];
    int32_t  i32[2];
    uint16_t u16[4];
    int16_t  i16[4];
    uint8_t  u8[8];
    int8_t   i8[8];
    float    f32[2];
} MmxReg;

typedef struct X86Context {
    // General-purpose 32-bit registers
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;

    // Explicit EFLAGS bits
    uint8_t cf, pf, af, zf, sf, of, df;

    // Segment bases (TEB at fs_base)
    uint32_t fs_base;
    uint32_t gs_base;

    // x87 FPU state (MSVC uses 53-bit double precision by default)
    double   st[8];
    int32_t  fpu_top;
    uint16_t fpu_sw;
    uint16_t fpu_cw;
    uint16_t fpu_tw;

    // MMX registers
    MmxReg mm[8];

    // SSE/SSE2 registers
    XmmReg   xmm[8];
    uint32_t mxcsr;

    // Thread ID / runtime bookkeeping
    uint32_t thread_id;
} X86Context;

typedef void (*BpFunc)(X86Context* ctx);

// Runtime dispatch & special instruction handlers (implemented in runtime/cpu/)
void bp_call_indirect(X86Context* ctx, uint32_t target_va);
void bp_jmp_indirect(X86Context* ctx, uint32_t target_va);
void bp_cpuid(X86Context* ctx);
void bp_rdtsc(X86Context* ctx);
void bp_int(X86Context* ctx, uint32_t int_num, uint32_t va);
void bp_unimplemented(X86Context* ctx, uint32_t va, const char* desc);
void bp_sort_u64_16(uint32_t first_va, uint32_t last_va);

// ---- Unaligned-safe flat guest memory access (base-parameterized for restrict no-alias codegen) ----
static inline uint8_t mem_r8_b(const uint8_t* __restrict m, uint32_t addr) {
    return m[addr];
}
static inline uint16_t mem_r16_b(const uint8_t* __restrict m, uint32_t addr) {
    uint16_t v;
    memcpy(&v, m + addr, 2);
    return v;
}
static inline uint32_t mem_r32_b(const uint8_t* __restrict m, uint32_t addr) {
    uint32_t v;
    memcpy(&v, m + addr, 4);
    return v;
}
static inline uint64_t mem_r64_b(const uint8_t* __restrict m, uint32_t addr) {
    uint64_t v;
    memcpy(&v, m + addr, 8);
    return v;
}
static inline XmmReg mem_r128_b(const uint8_t* __restrict m, uint32_t addr) {
    XmmReg v;
    memcpy(&v, m + addr, 16);
    return v;
}
static inline float mem_rf32_b(const uint8_t* __restrict m, uint32_t addr) {
    float v;
    memcpy(&v, m + addr, 4);
    return v;
}
static inline double mem_rf64_b(const uint8_t* __restrict m, uint32_t addr) {
    double v;
    memcpy(&v, m + addr, 8);
    return v;
}
static inline void mem_w8_b(uint8_t* __restrict m, uint32_t addr, uint8_t v) {
    m[addr] = v;
}
static inline void mem_w16_b(uint8_t* __restrict m, uint32_t addr, uint16_t v) {
    memcpy(m + addr, &v, 2);
}
static inline void mem_w32_b(uint8_t* __restrict m, uint32_t addr, uint32_t v) {
    memcpy(m + addr, &v, 4);
}
static inline void mem_w64_b(uint8_t* __restrict m, uint32_t addr, uint64_t v) {
    memcpy(m + addr, &v, 8);
}
static inline void mem_w128_b(uint8_t* __restrict m, uint32_t addr, XmmReg v) {
    memcpy(m + addr, &v, 16);
}
static inline void mem_wf32_b(uint8_t* __restrict m, uint32_t addr, float v) {
    memcpy(m + addr, &v, 4);
}
static inline void mem_wf64_b(uint8_t* __restrict m, uint32_t addr, double v) {
    memcpy(m + addr, &v, 8);
}

static inline void push32_b(X86Context* __restrict ctx, uint8_t* __restrict m, uint32_t v) {
    ctx->esp -= 4u;
    mem_w32_b(m, ctx->esp, v);
}
static inline uint32_t pop32_b(X86Context* __restrict ctx, const uint8_t* __restrict m) {
    uint32_t v = mem_r32_b(m, ctx->esp);
    ctx->esp += 4u;
    return v;
}
static inline void push16_b(X86Context* __restrict ctx, uint8_t* __restrict m, uint16_t v) {
    ctx->esp -= 2u;
    mem_w16_b(m, ctx->esp, v);
}
static inline uint16_t pop16_b(X86Context* __restrict ctx, const uint8_t* __restrict m) {
    uint16_t v = mem_r16_b(m, ctx->esp);
    ctx->esp += 2u;
    return v;
}

static inline uint8_t  mem_r8(uint32_t addr)   { return mem_r8_b(g_mem, addr); }
static inline uint16_t mem_r16(uint32_t addr)  { return mem_r16_b(g_mem, addr); }
static inline uint32_t mem_r32(uint32_t addr)  { return mem_r32_b(g_mem, addr); }
static inline uint64_t mem_r64(uint32_t addr)  { return mem_r64_b(g_mem, addr); }
static inline XmmReg   mem_r128(uint32_t addr) { return mem_r128_b(g_mem, addr); }
static inline float    mem_rf32(uint32_t addr) { return mem_rf32_b(g_mem, addr); }
static inline double   mem_rf64(uint32_t addr) { return mem_rf64_b(g_mem, addr); }
static inline void mem_w8(uint32_t addr, uint8_t v)    { mem_w8_b(g_mem, addr, v); }
static inline void mem_w16(uint32_t addr, uint16_t v)  { mem_w16_b(g_mem, addr, v); }
static inline void mem_w32(uint32_t addr, uint32_t v)  { mem_w32_b(g_mem, addr, v); }
static inline void mem_w64(uint32_t addr, uint64_t v)  { mem_w64_b(g_mem, addr, v); }
static inline void mem_w128(uint32_t addr, XmmReg v)   { mem_w128_b(g_mem, addr, v); }
static inline void mem_wf32(uint32_t addr, float v)    { mem_wf32_b(g_mem, addr, v); }
static inline void mem_wf64(uint32_t addr, double v)   { mem_wf64_b(g_mem, addr, v); }

static inline void     push32(X86Context* ctx, uint32_t v) { push32_b(ctx, g_mem, v); }
static inline uint32_t pop32(X86Context* ctx)              { return pop32_b(ctx, g_mem); }
static inline void     push16(X86Context* ctx, uint16_t v) { push16_b(ctx, g_mem, v); }
static inline uint16_t pop16(X86Context* ctx)              { return pop16_b(ctx, g_mem); }

// ---- Sub-register accessors ----
#define REG_LO8(r)      ((uint8_t)((r) & 0xFFu))
#define REG_HI8(r)      ((uint8_t)(((r) >> 8) & 0xFFu))
#define REG_16(r)       ((uint16_t)((r) & 0xFFFFu))
#define SET_LO8(r, v)   ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
#define SET_HI8(r, v)   ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))
#define SET_16(r, v)    ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))

// ---- Parity lookup (4-insn bitmask) ----
static inline uint8_t bp_parity8(uint8_t v) {
    return (uint8_t)((0x9669u >> ((v ^ (v >> 4)) & 0xFu)) & 1u);
}

static inline uint32_t bp_pack_eflags(const X86Context* ctx) {
    return 0x202u
        | ((uint32_t)(ctx->cf & 1u) << 0)
        | ((uint32_t)(ctx->pf & 1u) << 2)
        | ((uint32_t)(ctx->af & 1u) << 4)
        | ((uint32_t)(ctx->zf & 1u) << 6)
        | ((uint32_t)(ctx->sf & 1u) << 7)
        | ((uint32_t)(ctx->df & 1u) << 10)
        | ((uint32_t)(ctx->of & 1u) << 11);
}

static inline void bp_unpack_eflags(X86Context* ctx, uint32_t f) {
    ctx->cf = (uint8_t)((f >> 0) & 1u);
    ctx->pf = (uint8_t)((f >> 2) & 1u);
    ctx->af = (uint8_t)((f >> 4) & 1u);
    ctx->zf = (uint8_t)((f >> 6) & 1u);
    ctx->sf = (uint8_t)((f >> 7) & 1u);
    ctx->df = (uint8_t)((f >> 10) & 1u);
    ctx->of = (uint8_t)((f >> 11) & 1u);
}

// ---- Flag helpers ----
static inline void flags_logic8(X86Context* c, uint8_t r) {
    c->cf = 0; c->of = 0; c->af = 0;
    c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
}
static inline void flags_logic16(X86Context* c, uint16_t r) {
    c->cf = 0; c->of = 0; c->af = 0;
    c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
}
static inline void flags_logic32(X86Context* c, uint32_t r) {
    c->cf = 0; c->of = 0; c->af = 0;
    c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
}

static inline uint8_t alu_add8(X86Context* c, uint8_t a, uint8_t b, uint8_t ci) {
    uint16_t full = (uint16_t)a + (uint16_t)b + (uint16_t)ci;
    uint8_t r = (uint8_t)full;
    c->cf = (full >> 8) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 7) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
    return r;
}
static inline uint16_t alu_add16(X86Context* c, uint16_t a, uint16_t b, uint8_t ci) {
    uint32_t full = (uint32_t)a + (uint32_t)b + (uint32_t)ci;
    uint16_t r = (uint16_t)full;
    c->cf = (full >> 16) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 15) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_add32(X86Context* c, uint32_t a, uint32_t b, uint8_t ci) {
    uint64_t full = (uint64_t)a + (uint64_t)b + (uint64_t)ci;
    uint32_t r = (uint32_t)full;
    c->cf = (uint8_t)((full >> 32) & 1u);
    c->of = (((~(a ^ b)) & (a ^ r)) >> 31) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}

static inline uint8_t alu_sub8(X86Context* c, uint8_t a, uint8_t b, uint8_t bi) {
    uint16_t full = (uint16_t)a - (uint16_t)b - (uint16_t)bi;
    uint8_t r = (uint8_t)full;
    c->cf = (full >> 8) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 7) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
    return r;
}
static inline uint16_t alu_sub16(X86Context* c, uint16_t a, uint16_t b, uint8_t bi) {
    uint32_t full = (uint32_t)a - (uint32_t)b - (uint32_t)bi;
    uint16_t r = (uint16_t)full;
    c->cf = (full >> 16) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 15) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_sub32(X86Context* c, uint32_t a, uint32_t b, uint8_t bi) {
    uint64_t full = (uint64_t)a - (uint64_t)b - (uint64_t)bi;
    uint32_t r = (uint32_t)full;
    c->cf = (uint8_t)((full >> 32) & 1u);
    c->of = (((a ^ b) & (a ^ r)) >> 31) & 1u;
    c->af = ((a ^ b ^ r) >> 4) & 1u;
    c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}

static inline uint8_t alu_inc8(X86Context* c, uint8_t a) {
    uint8_t old_cf = c->cf;
    uint8_t r = alu_add8(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}
static inline uint16_t alu_inc16(X86Context* c, uint16_t a) {
    uint8_t old_cf = c->cf;
    uint16_t r = alu_add16(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}
static inline uint32_t alu_inc32(X86Context* c, uint32_t a) {
    uint8_t old_cf = c->cf;
    uint32_t r = alu_add32(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}
static inline uint8_t alu_dec8(X86Context* c, uint8_t a) {
    uint8_t old_cf = c->cf;
    uint8_t r = alu_sub8(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}
static inline uint16_t alu_dec16(X86Context* c, uint16_t a) {
    uint8_t old_cf = c->cf;
    uint16_t r = alu_sub16(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}
static inline uint32_t alu_dec32(X86Context* c, uint32_t a) {
    uint8_t old_cf = c->cf;
    uint32_t r = alu_sub32(c, a, 1u, 0);
    c->cf = old_cf;
    return r;
}

// Shifts & Rotates (AF is architecturally undefined after shifts -> zeroing enables dead-flag elimination)
static inline uint8_t alu_shl8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (cnt <= 8u) ? ((v >> (8u - cnt)) & 1u) : 0;
    uint8_t r = (cnt < 8u) ? (uint8_t)(v << cnt) : 0;
    c->of = ((r >> 7) & 1u) ^ c->cf;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
    return r;
}
static inline uint16_t alu_shl16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (cnt <= 16u) ? ((v >> (16u - cnt)) & 1u) : 0;
    uint16_t r = (cnt < 16u) ? (uint16_t)(v << cnt) : 0;
    c->of = ((r >> 15) & 1u) ^ c->cf;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_shl32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (v >> (32u - cnt)) & 1u;
    uint32_t r = v << cnt;
    c->of = ((r >> 31) & 1u) ^ c->cf;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint8_t alu_shr8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (cnt <= 8u) ? ((v >> (cnt - 1u)) & 1u) : 0;
    uint8_t r = (cnt < 8u) ? (uint8_t)(v >> cnt) : 0;
    c->of = (v >> 7) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
    return r;
}
static inline uint16_t alu_shr16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (cnt <= 16u) ? ((v >> (cnt - 1u)) & 1u) : 0;
    uint16_t r = (cnt < 16u) ? (uint16_t)(v >> cnt) : 0;
    c->of = (v >> 15) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_shr32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    c->cf = (v >> (cnt - 1u)) & 1u;
    uint32_t r = v >> cnt;
    c->of = (v >> 31) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint8_t alu_sar8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    int8_t sv = (int8_t)v;
    c->cf = (cnt < 8u) ? (uint8_t)((sv >> (cnt - 1u)) & 1) : (uint8_t)(sv < 0);
    uint8_t r = (cnt < 8u) ? (uint8_t)(sv >> cnt) : (uint8_t)(sv < 0 ? 0xFFu : 0u);
    c->of = 0; c->af = 0; c->zf = (r == 0); c->sf = (r >> 7) & 1u; c->pf = bp_parity8(r);
    return r;
}
static inline uint16_t alu_sar16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    int16_t sv = (int16_t)v;
    c->cf = (cnt < 16u) ? (uint8_t)((sv >> (cnt - 1u)) & 1) : (uint8_t)(sv < 0);
    uint16_t r = (cnt < 16u) ? (uint16_t)(sv >> cnt) : (uint16_t)(sv < 0 ? 0xFFFFu : 0u);
    c->of = 0; c->af = 0; c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_sar32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt &= 31u;
    if (!cnt) return v;
    int32_t sv = (int32_t)v;
    c->cf = (uint8_t)((sv >> (cnt - 1u)) & 1);
    uint32_t r = (uint32_t)(sv >> cnt);
    c->of = 0; c->af = 0; c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}

static inline uint8_t alu_rol8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint8_t s = cnt & 7u;
    uint8_t r = s ? (uint8_t)((v << s) | (v >> (8u - s))) : v;
    c->cf = r & 1u; c->of = ((r >> 7) & 1u) ^ c->cf;
    return r;
}
static inline uint16_t alu_rol16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint8_t s = cnt & 15u;
    uint16_t r = s ? (uint16_t)((v << s) | (v >> (16u - s))) : v;
    c->cf = r & 1u; c->of = ((r >> 15) & 1u) ^ c->cf;
    return r;
}
static inline uint32_t alu_rol32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint32_t r = (v << cnt) | (v >> (32u - cnt));
    c->cf = r & 1u; c->of = ((r >> 31) & 1u) ^ c->cf;
    return r;
}
static inline uint8_t alu_ror8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint8_t s = cnt & 7u;
    uint8_t r = s ? (uint8_t)((v >> s) | (v << (8u - s))) : v;
    c->cf = (r >> 7) & 1u; c->of = ((r >> 7) ^ (r >> 6)) & 1u;
    return r;
}
static inline uint16_t alu_ror16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint8_t s = cnt & 15u;
    uint16_t r = s ? (uint16_t)((v >> s) | (v << (16u - s))) : v;
    c->cf = (r >> 15) & 1u; c->of = ((r >> 15) ^ (r >> 14)) & 1u;
    return r;
}
static inline uint32_t alu_ror32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return v;
    uint32_t r = (v >> cnt) | (v << (32u - cnt));
    c->cf = (r >> 31) & 1u; c->of = ((r >> 31) ^ (r >> 30)) & 1u;
    return r;
}
static inline uint8_t alu_rcl8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 9u;
    if (!cnt) return v;
    uint32_t w = ((uint32_t)c->cf << 8) | (uint32_t)v;
    w = ((w << cnt) | (w >> (9u - cnt))) & 0x1FFu;
    c->cf = (uint8_t)((w >> 8) & 1u);
    uint8_t r = (uint8_t)w;
    c->of = ((r >> 7) & 1u) ^ c->cf;
    return r;
}
static inline uint16_t alu_rcl16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 17u;
    if (!cnt) return v;
    uint32_t w = ((uint32_t)c->cf << 16) | (uint32_t)v;
    w = ((w << cnt) | (w >> (17u - cnt))) & 0x1FFFFu;
    c->cf = (uint8_t)((w >> 16) & 1u);
    uint16_t r = (uint16_t)w;
    c->of = ((r >> 15) & 1u) ^ c->cf;
    return r;
}
static inline uint8_t alu_rcr8(X86Context* c, uint8_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 9u;
    if (!cnt) return v;
    uint32_t w = ((uint32_t)c->cf << 8) | (uint32_t)v;
    w = ((w >> cnt) | (w << (9u - cnt))) & 0x1FFu;
    c->cf = (uint8_t)((w >> 8) & 1u);
    uint8_t r = (uint8_t)w;
    c->of = ((r >> 7) ^ (r >> 6)) & 1u;
    return r;
}
static inline uint16_t alu_rcr16(X86Context* c, uint16_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 17u;
    if (!cnt) return v;
    uint32_t w = ((uint32_t)c->cf << 16) | (uint32_t)v;
    w = ((w >> cnt) | (w << (17u - cnt))) & 0x1FFFFu;
    c->cf = (uint8_t)((w >> 16) & 1u);
    uint16_t r = (uint16_t)w;
    c->of = ((r >> 15) ^ (r >> 14)) & 1u;
    return r;
}
static inline uint32_t alu_rcl32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 33u;
    if (!cnt) return v;
    uint64_t w = ((uint64_t)c->cf << 32) | (uint64_t)v;
    w = ((w << cnt) | (w >> (33u - cnt))) & 0x1FFFFFFFFULL;
    c->cf = (uint8_t)((w >> 32) & 1u);
    uint32_t r = (uint32_t)w;
    c->of = ((r >> 31) & 1u) ^ c->cf;
    return r;
}
static inline uint32_t alu_rcr32(X86Context* c, uint32_t v, uint8_t cnt) {
    cnt = (cnt & 31u) % 33u;
    if (!cnt) return v;
    uint64_t w = ((uint64_t)c->cf << 32) | (uint64_t)v;
    w = ((w >> cnt) | (w << (33u - cnt))) & 0x1FFFFFFFFULL;
    c->cf = (uint8_t)((w >> 32) & 1u);
    uint32_t r = (uint32_t)w;
    c->of = ((r >> 31) ^ (r >> 30)) & 1u;
    return r;
}
static inline uint16_t alu_shld16(X86Context* c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return dst;
    uint32_t combined = ((uint32_t)dst << 16) | (uint32_t)src;
    uint16_t r = (cnt <= 16u) ? (uint16_t)((combined << cnt) >> 16) : (uint16_t)(src << (cnt - 16u));
    c->cf = (cnt <= 16u) ? ((dst >> (16u - cnt)) & 1u) : ((src >> (32u - cnt)) & 1u);
    c->of = ((r >> 15) ^ (dst >> 15)) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint16_t alu_shrd16(X86Context* c, uint16_t dst, uint16_t src, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return dst;
    uint32_t combined = ((uint32_t)src << 16) | (uint32_t)dst;
    uint16_t r = (cnt <= 16u) ? (uint16_t)(combined >> cnt) : (uint16_t)(src >> (cnt - 16u));
    c->cf = (cnt <= 16u) ? ((dst >> (cnt - 1u)) & 1u) : ((src >> (cnt - 17u)) & 1u);
    c->of = ((r >> 15) ^ (dst >> 15)) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 15) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_shld32(X86Context* c, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return dst;
    c->cf = (dst >> (32u - cnt)) & 1u;
    uint32_t r = (dst << cnt) | (src >> (32u - cnt));
    c->of = ((r >> 31) ^ (dst >> 31)) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline uint32_t alu_shrd32(X86Context* c, uint32_t dst, uint32_t src, uint8_t cnt) {
    cnt &= 31u; if (!cnt) return dst;
    c->cf = (dst >> (cnt - 1u)) & 1u;
    uint32_t r = (dst >> cnt) | (src << (32u - cnt));
    c->of = ((r >> 31) ^ (dst >> 31)) & 1u;
    c->af = 0; c->zf = (r == 0); c->sf = (r >> 31) & 1u; c->pf = bp_parity8((uint8_t)r);
    return r;
}
static inline void alu_rdtsc(X86Context* c) {
#if defined(__aarch64__)
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    c->eax = (uint32_t)t;
    c->edx = (uint32_t)(t >> 32);
#else
    bp_rdtsc(c);
#endif
}

// ---- x87 FPU helpers ----
static inline double* fpu_reg(X86Context* c, int i) {
    return &c->st[(c->fpu_top + i) & 7];
}
static inline void fpu_push(X86Context* c, double v) {
    c->fpu_top = (c->fpu_top - 1) & 7;
    c->st[c->fpu_top] = v;
}
static inline double fpu_pop(X86Context* c) {
    double v = c->st[c->fpu_top];
    c->fpu_top = (c->fpu_top + 1) & 7;
    return v;
}
static inline uint16_t fpu_get_sw(const X86Context* c) {
    return (uint16_t)((c->fpu_sw & ~0x3800u) | (((uint16_t)(c->fpu_top & 7)) << 11));
}
static inline void fpu_cmp(X86Context* c, double a, double b) {
    c->fpu_sw &= (uint16_t)~0x4500u;
    if (isnan(a) || isnan(b)) {
        c->fpu_sw |= 0x4500u; // C3=1, C2=1, C0=1
    } else if (a < b) {
        c->fpu_sw |= 0x0100u; // C0=1
    } else if (a == b) {
        c->fpu_sw |= 0x4000u; // C3=1
    }
}
static inline void fpu_cmpi(X86Context* c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (isnan(a) || isnan(b)) {
        c->zf = 1; c->pf = 1; c->cf = 1;
    } else if (a < b) {
        c->zf = 0; c->pf = 0; c->cf = 1;
    } else if (a == b) {
        c->zf = 1; c->pf = 0; c->cf = 0;
    } else {
        c->zf = 0; c->pf = 0; c->cf = 0;
    }
}
static inline double fpu_round_cw(const X86Context* c, double v) {
    switch ((c->fpu_cw >> 10) & 3u) {
        case 0: return rint(v);
        case 1: return floor(v);
        case 2: return ceil(v);
        case 3: return trunc(v);
    }
    return rint(v);
}
static inline int64_t fpu_to_i64(const X86Context* c, double v) {
    double r = fpu_round_cw(c, v);
    if (isnan(r) || r < -9223372036854775808.0 || r >= 9223372036854775808.0) return INT64_MIN;
    return (int64_t)r;
}
static inline int32_t fpu_to_i32(const X86Context* c, double v) {
    double r = fpu_round_cw(c, v);
    if (isnan(r) || r < -2147483648.0 || r > 2147483647.0) return INT32_MIN;
    return (int32_t)r;
}
static inline int16_t fpu_to_i16(const X86Context* c, double v) {
    double r = fpu_round_cw(c, v);
    if (isnan(r) || r < -32768.0 || r > 32767.0) return INT16_MIN;
    return (int16_t)r;
}
static inline int16_t fpu_trunc_to_i16(double v) {
    double r = trunc(v);
    if (isnan(r) || r < -32768.0 || r > 32767.0) return INT16_MIN;
    return (int16_t)r;
}
static inline int32_t fpu_trunc_to_i32(double v) {
    double r = trunc(v);
    if (isnan(r) || r < -2147483648.0 || r > 2147483647.0) return INT32_MIN;
    return (int32_t)r;
}
static inline int64_t fpu_trunc_to_i64(double v) {
    double r = trunc(v);
    if (isnan(r) || r < -9223372036854775808.0 || r >= 9223372036854775808.0) return INT64_MIN;
    return (int64_t)r;
}

// IEEE-754 80-bit x87 extended precision <-> 64-bit double conversion
static inline double fpu_load_f80(uint32_t addr) {
    uint64_t mant = mem_r64(addr);
    uint16_t se = mem_r16(addr + 8u);
    uint64_t sign = (uint64_t)(se >> 15) << 63;
    int32_t exp = (int32_t)(se & 0x7FFFu);
    uint64_t bits = 0;
    if (exp == 0x7FFF) {
        if ((mant & 0x7FFFFFFFFFFFFFFFULL) == 0) {
            bits = sign | 0x7FF0000000000000ULL; // +/- Inf
        } else {
            uint64_t payload = (mant >> 11) & 0x000FFFFFFFFFFFFFULL;
            if (payload == 0) payload = 0x0008000000000000ULL;
            bits = sign | 0x7FF8000000000000ULL | payload; // QNaN preserving sign
        }
    } else if (exp == 0 && mant == 0) {
        bits = sign; // +/- 0.0
    } else {
        int32_t d_exp = exp - 16383 + 1023;
        if (exp == 0) d_exp = -16382 + 1023;
        // Normalize if integer bit (bit 63) is 0
        if (mant != 0 && (mant & 0x8000000000000000ULL) == 0) {
            int lz = __builtin_clzll(mant);
            mant <<= lz;
            d_exp -= lz;
        }
        if (d_exp >= 2047) {
            bits = sign | 0x7FF0000000000000ULL; // Overflow -> +/- Inf
        } else if (d_exp <= 0) {
            int shift = 11 + (1 - d_exp);
            if (shift >= 64) {
                bits = sign; // Underflow -> +/- 0.0
            } else {
                uint64_t sub = mant >> shift;
                bits = sign | (sub & 0x000FFFFFFFFFFFFFULL);
            }
        } else {
            uint64_t frac = (mant >> 11) & 0x000FFFFFFFFFFFFFULL;
            // Round to nearest even
            uint64_t rem = mant & 0x7FFULL;
            if (rem > 0x400ULL || (rem == 0x400ULL && (frac & 1ULL))) {
                frac++;
                if (frac == 0x0010000000000000ULL) {
                    frac = 0;
                    d_exp++;
                    if (d_exp >= 2047) { d_exp = 2047; }
                }
            }
            bits = sign | ((uint64_t)d_exp << 52) | frac;
        }
    }
    double out;
    memcpy(&out, &bits, 8);
    return out;
}

static inline void fpu_store_f80(uint32_t addr, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, 8);
    uint16_t sign = (uint16_t)((bits >> 63) << 15);
    int32_t d_exp = (int32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFULL;
    uint16_t se = 0;
    uint64_t mant = 0;
    if (d_exp == 0x7FF) {
        se = (uint16_t)(sign | 0x7FFFu);
        if (frac == 0) mant = 0x8000000000000000ULL; // Inf
        else mant = 0xC000000000000000ULL | (frac << 11); // QNaN
    } else if (d_exp == 0) {
        if (frac == 0) {
            se = sign;
            mant = 0;
        } else {
            int lz = __builtin_clzll(frac) - 11;
            int32_t e80 = -1022 - lz + 16383;
            se = (uint16_t)(sign | (uint16_t)e80);
            mant = frac << (11 + lz);
        }
    } else {
        se = (uint16_t)(sign | (uint16_t)(d_exp - 1023 + 16383));
        mant = 0x8000000000000000ULL | (frac << 11);
    }
    mem_w64(addr, mant);
    mem_w16(addr + 8u, se);
}

static inline double fpu_prem_helper(X86Context* c, double a, double b, bool ieee) {
    c->fpu_sw &= (uint16_t)~0x4700u; // Clear C0, C1, C2, C3
    if (ieee) {
        int quo = 0;
        double res = remquo(a, b, &quo);
        if (isfinite(a) && isfinite(b) && b != 0.0) {
            unsigned uq = (unsigned)(quo < 0 ? -quo : quo);
            if (uq & 4u) c->fpu_sw |= 0x0100u; // C0 = Q2
            if (uq & 2u) c->fpu_sw |= 0x4000u; // C3 = Q1
            if (uq & 1u) c->fpu_sw |= 0x0200u; // C1 = Q0
        }
        return res;
    }
    double res = fmod(a, b);
    if (isfinite(a) && isfinite(b) && b != 0.0) {
        double qd = trunc(a / b);
        if (isfinite(qd)) {
            double qm = fabs(fmod(qd, 8.0));
            unsigned uq = (isfinite(qm) && qm >= 0.0 && qm < 8.0) ? (unsigned)qm : 0u;
            if (uq & 4u) c->fpu_sw |= 0x0100u; // C0 = Q2
            if (uq & 2u) c->fpu_sw |= 0x4000u; // C3 = Q1
            if (uq & 1u) c->fpu_sw |= 0x0200u; // C1 = Q0
        }
    }
    return res;
}

static inline double fpu_scale_helper(double st0, double st1) {
    if (isnan(st0) || isnan(st1)) return st0 + st1;
    if (isinf(st1)) {
        if (st1 > 0.0) return (st0 == 0.0) ? NAN : (signbit(st0) ? -INFINITY : INFINITY);
        return isinf(st0) ? NAN : (signbit(st0) ? -0.0 : 0.0);
    }
    double t = trunc(st1);
    int e = (t > 65536.0) ? 65536 : (t < -65536.0 ? -65536 : (int)t);
    return ldexp(st0, e);
}

static inline void fpu_xtract_helper(X86Context* c) {
    double v = *fpu_reg(c, 0);
    if (isnan(v)) {
        *fpu_reg(c, 0) = v;
        fpu_push(c, v);
        return;
    }
    if (v == 0.0) {
        *fpu_reg(c, 0) = -INFINITY;
        fpu_push(c, v); // preserves +/-0.0
        return;
    }
    if (isinf(v)) {
        *fpu_reg(c, 0) = INFINITY;
        fpu_push(c, v); // preserves +/-Inf
        return;
    }
    int e = 0;
    double m = frexp(v, &e);
    *fpu_reg(c, 0) = (double)(e - 1);
    fpu_push(c, m * 2.0);
}

static inline int32_t sse_cvtt_f2i(float v) {
    float r = truncf(v);
    if (isnan(r) || r < -2147483648.0f || r >= 2147483648.0f) return INT32_MIN;
    return (int32_t)r;
}
static inline int32_t sse_cvtt_d2i(double v) {
    double r = trunc(v);
    if (isnan(r) || r < -2147483648.0 || r >= 2147483648.0) return INT32_MIN;
    return (int32_t)r;
}

// ---- SSE scalar comparison helper ----
static inline void sse_comis(X86Context* c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    if (isnan(a) || isnan(b)) {
        c->zf = 1; c->pf = 1; c->cf = 1;
    } else if (a < b) {
        c->zf = 0; c->pf = 0; c->cf = 1;
    } else if (a == b) {
        c->zf = 1; c->pf = 0; c->cf = 0;
    } else {
        c->zf = 0; c->pf = 0; c->cf = 0;
    }
}

static inline int32_t sse_cvt_f2i_mxcsr(uint32_t mxcsr, double v) {
    double r;
    switch ((mxcsr >> 13) & 3u) {
        case 0: r = rint(v); break;
        case 1: r = floor(v); break;
        case 2: r = ceil(v); break;
        default: r = trunc(v); break;
    }
    if (isnan(r) || r < -2147483648.0 || r > 2147483647.0) return INT32_MIN;
    return (int32_t)r;
}

static inline int16_t sat_i16(int32_t v) {
    return v > 32767 ? 32767 : (v < -32768 ? -32768 : (int16_t)v);
}
static inline int8_t sat_i8(int32_t v) {
    return v > 127 ? 127 : (v < -128 ? -128 : (int8_t)v);
}
static inline uint8_t sat_u8(int32_t v) {
    return v > 255 ? 255 : (v < 0 ? 0 : (uint8_t)v);
}
static inline uint16_t sat_u16(int32_t v) {
    return v > 65535 ? 65535 : (v < 0 ? 0 : (uint16_t)v);
}

static inline uint32_t sse_cmp_f32(float a, float b, int pred) {
    bool res = false;
    switch (pred & 7) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (isnan(a) || isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = (!isnan(a) && !isnan(b)); break;
    }
    return res ? 0xFFFFFFFFu : 0u;
}
static inline uint64_t sse_cmp_f64(double a, double b, int pred) {
    bool res = false;
    switch (pred & 7) {
        case 0: res = (a == b); break;
        case 1: res = (a < b); break;
        case 2: res = (a <= b); break;
        case 3: res = (isnan(a) || isnan(b)); break;
        case 4: res = !(a == b); break;
        case 5: res = !(a < b); break;
        case 6: res = !(a <= b); break;
        case 7: res = (!isnan(a) && !isnan(b)); break;
    }
    return res ? 0xFFFFFFFFFFFFFFFFULL : 0ULL;
}

static inline bp_v4f sse_minps(bp_v4f a, bp_v4f b) {
#if defined(__aarch64__)
    return (bp_v4f)vbslq_f32(vcltq_f32((float32x4_t)a, (float32x4_t)b), (float32x4_t)a, (float32x4_t)b);
#else
    XmmReg ra, rb, rr; ra.vf = a; rb.vf = b;
    for (int i = 0; i < 4; ++i) rr.f[i] = (ra.f[i] < rb.f[i]) ? ra.f[i] : rb.f[i];
    return rr.vf;
#endif
}
static inline bp_v4f sse_maxps(bp_v4f a, bp_v4f b) {
#if defined(__aarch64__)
    return (bp_v4f)vbslq_f32(vcgtq_f32((float32x4_t)a, (float32x4_t)b), (float32x4_t)a, (float32x4_t)b);
#else
    XmmReg ra, rb, rr; ra.vf = a; rb.vf = b;
    for (int i = 0; i < 4; ++i) rr.f[i] = (ra.f[i] > rb.f[i]) ? ra.f[i] : rb.f[i];
    return rr.vf;
#endif
}
static inline bp_v2d sse_minpd(bp_v2d a, bp_v2d b) {
#if defined(__aarch64__)
    return (bp_v2d)vbslq_f64(vcltq_f64((float64x2_t)a, (float64x2_t)b), (float64x2_t)a, (float64x2_t)b);
#else
    XmmReg ra, rb, rr; ra.vd = a; rb.vd = b;
    for (int i = 0; i < 2; ++i) rr.d[i] = (ra.d[i] < rb.d[i]) ? ra.d[i] : rb.d[i];
    return rr.vd;
#endif
}
static inline bp_v2d sse_maxpd(bp_v2d a, bp_v2d b) {
#if defined(__aarch64__)
    return (bp_v2d)vbslq_f64(vcgtq_f64((float64x2_t)a, (float64x2_t)b), (float64x2_t)a, (float64x2_t)b);
#else
    XmmReg ra, rb, rr; ra.vd = a; rb.vd = b;
    for (int i = 0; i < 2; ++i) rr.d[i] = (ra.d[i] > rb.d[i]) ? ra.d[i] : rb.d[i];
    return rr.vd;
#endif
}
static inline bp_v4f sse_sqrtps(bp_v4f s) {
#if defined(__aarch64__)
    return (bp_v4f)vsqrtq_f32((float32x4_t)s);
#else
    XmmReg rs, rr; rs.vf = s;
    for (int i = 0; i < 4; ++i) rr.f[i] = sqrtf(rs.f[i]);
    return rr.vf;
#endif
}
static inline bp_v4u32 sse_cmpps(bp_v4f a, bp_v4f b, int pred) {
#if defined(__aarch64__)
    float32x4_t va = (float32x4_t)a, vb = (float32x4_t)b;
    switch (pred & 7) {
        case 0: return (bp_v4u32)vceqq_f32(va, vb);
        case 1: return (bp_v4u32)vcltq_f32(va, vb);
        case 2: return (bp_v4u32)vcleq_f32(va, vb);
        case 3: return (bp_v4u32)vmvnq_u32(vandq_u32(vceqq_f32(va, va), vceqq_f32(vb, vb)));
        case 4: return (bp_v4u32)vmvnq_u32(vceqq_f32(va, vb));
        case 5: return (bp_v4u32)vmvnq_u32(vcltq_f32(va, vb));
        case 6: return (bp_v4u32)vmvnq_u32(vcleq_f32(va, vb));
        default: return (bp_v4u32)vandq_u32(vceqq_f32(va, va), vceqq_f32(vb, vb));
    }
#else
    XmmReg ra, rb, rr; ra.vf = a; rb.vf = b;
    for (int i = 0; i < 4; ++i) rr.u32[i] = sse_cmp_f32(ra.f[i], rb.f[i], pred);
    return rr.vu32;
#endif
}
static inline uint32_t sse_movmskps(bp_v4u32 v) {
#if defined(__aarch64__)
    const uint32x4_t bit = { 1u, 2u, 4u, 8u };
    return vaddvq_u32(vandq_u32((uint32x4_t)vshrq_n_s32((int32x4_t)v, 31), bit));
#else
    XmmReg rv; rv.vu32 = v;
    return ((rv.u32[0]>>31)&1u) | (((rv.u32[1]>>31)&1u)<<1) | (((rv.u32[2]>>31)&1u)<<2) | (((rv.u32[3]>>31)&1u)<<3);
#endif
}

// ---- Atomic helpers (ARM64 alignment-safe) ----
extern volatile uint32_t g_bp_unaligned_atomic_lock;
static inline void bp_spin_lock(void) {
    while (__atomic_exchange_n(&g_bp_unaligned_atomic_lock, 1u, __ATOMIC_ACQUIRE) != 0u) {}
}
static inline void bp_spin_unlock(void) {
    __atomic_store_n(&g_bp_unaligned_atomic_lock, 0u, __ATOMIC_RELEASE);
}

static inline uint32_t atomic_xchg32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_exchange_n((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t old = mem_r32(addr);
    mem_w32(addr, val);
    bp_spin_unlock();
    return old;
}
static inline uint32_t atomic_add32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_fetch_add((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t old = mem_r32(addr);
    mem_w32(addr, old + val);
    bp_spin_unlock();
    return old;
}
static inline uint32_t atomic_sub32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_fetch_sub((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t old = mem_r32(addr);
    mem_w32(addr, old - val);
    bp_spin_unlock();
    return old;
}
static inline uint32_t atomic_and32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_and_fetch((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t r = mem_r32(addr) & val;
    mem_w32(addr, r);
    bp_spin_unlock();
    return r;
}
static inline uint32_t atomic_or32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_or_fetch((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t r = mem_r32(addr) | val;
    mem_w32(addr, r);
    bp_spin_unlock();
    return r;
}
static inline uint32_t atomic_xor32(uint32_t addr, uint32_t val) {
    if ((addr & 3u) == 0u) {
        return __atomic_xor_fetch((uint32_t*)(g_mem + addr), val, __ATOMIC_SEQ_CST);
    }
    bp_spin_lock();
    uint32_t r = mem_r32(addr) ^ val;
    mem_w32(addr, r);
    bp_spin_unlock();
    return r;
}
static inline uint32_t atomic_xadd32(uint32_t addr, uint32_t val) {
    return atomic_add32(addr, val);
}
static inline uint32_t atomic_cmpxchg32(X86Context* c, uint32_t addr, uint32_t desired) {
    uint32_t expected = c->eax;
    if ((addr & 3u) == 0u) {
        uint32_t cur = expected;
        if (__atomic_compare_exchange_n((uint32_t*)(g_mem + addr), &cur, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            (void)alu_sub32(c, expected, expected, 0);
            return expected;
        }
        (void)alu_sub32(c, expected, cur, 0);
        c->eax = cur;
        return cur;
    }
    bp_spin_lock();
    uint32_t cur = mem_r32(addr);
    if (cur == expected) {
        mem_w32(addr, desired);
        bp_spin_unlock();
        (void)alu_sub32(c, expected, expected, 0);
    } else {
        bp_spin_unlock();
        (void)alu_sub32(c, expected, cur, 0);
        c->eax = cur;
    }
    return cur;
}
static inline void atomic_cmpxchg8b(X86Context* c, uint32_t addr) {
    uint64_t expected = ((uint64_t)c->edx << 32) | (uint64_t)c->eax;
    uint64_t desired  = ((uint64_t)c->ecx << 32) | (uint64_t)c->ebx;
    if ((addr & 7u) == 0u) {
        if (__atomic_compare_exchange_n((uint64_t*)(g_mem + addr), &expected, desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            c->zf = 1;
        } else {
            c->zf = 0;
            c->eax = (uint32_t)expected;
            c->edx = (uint32_t)(expected >> 32);
        }
        return;
    }
    bp_spin_lock();
    uint64_t cur = mem_r64(addr);
    if (cur == expected) {
        mem_w64(addr, desired);
        c->zf = 1;
    } else {
        c->zf = 0;
        c->eax = (uint32_t)cur;
        c->edx = (uint32_t)(cur >> 32);
    }
    bp_spin_unlock();
}

#ifdef __cplusplus
}
#endif
