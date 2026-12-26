#import <Metal/Metal.h>
#import <Foundation/Foundation.h>

#include "d3dx_hlsl_to_msl.h"

#include <zlib.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    return static_cast<uint32_t>(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24));
}

bool zlib_decompress(const uint8_t* src, size_t src_len, size_t dst_hint, std::vector<uint8_t>& out) {
    out.resize(std::max<size_t>(dst_hint, src_len * 4));
    uLongf dlen = static_cast<uLongf>(out.size());
    int r = uncompress(out.data(), &dlen, src, static_cast<uLong>(src_len));
    if (r == Z_BUF_ERROR) {
        out.resize(out.size() * 4);
        dlen = static_cast<uLongf>(out.size());
        r = uncompress(out.data(), &dlen, src, static_cast<uLong>(src_len));
    }
    if (r != Z_OK) return false;
    out.resize(dlen);
    return true;
}

struct ShaderCase {
    std::string tag;
    std::string source;
    std::string entry;
    std::string profile;
    std::vector<std::pair<std::string, std::string>> macros;
};

struct VsPsPair {
    std::string tag;
    std::string source;
    std::string vs_entry, vs_prof;
    std::string ps_entry, ps_prof;
    std::vector<std::pair<std::string, std::string>> macros;
};

void collect_bndl(const std::string& path, std::vector<ShaderCase>& cases, std::vector<VsPsPair>& pairs) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::cerr << "FATAL: Cannot open " << path << "\n"; return; }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    uint32_t num_res = rd32(raw, 16);
    uint32_t entry_off = rd32(raw, 20);
    uint32_t d0 = rd32(raw, 24);
    uint32_t flags = rd32(raw, 36);

    std::regex re_compile(R"((VertexShader|PixelShader)\s*=\s*compile\s+(\w+)\s+(\w+)\s*\()");
    std::regex re_pass(R"(pass\s+\w+\s*\{([^}]*)\})");
    std::regex re_vs(R"(VertexShader\s*=\s*compile\s+(\w+)\s+(\w+)\s*\()");
    std::regex re_ps(R"(PixelShader\s*=\s*compile\s+(\w+)\s+(\w+)\s*\()");

    std::vector<std::vector<std::pair<std::string, std::string>>> macro_sets = {
        {},
        {{"D_MRT", "1"}, {"D_SOFT_SHADOWS", "1"}, {"D_INTZ", "1"}},
        {{"D_MRT", "1"}, {"D_SOFT_SHADOWS", "1"}, {"D_MSAA_ENABLED", "1"}},
    };
    const char* macro_labels[3] = {"[DEF]", "[MRT+SS+INTZ]", "[MRT+SS+MSAA]"};

    for (uint32_t i = 0; i < num_res; ++i) {
        size_t eoff = entry_off + i * 64;
        uint32_t u0 = rd32(raw, eoff + 16);
        uint32_t c0 = rd32(raw, eoff + 28);
        uint32_t o0 = rd32(raw, eoff + 40);
        uint32_t rtype = rd32(raw, eoff + 56);
        if (rtype != 0x32 || c0 == 0) continue;

        std::vector<uint8_t> blob;
        if (flags & 1) {
            if (!zlib_decompress(raw.data() + d0 + o0, c0, u0, blob)) continue;
        } else {
            blob.assign(raw.begin() + d0 + o0, raw.begin() + d0 + o0 + c0);
        }

        std::string best;
        size_t p = 0;
        while (p < blob.size()) {
            size_t s = p;
            while (p < blob.size() && (blob[p] == 9 || blob[p] == 10 || blob[p] == 13 || (blob[p] >= 32 && blob[p] <= 126))) ++p;
            if (p - s > best.size()) {
                best.assign(reinterpret_cast<const char*>(blob.data() + s), p - s);
            }
            ++p;
        }
        if (best.size() < 100) continue;

        std::set<std::pair<std::string, std::string>> entries;
        for (auto it = std::sregex_iterator(best.begin(), best.end(), re_compile);
             it != std::sregex_iterator(); ++it) {
            entries.insert({(*it)[3].str(), (*it)[2].str()});
        }
        for (const auto& [entry, prof] : entries) {
            for (size_t mi = 0; mi < macro_sets.size(); ++mi) {
                std::string tag = "BNDL[" + std::to_string(i) + "]:" + entry + "(" + prof + ")" + macro_labels[mi];
                cases.push_back({tag, best, entry, prof, macro_sets[mi]});
            }
        }
        for (auto it = std::sregex_iterator(best.begin(), best.end(), re_pass);
             it != std::sregex_iterator(); ++it) {
            std::string blk = (*it)[1].str();
            std::smatch mvs, mps;
            if (!std::regex_search(blk, mvs, re_vs) || !std::regex_search(blk, mps, re_ps)) continue;
            for (size_t mi = 0; mi < macro_sets.size(); ++mi) {
                std::string tag = "PAIR[" + std::to_string(i) + "]:" + mvs[2].str() + "->" + mps[2].str() + macro_labels[mi];
                pairs.push_back({tag, best, mvs[2].str(), mvs[1].str(), mps[2].str(), mps[1].str(), macro_sets[mi]});
            }
        }
    }
}

void collect_exe(const std::string& path, std::vector<ShaderCase>& cases) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::cerr << "FATAL: Cannot open " << path << "\n"; return; }
    std::vector<uint8_t> exe((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    const std::string marker = "// These defines were added by the ShaderPreProcessor";
    size_t pos = 0;
    int idx = 0;
    while (pos < exe.size()) {
        auto it = std::search(exe.begin() + pos, exe.end(), marker.begin(), marker.end());
        if (it == exe.end()) break;
        size_t start = static_cast<size_t>(it - exe.begin());
        size_t end = start;
        while (end < exe.size() && exe[end] != 0) ++end;
        std::string src(reinterpret_cast<const char*>(exe.data() + start), end - start);
        pos = end + 1;

        if (src.find("main") == std::string::npos || src.find('{') == std::string::npos) continue;
        bool is_ps = (src.find("tex2D") != std::string::npos || src.find("tex3D") != std::string::npos ||
                      src.find("texCUBE") != std::string::npos ||
                      src.find("VPOS") != std::string::npos || src.find(": DEPTH") != std::string::npos ||
                      src.find("out float4 oColour") != std::string::npos ||
                      src.find("out float4 oColor") != std::string::npos ||
                      (src.find(": POSITION") == std::string::npos && src.find(": COLOR") != std::string::npos));
        std::string prof = is_ps ? "ps_3_0" : "vs_3_0";
        int cur_id = idx++;
        cases.push_back({"EXE[" + std::to_string(cur_id) + "]@" + std::to_string(start) + "(" + prof + ")[DEF]",
                         src, "main", prof, {}});
        if (src.find("D_INTZ") != std::string::npos) {
            cases.push_back({"EXE[" + std::to_string(cur_id) + "]@" + std::to_string(start) + "(" + prof + ")[INTZ]",
                             src, "main", prof, {{"D_INTZ", "1"}}});
        }
        if (src.find("D_MSAA_ENABLED") != std::string::npos) {
            cases.push_back({"EXE[" + std::to_string(cur_id) + "]@" + std::to_string(start) + "(" + prof + ")[MSAA]",
                             src, "main", prof, {{"D_MSAA_ENABLED", "1"}}});
        }
    }
}

std::vector<std::string> check_semantics(const bp::d3d9::TranspileResult& tr) {
    std::vector<std::string> issues;
    size_t body_pos = tr.msl_source.find("struct BpPsState");
    std::string body = (body_pos != std::string::npos) ? tr.msl_source.substr(body_pos) : tr.msl_source;

    if (body.find("##") != std::string::npos) issues.push_back("LEFTOVER_TOKEN_PASTE");

    static const std::vector<std::pair<std::string, std::regex>> bad_pats = {
        {"UNTRANSLATED_tex2D",  std::regex(R"(\btex2D\s*\()")},
        {"UNTRANSLATED_tex3D",  std::regex(R"(\btex3D\s*\()")},
        {"UNTRANSLATED_texCUBE",std::regex(R"(\btexCUBE\s*\()")},
        {"UNTRANSLATED_mul",    std::regex(R"(\bmul\s*\()")},
        {"UNTRANSLATED_lerp",   std::regex(R"(\blerp\s*\()")},
        {"UNTRANSLATED_frac",   std::regex(R"(\bfrac\s*\()")},
        {"UNTRANSLATED_ddx",    std::regex(R"(\bddx\s*\()")},
        {"UNTRANSLATED_ddy",    std::regex(R"(\bddy\s*\()")},
        {"UNTRANSLATED_clip",   std::regex(R"(\bclip\s*\()")},
        {"UNTRANSLATED_halfN",  std::regex(R"(\bhalf[234]\b)")},
    };
    for (const auto& [name, re] : bad_pats) {
        if (std::regex_search(body, re)) issues.push_back(name);
    }

    uint32_t max_reg = tr.is_pixel ? 224u : 256u;
    for (const auto& rc : tr.constants) {
        if (rc.reg_set == bp::d3d9::ConstantRegisterSet::Float4) {
            if (rc.reg_index + rc.reg_count > max_reg) {
                issues.push_back("CONST_REG_OVERFLOW:" + rc.name);
            }
        } else if (rc.reg_set == bp::d3d9::ConstantRegisterSet::Bool ||
                   rc.reg_set == bp::d3d9::ConstantRegisterSet::Int4) {
            issues.push_back("UNSUPPORTED_REG_SET:" + rc.name);
        }
    }

    if (!tr.is_pixel) {
        if (body.find("[[invariant]]") == std::string::npos) issues.push_back("MISSING_INVARIANT_POS");
        if (body.find("[[point_size]]") == std::string::npos) issues.push_back("MISSING_POINT_SIZE");
    } else {
        if (tr.sampler_mask != 0 && body.find("_ps_state.lod_bias") == std::string::npos) {
            issues.push_back("MISSING_LOD_BIAS_WIRING");
        }
    }
    return issues;
}

}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        std::string game_dir = (argc > 1) ? argv[1] : "game";
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::cerr << "FATAL: No Metal GPU device available (run outside sandbox if needed)\n";
            return 1;
        }
        std::cout << "=== Burnout Paradise Automated Metal & Semantic Shader Verifier ===\n";
        std::cout << "Metal GPU: " << [[dev name] UTF8String] << "\n";

        std::vector<ShaderCase> cases;
        std::vector<VsPsPair> pairs;
        collect_bndl(game_dir + "/SHADERS.BNDL", cases, pairs);
        collect_exe(game_dir + "/BurnoutParadise.exe", cases);
        std::cout << "Collected " << cases.size() << " shader permutations + " << pairs.size() << " VS->PS pairs\n";
        if (cases.empty()) {
            std::cerr << "FATAL: No shaders found in " << game_dir << "\n";
            return 1;
        }

        std::atomic<size_t> next_idx{0}, transpile_fail{0}, semantic_fail{0}, metal_fail{0}, passed{0};
        std::mutex err_mtx;
        std::map<std::string, std::pair<int, std::string>> err_buckets;

        unsigned num_threads = std::max(1u, std::min(12u, std::thread::hardware_concurrency()));
        std::vector<std::thread> workers;
        for (unsigned t = 0; t < num_threads; ++t) {
            workers.emplace_back([&]() {
                @autoreleasepool {
                    MTLCompileOptions* vs_opts = [[MTLCompileOptions alloc] init];
                    if (@available(macOS 11.0, *)) vs_opts.preserveInvariance = YES;
                    if (@available(macOS 15.0, *)) {
                        vs_opts.mathMode = MTLMathModeSafe;
                    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                        vs_opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
                    }
                    MTLCompileOptions* ps_opts = [[MTLCompileOptions alloc] init];
                    if (@available(macOS 15.0, *)) {
                        ps_opts.mathMode = MTLMathModeFast;
                    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                        ps_opts.fastMathEnabled = YES;
#pragma clang diagnostic pop
                    }
                    for (;;) {
                        size_t idx = next_idx.fetch_add(1);
                        if (idx >= cases.size()) break;
                        const auto& tc = cases[idx];
                        auto tr = bp::d3d9::transpile_hlsl_to_msl(tc.source, tc.entry, tc.profile, tc.macros);
                        if (!tr.ok) {
                            transpile_fail++;
                            std::lock_guard<std::mutex> lk(err_mtx);
                            auto& b = err_buckets["TRANSPILE: " + tr.error_msg];
                            b.first++; if (b.second.empty()) b.second = tc.tag;
                            continue;
                        }
                        auto sem_issues = check_semantics(tr);
                        if (!sem_issues.empty()) {
                            semantic_fail++;
                            std::lock_guard<std::mutex> lk(err_mtx);
                            for (const auto& iss : sem_issues) {
                                auto& b = err_buckets["SEMANTIC: " + iss];
                                b.first++; if (b.second.empty()) b.second = tc.tag;
                            }
                            continue;
                        }
                        NSString* src = [NSString stringWithUTF8String:tr.msl_source.c_str()];
                        NSError* err = nil;
                        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:(tr.is_pixel ? ps_opts : vs_opts) error:&err];
                        id<MTLFunction> fn = lib ? [lib newFunctionWithName:[NSString stringWithUTF8String:tr.entry_msl_name.c_str()]] : nil;
                        if (!lib || !fn) {
                            metal_fail++;
                            std::string desc = err ? [[err localizedDescription] UTF8String] : "missing entry function";
                            std::string key = "METAL: " + desc.substr(0, 180);
                            std::istringstream iss(desc);
                            std::string ln;
                            while (std::getline(iss, ln)) {
                                auto p = ln.find("error: ");
                                if (p != std::string::npos) { key = "METAL: " + ln.substr(p); break; }
                            }
                            std::lock_guard<std::mutex> lk(err_mtx);
                            auto& b = err_buckets[key];
                            b.first++; if (b.second.empty()) b.second = tc.tag;
                            continue;
                        }
                        passed++;
                    }
                }
            });
        }
        for (auto& w : workers) w.join();

        // Check all VS -> PS inter-stage varying pairs
        std::regex re_field(R"(float4\s+(_[a-z0-9_]+)\s+\[\[user\()");
        size_t pair_mismatches = 0;
        for (const auto& pr : pairs) {
            auto vs = bp::d3d9::transpile_hlsl_to_msl(pr.source, pr.vs_entry, pr.vs_prof, pr.macros);
            auto ps = bp::d3d9::transpile_hlsl_to_msl(pr.source, pr.ps_entry, pr.ps_prof, pr.macros);
            if (!vs.ok || !ps.ok) continue;
            auto extract = [&](const std::string& msl, const std::string& sname) {
                std::set<std::string> fields;
                size_t sp = msl.find("struct " + sname);
                if (sp == std::string::npos) return fields;
                size_t ep = msl.find("};", sp);
                std::string sub = msl.substr(sp, ep - sp);
                for (auto fi = std::sregex_iterator(sub.begin(), sub.end(), re_field); fi != std::sregex_iterator(); ++fi)
                    fields.insert((*fi)[1].str());
                return fields;
            };
            auto vs_out = extract(vs.msl_source, "BpVsOut");
            auto ps_in  = extract(ps.msl_source, "BpPsIn");
            for (const auto& f : ps_in) {
                if (!vs_out.count(f)) {
                    pair_mismatches++;
                    auto& b = err_buckets["VARYING_MISMATCH: PS reads " + f];
                    b.first++; if (b.second.empty()) b.second = pr.tag;
                }
            }
        }

        if (!err_buckets.empty()) {
            std::cerr << "\n=== FAILURE BUCKETS (" << err_buckets.size() << ") ===\n";
            for (const auto& [k, v] : err_buckets) {
                std::cerr << "  [" << v.first << "] " << k << "\n       ex: " << v.second << "\n";
            }
        }

        std::cout << "\n=== VERIFICATION SUMMARY ===\n"
                  << "  Metal + Semantic Passed: " << passed.load() << " / " << cases.size() << "\n"
                  << "  Transpile Failures:      " << transpile_fail.load() << "\n"
                  << "  Semantic Failures:       " << semantic_fail.load() << "\n"
                  << "  Metal Compile Failures:  " << metal_fail.load() << "\n"
                  << "  VS->PS Varying Pairs:    " << (pairs.size() - pair_mismatches) << " / " << pairs.size()
                  << " (" << pair_mismatches << " mismatches)\n";

        bool all_ok = (transpile_fail.load() == 0 && semantic_fail.load() == 0 &&
                       metal_fail.load() == 0 && pair_mismatches == 0);
        return all_ok ? 0 : 2;
    }
}
