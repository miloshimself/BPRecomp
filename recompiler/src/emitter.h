#pragma once

#include "cfg_analyzer.h"
#include "lifter.h"
#include "pe_image.h"

#include <string>

namespace bp {

class Emitter {
public:
    Emitter(const PEImage& pe, const CFGAnalyzer& cfg);

    bool emit(const std::string& out_dir, int num_chunks = 128);

private:
    const PEImage& pe_;
    const CFGAnalyzer& cfg_;
};

}  // namespace bp
