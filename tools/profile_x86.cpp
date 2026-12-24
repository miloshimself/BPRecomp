// Fast x86-32 PE instruction & control-flow profiler using libcapstone.
// Analyzes BurnoutParadise.exe (or any PE32) to inventory every x86 instruction,
// ISA extension (x87/MMX/SSE/SSE2/SSE3), segment prefix (FS/GS), indirect jumps/calls,
// function entry points, and potential jump tables.

#include <capstone/capstone.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct Section {
    std::string name;
    uint32_t vsize;
    uint32_t va;
    uint32_t rsize;
    uint32_t roff;
    uint32_t chars;
};

static uint16_t rd16(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint16_t>(b[o] | (b[o + 1] << 8));
}
static uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint32_t>(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24));
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: profile_x86 <pe32_file> [out_report.txt]\n";
        return 1;
    }
    std::ifstream f(argv[1], std::ios::binary);
    if (!f) {
        std::cerr << "Failed to open " << argv[1] << "\n";
        return 1;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() < 0x100 || data[0] != 'M' || data[1] != 'Z') {
        std::cerr << "Not a valid PE file\n";
        return 1;
    }

    uint32_t pe_off = rd32(data, 0x3C);
    uint16_t nsect = rd16(data, pe_off + 6);
    uint16_t opt_sz = rd16(data, pe_off + 20);
    uint32_t opt = pe_off + 24;
    uint32_t entry_rva = rd32(data, opt + 16);
    uint32_t image_base = rd32(data, opt + 28);
    uint32_t sect_off = opt + opt_sz;

    std::vector<Section> sections;
    for (uint16_t i = 0; i < nsect; ++i) {
        uint32_t s = sect_off + i * 40;
        char nm[9] = {};
        std::memcpy(nm, &data[s], 8);
        Section sec;
        sec.name = nm;
        sec.vsize = rd32(data, s + 8);
        sec.va = rd32(data, s + 12);
        sec.rsize = rd32(data, s + 16);
        sec.roff = rd32(data, s + 20);
        sec.chars = rd32(data, s + 36);
        sections.push_back(sec);
    }

    csh handle;
    if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle) != CS_ERR_OK) {
        std::cerr << "cs_open failed\n";
        return 1;
    }
    cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON);

    std::unordered_map<std::string, uint64_t> mnemonic_counts;
    std::unordered_map<std::string, uint64_t> group_counts;
    std::unordered_set<uint32_t> direct_call_targets;
    std::unordered_set<uint32_t> prologue_candidates;
    uint64_t total_insns = 0;
    uint64_t decode_failures = 0;
    uint64_t indirect_calls = 0;
    uint64_t indirect_jmps = 0;
    uint64_t fs_accesses = 0;
    uint64_t gs_accesses = 0;
    uint64_t lock_insns = 0;
    uint64_t rep_insns = 0;
    uint64_t ret_insns = 0;
    uint64_t int_insns = 0;

    cs_insn* insn = cs_malloc(handle);

    for (const auto& sec : sections) {
        if (!(sec.chars & 0x20000000) || sec.rsize == 0) continue; // Executable sections only
        uint32_t sec_start = image_base + sec.va;
        uint32_t sec_end = sec_start + std::min(sec.vsize, sec.rsize);
        std::cout << "Scanning executable section " << sec.name
                  << " [0x" << std::hex << sec_start << " - 0x" << sec_end << std::dec
                  << "] (" << (sec_end - sec_start) << " bytes)\n";

        const uint8_t* ptr = data.data() + sec.roff;
        size_t remaining = std::min(sec.vsize, sec.rsize);
        uint64_t addr = sec_start;

        bool prev_pad_or_ret = true;
        while (remaining > 0) {
            if (cs_disasm_iter(handle, &ptr, &remaining, &addr, insn)) {
                total_insns++;
                mnemonic_counts[insn->mnemonic]++;

                uint32_t cur_va = static_cast<uint32_t>(insn->address);
                if (prev_pad_or_ret && insn->id != X86_INS_INT3 && insn->id != X86_INS_NOP) {
                    if (insn->id == X86_INS_PUSH || insn->id == X86_INS_SUB ||
                        insn->id == X86_INS_MOV || insn->id == X86_INS_LEA) {
                        prologue_candidates.insert(cur_va);
                    }
                }
                prev_pad_or_ret = (insn->id == X86_INS_INT3 || insn->id == X86_INS_RET ||
                                   insn->id == X86_INS_NOP || insn->id == X86_INS_JMP);

                if (insn->detail) {
                    const cs_x86& x86 = insn->detail->x86;
                    if (x86.prefix[0] == X86_PREFIX_LOCK) lock_insns++;
                    if (x86.prefix[0] == X86_PREFIX_REP || x86.prefix[0] == X86_PREFIX_REPNE) rep_insns++;
                    if (x86.prefix[1] == X86_PREFIX_FS) fs_accesses++;
                    if (x86.prefix[1] == X86_PREFIX_GS) gs_accesses++;

                    for (uint8_t g = 0; g < insn->detail->groups_count; ++g) {
                        const char* gname = cs_group_name(handle, insn->detail->groups[g]);
                        if (gname) group_counts[gname]++;
                    }

                    if (insn->id == X86_INS_CALL) {
                        if (x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM) {
                            uint32_t tgt = static_cast<uint32_t>(x86.operands[0].imm);
                            if (tgt >= sec_start && tgt < sec_end) direct_call_targets.insert(tgt);
                        } else {
                            indirect_calls++;
                        }
                    } else if (insn->id == X86_INS_JMP) {
                        if (!(x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM)) {
                            indirect_jmps++;
                        }
                    } else if (insn->id == X86_INS_RET || insn->id == X86_INS_RETF) {
                        ret_insns++;
                    } else if (insn->id == X86_INS_INT || insn->id == X86_INS_INTO) {
                        int_insns++;
                    }
                }
            } else {
                decode_failures++;
                ptr++;
                remaining--;
                addr++;
                prev_pad_or_ret = false;
            }
        }
    }

    cs_free(insn, 1);
    cs_close(&handle);

    std::vector<std::pair<std::string, uint64_t>> mnems(mnemonic_counts.begin(), mnemonic_counts.end());
    std::sort(mnems.begin(), mnems.end(), [](auto& a, auto& b) { return a.second > b.second; });

    std::vector<std::pair<std::string, uint64_t>> grps(group_counts.begin(), group_counts.end());
    std::sort(grps.begin(), grps.end(), [](auto& a, auto& b) { return a.second > b.second; });

    std::ostream* out = &std::cout;
    std::ofstream fout;
    if (argc >= 3) {
        fout.open(argv[2]);
        if (fout) out = &fout;
    }

    *out << "=== X86-32 INSTRUCTION PROFILE: " << argv[1] << " ===\n";
    *out << "Entry Point VA:           0x" << std::hex << (image_base + entry_rva) << std::dec << "\n";
    *out << "Total decoded insns:      " << total_insns << "\n";
    *out << "Decode failure bytes:     " << decode_failures << "\n";
    *out << "Unique mnemonics:         " << mnems.size() << "\n";
    *out << "Direct CALL targets:      " << direct_call_targets.size() << "\n";
    *out << "Prologue candidates:      " << prologue_candidates.size() << "\n";
    *out << "Indirect CALLs:           " << indirect_calls << "\n";
    *out << "Indirect JMPs:            " << indirect_jmps << "\n";
    *out << "RET instructions:         " << ret_insns << "\n";
    *out << "FS: segment accesses:     " << fs_accesses << "\n";
    *out << "GS: segment accesses:     " << gs_accesses << "\n";
    *out << "LOCK prefix insns:        " << lock_insns << "\n";
    *out << "REP/REPNE prefix insns:   " << rep_insns << "\n";
    *out << "INT/INTO insns:           " << int_insns << "\n\n";

    *out << "--- ISA / CAPSTONE GROUPS ---\n";
    for (const auto& [g, c] : grps) {
        *out << "  " << std::left << std::setw(24) << g << c << "\n";
    }

    *out << "\n--- ALL MNEMONICS (" << mnems.size() << ") ---\n";
    for (const auto& [m, c] : mnems) {
        *out << "  " << std::left << std::setw(20) << m << c << "\n";
    }

    if (argc >= 3) {
        std::cout << "Wrote full profile to " << argv[2] << " (" << total_insns
                  << " insns, " << mnems.size() << " unique mnemonics, "
                  << direct_call_targets.size() << " direct call targets)\n";
    }
    return 0;
}
