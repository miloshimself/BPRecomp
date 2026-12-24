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

struct ShaderTestCase {
    std::string tag;
    std::string source;
    std::string entry;
    std::string profile;
    std::vector<std::pair<std::string, std::string>> macros;
};

void collect_bndl_cases(const std::string& path, std::vector<ShaderTestCase>& cases) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::cerr << "Cannot open " << path << "\n"; return; }
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    uint32_t num_res = rd32(raw, 16);
    uint32_t entry_off = rd32(raw, 20);
    uint32_t d0 = rd32(raw, 24);
    uint32_t flags = rd32(raw, 36);

    std::regex re_compile(R"((VertexShader|PixelShader)\s*=\s*compile\s+(\w+)\s+(\w+)\s*\()");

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

        // Find longest printable ASCII null-terminated HLSL string in blob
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

        // Test default macro set + MRT/SoftShadows/INTZ macro set
        std::vector<std::vector<std::pair<std::string, std::string>>> macro_sets = {
            {},
            {{"D_MRT", "1"}, {"D_SOFT_SHADOWS", "1"}, {"D_INTZ", "1"}},
        };
        for (const auto& [entry, prof] : entries) {
            for (size_t mi = 0; mi < macro_sets.size(); ++mi) {
                std::string tag = "BNDL[" + std::to_string(i) + "]:" + entry + "(" + prof + ")" + (mi ? "[MRT+SS]" : "[DEF]");
                cases.push_back({tag, best, entry, prof, macro_sets[mi]});
            }
        }
    }
}

void collect_exe_cases(const std::string& path, std::vector<ShaderTestCase>& cases) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::cerr << "Cannot open " << path << "\n"; return; }
    std::vector<uint8_t> exe((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());

    // Embedded HLSL shaders in BurnoutParadise.exe start with `// These defines were added by the ShaderPreProcessor`
    // and are NUL-terminated C strings!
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
        // Infer VS vs PS: if it writes `out ... : POSITION` or returns `: POSITION` -> VS, else PS
        bool is_ps = (src.find("tex2D") != std::string::npos || src.find("tex3D") != std::string::npos ||
                      src.find("VPOS") != std::string::npos || src.find(": DEPTH") != std::string::npos ||
                      src.find("out float4 oColour") != std::string::npos ||
                      src.find("out float4 oColor") != std::string::npos ||
                      (src.find(": POSITION") == std::string::npos && src.find(": COLOR") != std::string::npos));
        std::string prof = is_ps ? "ps_3_0" : "vs_3_0";
        cases.push_back({"EXE[" + std::to_string(idx++) + "]@" + std::to_string(start) + "(" + prof + ")",
                         src, "main", prof, {}});
    }
}

}  // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::cerr << "FATAL: No Metal device available\n";
            return 1;
        }
        std::cout << "Metal Device: " << [[dev name] UTF8String] << "\n";

        std::vector<ShaderTestCase> cases;
        collect_bndl_cases("game/SHADERS.BNDL", cases);
        collect_exe_cases("game/BurnoutParadise.exe", cases);
        std::cout << "Collected " << cases.size() << " total shader test cases (SHADERS.BNDL + EXE)\n";

        std::atomic<size_t> next_idx{0}, transpile_fail{0}, metal_fail{0}, passed{0};
        std::mutex err_mtx;
        std::map<std::string, std::pair<int, std::string>> err_buckets; // first error line -> (count, example tag + snippet)

        unsigned num_threads = std::max(1u, std::min(12u, std::thread::hardware_concurrency()));
        std::vector<std::thread> workers;
        for (unsigned t = 0; t < num_threads; ++t) {
            workers.emplace_back([&]() {
                @autoreleasepool {
                    for (;;) {
                        size_t idx = next_idx.fetch_add(1);
                        if (idx >= cases.size()) break;
                        const auto& tc = cases[idx];
                        auto tr = bp::d3d9::transpile_hlsl_to_msl(tc.source, tc.entry, tc.profile, tc.macros);
                        if (!tr.ok) {
                            transpile_fail++;
                            std::lock_guard<std::mutex> lk(err_mtx);
                            auto& b = err_buckets["TRANSPILE: " + tr.error_msg];
                            b.first++;
                            if (b.second.empty()) b.second = tc.tag;
                            continue;
                        }
                        NSString* src = [NSString stringWithUTF8String:tr.msl_source.c_str()];
                        NSError* err = nil;
                        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
                        if (!lib) {
                            metal_fail++;
                            std::string desc = err ? [[err localizedDescription] UTF8String] : "unknown";
                            // Extract first `error: ...` line + offending code line
                            std::string key = "unknown", snippet;
                            std::istringstream iss(desc);
                            std::string ln;
                            while (std::getline(iss, ln)) {
                                auto p = ln.find("error: ");
                                if (p != std::string::npos) {
                                    key = ln.substr(p);
                                    if (std::getline(iss, snippet)) {}
                                    break;
                                }
                            }
                            std::lock_guard<std::mutex> lk(err_mtx);
                            auto& b = err_buckets[key];
                            b.first++;
                            if (b.second.empty()) b.second = tc.tag + " | " + snippet;
                            continue;
                        }
                        passed++;
                    }
                }
            });
        }
        for (auto& w : workers) w.join();

        if (!err_buckets.empty()) {
            std::cerr << "\n=== UNIQUE ERROR BUCKETS (" << err_buckets.size() << ") ===\n";
            for (const auto& [k, v] : err_buckets) {
                std::cerr << "  [" << v.first << "] " << k << "\n       ex: " << v.second << "\n";
            }
        }

        std::cout << "\n=== SHADER HARNESS RESULTS ===\n"
                  << "  Passed:          " << passed.load() << " / " << cases.size() << "\n"
                  << "  Transpile fails: " << transpile_fail.load() << "\n"
                  << "  Metal fails:     " << metal_fail.load() << "\n";
        return (transpile_fail.load() == 0 && metal_fail.load() == 0) ? 0 : 2;
    }
}
