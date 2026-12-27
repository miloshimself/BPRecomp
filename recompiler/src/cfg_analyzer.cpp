#include "cfg_analyzer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <queue>

namespace bp {

CFGAnalyzer::CFGAnalyzer(const PEImage& pe) : pe_(pe) {
    if (cs_open(CS_ARCH_X86, CS_MODE_32, &cs_) == CS_ERR_OK) {
        cs_option(cs_, CS_OPT_DETAIL, CS_OPT_ON);
        cs_buf_ = cs_malloc(cs_);
    }
}

CFGAnalyzer::~CFGAnalyzer() {
    if (cs_buf_) cs_free(cs_buf_, 1);
    if (cs_) cs_close(&cs_);
}

static bool is_conditional_jmp(uint32_t id) {
    switch (id) {
        case X86_INS_JA: case X86_INS_JAE: case X86_INS_JB: case X86_INS_JBE:
        case X86_INS_JCXZ: case X86_INS_JECXZ: case X86_INS_JE: case X86_INS_JG:
        case X86_INS_JGE: case X86_INS_JL: case X86_INS_JLE: case X86_INS_JNE:
        case X86_INS_JNO: case X86_INS_JNP: case X86_INS_JNS: case X86_INS_JO:
        case X86_INS_JP: case X86_INS_JS:
        case X86_INS_LOOP: case X86_INS_LOOPE: case X86_INS_LOOPNE:
            return true;
        default:
            return false;
    }
}

static bool is_bogus_user_insn(uint32_t id) {
    // Instructions that never appear in real MSVC 8.0 Win32 user-mode game code
    switch (id) {
        case X86_INS_IN: case X86_INS_OUT: case X86_INS_INSB: case X86_INS_INSW: case X86_INS_INSD:
        case X86_INS_OUTSB: case X86_INS_OUTSW: case X86_INS_OUTSD:
        case X86_INS_HLT: case X86_INS_CLI: case X86_INS_STI: case X86_INS_IRET: case X86_INS_IRETD:
        case X86_INS_SYSCALL: case X86_INS_SYSRET: case X86_INS_SYSENTER: case X86_INS_SYSEXIT:
        case X86_INS_INVD: case X86_INS_WBINVD: case X86_INS_INVLPG: case X86_INS_LGDT: case X86_INS_LIDT:
        case X86_INS_SGDT: case X86_INS_SIDT: case X86_INS_LLDT: case X86_INS_SLDT: case X86_INS_LTR:
        case X86_INS_LMSW: case X86_INS_SMSW: case X86_INS_CLTS: case X86_INS_ARPL: case X86_INS_BOUND:
        case X86_INS_AAA: case X86_INS_AAD: case X86_INS_AAM: case X86_INS_AAS: case X86_INS_DAA: case X86_INS_DAS:
        case X86_INS_LJMP: case X86_INS_LCALL: case X86_INS_RETF: case X86_INS_INTO:
        case X86_INS_INT1: case X86_INS_SALC: case X86_INS_LES: case X86_INS_LDS: case X86_INS_LSS:
        case X86_INS_LFS: case X86_INS_LGS: case X86_INS_ENTER: case X86_INS_UD0: case X86_INS_UD1:
        case X86_INS_XABORT: case X86_INS_XBEGIN: case X86_INS_XEND: case X86_INS_XTEST:
            return true;
        default:
            return false;
    }
}

bool CFGAnalyzer::decode_one(uint32_t va, DecodedInsn& out) {
    auto it = insns_.find(va);
    if (it != insns_.end()) {
        out = it->second;
        return true;
    }
    if (!pe_.is_in_text(va)) return false;

    size_t avail = 0;
    const uint8_t* ptr = pe_.ptr_at_va(va, &avail);
    if (!ptr || avail == 0) return false;
    size_t max_len = std::min<size_t>(avail, pe_.text_end() - va);
    if (max_len == 0) return false;

    uint64_t addr = va;
    const uint8_t* p = ptr;
    size_t rem = max_len;
    if (!cs_disasm_iter(cs_, &p, &rem, &addr, cs_buf_)) {
        return false;
    }

    out = DecodedInsn{};
    out.va = va;
    out.size = static_cast<uint8_t>(cs_buf_->size);
    out.id = cs_buf_->id;
    out.mnemonic = cs_buf_->mnemonic;
    out.op_str = cs_buf_->op_str;
    std::memcpy(out.bytes, cs_buf_->bytes, std::min<size_t>(out.size, 16));

    const cs_x86& x86 = cs_buf_->detail->x86;
    if (out.id == X86_INS_CALL) {
        out.is_call = true;
        if (x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM) {
            out.has_imm_target = true;
            out.imm_target = static_cast<uint32_t>(x86.operands[0].imm);
        } else {
            out.is_indirect_call = true;
        }
    } else if (out.id == X86_INS_JMP) {
        out.is_branch = true;
        if (x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM) {
            out.has_imm_target = true;
            out.imm_target = static_cast<uint32_t>(x86.operands[0].imm);
        } else {
            out.is_indirect_jmp = true;
            // Check for switch jump table: jmp dword ptr [reg*4 + disp32]
            if (x86.op_count == 1 && x86.operands[0].type == X86_OP_MEM) {
                const auto& m = x86.operands[0].mem;
                if (m.scale == 4 && m.index != X86_REG_INVALID && m.base == X86_REG_INVALID && m.disp > 0) {
                    out.switch_table_va = static_cast<uint32_t>(m.disp);
                }
            }
        }
    } else if (is_conditional_jmp(out.id)) {
        out.is_branch = true;
        out.is_cond_branch = true;
        if (x86.op_count == 1 && x86.operands[0].type == X86_OP_IMM) {
            out.has_imm_target = true;
            out.imm_target = static_cast<uint32_t>(x86.operands[0].imm);
        }
    } else if (out.id == X86_INS_RET) {
        out.is_ret = true;
    }

    insns_[va] = out;
    return true;
}

bool CFGAnalyzer::looks_like_valid_func_start(uint32_t va) {
    if (!pe_.is_in_text(va)) return false;
    if (jump_table_addrs_.count(va)) return false;

    uint8_t b0 = 0;
    if (!pe_.read_u8(va, b0)) return false;
    if (b0 == 0xCC || b0 == 0x00) return false;

    // Decode first few sequential instructions; reject if any bogus/privileged opcode or decode failure
    uint32_t cur = va;
    for (int step = 0; step < 6; ++step) {
        size_t avail = 0;
        const uint8_t* ptr = pe_.ptr_at_va(cur, &avail);
        if (!ptr || cur >= pe_.text_end()) return false;
        size_t rem = std::min<size_t>(avail, pe_.text_end() - cur);
        uint64_t addr = cur;
        if (!cs_disasm_iter(cs_, &ptr, &rem, &addr, cs_buf_)) return false;
        if (is_bogus_user_insn(cs_buf_->id) || cs_buf_->id == X86_INS_INT3) return false;
        if (cs_buf_->id == X86_INS_RET || cs_buf_->id == X86_INS_JMP) return true;
        cur = static_cast<uint32_t>(addr);
    }
    return true;
}

void CFGAnalyzer::discover_switch_table(uint32_t jmp_va, const DecodedInsn& insn, std::vector<uint32_t>& out_targets) {
    uint32_t tbl = insn.switch_table_va;
    if (tbl == 0 || !pe_.is_valid_va(tbl)) return;

    auto is_valid_case = [&](uint32_t entry_va, uint32_t& target_out) -> bool {
        if (!pe_.read_u32(entry_va, target_out)) return false;
        if (!pe_.is_in_text(target_out)) return false;
        int64_t diff = static_cast<int64_t>(target_out) - static_cast<int64_t>(jmp_va);
        if (diff < -65536 || diff > 65536) return false;
        uint8_t tb = 0;
        if (!pe_.read_u8(target_out, tb) || tb == 0xCC) return false;
        return true;
    };

    auto record_slot = [&](uint32_t entry_va, uint32_t target) {
        out_targets.push_back(target);
        if (pe_.is_in_text(entry_va)) {
            for (uint32_t k = 0; k < 4; ++k) {
                uint32_t slot_byte = entry_va + k;
                jump_table_addrs_.insert(slot_byte);
                if (!confirmed_func_entries_.count(slot_byte)) {
                    func_entries_.erase(slot_byte);
                    functions_.erase(slot_byte);
                }
            }
        }
    };

    // Walk forward: index 0, 1, 2, ... (and if index 0 fails, try 1-based tables like CRT memcpy.asm `jmp [tbl + eax*4]` where eax in 1..3)
    constexpr uint32_t MAX_CASES = 512;
    uint32_t target = 0;
    uint32_t start_i = 0;
    if (!is_valid_case(tbl, target)) {
        if (is_valid_case(tbl + 4, target)) {
            start_i = 1;
        }
    }
    for (uint32_t i = start_i; i < MAX_CASES; ++i) {
        uint32_t entry_va = tbl + i * 4;
        if (i > start_i && confirmed_func_entries_.count(entry_va)) break;
        if (!is_valid_case(entry_va, target)) break;
        if (i > start_i && func_entries_.count(entry_va)) {
            // A speculative .rdata/.data seed can land inside an inline jump table.
            // Keep the boundary unless the slot and its successor are both valid
            // nearby code pointers, continuing the run already seen.
            uint32_t next_target = 0;
            if (i + 1 >= MAX_CASES || !is_valid_case(entry_va + 4, next_target)) break;
        }
        record_slot(entry_va, target);
    }

    // Walk backward: index -1, -2, ... (handles CRT memcpy/memmove `neg ecx; jmp [tbl + ecx*4]`!)
    constexpr uint32_t MAX_NEG_CASES = 64;
    if (start_i == 0) {
        for (uint32_t i = 1; i <= MAX_NEG_CASES; ++i) {
            if (tbl < i * 4) break;
            uint32_t entry_va = tbl - i * 4;
            if (confirmed_func_entries_.count(entry_va)) break;
            if (!is_valid_case(entry_va, target)) break;
            if (func_entries_.count(entry_va)) {
                uint32_t prev_target = 0;
                if (i + 1 > MAX_NEG_CASES || tbl < (i + 1) * 4 ||
                    !is_valid_case(entry_va - 4, prev_target)) break;
            }
            record_slot(entry_va, target);
        }
    }

    if (!out_targets.empty()) {
        stats_.switch_tables_resolved++;
        stats_.switch_targets_total += out_targets.size();
    }
}

void CFGAnalyzer::trace_function(uint32_t entry_va, std::vector<uint32_t>& new_func_queue) {
    if (functions_.count(entry_va)) return;

    FunctionInfo fn;
    fn.entry_va = entry_va;
    auto exp_it = pe_.export_names().find(entry_va);
    if (exp_it != pe_.export_names().end()) {
        fn.name = exp_it->second;
    } else {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "sub_%08X", entry_va);
        fn.name = buf;
    }

    // Find next known function boundary above entry_va as a soft ceiling for fallthrough/tail-call heuristics
    auto next_it = func_entries_.upper_bound(entry_va);
    uint32_t soft_next_func = (next_it != func_entries_.end()) ? *next_it : pe_.text_end();

    std::queue<uint32_t> work;
    std::unordered_set<uint32_t> visited;
    work.push(entry_va);

    while (!work.empty()) {
        uint32_t va = work.front();
        work.pop();

        while (pe_.is_in_text(va) && !visited.count(va)) {
            // Stop if we hit inline jump table data
            if (jump_table_addrs_.count(va)) break;

            DecodedInsn insn;
            if (!decode_one(va, insn)) break;
            if (is_bogus_user_insn(insn.id)) break;
            if (insn.id == X86_INS_INT3) {
                // Inline __debugbreak() inside a function (single 0xCC followed by valid code before next function)
                uint8_t next_b = 0xCC;
                uint32_t after_va = va + insn.size;
                if (after_va < soft_next_func && !func_entries_.count(after_va) &&
                    pe_.read_u8(after_va, next_b) && next_b != 0xCC && next_b != 0x90) {
                    visited.insert(va);
                    fn.insn_vas.insert(va);
                    va = after_va;
                    continue;
                }
                break;
            }

            visited.insert(va);
            fn.insn_vas.insert(va);

            uint32_t next_va = va + insn.size;

            if (insn.is_call) {
                if (insn.has_imm_target && pe_.is_in_text(insn.imm_target)) {
                    // Special case: PIC `call $+5` is NOT a separate function!
                    if (insn.imm_target != next_va) {
                        confirmed_func_entries_.insert(insn.imm_target);
                        if (!func_entries_.count(insn.imm_target)) {
                            func_entries_.insert(insn.imm_target);
                            new_func_queue.push_back(insn.imm_target);
                            // Refresh soft ceiling if a closer function was discovered
                            auto ni = func_entries_.upper_bound(entry_va);
                            soft_next_func = (ni != func_entries_.end()) ? *ni : pe_.text_end();
                        }
                    }
                }
                // Check for noreturn CRT/fatal calls? Still continue tracing fallthrough unless int3 follows.
                va = next_va;
                continue;
            }

            if (insn.is_ret || insn.id == X86_INS_UD2) {
                break;
            }

            if (insn.is_branch) {
                if (insn.is_cond_branch && insn.has_imm_target && pe_.is_in_text(insn.imm_target)) {
                    fn.local_labels.insert(insn.imm_target);
                    if (!visited.count(insn.imm_target)) work.push(insn.imm_target);
                    va = next_va;
                    continue;
                }
                if (!insn.is_cond_branch && insn.has_imm_target && pe_.is_in_text(insn.imm_target)) {
                    uint32_t tgt = insn.imm_target;
                    // Is this an unconditional tail-call to another function or a local jump?
                    bool is_tail = false;
                    if (tgt != entry_va && func_entries_.count(tgt)) {
                        is_tail = true;
                    } else if (tgt < entry_va || tgt >= soft_next_func) {
                        // Crosses another known function boundary -> treat as tail call if far or already a function
                        int64_t dist = std::abs(static_cast<int64_t>(tgt) - static_cast<int64_t>(va));
                        if (dist > 4096 || (tgt >= soft_next_func && soft_next_func < pe_.text_end())) {
                            is_tail = true;
                        }
                    }
                    if (is_tail) {
                        fn.tail_call_targets.insert(tgt);
                        confirmed_func_entries_.insert(tgt);
                        if (!func_entries_.count(tgt)) {
                            func_entries_.insert(tgt);
                            new_func_queue.push_back(tgt);
                        }
                    } else {
                        fn.local_labels.insert(tgt);
                        if (!visited.count(tgt)) work.push(tgt);
                    }
                    break;
                }
                if (insn.is_indirect_jmp) {
                    // Check if indirect jmp is an IAT thunk (`jmp dword ptr [iat_va]`)
                    if (insn.switch_table_va != 0) {
                        std::vector<uint32_t> targets;
                        discover_switch_table(va, insn, targets);
                        if (!targets.empty()) {
                            insns_[va].switch_targets = targets;
                            fn.switch_tables[va] = targets;
                            for (uint32_t t : targets) {
                                fn.local_labels.insert(t);
                                if (!visited.count(t)) work.push(t);
                            }
                        }
                    }
                    break;
                }
                break;
            }

            // Fallthrough
            va = next_va;
        }
    }

    if (!fn.insn_vas.empty()) {
        uint32_t last_va = *fn.insn_vas.rbegin();
        fn.end_va = last_va + insns_[last_va].size;
        functions_[entry_va] = std::move(fn);
    }
}

bool CFGAnalyzer::analyze() {
    if (!cs_) return false;
    stats_ = CFGStats{};
    stats_.text_total_bytes = pe_.text_end() - pe_.text_start();

    std::vector<uint32_t> queue;

    // 1. Seed Entry Point
    confirmed_func_entries_.insert(pe_.entry_point_va());
    func_entries_.insert(pe_.entry_point_va());
    queue.push_back(pe_.entry_point_va());

    // 2. Seed all Exported symbols
    for (const auto& exp : pe_.exports()) {
        if (pe_.is_in_text(exp.va)) {
            confirmed_func_entries_.insert(exp.va);
            if (func_entries_.insert(exp.va).second) {
                queue.push_back(exp.va);
            }
        }
    }

    // 3. Seed all direct CALL targets in .text (fast linear scan for E8 rel32 where preceded/followed cleanly)
    // Wait: better to do exact recursive descent first, THEN add .rdata/.data pointer seeds!
    // Pass A: Recursive descent from Entry Point + Exports
    size_t qidx = 0;
    while (qidx < queue.size()) {
        trace_function(queue[qidx++], queue);
    }
    std::cout << "[CFG] Pass 1 (Entry + Exports recursive): " << functions_.size() << " functions\n";

    // Pass B: Scan .rdata (4-byte aligned) and .data (2-byte aligned for CRT math tables) for pointers into .text
    for (const auto& sec : pe_.sections()) {
        if (sec.name != ".rdata" && sec.name != ".data") continue;
        uint32_t end = sec.va + std::min(sec.virtual_size, sec.raw_size);
        uint32_t stride = (sec.name == ".data") ? 2u : 4u;
        for (uint32_t p = sec.va; p + 4 <= end; p += stride) {
            if (pe_.is_in_pe_metadata(p)) continue;
            uint32_t val = 0;
            if (!pe_.read_u32(p, val)) continue;
            if (!pe_.is_in_text(val)) continue;
            if (func_entries_.count(val)) continue;
            if (jump_table_addrs_.count(val)) continue;
            // Require either 16-byte alignment OR preceded by int3/ret/nop/jmp OR standard MSVC prologue
            // OR (in .rdata pointer tables like _xi_a/_xc_a/vtables) not already inside a decoded function.
            uint8_t prev = 0;
            bool aligned_or_after_pad = ((val & 0xF) == 0);
            if (!aligned_or_after_pad && val > pe_.text_start() && pe_.read_u8(val - 1, prev)) {
                aligned_or_after_pad = (prev == 0xCC || prev == 0x90 || prev == 0xC3);
            }
            if (!aligned_or_after_pad && val >= pe_.text_start() + 3) {
                uint8_t p3 = 0;
                if (pe_.read_u8(val - 3, p3) && p3 == 0xC2) aligned_or_after_pad = true; // ret imm16
            }
            if (!aligned_or_after_pad && val >= pe_.text_start() + 5) {
                uint8_t p5 = 0;
                if (pe_.read_u8(val - 5, p5) && p5 == 0xE9) aligned_or_after_pad = true; // jmp rel32
            }
            if (!aligned_or_after_pad && val >= pe_.text_start() + 6) {
                uint8_t p6 = 0, p5 = 0;
                if (pe_.read_u8(val - 6, p6) && pe_.read_u8(val - 5, p5) && p6 == 0xFF && p5 == 0x25) {
                    aligned_or_after_pad = true; // jmp [iat]
                }
            }
            if (!aligned_or_after_pad) {
                // Also accept standard MSVC function prologues (push ebp; mov ebp,esp OR sub esp,imm OR push esi/ebx/edi/ecx)
                uint8_t b0 = 0, b1 = 0, b2 = 0;
                if (pe_.read_u8(val, b0) && pe_.read_u8(val + 1, b1) && pe_.read_u8(val + 2, b2)) {
                    if ((b0 == 0x55 && b1 == 0x8B && b2 == 0xEC) ||
                        (b0 == 0x83 && b1 == 0xEC) ||
                        (b0 == 0x81 && b1 == 0xEC) ||
                        (b0 == 0x6A && b2 == 0x68)) {
                        aligned_or_after_pad = true;
                    }
                }
            }
            if (!aligned_or_after_pad && sec.name == ".rdata" && !insns_.count(val)) {
                uint32_t adj_prev = 1, adj_next = 1;
                bool has_prev = (p >= sec.va + 4) && pe_.read_u32(p - 4, adj_prev);
                bool has_next = (p + 8 <= end) && pe_.read_u32(p + 4, adj_next);
                if ((has_prev && (adj_prev == 0 || pe_.is_in_text(adj_prev))) ||
                    (has_next && (adj_next == 0 || pe_.is_in_text(adj_next)))) {
                    aligned_or_after_pad = true;
                }
            }
            if (aligned_or_after_pad && looks_like_valid_func_start(val)) {
                func_entries_.insert(val);
                queue.push_back(val);
                stats_.data_ref_seeds++;
            }
        }
    }
    while (qidx < queue.size()) {
        trace_function(queue[qidx++], queue);
    }
    std::cout << "[CFG] Pass 2 (+ .rdata/.data pointers: " << stats_.data_ref_seeds
              << " seeds): " << functions_.size() << " functions\n";

    // Pass 2.5: Scan already-decoded instructions for 32-bit immediates pointing to function starts
    // (catches CRT fallbacks, thread entry procs, WndProc, atexit/callback pointers loaded via mov/push imm32!)
    size_t imm_seeds = 0;
    bool found_new = true;
    while (found_new) {
        found_new = false;
        std::vector<uint32_t> candidates;
        for (const auto& [iva, ins] : insns_) {
            if (ins.is_branch || ins.is_call) continue;
            // Re-decode detail only for instructions that can carry a 32-bit immediate (size >= 5)
            if (ins.size < 5) continue;
            size_t avail = 0;
            const uint8_t* ptr = pe_.ptr_at_va(iva, &avail);
            if (!ptr) continue;
            size_t rem = std::min<size_t>(avail, pe_.text_end() - iva);
            uint64_t addr = iva;
            if (!cs_disasm_iter(cs_, &ptr, &rem, &addr, cs_buf_)) continue;
            const cs_x86& x86 = cs_buf_->detail->x86;
            for (uint8_t k = 0; k < x86.op_count; ++k) {
                if (x86.operands[k].type != X86_OP_IMM) continue;
                uint32_t imm = static_cast<uint32_t>(x86.operands[k].imm);
                if (!pe_.is_in_text(imm)) continue;
                if (func_entries_.count(imm) || jump_table_addrs_.count(imm)) continue;
                // Check it starts cleanly after ret/int3/nop or on 16-byte boundary or standard prologue
                bool ok_boundary = ((imm & 0xF) == 0);
                if (!ok_boundary && imm > pe_.text_start()) {
                    uint8_t prev = 0;
                    if (pe_.read_u8(imm - 1, prev) && (prev == 0xCC || prev == 0x90 || prev == 0xC3)) ok_boundary = true;
                    // Also `ret imm16` (C2 xx xx) is 3 bytes before imm, `jmp rel32` (E9 ...) is 5 bytes before imm
                    uint8_t prev3 = 0, prev5 = 0;
                    if (!ok_boundary && imm >= pe_.text_start() + 3 && pe_.read_u8(imm - 3, prev3) && prev3 == 0xC2) ok_boundary = true;
                    if (!ok_boundary && imm >= pe_.text_start() + 5 && pe_.read_u8(imm - 5, prev5) && prev5 == 0xE9) ok_boundary = true;
                }
                if (ok_boundary && looks_like_valid_func_start(imm)) {
                    candidates.push_back(imm);
                }
            }
        }
        for (uint32_t imm : candidates) {
            if (func_entries_.insert(imm).second) {
                queue.push_back(imm);
                imm_seeds++;
                found_new = true;
            }
        }
        while (qidx < queue.size()) {
            trace_function(queue[qidx++], queue);
        }
    }
    std::cout << "[CFG] Pass 2.5 (+ inline imm32 code pointers: " << imm_seeds
              << " seeds): " << functions_.size() << " functions\n";

    // Pass C: Scan for direct CALL rel32 from already-known gaps / aligned functions preceded by CC/90/C3
    // Build byte-coverage bitmap over .text
    std::vector<uint8_t> covered(stats_.text_total_bytes, 0);
    auto mark_covered = [&](const FunctionInfo& fn) {
        for (uint32_t iva : fn.insn_vas) {
            uint8_t sz = insns_[iva].size;
            for (uint8_t k = 0; k < sz; ++k) {
                uint32_t off = (iva - pe_.text_start()) + k;
                if (off < covered.size()) covered[off] = 1;
            }
        }
    };
    for (const auto& [_, fn] : functions_) mark_covered(fn);
    for (uint32_t jt : jump_table_addrs_) {
        if (pe_.is_in_text(jt)) covered[jt - pe_.text_start()] = 2;
    }

    // Gap sweep: find uncovered code starting immediately after CC/90 padding on 16-byte boundaries
    for (uint32_t off = 0; off + 4 < covered.size(); ++off) {
        if (covered[off] != 0) continue;
        uint32_t va = pe_.text_start() + off;
        uint8_t b = 0;
        if (!pe_.read_u8(va, b) || b == 0xCC || b == 0x90) continue;
        bool boundary = (off == 0) || ((va & 0xF) == 0);
        if (!boundary) {
            uint8_t prev = 0;
            if (pe_.read_u8(va - 1, prev) && prev == 0xCC) boundary = true;
        }
        if (boundary && !func_entries_.count(va) && looks_like_valid_func_start(va)) {
            func_entries_.insert(va);
            queue.push_back(va);
            stats_.gap_functions_added++;
            while (qidx < queue.size()) {
                uint32_t fva = queue[qidx++];
                trace_function(fva, queue);
                auto fit = functions_.find(fva);
                if (fit != functions_.end()) mark_covered(fit->second);
            }
        }
    }
    std::cout << "[CFG] Pass 3 (+ gap sweep: " << stats_.gap_functions_added
              << " functions): " << functions_.size() << " total functions\n";

    // Final stats
    stats_.total_functions = functions_.size();
    std::unordered_set<uint32_t> unique_insns;
    std::vector<uint8_t> final_cov(stats_.text_total_bytes, 0);
    for (const auto& [_, fn] : functions_) {
        for (uint32_t iva : fn.insn_vas) {
            if (unique_insns.insert(iva).second) {
                const auto& ins = insns_[iva];
                stats_.mnemonic_counts[ins.mnemonic]++;
                for (uint8_t k = 0; k < ins.size; ++k) {
                    uint32_t off = (iva - pe_.text_start()) + k;
                    if (off < final_cov.size()) final_cov[off] = 1;
                }
            }
        }
    }
    stats_.total_instructions = unique_insns.size();
    size_t code_bytes = 0, pad_bytes = 0, jt_bytes = 0;
    for (uint32_t off = 0; off < final_cov.size(); ++off) {
        if (final_cov[off]) {
            code_bytes++;
        } else if (jump_table_addrs_.count(pe_.text_start() + off)) {
            jt_bytes++;
        } else {
            uint8_t b = 0;
            if (pe_.read_u8(pe_.text_start() + off, b) && (b == 0xCC || b == 0x90)) pad_bytes++;
        }
    }
    stats_.total_code_bytes = code_bytes;
    double pct = 100.0 * static_cast<double>(code_bytes + pad_bytes + jt_bytes) / static_cast<double>(stats_.text_total_bytes);
    std::cout << "[CFG] Coverage: code=" << code_bytes << " B, pad=" << pad_bytes
              << " B, jump_tables=" << jt_bytes << " B / " << stats_.text_total_bytes
              << " B (" << pct << "% accounted)\n";
    return true;
}

}  // namespace bp
