#include "emitter.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <vector>

namespace bp {

namespace fs = std::filesystem;

Emitter::Emitter(const PEImage& pe, const CFGAnalyzer& cfg) : pe_(pe), cfg_(cfg) {}

bool Emitter::emit(const std::string& out_dir, int num_chunks) {
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (ec) {
        std::cerr << "Emitter: failed to create directory " << out_dir << ": " << ec.message() << "\n";
        return false;
    }

    const auto& funcs = cfg_.functions();
    if (funcs.empty()) {
        std::cerr << "Emitter: no functions to emit\n";
        return false;
    }

    std::vector<const FunctionInfo*> ordered;
    ordered.reserve(funcs.size());
    for (const auto& [va, fn] : funcs) ordered.push_back(&fn);

    // 1. Emit recomp_funcs.h
    {
        std::ofstream hdr(out_dir + "/recomp_funcs.h");
        hdr << "#pragma once\n"
            << "#include \"x86_context.h\"\n"
            << "#include <stddef.h>\n"
            << "#include <stdint.h>\n"
            << "#if defined(__aarch64__)\n"
            << "#include <arm_neon.h>\n"
            << "#endif\n\n"
            << "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n"
            << "typedef struct {\n"
            << "    uint32_t va;\n"
            << "    BpFunc fn;\n"
            << "} BpFuncEntry;\n\n"
            << "typedef struct {\n"
            << "    uint32_t iat_va;\n"
            << "    uint32_t thunk_id;\n"
            << "    const char* dll_name;\n"
            << "    const char* func_name;\n"
            << "    uint16_t ordinal;\n"
            << "    uint8_t is_ordinal;\n"
            << "} BpImportEntry;\n\n"
            << "extern const uint32_t g_recomp_entry_va;\n"
            << "extern const uint32_t g_recomp_image_base;\n"
            << "extern const uint32_t g_recomp_text_start;\n"
            << "extern const uint32_t g_recomp_text_end;\n"
            << "extern const BpFuncEntry g_recomp_funcs[];\n"
            << "extern const size_t g_recomp_func_count;\n"
            << "extern const BpImportEntry g_recomp_imports[];\n"
            << "extern const size_t g_recomp_import_count;\n\n";

        char line[64];
        for (const auto* fn : ordered) {
            std::snprintf(line, sizeof(line), "void func_%08X(X86Context* ctx);\n", fn->entry_va);
            hdr << line;
        }
        hdr << "\n#ifdef __cplusplus\n}\n#endif\n\n"
            << "#ifdef BP_RECOMP_CHUNK\n"
            << "#define mem_r8(a)      mem_r8_b(_m, (a))\n"
            << "#define mem_r16(a)     mem_r16_b(_m, (a))\n"
            << "#define mem_r32(a)     mem_r32_b(_m, (a))\n"
            << "#define mem_r64(a)     mem_r64_b(_m, (a))\n"
            << "#define mem_r128(a)    mem_r128_b(_m, (a))\n"
            << "#define mem_rf32(a)    mem_rf32_b(_m, (a))\n"
            << "#define mem_rf64(a)    mem_rf64_b(_m, (a))\n"
            << "#define mem_w8(a, v)   mem_w8_b(_m, (a), (v))\n"
            << "#define mem_w16(a, v)  mem_w16_b(_m, (a), (v))\n"
            << "#define mem_w32(a, v)  mem_w32_b(_m, (a), (v))\n"
            << "#define mem_w64(a, v)  mem_w64_b(_m, (a), (v))\n"
            << "#define mem_w128(a, v) mem_w128_b(_m, (a), (v))\n"
            << "#define mem_wf32(a, v) mem_wf32_b(_m, (a), (v))\n"
            << "#define mem_wf64(a, v) mem_wf64_b(_m, (a), (v))\n"
            << "#define push32(c, v)   push32_b((c), _m, (v))\n"
            << "#define pop32(c)       pop32_b((c), _m)\n"
            << "#define push16(c, v)   push16_b((c), _m, (v))\n"
            << "#define pop16(c)       pop16_b((c), _m)\n"
            << "#endif\n";
    }

    // 2. Lift and emit chunked C files
    Lifter lifter(pe_, cfg_);
    num_chunks = std::max(1, std::min<int>(num_chunks, static_cast<int>(ordered.size())));
    size_t per_chunk = (ordered.size() + num_chunks - 1) / num_chunks;

    std::vector<std::string> chunk_files;
    for (int c = 0; c < num_chunks; ++c) {
        size_t begin = static_cast<size_t>(c) * per_chunk;
        if (begin >= ordered.size()) break;
        size_t end = std::min(ordered.size(), begin + per_chunk);

        char fname[64];
        std::snprintf(fname, sizeof(fname), "recomp_%03d.c", c);
        chunk_files.push_back(fname);

        std::ofstream cf(out_dir + "/" + fname);
        cf << "#define BP_RECOMP_CHUNK 1\n#include \"recomp_funcs.h\"\n\n";
        for (size_t i = begin; i < end; ++i) {
            uint32_t va = ordered[i]->entry_va;
            if (va == 0x009AB390u) {
                // Native Apple Silicon hardware memset (exact cdecl ABI)
                cf << "void func_009AB390(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t dst = mem_r32(ctx->esp + 4u);\n"
                   << "    uint8_t val = mem_r8(ctx->esp + 8u);\n"
                   << "    uint32_t len = mem_r32(ctx->esp + 12u);\n"
                   << "    if (len) memset(_m + dst, val, len);\n"
                   << "    ctx->eax = dst;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x009AB760u) {
                // Native Apple Silicon hardware memmove/memcpy (exact cdecl ABI)
                cf << "void func_009AB760(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t dst = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t src = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t len = mem_r32(ctx->esp + 12u);\n"
                   << "    if (len) memmove(_m + dst, _m + src, len);\n"
                   << "    ctx->eax = dst;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x008C2D90u) {
                // Native NEON-vectorizable RWAudioCore float scale: dst[i] = src[i] * gain
                cf << "void func_008C2D90(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t dst_va = ctx->ecx, count = ctx->eax;\n"
                   << "    uint32_t src_va = mem_r32(ctx->esp + 4u);\n"
                   << "    float gain = mem_rf32(ctx->esp + 8u);\n"
                   << "    if ((int32_t)count > 0) {\n"
                   << "        if (dst_va == src_va) {\n"
                   << "            float* __restrict d = (float*)(_m + dst_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] *= gain;\n"
                   << "        } else if (dst_va + count * 4u <= src_va || src_va + count * 4u <= dst_va) {\n"
                   << "            float* __restrict d = (float*)(_m + dst_va);\n"
                   << "            const float* __restrict s = (const float*)(_m + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] = s[i] * gain;\n"
                   << "        } else {\n"
                   << "            float* d = (float*)(_m + dst_va);\n"
                   << "            const float* s = (const float*)(_m + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] = s[i] * gain;\n"
                   << "        }\n"
                   << "    }\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x008CBB80u) {
                // Native NEON-vectorizable RWAudioCore float mix-add: dst[i] += src[i] * gain
                cf << "void func_008CBB80(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t dst_va = ctx->ecx, count = ctx->eax;\n"
                   << "    uint32_t src_va = mem_r32(ctx->esp + 4u);\n"
                   << "    float gain = mem_rf32(ctx->esp + 8u);\n"
                   << "    if ((int32_t)count > 0) {\n"
                   << "        if (dst_va == src_va) {\n"
                   << "            float* __restrict d = (float*)(_m + dst_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += d[i] * gain;\n"
                   << "        } else if (dst_va + count * 4u <= src_va || src_va + count * 4u <= dst_va) {\n"
                   << "            float* __restrict d = (float*)(_m + dst_va);\n"
                   << "            const float* __restrict s = (const float*)(_m + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += s[i] * gain;\n"
                   << "        } else {\n"
                   << "            float* d = (float*)(_m + dst_va);\n"
                   << "            const float* s = (const float*)(_m + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += s[i] * gain;\n"
                   << "        }\n"
                   << "    }\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x008CB0C0u) {
                // Native RWAudioCore 16.16 fixed-point linear-interpolating float resampler (exact cdecl ABI)
                cf << "void func_008CB0C0(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t count      = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t src_va     = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t dst_va     = mem_r32(ctx->esp + 12u);\n"
                   << "    uint32_t int_pos_va = mem_r32(ctx->esp + 16u);\n"
                   << "    uint32_t frac_va    = mem_r32(ctx->esp + 20u);\n"
                   << "    uint32_t step       = mem_r32(ctx->esp + 24u);\n"
                   << "    const float inv65536 = mem_rf32(0x00AE2C8Cu);\n"
                   << "    const float* __restrict src = (const float*)(_m + src_va);\n"
                   << "    float* __restrict dst = (float*)(_m + dst_va);\n"
                   << "    uint32_t pos = mem_r32(int_pos_va);\n"
                   << "    uint32_t frac = mem_r16(frac_va + 2u);\n"
                   << "    for (uint32_t i = 0; i < count; ++i) {\n"
                   << "        float s0 = src[pos];\n"
                   << "        float s1 = src[pos + 1u];\n"
                   << "        dst[i] = s0 + (s1 - s0) * ((float)frac * inv65536);\n"
                   << "        uint32_t next = frac + step;\n"
                   << "        pos += (next >> 16);\n"
                   << "        frac = next & 0xFFFFu;\n"
                   << "    }\n"
                   << "    mem_w32(int_pos_va, pos);\n"
                   << "    mem_w32(frac_va, frac << 16);\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x009106F0u) {
                // Native NEON EALayer3/MP3 32-sample polyphase synthesis filterbank (exact stdcall 2-arg ABI)
                cf << "void func_009106F0(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t ch = ctx->eax;\n"
                   << "    uint32_t state_va = ctx->edx;\n"
                   << "    uint32_t out_va = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t subband_va = mem_r32(ctx->esp + 8u);\n"
                   << "    uint8_t off = (uint8_t)((mem_r8(state_va + ch + 0x38u) - 1u) & 0x0Fu);\n"
                   << "    mem_w8(state_va + ch + 0x38u, off);\n"
                   << "    uint32_t parity = off & 1u;\n"
                   << "    uint32_t inv_parity = parity ^ 1u;\n"
                   << "    uint32_t idx_var = inv_parity + off;\n"
                   << "    uint32_t buf_base = mem_r32(state_va + 0x4Cu) + ((ch * 9u) << 8);\n"
                   << "    uint32_t esi_va = buf_base + ((inv_parity * 9u) << 7);\n"
                   << "    uint32_t ebp_off = ((off + parity) & 0x0Fu) + ((parity * 9u) << 5);\n"
                   << "    uint32_t arg_ecx = buf_base + (ebp_off * 4u);\n"
                   << "    ctx->eax = subband_va;\n"
                   << "    ctx->edx = esi_va + (idx_var * 4u);\n"
                   << "    ctx->ecx = arg_ecx;\n"
                   << "    push32(ctx, arg_ecx);\n"
                   << "    push32(ctx, 0x00910750u); func_0090F470(ctx);\n"
                   << "    ctx->esp += 4u;\n"
                   << "    float* __restrict out = (float*)(_m + out_va);\n"
                   << "    uint32_t a_va = 0x00A4A330u - (idx_var * 4u);\n"
                   << "    uint32_t s_va = esi_va;\n"
                   << "#if defined(__aarch64__)\n"
                   << "    const float32x4_t alt_sign = { 1.0f, -1.0f, 1.0f, -1.0f };\n"
                   << "    for (int i = 0; i < 16; ++i) {\n"
                   << "        const float* a = (const float*)(_m + a_va);\n"
                   << "        const float* s = (const float*)(_m + s_va);\n"
                   << "        float32x4_t acc = vmulq_f32(vld1q_f32(a + 0), vld1q_f32(s + 0));\n"
                   << "        acc = vfmaq_f32(acc, vld1q_f32(a + 4),  vld1q_f32(s + 4));\n"
                   << "        acc = vfmaq_f32(acc, vld1q_f32(a + 8),  vld1q_f32(s + 8));\n"
                   << "        acc = vfmaq_f32(acc, vld1q_f32(a + 12), vld1q_f32(s + 12));\n"
                   << "        out[i] = vaddvq_f32(vmulq_f32(acc, alt_sign));\n"
                   << "        s_va += 64u; a_va += 128u;\n"
                   << "    }\n"
                   << "#else\n"
                   << "    for (int i = 0; i < 16; ++i) {\n"
                   << "        const float* a = (const float*)(_m + a_va);\n"
                   << "        const float* s = (const float*)(_m + s_va);\n"
                   << "        out[i] = a[0]*s[0] - a[1]*s[1] + a[2]*s[2] - a[3]*s[3]\n"
                   << "               + a[4]*s[4] - a[5]*s[5] + a[6]*s[6] - a[7]*s[7]\n"
                   << "               + a[8]*s[8] - a[9]*s[9] + a[10]*s[10] - a[11]*s[11]\n"
                   << "               + a[12]*s[12] - a[13]*s[13] + a[14]*s[14] - a[15]*s[15];\n"
                   << "        s_va += 64u; a_va += 128u;\n"
                   << "    }\n"
                   << "#endif\n"
                   << "    {\n"
                   << "        const float* a = (const float*)(_m + a_va);\n"
                   << "        const float* s = (const float*)(_m + s_va);\n"
                   << "        out[16] = a[0]*s[0] + a[2]*s[2] + a[4]*s[4] + a[6]*s[6]\n"
                   << "                + a[8]*s[8] + a[10]*s[10] + a[12]*s[12] + a[14]*s[14];\n"
                   << "    }\n"
                   << "    s_va -= 64u;\n"
                   << "    a_va = a_va + (idx_var * 8u) - 128u;\n"
                   << "#if defined(__aarch64__)\n"
                   << "    for (int i = 0; i < 15; ++i) {\n"
                   << "        const float* a = (const float*)(_m + a_va);\n"
                   << "        const float* s = (const float*)(_m + s_va);\n"
                   << "        float32x4_t a0 = vrev64q_f32(vld1q_f32(a - 4));  a0 = vextq_f32(a0, a0, 2);\n"
                   << "        float32x4_t a1 = vrev64q_f32(vld1q_f32(a - 8));  a1 = vextq_f32(a1, a1, 2);\n"
                   << "        float32x4_t a2 = vrev64q_f32(vld1q_f32(a - 12)); a2 = vextq_f32(a2, a2, 2);\n"
                   << "        float32x4_t a3 = { a[-13], a[-14], a[-15], a[0] };\n"
                   << "        float32x4_t acc = vmulq_f32(a0, vld1q_f32(s + 0));\n"
                   << "        acc = vfmaq_f32(acc, a1, vld1q_f32(s + 4));\n"
                   << "        acc = vfmaq_f32(acc, a2, vld1q_f32(s + 8));\n"
                   << "        acc = vfmaq_f32(acc, a3, vld1q_f32(s + 12));\n"
                   << "        out[17 + i] = -vaddvq_f32(acc);\n"
                   << "        s_va -= 64u; a_va -= 128u;\n"
                   << "    }\n"
                   << "#else\n"
                   << "    for (int i = 0; i < 15; ++i) {\n"
                   << "        const float* a = (const float*)(_m + a_va);\n"
                   << "        const float* s = (const float*)(_m + s_va);\n"
                   << "        out[17 + i] = -(a[-1]*s[0] + a[-2]*s[1] + a[-3]*s[2] + a[-4]*s[3]\n"
                   << "                      + a[-5]*s[4] + a[-6]*s[5] + a[-7]*s[6] + a[-8]*s[7]\n"
                   << "                      + a[-9]*s[8] + a[-10]*s[9] + a[-11]*s[10] + a[-12]*s[11]\n"
                   << "                      + a[-13]*s[12] + a[-14]*s[13] + a[-15]*s[14] + a[0]*s[15]);\n"
                   << "        s_va -= 64u; a_va -= 128u;\n"
                   << "    }\n"
                   << "#endif\n"
                   << "    ctx->esp += 12u; return;\n"
                   << "}\n\n";
            } else if (va == 0x007CF3C0u) {
                // Native C gather loop: dst[i] = tbl[idx[i]], *p_dst += count * 4 (exact ABI)
                cf << "void func_007CF3C0(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t count = ctx->edx;\n"
                   << "    uint32_t ret_val = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t p_dst_va = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t dst_va = mem_r32(p_dst_va);\n"
                   << "    if (count > 0u) {\n"
                   << "        const uint8_t* __restrict idx = _m + ctx->edi;\n"
                   << "        const uint32_t* __restrict tbl = (const uint32_t*)(_m + ctx->esi);\n"
                   << "        uint32_t* __restrict dst = (uint32_t*)(_m + dst_va);\n"
                   << "        for (uint32_t i = 0; i < count; ++i) dst[i] = tbl[idx[i]];\n"
                   << "    }\n"
                   << "    mem_w32(p_dst_va, dst_va + (count << 2));\n"
                   << "    ctx->eax = ret_val;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x007CF400u) {
                // Native C shader-constant pointer table gatherer (inlines both func_007CF3C0 passes, exact cdecl ABI)
                cf << "void func_007CF400(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t buf_va   = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t table_va = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t desc_va  = mem_r32(ctx->esp + 12u);\n"
                   << "    uint8_t  skip_ext = mem_r8(ctx->esp + 16u);\n"
                   << "    uint32_t n0 = mem_r8(desc_va + 0x27u);\n"
                   << "    uint32_t n1 = mem_r8(desc_va + 0x28u);\n"
                   << "    uint32_t n2 = mem_r8(desc_va + 0x2Au);\n"
                   << "    uint32_t n3 = mem_r8(desc_va + 0x2Bu);\n"
                   << "    uint32_t total = n0 + n1 + ((skip_ext == 0u) ? (n2 + n3) : 0u);\n"
                   << "    uint32_t qwords = (total * 4u + 15u) >> 4;\n"
                   << "    int32_t used_qw = ((int32_t)(mem_r32(buf_va + 0x0Cu) - mem_r32(buf_va + 0x08u))) >> 4;\n"
                   << "    if ((uint32_t)(used_qw + (int32_t)qwords) >= mem_r32(buf_va + 0x18u)) {\n"
                   << "        uint32_t saved_esi = ctx->esi;\n"
                   << "        ctx->esi = buf_va;\n"
                   << "        push32(ctx, qwords);\n"
                   << "        push32(ctx, 0x007CF463u); func_007D1FE0(ctx);\n"
                   << "        ctx->esi = saved_esi;\n"
                   << "    }\n"
                   << "    uint32_t out_start = mem_r32(buf_va + 0x0Cu);\n"
                   << "    mem_w32(buf_va + 0x1Cu, out_start);\n"
                   << "    uint32_t* __restrict dst = (uint32_t*)(_m + out_start);\n"
                   << "    const uint32_t* __restrict tbl = (const uint32_t*)(_m + table_va);\n"
                   << "    uint32_t idx18 = mem_r32(desc_va + 0x18u);\n"
                   << "    if (n0 > 0u) {\n"
                   << "        const uint8_t* p0 = _m + idx18;\n"
                   << "        for (uint32_t i = 0; i < n0; ++i) dst[i] = tbl[p0[i]];\n"
                   << "        dst += n0;\n"
                   << "    }\n"
                   << "    if (skip_ext == 0u && n2 > 0u) {\n"
                   << "        const uint8_t* p2 = _m + mem_r32(desc_va + 0x1Cu);\n"
                   << "        for (uint32_t i = 0; i < n2; ++i) dst[i] = tbl[p2[i]];\n"
                   << "        dst += n2;\n"
                   << "    }\n"
                   << "    if (n1 > 0u) {\n"
                   << "        const uint8_t* p1 = _m + idx18 + mem_r8(desc_va + 0x21u);\n"
                   << "        for (uint32_t i = 0; i < n1; ++i) dst[i] = tbl[p1[i]];\n"
                   << "        dst += n1;\n"
                   << "    }\n"
                   << "    if (skip_ext == 0u && n3 > 0u) {\n"
                   << "        const uint8_t* p3 = _m + mem_r32(desc_va + 0x1Cu) + mem_r8(desc_va + 0x24u);\n"
                   << "        for (uint32_t i = 0; i < n3; ++i) dst[i] = tbl[p3[i]];\n"
                   << "    }\n"
                   << "    uint32_t adv = qwords << 4;\n"
                   << "    uint32_t next_pos = mem_r32(buf_va + 0x10u) + adv;\n"
                   << "    mem_w32(buf_va + 0x10u, next_pos);\n"
                   << "    mem_w32(buf_va + 0x0Cu, next_pos);\n"
                   << "    mem_w32(buf_va + 0x1Cu, 0u);\n"
                   << "    ctx->eax = out_start;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x0090E620u) {
                // Native NEON EALayer3 72-float IMDCT overlap-add + 72-float overlap copy (exact cdecl ABI)
                cf << "void func_0090E620(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    float* __restrict out = (float*)(_m + mem_r32(ctx->esp + 4u));\n"
                   << "    const float* __restrict src = (const float*)(_m + mem_r32(ctx->esp + 8u));\n"
                   << "    float* __restrict ov = (float*)(_m + mem_r32(ctx->esp + 12u));\n"
                   << "#if defined(__aarch64__)\n"
                   << "    for (int i = 0; i < 72; i += 4) {\n"
                   << "        vst1q_f32(out + i, vaddq_f32(vld1q_f32(src + i), vld1q_f32(ov + i)));\n"
                   << "    }\n"
                   << "#else\n"
                   << "    for (int i = 0; i < 72; ++i) out[i] = src[i] + ov[i];\n"
                   << "#endif\n"
                   << "    memcpy(ov, src + 72, 72u * sizeof(float));\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x00956680u) {
                // Native 64-bit std::sort for 16-byte draw-sort keys {uint64_t key; uint64_t payload;} (exact cdecl ABI)
                cf << "void func_00956680(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    bp_sort_u64_16(mem_r32(ctx->esp + 4u), mem_r32(ctx->esp + 8u));\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x0095F640u) {
                // Native NEON 4-way weighted RGB8(48B) -> BGRA8(64B) texture blender (exact cdecl ABI)
                cf << "void func_0095F640(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t dst_va  = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t src0_va = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t src1_va = mem_r32(ctx->esp + 12u);\n"
                   << "    uint32_t src2_va = ctx->ecx;\n"
                   << "    uint32_t src3_va = ctx->eax;\n"
                   << "    uint32_t w0_va   = mem_r32(ctx->esp + 16u);\n"
                   << "    uint32_t w1_va   = mem_r32(ctx->esp + 20u);\n"
                   << "    uint32_t w2_va   = mem_r32(ctx->esp + 24u);\n"
                   << "    uint32_t w3_va   = mem_r32(ctx->esp + 28u);\n"
                   << "    const uint8_t* __restrict s0 = _m + src0_va;\n"
                   << "    const uint8_t* __restrict s1 = _m + src1_va;\n"
                   << "    const uint8_t* __restrict s2 = _m + src2_va;\n"
                   << "    const uint8_t* __restrict s3 = _m + src3_va;\n"
                   << "    uint8_t* __restrict dst = _m + dst_va;\n"
                   << "    const float sc_f  = mem_rf32(0x00A4215Cu);\n"
                   << "    const float mul_f = mem_rf32(0x00A42158u);\n"
                   << "    const float add_f = mem_rf32(0x00A42160u);\n"
                   << "#if defined(__aarch64__)\n"
                   << "    if ((ctx->mxcsr & 0x6000u) == 0u) {\n"
                   << "        float32x4_t vsc  = vdupq_n_f32(sc_f);\n"
                   << "        float32x4_t vmul = vdupq_n_f32(mul_f);\n"
                   << "        float32x4_t vadd = vdupq_n_f32(add_f);\n"
                   << "        float32x4_t k0 = vmulq_f32(vsc, vld1q_f32((const float*)(_m + w0_va)));\n"
                   << "        float32x4_t k1 = vmulq_f32(vsc, vld1q_f32((const float*)(_m + w1_va)));\n"
                   << "        float32x4_t k2 = vmulq_f32(vsc, vld1q_f32((const float*)(_m + w2_va)));\n"
                   << "        float32x4_t k3 = vmulq_f32(vsc, vld1q_f32((const float*)(_m + w3_va)));\n"
                   << "        for (int g = 0; g < 4; ++g) {\n"
                   << "            float f[12];\n"
                   << "            for (int j = 0; j < 3; ++j) {\n"
                   << "                int off = g * 12 + j * 4;\n"
                   << "                uint32x4_t u0 = { s0[off], s0[off+1], s0[off+2], s0[off+3] };\n"
                   << "                uint32x4_t u1 = { s1[off], s1[off+1], s1[off+2], s1[off+3] };\n"
                   << "                uint32x4_t u2 = { s2[off], s2[off+1], s2[off+2], s2[off+3] };\n"
                   << "                uint32x4_t u3 = { s3[off], s3[off+1], s3[off+2], s3[off+3] };\n"
                   << "                float32x4_t sum = vmulq_f32(vcvtq_f32_u32(u0), k0);\n"
                   << "                sum = vfmaq_f32(sum, vcvtq_f32_u32(u1), k1);\n"
                   << "                sum = vfmaq_f32(sum, vcvtq_f32_u32(u2), k2);\n"
                   << "                sum = vfmaq_f32(sum, vcvtq_f32_u32(u3), k3);\n"
                   << "                vst1q_f32(f + j * 4, vmulq_f32(vaddq_f32(sum, vadd), vmul));\n"
                   << "            }\n"
                   << "            float32x4_t q0 = { f[2],  f[1],  f[0],  255.0f };\n"
                   << "            float32x4_t q1 = { f[5],  f[4],  f[3],  255.0f };\n"
                   << "            float32x4_t q2 = { f[8],  f[7],  f[6],  255.0f };\n"
                   << "            float32x4_t q3 = { f[11], f[10], f[9],  255.0f };\n"
                   << "            uint8x8_t lo8 = vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(q0)), vqmovn_s32(vcvtnq_s32_f32(q1))));\n"
                   << "            uint8x8_t hi8 = vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(q2)), vqmovn_s32(vcvtnq_s32_f32(q3))));\n"
                   << "            uint8x16_t packed = vcombine_u8(lo8, hi8);\n"
                   << "            vst1q_u8(dst + g * 16, packed);\n"
                   << "            if (g == 3) vst1q_u8(ctx->xmm[0].u8, packed);\n"
                   << "        }\n"
                   << "        ctx->esp += 4u; return;\n"
                   << "    }\n"
                   << "#endif\n"
                   << "    const float* w0 = (const float*)(_m + w0_va);\n"
                   << "    const float* w1 = (const float*)(_m + w1_va);\n"
                   << "    const float* w2 = (const float*)(_m + w2_va);\n"
                   << "    const float* w3 = (const float*)(_m + w3_va);\n"
                   << "    uint32_t mx = ctx->mxcsr;\n"
                   << "    for (int p = 0; p < 16; ++p) {\n"
                   << "        float ch[3];\n"
                   << "        for (int c = 0; c < 3; ++c) {\n"
                   << "            int idx = p * 3 + c;\n"
                   << "            int lane = idx & 3;\n"
                   << "            float v = ((float)s0[idx] * sc_f) * w0[lane] + ((float)s1[idx] * sc_f) * w1[lane]\n"
                   << "                    + ((float)s2[idx] * sc_f) * w2[lane] + ((float)s3[idx] * sc_f) * w3[lane];\n"
                   << "            ch[c] = (v + add_f) * mul_f;\n"
                   << "        }\n"
                   << "        dst[p * 4 + 0] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)ch[2])));\n"
                   << "        dst[p * 4 + 1] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)ch[1])));\n"
                   << "        dst[p * 4 + 2] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)ch[0])));\n"
                   << "        dst[p * 4 + 3] = 255u;\n"
                   << "    }\n"
                   << "    memcpy(ctx->xmm[0].u8, dst + 48, 16);\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x0095E720u) {
                // Native NEON uint8[16] -> 4x float4 * scale unpacker (exact cdecl ABI)
                cf << "void func_0095E720(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t src_va  = ctx->eax;\n"
                   << "    uint32_t dst0_va = ctx->ecx;\n"
                   << "    uint32_t dst1_va = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t dst2_va = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t dst3_va = mem_r32(ctx->esp + 12u);\n"
                   << "#if defined(__aarch64__)\n"
                   << "    uint8x16_t b = vld1q_u8(_m + src_va);\n"
                   << "    float32x4_t sc = vld1q_f32((const float*)(_m + 0x01101EB0u));\n"
                   << "    uint16x8_t lo16 = vmovl_u8(vget_low_u8(b));\n"
                   << "    uint16x8_t hi16 = vmovl_u8(vget_high_u8(b));\n"
                   << "    vst1q_f32((float*)(_m + dst0_va), vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(lo16))),  sc));\n"
                   << "    vst1q_f32((float*)(_m + dst1_va), vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(lo16))), sc));\n"
                   << "    vst1q_f32((float*)(_m + dst2_va), vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_low_u16(hi16))),  sc));\n"
                   << "    vst1q_f32((float*)(_m + dst3_va), vmulq_f32(vcvtq_f32_u32(vmovl_u16(vget_high_u16(hi16))), sc));\n"
                   << "#else\n"
                   << "    const uint8_t* s = _m + src_va;\n"
                   << "    const float* sc = (const float*)(_m + 0x01101EB0u);\n"
                   << "    float* d0 = (float*)(_m + dst0_va); float* d1 = (float*)(_m + dst1_va);\n"
                   << "    float* d2 = (float*)(_m + dst2_va); float* d3 = (float*)(_m + dst3_va);\n"
                   << "    for (int k = 0; k < 4; ++k) {\n"
                   << "        d0[k] = (float)s[0 + k] * sc[k]; d1[k] = (float)s[4 + k] * sc[k];\n"
                   << "        d2[k] = (float)s[8 + k] * sc[k]; d3[k] = (float)s[12 + k] * sc[k];\n"
                   << "    }\n"
                   << "#endif\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x0095E810u) {
                // Native NEON in-place 3x float4 transform + BGRA8 saturated pack into xmm[0] (exact cdecl ABI)
                cf << "void func_0095E810(X86Context* __restrict ctx) {\n"
                   << "    uint8_t* __restrict _m = g_mem;\n"
                   << "    uint32_t v0_va = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t v1_va = ctx->edi;\n"
                   << "    uint32_t v2_va = ctx->esi;\n"
                   << "    float* f0 = (float*)(_m + v0_va);\n"
                   << "    float* f1 = (float*)(_m + v1_va);\n"
                   << "    float* f2 = (float*)(_m + v2_va);\n"
                   << "#if defined(__aarch64__)\n"
                   << "    float32x4_t add4 = vld1q_f32((const float*)(_m + 0x01101ED0u));\n"
                   << "    float32x4_t mul4 = vld1q_f32((const float*)(_m + 0x01101EC0u));\n"
                   << "    vst1q_f32(f0, vmulq_f32(vaddq_f32(vld1q_f32(f0), add4), mul4));\n"
                   << "    vst1q_f32(f1, vmulq_f32(vaddq_f32(vld1q_f32(f1), add4), mul4));\n"
                   << "    vst1q_f32(f2, vmulq_f32(vaddq_f32(vld1q_f32(f2), add4), mul4));\n"
                   << "    if ((ctx->mxcsr & 0x6000u) == 0u) {\n"
                   << "        float32x4_t q0 = { f0[2], f0[1], f0[0], 255.0f };\n"
                   << "        float32x4_t q1 = { f1[1], f1[0], f0[3], 255.0f };\n"
                   << "        float32x4_t q2 = { f2[0], f1[3], f1[2], 255.0f };\n"
                   << "        float32x4_t q3 = { f2[3], f2[2], f2[1], 255.0f };\n"
                   << "        uint8x8_t lo8 = vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(q0)), vqmovn_s32(vcvtnq_s32_f32(q1))));\n"
                   << "        uint8x8_t hi8 = vqmovun_s16(vcombine_s16(vqmovn_s32(vcvtnq_s32_f32(q2)), vqmovn_s32(vcvtnq_s32_f32(q3))));\n"
                   << "        vst1q_u8(ctx->xmm[0].u8, vcombine_u8(lo8, hi8));\n"
                   << "        ctx->esp += 4u; return;\n"
                   << "    }\n"
                   << "#else\n"
                   << "    const float* add4 = (const float*)(_m + 0x01101ED0u);\n"
                   << "    const float* mul4 = (const float*)(_m + 0x01101EC0u);\n"
                   << "    for (int i = 0; i < 4; ++i) f0[i] = (f0[i] + add4[i]) * mul4[i];\n"
                   << "    for (int i = 0; i < 4; ++i) f1[i] = (f1[i] + add4[i]) * mul4[i];\n"
                   << "    for (int i = 0; i < 4; ++i) f2[i] = (f2[i] + add4[i]) * mul4[i];\n"
                   << "#endif\n"
                   << "    uint32_t mx = ctx->mxcsr;\n"
                   << "    uint8_t* o = ctx->xmm[0].u8;\n"
                   << "    o[0]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f0[2])));\n"
                   << "    o[1]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f0[1])));\n"
                   << "    o[2]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f0[0])));\n"
                   << "    o[3]  = 255u;\n"
                   << "    o[4]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f1[1])));\n"
                   << "    o[5]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f1[0])));\n"
                   << "    o[6]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f0[3])));\n"
                   << "    o[7]  = 255u;\n"
                   << "    o[8]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f2[0])));\n"
                   << "    o[9]  = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f1[3])));\n"
                   << "    o[10] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f1[2])));\n"
                   << "    o[11] = 255u;\n"
                   << "    o[12] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f2[3])));\n"
                   << "    o[13] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f2[2])));\n"
                   << "    o[14] = sat_u8(sat_i16(sse_cvt_f2i_mxcsr(mx, (double)f2[1])));\n"
                   << "    o[15] = 255u;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else {
                cf << lifter.lift_function(*ordered[i]) << "\n";
            }
        }
    }

    // 3. Emit func_table.c
    {
        std::ofstream ft(out_dir + "/func_table.c");
        ft << "#include \"recomp_funcs.h\"\n\n";
        char buf[128];
        std::snprintf(buf, sizeof(buf), "const uint32_t g_recomp_entry_va = 0x%08Xu;\n", pe_.entry_point_va());
        ft << buf;
        std::snprintf(buf, sizeof(buf), "const uint32_t g_recomp_image_base = 0x%08Xu;\n", pe_.image_base());
        ft << buf;
        std::snprintf(buf, sizeof(buf), "const uint32_t g_recomp_text_start = 0x%08Xu;\n", pe_.text_start());
        ft << buf;
        std::snprintf(buf, sizeof(buf), "const uint32_t g_recomp_text_end = 0x%08Xu;\n\n", pe_.text_end());
        ft << buf;

        ft << "const BpFuncEntry g_recomp_funcs[] = {\n";
        for (const auto* fn : ordered) {
            std::snprintf(buf, sizeof(buf), "    { 0x%08Xu, func_%08X },\n", fn->entry_va, fn->entry_va);
            ft << buf;
        }
        ft << "};\n";
        ft << "const size_t g_recomp_func_count = " << ordered.size() << ";\n";
    }

    // 4. Emit iat_table.c
    {
        std::ofstream it(out_dir + "/iat_table.c");
        it << "#include \"recomp_funcs.h\"\n\n";
        it << "const BpImportEntry g_recomp_imports[] = {\n";
        char buf[512];
        for (const auto& imp : pe_.imports()) {
            std::snprintf(buf, sizeof(buf),
                          "    { 0x%08Xu, 0x%08Xu, \"%s\", \"%s\", %u, %u },\n",
                          imp.iat_va, imp.thunk_id, imp.dll_name.c_str(), imp.func_name.c_str(),
                          static_cast<unsigned>(imp.ordinal), imp.is_ordinal ? 1u : 0u);
            it << buf;
        }
        it << "};\n";
        it << "const size_t g_recomp_import_count = " << pe_.imports().size() << ";\n";
    }

    // 5. Emit generated/CMakeLists.txt helper snippet
    {
        std::ofstream cm(out_dir + "/sources.cmake");
        cm << "set(BP_GENERATED_SOURCES\n";
        cm << "    \"${CMAKE_CURRENT_LIST_DIR}/func_table.c\"\n";
        cm << "    \"${CMAKE_CURRENT_LIST_DIR}/iat_table.c\"\n";
        for (const auto& f : chunk_files) {
            cm << "    \"${CMAKE_CURRENT_LIST_DIR}/" << f << "\"\n";
        }
        cm << ")\n";
    }

    // Report
    std::cout << "\n=== LIFT & EMIT SUMMARY ===\n"
              << "  Output dir:         " << out_dir << "\n"
              << "  Chunk files:        " << chunk_files.size() << "\n"
              << "  Functions emitted:  " << ordered.size() << "\n"
              << "  Insns lifted:       " << lifter.total_lifted() << "\n"
              << "  Unhandled types:    " << lifter.unhandled().size() << "\n";

    if (!lifter.unhandled().empty()) {
        std::vector<std::pair<std::string, uint64_t>> uh(lifter.unhandled().begin(), lifter.unhandled().end());
        std::sort(uh.begin(), uh.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::cout << "  --- UNHANDLED MNEMONICS ---\n";
        for (const auto& [m, c] : uh) {
            std::cout << "    " << std::left << std::setw(22) << m << c << "\n";
        }
    }
    return true;
}

}  // namespace bp
