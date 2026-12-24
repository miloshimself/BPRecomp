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
            << "#include <stdint.h>\n\n"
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
        hdr << "\n#ifdef __cplusplus\n}\n#endif\n";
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
        cf << "#include \"recomp_funcs.h\"\n\n";
        for (size_t i = begin; i < end; ++i) {
            uint32_t va = ordered[i]->entry_va;
            if (va == 0x009AB390u) {
                // Native Apple Silicon hardware memset (exact cdecl ABI)
                cf << "void func_009AB390(X86Context* ctx) {\n"
                   << "    uint32_t dst = mem_r32(ctx->esp + 4u);\n"
                   << "    uint8_t val = mem_r8(ctx->esp + 8u);\n"
                   << "    uint32_t len = mem_r32(ctx->esp + 12u);\n"
                   << "    if (len) memset(g_mem + dst, val, len);\n"
                   << "    ctx->eax = dst;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x009AB760u) {
                // Native Apple Silicon hardware memmove/memcpy (exact cdecl ABI)
                cf << "void func_009AB760(X86Context* ctx) {\n"
                   << "    uint32_t dst = mem_r32(ctx->esp + 4u);\n"
                   << "    uint32_t src = mem_r32(ctx->esp + 8u);\n"
                   << "    uint32_t len = mem_r32(ctx->esp + 12u);\n"
                   << "    if (len) memmove(g_mem + dst, g_mem + src, len);\n"
                   << "    ctx->eax = dst;\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x008C2D90u) {
                // Native NEON-vectorizable RWAudioCore float scale: dst[i] = src[i] * gain
                cf << "void func_008C2D90(X86Context* ctx) {\n"
                   << "    uint32_t dst_va = ctx->ecx, count = ctx->eax;\n"
                   << "    uint32_t src_va = mem_r32(ctx->esp + 4u);\n"
                   << "    float gain = mem_rf32(ctx->esp + 8u);\n"
                   << "    if ((int32_t)count > 0) {\n"
                   << "        if (dst_va == src_va) {\n"
                   << "            float* __restrict d = (float*)(g_mem + dst_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] *= gain;\n"
                   << "        } else if (dst_va + count * 4u <= src_va || src_va + count * 4u <= dst_va) {\n"
                   << "            float* __restrict d = (float*)(g_mem + dst_va);\n"
                   << "            const float* __restrict s = (const float*)(g_mem + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] = s[i] * gain;\n"
                   << "        } else {\n"
                   << "            float* d = (float*)(g_mem + dst_va);\n"
                   << "            const float* s = (const float*)(g_mem + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] = s[i] * gain;\n"
                   << "        }\n"
                   << "    }\n"
                   << "    ctx->esp += 4u; return;\n"
                   << "}\n\n";
            } else if (va == 0x008CBB80u) {
                // Native NEON-vectorizable RWAudioCore float mix-add: dst[i] += src[i] * gain
                cf << "void func_008CBB80(X86Context* ctx) {\n"
                   << "    uint32_t dst_va = ctx->ecx, count = ctx->eax;\n"
                   << "    uint32_t src_va = mem_r32(ctx->esp + 4u);\n"
                   << "    float gain = mem_rf32(ctx->esp + 8u);\n"
                   << "    if ((int32_t)count > 0) {\n"
                   << "        if (dst_va == src_va) {\n"
                   << "            float* __restrict d = (float*)(g_mem + dst_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += d[i] * gain;\n"
                   << "        } else if (dst_va + count * 4u <= src_va || src_va + count * 4u <= dst_va) {\n"
                   << "            float* __restrict d = (float*)(g_mem + dst_va);\n"
                   << "            const float* __restrict s = (const float*)(g_mem + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += s[i] * gain;\n"
                   << "        } else {\n"
                   << "            float* d = (float*)(g_mem + dst_va);\n"
                   << "            const float* s = (const float*)(g_mem + src_va);\n"
                   << "            for (uint32_t i = 0; i < count; ++i) d[i] += s[i] * gain;\n"
                   << "        }\n"
                   << "    }\n"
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
