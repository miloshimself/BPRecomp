#pragma once

#include "pe_image.h"

#include <capstone/capstone.h>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bp {

struct DecodedInsn {
    uint32_t va = 0;
    uint8_t size = 0;
    uint32_t id = 0;
    std::string mnemonic;
    std::string op_str;
    uint8_t bytes[16] = {};
    bool is_branch = false;
    bool is_cond_branch = false;
    bool is_call = false;
    bool is_ret = false;
    bool is_indirect_jmp = false;
    bool is_indirect_call = false;
    bool has_imm_target = false;
    uint32_t imm_target = 0;
    uint32_t switch_table_va = 0;
    std::vector<uint32_t> switch_targets;
};

struct FunctionInfo {
    uint32_t entry_va = 0;
    uint32_t end_va = 0;
    std::string name;
    std::set<uint32_t> insn_vas;          // Sorted instruction VAs belonging to this function
    std::set<uint32_t> local_labels;      // Branch targets inside this function
    std::set<uint32_t> tail_call_targets; // Cross-function jump targets
    std::unordered_map<uint32_t, std::vector<uint32_t>> switch_tables; // jmp_va -> targets
};

struct CFGStats {
    size_t total_functions = 0;
    size_t total_instructions = 0;
    size_t total_code_bytes = 0;
    size_t text_total_bytes = 0;
    size_t switch_tables_resolved = 0;
    size_t switch_targets_total = 0;
    size_t data_ref_seeds = 0;
    size_t gap_functions_added = 0;
    std::unordered_map<std::string, uint64_t> mnemonic_counts;
};

class CFGAnalyzer {
public:
    explicit CFGAnalyzer(const PEImage& pe);
    ~CFGAnalyzer();

    bool analyze();

    const std::map<uint32_t, FunctionInfo>& functions() const { return functions_; }
    const std::unordered_map<uint32_t, DecodedInsn>& insns() const { return insns_; }
    const std::unordered_set<uint32_t>& jump_table_ranges() const { return jump_table_addrs_; }
    const CFGStats& stats() const { return stats_; }

private:
    bool decode_one(uint32_t va, DecodedInsn& out);
    bool looks_like_valid_func_start(uint32_t va);
    void discover_switch_table(uint32_t jmp_va, const DecodedInsn& insn, std::vector<uint32_t>& out_targets);
    void trace_function(uint32_t entry_va, std::vector<uint32_t>& new_func_queue);

    const PEImage& pe_;
    csh cs_ = 0;
    cs_insn* cs_buf_ = nullptr;

    std::set<uint32_t> func_entries_;
    std::unordered_set<uint32_t> confirmed_func_entries_; // Entry point, exports, direct calls/tail-calls
    std::map<uint32_t, FunctionInfo> functions_;
    std::unordered_map<uint32_t, DecodedInsn> insns_;
    std::unordered_set<uint32_t> jump_table_addrs_; // Known switch-table data addresses in .text
    std::unordered_set<uint32_t> all_code_bytes_;   // For quick coverage accounting
    CFGStats stats_;
};

}  // namespace bp
