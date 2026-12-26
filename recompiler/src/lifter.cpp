#include "lifter.h"

#include <cstdio>
#include <iomanip>

namespace bp {

namespace {
std::string hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08Xu", v);
    return buf;
}
std::string hex32_bare(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", v);
    return buf;
}
}  // namespace

Lifter::Lifter(const PEImage& pe, const CFGAnalyzer& cfg) : pe_(pe), cfg_(cfg) {
    if (cs_open(CS_ARCH_X86, CS_MODE_32, &cs_) == CS_ERR_OK) {
        cs_option(cs_, CS_OPT_DETAIL, CS_OPT_ON);
        cs_buf_ = cs_malloc(cs_);
    }
}

Lifter::~Lifter() {
    if (cs_buf_) cs_free(cs_buf_, 1);
    if (cs_) cs_close(&cs_);
}

int Lifter::reg_size(x86_reg reg) const {
    switch (reg) {
        case X86_REG_AL: case X86_REG_CL: case X86_REG_DL: case X86_REG_BL:
        case X86_REG_AH: case X86_REG_CH: case X86_REG_DH: case X86_REG_BH:
            return 1;
        case X86_REG_AX: case X86_REG_CX: case X86_REG_DX: case X86_REG_BX:
        case X86_REG_SP: case X86_REG_BP: case X86_REG_SI: case X86_REG_DI:
            return 2;
        case X86_REG_EAX: case X86_REG_ECX: case X86_REG_EDX: case X86_REG_EBX:
        case X86_REG_ESP: case X86_REG_EBP: case X86_REG_ESI: case X86_REG_EDI:
            return 4;
        case X86_REG_MM0: case X86_REG_MM1: case X86_REG_MM2: case X86_REG_MM3:
        case X86_REG_MM4: case X86_REG_MM5: case X86_REG_MM6: case X86_REG_MM7:
            return 8;
        case X86_REG_XMM0: case X86_REG_XMM1: case X86_REG_XMM2: case X86_REG_XMM3:
        case X86_REG_XMM4: case X86_REG_XMM5: case X86_REG_XMM6: case X86_REG_XMM7:
            return 16;
        default:
            return 4;
    }
}

int Lifter::xmm_index(x86_reg reg) const {
    if (reg >= X86_REG_XMM0 && reg <= X86_REG_XMM7) return reg - X86_REG_XMM0;
    return -1;
}

int Lifter::mm_index(x86_reg reg) const {
    if (reg >= X86_REG_MM0 && reg <= X86_REG_MM7) return reg - X86_REG_MM0;
    return -1;
}

int Lifter::st_index(x86_reg reg) const {
    if (reg >= X86_REG_ST0 && reg <= X86_REG_ST7) return reg - X86_REG_ST0;
    return -1;
}

std::string Lifter::reg_read(x86_reg reg) const {
    switch (reg) {
        case X86_REG_EAX: return "ctx->eax";
        case X86_REG_ECX: return "ctx->ecx";
        case X86_REG_EDX: return "ctx->edx";
        case X86_REG_EBX: return "ctx->ebx";
        case X86_REG_ESP: return "ctx->esp";
        case X86_REG_EBP: return "ctx->ebp";
        case X86_REG_ESI: return "ctx->esi";
        case X86_REG_EDI: return "ctx->edi";
        case X86_REG_AX:  return "REG_16(ctx->eax)";
        case X86_REG_CX:  return "REG_16(ctx->ecx)";
        case X86_REG_DX:  return "REG_16(ctx->edx)";
        case X86_REG_BX:  return "REG_16(ctx->ebx)";
        case X86_REG_SP:  return "REG_16(ctx->esp)";
        case X86_REG_BP:  return "REG_16(ctx->ebp)";
        case X86_REG_SI:  return "REG_16(ctx->esi)";
        case X86_REG_DI:  return "REG_16(ctx->edi)";
        case X86_REG_AL:  return "REG_LO8(ctx->eax)";
        case X86_REG_CL:  return "REG_LO8(ctx->ecx)";
        case X86_REG_DL:  return "REG_LO8(ctx->edx)";
        case X86_REG_BL:  return "REG_LO8(ctx->ebx)";
        case X86_REG_AH:  return "REG_HI8(ctx->eax)";
        case X86_REG_CH:  return "REG_HI8(ctx->ecx)";
        case X86_REG_DH:  return "REG_HI8(ctx->edx)";
        case X86_REG_BH:  return "REG_HI8(ctx->ebx)";
        default:          return "0u";
    }
}

std::string Lifter::reg_write(x86_reg reg, const std::string& val) const {
    switch (reg) {
        case X86_REG_EAX: return "ctx->eax = (uint32_t)(" + val + ")";
        case X86_REG_ECX: return "ctx->ecx = (uint32_t)(" + val + ")";
        case X86_REG_EDX: return "ctx->edx = (uint32_t)(" + val + ")";
        case X86_REG_EBX: return "ctx->ebx = (uint32_t)(" + val + ")";
        case X86_REG_ESP: return "ctx->esp = (uint32_t)(" + val + ")";
        case X86_REG_EBP: return "ctx->ebp = (uint32_t)(" + val + ")";
        case X86_REG_ESI: return "ctx->esi = (uint32_t)(" + val + ")";
        case X86_REG_EDI: return "ctx->edi = (uint32_t)(" + val + ")";
        case X86_REG_AX:  return "SET_16(ctx->eax, " + val + ")";
        case X86_REG_CX:  return "SET_16(ctx->ecx, " + val + ")";
        case X86_REG_DX:  return "SET_16(ctx->edx, " + val + ")";
        case X86_REG_BX:  return "SET_16(ctx->ebx, " + val + ")";
        case X86_REG_SP:  return "SET_16(ctx->esp, " + val + ")";
        case X86_REG_BP:  return "SET_16(ctx->ebp, " + val + ")";
        case X86_REG_SI:  return "SET_16(ctx->esi, " + val + ")";
        case X86_REG_DI:  return "SET_16(ctx->edi, " + val + ")";
        case X86_REG_AL:  return "SET_LO8(ctx->eax, " + val + ")";
        case X86_REG_CL:  return "SET_LO8(ctx->ecx, " + val + ")";
        case X86_REG_DL:  return "SET_LO8(ctx->edx, " + val + ")";
        case X86_REG_BL:  return "SET_LO8(ctx->ebx, " + val + ")";
        case X86_REG_AH:  return "SET_HI8(ctx->eax, " + val + ")";
        case X86_REG_CH:  return "SET_HI8(ctx->ecx, " + val + ")";
        case X86_REG_DH:  return "SET_HI8(ctx->edx, " + val + ")";
        case X86_REG_BH:  return "SET_HI8(ctx->ebx, " + val + ")";
        default:          return "(void)(" + val + ")";
    }
}

std::string Lifter::mem_addr(const cs_x86& x86, const x86_op_mem& m) const {
    std::string expr;
    auto add_term = [&](const std::string& t) {
        if (expr.empty()) expr = t;
        else expr += " + " + t;
    };
    if (m.segment == X86_REG_FS || x86.prefix[1] == X86_PREFIX_FS) {
        add_term("ctx->fs_base");
    } else if (m.segment == X86_REG_GS || x86.prefix[1] == X86_PREFIX_GS) {
        add_term("ctx->gs_base");
    }
    if (m.base != X86_REG_INVALID) add_term(reg_read(m.base));
    if (m.index != X86_REG_INVALID) {
        if (m.scale > 1) add_term("(" + reg_read(m.index) + " * " + std::to_string(m.scale) + "u)");
        else add_term(reg_read(m.index));
    }
    if (m.disp != 0 || expr.empty()) {
        add_term(hex32(static_cast<uint32_t>(m.disp)));
    }
    return "(uint32_t)(" + expr + ")";
}

std::string Lifter::read_op(const cs_x86& x86, const cs_x86_op& op, int force_size) const {
    int sz = force_size ? force_size : op.size;
    if (op.type == X86_OP_REG) return reg_read(op.reg);
    if (op.type == X86_OP_IMM) {
        uint32_t u = static_cast<uint32_t>(op.imm);
        if (sz == 1) return "((uint8_t)" + hex32(u & 0xFFu) + ")";
        if (sz == 2) return "((uint16_t)" + hex32(u & 0xFFFFu) + ")";
        return hex32(u);
    }
    if (op.type == X86_OP_MEM) {
        std::string a = mem_addr(x86, op.mem);
        if (sz == 1) return "mem_r8(" + a + ")";
        if (sz == 2) return "mem_r16(" + a + ")";
        if (sz == 8) return "mem_r64(" + a + ")";
        return "mem_r32(" + a + ")";
    }
    return "0u";
}

std::string Lifter::write_op(const cs_x86& x86, const cs_x86_op& op, const std::string& val, int force_size) const {
    int sz = force_size ? force_size : op.size;
    if (op.type == X86_OP_REG) return reg_write(op.reg, val);
    if (op.type == X86_OP_MEM) {
        std::string a = mem_addr(x86, op.mem);
        if (sz == 1) return "mem_w8(" + a + ", (uint8_t)(" + val + "))";
        if (sz == 2) return "mem_w16(" + a + ", (uint16_t)(" + val + "))";
        if (sz == 8) return "mem_w64(" + a + ", (uint64_t)(" + val + "))";
        return "mem_w32(" + a + ", (uint32_t)(" + val + "))";
    }
    return "(void)(" + val + ")";
}

std::string Lifter::read_xmm_op(const cs_x86& x86, const cs_x86_op& op, int bytes) const {
    if (op.type == X86_OP_REG) {
        int idx = xmm_index(op.reg);
        if (idx >= 0) return "ctx->xmm[" + std::to_string(idx) + "]";
    }
    if (op.type == X86_OP_MEM) {
        std::string a = mem_addr(x86, op.mem);
        if (bytes == 16) return "mem_r128(" + a + ")";
        if (bytes == 8)  return "((XmmReg){ .u64 = { mem_r64(" + a + "), 0ULL } })";
        if (bytes == 4)  return "((XmmReg){ .u32 = { mem_r32(" + a + "), 0u, 0u, 0u } })";
    }
    return "((XmmReg){ .u64 = { 0ULL, 0ULL } })";
}

std::string Lifter::read_mm_op(const cs_x86& x86, const cs_x86_op& op) const {
    if (op.type == X86_OP_REG) {
        int idx = mm_index(op.reg);
        if (idx >= 0) return "ctx->mm[" + std::to_string(idx) + "]";
    }
    if (op.type == X86_OP_MEM) {
        return "((MmxReg){ .u64 = mem_r64(" + mem_addr(x86, op.mem) + ") })";
    }
    return "((MmxReg){ .u64 = 0ULL })";
}

std::string Lifter::cond_expr(uint32_t id) const {
    switch (id) {
        case X86_INS_JE:  case X86_INS_SETE:  case X86_INS_CMOVE:  return "ctx->zf != 0";
        case X86_INS_JNE: case X86_INS_SETNE: case X86_INS_CMOVNE: return "ctx->zf == 0";
        case X86_INS_JB:  case X86_INS_SETB:  case X86_INS_CMOVB:  return "ctx->cf != 0";
        case X86_INS_JAE: case X86_INS_SETAE: case X86_INS_CMOVAE: return "ctx->cf == 0";
        case X86_INS_JBE: case X86_INS_SETBE: case X86_INS_CMOVBE: return "ctx->cf != 0 || ctx->zf != 0";
        case X86_INS_JA:  case X86_INS_SETA:  case X86_INS_CMOVA:  return "ctx->cf == 0 && ctx->zf == 0";
        case X86_INS_JS:  case X86_INS_SETS:  case X86_INS_CMOVS:  return "ctx->sf != 0";
        case X86_INS_JNS: case X86_INS_SETNS: case X86_INS_CMOVNS: return "ctx->sf == 0";
        case X86_INS_JO:  case X86_INS_SETO:  case X86_INS_CMOVO:  return "ctx->of != 0";
        case X86_INS_JNO: case X86_INS_SETNO: case X86_INS_CMOVNO: return "ctx->of == 0";
        case X86_INS_JP:  case X86_INS_SETP:  case X86_INS_CMOVP:  return "ctx->pf != 0";
        case X86_INS_JNP: case X86_INS_SETNP: case X86_INS_CMOVNP: return "ctx->pf == 0";
        case X86_INS_JL:  case X86_INS_SETL:  case X86_INS_CMOVL:  return "ctx->sf != ctx->of";
        case X86_INS_JGE: case X86_INS_SETGE: case X86_INS_CMOVGE: return "ctx->sf == ctx->of";
        case X86_INS_JLE: case X86_INS_SETLE: case X86_INS_CMOVLE: return "ctx->zf != 0 || ctx->sf != ctx->of";
        case X86_INS_JG:  case X86_INS_SETG:  case X86_INS_CMOVG:  return "ctx->zf == 0 && ctx->sf == ctx->of";
        default: return "0";
    }
}

static void replace_all(std::string& s, const char* from, const std::string& to) {
    const size_t flen = std::strlen(from);
    if (flen == 0) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, flen, to);
        pos += to.size();
    }
}

std::string Lifter::lift_function(const FunctionInfo& fn) {
    std::ostringstream body_ss;

    bool need_entry_goto = !fn.insn_vas.empty() && (*fn.insn_vas.begin() != fn.entry_va);
    if (need_entry_goto) {
        body_ss << "    goto L_" << hex32_bare(fn.entry_va) << ";\n";
    }

    for (uint32_t va : fn.insn_vas) {
        if (fn.local_labels.count(va) || (need_entry_goto && va == fn.entry_va)) {
            body_ss << "L_" << hex32_bare(va) << ":;\n";
        }
        size_t avail = 0;
        const uint8_t* ptr = pe_.ptr_at_va(va, &avail);
        if (!ptr) continue;
        size_t rem = std::min<size_t>(avail, pe_.text_end() - va);
        uint64_t addr = va;
        if (!cs_disasm_iter(cs_, &ptr, &rem, &addr, cs_buf_)) continue;

        if (!lift_instruction(fn, *cs_buf_, body_ss)) {
            unhandled_[cs_buf_->mnemonic]++;
            body_ss << "    { __BP_SOUT__ bp_unimplemented(__BP_CTX__, " << hex32(va) << ", \""
                    << cs_buf_->mnemonic << " " << cs_buf_->op_str << "\"); __BP_SIN__ }\n";
        } else {
            total_lifted_++;
        }
    }

    std::string body = body_ss.str();

    // Count external call / tail-call sites (__BP_CTX__ occurs once per external call)
    size_t ext_calls = 0;
    for (size_t p = 0; (p = body.find("__BP_CTX__", p)) != std::string::npos; p += 10) {
        ++ext_calls;
    }

    // Promote X86Context fields into a local non-escaping struct `_lc` for functions with <= 96
    // external calls (~99%+ of all 32,890 functions, including hot DispatchThread dispatchers
    // func_007D01A0 (61 calls) and func_007D1250 (28 calls) plus all DSP/math/physics/job loops).
    // Because `&_lc` only passes to static inline helpers, LLVM SROA/mem2reg promotes every GPR,
    // EFLAGS bit, and XMM register into native ARM64 registers and dead-eliminates unused flags.
    bool promote = (ext_calls <= 96);
    std::string entry_load_s, load_s, save_s;
    if (promote) {
        auto has = [&](const char* tok) { return body.find(tok) != std::string::npos; };
        bool has_pushpop    = has("push32(") || has("pop32(") || has("push16(") || has("pop16(");
        bool has_cmpxchg32  = has("atomic_cmpxchg32(");
        bool has_cmpxchg8b  = has("atomic_cmpxchg8b(");
        bool has_rdtsc      = has("alu_rdtsc(");
        bool has_eflags_pk  = has("bp_pack_eflags(") || has("bp_unpack_eflags(");
        bool has_fpu        = has("fpu_") || has("ctx->st[") || has("ctx->fpu_");
        bool has_arith_fl   = has_eflags_pk || has_cmpxchg32 || has_cmpxchg8b ||
                              has("alu_") || has("flags_logic") || has("sse_comis(") || has("fpu_cmpi(") ||
                              has("ctx->cf") || has("ctx->pf") || has("ctx->af") ||
                              has("ctx->zf") || has("ctx->sf") || has("ctx->of");
        bool has_df         = has_eflags_pk || has("ctx->df");
        bool has_fs         = has("ctx->fs_base");
        bool has_gs         = has("ctx->gs_base");
        bool has_mxcsr      = has("ctx->mxcsr");

        std::ostringstream el, ld, sv;
        auto add_field = [&](const char* name) {
            el << "_lc." << name << "=ctx->" << name << ";";
            ld << "_lc." << name << "=ctx->" << name << ";";
            sv << "ctx->" << name << "=_lc." << name << ";";
        };

        if (has("ctx->eax") || has_cmpxchg32 || has_cmpxchg8b || has_rdtsc) add_field("eax");
        if (has("ctx->ecx") || has_cmpxchg8b)                  add_field("ecx");
        if (has("ctx->edx") || has_cmpxchg8b || has_rdtsc)     add_field("edx");
        if (has("ctx->ebx") || has_cmpxchg8b)                  add_field("ebx");
        if (has("ctx->esp") || has_pushpop)                    add_field("esp");
        if (has("ctx->ebp"))                                   add_field("ebp");
        if (has("ctx->esi"))                                   add_field("esi");
        if (has("ctx->edi"))                                   add_field("edi");

        if (has_arith_fl) {
            add_field("cf"); add_field("pf"); add_field("af");
            add_field("zf"); add_field("sf"); add_field("of");
        }
        if (has_df)    add_field("df");
        if (has_mxcsr) add_field("mxcsr");
        if (has_fs)    el << "_lc.fs_base=ctx->fs_base;";
        if (has_gs)    el << "_lc.gs_base=ctx->gs_base;";

        for (int k = 0; k < 8; ++k) {
            char tok[16];
            std::snprintf(tok, sizeof(tok), "ctx->xmm[%d]", k);
            if (has(tok)) {
                char fld[16];
                std::snprintf(fld, sizeof(fld), "xmm[%d]", k);
                add_field(fld);
            }
        }
        for (int k = 0; k < 8; ++k) {
            char tok[16];
            std::snprintf(tok, sizeof(tok), "ctx->mm[%d]", k);
            if (has(tok)) {
                char fld[16];
                std::snprintf(fld, sizeof(fld), "mm[%d]", k);
                add_field(fld);
            }
        }
        if (has_fpu) {
            el << "memcpy(_lc.st,ctx->st,64);";
            ld << "memcpy(_lc.st,ctx->st,64);";
            sv << "memcpy(ctx->st,_lc.st,64);";
            add_field("fpu_top"); add_field("fpu_sw"); add_field("fpu_cw"); add_field("fpu_tw");
        }

        entry_load_s = el.str();
        load_s       = ld.str();
        save_s       = sv.str();
        if (entry_load_s.empty() && save_s.empty()) promote = false;
    }

    std::ostringstream out;
    out << "void func_" << hex32_bare(fn.entry_va) << "(X86Context* __restrict ctx) {\n"
        << "    uint8_t* __restrict _m = g_mem;\n";

    if (promote) {
        replace_all(body, "ctx->", "_lc.");
        replace_all(body, "(ctx,", "(&_lc,");
        replace_all(body, "(ctx)", "(&_lc)");
        replace_all(body, "__BP_CTX__", "ctx");
        replace_all(body, "__BP_SOUT__", save_s);
        replace_all(body, "__BP_SIN__", load_s);
        out << "    X86Context _lc; " << entry_load_s << "\n";
        out << body;
        if (!save_s.empty()) out << "    " << save_s << "\n";
        out << "}\n";
    } else {
        replace_all(body, "__BP_CTX__", "ctx");
        replace_all(body, "__BP_SOUT__", "");
        replace_all(body, "__BP_SIN__", "");
        out << body;
        out << "}\n";
    }
    return out.str();
}

bool Lifter::lift_instruction(const FunctionInfo& fn, const cs_insn& insn, std::ostringstream& out) {
    const cs_x86& x86 = insn.detail->x86;
    const uint32_t va = static_cast<uint32_t>(insn.address);
    const uint32_t next_va = va + insn.size;
    const uint32_t id = insn.id;
    const bool has_lock = (x86.prefix[0] == X86_PREFIX_LOCK);
    const bool has_rep  = (x86.prefix[0] == X86_PREFIX_REP);
    const bool has_repne = (x86.prefix[0] == X86_PREFIX_REPNE);

    // Try FPU / SIMD first if applicable
    if (lift_fpu(insn, out)) return true;
    if (lift_simd(insn, out)) return true;

    auto op0 = [&]() -> const cs_x86_op& { return x86.operands[0]; };
    auto op1 = [&]() -> const cs_x86_op& { return x86.operands[1]; };
    auto op2 = [&]() -> const cs_x86_op& { return x86.operands[2]; };

    auto sz_suffix = [](int s) -> const char* {
        if (s == 1) return "8";
        if (s == 2) return "16";
        return "32";
    };
    auto utype = [](int s) -> const char* {
        if (s == 1) return "uint8_t";
        if (s == 2) return "uint16_t";
        return "uint32_t";
    };
    auto stype = [](int s) -> const char* {
        if (s == 1) return "int8_t";
        if (s == 2) return "int16_t";
        return "int32_t";
    };

    switch (id) {
        case X86_INS_NOP:
        case X86_INS_INT3:
        case X86_INS_CLFLUSH:
        case X86_INS_PREFETCHNTA:
        case X86_INS_PREFETCHT0:
        case X86_INS_PREFETCHT1:
        case X86_INS_PREFETCHT2:
        case X86_INS_WAIT:
        case X86_INS_BNDLDX: // Single bogus gap byte if ever reached
            return true;

        case X86_INS_UD2:
            out << "    { __BP_SOUT__ bp_unimplemented(__BP_CTX__, " << hex32(va) << ", \"ud2\"); return; }\n";
            return true;

        case X86_INS_INT:
            out << "    { __BP_SOUT__ bp_int(__BP_CTX__, " << hex32(static_cast<uint32_t>(op0().imm)) << ", " << hex32(va) << "); __BP_SIN__ }\n";
            return true;

        case X86_INS_CPUID:
            out << "    { __BP_SOUT__ bp_cpuid(__BP_CTX__); __BP_SIN__ }\n";
            return true;

        case X86_INS_RDTSC:
            out << "    alu_rdtsc(ctx);\n";
            return true;

        // ---- Data Movement ----
        case X86_INS_MOV: {
            int sz = op0().size;
            out << "    " << write_op(x86, op0(), read_op(x86, op1(), sz), sz) << ";\n";
            return true;
        }
        case X86_INS_MOVZX: {
            int dsz = op0().size, ssz = op1().size;
            out << "    " << write_op(x86, op0(), "(" + std::string(utype(dsz)) + ")(" + read_op(x86, op1(), ssz) + ")", dsz) << ";\n";
            return true;
        }
        case X86_INS_MOVSX: {
            int dsz = op0().size, ssz = op1().size;
            out << "    " << write_op(x86, op0(), "(" + std::string(utype(dsz)) + ")(" + std::string(stype(ssz)) + ")(" + read_op(x86, op1(), ssz) + ")", dsz) << ";\n";
            return true;
        }
        case X86_INS_LEA: {
            std::string ea = mem_addr(x86, op1().mem);
            out << "    " << write_op(x86, op0(), ea) << ";\n";
            return true;
        }
        case X86_INS_XCHG: {
            int sz = op0().size;
            if ((op0().type == X86_OP_MEM || op1().type == X86_OP_MEM) && sz == 4) {
                const auto& mop = (op0().type == X86_OP_MEM) ? op0() : op1();
                const auto& rop = (op0().type == X86_OP_MEM) ? op1() : op0();
                out << "    { uint32_t _a = " << mem_addr(x86, mop.mem)
                    << "; uint32_t _old = atomic_xchg32(_a, "
                    << read_op(x86, rop, 4) << "); "
                    << write_op(x86, rop, "_old", 4) << "; }\n";
            } else if (op0().type == X86_OP_MEM || op1().type == X86_OP_MEM) {
                const auto& mop = (op0().type == X86_OP_MEM) ? op0() : op1();
                const auto& rop = (op0().type == X86_OP_MEM) ? op1() : op0();
                out << "    { uint32_t _a = " << mem_addr(x86, mop.mem)
                    << "; " << utype(sz) << " _t = mem_r" << sz_suffix(sz) << "(_a); "
                    << "mem_w" << sz_suffix(sz) << "(_a, " << read_op(x86, rop, sz) << "); "
                    << write_op(x86, rop, "_t", sz) << "; }\n";
            } else {
                out << "    { " << utype(sz) << " _t = " << read_op(x86, op0(), sz) << "; "
                    << write_op(x86, op0(), read_op(x86, op1(), sz), sz) << "; "
                    << write_op(x86, op1(), "_t", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_BSWAP:
            out << "    " << write_op(x86, op0(), "__builtin_bswap32(" + read_op(x86, op0(), 4) + ")", 4) << ";\n";
            return true;

        case X86_INS_PUSH:
            if (op0().size == 2) out << "    push16(ctx, (uint16_t)(" << read_op(x86, op0(), 2) << "));\n";
            else out << "    push32(ctx, (uint32_t)(" << read_op(x86, op0(), 4) << "));\n";
            return true;

        case X86_INS_POP:
            if (op0().size == 2) out << "    { uint16_t _p = pop16(ctx); " << write_op(x86, op0(), "_p", 2) << "; }\n";
            else out << "    { uint32_t _p = pop32(ctx); " << write_op(x86, op0(), "_p", 4) << "; }\n";
            return true;

        case X86_INS_PUSHAL:
            out << "    { uint32_t _sp = ctx->esp; push32(ctx, ctx->eax); push32(ctx, ctx->ecx); "
                   "push32(ctx, ctx->edx); push32(ctx, ctx->ebx); push32(ctx, _sp); "
                   "push32(ctx, ctx->ebp); push32(ctx, ctx->esi); push32(ctx, ctx->edi); }\n";
            return true;

        case X86_INS_POPAL:
            out << "    ctx->edi = pop32(ctx); ctx->esi = pop32(ctx); ctx->ebp = pop32(ctx); "
                   "(void)pop32(ctx); ctx->ebx = pop32(ctx); ctx->edx = pop32(ctx); "
                   "ctx->ecx = pop32(ctx); ctx->eax = pop32(ctx);\n";
            return true;

        case X86_INS_PUSHFD:
            out << "    push32(ctx, bp_pack_eflags(ctx));\n";
            return true;
        case X86_INS_POPFD:
            out << "    bp_unpack_eflags(ctx, pop32(ctx));\n";
            return true;

        case X86_INS_LEAVE:
            out << "    ctx->esp = ctx->ebp; ctx->ebp = pop32(ctx);\n";
            return true;

        case X86_INS_CDQ:
            out << "    ctx->edx = ((int32_t)ctx->eax < 0) ? 0xFFFFFFFFu : 0u;\n";
            return true;
        case X86_INS_CWDE:
            out << "    ctx->eax = (uint32_t)(int32_t)(int16_t)REG_16(ctx->eax);\n";
            return true;
        case X86_INS_CBW:
            out << "    SET_16(ctx->eax, (uint16_t)(int16_t)(int8_t)REG_LO8(ctx->eax));\n";
            return true;
        case X86_INS_CWD:
            out << "    SET_16(ctx->edx, ((int16_t)REG_16(ctx->eax) < 0) ? 0xFFFFu : 0u);\n";
            return true;
        case X86_INS_XLATB:
            out << "    SET_LO8(ctx->eax, mem_r8(ctx->ebx + REG_LO8(ctx->eax)));\n";
            return true;

        case X86_INS_LAHF:
            out << "    SET_HI8(ctx->eax, (uint8_t)((ctx->sf<<7)|(ctx->zf<<6)|(ctx->af<<4)|(ctx->pf<<2)|2u|ctx->cf));\n";
            return true;
        case X86_INS_SAHF:
            out << "    { uint8_t _ah = REG_HI8(ctx->eax); ctx->sf=(_ah>>7)&1u; ctx->zf=(_ah>>6)&1u; "
                   "ctx->af=(_ah>>4)&1u; ctx->pf=(_ah>>2)&1u; ctx->cf=_ah&1u; }\n";
            return true;

        case X86_INS_CLC: out << "    ctx->cf = 0;\n"; return true;
        case X86_INS_STC: out << "    ctx->cf = 1;\n"; return true;
        case X86_INS_CMC: out << "    ctx->cf ^= 1u;\n"; return true;
        case X86_INS_CLD: out << "    ctx->df = 0;\n"; return true;
        case X86_INS_STD: out << "    ctx->df = 1;\n"; return true;

        // ---- SETcc / CMOVcc ----
        case X86_INS_SETE:  case X86_INS_SETNE: case X86_INS_SETB:  case X86_INS_SETAE:
        case X86_INS_SETBE: case X86_INS_SETA:  case X86_INS_SETS:  case X86_INS_SETNS:
        case X86_INS_SETO:  case X86_INS_SETNO: case X86_INS_SETP:  case X86_INS_SETNP:
        case X86_INS_SETL:  case X86_INS_SETGE: case X86_INS_SETLE: case X86_INS_SETG:
            out << "    " << write_op(x86, op0(), "(" + cond_expr(id) + ") ? 1u : 0u", 1) << ";\n";
            return true;

        case X86_INS_CMOVE:  case X86_INS_CMOVNE: case X86_INS_CMOVB:  case X86_INS_CMOVAE:
        case X86_INS_CMOVBE: case X86_INS_CMOVA:  case X86_INS_CMOVS:  case X86_INS_CMOVNS:
        case X86_INS_CMOVO:  case X86_INS_CMOVNO: case X86_INS_CMOVP:  case X86_INS_CMOVNP:
        case X86_INS_CMOVL:  case X86_INS_CMOVGE: case X86_INS_CMOVLE: case X86_INS_CMOVG: {
            int sz = op0().size;
            out << "    if (" << cond_expr(id) << ") { " << write_op(x86, op0(), read_op(x86, op1(), sz), sz) << "; }\n";
            return true;
        }

        // ---- Integer ALU ----
        case X86_INS_ADD:
        case X86_INS_ADC: {
            int sz = op0().size;
            std::string ci = (id == X86_INS_ADC) ? "ctx->cf" : "0";
            if (has_lock && op0().type == X86_OP_MEM && sz == 4 && id == X86_INS_ADD) {
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _v = " << read_op(x86, op1(), 4)
                    << "; uint32_t _o = atomic_add32(_a, _v); "
                    << "(void)alu_add32(ctx, _o, _v, 0); }\n";
            } else {
                out << "    { " << utype(sz) << " _r = alu_add" << sz_suffix(sz) << "(ctx, "
                    << read_op(x86, op0(), sz) << ", " << read_op(x86, op1(), sz) << ", " << ci << "); "
                    << write_op(x86, op0(), "_r", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_SUB:
        case X86_INS_SBB: {
            int sz = op0().size;
            std::string bi = (id == X86_INS_SBB) ? "ctx->cf" : "0";
            if (has_lock && op0().type == X86_OP_MEM && sz == 4 && id == X86_INS_SUB) {
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _v = " << read_op(x86, op1(), 4)
                    << "; uint32_t _o = atomic_sub32(_a, _v); "
                    << "(void)alu_sub32(ctx, _o, _v, 0); }\n";
            } else {
                out << "    { " << utype(sz) << " _r = alu_sub" << sz_suffix(sz) << "(ctx, "
                    << read_op(x86, op0(), sz) << ", " << read_op(x86, op1(), sz) << ", " << bi << "); "
                    << write_op(x86, op0(), "_r", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_CMP: {
            int sz = op0().size;
            out << "    (void)alu_sub" << sz_suffix(sz) << "(ctx, "
                << read_op(x86, op0(), sz) << ", " << read_op(x86, op1(), sz) << ", 0);\n";
            return true;
        }
        case X86_INS_INC: {
            int sz = op0().size;
            if (has_lock && op0().type == X86_OP_MEM && sz == 4) {
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _o = atomic_add32(_a, 1u); "
                    << "(void)alu_inc32(ctx, _o); }\n";
            } else {
                out << "    { " << utype(sz) << " _r = alu_inc" << sz_suffix(sz) << "(ctx, "
                    << read_op(x86, op0(), sz) << "); " << write_op(x86, op0(), "_r", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_DEC: {
            int sz = op0().size;
            if (has_lock && op0().type == X86_OP_MEM && sz == 4) {
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _o = atomic_sub32(_a, 1u); "
                    << "(void)alu_dec32(ctx, _o); }\n";
            } else {
                out << "    { " << utype(sz) << " _r = alu_dec" << sz_suffix(sz) << "(ctx, "
                    << read_op(x86, op0(), sz) << "); " << write_op(x86, op0(), "_r", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_NEG: {
            int sz = op0().size;
            out << "    { " << utype(sz) << " _r = alu_sub" << sz_suffix(sz) << "(ctx, 0, "
                << read_op(x86, op0(), sz) << ", 0); " << write_op(x86, op0(), "_r", sz) << "; }\n";
            return true;
        }
        case X86_INS_NOT: {
            int sz = op0().size;
            out << "    " << write_op(x86, op0(), "~(" + read_op(x86, op0(), sz) + ")", sz) << ";\n";
            return true;
        }
        case X86_INS_AND:
        case X86_INS_OR:
        case X86_INS_XOR: {
            int sz = op0().size;
            const char* op_sym = (id == X86_INS_AND) ? "&" : (id == X86_INS_OR ? "|" : "^");
            if (has_lock && op0().type == X86_OP_MEM && sz == 4) {
                const char* fn_nm = (id == X86_INS_AND) ? "atomic_and32" : (id == X86_INS_OR ? "atomic_or32" : "atomic_xor32");
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _r = " << fn_nm << "(_a, " << read_op(x86, op1(), 4)
                    << "); flags_logic32(ctx, _r); }\n";
            } else {
                out << "    { " << utype(sz) << " _r = (" << utype(sz) << ")((" << read_op(x86, op0(), sz)
                    << ") " << op_sym << " (" << read_op(x86, op1(), sz) << ")); flags_logic" << sz_suffix(sz)
                    << "(ctx, _r); " << write_op(x86, op0(), "_r", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_TEST: {
            int sz = op0().size;
            out << "    flags_logic" << sz_suffix(sz) << "(ctx, (" << utype(sz) << ")(("
                << read_op(x86, op0(), sz) << ") & (" << read_op(x86, op1(), sz) << ")));\n";
            return true;
        }

        // ---- Atomics ----
        case X86_INS_XADD: {
            int sz = op0().size;
            if (op0().type == X86_OP_MEM && sz == 4) {
                out << "    { uint32_t _a = " << mem_addr(x86, op0().mem)
                    << "; uint32_t _v = " << read_op(x86, op1(), 4)
                    << "; uint32_t _o = atomic_xadd32(_a, _v); (void)alu_add32(ctx, _o, _v, 0); "
                    << write_op(x86, op1(), "_o", 4) << "; }\n";
            } else {
                out << "    { " << utype(sz) << " _o = " << read_op(x86, op0(), sz)
                    << "; " << utype(sz) << " _v = " << read_op(x86, op1(), sz)
                    << "; " << utype(sz) << " _r = alu_add" << sz_suffix(sz) << "(ctx, _o, _v, 0); "
                    << write_op(x86, op0(), "_r", sz) << "; " << write_op(x86, op1(), "_o", sz) << "; }\n";
            }
            return true;
        }
        case X86_INS_CMPXCHG: {
            int sz = op0().size;
            if (op0().type == X86_OP_MEM && sz == 4) {
                out << "    (void)atomic_cmpxchg32(ctx, " << mem_addr(x86, op0().mem) << ", " << read_op(x86, op1(), 4) << ");\n";
            } else {
                std::string acc = (sz == 1) ? "REG_LO8(ctx->eax)" : (sz == 2 ? "REG_16(ctx->eax)" : "ctx->eax");
                std::string set_acc = (sz == 1) ? "SET_LO8(ctx->eax, _d)" : (sz == 2 ? "SET_16(ctx->eax, _d)" : "ctx->eax = _d");
                out << "    { " << utype(sz) << " _d = " << read_op(x86, op0(), sz) << "; "
                    << "(void)alu_sub" << sz_suffix(sz) << "(ctx, " << acc << ", _d, 0); "
                    << "if (ctx->zf) { " << write_op(x86, op0(), read_op(x86, op1(), sz), sz) << "; } else { " << set_acc << "; } }\n";
            }
            return true;
        }
        case X86_INS_CMPXCHG8B:
            out << "    atomic_cmpxchg8b(ctx, " << mem_addr(x86, op0().mem) << ");\n";
            return true;

        // ---- Multiply & Divide ----
        case X86_INS_MUL: {
            int sz = op0().size;
            if (sz == 1) {
                out << "    { uint16_t _p = (uint16_t)REG_LO8(ctx->eax) * (uint16_t)" << read_op(x86, op0(), 1)
                    << "; SET_16(ctx->eax, _p); ctx->cf = ctx->of = ((_p >> 8) != 0); }\n";
            } else if (sz == 2) {
                out << "    { uint32_t _p = (uint32_t)REG_16(ctx->eax) * (uint32_t)" << read_op(x86, op0(), 2)
                    << "; SET_16(ctx->eax, _p); SET_16(ctx->edx, _p >> 16); ctx->cf = ctx->of = ((_p >> 16) != 0); }\n";
            } else {
                out << "    { uint64_t _p = (uint64_t)ctx->eax * (uint64_t)" << read_op(x86, op0(), 4)
                    << "; ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)(_p >> 32); ctx->cf = ctx->of = (ctx->edx != 0); }\n";
            }
            return true;
        }
        case X86_INS_IMUL: {
            if (x86.op_count == 1) {
                int sz = op0().size;
                if (sz == 1) {
                    out << "    { int16_t _p = (int16_t)(int8_t)REG_LO8(ctx->eax) * (int16_t)(int8_t)" << read_op(x86, op0(), 1)
                        << "; SET_16(ctx->eax, (uint16_t)_p); ctx->cf = ctx->of = (_p != (int16_t)(int8_t)_p); }\n";
                } else if (sz == 2) {
                    out << "    { int32_t _p = (int32_t)(int16_t)REG_16(ctx->eax) * (int32_t)(int16_t)" << read_op(x86, op0(), 2)
                        << "; SET_16(ctx->eax, (uint16_t)_p); SET_16(ctx->edx, (uint16_t)((uint32_t)_p >> 16)); "
                        << "ctx->cf = ctx->of = (_p != (int32_t)(int16_t)_p); }\n";
                } else {
                    out << "    { int64_t _p = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t)" << read_op(x86, op0(), 4)
                        << "; ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)((uint64_t)_p >> 32); "
                        << "ctx->cf = ctx->of = (_p != (int64_t)(int32_t)_p); }\n";
                }
            } else if (x86.op_count == 2) {
                int sz = op0().size;
                if (sz == 2) {
                    out << "    { int32_t _p = (int32_t)(int16_t)" << read_op(x86, op0(), 2)
                        << " * (int32_t)(int16_t)" << read_op(x86, op1(), 2)
                        << "; " << write_op(x86, op0(), "(uint16_t)_p", 2)
                        << "; ctx->cf = ctx->of = (_p != (int32_t)(int16_t)_p); }\n";
                } else {
                    out << "    { int64_t _p = (int64_t)(int32_t)" << read_op(x86, op0(), 4)
                        << " * (int64_t)(int32_t)" << read_op(x86, op1(), 4)
                        << "; " << write_op(x86, op0(), "(uint32_t)_p", 4)
                        << "; ctx->cf = ctx->of = (_p != (int64_t)(int32_t)_p); }\n";
                }
            } else if (x86.op_count == 3) {
                int sz = op0().size;
                if (sz == 2) {
                    out << "    { int32_t _p = (int32_t)(int16_t)" << read_op(x86, op1(), 2)
                        << " * (int32_t)(int16_t)" << read_op(x86, op2(), 2)
                        << "; " << write_op(x86, op0(), "(uint16_t)_p", 2)
                        << "; ctx->cf = ctx->of = (_p != (int32_t)(int16_t)_p); }\n";
                } else {
                    out << "    { int64_t _p = (int64_t)(int32_t)" << read_op(x86, op1(), 4)
                        << " * (int64_t)(int32_t)" << read_op(x86, op2(), 4)
                        << "; " << write_op(x86, op0(), "(uint32_t)_p", 4)
                        << "; ctx->cf = ctx->of = (_p != (int64_t)(int32_t)_p); }\n";
                }
            }
            return true;
        }
        case X86_INS_DIV: {
            int sz = op0().size;
            if (sz == 1) {
                out << "    { uint16_t _n = REG_16(ctx->eax); uint8_t _d = " << read_op(x86, op0(), 1)
                    << "; if (_d) { SET_LO8(ctx->eax, _n / _d); SET_HI8(ctx->eax, _n % _d); } }\n";
            } else if (sz == 2) {
                out << "    { uint32_t _n = ((uint32_t)REG_16(ctx->edx)<<16)|REG_16(ctx->eax); uint16_t _d = " << read_op(x86, op0(), 2)
                    << "; if (_d) { SET_16(ctx->eax, _n / _d); SET_16(ctx->edx, _n % _d); } }\n";
            } else {
                out << "    { uint64_t _n = ((uint64_t)ctx->edx<<32)|ctx->eax; uint32_t _d = " << read_op(x86, op0(), 4)
                    << "; if (_d) { ctx->eax = (uint32_t)(_n / _d); ctx->edx = (uint32_t)(_n % _d); } }\n";
            }
            return true;
        }
        case X86_INS_IDIV: {
            int sz = op0().size;
            if (sz == 1) {
                out << "    { int16_t _n = (int16_t)REG_16(ctx->eax); int8_t _d = (int8_t)" << read_op(x86, op0(), 1)
                    << "; if (_d && !(_n == INT16_MIN && _d == -1)) { SET_LO8(ctx->eax, (uint8_t)(_n / _d)); SET_HI8(ctx->eax, (uint8_t)(_n % _d)); } }\n";
            } else if (sz == 2) {
                out << "    { int32_t _n = (int32_t)(((uint32_t)REG_16(ctx->edx)<<16)|REG_16(ctx->eax)); int16_t _d = (int16_t)" << read_op(x86, op0(), 2)
                    << "; if (_d && !(_n == INT32_MIN && _d == -1)) { SET_16(ctx->eax, (uint16_t)(_n / _d)); SET_16(ctx->edx, (uint16_t)(_n % _d)); } }\n";
            } else {
                out << "    { int64_t _n = (int64_t)(((uint64_t)ctx->edx<<32)|ctx->eax); int32_t _d = (int32_t)" << read_op(x86, op0(), 4)
                    << "; if (_d && !(_n == INT64_MIN && _d == -1)) { ctx->eax = (uint32_t)(_n / _d); ctx->edx = (uint32_t)(_n % _d); } }\n";
            }
            return true;
        }

        // ---- Shifts & Rotates ----
        case X86_INS_SHL: case X86_INS_SAL:
        case X86_INS_SHR: case X86_INS_SAR:
        case X86_INS_ROL: case X86_INS_ROR: {
            int sz = op0().size;
            const char* fn_nm = (id == X86_INS_SHL || id == X86_INS_SAL) ? "alu_shl"
                              : (id == X86_INS_SHR ? "alu_shr"
                              : (id == X86_INS_SAR ? "alu_sar"
                              : (id == X86_INS_ROL ? "alu_rol" : "alu_ror")));
            std::string cnt = (x86.op_count >= 2) ? read_op(x86, op1(), 1) : "1u";
            out << "    { " << utype(sz) << " _r = " << fn_nm << sz_suffix(sz) << "(ctx, "
                << read_op(x86, op0(), sz) << ", (uint8_t)(" << cnt << ")); "
                << write_op(x86, op0(), "_r", sz) << "; }\n";
            return true;
        }
        case X86_INS_RCL:
        case X86_INS_RCR: {
            int sz = op0().size;
            const char* fn_nm = (id == X86_INS_RCL) ? "alu_rcl" : "alu_rcr";
            std::string cnt = (x86.op_count >= 2) ? read_op(x86, op1(), 1) : "1u";
            out << "    { " << utype(sz) << " _r = " << fn_nm << sz_suffix(sz) << "(ctx, "
                << read_op(x86, op0(), sz) << ", (uint8_t)(" << cnt << ")); "
                << write_op(x86, op0(), "_r", sz) << "; }\n";
            return true;
        }
        case X86_INS_SHLD:
        case X86_INS_SHRD: {
            int sz = (op0().size == 2) ? 2 : 4;
            const char* fn_nm = (id == X86_INS_SHLD) ? "alu_shld" : "alu_shrd";
            out << "    { " << utype(sz) << " _r = " << fn_nm << sz_suffix(sz) << "(ctx, "
                << read_op(x86, op0(), sz) << ", " << read_op(x86, op1(), sz)
                << ", (uint8_t)(" << read_op(x86, op2(), 1) << ")); "
                << write_op(x86, op0(), "_r", sz) << "; }\n";
            return true;
        }

        // ---- Bit Test / Scan ----
        case X86_INS_BT:
        case X86_INS_BTS:
        case X86_INS_BTR:
        case X86_INS_BTC: {
            int sz = op0().size;
            uint32_t bits = static_cast<uint32_t>(sz * 8);
            uint32_t mask = bits - 1u;
            if (op0().type == X86_OP_MEM && op1().type == X86_OP_REG) {
                // Intel SDM: BT/BTS/BTR/BTC m16/m32, r16/r32 uses signed bit offset into memory!
                int shift = (sz == 2) ? 4 : 5;
                std::string stype = (sz == 2) ? "(int32_t)(int16_t)" : "(int32_t)";
                std::string ea = mem_addr(x86, op0().mem);
                out << "    { int32_t _sb = " << stype << "(" << read_op(x86, op1(), sz) << "); "
                    << "uint32_t _b = (uint32_t)_sb & " << mask << "u; "
                    << "uint32_t _ea = (uint32_t)(" << ea << ") + (uint32_t)((_sb >> " << shift << ") * " << sz << "); "
                    << utype(sz) << " _v = mem_r" << sz_suffix(sz) << "(_ea); ctx->cf = (_v >> _b) & 1u;";
                if (id == X86_INS_BTS) out << " _v |= (" << utype(sz) << ")(1u << _b); mem_w" << sz_suffix(sz) << "(_ea, _v);";
                if (id == X86_INS_BTR) out << " _v &= (" << utype(sz) << ")~(1u << _b); mem_w" << sz_suffix(sz) << "(_ea, _v);";
                if (id == X86_INS_BTC) out << " _v ^= (" << utype(sz) << ")(1u << _b); mem_w" << sz_suffix(sz) << "(_ea, _v);";
                out << " }\n";
            } else {
                out << "    { uint32_t _b = (" << read_op(x86, op1(), sz) << ") & " << mask << "u; "
                    << utype(sz) << " _v = " << read_op(x86, op0(), sz) << "; ctx->cf = (_v >> _b) & 1u;";
                if (id == X86_INS_BTS) out << " _v |= (" << utype(sz) << ")(1u << _b); " << write_op(x86, op0(), "_v", sz) << ";";
                if (id == X86_INS_BTR) out << " _v &= (" << utype(sz) << ")~(1u << _b); " << write_op(x86, op0(), "_v", sz) << ";";
                if (id == X86_INS_BTC) out << " _v ^= (" << utype(sz) << ")(1u << _b); " << write_op(x86, op0(), "_v", sz) << ";";
                out << " }\n";
            }
            return true;
        }
        case X86_INS_BSF: {
            int sz = (op0().size == 2) ? 2 : 4;
            out << "    { uint32_t _v = (uint32_t)(" << read_op(x86, op1(), sz)
                << "); if (_v == 0) { ctx->zf = 1; } else { ctx->zf = 0; "
                << write_op(x86, op0(), "(uint32_t)__builtin_ctz(_v)", sz) << "; } }\n";
            return true;
        }
        case X86_INS_BSR: {
            int sz = (op0().size == 2) ? 2 : 4;
            out << "    { uint32_t _v = (uint32_t)(" << read_op(x86, op1(), sz)
                << "); if (_v == 0) { ctx->zf = 1; } else { ctx->zf = 0; "
                << write_op(x86, op0(), "(uint32_t)(31 - __builtin_clz(_v))", sz) << "; } }\n";
            return true;
        }

        // ---- String Operations ----
        case X86_INS_MOVSB: case X86_INS_MOVSW: case X86_INS_MOVSD: {
            // SSE2 MOVSD has an XMM register operand (handled in lift_simd); string MOVSD has 0 ops or mem,mem!
            if (id == X86_INS_MOVSD && x86.op_count > 0 && !(op0().type == X86_OP_MEM && op1().type == X86_OP_MEM)) return false;
            int sz = (id == X86_INS_MOVSB) ? 1 : (id == X86_INS_MOVSW ? 2 : 4);
            std::string step = "int32_t _d = ctx->df ? -" + std::to_string(sz) + " : " + std::to_string(sz) + ";";
            if (has_rep) {
                out << "    { uint32_t _cnt = ctx->ecx; if (_cnt) { uint64_t _nb = (uint64_t)_cnt * " << sz << "ULL; "
                    << "if (!ctx->df && _nb <= 0xFFFFFFFFULL && ctx->esi <= 0xFFFFFFFFu - (uint32_t)_nb && ctx->edi <= 0xFFFFFFFFu - (uint32_t)_nb && "
                    << "(ctx->edi <= ctx->esi || (ctx->edi - ctx->esi) >= (uint32_t)_nb)) { "
                    << "memmove(_m + ctx->edi, _m + ctx->esi, (size_t)_nb); ctx->esi += (uint32_t)_nb; ctx->edi += (uint32_t)_nb; ctx->ecx = 0; "
                    << "} else { " << step << " while (ctx->ecx) { mem_w" << sz_suffix(sz) << "(ctx->edi, mem_r"
                    << sz_suffix(sz) << "(ctx->esi)); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; ctx->ecx--; } } } }\n";
            } else {
                out << "    { " << step << " mem_w" << sz_suffix(sz) << "(ctx->edi, mem_r"
                    << sz_suffix(sz) << "(ctx->esi)); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; }\n";
            }
            return true;
        }
        case X86_INS_STOSB: case X86_INS_STOSW: case X86_INS_STOSD: {
            int sz = (id == X86_INS_STOSB) ? 1 : (id == X86_INS_STOSW ? 2 : 4);
            std::string src = (sz == 1) ? "REG_LO8(ctx->eax)" : (sz == 2 ? "REG_16(ctx->eax)" : "ctx->eax");
            std::string step = "int32_t _d = ctx->df ? -" + std::to_string(sz) + " : " + std::to_string(sz) + ";";
            if (has_rep && sz == 1) {
                out << "    { uint32_t _cnt = ctx->ecx; if (_cnt) { "
                    << "if (!ctx->df && ctx->edi <= 0xFFFFFFFFu - _cnt) { "
                    << "memset(_m + ctx->edi, REG_LO8(ctx->eax), _cnt); ctx->edi += _cnt; ctx->ecx = 0; "
                    << "} else { " << step << " while (ctx->ecx) { mem_w8(ctx->edi, REG_LO8(ctx->eax)); ctx->edi += (uint32_t)_d; ctx->ecx--; } } } }\n";
            } else if (has_rep && sz == 4) {
                out << "    { uint32_t _cnt = ctx->ecx; if (_cnt) { uint64_t _nb = (uint64_t)_cnt * 4ULL; "
                    << "if (!ctx->df && ctx->eax == 0u && _nb <= 0xFFFFFFFFULL && ctx->edi <= 0xFFFFFFFFu - (uint32_t)_nb) { "
                    << "memset(_m + ctx->edi, 0, (size_t)_nb); ctx->edi += (uint32_t)_nb; ctx->ecx = 0; "
                    << "} else { " << step << " while (ctx->ecx) { mem_w32(ctx->edi, ctx->eax); ctx->edi += (uint32_t)_d; ctx->ecx--; } } } }\n";
            } else if (has_rep) {
                out << "    { " << step << " while (ctx->ecx) { mem_w" << sz_suffix(sz) << "(ctx->edi, " << src
                    << "); ctx->edi += (uint32_t)_d; ctx->ecx--; } }\n";
            } else {
                out << "    { " << step << " mem_w" << sz_suffix(sz) << "(ctx->edi, " << src
                    << "); ctx->edi += (uint32_t)_d; }\n";
            }
            return true;
        }
        case X86_INS_LODSB: case X86_INS_LODSW: case X86_INS_LODSD: {
            int sz = (id == X86_INS_LODSB) ? 1 : (id == X86_INS_LODSW ? 2 : 4);
            std::string dst = (sz == 1) ? "SET_LO8(ctx->eax, mem_r8(ctx->esi))"
                            : (sz == 2 ? "SET_16(ctx->eax, mem_r16(ctx->esi))" : "ctx->eax = mem_r32(ctx->esi)");
            std::string step = "int32_t _d = ctx->df ? -" + std::to_string(sz) + " : " + std::to_string(sz) + ";";
            if (has_rep) {
                out << "    { " << step << " while (ctx->ecx) { " << dst << "; ctx->esi += (uint32_t)_d; ctx->ecx--; } }\n";
            } else {
                out << "    { " << step << " " << dst << "; ctx->esi += (uint32_t)_d; }\n";
            }
            return true;
        }
        case X86_INS_CMPSB: case X86_INS_CMPSW: case X86_INS_CMPSD: {
            if (x86.op_count > 0 && !(op0().type == X86_OP_MEM && op1().type == X86_OP_MEM)) return false;
            int sz = (id == X86_INS_CMPSB) ? 1 : (id == X86_INS_CMPSW ? 2 : 4);
            std::string step = "int32_t _d = ctx->df ? -" + std::to_string(sz) + " : " + std::to_string(sz) + ";";
            if (has_rep || has_repne) {
                out << "    { " << step << " while (ctx->ecx) { (void)alu_sub" << sz_suffix(sz)
                    << "(ctx, mem_r" << sz_suffix(sz) << "(ctx->esi), mem_r" << sz_suffix(sz)
                    << "(ctx->edi), 0); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; ctx->ecx--; if ("
                    << (has_rep ? "!ctx->zf" : "ctx->zf") << ") break; } }\n";
            } else {
                out << "    { " << step << " (void)alu_sub" << sz_suffix(sz) << "(ctx, mem_r" << sz_suffix(sz)
                    << "(ctx->esi), mem_r" << sz_suffix(sz) << "(ctx->edi), 0); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; }\n";
            }
            return true;
        }
        case X86_INS_SCASB: case X86_INS_SCASW: case X86_INS_SCASD: {
            int sz = (id == X86_INS_SCASB) ? 1 : (id == X86_INS_SCASW ? 2 : 4);
            std::string acc = (sz == 1) ? "REG_LO8(ctx->eax)" : (sz == 2 ? "REG_16(ctx->eax)" : "ctx->eax");
            std::string step = "int32_t _d = ctx->df ? -" + std::to_string(sz) + " : " + std::to_string(sz) + ";";
            if (has_rep || has_repne) {
                out << "    { " << step << " while (ctx->ecx) { (void)alu_sub" << sz_suffix(sz)
                    << "(ctx, " << acc << ", mem_r" << sz_suffix(sz)
                    << "(ctx->edi), 0); ctx->edi += (uint32_t)_d; ctx->ecx--; if ("
                    << (has_rep ? "!ctx->zf" : "ctx->zf") << ") break; } }\n";
            } else {
                out << "    { " << step << " (void)alu_sub" << sz_suffix(sz) << "(ctx, " << acc << ", mem_r"
                    << sz_suffix(sz) << "(ctx->edi), 0); ctx->edi += (uint32_t)_d; }\n";
            }
            return true;
        }

        // ---- Control Flow ----
        case X86_INS_CALL: {
            if (op0().type == X86_OP_IMM) {
                uint32_t tgt = static_cast<uint32_t>(op0().imm);
                if (tgt == next_va) {
                    // PIC `call $+5` -> just push return address!
                    out << "    push32(ctx, " << hex32(next_va) << ");\n";
                } else if (cfg_.functions().count(tgt)) {
                    out << "    push32(ctx, " << hex32(next_va) << "); { __BP_SOUT__ func_" << hex32_bare(tgt) << "(__BP_CTX__); __BP_SIN__ }\n";
                } else {
                    out << "    push32(ctx, " << hex32(next_va) << "); { __BP_SOUT__ bp_call_indirect(__BP_CTX__, " << hex32(tgt) << "); __BP_SIN__ }\n";
                }
            } else {
                out << "    { uint32_t _t = " << read_op(x86, op0(), 4)
                    << "; push32(ctx, " << hex32(next_va) << "); __BP_SOUT__ bp_call_indirect(__BP_CTX__, _t); __BP_SIN__ }\n";
            }
            return true;
        }

        case X86_INS_JMP: {
            if (op0().type == X86_OP_IMM) {
                uint32_t tgt = static_cast<uint32_t>(op0().imm);
                if (fn.local_labels.count(tgt) && fn.insn_vas.count(tgt)) {
                    out << "    goto L_" << hex32_bare(tgt) << ";\n";
                } else if (cfg_.functions().count(tgt)) {
                    out << "    { __BP_SOUT__ func_" << hex32_bare(tgt) << "(__BP_CTX__); return; }\n";
                } else {
                    out << "    { __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, " << hex32(tgt) << "); return; }\n";
                }
            } else {
                auto sw_it = fn.switch_tables.find(va);
                if (sw_it != fn.switch_tables.end() && !sw_it->second.empty()) {
                    out << "    { uint32_t _sw = " << read_op(x86, op0(), 4) << "; switch (_sw) {\n";
                    std::unordered_set<uint32_t> seen;
                    for (uint32_t t : sw_it->second) {
                        if (seen.insert(t).second && fn.insn_vas.count(t)) {
                            out << "        case " << hex32(t) << ": goto L_" << hex32_bare(t) << ";\n";
                        }
                    }
                    out << "        default: { __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, _sw); return; }\n    } }\n";
                } else {
                    out << "    { uint32_t _t = " << read_op(x86, op0(), 4) << "; __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, _t); return; }\n";
                }
            }
            return true;
        }

        case X86_INS_JE:  case X86_INS_JNE: case X86_INS_JB:  case X86_INS_JAE:
        case X86_INS_JBE: case X86_INS_JA:  case X86_INS_JS:  case X86_INS_JNS:
        case X86_INS_JO:  case X86_INS_JNO: case X86_INS_JP:  case X86_INS_JNP:
        case X86_INS_JL:  case X86_INS_JGE: case X86_INS_JLE: case X86_INS_JG: {
            uint32_t tgt = static_cast<uint32_t>(op0().imm);
            if (fn.insn_vas.count(tgt)) {
                out << "    if (" << cond_expr(id) << ") goto L_" << hex32_bare(tgt) << ";\n";
            } else if (cfg_.functions().count(tgt)) {
                out << "    if (" << cond_expr(id) << ") { __BP_SOUT__ func_" << hex32_bare(tgt) << "(__BP_CTX__); return; }\n";
            } else {
                out << "    if (" << cond_expr(id) << ") { __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, " << hex32(tgt) << "); return; }\n";
            }
            return true;
        }

        case X86_INS_JECXZ:
        case X86_INS_JCXZ: {
            uint32_t tgt = static_cast<uint32_t>(op0().imm);
            std::string cond = (id == X86_INS_JCXZ) ? "(REG_16(ctx->ecx) == 0)" : "(ctx->ecx == 0)";
            if (fn.insn_vas.count(tgt)) out << "    if " << cond << " goto L_" << hex32_bare(tgt) << ";\n";
            else out << "    if " << cond << " { __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, " << hex32(tgt) << "); return; }\n";
            return true;
        }

        case X86_INS_LOOP:
        case X86_INS_LOOPE:
        case X86_INS_LOOPNE: {
            uint32_t tgt = static_cast<uint32_t>(op0().imm);
            std::string extra = (id == X86_INS_LOOPE) ? " && ctx->zf" : (id == X86_INS_LOOPNE ? " && !ctx->zf" : "");
            if (fn.insn_vas.count(tgt)) {
                out << "    if (--ctx->ecx != 0" << extra << ") goto L_" << hex32_bare(tgt) << ";\n";
            } else {
                out << "    if (--ctx->ecx != 0" << extra << ") { __BP_SOUT__ bp_jmp_indirect(__BP_CTX__, " << hex32(tgt) << "); return; }\n";
            }
            return true;
        }

        case X86_INS_RET: {
            uint32_t pop_bytes = (x86.op_count == 1 && op0().type == X86_OP_IMM)
                               ? static_cast<uint32_t>(op0().imm) : 0u;
            out << "    ctx->esp += " << (4u + pop_bytes) << "u; { __BP_SOUT__ return; }\n";
            return true;
        }

        default:
            return false;
    }
}

}  // namespace bp
