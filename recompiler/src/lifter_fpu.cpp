#include "lifter.h"
#include <cstring>

namespace bp {

bool Lifter::lift_fpu(const cs_insn& insn, std::ostringstream& out) {
    const cs_x86& x86 = insn.detail->x86;
    const uint32_t id = insn.id;

    auto read_fpu_mem = [&](const cs_x86_op& op) -> std::string {
        std::string a = mem_addr(x86, op.mem);
        if (op.size == 4) return "(double)mem_rf32(" + a + ")";
        if (op.size == 8) return "mem_rf64(" + a + ")";
        // 80-bit x87 extended float (xword ptr, 10 bytes)
        return "fpu_load_f80(" + a + ")";
    };
    auto read_fpu_int = [&](const cs_x86_op& op) -> std::string {
        std::string a = mem_addr(x86, op.mem);
        if (op.size == 2) return "(double)(int16_t)mem_r16(" + a + ")";
        if (op.size == 8) return "(double)(int64_t)mem_r64(" + a + ")";
        return "(double)(int32_t)mem_r32(" + a + ")";
    };

    switch (id) {
        case X86_INS_FLD: {
            const auto& op = x86.operands[0];
            if (op.type == X86_OP_REG) {
                int idx = st_index(op.reg);
                out << "    { double _v = *fpu_reg(ctx, " << idx << "); fpu_push(ctx, _v); }\n";
            } else {
                out << "    fpu_push(ctx, " << read_fpu_mem(op) << ");\n";
            }
            return true;
        }
        case X86_INS_FILD:
            out << "    fpu_push(ctx, " << read_fpu_int(x86.operands[0]) << ");\n";
            return true;

        case X86_INS_FLD1:   out << "    fpu_push(ctx, 1.0);\n"; return true;
        case X86_INS_FLDZ:   out << "    fpu_push(ctx, 0.0);\n"; return true;
        case X86_INS_FLDPI:  out << "    fpu_push(ctx, 3.14159265358979323846);\n"; return true;
        case X86_INS_FLDL2E: out << "    fpu_push(ctx, 1.44269504088896340736);\n"; return true;
        case X86_INS_FLDLN2: out << "    fpu_push(ctx, 0.69314718055994530942);\n"; return true;
        case X86_INS_FLDLG2: out << "    fpu_push(ctx, 0.30102999566398119521);\n"; return true;
        case X86_INS_FLDL2T: out << "    fpu_push(ctx, 3.32192809488736234787);\n"; return true;

        case X86_INS_FST:
        case X86_INS_FSTP: {
            bool pop = (id == X86_INS_FSTP);
            const auto& op = x86.operands[0];
            if (op.type == X86_OP_REG) {
                int idx = st_index(op.reg);
                out << "    *fpu_reg(ctx, " << idx << ") = *fpu_reg(ctx, 0);";
                if (pop) out << " (void)fpu_pop(ctx);";
                out << "\n";
            } else {
                std::string a = mem_addr(x86, op.mem);
                std::string val = pop ? "fpu_pop(ctx)" : "*fpu_reg(ctx, 0)";
                if (op.size == 4) out << "    mem_wf32(" << a << ", (float)(" << val << "));\n";
                else if (op.size == 10) out << "    fpu_store_f80(" << a << ", " << val << ");\n";
                else out << "    mem_wf64(" << a << ", " << val << ");\n";
            }
            return true;
        }

        case X86_INS_FIST:
        case X86_INS_FISTP:
        case X86_INS_FISTTP: {
            bool pop = (id == X86_INS_FISTP || id == X86_INS_FISTTP);
            bool trunc_mode = (id == X86_INS_FISTTP);
            const auto& op = x86.operands[0];
            std::string a = mem_addr(x86, op.mem);
            std::string val = pop ? "fpu_pop(ctx)" : "*fpu_reg(ctx, 0)";
            if (op.size == 2) {
                out << "    mem_w16(" << a << ", (uint16_t)" << (trunc_mode ? "fpu_trunc_to_i16(" + val + ")" : "fpu_to_i16(ctx, " + val + ")") << ");\n";
            } else if (op.size == 8) {
                out << "    mem_w64(" << a << ", (uint64_t)" << (trunc_mode ? "fpu_trunc_to_i64(" + val + ")" : "fpu_to_i64(ctx, " + val + ")") << ");\n";
            } else {
                out << "    mem_w32(" << a << ", (uint32_t)" << (trunc_mode ? "fpu_trunc_to_i32(" + val + ")" : "fpu_to_i32(ctx, " + val + ")") << ");\n";
            }
            return true;
        }

        case X86_INS_FXCH: {
            int a = 0, b = 1;
            if (x86.op_count == 2) {
                a = st_index(x86.operands[0].reg);
                b = st_index(x86.operands[1].reg);
            } else if (x86.op_count == 1 && x86.operands[0].type == X86_OP_REG) {
                b = st_index(x86.operands[0].reg);
            }
            out << "    { double _t = *fpu_reg(ctx, " << a << "); *fpu_reg(ctx, " << a << ") = *fpu_reg(ctx, " << b
                << "); *fpu_reg(ctx, " << b << ") = _t; }\n";
            return true;
        }

        // Binary arithmetic: FADD/FADDP/FIADD, FMUL/FMULP/FIMUL, FSUB/FSUBP/FSUBR/FSUBRP/FISUB/FISUBR, FDIV/FDIVP/FDIVR/FDIVRP/FIDIV/FIDIVR
        case X86_INS_FADD:  case X86_INS_FIADD:
        case X86_INS_FMUL:  case X86_INS_FMULP:  case X86_INS_FIMUL:
        case X86_INS_FSUB:  case X86_INS_FSUBP:  case X86_INS_FISUB:
        case X86_INS_FSUBR: case X86_INS_FSUBRP: case X86_INS_FISUBR:
        case X86_INS_FDIV:  case X86_INS_FDIVP:  case X86_INS_FIDIV:
        case X86_INS_FDIVR: case X86_INS_FDIVRP: case X86_INS_FIDIVR: {
            bool is_int = (id == X86_INS_FIADD || id == X86_INS_FIMUL || id == X86_INS_FISUB ||
                           id == X86_INS_FISUBR || id == X86_INS_FIDIV || id == X86_INS_FIDIVR);
            bool pop = (std::strcmp(insn.mnemonic, "faddp") == 0 || id == X86_INS_FMULP || id == X86_INS_FSUBP ||
                        id == X86_INS_FSUBRP || id == X86_INS_FDIVP || id == X86_INS_FDIVRP);
            bool rev = (id == X86_INS_FSUBR || id == X86_INS_FSUBRP || id == X86_INS_FISUBR ||
                        id == X86_INS_FDIVR || id == X86_INS_FDIVRP || id == X86_INS_FIDIVR);
            const char* sym = (id == X86_INS_FADD || id == X86_INS_FIADD) ? "+"
                            : (id == X86_INS_FMUL || id == X86_INS_FMULP || id == X86_INS_FIMUL) ? "*"
                            : (id == X86_INS_FSUB || id == X86_INS_FSUBP || id == X86_INS_FSUBR ||
                               id == X86_INS_FSUBRP || id == X86_INS_FISUB || id == X86_INS_FISUBR) ? "-" : "/";

            if (x86.op_count == 0) {
                // Default: st(1) = st(1) op st(0); pop
                if (rev) out << "    *fpu_reg(ctx, 1) = *fpu_reg(ctx, 0) " << sym << " *fpu_reg(ctx, 1); (void)fpu_pop(ctx);\n";
                else     out << "    *fpu_reg(ctx, 1) = *fpu_reg(ctx, 1) " << sym << " *fpu_reg(ctx, 0); (void)fpu_pop(ctx);\n";
            } else if (x86.op_count == 1 && x86.operands[0].type == X86_OP_MEM) {
                std::string m = is_int ? read_fpu_int(x86.operands[0]) : read_fpu_mem(x86.operands[0]);
                if (rev) out << "    *fpu_reg(ctx, 0) = (" << m << ") " << sym << " *fpu_reg(ctx, 0);\n";
                else     out << "    *fpu_reg(ctx, 0) = *fpu_reg(ctx, 0) " << sym << " (" << m << ");\n";
            } else if (x86.op_count == 1 && x86.operands[0].type == X86_OP_REG) {
                int idx = st_index(x86.operands[0].reg);
                if (pop) {
                    if (rev) out << "    *fpu_reg(ctx, " << idx << ") = *fpu_reg(ctx, 0) " << sym << " *fpu_reg(ctx, " << idx << "); (void)fpu_pop(ctx);\n";
                    else     out << "    *fpu_reg(ctx, " << idx << ") = *fpu_reg(ctx, " << idx << ") " << sym << " *fpu_reg(ctx, 0); (void)fpu_pop(ctx);\n";
                } else {
                    if (rev) out << "    *fpu_reg(ctx, 0) = *fpu_reg(ctx, " << idx << ") " << sym << " *fpu_reg(ctx, 0);\n";
                    else     out << "    *fpu_reg(ctx, 0) = *fpu_reg(ctx, 0) " << sym << " *fpu_reg(ctx, " << idx << ");\n";
                }
            } else if (x86.op_count == 2) {
                int d = st_index(x86.operands[0].reg);
                int s = st_index(x86.operands[1].reg);
                if (rev) out << "    *fpu_reg(ctx, " << d << ") = *fpu_reg(ctx, " << s << ") " << sym << " *fpu_reg(ctx, " << d << ");";
                else     out << "    *fpu_reg(ctx, " << d << ") = *fpu_reg(ctx, " << d << ") " << sym << " *fpu_reg(ctx, " << s << ");";
                if (pop) out << " (void)fpu_pop(ctx);";
                out << "\n";
            }
            return true;
        }

        // Unary math
        case X86_INS_FCHS:    out << "    *fpu_reg(ctx, 0) = -(*fpu_reg(ctx, 0));\n"; return true;
        case X86_INS_FABS:    out << "    *fpu_reg(ctx, 0) = fabs(*fpu_reg(ctx, 0));\n"; return true;
        case X86_INS_FSQRT:   out << "    *fpu_reg(ctx, 0) = sqrt(*fpu_reg(ctx, 0));\n"; return true;
        case X86_INS_FSIN:    out << "    { *fpu_reg(ctx, 0) = sin(*fpu_reg(ctx, 0)); ctx->fpu_sw &= (uint16_t)~0x0400u; }\n"; return true;
        case X86_INS_FCOS:    out << "    { *fpu_reg(ctx, 0) = cos(*fpu_reg(ctx, 0)); ctx->fpu_sw &= (uint16_t)~0x0400u; }\n"; return true;
        case X86_INS_FSINCOS:
            out << "    { double _a = *fpu_reg(ctx, 0); *fpu_reg(ctx, 0) = sin(_a); fpu_push(ctx, cos(_a)); ctx->fpu_sw &= (uint16_t)~0x0400u; }\n";
            return true;
        case X86_INS_FPTAN:
            out << "    { *fpu_reg(ctx, 0) = tan(*fpu_reg(ctx, 0)); fpu_push(ctx, 1.0); ctx->fpu_sw &= (uint16_t)~0x0400u; }\n";
            return true;
        case X86_INS_FPATAN:
            out << "    { double _x = fpu_pop(ctx); *fpu_reg(ctx, 0) = atan2(*fpu_reg(ctx, 0), _x); }\n";
            return true;
        case X86_INS_F2XM1:
            out << "    *fpu_reg(ctx, 0) = expm1(*fpu_reg(ctx, 0) * 0.69314718055994530942);\n";
            return true;
        case X86_INS_FYL2X:
            out << "    { double _x = fpu_pop(ctx); *fpu_reg(ctx, 0) = *fpu_reg(ctx, 0) * log2(_x); }\n";
            return true;
        case X86_INS_FYL2XP1:
            out << "    { double _x = fpu_pop(ctx); *fpu_reg(ctx, 0) = *fpu_reg(ctx, 0) * (log1p(_x) * 1.44269504088896340736); }\n";
            return true;
        case X86_INS_FSCALE:
            out << "    *fpu_reg(ctx, 0) = fpu_scale_helper(*fpu_reg(ctx, 0), *fpu_reg(ctx, 1));\n";
            return true;
        case X86_INS_FRNDINT:
            out << "    *fpu_reg(ctx, 0) = fpu_round_cw(ctx, *fpu_reg(ctx, 0));\n";
            return true;
        case X86_INS_FPREM:
            out << "    *fpu_reg(ctx, 0) = fpu_prem_helper(ctx, *fpu_reg(ctx, 0), *fpu_reg(ctx, 1), false);\n";
            return true;
        case X86_INS_FPREM1:
            out << "    *fpu_reg(ctx, 0) = fpu_prem_helper(ctx, *fpu_reg(ctx, 0), *fpu_reg(ctx, 1), true);\n";
            return true;
        case X86_INS_FXTRACT:
            out << "    fpu_xtract_helper(ctx);\n";
            return true;

        // Comparisons
        case X86_INS_FTST:
            out << "    fpu_cmp(ctx, *fpu_reg(ctx, 0), 0.0);\n";
            return true;
        case X86_INS_FXAM:
            out << "    { double _v = *fpu_reg(ctx, 0); ctx->fpu_sw &= (uint16_t)~0x4700u; "
                   "if (signbit(_v)) ctx->fpu_sw |= 0x0200u; "
                   "switch (fpclassify(_v)) { case FP_NAN: ctx->fpu_sw |= 0x0100u; break; "
                   "case FP_INFINITE: ctx->fpu_sw |= 0x0500u; break; "
                   "case FP_ZERO: ctx->fpu_sw |= 0x4000u; break; "
                   "case FP_SUBNORMAL: ctx->fpu_sw |= 0x4400u; break; "
                   "default: ctx->fpu_sw |= 0x0400u; break; } }\n";
            return true;
        case X86_INS_FCOM:  case X86_INS_FCOMP:  case X86_INS_FCOMPP:
        case X86_INS_FUCOM: case X86_INS_FUCOMP: case X86_INS_FUCOMPP:
        case X86_INS_FICOM: case X86_INS_FICOMP: {
            int pops = (id == X86_INS_FCOMPP || id == X86_INS_FUCOMPP) ? 2
                     : (id == X86_INS_FCOMP || id == X86_INS_FUCOMP || id == X86_INS_FICOMP) ? 1 : 0;
            bool is_int = (id == X86_INS_FICOM || id == X86_INS_FICOMP);
            std::string lhs = "*fpu_reg(ctx, 0)";
            std::string rhs = "*fpu_reg(ctx, 1)";
            if (x86.op_count == 2) {
                lhs = "*fpu_reg(ctx, " + std::to_string(st_index(x86.operands[0].reg)) + ")";
                rhs = "*fpu_reg(ctx, " + std::to_string(st_index(x86.operands[1].reg)) + ")";
            } else if (x86.op_count == 1) {
                if (x86.operands[0].type == X86_OP_REG) rhs = "*fpu_reg(ctx, " + std::to_string(st_index(x86.operands[0].reg)) + ")";
                else rhs = is_int ? read_fpu_int(x86.operands[0]) : read_fpu_mem(x86.operands[0]);
            }
            out << "    fpu_cmp(ctx, " << lhs << ", " << rhs << ");";
            for (int i = 0; i < pops; ++i) out << " (void)fpu_pop(ctx);";
            out << "\n";
            return true;
        }
        case X86_INS_FCOMI: case X86_INS_FCOMPI: case X86_INS_FUCOMI: case X86_INS_FUCOMPI: {
            bool pop = (id == X86_INS_FCOMPI || id == X86_INS_FUCOMPI);
            int idx = (x86.op_count >= 2) ? st_index(x86.operands[1].reg)
                    : (x86.op_count == 1 ? st_index(x86.operands[0].reg) : 1);
            out << "    fpu_cmpi(ctx, *fpu_reg(ctx, 0), *fpu_reg(ctx, " << idx << "));";
            if (pop) out << " (void)fpu_pop(ctx);";
            out << "\n";
            return true;
        }

        // Control & Environment
        case X86_INS_FLDCW:
            out << "    ctx->fpu_cw = mem_r16(" << mem_addr(x86, x86.operands[0].mem) << ");\n";
            return true;
        case X86_INS_FNSTCW:
            out << "    mem_w16(" << mem_addr(x86, x86.operands[0].mem) << ", ctx->fpu_cw);\n";
            return true;
        case X86_INS_FNSTSW:
            if (x86.operands[0].type == X86_OP_REG) out << "    SET_16(ctx->eax, fpu_get_sw(ctx));\n";
            else out << "    mem_w16(" << mem_addr(x86, x86.operands[0].mem) << ", fpu_get_sw(ctx));\n";
            return true;
        case X86_INS_FNCLEX:
            out << "    ctx->fpu_sw &= (uint16_t)~0x80FFu;\n";
            return true;
        case X86_INS_FNINIT:
            out << "    ctx->fpu_cw = 0x037Fu; ctx->fpu_sw = 0; ctx->fpu_top = 0;\n";
            return true;
        case X86_INS_FNSTENV:
            out << "    { uint32_t _a = " << mem_addr(x86, x86.operands[0].mem)
                << "; mem_w32(_a, ctx->fpu_cw); mem_w32(_a+4, fpu_get_sw(ctx)); mem_w32(_a+8, ctx->fpu_tw); }\n";
            return true;
        case X86_INS_FLDENV:
            out << "    { uint32_t _a = " << mem_addr(x86, x86.operands[0].mem)
                << "; ctx->fpu_cw = mem_r16(_a); ctx->fpu_sw = mem_r16(_a+4); ctx->fpu_top = (ctx->fpu_sw >> 11) & 7; }\n";
            return true;
        case X86_INS_FNSAVE:
            out << "    { uint32_t _a = " << mem_addr(x86, x86.operands[0].mem)
                << "; mem_w32(_a, ctx->fpu_cw); mem_w32(_a+4, fpu_get_sw(ctx)); mem_w32(_a+8, ctx->fpu_tw); "
                << "for (int _i=0;_i<8;++_i) fpu_store_f80(_a+28+(uint32_t)(_i*10), *fpu_reg(ctx,_i)); ctx->fpu_cw = 0x037Fu; ctx->fpu_sw = 0; ctx->fpu_top = 0; ctx->fpu_tw = 0xFFFFu; }\n";
            return true;
        case X86_INS_FRSTOR:
            out << "    { uint32_t _a = " << mem_addr(x86, x86.operands[0].mem)
                << "; ctx->fpu_cw = mem_r16(_a); ctx->fpu_sw = mem_r16(_a+4); ctx->fpu_tw = mem_r16(_a+8); ctx->fpu_top = (ctx->fpu_sw >> 11) & 7; "
                << "for (int _i=0;_i<8;++_i) *fpu_reg(ctx,_i) = fpu_load_f80(_a+28+(uint32_t)(_i*10)); }\n";
            return true;
        case X86_INS_FFREE:
            return true;

        default:
            return false;
    }
}

}  // namespace bp
