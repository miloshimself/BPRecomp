#include "cfg_analyzer.h"
#include "emitter.h"
#include "pe_image.h"

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: bp_recomp <BurnoutParadise.exe> [--analyze-only] [--emit-dir <dir>] [--chunks <N>]\n";
        return 1;
    }

    std::string exe_path = argv[1];
    bool analyze_only = false;
    std::string emit_dir = "generated";
    int num_chunks = 128;

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--analyze-only") {
            analyze_only = true;
        } else if (a == "--emit-dir" && i + 1 < argc) {
            emit_dir = argv[++i];
        } else if (a == "--chunks" && i + 1 < argc) {
            num_chunks = std::atoi(argv[++i]);
        }
    }

    bp::PEImage pe;
    if (!pe.load(exe_path)) {
        return 1;
    }

    std::cout << "Loaded PE: " << exe_path << "\n"
              << "  ImageBase: 0x" << std::hex << pe.image_base()
              << "  EntryPoint: 0x" << pe.entry_point_va()
              << "  .text: [0x" << pe.text_start() << " - 0x" << pe.text_end() << ")"
              << std::dec << "\n"
              << "  Imports: " << pe.imports().size()
              << "  Exports: " << pe.exports().size() << "\n";

    if (!pe.is_in_text(pe.entry_point_va())) {
        std::string entry_sec = "unknown";
        for (const auto& sec : pe.sections()) {
            if (sec.contains_va(pe.entry_point_va())) {
                entry_sec = sec.name;
                break;
            }
        }
        std::cerr << "ERROR: EntryPoint 0x" << std::hex << std::uppercase << pe.entry_point_va()
                  << std::dec << std::nouppercase << " is in section '" << entry_sec
                  << "', not .text.\n"
                  << "This executable appears to be DRM-wrapped (for example, the Steam edition's .bind wrapper),\n"
                  << "which BPRecomp does not support. An unwrapped 32-bit PC v1.1.0.0 executable is required.\n";
        if (!analyze_only) {
            return 1;
        }
    }

    bp::CFGAnalyzer cfg(pe);
    if (!cfg.analyze()) {
        std::cerr << "CFG analysis failed\n";
        return 1;
    }

    const auto& st = cfg.stats();
    std::cout << "\n=== CFG SUMMARY ===\n"
              << "  Functions:          " << st.total_functions << "\n"
              << "  Unique insns:       " << st.total_instructions << "\n"
              << "  Switch tables:      " << st.switch_tables_resolved
              << " (" << st.switch_targets_total << " targets)\n";

    if (analyze_only) {
        std::vector<std::pair<std::string, uint64_t>> mnems(st.mnemonic_counts.begin(), st.mnemonic_counts.end());
        std::sort(mnems.begin(), mnems.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::cout << "  Unique mnemonics:   " << mnems.size() << "\n\n";
        std::cout << "--- ALL REAL REACHABLE MNEMONICS (" << mnems.size() << ") ---\n";
        for (const auto& [m, c] : mnems) {
            std::cout << "  " << std::left << std::setw(22) << m << c << "\n";
        }
        return 0;
    }

    bp::Emitter emitter(pe, cfg);
    if (!emitter.emit(emit_dir, num_chunks)) {
        return 1;
    }
    return 0;
}
