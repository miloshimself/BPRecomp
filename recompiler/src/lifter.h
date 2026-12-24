#pragma once

#include "cfg_analyzer.h"
#include "pe_image.h"

#include <capstone/capstone.h>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_map>

namespace bp {

class Lifter {
public:
    Lifter(const PEImage& pe, const CFGAnalyzer& cfg);
    ~Lifter();

    // Lift a single function into a C function body string.
    std::string lift_function(const FunctionInfo& fn);

    const std::unordered_map<std::string, uint64_t>& unhandled() const { return unhandled_; }
    uint64_t total_lifted() const { return total_lifted_; }

private:
    bool lift_instruction(const FunctionInfo& fn, const cs_insn& insn, std::ostringstream& out);
    bool lift_fpu(const cs_insn& insn, std::ostringstream& out);
    bool lift_simd(const cs_insn& insn, std::ostringstream& out);

    // Operand helpers
    std::string reg_read(x86_reg reg) const;
    std::string reg_write(x86_reg reg, const std::string& val) const;
    int reg_size(x86_reg reg) const;
    int xmm_index(x86_reg reg) const;
    int mm_index(x86_reg reg) const;
    int st_index(x86_reg reg) const;

    std::string mem_addr(const cs_x86& x86, const x86_op_mem& m) const;
    std::string read_op(const cs_x86& x86, const cs_x86_op& op, int force_size = 0) const;
    std::string write_op(const cs_x86& x86, const cs_x86_op& op, const std::string& val, int force_size = 0) const;
    std::string read_xmm_op(const cs_x86& x86, const cs_x86_op& op, int bytes = 16) const;
    std::string read_mm_op(const cs_x86& x86, const cs_x86_op& op) const;
    std::string cond_expr(uint32_t insn_id) const;

    const PEImage& pe_;
    const CFGAnalyzer& cfg_;
    csh cs_ = 0;
    cs_insn* cs_buf_ = nullptr;
    std::unordered_map<std::string, uint64_t> unhandled_;
    uint64_t total_lifted_ = 0;
};

}  // namespace bp
