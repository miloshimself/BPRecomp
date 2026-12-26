#include "lifter.h"
#include <cstring>

namespace bp {

bool Lifter::lift_simd(const cs_insn& insn, std::ostringstream& out) {
    const cs_x86& x86 = insn.detail->x86;
    const uint32_t id = insn.id;
    if (x86.op_count == 0 && id != X86_INS_EMMS && id != X86_INS_SFENCE && id != X86_INS_LFENCE && id != X86_INS_MFENCE) {
        return false;
    }

    auto op0 = [&]() -> const cs_x86_op& { return x86.operands[0]; };
    auto op1 = [&]() -> const cs_x86_op& { return x86.operands[1]; };
    auto op2 = [&]() -> const cs_x86_op& { return x86.operands[2]; };

    // Capstone 5 bug guard: SSE/SSE2 cmp{eq,lt,le,unord,neq,nlt,nle,ord}{ps,pd,ss,sd} aliases can decode
    // with bogus IDs (including X86_INS_CMPSW!). Match them by mnemonic + XMM destination BEFORE switch(id)!
    if (std::strncmp(insn.mnemonic, "cmp", 3) == 0 && x86.op_count >= 2 &&
        op0().type == X86_OP_REG && xmm_index(op0().reg) >= 0) {
        const char* m = insn.mnemonic + 3;
        size_t ml = std::strlen(m);
        if (ml >= 2) {
            const char* suf = m + ml - 2;
            bool is_ps = (std::strcmp(suf, "ps") == 0);
            bool is_pd = (std::strcmp(suf, "pd") == 0);
            bool is_ss = (std::strcmp(suf, "ss") == 0);
            bool is_sd = (std::strcmp(suf, "sd") == 0);
            if (is_ps || is_pd || is_ss || is_sd) {
                std::string cc(m, ml - 2);
                int pred = -1;
                if (cc == "eq") pred = 0;
                else if (cc == "lt") pred = 1;
                else if (cc == "le") pred = 2;
                else if (cc == "unord") pred = 3;
                else if (cc == "neq") pred = 4;
                else if (cc == "nlt") pred = 5;
                else if (cc == "nle") pred = 6;
                else if (cc == "ord") pred = 7;
                else if (cc.empty()) {
                    pred = (x86.sse_cc >= X86_SSE_CC_EQ && x86.sse_cc <= X86_SSE_CC_ORD)
                         ? (static_cast<int>(x86.sse_cc) - 1)
                         : (x86.op_count >= 3 ? static_cast<int>(op2().imm) : 0);
                }
                if (pred >= 0) {
                    int d = xmm_index(op0().reg);
                    if (is_ps) {
                        out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].vu32 = sse_cmpps(ctx->xmm[" << d << "].vf, _s.vf, " << pred << "); }\n";
                    } else if (is_ss) {
                        std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
                        out << "    ctx->xmm[" << d << "].u32[0] = sse_cmp_f32(ctx->xmm[" << d << "].f[0], " << b << ", " << pred << ");\n";
                    } else if (is_pd) {
                        out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<2;++_i) ctx->xmm[" << d << "].u64[_i] = sse_cmp_f64(ctx->xmm[" << d << "].d[_i], _s.d[_i], " << pred << "); }\n";
                    } else {
                        std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
                        out << "    ctx->xmm[" << d << "].u64[0] = sse_cmp_f64(ctx->xmm[" << d << "].d[0], " << b << ", " << pred << ");\n";
                    }
                    return true;
                }
            }
        }
    }

    auto is_xmm = [&](const cs_x86_op& op) { return op.type == X86_OP_REG && xmm_index(op.reg) >= 0; };
    auto is_mm  = [&](const cs_x86_op& op) { return op.type == X86_OP_REG && mm_index(op.reg) >= 0; };

    switch (id) {
        case X86_INS_EMMS:
        case X86_INS_SFENCE:
        case X86_INS_LFENCE:
        case X86_INS_MFENCE:
            return true;

        case X86_INS_STMXCSR:
            out << "    mem_w32(" << mem_addr(x86, op0().mem) << ", ctx->mxcsr);\n";
            return true;
        case X86_INS_LDMXCSR:
            out << "    ctx->mxcsr = mem_r32(" << mem_addr(x86, op0().mem) << ");\n";
            return true;

        // ---- 128-bit Moves ----
        case X86_INS_MOVAPS: case X86_INS_MOVUPS: case X86_INS_MOVAPD: case X86_INS_MOVUPD:
        case X86_INS_MOVDQA: case X86_INS_MOVDQU: case X86_INS_MOVNTPS: case X86_INS_MOVNTDQ: {
            if (op0().type == X86_OP_REG) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "] = " << read_xmm_op(x86, op1(), 16) << ";\n";
            } else {
                out << "    mem_w128(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "]);\n";
            }
            return true;
        }

        // ---- Scalar Float/Double Moves ----
        case X86_INS_MOVSS: {
            if (op0().type == X86_OP_REG && op1().type == X86_OP_REG) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u32[0] = ctx->xmm[" << xmm_index(op1().reg) << "].u32[0];\n";
            } else if (op0().type == X86_OP_REG) {
                int d = xmm_index(op0().reg);
                out << "    ctx->xmm[" << d << "].vu32 = (bp_v4u32){ mem_r32(" << mem_addr(x86, op1().mem) << "), 0u, 0u, 0u };\n";
            } else {
                out << "    mem_w32(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "].u32[0]);\n";
            }
            return true;
        }
        case X86_INS_MOVSD: {
            if (x86.op_count == 0 || (op0().type == X86_OP_MEM && op1().type == X86_OP_MEM)) return false; // String MOVSD
            if (op0().type == X86_OP_REG && op1().type == X86_OP_REG) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u64[0] = ctx->xmm[" << xmm_index(op1().reg) << "].u64[0];\n";
            } else if (op0().type == X86_OP_REG) {
                int d = xmm_index(op0().reg);
                out << "    ctx->xmm[" << d << "].vu64 = (bp_v2u64){ mem_r64(" << mem_addr(x86, op1().mem) << "), 0ULL };\n";
            } else {
                out << "    mem_w64(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "].u64[0]);\n";
            }
            return true;
        }
        case X86_INS_MOVLPS: case X86_INS_MOVLPD: {
            if (op0().type == X86_OP_REG) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u64[0] = mem_r64(" << mem_addr(x86, op1().mem) << ");\n";
            } else {
                out << "    mem_w64(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "].u64[0]);\n";
            }
            return true;
        }
        case X86_INS_MOVHPS: case X86_INS_MOVHPD: {
            if (op0().type == X86_OP_REG) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u64[1] = mem_r64(" << mem_addr(x86, op1().mem) << ");\n";
            } else {
                out << "    mem_w64(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "].u64[1]);\n";
            }
            return true;
        }
        case X86_INS_MOVLHPS:
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u64[1] = ctx->xmm[" << xmm_index(op1().reg) << "].u64[0];\n";
            return true;
        case X86_INS_MOVHLPS:
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u64[0] = ctx->xmm[" << xmm_index(op1().reg) << "].u64[1];\n";
            return true;

        case X86_INS_MOVD: {
            if (is_xmm(op0())) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].vu32 = (bp_v4u32){ " << read_op(x86, op1(), 4) << ", 0u, 0u, 0u };\n";
            } else if (is_xmm(op1())) {
                out << "    " << write_op(x86, op0(), "ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].u32[0]", 4) << ";\n";
            } else if (is_mm(op0())) {
                out << "    ctx->mm[" << mm_index(op0().reg) << "].u64 = (uint64_t)" << read_op(x86, op1(), 4) << ";\n";
            } else if (is_mm(op1())) {
                out << "    " << write_op(x86, op0(), "ctx->mm[" + std::to_string(mm_index(op1().reg)) + "].u32[0]", 4) << ";\n";
            }
            return true;
        }
        case X86_INS_MOVQ: case X86_INS_MOVNTQ: {
            if (is_xmm(op0()) && is_xmm(op1())) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].vu64 = (bp_v2u64){ ctx->xmm[" << xmm_index(op1().reg) << "].u64[0], 0ULL };\n";
            } else if (is_xmm(op0())) {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].vu64 = (bp_v2u64){ mem_r64(" << mem_addr(x86, op1().mem) << "), 0ULL };\n";
            } else if (is_xmm(op1())) {
                out << "    mem_w64(" << mem_addr(x86, op0().mem) << ", ctx->xmm[" << xmm_index(op1().reg) << "].u64[0]);\n";
            } else if (is_mm(op0())) {
                out << "    ctx->mm[" << mm_index(op0().reg) << "] = " << read_mm_op(x86, op1()) << ";\n";
            } else if (is_mm(op1())) {
                out << "    mem_w64(" << mem_addr(x86, op0().mem) << ", ctx->mm[" << mm_index(op1().reg) << "].u64);\n";
            }
            return true;
        }
        case X86_INS_MOVDQ2Q:
            out << "    ctx->mm[" << mm_index(op0().reg) << "].u64 = ctx->xmm[" << xmm_index(op1().reg) << "].u64[0];\n";
            return true;
        case X86_INS_MOVQ2DQ:
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].vu64 = (bp_v2u64){ ctx->mm[" << mm_index(op1().reg) << "].u64, 0ULL };\n";
            return true;

        // ---- Packed/Scalar Float Arithmetic ----
        case X86_INS_ADDPS: case X86_INS_SUBPS: case X86_INS_MULPS: case X86_INS_DIVPS:
        case X86_INS_MINPS: case X86_INS_MAXPS: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ";
            if (id == X86_INS_ADDPS)      out << "ctx->xmm[" << d << "].vf = ctx->xmm[" << d << "].vf + _s.vf;";
            else if (id == X86_INS_SUBPS) out << "ctx->xmm[" << d << "].vf = ctx->xmm[" << d << "].vf - _s.vf;";
            else if (id == X86_INS_MULPS) out << "ctx->xmm[" << d << "].vf = ctx->xmm[" << d << "].vf * _s.vf;";
            else if (id == X86_INS_DIVPS) out << "ctx->xmm[" << d << "].vf = ctx->xmm[" << d << "].vf / _s.vf;";
            else if (id == X86_INS_MINPS) out << "ctx->xmm[" << d << "].vf = sse_minps(ctx->xmm[" << d << "].vf, _s.vf);";
            else                          out << "ctx->xmm[" << d << "].vf = sse_maxps(ctx->xmm[" << d << "].vf, _s.vf);";
            out << " }\n";
            return true;
        }
        case X86_INS_ADDSS: case X86_INS_SUBSS: case X86_INS_MULSS: case X86_INS_DIVSS:
        case X86_INS_MINSS: case X86_INS_MAXSS: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG)
                          ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]")
                          : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
            out << "    { float _a = ctx->xmm[" << d << "].f[0], _b = " << b << "; ctx->xmm[" << d << "].f[0] = ";
            if (id == X86_INS_ADDSS) out << "_a + _b";
            else if (id == X86_INS_SUBSS) out << "_a - _b";
            else if (id == X86_INS_MULSS) out << "_a * _b";
            else if (id == X86_INS_DIVSS) out << "_a / _b";
            else if (id == X86_INS_MINSS) out << "(_a < _b ? _a : _b)";
            else out << "(_a > _b ? _a : _b)";
            out << "; }\n";
            return true;
        }
        case X86_INS_ADDPD: case X86_INS_SUBPD: case X86_INS_MULPD: case X86_INS_DIVPD:
        case X86_INS_MINPD: case X86_INS_MAXPD: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ";
            if (id == X86_INS_ADDPD)      out << "ctx->xmm[" << d << "].vd = ctx->xmm[" << d << "].vd + _s.vd;";
            else if (id == X86_INS_SUBPD) out << "ctx->xmm[" << d << "].vd = ctx->xmm[" << d << "].vd - _s.vd;";
            else if (id == X86_INS_MULPD) out << "ctx->xmm[" << d << "].vd = ctx->xmm[" << d << "].vd * _s.vd;";
            else if (id == X86_INS_DIVPD) out << "ctx->xmm[" << d << "].vd = ctx->xmm[" << d << "].vd / _s.vd;";
            else if (id == X86_INS_MINPD) out << "ctx->xmm[" << d << "].vd = sse_minpd(ctx->xmm[" << d << "].vd, _s.vd);";
            else                          out << "ctx->xmm[" << d << "].vd = sse_maxpd(ctx->xmm[" << d << "].vd, _s.vd);";
            out << " }\n";
            return true;
        }
        case X86_INS_ADDSD: case X86_INS_SUBSD: case X86_INS_MULSD: case X86_INS_DIVSD:
        case X86_INS_MINSD: case X86_INS_MAXSD: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG)
                          ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]")
                          : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
            out << "    { double _a = ctx->xmm[" << d << "].d[0], _b = " << b << "; ctx->xmm[" << d << "].d[0] = ";
            if (id == X86_INS_ADDSD) out << "_a + _b";
            else if (id == X86_INS_SUBSD) out << "_a - _b";
            else if (id == X86_INS_MULSD) out << "_a * _b";
            else if (id == X86_INS_DIVSD) out << "_a / _b";
            else if (id == X86_INS_MINSD) out << "(_a < _b ? _a : _b)";
            else out << "(_a > _b ? _a : _b)";
            out << "; }\n";
            return true;
        }

        // Sqrt / Rsqrt / Rcp
        case X86_INS_SQRTPS: case X86_INS_RSQRTPS: case X86_INS_RCPPS: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ";
            if (id == X86_INS_SQRTPS)       out << "ctx->xmm[" << d << "].vf = sse_sqrtps(_s.vf);";
            else if (id == X86_INS_RSQRTPS) out << "ctx->xmm[" << d << "].vf = ((bp_v4f){1.0f,1.0f,1.0f,1.0f}) / sse_sqrtps(_s.vf);";
            else                            out << "ctx->xmm[" << d << "].vf = ((bp_v4f){1.0f,1.0f,1.0f,1.0f}) / _s.vf;";
            out << " }\n";
            return true;
        }
        case X86_INS_SQRTSS: case X86_INS_RSQRTSS: case X86_INS_RCPSS: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
            const char* expr = (id == X86_INS_SQRTSS) ? "sqrtf(_b)" : (id == X86_INS_RSQRTSS ? "(1.0f / sqrtf(_b))" : "(1.0f / _b)");
            out << "    { float _b = " << b << "; ctx->xmm[" << d << "].f[0] = " << expr << "; }\n";
            return true;
        }
        case X86_INS_SQRTPD: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].d[0] = sqrt(_s.d[0]); ctx->xmm[" << d << "].d[1] = sqrt(_s.d[1]); }\n";
            return true;
        }
        case X86_INS_SQRTSD: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
            out << "    ctx->xmm[" << d << "].d[0] = sqrt(" << b << ");\n";
            return true;
        }

        // Bitwise Logical (XMM & MMX)
        case X86_INS_ANDPS: case X86_INS_ANDPD: case X86_INS_PAND:
        case X86_INS_ORPS:  case X86_INS_ORPD:  case X86_INS_POR:
        case X86_INS_XORPS: case X86_INS_XORPD: case X86_INS_PXOR:
        case X86_INS_ANDNPS: case X86_INS_ANDNPD: case X86_INS_PANDN: {
            bool is_andn = (id == X86_INS_ANDNPS || id == X86_INS_ANDNPD || id == X86_INS_PANDN);
            const char* sym = (id == X86_INS_ANDPS || id == X86_INS_ANDPD || id == X86_INS_PAND || is_andn) ? "&"
                            : (id == X86_INS_ORPS || id == X86_INS_ORPD || id == X86_INS_POR) ? "|" : "^";
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; ctx->mm[" << d << "].u64 = "
                    << (is_andn ? "(~ctx->mm[" + std::to_string(d) + "].u64 & _s.u64)" : "(ctx->mm[" + std::to_string(d) + "].u64 " + sym + " _s.u64)")
                    << "; }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].vu64 = "
                    << (is_andn ? "(~ctx->xmm[" + std::to_string(d) + "].vu64 & _s.vu64)" : "(ctx->xmm[" + std::to_string(d) + "].vu64 " + sym + " _s.vu64)")
                    << "; }\n";
            }
            return true;
        }

        // ---- SSE Comparisons ----
        case X86_INS_COMISS: case X86_INS_UCOMISS: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
            out << "    sse_comis(ctx, (double)ctx->xmm[" << d << "].f[0], (double)(" << b << "));\n";
            return true;
        }
        case X86_INS_COMISD: case X86_INS_UCOMISD: {
            int d = xmm_index(op0().reg);
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
            out << "    sse_comis(ctx, ctx->xmm[" << d << "].d[0], " << b << ");\n";
            return true;
        }
        case X86_INS_CMPPS: case X86_INS_CMPSS: case X86_INS_CMPPD: case X86_INS_CMPSD: {
            if (id == X86_INS_CMPSD && (x86.op_count == 0 || (op0().type == X86_OP_MEM && op1().type == X86_OP_MEM))) return false;
            int pred = (x86.sse_cc >= X86_SSE_CC_EQ && x86.sse_cc <= X86_SSE_CC_ORD)
                     ? (static_cast<int>(x86.sse_cc) - 1)
                     : (x86.op_count >= 3 ? static_cast<int>(op2().imm) : 0);
            bool is_double = (id == X86_INS_CMPPD || id == X86_INS_CMPSD);
            bool is_scalar = (id == X86_INS_CMPSS || id == X86_INS_CMPSD);
            int d = xmm_index(op0().reg);
            if (!is_double && !is_scalar) {
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].vu32 = sse_cmpps(ctx->xmm[" << d << "].vf, _s.vf, " << pred << "); }\n";
            } else if (!is_double && is_scalar) {
                std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
                out << "    ctx->xmm[" << d << "].u32[0] = sse_cmp_f32(ctx->xmm[" << d << "].f[0], " << b << ", " << pred << ");\n";
            } else if (is_double && !is_scalar) {
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<2;++_i) ctx->xmm[" << d << "].u64[_i] = sse_cmp_f64(ctx->xmm[" << d << "].d[_i], _s.d[_i], " << pred << "); }\n";
            } else {
                std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
                out << "    ctx->xmm[" << d << "].u64[0] = sse_cmp_f64(ctx->xmm[" << d << "].d[0], " << b << ", " << pred << ");\n";
            }
            return true;
        }

        // ---- Shuffles & Unpacks ----
        case X86_INS_SHUFPS: {
            int d = xmm_index(op0().reg);
            uint8_t imm = static_cast<uint8_t>(op2().imm);
            out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                << "; ctx->xmm[" << d << "].vu32 = __builtin_shufflevector(_a.vu32, _b.vu32, "
                << (imm & 3) << ", " << ((imm >> 2) & 3) << ", " << (4 + ((imm >> 4) & 3)) << ", " << (4 + ((imm >> 6) & 3)) << "); }\n";
            return true;
        }
        case X86_INS_SHUFPD: {
            int d = xmm_index(op0().reg);
            uint8_t imm = static_cast<uint8_t>(op2().imm);
            out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                << "; ctx->xmm[" << d << "].vu64 = __builtin_shufflevector(_a.vu64, _b.vu64, "
                << (imm & 1) << ", " << (2 + ((imm >> 1) & 1)) << "); }\n";
            return true;
        }
        case X86_INS_PSHUFD: {
            int d = xmm_index(op0().reg);
            uint8_t imm = static_cast<uint8_t>(op2().imm);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16)
                << "; ctx->xmm[" << d << "].vu32 = __builtin_shufflevector(_s.vu32, _s.vu32, "
                << (imm & 3) << ", " << ((imm >> 2) & 3) << ", " << ((imm >> 4) & 3) << ", " << ((imm >> 6) & 3) << "); }\n";
            return true;
        }
        case X86_INS_PSHUFW: {
            int d = mm_index(op0().reg);
            uint8_t imm = static_cast<uint8_t>(op2().imm);
            out << "    { MmxReg _s = " << read_mm_op(x86, op1())
                << "; ctx->mm[" << d << "].u16[0] = _s.u16[" << (imm & 3)
                << "]; ctx->mm[" << d << "].u16[1] = _s.u16[" << ((imm >> 2) & 3)
                << "]; ctx->mm[" << d << "].u16[2] = _s.u16[" << ((imm >> 4) & 3)
                << "]; ctx->mm[" << d << "].u16[3] = _s.u16[" << ((imm >> 6) & 3) << "]; }\n";
            return true;
        }
        case X86_INS_UNPCKLPS: case X86_INS_UNPCKHPS: {
            int d = xmm_index(op0().reg);
            int base = (id == X86_INS_UNPCKHPS) ? 2 : 0;
            out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                << "; ctx->xmm[" << d << "].vu32 = __builtin_shufflevector(_a.vu32, _b.vu32, "
                << base << ", " << (4 + base) << ", " << (base + 1) << ", " << (4 + base + 1) << "); }\n";
            return true;
        }
        case X86_INS_UNPCKLPD: case X86_INS_UNPCKHPD: {
            int d = xmm_index(op0().reg);
            int idx = (id == X86_INS_UNPCKHPD) ? 1 : 0;
            out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                << "; ctx->xmm[" << d << "].vu64 = __builtin_shufflevector(_a.vu64, _b.vu64, "
                << idx << ", " << (2 + idx) << "); }\n";
            return true;
        }

        // ---- Conversions ----
        case X86_INS_CVTSI2SS:
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].f[0] = (float)(int32_t)(" << read_op(x86, op1(), 4) << ");\n";
            return true;
        case X86_INS_CVTSI2SD:
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].d[0] = (double)(int32_t)(" << read_op(x86, op1(), 4) << ");\n";
            return true;
        case X86_INS_CVTTSS2SI:
        case X86_INS_CVTSS2SI: {
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
            std::string v = (id == X86_INS_CVTTSS2SI) ? "(uint32_t)sse_cvtt_f2i(" + b + ")" : "(uint32_t)sse_cvt_f2i_mxcsr(ctx->mxcsr, (double)(" + b + "))";
            out << "    " << write_op(x86, op0(), v, 4) << ";\n";
            return true;
        }
        case X86_INS_CVTTSD2SI:
        case X86_INS_CVTSD2SI: {
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
            std::string v = (id == X86_INS_CVTTSD2SI) ? "(uint32_t)sse_cvtt_d2i(" + b + ")" : "(uint32_t)sse_cvt_f2i_mxcsr(ctx->mxcsr, " + b + ")";
            out << "    " << write_op(x86, op0(), v, 4) << ";\n";
            return true;
        }
        case X86_INS_CVTSS2SD: {
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].f[0]") : ("mem_rf32(" + mem_addr(x86, op1().mem) + ")");
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].d[0] = (double)(" << b << ");\n";
            return true;
        }
        case X86_INS_CVTSD2SS: {
            std::string b = (op1().type == X86_OP_REG) ? ("ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].d[0]") : ("mem_rf64(" + mem_addr(x86, op1().mem) + ")");
            out << "    ctx->xmm[" << xmm_index(op0().reg) << "].f[0] = (float)(" << b << ");\n";
            return true;
        }
        case X86_INS_CVTPS2PD: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 8) << "; ctx->xmm[" << d << "].d[0] = (double)_s.f[0]; ctx->xmm[" << d << "].d[1] = (double)_s.f[1]; }\n";
            return true;
        }
        case X86_INS_CVTPD2PS: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "] = (XmmReg){ .f = { (float)_s.d[0], (float)_s.d[1], 0.0f, 0.0f } }; }\n";
            return true;
        }
        case X86_INS_CVTDQ2PS: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].vf = __builtin_convertvector(_s.vi32, bp_v4f); }\n";
            return true;
        }
        case X86_INS_CVTDQ2PD: {
            int d = xmm_index(op0().reg);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 8) << "; ctx->xmm[" << d << "].d[0] = (double)_s.i32[0]; ctx->xmm[" << d << "].d[1] = (double)_s.i32[1]; }\n";
            return true;
        }
        case X86_INS_CVTTPS2DQ: case X86_INS_CVTPS2DQ: {
            int d = xmm_index(op0().reg);
            bool tr = (id == X86_INS_CVTTPS2DQ);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<4;++_i) ctx->xmm[" << d << "].i32[_i] = "
                << (tr ? "sse_cvtt_f2i(_s.f[_i])" : "sse_cvt_f2i_mxcsr(ctx->mxcsr, (double)_s.f[_i])") << "; }\n";
            return true;
        }
        case X86_INS_CVTPI2PS: {
            int d = xmm_index(op0().reg);
            out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; ctx->xmm[" << d << "].f[0] = (float)_s.i32[0]; ctx->xmm[" << d << "].f[1] = (float)_s.i32[1]; }\n";
            return true;
        }
        case X86_INS_CVTPS2PI: case X86_INS_CVTTPS2PI: {
            int d = mm_index(op0().reg);
            bool tr = (id == X86_INS_CVTTPS2PI);
            out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 8) << "; for (int _i=0;_i<2;++_i) ctx->mm[" << d << "].i32[_i] = "
                << (tr ? "sse_cvtt_f2i(_s.f[_i])" : "sse_cvt_f2i_mxcsr(ctx->mxcsr, (double)_s.f[_i])") << "; }\n";
            return true;
        }

        // ---- Masks ----
        case X86_INS_MOVMSKPS: {
            int s = xmm_index(op1().reg);
            out << "    { uint32_t _m = sse_movmskps(ctx->xmm[" << s << "].vu32); "
                << write_op(x86, op0(), "_m", 4) << "; }\n";
            return true;
        }
        case X86_INS_MOVMSKPD: {
            int s = xmm_index(op1().reg);
            out << "    { uint32_t _m = (uint32_t)(((ctx->xmm[" << s << "].u64[0]>>63)&1u) | (((ctx->xmm[" << s << "].u64[1]>>63)&1u)<<1)); "
                << write_op(x86, op0(), "_m", 4) << "; }\n";
            return true;
        }
        case X86_INS_PMOVMSKB: {
            if (is_mm(op1())) {
                int s = mm_index(op1().reg);
                out << "    { uint32_t _m = 0; for (int _i=0;_i<8;++_i) _m |= ((uint32_t)(ctx->mm[" << s << "].u8[_i]>>7) << _i); "
                    << write_op(x86, op0(), "_m", 4) << "; }\n";
            } else {
                int s = xmm_index(op1().reg);
                out << "    { uint32_t _m = 0; for (int _i=0;_i<16;++_i) _m |= ((uint32_t)(ctx->xmm[" << s << "].u8[_i]>>7) << _i); "
                    << write_op(x86, op0(), "_m", 4) << "; }\n";
            }
            return true;
        }

        // ---- Packed Integer (MMX & SSE2) ----
        case X86_INS_PADDB: case X86_INS_PSUBB:
        case X86_INS_PADDW: case X86_INS_PSUBW:
        case X86_INS_PADDD: case X86_INS_PSUBD:
        case X86_INS_PADDQ: case X86_INS_PSUBQ: {
            const char* sym = (id == X86_INS_PADDB || id == X86_INS_PADDW || id == X86_INS_PADDD || id == X86_INS_PADDQ) ? "+" : "-";
            const char* fld = (id == X86_INS_PADDB || id == X86_INS_PSUBB) ? "u8"
                            : (id == X86_INS_PADDW || id == X86_INS_PSUBW) ? "u16"
                            : (id == X86_INS_PADDD || id == X86_INS_PSUBD) ? "u32" : "u64";
            int n64 = (id == X86_INS_PADDB || id == X86_INS_PSUBB) ? 8
                    : (id == X86_INS_PADDW || id == X86_INS_PSUBW) ? 4
                    : (id == X86_INS_PADDD || id == X86_INS_PSUBD) ? 2 : 1;
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                if (n64 == 1) out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; ctx->mm[" << d << "].u64 " << sym << "= _s.u64; }\n";
                else out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; for (int _i=0;_i<" << n64 << ";++_i) ctx->mm[" << d << "]." << fld << "[_i] " << sym << "= _s." << fld << "[_i]; }\n";
            } else {
                int d = xmm_index(op0().reg);
                const char* vfld = (id == X86_INS_PADDB || id == X86_INS_PSUBB) ? "vu8"
                                 : (id == X86_INS_PADDW || id == X86_INS_PSUBW) ? "vu16"
                                 : (id == X86_INS_PADDD || id == X86_INS_PSUBD) ? "vu32" : "vu64";
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "]." << vfld << " " << sym << "= _s." << vfld << "; }\n";
            }
            return true;
        }
        case X86_INS_PADDSW: case X86_INS_PSUBSW: {
            const char* sym = (id == X86_INS_PADDSW) ? "+" : "-";
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; for (int _i=0;_i<4;++_i) ctx->mm[" << d << "].i16[_i] = sat_i16((int32_t)ctx->mm[" << d << "].i16[_i] " << sym << " (int32_t)_s.i16[_i]); }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<8;++_i) ctx->xmm[" << d << "].i16[_i] = sat_i16((int32_t)ctx->xmm[" << d << "].i16[_i] " << sym << " (int32_t)_s.i16[_i]); }\n";
            }
            return true;
        }
        case X86_INS_PMULLW: case X86_INS_PMULHW: case X86_INS_PMULHUW: {
            auto emit_mul = [&](const std::string& a, const std::string& b) -> std::string {
                if (id == X86_INS_PMULLW) return "(int16_t)((int32_t)" + a + " * (int32_t)" + b + ")";
                if (id == X86_INS_PMULHW) return "(int16_t)(((int32_t)" + a + " * (int32_t)" + b + ") >> 16)";
                return "(uint16_t)(((uint32_t)(uint16_t)" + a + " * (uint32_t)(uint16_t)" + b + ") >> 16)";
            };
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; for (int _i=0;_i<4;++_i) ctx->mm[" << d << "].i16[_i] = "
                    << emit_mul("ctx->mm[" + std::to_string(d) + "].i16[_i]", "_s.i16[_i]") << "; }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<8;++_i) ctx->xmm[" << d << "].i16[_i] = "
                    << emit_mul("ctx->xmm[" + std::to_string(d) + "].i16[_i]", "_s.i16[_i]") << "; }\n";
            }
            return true;
        }
        case X86_INS_PMADDWD: {
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _a = ctx->mm[" << d << "], _b = " << read_mm_op(x86, op1())
                    << "; for (int _i=0;_i<2;++_i) ctx->mm[" << d << "].u32[_i] = (uint32_t)((int32_t)_a.i16[_i*2]*_b.i16[_i*2]) + (uint32_t)((int32_t)_a.i16[_i*2+1]*_b.i16[_i*2+1]); }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                    << "; for (int _i=0;_i<4;++_i) ctx->xmm[" << d << "].u32[_i] = (uint32_t)((int32_t)_a.i16[_i*2]*_b.i16[_i*2]) + (uint32_t)((int32_t)_a.i16[_i*2+1]*_b.i16[_i*2+1]); }\n";
            }
            return true;
        }
        case X86_INS_PMAXSW: case X86_INS_PMINSW: {
            const char* cmp = (id == X86_INS_PMAXSW) ? ">" : "<";
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; for (int _i=0;_i<4;++_i) if (_s.i16[_i] " << cmp << " ctx->mm[" << d << "].i16[_i]) ctx->mm[" << d << "].i16[_i] = _s.i16[_i]; }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<8;++_i) if (_s.i16[_i] " << cmp << " ctx->xmm[" << d << "].i16[_i]) ctx->xmm[" << d << "].i16[_i] = _s.i16[_i]; }\n";
            }
            return true;
        }
        case X86_INS_PCMPEQB: case X86_INS_PCMPEQW: case X86_INS_PCMPEQD:
        case X86_INS_PCMPGTB: case X86_INS_PCMPGTW: case X86_INS_PCMPGTD: {
            bool is_eq = (id == X86_INS_PCMPEQB || id == X86_INS_PCMPEQW || id == X86_INS_PCMPEQD);
            const char* sym = is_eq ? "==" : ">";
            const char* fld = (id == X86_INS_PCMPEQB || id == X86_INS_PCMPGTB) ? "i8"
                            : (id == X86_INS_PCMPEQW || id == X86_INS_PCMPGTW) ? "i16" : "i32";
            int n64 = (id == X86_INS_PCMPEQB || id == X86_INS_PCMPGTB) ? 8
                    : (id == X86_INS_PCMPEQW || id == X86_INS_PCMPGTW) ? 4 : 2;
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _s = " << read_mm_op(x86, op1()) << "; for (int _i=0;_i<" << n64 << ";++_i) ctx->mm[" << d << "]." << fld
                    << "[_i] = (ctx->mm[" << d << "]." << fld << "[_i] " << sym << " _s." << fld << "[_i]) ? -1 : 0; }\n";
            } else {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<" << (n64 * 2) << ";++_i) ctx->xmm[" << d << "]." << fld
                    << "[_i] = (ctx->xmm[" << d << "]." << fld << "[_i] " << sym << " _s." << fld << "[_i]) ? -1 : 0; }\n";
            }
            return true;
        }

        // ---- Packed Shifts ----
        case X86_INS_PSLLW: case X86_INS_PSRLW: case X86_INS_PSRAW:
        case X86_INS_PSLLD: case X86_INS_PSRLD: case X86_INS_PSRAD:
        case X86_INS_PSLLQ: case X86_INS_PSRLQ: {
            bool is_shl = (id == X86_INS_PSLLW || id == X86_INS_PSLLD || id == X86_INS_PSLLQ);
            bool is_sar = (id == X86_INS_PSRAW || id == X86_INS_PSRAD);
            int bits = (id == X86_INS_PSLLW || id == X86_INS_PSRLW || id == X86_INS_PSRAW) ? 16
                     : (id == X86_INS_PSLLD || id == X86_INS_PSRLD || id == X86_INS_PSRAD) ? 32 : 64;
            const char* fld = is_sar ? (bits == 16 ? "i16" : "i32")
                            : (bits == 16 ? "u16" : (bits == 32 ? "u32" : "u64"));
            std::string cnt;
            if (op1().type == X86_OP_IMM) cnt = std::to_string(static_cast<uint64_t>(op1().imm)) + "ULL";
            else if (is_mm(op1())) cnt = "ctx->mm[" + std::to_string(mm_index(op1().reg)) + "].u64";
            else if (is_xmm(op1())) cnt = "ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].u64[0]";
            else cnt = "mem_r64(" + mem_addr(x86, op1().mem) + ")";

            int n64 = 64 / bits;
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { uint64_t _c = " << cnt << "; ";
                if (n64 == 1) {
                    out << "ctx->mm[" << d << "].u64 = (_c >= 64) ? 0ULL : (ctx->mm[" << d << "].u64 " << (is_shl ? "<<" : ">>") << " _c); }\n";
                } else {
                    out << "for (int _i=0;_i<" << n64 << ";++_i) ctx->mm[" << d << "]." << fld << "[_i] = (_c >= " << bits << ") ? "
                        << (is_sar ? "(ctx->mm[" + std::to_string(d) + "]." + fld + "[_i] < 0 ? -1 : 0)" : "0")
                        << " : (ctx->mm[" << d << "]." << fld << "[_i] " << (is_shl ? "<<" : ">>") << " _c); }\n";
                }
            } else {
                int d = xmm_index(op0().reg);
                out << "    { uint64_t _c = " << cnt << "; for (int _i=0;_i<" << (n64 * 2) << ";++_i) ctx->xmm[" << d << "]." << fld
                    << "[_i] = (_c >= " << bits << ") ? "
                    << (is_sar ? "(ctx->xmm[" + std::to_string(d) + "]." + fld + "[_i] < 0 ? -1 : 0)" : "0")
                    << " : (ctx->xmm[" << d << "]." << fld << "[_i] " << (is_shl ? "<<" : ">>") << " _c); }\n";
            }
            return true;
        }
        case X86_INS_PSLLDQ: case X86_INS_PSRLDQ: {
            int d = xmm_index(op0().reg);
            uint32_t sh = static_cast<uint32_t>(op1().imm);
            if (sh >= 16) {
                out << "    ctx->xmm[" << d << "] = (XmmReg){ .u64 = { 0ULL, 0ULL } };\n";
            } else if (id == X86_INS_PSLLDQ) {
                out << "    { XmmReg _r = {{0}}; for (int _i=" << sh << ";_i<16;++_i) _r.u8[_i] = ctx->xmm[" << d << "].u8[_i-" << sh << "]; ctx->xmm[" << d << "] = _r; }\n";
            } else {
                out << "    { XmmReg _r = {{0}}; for (int _i=0;_i<" << (16 - sh) << ";++_i) _r.u8[_i] = ctx->xmm[" << d << "].u8[_i+" << sh << "]; ctx->xmm[" << d << "] = _r; }\n";
            }
            return true;
        }

        // ---- Pack / Unpack / Insert / Extract ----
        case X86_INS_PUNPCKLBW: case X86_INS_PUNPCKHBW:
        case X86_INS_PUNPCKLWD: case X86_INS_PUNPCKHWD:
        case X86_INS_PUNPCKLDQ: case X86_INS_PUNPCKHDQ:
        case X86_INS_PUNPCKLQDQ: case X86_INS_PUNPCKHQDQ: {
            bool hi = (id == X86_INS_PUNPCKHBW || id == X86_INS_PUNPCKHWD || id == X86_INS_PUNPCKHDQ || id == X86_INS_PUNPCKHQDQ);
            const char* fld = (id == X86_INS_PUNPCKLBW || id == X86_INS_PUNPCKHBW) ? "u8"
                            : (id == X86_INS_PUNPCKLWD || id == X86_INS_PUNPCKHWD) ? "u16"
                            : (id == X86_INS_PUNPCKLDQ || id == X86_INS_PUNPCKHDQ) ? "u32" : "u64";
            int n64 = (id == X86_INS_PUNPCKLBW || id == X86_INS_PUNPCKHBW) ? 8
                    : (id == X86_INS_PUNPCKLWD || id == X86_INS_PUNPCKHWD) ? 4
                    : (id == X86_INS_PUNPCKLDQ || id == X86_INS_PUNPCKHDQ) ? 2 : 1;
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                int half = n64 / 2, base = hi ? half : 0;
                out << "    { MmxReg _a = ctx->mm[" << d << "], _b = " << read_mm_op(x86, op1())
                    << "; for (int _i=0;_i<" << half << ";++_i) { ctx->mm[" << d << "]." << fld << "[_i*2] = _a." << fld << "[" << base << "+_i]; "
                    << "ctx->mm[" << d << "]." << fld << "[_i*2+1] = _b." << fld << "[" << base << "+_i]; } }\n";
            } else {
                int d = xmm_index(op0().reg);
                int half = n64, base = hi ? half : 0;
                out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                    << "; for (int _i=0;_i<" << half << ";++_i) { ctx->xmm[" << d << "]." << fld << "[_i*2] = _a." << fld << "[" << base << "+_i]; "
                    << "ctx->xmm[" << d << "]." << fld << "[_i*2+1] = _b." << fld << "[" << base << "+_i]; } }\n";
            }
            return true;
        }
        case X86_INS_PACKSSDW: case X86_INS_PACKSSWB: case X86_INS_PACKUSWB: {
            const char* s_fld = (id == X86_INS_PACKSSDW) ? "i32" : "i16";
            const char* d_fld = (id == X86_INS_PACKSSDW) ? "i16" : (id == X86_INS_PACKSSWB ? "i8" : "u8");
            const char* sat   = (id == X86_INS_PACKSSDW) ? "sat_i16" : (id == X86_INS_PACKSSWB ? "sat_i8" : "sat_u8");
            int half64 = (id == X86_INS_PACKSSDW) ? 2 : 4;
            if (is_mm(op0())) {
                int d = mm_index(op0().reg);
                out << "    { MmxReg _a = ctx->mm[" << d << "], _b = " << read_mm_op(x86, op1())
                    << "; for (int _i=0;_i<" << half64 << ";++_i) { ctx->mm[" << d << "]." << d_fld << "[_i] = " << sat << "(_a." << s_fld << "[_i]); "
                    << "ctx->mm[" << d << "]." << d_fld << "[_i+" << half64 << "] = " << sat << "(_b." << s_fld << "[_i]); } }\n";
            } else {
                int d = xmm_index(op0().reg);
                int half128 = half64 * 2;
                out << "    { XmmReg _a = ctx->xmm[" << d << "], _b = " << read_xmm_op(x86, op1(), 16)
                    << "; for (int _i=0;_i<" << half128 << ";++_i) { ctx->xmm[" << d << "]." << d_fld << "[_i] = " << sat << "(_a." << s_fld << "[_i]); "
                    << "ctx->xmm[" << d << "]." << d_fld << "[_i+" << half128 << "] = " << sat << "(_b." << s_fld << "[_i]); } }\n";
            }
            return true;
        }
        case X86_INS_PINSRW: {
            uint8_t idx = static_cast<uint8_t>(op2().imm);
            if (is_mm(op0())) {
                out << "    ctx->mm[" << mm_index(op0().reg) << "].u16[" << (idx & 3) << "] = (uint16_t)(" << read_op(x86, op1(), 2) << ");\n";
            } else {
                out << "    ctx->xmm[" << xmm_index(op0().reg) << "].u16[" << (idx & 7) << "] = (uint16_t)(" << read_op(x86, op1(), 2) << ");\n";
            }
            return true;
        }
        case X86_INS_PEXTRW: {
            uint8_t idx = static_cast<uint8_t>(op2().imm);
            if (is_mm(op1())) {
                out << "    " << write_op(x86, op0(), "(uint32_t)ctx->mm[" + std::to_string(mm_index(op1().reg)) + "].u16[" + std::to_string(idx & 3) + "]", 4) << ";\n";
            } else {
                out << "    " << write_op(x86, op0(), "(uint32_t)ctx->xmm[" + std::to_string(xmm_index(op1().reg)) + "].u16[" + std::to_string(idx & 7) + "]", 4) << ";\n";
            }
            return true;
        }

        default: {
            // Capstone 5 quirk: cmpneqps / cmpneqpd can decode with alternate alias ID
            if (std::strcmp(insn.mnemonic, "cmpneqps") == 0) {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; ctx->xmm[" << d << "].vu32 = sse_cmpps(ctx->xmm[" << d << "].vf, _s.vf, 4); }\n";
                return true;
            }
            if (std::strcmp(insn.mnemonic, "cmpneqpd") == 0) {
                int d = xmm_index(op0().reg);
                out << "    { XmmReg _s = " << read_xmm_op(x86, op1(), 16) << "; for (int _i=0;_i<2;++_i) ctx->xmm[" << d << "].u64[_i] = sse_cmp_f64(ctx->xmm[" << d << "].d[_i], _s.d[_i], 4); }\n";
                return true;
            }
            return false;
        }
    }
}

}  // namespace bp
