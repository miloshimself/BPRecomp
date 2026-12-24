#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace bp::d3d9 {

enum class ConstantRegisterSet : uint32_t {
    Bool    = 0, // D3DXRS_BOOL
    Int4    = 1, // D3DXRS_INT4
    Float4  = 2, // D3DXRS_FLOAT4
    Sampler = 3, // D3DXRS_SAMPLER
};

enum class SamplerKind : uint8_t {
    Tex2D   = 0,
    TexCube = 1,
    Tex3D   = 2,
};

struct ReflectedConstant {
    std::string name;
    ConstantRegisterSet reg_set = ConstantRegisterSet::Float4;
    uint32_t reg_index = 0;
    uint32_t reg_count = 1;
    uint32_t rows = 1;
    uint32_t cols = 4;
    uint32_t elements = 1;
    uint32_t param_class = 1; // D3DXPC_SCALAR=0, VECTOR=1, MATRIX_ROWS=2, MATRIX_COLUMNS=3, OBJECT=4, STRUCT=5
    uint32_t param_type = 3;  // D3DXPT_BOOL=1, INT=2, FLOAT=3, SAMPLER2D=11, SAMPLER3D=12, SAMPLERCUBE=13
    SamplerKind sampler_kind = SamplerKind::Tex2D;
};

struct TranspileResult {
    bool ok = false;
    bool is_pixel = false;
    std::string entry_msl_name; // "vs_main" or "ps_main"
    std::string msl_source;
    std::string error_msg;
    std::vector<ReflectedConstant> constants;
    // Canonical vertex attribute mask (bits 0..16) for VS
    uint32_t input_attr_mask = 0;
    // Sampler slots used (bits 0..15) and their dimensionality
    uint32_t sampler_mask = 0;
    SamplerKind sampler_kinds[16] = {};
    // Output render targets written (bits 0..3) and depth output flag for PS
    uint32_t color_output_mask = 1;
    bool outputs_depth = false;
};

// Map D3D9 semantic name + index to canonical Metal [[attribute(N)]] index (0..16, or -1 if unmapped)
int semantic_to_metal_attr(const std::string& sem_upper, int idx);

// Transpile HLSL SM 2.0 / 3.0 source to Apple Metal Shading Language (MSL) + D3DX constant reflection.
TranspileResult transpile_hlsl_to_msl(
    const std::string& hlsl_source,
    const std::string& entry_point,
    const std::string& profile, // "vs_3_0", "ps_3_0", "vs_2_0", "ps_2_0", etc.
    const std::vector<std::pair<std::string, std::string>>& macros);

}  // namespace bp::d3d9
