#include "cfg_analyzer.h"
#include "lifter.h"
#include "pe_image.h"

#include <capstone/capstone.h>
#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    uint32_t v = 0; std::memcpy(&v, b.data() + o, 4); return v;
}
uint16_t rd16(const std::vector<uint8_t>& b, size_t o) {
    uint16_t v = 0; std::memcpy(&v, b.data() + o, 2); return v;
}

bool zlib_decompress_buf(const uint8_t* src, size_t src_len, size_t uncomp_len, std::vector<uint8_t>& out) {
    out.resize(uncomp_len);
    uLongf dst_len = static_cast<uLongf>(uncomp_len);
    if (uncompress(out.data(), &dst_len, src, static_cast<uLong>(src_len)) == Z_OK) {
        out.resize(dst_len);
        return true;
    }
    return false;
}

struct AemsModule {
    std::string label;
    uint32_t synth_va = 0;
    std::vector<uint8_t> orig_code;     // Pre-relocation code bytes
    std::vector<uint8_t> patched_code;  // Patched with rel32 to BurnoutParadise.exe host table
    std::vector<uint32_t> r1_rel_offs;  // Offsets inside code where 4-byte E8 displacement is patched
};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "Usage: %s <BurnoutParadise.exe> <game_dir> <out_recomp_aems.c>\n", argv[0]);
        return 1;
    }
    std::string exe_path = argv[1];
    std::string game_dir = argv[2];
    std::string out_path = argv[3];

    bp::PEImage pe;
    if (!pe.load(exe_path)) {
        std::fprintf(stderr, "Failed to load PE: %s\n", exe_path.c_str());
        return 1;
    }

    // Read AEMS host function table at VA 0x00B15598
    std::vector<uint32_t> host_table;
    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t fn_va = 0;
        if (!pe.read_u32(0x00B15598u + i * 4u, fn_va) || !pe.is_in_text(fn_va)) break;
        host_table.push_back(fn_va);
    }
    std::printf("[AEMS] Loaded %zu host AEMS functions from 0x00B15598\n", host_table.size());

    // Build a minimal CFGAnalyzer so Lifter knows the 40 host functions exist
    bp::CFGAnalyzer cfg(pe);
    // Note: Lifter checks cfg_.functions().count(tgt); if not found, it emits bp_call_indirect(ctx, tgt),
    // which ALSO works at O(1) speed! Even better, let's collect host funcs via cfg.analyze() or just let
    // Lifter emit direct func_XXXXXXXX calls by passing them or bp_call_indirect. Let's emit direct calls
    // by post-replacing `bp_call_indirect(ctx, 0x008Bxxxxu)` with `func_008Bxxxx(ctx)` for host_table entries!

    std::vector<AemsModule> mods;
    uint32_t next_synth_va = 0x01300000u;

    auto find_child_ci = [](const fs::path& dir, const std::string& want) -> fs::path {
        std::string want_lo = want;
        std::transform(want_lo.begin(), want_lo.end(), want_lo.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return {};
        for (const auto& ent : fs::directory_iterator(dir, ec)) {
            std::string n = ent.path().filename().string();
            std::string lo = n;
            std::transform(lo.begin(), lo.end(), lo.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lo == want_lo) return ent.path();
        }
        return {};
    };

    fs::path sound_dir = find_child_ci(fs::path(game_dir), "SOUND");
    fs::path aems_dir = sound_dir.empty() ? fs::path() : find_child_ci(sound_dir, "AEMS");
    if (aems_dir.empty() || !fs::is_directory(aems_dir)) {
        std::fprintf(stderr, "[AEMS] Error: could not find SOUND/AEMS directory inside %s\n", game_dir.c_str());
        return 1;
    }

    std::vector<fs::path> bundles;
    for (const auto& ent : fs::directory_iterator(aems_dir)) {
        if (!ent.is_regular_file()) continue;
        std::string fn = ent.path().filename().string();
        std::string lo = fn;
        std::transform(lo.begin(), lo.end(), lo.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lo.size() > 7 && lo.substr(lo.size() - 7) == ".bundle") bundles.push_back(ent.path());
    }
    std::sort(bundles.begin(), bundles.end());

    for (const auto& bp_path : bundles) {
        std::ifstream f(bp_path, std::ios::binary);
        std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
        if (d.size() < 40 || std::memcmp(d.data(), "bnd2", 4) != 0) continue;

        uint32_t n_ent = rd32(d, 16);
        uint32_t ent_off = rd32(d, 20);
        uint32_t d0 = rd32(d, 24);
        uint32_t flags = rd32(d, 36);

        for (uint32_t i = 0; i < n_ent; ++i) {
            size_t eo = ent_off + i * 64u;
            uint32_t usz = rd32(d, eo + 16) & 0x0FFFFFFFu;
            uint32_t csz = rd32(d, eo + 28);
            uint32_t off = d0 + rd32(d, eo + 40);
            uint32_t tid = rd32(d, eo + 56);
            if (tid != 0xA022u) continue;

            std::vector<uint8_t> raw;
            if (flags & 1u) {
                if (!zlib_decompress_buf(d.data() + off, csz, usz, raw)) continue;
            } else {
                raw.assign(d.begin() + off, d.begin() + off + csz);
            }
            if (raw.size() < 0x50 || std::memcmp(raw.data() + 16, "ABKC", 4) != 0) continue;
            std::vector<uint8_t> abkc(raw.begin() + 16, raw.end());

            uint32_t r1_off = rd32(abkc, 0x30);
            uint32_t n1 = rd32(abkc, r1_off);
            std::vector<uint32_t> r1_sites;
            for (uint32_t k = 0; k < n1; ++k) r1_sites.push_back(rd32(abkc, r1_off + 4u + k * 4u));

            uint16_t num_mods = rd16(abkc, 0x0A);
            uint32_t mod_off = rd32(abkc, 0x1C);
            std::vector<uint32_t> mod_cs(num_mods), mod_ce(num_mods);
            uint32_t pos = mod_off;
            for (uint16_t m = 0; m < num_mods; ++m) {
                mod_cs[m] = rd32(abkc, pos + 0x28);
                mod_ce[m] = rd32(abkc, pos + 0x2C);
                uint8_t n24 = abkc[pos + 0x24];
                uint8_t n27 = abkc[pos + 0x27];
                pos += 0x3Cu + static_cast<uint32_t>(n24 + n27) * 4u;
            }

            for (uint16_t m = 0; m < num_mods; ++m) {
                uint32_t cs = mod_cs[m];
                uint32_t ce = mod_ce[m];
                // If another module's code starts inside [cs, ce), clamp to that start
                for (uint16_t o = 0; o < num_mods; ++o) {
                    if (o != m && mod_cs[o] > cs && mod_cs[o] < ce) ce = mod_cs[o];
                }
                AemsModule am;
                am.label = bp_path.filename().string() + "[" + std::to_string(m) + "]";
                am.synth_va = next_synth_va;
                am.orig_code.assign(abkc.begin() + cs, abkc.begin() + ce);
                am.patched_code = am.orig_code;

                for (uint32_t s : r1_sites) {
                    if (s >= cs && s + 4 <= ce) {
                        uint32_t rel = s - cs;
                        uint32_t sym_idx = rd32(am.orig_code, rel);
                        if (sym_idx < host_table.size()) {
                            uint32_t host_va = host_table[sym_idx];
                            uint32_t site_va = am.synth_va + rel;
                            int32_t disp = static_cast<int32_t>(host_va - (site_va + 4u));
                            std::memcpy(am.patched_code.data() + rel, &disp, 4);
                            am.r1_rel_offs.push_back(rel);
                        }
                    }
                }
                pe.inject_code(am.synth_va, am.patched_code);
                next_synth_va = (am.synth_va + static_cast<uint32_t>(am.patched_code.size()) + 0xFFFu) & ~0xFFFu;
                mods.push_back(std::move(am));
            }
        }
    }

    std::printf("[AEMS] Extracted %zu AEMS x86 modules\n", mods.size());

    // Disassemble each AEMS module via BFS from synth_va and lift with Lifter
    csh cs_h = 0;
    if (cs_open(CS_ARCH_X86, CS_MODE_32, &cs_h) != CS_ERR_OK) return 1;
    cs_option(cs_h, CS_OPT_DETAIL, CS_OPT_ON);
    cs_insn* insn = cs_malloc(cs_h);

    bp::Lifter lifter(pe, cfg);
    std::ostringstream out;
    out << "// Auto-generated statically recompiled AEMS audio DSP modules (24 functions)\n";
    out << "#define BP_RECOMP_CHUNK 1\n";
    out << "#include \"recomp_funcs.h\"\n";
    out << "#include <stddef.h>\n";
    out << "#include <stdint.h>\n\n";

    std::set<uint32_t> host_set(host_table.begin(), host_table.end());

    for (size_t idx = 0; idx < mods.size(); ++idx) {
        const auto& am = mods[idx];
        bp::FunctionInfo fn;
        fn.entry_va = am.synth_va;
        uint32_t code_end = am.synth_va + static_cast<uint32_t>(am.patched_code.size());

        std::queue<uint32_t> q;
        q.push(am.synth_va);
        std::set<uint32_t> visited;

        while (!q.empty()) {
            uint32_t va = q.front(); q.pop();
            while (va >= am.synth_va && va < code_end && !visited.count(va)) {
                size_t avail = 0;
                const uint8_t* ptr = pe.ptr_at_va(va, &avail);
                if (!ptr || avail == 0) break;
                uint64_t addr64 = va;
                size_t rem = std::min<size_t>(avail, code_end - va);
                if (!cs_disasm_iter(cs_h, &ptr, &rem, &addr64, insn)) break;

                visited.insert(va);
                fn.insn_vas.insert(va);
                uint32_t next_va = static_cast<uint32_t>(addr64);
                const cs_x86& x86 = insn->detail->x86;

                if (insn->id == X86_INS_RET) break;
                if (insn->id == X86_INS_JMP) {
                    if (x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM) {
                        uint32_t tgt = static_cast<uint32_t>(x86.operands[0].imm);
                        if (tgt >= am.synth_va && tgt < code_end) {
                            fn.local_labels.insert(tgt);
                            q.push(tgt);
                        }
                    }
                    break;
                }
                if (insn->id == X86_INS_JE || insn->id == X86_INS_JNE || insn->id == X86_INS_JB ||
                    insn->id == X86_INS_JAE || insn->id == X86_INS_JBE || insn->id == X86_INS_JA ||
                    insn->id == X86_INS_JS || insn->id == X86_INS_JNS || insn->id == X86_INS_JO ||
                    insn->id == X86_INS_JNO || insn->id == X86_INS_JP || insn->id == X86_INS_JNP ||
                    insn->id == X86_INS_JL || insn->id == X86_INS_JGE || insn->id == X86_INS_JLE ||
                    insn->id == X86_INS_JG || insn->id == X86_INS_JECXZ || insn->id == X86_INS_LOOP ||
                    insn->id == X86_INS_LOOPE || insn->id == X86_INS_LOOPNE) {
                    uint32_t tgt = static_cast<uint32_t>(x86.operands[0].imm);
                    if (tgt >= am.synth_va && tgt < code_end) {
                        fn.local_labels.insert(tgt);
                        q.push(tgt);
                    }
                }
                va = next_va;
            }
        }

        std::string body = lifter.lift_function(fn);
        // Replace `bp_call_indirect(ctx, 0x008Bxxxxu)` for known host_table entries with direct `func_008Bxxxx(ctx)`
        for (uint32_t hva : host_set) {
            char pat[64], rep[64];
            std::snprintf(pat, sizeof(pat), "bp_call_indirect(ctx, 0x%08Xu)", hva);
            std::snprintf(rep, sizeof(rep), "func_%08X(ctx)", hva);
            size_t p = 0;
            while ((p = body.find(pat, p)) != std::string::npos) {
                body.replace(p, std::strlen(pat), rep);
                p += std::strlen(rep);
            }
        }
        out << "// AEMS module #" << idx << ": " << am.label << " (" << am.orig_code.size()
            << " bytes, " << fn.insn_vas.size() << " insns)\n";
        out << "static " << body << "\n";
    }

    cs_free(insn, 1);
    cs_close(&cs_h);

    if (!lifter.unhandled().empty()) {
        std::fprintf(stderr, "[AEMS] WARNING: %zu unhandled mnemonics!\n", lifter.unhandled().size());
        for (const auto& [m, c] : lifter.unhandled()) {
            std::fprintf(stderr, "  %s: %llu\n", m.c_str(), static_cast<unsigned long long>(c));
        }
    }

    // Emit exact masked byte signatures and bp_lookup_aems_func()
    for (size_t idx = 0; idx < mods.size(); ++idx) {
        const auto& am = mods[idx];
        std::vector<uint8_t> mask(am.orig_code.size(), 1);
        for (uint32_t rel : am.r1_rel_offs) {
            for (uint32_t k = 0; k < 4 && rel + k < mask.size(); ++k) mask[rel + k] = 0;
        }
        // Only check up to last reachable instruction (ignore trailing alignment padding)
        size_t cmp_len = am.orig_code.size();
        while (cmp_len > 0 && am.orig_code[cmp_len - 1] == 0x00 && mask[cmp_len - 1] == 1) cmp_len--;

        out << "static const uint8_t g_aems_bytes_" << idx << "[" << cmp_len << "] = {";
        for (size_t i = 0; i < cmp_len; ++i) {
            if (i % 24 == 0) out << "\n    ";
            out << static_cast<unsigned>(mask[i] ? am.orig_code[i] : 0) << ",";
        }
        out << "\n};\n";
        out << "static const uint8_t g_aems_mask_" << idx << "[" << cmp_len << "] = {";
        for (size_t i = 0; i < cmp_len; ++i) {
            if (i % 32 == 0) out << "\n    ";
            out << static_cast<unsigned>(mask[i]) << ",";
        }
        out << "\n};\n";
    }

    out << "\ntypedef struct { const char* name; uint32_t cmp_len; const uint8_t* bytes; const uint8_t* mask; BpFunc fn; } AemsSig;\n";
    out << "static const AemsSig g_aems_sigs[" << mods.size() << "] = {\n";
    for (size_t idx = 0; idx < mods.size(); ++idx) {
        const auto& am = mods[idx];
        std::vector<uint8_t> mask(am.orig_code.size(), 1);
        for (uint32_t rel : am.r1_rel_offs) {
            for (uint32_t k = 0; k < 4 && rel + k < mask.size(); ++k) mask[rel + k] = 0;
        }
        size_t cmp_len = am.orig_code.size();
        while (cmp_len > 0 && am.orig_code[cmp_len - 1] == 0x00 && mask[cmp_len - 1] == 1) cmp_len--;
        char fn_name[32];
        std::snprintf(fn_name, sizeof(fn_name), "func_%08X", am.synth_va);
        out << "    { \"" << am.label << "\", " << cmp_len << "u, g_aems_bytes_" << idx
            << ", g_aems_mask_" << idx << ", " << fn_name << " },\n";
    }
    out << "};\n\n";

    out << "BpFunc bp_lookup_aems_func(const uint8_t* code, uint32_t max_size, const char** out_name) {\n";
    out << "    if (!code || max_size < 16u) return (BpFunc)0;\n";
    out << "    for (size_t i = 0; i < " << mods.size() << "u; ++i) {\n";
    out << "        const AemsSig* s = &g_aems_sigs[i];\n";
    out << "        if (max_size < s->cmp_len) continue;\n";
    out << "        int match = 1;\n";
    out << "        for (uint32_t k = 0; k < s->cmp_len; ++k) {\n";
    out << "            if (s->mask[k] && code[k] != s->bytes[k]) { match = 0; break; }\n";
    out << "        }\n";
    out << "        if (match) {\n";
    out << "            if (out_name) *out_name = s->name;\n";
    out << "            return s->fn;\n";
    out << "        }\n";
    out << "    }\n";
    out << "    return (BpFunc)0;\n";
    out << "}\n";

    std::ofstream ofs(out_path);
    ofs << out.str();
    std::printf("[AEMS] Wrote %s (%llu lifted insns, %zu unhandled)\n",
                out_path.c_str(), static_cast<unsigned long long>(lifter.total_lifted()),
                lifter.unhandled().size());
    return 0;
}
